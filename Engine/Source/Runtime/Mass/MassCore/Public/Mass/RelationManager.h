// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "UObject/Class.h"
#include "Mass/TypeManager.h"
#include "Mass/EntityHandle.h"
#include "Mass/EntityRelations.h"

#define UE_API MASSCORE_API

struct FMassDebugger;
struct FMassEntityHandle;
struct FMassEntityManager;
struct FMassExecutionContext;

namespace UE::Mass
{
	struct FTypeRegistry;
	struct FRelationManager;

	/** The optional settings of FRelationManager::CreateRelationInstances. */
	struct FRelationCreationParams
	{
		/**
		 * Fragments and tags every created relation entity gets on top of the relation fragment and the relation tag, so it is
		 * created directly in its final archetype. The fragments are default constructed.
		 */
		TConstArrayView<const UScriptStruct*> AdditionalRelationElements;
		/**
		 * Fragments and tags every subject of a created relation gets, in the same composition change as its role element. The
		 * fragments are default constructed.
		 */
		TConstArrayView<const UScriptStruct*> AdditionalSubjectElements;
		/** The same for every object of a created relation. */
		TConstArrayView<const UScriptStruct*> AdditionalObjectElements;
	};

	struct FRelationData
	{
		FRelationData(const FRelationTypeTraits& InTraits);

		const FRelationTypeTraits Traits;

		struct FRelationInstanceData
		{
			TStaticArray<TArray<FMassRelationRoleInstanceHandle>, static_cast<uint32>(ERelationRole::MAX)> RelationEntityContainers;

			bool IsEmpty() const
			{
				bool bIsEmpty = true;
				for (const TArray<FMassRelationRoleInstanceHandle>& Container : RelationEntityContainers)
				{
					bIsEmpty = bIsEmpty && Container.IsEmpty();
				}
				return bIsEmpty;
			}

			TArray<FMassRelationRoleInstanceHandle>& operator[](const int32 Index)
			{
				return RelationEntityContainers[Index];
			}

			const TArray<FMassRelationRoleInstanceHandle>& operator[](const int32 Index) const
			{
				return RelationEntityContainers[Index];
			}

			TArray<FMassRelationRoleInstanceHandle>& operator[](const ERelationRole Index)
			{
				return (*this)[static_cast<int32>(Index)];
			}

			const TArray<FMassRelationRoleInstanceHandle>& operator[](const ERelationRole Index) const
			{
				return (*this)[static_cast<int32>(Index)];
			}
		};
		TMap<FMassEntityHandle, FRelationInstanceData> RoleMap;

		TArray<FMassEntityHandle> GetParticipants(const FMassEntityManager& EntityManager, const FMassEntityHandle RoleEntity, ERelationRole QueriedRole) const;

		/** Returns true if RoleEntity has at least one valid participant in the queried role. No allocation. */
		bool HasParticipants(const FMassEntityManager& EntityManager, FMassEntityHandle RoleEntity, ERelationRole QueriedRole) const;

		/**
		 * Callback-based enumeration of participants. Same iteration as GetParticipants but invokes a callback per valid entity instead of building a TArray.
		 * Iterates RoleEntity's RoleMap array in place, so Callback must not create or destroy relation instances of this type,
		 * or destroy their participants: either can reallocate the array or remove RoleEntity's entry and free it.
		 */
		void ForEachParticipant(const FMassEntityManager& EntityManager, FMassEntityHandle RoleEntity,
			ERelationRole QueriedRole, TFunctionRef<void(FMassEntityHandle)> Callback) const;
	};


	struct FRelationManager
	{
		friend struct ::FMassDebugger;

		UE_API explicit FRelationManager(FMassEntityManager& EntityManager);

		template<UE::Mass::CRelation T>
		FMassEntityHandle CreateRelationInstance(FMassEntityHandle Subject, FMassEntityHandle Object);
		FMassEntityHandle CreateRelationInstance(const FTypeHandle RelationTypeHandle, FMassEntityHandle Subject, FMassEntityHandle Object);

		/** Creates a relation type handle with RelationType, and calls the other CreateRelationInstances implementation */
		TArray<FMassEntityHandle> CreateRelationInstances(TNotNull<const UScriptStruct*> RelationType, TArrayView<FMassEntityHandle> Subjects, TArrayView<FMassEntityHandle> Objects
			, const FRelationCreationParams& Params = {});

		/**
		 * Creates valid relation instances of type RelationTypeHandle, binding Subjects and Objects
		 * Note that the input arrays can have their order modified by the function, all the relation pairs that are not valid, are moved to the back of the arrays
		 * The number of elements in Subjects and Objects must match, or one of the two must hold a single entity, which is then
		 * broadcast across every pair. A single-entity array is only ever read at index 0, so the invalid-pair reordering
		 * described above leaves it untouched.
		 * Within one batch an entity may only take part in several pairs when the role it accumulates - the opposite one - is
		 * non-exclusive, and never on the Subject side of a depth-grouped hierarchical relation. Such a batch is rejected whole rather than
		 * letting each pair destroy the relation created for the one before it, and broadcasting counts as repeating.
		 * The check is batch-local by design, so sequential calls still reparent.
		 * A hierarchical relation also rejects, whole, a batch that lists the same valid pair twice.
		 * A non-hierarchical relation with both roles non-exclusive does not detect that:
		 * the duplicate check is per-pair against already-committed state, and produces a relation instance per occurrence
		 * rather than the ensure a second call would give.
		 * The creation runs under an observers lock.
		 * When this call holds the last reference to it, the release on return can flush the whole Defer() buffer,
		 * @see FMassEntityManager::GetOrMakeObserversLock, so commands the caller queued before the call may execute before it returns.
		 * That flush, when it happens, also applies the exclusive-role eviction's destroy;
		 * otherwise, including while the caller holds an observers lock or a creation context, the destroy stays pending in Defer().
		 * @return one handle per created pair, in pair order. Pair order reflects the invalid-pair reordering above, so entry i
		 *         binds Subjects[i] and Objects[i] as the caller's arrays read back after the call, index 0 for a broadcast side.
		 *         Shorter than the surviving pair count when entity reservation fails part-way, which stops the run and leaves
		 *         the pairs already wired in place; empty if nothing was created.
		 * @param Params the additional elements, see FRelationCreationParams.
		 */
		UE_API TArray<FMassEntityHandle> CreateRelationInstances(const FTypeHandle RelationTypeHandle, TArrayView<FMassEntityHandle> Subjects, TArrayView<FMassEntityHandle> Objects
			, const FRelationCreationParams& Params = {});

		UE_API bool DestroyRelationInstance(const FTypeHandle RelationTypeHandle, const FMassEntityHandle Subject, const FMassEntityHandle Object);
		UE_API bool DestroyRelationInstance(FMassRelationRoleInstanceHandle RelationHandle) const;

		/**
		 * Returns the relation entity of type RelationTypeHandle binding Subject and Object, or an invalid handle if there's none. Under a
		 * Custom destruction policy a destroyed Object's entries stay, and this doesn't match one to an entity that reused its index.
		 */
		UE_API FMassEntityHandle FindRelationInstance(const FTypeHandle RelationTypeHandle, const FMassEntityHandle Subject, const FMassEntityHandle Object) const;

		/**
		 * Destroys the relation instances of type RelationTypeHandle that bind Subjects[i] and Objects[i]. This is synchronous API, like
		 * DestroyRelationInstance, so it can't be called off the game thread or during mass processing. The relation entities are
		 * destroyed in one batch when entity data can be changed synchronously, and one at a time under an observer lock that can't
		 * deliver removals before the data goes.
		 * The number of elements in Subjects and Objects must match. A pair without a relation instance is skipped, and a pair listed
		 * more than once destroys its relation instance once.
		 * @param OutDestroyed when given, holds one bit per pair afterwards, set when the pair had a relation instance.
		 * @return the number of pairs that had a relation instance.
		 */
		UE_API int32 DestroyRelationInstances(const FTypeHandle RelationTypeHandle, TConstArrayView<FMassEntityHandle> Subjects
			, TConstArrayView<FMassEntityHandle> Objects, TBitArray<>* OutDestroyed = nullptr);

		/**
		* Destroys the given relation entities of type RelationTypeHandle, for a caller that already holds them, which saves looking up
		* each pair. The same synchronous rules as DestroyRelationInstances apply. A handle that's gone, or a relation entity that isn't
		* built yet, is skipped, and one listed more than once is destroyed once. Every entity has to be a relation of RelationTypeHandle.
		* @param OutDestroyed when given, holds one bit per entity afterwards, set when it was destroyed.
		* @return the number of entities destroyed, counting a repeated one each time.
		*/
		UE_API int32 DestroyRelationEntities(const FTypeHandle RelationTypeHandle, TConstArrayView<FMassEntityHandle> RelationEntities
			, TBitArray<>* OutDestroyed = nullptr);

		/** Fetch all the entities that are "subjects" in instances of the given relation type, where ObjectEntity is the "object" of the relation */
		[[nodiscard]] TArray<FMassEntityHandle> GetRelationSubjects(TNotNull<const UScriptStruct*> RelationType, const FMassEntityHandle ObjectEntity) const;
		[[nodiscard]] TArray<FMassEntityHandle> GetRelationSubjects(const FTypeHandle RelationTypeHandle, const FMassEntityHandle ObjectEntity) const;

		/** Fetch all the entities that are "objects" in instances of the given relation type, where SubjectEntity is the "subject" of the relation */
		[[nodiscard]] TArray<FMassEntityHandle> GetRelationObjects(TNotNull<const UScriptStruct*> RelationType, const FMassEntityHandle SubjectEntity) const;
		[[nodiscard]] TArray<FMassEntityHandle> GetRelationObjects(const FTypeHandle RelationTypeHandle, const FMassEntityHandle SubjectEntity) const;

		[[nodiscard]] TArray<FMassEntityHandle> GetRelationEntities(TConstArrayView<FMassRelationRoleInstanceHandle> RelationEntitiesContainer) const;
		void GetRelationEntities(TConstArrayView<FMassRelationRoleInstanceHandle> RelationEntitiesContainer, TArray<FMassEntityHandle>& InOutEntityHandles) const;
		[[nodiscard]] TArray<FMassEntityHandle> GetRoleEntities(TConstArrayView<FMassRelationRoleInstanceHandle> RelationEntitiesContainer) const;
		void GetRoleEntities(TConstArrayView<FMassRelationRoleInstanceHandle> RelationEntitiesContainer, TArray<FMassEntityHandle>& InOutEntityHandles) const;

		FTypeHandle GetRelationTypeHandle(TNotNull<const UScriptStruct*> RelationType) const;

		/**
		 * Callback-based enumeration of subjects for a given object in a relation. Zero allocation.
		 * Callback is bound by FRelationData::ForEachParticipant's reentrancy contract.
		 */
		UE_API void ForEachRelationSubject(const FTypeHandle RelationTypeHandle, FMassEntityHandle ObjectEntity,
			TFunctionRef<void(FMassEntityHandle)> Callback) const;

		/**
		 * Callback-based enumeration of objects for a given subject in a relation. Zero allocation.
		 * Callback is bound by FRelationData::ForEachParticipant's reentrancy contract.
		 */
		UE_API void ForEachRelationObject(const FTypeHandle RelationTypeHandle, FMassEntityHandle SubjectEntity,
			TFunctionRef<void(FMassEntityHandle)> Callback) const;

		/** Returns true if ObjectEntity has at least one subject in this relation type. No allocation. */
		UE_API bool HasRelationSubjects(const FTypeHandle RelationTypeHandle, FMassEntityHandle ObjectEntity) const;

		/** Returns true if SubjectEntity has at least one object in this relation type. No allocation. */
		UE_API bool HasRelationObjects(const FTypeHandle RelationTypeHandle, FMassEntityHandle SubjectEntity) const;

		UE_API bool IsSubjectOfRelation(const FTypeHandle RelationTypeHandle, const FMassEntityHandle Subject, const FMassEntityHandle Object) const;
		UE_API bool IsSubjectOfRelation(const FRelationData& RelationDataInstance, const FMassEntityHandle Subject, const FMassEntityHandle Object) const;
		UE_API bool IsSubjectOfRelationRecursive(const FTypeHandle RelationTypeHandle, const FMassEntityHandle Subject, const FMassEntityHandle Object) const;
		UE_API bool IsSubjectOfRelationRecursive(const FRelationData& RelationDataInstance, const FMassEntityHandle Subject, const FMassEntityHandle Object) const;


		void OnRelationTypeRegistered(const FTypeHandle RegisteredTypeHandle, const FRelationTypeTraits& RelationTypeTraits);

		const FRelationData& GetRelationDataChecked(const FTypeHandle RelationTypeHandle) const;
		FRelationData& GetRelationDataChecked(const FTypeHandle RelationTypeHandle);

	protected:

		FRelationData& CreateRelationData(const FTypeHandle RelationTypeHandle);

		UE_API TArray<FMassEntityHandle> GetRelationObjects(const FRelationData& RelationData, const FMassEntityHandle SubjectEntity) const;
		UE_API TArray<FMassEntityHandle> GetRelationSubjects(const FRelationData& RelationData, const FMassEntityHandle ObjectEntity) const;

		const FRelationData* GetRelationData(const FTypeHandle RelationTypeHandle) const;

		struct FHierarchyEntitiesContainer
		{
			void StoreUnique(const uint32 Depth, TArray<FMassEntityHandle>& InOutArray);
			void StoreUnique(const uint32 Depth, FMassEntityHandle Handle);

			TArray<FMassEntityHandle>& operator[](const uint32 Depth)
			{
				return ContainerPerLevel[Depth];
			}
			const TArray<FMassEntityHandle>& operator[](const uint32 Depth) const
			{
				return ContainerPerLevel[Depth];
			}

			uint32 Num() const
			{
				return static_cast<uint32>(ContainerPerLevel.Num());
			}
		protected:
			TArray<TArray<FMassEntityHandle>> ContainerPerLevel;
			TSet<FMassEntityHandle> ExistingElements;
		};

		void GatherHierarchy(const FRelationData& RelationData, const FMassEntityHandle SubjectHandle, FHierarchyEntitiesContainer& SubSubjects, uint32 Depth = 0) const;

		FMassEntityManager& EntityManager;
		const FTypeManager& TypeManager;

		TMap<FTypeHandle, FRelationData> RelationsDataMap;
	};

	//-----------------------------------------------------------------------------
	// INLINES
	//-----------------------------------------------------------------------------
	template<UE::Mass::CRelation T>
	FMassEntityHandle FRelationManager::CreateRelationInstance(FMassEntityHandle Subject, FMassEntityHandle Object)
	{
		TArray<FMassEntityHandle> CreatedRelationshipEntities = CreateRelationInstances(T::StaticStruct(), TArrayView<FMassEntityHandle>(&Subject, 1), TArrayView<FMassEntityHandle>(&Object, 1));
		return CreatedRelationshipEntities.IsEmpty() ? FMassEntityHandle() : CreatedRelationshipEntities[0];
	}

	inline FMassEntityHandle FRelationManager::CreateRelationInstance(const FTypeHandle RelationTypeHandle, FMassEntityHandle Subject, FMassEntityHandle Object)
	{
		TArray<FMassEntityHandle> CreatedRelationshipEntities = CreateRelationInstances(RelationTypeHandle, TArrayView<FMassEntityHandle>(&Subject, 1), TArrayView<FMassEntityHandle>(&Object, 1));
		return CreatedRelationshipEntities.IsEmpty() ? FMassEntityHandle() : CreatedRelationshipEntities[0];
	}

	inline TArray<FMassEntityHandle> FRelationManager::CreateRelationInstances(TNotNull<const UScriptStruct*> RelationType, TArrayView<FMassEntityHandle> Subjects, TArrayView<FMassEntityHandle> Objects
		, const FRelationCreationParams& Params)
	{
		const FTypeHandle RelationTypeHandle = TypeManager.GetRelationTypeHandle(RelationType);
		if (!ensureMsgf(RelationTypeHandle.IsValid(), TEXT("%hs: Unknown relation type %s, make sure to register it first"), __FUNCTION__, *RelationType->GetName()))
		{
			return {};
		}

		return CreateRelationInstances(RelationTypeHandle, Subjects, Objects, Params);
	}

	inline FTypeHandle FRelationManager::GetRelationTypeHandle(TNotNull<const UScriptStruct*> RelationType) const
	{
		checkf(UE::Mass::IsA<FMassRelation>(RelationType)
			, TEXT("Provided RelationType, %s, is not a relation type")
			, *RelationType->GetName());

		return TypeManager.GetRelationTypeHandle(RelationType);
	}

	inline const FRelationData* FRelationManager::GetRelationData(const FTypeHandle RelationTypeHandle) const
	{
		return RelationsDataMap.Find(RelationTypeHandle);
	}

	inline const FRelationData& FRelationManager::GetRelationDataChecked(const FTypeHandle RelationTypeHandle) const
	{
		return RelationsDataMap.FindChecked(RelationTypeHandle);
	}

	inline FRelationData& FRelationManager::GetRelationDataChecked(const FTypeHandle RelationTypeHandle)
	{
		return RelationsDataMap.FindChecked(RelationTypeHandle);
	}

	inline TArray<FMassEntityHandle> FRelationManager::GetRelationSubjects(TNotNull<const UScriptStruct*> RelationType, const FMassEntityHandle ObjectEntity) const
	{
		const FTypeHandle RelationTypeHandle = TypeManager.GetRelationTypeHandle(RelationType);
		return GetRelationSubjects(RelationTypeHandle, ObjectEntity);
	}

	inline TArray<FMassEntityHandle> FRelationManager::GetRelationSubjects(const FTypeHandle RelationTypeHandle, const FMassEntityHandle ObjectEntity) const
	{
		const FRelationData& RelationData = GetRelationDataChecked(RelationTypeHandle);
		return GetRelationSubjects(RelationData, ObjectEntity);
	}

	inline TArray<FMassEntityHandle> FRelationManager::GetRelationObjects(TNotNull<const UScriptStruct*> RelationType, const FMassEntityHandle SubjectEntity) const
	{
		const FTypeHandle RelationTypeHandle = TypeManager.GetRelationTypeHandle(RelationType);
		return GetRelationObjects(RelationTypeHandle, SubjectEntity);
	}

	inline TArray<FMassEntityHandle> FRelationManager::GetRelationObjects(const FTypeHandle RelationTypeHandle, const FMassEntityHandle SubjectEntity) const
	{
		const FRelationData& RelationData = GetRelationDataChecked(RelationTypeHandle);
		return GetRelationObjects(RelationData, SubjectEntity);
	}

} // namespace UE::Mass

#undef UE_API
