// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Mass/RelationManager.h"
#include "Mass/EntityBuilder.h"
#include "Mass/ArchetypeTypes.h"
#include "Mass/EntityManager.h"
#include "Mass/RelationObservers.h"
#include "Mass/ExecutionContext.h"
#include "Mass/Commands.h"
#include "Mass/ArchetypeGroupCommands.h"
#include "Algo/BinarySearch.h"
#include "Algo/RemoveIf.h"
#include "Algo/Unique.h"
#include "Misc/MemStack.h"

DECLARE_CYCLE_STAT(TEXT("Mass Relation IsSubject"), STAT_Mass_IsSubject, STATGROUP_Mass);
DECLARE_CYCLE_STAT(TEXT("Mass Relation IsSubject Recursive"), STAT_Mass_IsSubjectRecursive, STATGROUP_Mass);

namespace UE::Mass
{
	namespace Relations::Private
	{
		inline void HandleRole(const FMassEntityManager& EntityManager, FRelationData& RelationData, const FMassEntityHandle& OperatorEntity, UE::Mass::ERelationRole Role
			, const FMassEntityHandle& RoleEntity, const FMassEntityHandle& RelationEntity
			, TArray<FMassEntityHandle>& InOutRelationEntitiesToDestroy)
		{
			const int32 RoleIndex = static_cast<int32>(Role);
			if (RelationData.Traits.RoleTraits[RoleIndex].RequiresExternalMapping == EExternalMappingRequired::Yes)
			{
				TArray<FMassRelationRoleInstanceHandle>& RoleData = RelationData.RoleMap.FindOrAdd(OperatorEntity)[RoleIndex];

				const FMassRelationRoleInstanceHandle NewInstanceHandle = FMassRelationRoleInstanceHandle::Create(Role, RoleEntity, RelationEntity);

				// if objects are exclusive we need to destroy the previous instance
				if (RelationData.Traits.RoleTraits[RoleIndex].bExclusive
					&& RoleData.Num()
					&& RoleData[0] != NewInstanceHandle)
				{
					FMassRelationRoleInstanceHandle PreviousInstance = RoleData.Pop(EAllowShrinking::No);
					const FMassEntityHandle PreviousRelationEntity = PreviousInstance.GetRelationEntityHandle(EntityManager);
					InOutRelationEntitiesToDestroy.Add(PreviousRelationEntity);
				}

#if WITH_MASSENTITY_DEBUG
				const int32 ExistingIndex = RoleData.Find(NewInstanceHandle);
				ensureMsgf(ExistingIndex == INDEX_NONE, TEXT("Given relation instance handle is already present in role mapping"));
#endif // WITH_MASSENTITY_DEBUG

				RoleData.Add(NewInstanceHandle);
			}
		}

		// TSet allocator backed by FMemStack. All allocations freed in one shot when FMemMark destructs.
		using FMemStackSetAllocator
			= TSetAllocator<TSparseArrayAllocator<TMemStackAllocator<>, TMemStackAllocator<>>, TMemStackAllocator<>>;

		/**
		 * Tells whether any entity of Operators takes part in more than one of the first NumOfPairs pairs.
		 * @param Operators the side being tested, either pair-indexed and at least NumOfPairs long, or a single entity broadcast across every pair
		 * @param NumOfPairs how many pairs the batch is down to, which can be fewer than Operators holds
		 *        once invalid pairs have compacted to the back
		 * @return true if at least one entity appears in two or more of those pairs
		 */
		bool HasRepeatedOperator(TConstArrayView<FMassEntityHandle> Operators, const int32 NumOfPairs)
		{
			if (Operators.Num() == 1)
			{
				return NumOfPairs > 1;
			}

			FMemMark Mark(FMemStack::Get());
			TSet<FMassEntityHandle, DefaultKeyFuncs<FMassEntityHandle>, FMemStackSetAllocator> SeenOperators;
			SeenOperators.Reserve(NumOfPairs);
			for (int32 PairIndex = 0; PairIndex < NumOfPairs; ++PairIndex)
			{
				bool bAlreadySeen = false;
				SeenOperators.Add(Operators[PairIndex], &bAlreadySeen);
				if (bAlreadySeen)
				{
					return true;
				}
			}
			return false;
		}

		/**
		 * Tells whether the same Subject and Object pair appears more than once among the first NumOfPairs pairs.
		 * Subjects and Objects follow the same rules as Operators in HasRepeatedOperator.
		 * @return true if at least one pair appears two or more times
		 */
		bool IsAnyPairRepeated(TConstArrayView<FMassEntityHandle> Subjects, TConstArrayView<FMassEntityHandle> Objects
			, const int32 NumOfPairs)
		{
			// with one side broadcast, a pair repeats exactly when the other side's entity does
			if (Subjects.Num() == 1 || Objects.Num() == 1)
			{
				return HasRepeatedOperator(Subjects.Num() == 1 ? Objects : Subjects, NumOfPairs);
			}

			checkf(Subjects.Num() >= NumOfPairs && Objects.Num() >= NumOfPairs
				, TEXT("Subjects and Objects need an entry for each of the %d pairs, but hold %d and %d")
				, NumOfPairs, Subjects.Num(), Objects.Num());

			using FEntityPair = TPair<FMassEntityHandle, FMassEntityHandle>;
			FMemMark Mark(FMemStack::Get());
			TSet<FEntityPair, DefaultKeyFuncs<FEntityPair>, FMemStackSetAllocator> SeenPairs;
			SeenPairs.Reserve(NumOfPairs);
			const FMassEntityHandle* Subject = Subjects.GetData();
			const FMassEntityHandle* Object = Objects.GetData();
			const FMassEntityHandle* const SubjectsEnd = Subject + NumOfPairs;
			for (; Subject != SubjectsEnd; ++Subject, ++Object)
			{
				bool bAlreadySeen = false;
				SeenPairs.Add({ *Subject, *Object }, &bAlreadySeen);
				if (bAlreadySeen)
				{
					return true;
				}
			}
			return false;
		}

		/**
		 * Tells whether any (Subject, Object) pair occurs more than once among the first NumOfPairs pairs.
		 * @param Subjects the Subject side, either pair-indexed and at least NumOfPairs long, or a single entity broadcast across every pair
		 * @param Objects the Object side, under the same terms as Subjects
		 * @param NumOfPairs how many pairs the batch is down to, which can be fewer than a pair-indexed side holds
		 *        once invalid pairs have compacted to the back
		 * @return true if at least two of those pairs have both the same Subject and the same Object
		 */
		bool HasRepeatedPair(TConstArrayView<FMassEntityHandle> Subjects, TConstArrayView<FMassEntityHandle> Objects, const int32 NumOfPairs)
		{
			// with one side broadcast two pairs are the same exactly when they match on the other side
			if (Subjects.Num() == 1)
			{
				return HasRepeatedOperator(Objects, NumOfPairs);
			}
			if (Objects.Num() == 1)
			{
				return HasRepeatedOperator(Subjects, NumOfPairs);
			}

			// same reasoning as in HasRepeatedOperator
			constexpr int32 LinearScanLimit = 16;
			if (NumOfPairs <= LinearScanLimit)
			{
				for (int32 PairIndex = 1; PairIndex < NumOfPairs; ++PairIndex)
				{
					for (int32 EarlierPairIndex = 0; EarlierPairIndex < PairIndex; ++EarlierPairIndex)
					{
						if (Subjects[PairIndex] == Subjects[EarlierPairIndex] && Objects[PairIndex] == Objects[EarlierPairIndex])
						{
							return true;
						}
					}
				}
				return false;
			}

			TSet<TPair<FMassEntityHandle, FMassEntityHandle>> SeenPairs;
			SeenPairs.Reserve(NumOfPairs);
			for (int32 PairIndex = 0; PairIndex < NumOfPairs; ++PairIndex)
			{
				bool bAlreadySeen = false;
				SeenPairs.Add({ Subjects[PairIndex], Objects[PairIndex] }, &bAlreadySeen);
				if (bAlreadySeen)
				{
					return true;
				}
			}
			return false;
		}

		void AddRoleInstance(const FMassEntityManager& EntityManager, FRelationData& RelationData, const FMassEntityHandle Subject, const FMassEntityHandle Object, const FMassEntityHandle RelationEntityHandle
			, TArray<FMassEntityHandle>& InOutRelationEntitiesToDestroy)
		{
			HandleRole(EntityManager, RelationData, Subject, ERelationRole::Object, Object, RelationEntityHandle, InOutRelationEntitiesToDestroy);
			HandleRole(EntityManager, RelationData, Object, ERelationRole::Subject, Subject, RelationEntityHandle, InOutRelationEntitiesToDestroy);
		}

		/** Adds Elements to Entities, the sparse ones in place and the others in one composition change. */
		void BatchAddElementsToEntities(FMassEntityManager& EntityManager, TConstArrayView<FMassEntityHandle> Entities
			, TConstArrayView<const UScriptStruct*> Elements)
		{
			if (Elements.Num() == 1)
			{
				EntityManager.BatchAddElementToEntities(Entities, TNotNull<const UScriptStruct*>(Elements[0]));
			}
			else if (Elements.Num() > 1)
			{
				TArray<FMassArchetypeEntityCollection> EntityCollections;
				UE::Mass::Utils::CreateEntityCollections(EntityManager, Entities, FMassArchetypeEntityCollection::EDuplicatesHandling::FoldDuplicates
					, EntityCollections);

				// sparse elements don't move the entities, so they go first, while the collections still match the archetypes
				FMassElementBitSet NonSparseElements;
				for (const UScriptStruct* ElementType : Elements)
				{
					if (UE::Mass::IsSparse(ElementType))
					{
						EntityManager.BatchAddSparseElementToEntities(EntityCollections, TNotNull<const UScriptStruct*>(ElementType));
					}
					else
					{
						NonSparseElements.Add(ElementType);
					}
				}
				if (!NonSparseElements.IsEmpty())
				{
					EntityManager.BatchChangeCompositionForEntities(EntityCollections, NonSparseElements, FMassElementBitSet());
				}
			}
		}

		/**
		 * Returns the relation entity binding Subject and Object, or an invalid handle if there's none. A relation entity that isn't
		 * built yet, as while processing its creation waits for the commands to be flushed, has no handle to return. When the pair's
		 * entry names one, bOutPending is set instead.
		 */
		FMassEntityHandle FindRelationEntity(const FMassEntityManager& EntityManager, const FRelationData& RelationData
			, const FMassEntityHandle Subject, const FMassEntityHandle Object, bool* bOutPending = nullptr)
		{
			// a role's entries are only kept when the role is mapped, so the pair is looked up from the Subject's Object entries, or from
			// the Object's Subject entries when only the Subject role is mapped
			const bool bObjectRoleMapped = RelationData.Traits.RoleTraits[static_cast<int32>(ERelationRole::Object)].RequiresExternalMapping
				== EExternalMappingRequired::Yes;
			const ERelationRole SearchedRole = bObjectRoleMapped ? ERelationRole::Object : ERelationRole::Subject;
			const FMassEntityHandle Operator = bObjectRoleMapped ? Subject : Object;
			const FMassEntityHandle Searched = bObjectRoleMapped ? Object : Subject;
			const ERelationRole OperatorRole = bObjectRoleMapped ? ERelationRole::Subject : ERelationRole::Object;
			// the role map only keeps indices, and a destroyed entity's entries stay until its relations are destroyed: for good under a
			// Custom policy, and until the deferred cleanup runs under the others. The relation's own fragment tells a stale entity apart
			// from whichever entity reused its index. Only a Custom policy looks up a destroyed entity, as the others are dropping its pairs
			const bool bEntriesOutliveEntity =
				RelationData.Traits.RoleTraits[static_cast<int32>(SearchedRole)].DestructionPolicy == ERemovalPolicy::Custom;
			if (const FRelationData::FRelationInstanceData* InstanceData =
				bEntriesOutliveEntity || EntityManager.IsEntityValid(Searched) ? RelationData.RoleMap.Find(Operator) : nullptr)
			{
				for (const FMassRelationRoleInstanceHandle RelationInstanceHandle : (*InstanceData)[static_cast<uint32>(SearchedRole)])
				{
					if (RelationInstanceHandle.GetRoleEntityIndex() == Searched.Index)
					{
						const FMassEntityHandle RelationEntityHandle = RelationInstanceHandle.GetRelationEntityHandle(EntityManager);
						if (RelationEntityHandle.IsValid())
						{
							// a relation entity names its participants once built, and an entity that took a stale entry's index has no
							// relation fragment, or one for another pair, which may share the searched participant, or for a pair of another
							// relation type between the same participants
							const FMassRelationFragment* RelationFragment =
								EntityManager.GetFragmentDataPtr<FMassRelationFragment>(RelationEntityHandle);
							if (RelationFragment && RelationFragment->GetRole(SearchedRole) == Searched
								&& RelationFragment->GetRole(OperatorRole) == Operator
								&& EntityManager.DoesEntityHaveElement(RelationEntityHandle, RelationData.Traits.GetRelationTagType()))
							{
								return RelationEntityHandle;
							}
						}
						// the handle only resolves built entities, so the entry's relation entity is reserved and not built yet, or it was
						// destroyed under an observer lock that still holds back its cleanup
						else if (bOutPending && EntityManager.IsEntityValid(Searched))
						{
							*bOutPending = true;
						}
					}
				}
			}
			return FMassEntityHandle();
		}

		/**
		* Drops the relations from the role map and destroys their entities. RelationIndices holds the index of each relation entity, which
		* the callers collect in the loop that gathers the entities, and is sorted here. Participants lists both participants of each
		* relation. Each participant's entries are filtered once, however many of its relations go, so destroying all of an entity's relations
		* stays linear in its entries rather than taking a pass over them per relation.
		*/
		int32 DestroyRelationEntities(FMassEntityManager& EntityManager, FRelationData& RelationData
			, TConstArrayView<FMassEntityHandle> RelationEntities, TArrayView<int32> RelationIndices
			, TConstArrayView<FMassEntityHandle> Participants)
		{
			FMemMark Mark(FMemStack::Get());
			RelationIndices.Sort();
			TArray<FMassEntityHandle, TInlineAllocator<32, TMemStackAllocator<>>> UniqueParticipants(Participants);
			UniqueParticipants.Sort([](const FMassEntityHandle A, const FMassEntityHandle B)
				{
					return A.AsNumber() < B.AsNumber();
				});
			UniqueParticipants.SetNum(Algo::Unique(UniqueParticipants), EAllowShrinking::No);

			// the destruction observer can't be relied on to drop the pairs: its notification is dropped for a relation entity whose
			// creation an observer lock still holds, and with mass.observers.DeliverRemovalsUnderLock off it arrives after the entity
			// is gone. The pairs are dropped here, and the observer finds nothing left to remove.
			auto IsDestroyed = [&RelationIndices](const FMassRelationRoleInstanceHandle Instance)
				{
					return Algo::BinarySearch(RelationIndices, Instance.GetRelationEntityIndex()) != INDEX_NONE;
				};
			for (const FMassEntityHandle Participant : UniqueParticipants)
			{
				if (FRelationData::FRelationInstanceData* InstanceData = RelationData.RoleMap.Find(Participant))
				{
					(*InstanceData)[ERelationRole::Subject].RemoveAllSwap(IsDestroyed, EAllowShrinking::No);
					(*InstanceData)[ERelationRole::Object].RemoveAllSwap(IsDestroyed, EAllowShrinking::No);
				}
			}

			if (EntityManager.CanMutateSynchronously())
			{
				// folds the duplicates
				EntityManager.BatchDestroyEntities(RelationEntities);
			}
			else
			{
				for (const FMassEntityHandle RelationEntityHandle : RelationEntities)
				{
					// a duplicate is already gone by the time it comes up again
					if (EntityManager.IsEntityActive(RelationEntityHandle))
					{
						EntityManager.DestroyEntity(RelationEntityHandle);
					}
				}
			}
			return RelationEntities.Num();
		}
	}

	struct FScopedRecursiveLimit
	{
		FScopedRecursiveLimit(int32& Limit)
			: LimitRef(Limit)
		{
			++LimitRef;
			check(LimitRef < 10);
		}
		~FScopedRecursiveLimit()
		{
			--LimitRef;
		}
		int32& LimitRef;
	};

	//-----------------------------------------------------------------------------
	// FRelationData
	//-----------------------------------------------------------------------------
	FRelationData::FRelationData(const FRelationTypeTraits& InTraits)
		: Traits(InTraits)
	{
	}

	TArray<FMassEntityHandle> FRelationData::GetParticipants(const FMassEntityManager& EntityManager, const FMassEntityHandle RoleEntity, const ERelationRole QueriedRole) const
	{
		TArray<FMassEntityHandle> ReturnSubjects;
		if (const FRelationInstanceData* InstanceData = RoleMap.Find(RoleEntity))
		{
			ReturnSubjects.Reserve((*InstanceData)[QueriedRole].Num());
		}
		ForEachParticipant(EntityManager, RoleEntity, QueriedRole, [&ReturnSubjects](FMassEntityHandle Handle)
		{
			ReturnSubjects.Add(Handle);
		});
		return ReturnSubjects;
	}

	void FRelationData::ForEachParticipant(const FMassEntityManager& EntityManager, const FMassEntityHandle RoleEntity,
		const ERelationRole QueriedRole, TFunctionRef<void(FMassEntityHandle)> Callback) const
	{
		const int32 QueriedRoleIndex = static_cast<int32>(QueriedRole);

		ensureMsgf(Traits.RoleTraits[QueriedRoleIndex].RequiresExternalMapping == EExternalMappingRequired::Yes,
			TEXT("Fetching relation participants for role %s, while role traits explicitly prevent generic mapping"),
			*LexToString(QueriedRole));

		if (const FRelationInstanceData* InstanceData = RoleMap.Find(RoleEntity))
		{
			for (const FMassRelationRoleInstanceHandle RelationInstanceHandle : (*InstanceData)[QueriedRoleIndex])
			{
				const FMassEntityHandle RoleEntityHandle = RelationInstanceHandle.GetRoleEntityHandle(EntityManager);
				if (RoleEntityHandle.IsValid())
				{
					Callback(RoleEntityHandle);
				}
			}
		}
	}

	bool FRelationData::HasParticipants(const FMassEntityManager& EntityManager, const FMassEntityHandle RoleEntity,
		const ERelationRole QueriedRole) const
	{
		const int32 QueriedRoleIndex = static_cast<int32>(QueriedRole);
		if (const FRelationInstanceData* InstanceData = RoleMap.Find(RoleEntity))
		{
			for (const FMassRelationRoleInstanceHandle RelationInstanceHandle : (*InstanceData)[QueriedRoleIndex])
			{
				if (RelationInstanceHandle.GetRoleEntityHandle(EntityManager).IsValid())
				{
					return true;
				}
			}
		}
		return false;
	}

	//-----------------------------------------------------------------------------
	// FRelationManager::FHierarchyEntitiesContainer
	//-----------------------------------------------------------------------------
	void FRelationManager::FHierarchyEntitiesContainer::StoreUnique(const uint32 Depth, TArray<FMassEntityHandle>& InOutArray)
	{
		for (int32 HandleIndex = InOutArray.Num() - 1; HandleIndex >= 0; --HandleIndex)
		{
			bool bIsAlreadyInSet = false;
			ExistingElements.FindOrAdd(InOutArray[HandleIndex], &bIsAlreadyInSet);
			if (bIsAlreadyInSet)
			{
				InOutArray.RemoveAtSwap(HandleIndex);
			}
		}

		if (InOutArray.Num())
		{
			if (static_cast<uint32>(ContainerPerLevel.Num()) <= Depth)
			{
				ContainerPerLevel.AddDefaulted(Depth - ContainerPerLevel.Num() + 1);
			}
			ContainerPerLevel[Depth].Append(InOutArray);
		}
	}

	void FRelationManager::FHierarchyEntitiesContainer::StoreUnique(const uint32 Depth, const FMassEntityHandle Handle)
	{
		bool bIsAlreadyInSet = false;
		ExistingElements.FindOrAdd(Handle, &bIsAlreadyInSet);
		if (bIsAlreadyInSet == false)
		{
			if (static_cast<uint32>(ContainerPerLevel.Num()) <= Depth)
			{
				ContainerPerLevel.AddDefaulted(Depth - ContainerPerLevel.Num() + 1);
			}
			ContainerPerLevel[Depth].Add(Handle);
		}
	}

	//-----------------------------------------------------------------------------
	// FRelationManager
	//-----------------------------------------------------------------------------
	FRelationManager::FRelationManager(FMassEntityManager& InEntityManager)
		: EntityManager(InEntityManager)
		, TypeManager(InEntityManager.GetTypeManager())
	{
	}

	TArray<FMassEntityHandle> FRelationManager::CreateRelationInstances(const FTypeHandle RelationTypeHandle, TArrayView<FMassEntityHandle> Subjects, TArrayView<FMassEntityHandle> Objects
		, const FRelationCreationParams& Params)
	{
		if (!ensureMsgf(RelationTypeHandle.IsValid(), TEXT("Invalid RelationTypeHandle passed to %hs"), __FUNCTION__))
		{
			return {};
		}
		if (!ensureMsgf(Subjects.Num(), TEXT("Relation needs a valid Subjects entity"))
			|| !ensureMsgf(Objects.Num(), TEXT("Relation needs a valid Objects entity"))
			// we allow number mismatch if there's a single object or subject, then we create 1-to-many relation
			|| !testableEnsureMsgf(Objects.Num() == Subjects.Num() || Objects.Num() == 1 || Subjects.Num() == 1
				, "Relation Objects count needs to match Subjects, or one of the two needs to be a single entity to broadcast across the pairs"))
		{
			return {};
		}

		FRelationData& RelationData = GetRelationDataChecked(RelationTypeHandle);

		int32 NumOfRelations = FMath::Max(Subjects.Num(), Objects.Num());
		// the broadcast side is only ever read at [0], so the compaction and every narrowing below skip it: re-viewing one
		// entity at NumOfRelations is out of bounds. The accessors capture by reference because the other side does get narrowed
		const bool bBroadcastObjects = Objects.Num() < NumOfRelations;
		const bool bBroadcastSubjects = Subjects.Num() < NumOfRelations;
		auto ObjectAt = [&Objects, bBroadcastObjects](const int32 PairIndex) 
		{
				return Objects[bBroadcastObjects ? 0 : PairIndex]; 
		};
		auto SubjectAt = [&Subjects, bBroadcastSubjects](const int32 PairIndex)
		{
				return Subjects[bBroadcastSubjects ? 0 : PairIndex]; 
		};

		for (int32 PairIndex = 0; PairIndex < NumOfRelations; )
		{
			const FMassEntityHandle Object = ObjectAt(PairIndex);
			const FMassEntityHandle Subject = SubjectAt(PairIndex);
			bool bPairValid = true;

			if (!testableEnsureMsgf(Subject.IsValid(), "Relation needs a valid Subject entity")
				|| !testableEnsureMsgf(Object.IsValid(), "Relation needs a valid Object entity"))
			{
				bPairValid = false;
			}
			if (!testableEnsureMsgf(RelationData.Traits.bHierarchical == false || Subject != Object
				, "Hierarchical relation requires the subject and object to be different"))
			{
				bPairValid = false;
			}
			if (!testableEnsureMsgf(IsSubjectOfRelation(RelationData, Subject, Object) == false
				, "Relation between the two entities already exists"))
			{
				bPairValid = false;
			}

			if (bPairValid)
			{
				++PairIndex;
			}
			else
			{
				if (PairIndex + 1 < NumOfRelations)
				{
					if (bBroadcastObjects == false)
					{
						Swap(Objects[PairIndex], Objects[NumOfRelations - 1]);
					}
					if (bBroadcastSubjects == false)
					{
						Swap(Subjects[PairIndex], Subjects[NumOfRelations - 1]);
					}
				}
				--NumOfRelations;
			}
		}

		if (NumOfRelations == 0)
		{
			return {};
		}

		// an entity in several pairs is the operator of each, collecting one role instance per pair in the opposite role's slot.
		// run after compaction, so a repeat carried only by pairs that turned out invalid is not held against the batch
		if (NumOfRelations > 1)
		{
			// deliberately coarser than the eviction: HandleRole only maintains the RoleMap for roles with
			// RequiresExternalMapping == Yes, while bExclusive is the declared cardinality regardless
			const bool bSubjectRoleExclusive = RelationData.Traits.RoleTraits[static_cast<int32>(ERelationRole::Subject)].bExclusive;
			const bool bObjectRoleExclusive = RelationData.Traits.RoleTraits[static_cast<int32>(ERelationRole::Object)].bExclusive;

			if (bSubjectRoleExclusive
				&& !testableEnsureMsgf(Relations::Private::HasRepeatedOperator(Objects, NumOfRelations) == false
					, "The same Object cannot take part in several pairs of one batch while the Subject role is exclusive"
						": each pair would destroy the relation created for the one before it"))
			{
				return {};
			}

			// a repeated Subject with distinct Objects is refused by an exclusive Object role and by the depth grouping only
			const bool bRejectRepeatedSubject = RelationData.Traits.ShouldGroupParticipantsByDepth();
			// rejecting every repeated Subject covers the repeated pair as well
			const bool bRejectRepeatedPair = RelationData.Traits.bHierarchical && bRejectRepeatedSubject == false;

			if (bObjectRoleExclusive || bRejectRepeatedSubject || bRejectRepeatedPair)
			{
				const bool bRepeatedSubject = Relations::Private::HasRepeatedOperator(Subjects, NumOfRelations);
				if (bObjectRoleExclusive
					&& !testableEnsureMsgf(bRepeatedSubject == false
						, "The same Subject cannot take part in several pairs of one batch while the Object role is exclusive"
							": each pair would destroy the relation created for the one before it"))
				{
					return {};
				}
				// batch-local only: sequential calls regroup the Subject instead of keeping the first depth
				if (bRejectRepeatedSubject
					&& !testableEnsureMsgf(bRepeatedSubject == false
						, "The same Subject cannot take part in several pairs of one depth-grouped hierarchical relation batch"
							": the grouping keeps the first depth it is given per entity"))
				{
					return {};
				}
				// the per-pair check above sees only relations recorded by earlier calls, not the first occurrence within the batch
				if (bRejectRepeatedPair && bRepeatedSubject
					&& !testableEnsureMsgf(Relations::Private::HasRepeatedPair(Subjects, Objects, NumOfRelations) == false
						, "The same Subject and Object pair cannot be listed twice in one batch of a hierarchical relation"
							": every occurrence would become a relation instance of its own"))
				{
					return {};
				}
			}

			// each check above rejects a repeated Subject or Object, which a repeated pair always has. Without them a pair listed
			// twice gets two relation entities, and destroying either one drops the role map entries of both
			if (bSubjectRoleExclusive == false && bObjectRoleExclusive == false && RelationData.Traits.bHierarchical == false
				&& !testableEnsureMsgf(Relations::Private::IsAnyPairRepeated(Subjects, Objects, NumOfRelations) == false
					, "The same Subject and Object pair cannot appear more than once in one batch"))
			{
				return {};
			}
		}

		// some pairs have been removed, we need to update the views and pretend the invalid pairs were never there
		if (bBroadcastObjects == false && NumOfRelations != Objects.Num())
		{
			Objects = MakeArrayView(&Objects[0], NumOfRelations);
		}
		if (bBroadcastSubjects == false && NumOfRelations != Subjects.Num())
		{
			Subjects = MakeArrayView(&Subjects[0], NumOfRelations);
		}

		FEntityBuilder EntityBuilder(EntityManager);
		FMassRelationFragment& RelationFragment = EntityBuilder.Add_GetRef<FMassRelationFragment>();
		TNotNull<const UScriptStruct*> RelationTypeTag = RelationTypeHandle.GetScriptStruct();
		EntityBuilder.Add(RelationTypeTag);
		for (const UScriptStruct* ElementType : Params.AdditionalRelationElements)
		{
			if (ensureMsgf(UE::Mass::IsA<FMassFragment>(ElementType) || UE::Mass::IsA<FMassTag>(ElementType)
				, TEXT("%hs: additional relation element %s is not a fragment or a tag and is skipped"), __FUNCTION__, *GetNameSafe(ElementType)))
			{
				EntityBuilder.Add(TNotNull<const UScriptStruct*>(ElementType));
			}
		}

		TSharedRef<UE::Mass::ObserverManager::FObserverLock> ObserversLock = EntityManager.GetOrMakeObserversLock();

		TArray<FMassEntityHandle> CreatedRelationEntities;
		TArray<FMassEntityHandle> RelationEntitiesToDestroy;

		for (int32 PairIndex = 0; PairIndex < NumOfRelations; ++PairIndex)
		{
			const FMassEntityHandle Object = ObjectAt(PairIndex);
			const FMassEntityHandle Subject = SubjectAt(PairIndex);

			RelationFragment.Subject = Subject;
			RelationFragment.Object = Object;

			const FMassEntityHandle RelationEntityHandle = EntityBuilder.CommitAndReprepare();
			if (!testableEnsureMsgf(RelationEntityHandle.IsValid()
				, "EntityBuilder failed to create a valid entity handle and is now latched in the Invalid state, "
					"so no subsequent relation pair can succeed either"))
			{
				break;
			}
			CreatedRelationEntities.Add(RelationEntityHandle);

			Relations::Private::AddRoleInstance(EntityManager, RelationData, Subject, Object, RelationEntityHandle, RelationEntitiesToDestroy);
		}

		if (RelationEntitiesToDestroy.Num())
		{
			EntityManager.Defer().DestroyEntities(MoveTemp(RelationEntitiesToDestroy));
		}

		if (CreatedRelationEntities.Num() == 0)
		{
			return {};
		}
		// commits succeed in pair order, so on an early break we narrow to the pairs that did get a
		// relation entity, keeping the element-adding and grouping below in sync
		if (CreatedRelationEntities.Num() != NumOfRelations)
		{
			NumOfRelations = CreatedRelationEntities.Num();
			if (bBroadcastObjects == false)
			{
				Objects = MakeArrayView(&Objects[0], NumOfRelations);
			}
			if (bBroadcastSubjects == false)
			{
				Subjects = MakeArrayView(&Subjects[0], NumOfRelations);
			}
		}

		TNotNull<const UScriptStruct*> SubjectElement = RelationData.Traits.RoleTraits[static_cast<int32>(ERelationRole::Subject)].Element
			? TNotNull<const UScriptStruct*>(RelationData.Traits.RoleTraits[static_cast<int32>(ERelationRole::Subject)].Element)
			: RelationTypeTag;
		TNotNull<const UScriptStruct*> ObjectElement = RelationData.Traits.RoleTraits[static_cast<int32>(ERelationRole::Object)].Element
			? TNotNull<const UScriptStruct*>(RelationData.Traits.RoleTraits[static_cast<int32>(ERelationRole::Object)].Element)
			: RelationTypeTag;

		// a role's element and its additional elements are added in one composition change. Entities that hold some of them already
		// only get the rest
		using FRoleElements = TArray<const UScriptStruct*, TInlineAllocator<8>>;
		auto GatherRoleElements = [](TNotNull<const UScriptStruct*> RoleElement, TConstArrayView<const UScriptStruct*> AdditionalElements)
		{
			FRoleElements Elements;
			Elements.Add(RoleElement);
			for (const UScriptStruct* ElementType : AdditionalElements)
			{
				if (ensureMsgf(UE::Mass::IsA<FMassFragment>(ElementType) || UE::Mass::IsA<FMassTag>(ElementType)
					, TEXT("CreateRelationInstances: additional role element %s is not a fragment or a tag and is skipped"), *GetNameSafe(ElementType)))
				{
					Elements.AddUnique(ElementType);
				}
			}
			return Elements;
		};
		const FRoleElements SubjectElements = GatherRoleElements(SubjectElement, Params.AdditionalSubjectElements);
		const FRoleElements ObjectElements = GatherRoleElements(ObjectElement, Params.AdditionalObjectElements);

		if (EntityManager.RequiresDeferredCommands())
		{
			if (SubjectElements == ObjectElements)
			{
				if (!SubjectElements.IsEmpty())
				{
					TUniquePtr<FMassCommandAddElementList> ElementAddingCommand = MakeUnique<FMassCommandAddElementList>(SubjectElements);
					ElementAddingCommand->Add(Subjects);
					ElementAddingCommand->Add(Objects);
					EntityManager.Defer().PushUniqueCommand(MoveTemp(ElementAddingCommand));
				}
			}
			else
			{
				if (!SubjectElements.IsEmpty())
				{
					TUniquePtr<FMassCommandAddElementList> ElementAddingCommand = MakeUnique<FMassCommandAddElementList>(SubjectElements);
					ElementAddingCommand->Add(Subjects);
					EntityManager.Defer().PushUniqueCommand(MoveTemp(ElementAddingCommand));
				}
				if (!ObjectElements.IsEmpty())
				{
					TUniquePtr<FMassCommandAddElementList> ElementAddingCommand = MakeUnique<FMassCommandAddElementList>(ObjectElements);
					ElementAddingCommand->Add(Objects);
					EntityManager.Defer().PushUniqueCommand(MoveTemp(ElementAddingCommand));
				}
			}
		}
		else
		{
			Relations::Private::BatchAddElementsToEntities(EntityManager, Objects, ObjectElements);
			Relations::Private::BatchAddElementsToEntities(EntityManager, Subjects, SubjectElements);
		}

		if (RelationData.Traits.ShouldGroupParticipantsByDepth())
		{
			FHierarchyEntitiesContainer SubSubjects;
			uint32 MinDepth = static_cast<uint32>(-1);

			for (int32 PairIndex = 0; PairIndex < NumOfRelations; ++PairIndex)
			{
				const FMassEntityHandle Object = ObjectAt(PairIndex);
				const FMassEntityHandle Subject = SubjectAt(PairIndex);

				FArchetypeGroupHandle ObjectsGroup = EntityManager.GetGroupForEntity(Object, RelationData.Traits.RegisteredGroupType);
				if (ObjectsGroup.IsValid() == false)
				{
					ObjectsGroup = FArchetypeGroupHandle(RelationData.Traits.RegisteredGroupType, 0);
				}

				const uint32 StartingDepth = ObjectsGroup.GetGroupID();
				MinDepth = FMath::Min(StartingDepth, MinDepth);

				SubSubjects.StoreUnique(StartingDepth, Object);
				SubSubjects.StoreUnique(StartingDepth + 1, Subject);

				GatherHierarchy(RelationData, Subject, SubSubjects, StartingDepth + 2);
			}

			if (EntityManager.RequiresDeferredCommands())
			{
				// StartingDepth above comes from GetGroupForEntity, which cannot see groupings still pending in a command buffer,
				// so relating C under B right after B was related under A in this window files C one level too shallow.
				for (uint32 Depth = MinDepth; Depth < SubSubjects.Num(); ++Depth)
				{
					FArchetypeGroupHandle GroupHandle(RelationData.Traits.RegisteredGroupType, Depth);

					EntityManager.Defer().PushCommand<UE::Mass::Command::FGroupEntities>(GroupHandle, MoveTemp(SubSubjects[Depth]));
				}
			}
			else
			{
				for (uint32 Depth = MinDepth; Depth < SubSubjects.Num(); ++Depth)
				{
					FArchetypeGroupHandle GroupHandle(RelationData.Traits.RegisteredGroupType, Depth);

					TArray<FMassArchetypeEntityCollection> CollectionsAtLevel;
					UE::Mass::Utils::CreateEntityCollections(EntityManager, SubSubjects[Depth]
						, FMassArchetypeEntityCollection::EDuplicatesHandling::FoldDuplicates
						, CollectionsAtLevel);

					EntityManager.BatchGroupEntities(GroupHandle, CollectionsAtLevel);
				}
			}
		}

		return CreatedRelationEntities;
	}

	FMassEntityHandle FRelationManager::FindRelationInstance(const FTypeHandle RelationTypeHandle, const FMassEntityHandle Subject, const FMassEntityHandle Object) const
	{
		const FRelationData* RelationData = GetRelationData(RelationTypeHandle);
		return RelationData ? Relations::Private::FindRelationEntity(EntityManager, *RelationData, Subject, Object) : FMassEntityHandle();
	}

	bool FRelationManager::DestroyRelationInstance(const FTypeHandle RelationTypeHandle, const FMassEntityHandle Subject, const FMassEntityHandle Object)
	{
		const FRelationData& RelationData = GetRelationDataChecked(RelationTypeHandle);
		ensure(RelationData.Traits.RoleTraits[0].RequiresExternalMapping != EExternalMappingRequired::No
			|| RelationData.Traits.RoleTraits[1].RequiresExternalMapping != EExternalMappingRequired::No);

		const FMassEntityHandle RelationEntityHandle = Relations::Private::FindRelationEntity(EntityManager, RelationData, Subject, Object);
		if (RelationEntityHandle.IsValid())
		{
			EntityManager.DestroyEntity(RelationEntityHandle);
			return true;
		}
		return false;
	}

	int32 FRelationManager::DestroyRelationInstances(const FTypeHandle RelationTypeHandle, TConstArrayView<FMassEntityHandle> Subjects
		, TConstArrayView<FMassEntityHandle> Objects, TBitArray<>* OutDestroyed)
	{
		check(Subjects.Num() == Objects.Num());
		// deferring would report pairs as destroyed before they are, so callers that can't mutate synchronously go through Defer()
		testableCheckfReturn(EntityManager.RequiresDeferredCommands() == false, return 0
			, "Synchronous API function %hs called off the game thread or during mass processing. Use asynchronous API instead.", __FUNCTION__);
		FRelationData& RelationData = GetRelationDataChecked(RelationTypeHandle);
		ensure(RelationData.Traits.RoleTraits[0].RequiresExternalMapping != EExternalMappingRequired::No
			|| RelationData.Traits.RoleTraits[1].RequiresExternalMapping != EExternalMappingRequired::No);

		if (OutDestroyed)
		{
			OutDestroyed->Init(false, Subjects.Num());
		}

		// every pair is looked up before any is dropped from the role map, so a pair listed twice finds the same entity twice
		FMemMark Mark(FMemStack::Get());
		TArray<FMassEntityHandle, TInlineAllocator<16, TMemStackAllocator<>>> RelationEntities;
		TArray<int32, TInlineAllocator<16, TMemStackAllocator<>>> RelationIndices;
		TArray<FMassEntityHandle, TInlineAllocator<32, TMemStackAllocator<>>> Participants;
		// every pair may name a relation, so the arrays are sized for all of them up front. Unused room is released with the mark.
		RelationEntities.Reserve(Subjects.Num());
		RelationIndices.Reserve(Subjects.Num());
		Participants.Reserve(2 * Subjects.Num());
		for (int32 PairIndex = 0; PairIndex < Subjects.Num(); ++PairIndex)
		{
			const FMassEntityHandle RelationEntityHandle = Relations::Private::FindRelationEntity(EntityManager, RelationData
				, Subjects[PairIndex], Objects[PairIndex]);
			if (RelationEntityHandle.IsValid())
			{
				RelationEntities.Add(RelationEntityHandle);
				RelationIndices.Add(RelationEntityHandle.Index);
				Participants.Add(Subjects[PairIndex]);
				Participants.Add(Objects[PairIndex]);
				if (OutDestroyed)
				{
					(*OutDestroyed)[PairIndex] = true;
				}
			}
		}
		return Relations::Private::DestroyRelationEntities(EntityManager, RelationData, RelationEntities, RelationIndices, Participants);
	}

	int32 FRelationManager::DestroyRelationEntities(const FTypeHandle RelationTypeHandle, TConstArrayView<FMassEntityHandle> RelationEntities
		, TBitArray<>* OutDestroyed)
	{
		testableCheckfReturn(EntityManager.RequiresDeferredCommands() == false, return 0
			, "Synchronous API function %hs called off the game thread or during mass processing. Use asynchronous API instead.", __FUNCTION__);
		FRelationData& RelationData = GetRelationDataChecked(RelationTypeHandle);

		if (OutDestroyed)
		{
			OutDestroyed->Init(false, RelationEntities.Num());
		}

		FMemMark Mark(FMemStack::Get());
		TArray<FMassEntityHandle, TInlineAllocator<16, TMemStackAllocator<>>> Destroyed;
		TArray<int32, TInlineAllocator<16, TMemStackAllocator<>>> RelationIndices;
		TArray<FMassEntityHandle, TInlineAllocator<32, TMemStackAllocator<>>> Participants;
		// every handle may be a live relation, so the arrays are sized for all of them up front. Unused room is released with the mark.
		Destroyed.Reserve(RelationEntities.Num());
		RelationIndices.Reserve(RelationEntities.Num());
		Participants.Reserve(2 * RelationEntities.Num());
		for (int32 EntityIndex = 0; EntityIndex < RelationEntities.Num(); ++EntityIndex)
		{
			// a handle that's gone, or a relation entity that isn't built yet, has no fragment
			if (const FMassRelationFragment* RelationFragment = EntityManager.GetFragmentDataPtr<FMassRelationFragment>(RelationEntities[EntityIndex]))
			{
				Destroyed.Add(RelationEntities[EntityIndex]);
				RelationIndices.Add(RelationEntities[EntityIndex].Index);
				Participants.Add(RelationFragment->Subject);
				Participants.Add(RelationFragment->Object);
				if (OutDestroyed)
				{
					(*OutDestroyed)[EntityIndex] = true;
				}
			}
		}
		return Relations::Private::DestroyRelationEntities(EntityManager, RelationData, Destroyed, RelationIndices, Participants);
	}

	bool FRelationManager::DestroyRelationInstance(const FMassRelationRoleInstanceHandle RelationHandle) const
	{
		const FMassEntityHandle RelationEntityHandle = RelationHandle.GetRelationEntityHandle(EntityManager);
		if (RelationEntityHandle.IsValid())
		{
			EntityManager.DestroyEntity(RelationEntityHandle);
			return true;
		}
		return false;
	}

	TArray<FMassEntityHandle> FRelationManager::GetRelationSubjects(const FRelationData& RelationData, const FMassEntityHandle ObjectEntity) const
	{
		return RelationData.GetParticipants(EntityManager, ObjectEntity, ERelationRole::Subject);
	}

	TArray<FMassEntityHandle> FRelationManager::GetRelationObjects(const FRelationData& RelationData, const FMassEntityHandle SubjectEntity) const
	{
		return RelationData.GetParticipants(EntityManager, SubjectEntity, ERelationRole::Object);
	}

	void FRelationManager::ForEachRelationSubject(const FTypeHandle RelationTypeHandle, const FMassEntityHandle ObjectEntity,
		TFunctionRef<void(FMassEntityHandle)> Callback) const
	{
		const FRelationData& RelationData = GetRelationDataChecked(RelationTypeHandle);
		RelationData.ForEachParticipant(EntityManager, ObjectEntity, ERelationRole::Subject, Callback);
	}

	void FRelationManager::ForEachRelationObject(const FTypeHandle RelationTypeHandle, const FMassEntityHandle SubjectEntity,
		TFunctionRef<void(FMassEntityHandle)> Callback) const
	{
		const FRelationData& RelationData = GetRelationDataChecked(RelationTypeHandle);
		RelationData.ForEachParticipant(EntityManager, SubjectEntity, ERelationRole::Object, Callback);
	}

	bool FRelationManager::HasRelationSubjects(const FTypeHandle RelationTypeHandle, const FMassEntityHandle ObjectEntity) const
	{
		const FRelationData& RelationData = GetRelationDataChecked(RelationTypeHandle);
		return RelationData.HasParticipants(EntityManager, ObjectEntity, ERelationRole::Subject);
	}

	bool FRelationManager::HasRelationObjects(const FTypeHandle RelationTypeHandle, const FMassEntityHandle SubjectEntity) const
	{
		const FRelationData& RelationData = GetRelationDataChecked(RelationTypeHandle);
		return RelationData.HasParticipants(EntityManager, SubjectEntity, ERelationRole::Object);
	}

	void FRelationManager::GatherHierarchy(const FRelationData& RelationData, const FMassEntityHandle SubjectHandle, FHierarchyEntitiesContainer& SubSubjects, const uint32 Depth) const
	{
		// getting subject's subjects
		TArray<FMassEntityHandle> LocalSubjects = GetRelationSubjects(RelationData, SubjectHandle);

		if (LocalSubjects.Num() > 0)
		{
			// this call will store the handles in LocalSubjects, but only the ones that have not been
			// stored earlier. This prevents the function getting stuck due to cycles.
			SubSubjects.StoreUnique(Depth, LocalSubjects);
			for (const FMassEntityHandle& SubSubjectHandle : LocalSubjects)
			{
				GatherHierarchy(RelationData, SubSubjectHandle, SubSubjects, Depth + 1);
			}
		}
	}

	void FRelationManager::GetRelationEntities(TConstArrayView<FMassRelationRoleInstanceHandle> RelationEntitiesContainer, TArray<FMassEntityHandle>& InOutEntityHandles) const
	{
		// with slack, since callers append to or reuse one array across a loop
		InOutEntityHandles.ReserveWithSlack(RelationEntitiesContainer.Num() + InOutEntityHandles.Num());
		for (const FMassRelationRoleInstanceHandle& Handle : RelationEntitiesContainer)
		{
			InOutEntityHandles.Add(Handle.GetRelationEntityHandle(EntityManager));
		}
	}

	TArray<FMassEntityHandle> FRelationManager::GetRelationEntities(TConstArrayView<FMassRelationRoleInstanceHandle> RelationEntitiesContainer) const
	{
		TArray<FMassEntityHandle> EntityHandles;
		EntityHandles.Reserve(RelationEntitiesContainer.Num());
		GetRelationEntities(RelationEntitiesContainer, EntityHandles);
		return EntityHandles;
	}

	void FRelationManager::GetRoleEntities(TConstArrayView<FMassRelationRoleInstanceHandle> RelationEntitiesContainer, TArray<FMassEntityHandle>& InOutEntityHandles) const
	{
		// with slack, since callers reuse one array across a loop
		InOutEntityHandles.ReserveWithSlack(RelationEntitiesContainer.Num() + InOutEntityHandles.Num());
		for (const FMassRelationRoleInstanceHandle& Handle : RelationEntitiesContainer)
		{
			InOutEntityHandles.Add(Handle.GetRoleEntityHandle(EntityManager));
		}
	}

	TArray<FMassEntityHandle> FRelationManager::GetRoleEntities(TConstArrayView<FMassRelationRoleInstanceHandle> RelationEntitiesContainer) const
	{
		TArray<FMassEntityHandle> EntityHandles;
		EntityHandles.Reserve(RelationEntitiesContainer.Num());
		GetRoleEntities(RelationEntitiesContainer, EntityHandles);
		return EntityHandles;
	}

	FRelationData& FRelationManager::CreateRelationData(const FTypeHandle RelationTypeHandle)
	{
		FRelationData* RelationData = RelationsDataMap.Find(RelationTypeHandle);
		if (ensureMsgf(RelationData == nullptr
			, TEXT("%hs: relation of type %s already registered"), __FUNCTION__, *RelationTypeHandle.GetFName().ToString()))
		{
			FRelationTypeTraits Traits = TypeManager.GetRelationTypeChecked(RelationTypeHandle);

			// @todo we should check every role's traits and see if RequiresExternalMapping == EExternalMappingRequired::No,
			// and if so, make sure all the other required bits are provided (like "other role getter").

			RelationData = &RelationsDataMap.Add(RelationTypeHandle, Traits);
		}

		return *RelationData;
	}

	bool FRelationManager::IsSubjectOfRelation(const FTypeHandle RelationTypeHandle, const FMassEntityHandle Subject, const FMassEntityHandle Object) const
	{
		check(RelationTypeHandle.IsValid());
		if (const FRelationData* RelationData = GetRelationData(RelationTypeHandle))
		{
			return IsSubjectOfRelation(*RelationData, Subject, Object);
		}
		return false;
	}

	bool FRelationManager::IsSubjectOfRelation(const FRelationData& RelationData, const FMassEntityHandle Subject, const FMassEntityHandle Object) const
	{
		SCOPE_CYCLE_COUNTER(STAT_Mass_IsSubject);

		// the shared lookup tells a destroyed Object's entry apart from whichever entity reused its index. A relation whose creation waits
		// for the commands to be flushed counts, so the same pair isn't created twice before the flush. So does an entry whose relation
		// was destroyed under an observer lock, until the lock's release cleans it up
		bool bPending = false;
		return Subject != Object
			&& Subject.IsValid()
			&& Object.IsValid()
			&& (Relations::Private::FindRelationEntity(EntityManager, RelationData, Subject, Object, &bPending).IsValid() || bPending);
	}

	bool FRelationManager::IsSubjectOfRelationRecursive(const FTypeHandle RelationTypeHandle, const FMassEntityHandle Subject, const FMassEntityHandle Object) const
	{
		check(RelationTypeHandle.IsValid());
		if (const FRelationData* RelationData = GetRelationData(RelationTypeHandle))
		{
			return IsSubjectOfRelationRecursive(*RelationData, Subject, Object);
		}
		return false;
	}

	bool FRelationManager::IsSubjectOfRelationRecursive(const FRelationData& RelationData, const FMassEntityHandle Subject, const FMassEntityHandle Object) const
	{
		// @todo the function can be optimized based on information whether Subject or Object is exclusive. If both are, it can be optimized even further.
		// for now naive implementation
		SCOPE_CYCLE_COUNTER(STAT_Mass_IsSubjectRecursive);

		if (Subject != Object
			&& Subject.IsValid()
			&& Object.IsValid())
		{
			TArray<FMassEntityHandle> Subjects;
			TArray<FMassEntityHandle> Objects;
			Subjects.Add(Subject);

			constexpr int32 IterationsLimit = 64;
			for (int32 SubjectIndex = 0; SubjectIndex < Subjects.Num() && ensure(SubjectIndex < IterationsLimit); ++SubjectIndex)
			{
				if (const FRelationData::FRelationInstanceData* SubjectData = RelationData.RoleMap.Find(Subjects[SubjectIndex]))
				{
					GetRoleEntities((*SubjectData)[static_cast<int32>(ERelationRole::Object)], Objects);

					if (Objects.Find(Object) != INDEX_NONE)
					{
						return true;
					}

					for (const FMassEntityHandle& ObjectHandle : Objects)
					{
						Subjects.AddUnique(ObjectHandle);
					}
					Objects.Reset();
				}
			}
		}

		return false;
	}

	void FRelationManager::OnRelationTypeRegistered(const FTypeHandle InRegisteredTypeHandle, const FRelationTypeTraits& RelationTypeTraits)
	{
		FRelationData& RelationData = CreateRelationData(InRegisteredTypeHandle);
		ensureMsgf(RelationData.Traits.ShouldGroupParticipantsByDepth() == false || RelationData.Traits.RegisteredGroupType.IsValid()
			, TEXT("Relationships grouping their participants by hierarchy depth need a valid registered group type. Failed by relationship %s")
			, *RelationData.Traits.GetFName().ToString());

		TArray<TSubclassOf<UMassRelationObserver>> ObserversToCreate =
		{
			RelationTypeTraits.RelationEntityCreationObserverClass.Get()
			, RelationTypeTraits.RelationEntityDestructionObserverClass.Get()
			, UMassRelationEntityGuardDog::StaticClass()
		};

		if (RelationTypeTraits.SubjectEntityDestructionObserverClass.Get() == UMassRelationRoleDestruction::StaticClass()
			&& RelationTypeTraits.ObjectEntityDestructionObserverClass.Get() == UMassRelationRoleDestruction::StaticClass())
		{
			UMassRelationRoleDestruction::AddObserverInstances(EntityManager.GetObserverManager(), InRegisteredTypeHandle, RelationData.Traits);
		}
		else
		{
			ObserversToCreate.Add(RelationTypeTraits.SubjectEntityDestructionObserverClass.Get());
			ObserversToCreate.Add(RelationTypeTraits.ObjectEntityDestructionObserverClass.Get());
		}

		for (const TSubclassOf<UMassRelationObserver>& ObserverClass : ObserversToCreate)
		{
			if (ObserverClass)
			{
				UMassRelationObserver* ObserverProcessor = NewObject<UMassRelationObserver>(EntityManager.GetOwner(), ObserverClass);
				if (ObserverProcessor->ConfigureRelationObserver(InRegisteredTypeHandle, RelationData.Traits))
				{
					EntityManager.GetObserverManager().AddObserverInstance(ObserverProcessor);
				}
			}
		}
	}
} // namespace UE::Mass

#undef WITH_RELATIONSHIP_VALIDATION
