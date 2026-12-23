// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Relations/EditorDataStorageRelationsImplementation.h"
#include "TableManager.h"
#include "Algo/BinarySearch.h"
#include "Algo/Compare.h"
#include "Algo/Count.h"
#include "Algo/Sort.h"
#include "Algo/StableSort.h"
#include "Algo/Unique.h"
#include "Misc/MemStack.h"
#include "Relations/EditorDataStorageRelationColumns.h"
#include "DataStorage/Debug/Log.h"
#include "DataStorage/RowSort.h"
#include "Elements/Framework/ColumnOperationBuilder.h"
#include "Elements/Framework/TypedElementQueryBuilder.h"
#include "Elements/Framework/TypedElementRowHandleArray.h"
#include "Mass/EntityManager.h"
#include "Mass/TestableEnsures.h"
#include "Mass/TypeManager.h"
#include "Queries/QueryContextCapabilities/ColumnOperations.h"
#include "Templates/Sorting.h"
#include "TypedElementDatabaseEnvironment.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

namespace UE::Editor::DataStorage
{
	namespace Private
	{
		/** The metadata column a relation row of a hierarchical type has, or null when the type isn't hierarchical. */
		const UScriptStruct* GetHierarchyMetadataStruct(const FTedsRelationTraits& Traits)
		{
			const UScriptStruct* MetadataStruct = nullptr;
			// No default, so a new hierarchy mode warns here.
			switch (Traits.HierarchyMode)
			{
			case EHierarchyMode::Disabled:
				break;
			case EHierarchyMode::WalkOnly:
				MetadataStruct = FWalkOnlyHierarchyMetadata::StaticStruct();
				break;
			case EHierarchyMode::IntervalEncoded:
				MetadataStruct = FIntervalEncodedHierarchyMetadata::StaticStruct();
				break;
			}
			return MetadataStruct;
		}

		using FRowPairs = TArray<TPair<RowHandle, RowHandle>, TInlineAllocator<8>>;

		/** Sorts Pairs by key for FindPairedRow, with any sort buffer on the mem stack of the caller's mark. */
		void SortRowPairs(FRowPairs& Pairs)
		{
			SortByRow(MakeArrayView(Pairs), [](const TPair<RowHandle, RowHandle>& Pair)
				{
					return Pair.Key;
				});
		}

		/** Returns the row paired with Key in Pairs, which SortRowPairs sorted, or InvalidRowHandle if there's none. */
		RowHandle FindPairedRow(const FRowPairs& Pairs, RowHandle Key)
		{
			const int32 Index = Algo::LowerBoundBy(Pairs, Key.AsNumber(), [](const TPair<RowHandle, RowHandle>& Pair)
				{
					return Pair.Key.AsNumber();
				});
			return Pairs.IsValidIndex(Index) && Pairs[Index].Key == Key ? Pairs[Index].Value : InvalidRowHandle;
		}

		/** Orders pairs by type, subject and object. */
		bool IsPairOrderedBefore(const FTedsRelationAdapter::FPairToDestroy& Lhs, const FTedsRelationAdapter::FPairToDestroy& Rhs)
		{
			if (Lhs.Type == Rhs.Type)
			{
				return Lhs.Subject.AsNumber() < Rhs.Subject.AsNumber()
					|| (Lhs.Subject == Rhs.Subject && Lhs.Object.AsNumber() < Rhs.Object.AsNumber());
			}
			else
			{
				return Lhs.Type < Rhs.Type;
			}
		}

		/**
		 * Sorts the pairs by type, subject and object and merges the ones listed more than once, for example by two rows that both leave
		 * it. A merged pair only stamps the participants that none of its entries leaves, since a leaving row gets its changed column
		 * with its own column change.
		 */
		template<typename TPairArray>
		void SortAndMergePairs(TPairArray& Pairs)
		{
			Pairs.Sort(&IsPairOrderedBefore);
			int32 NumMerged = 0;
			for (const FTedsRelationAdapter::FPairToDestroy& Pair : Pairs)
			{
				FTedsRelationAdapter::FPairToDestroy* Last = NumMerged > 0 ? &Pairs[NumMerged - 1] : nullptr;
				if (Last && Last->Type == Pair.Type && Last->Subject == Pair.Subject && Last->Object == Pair.Object)
				{
					Last->Stamp &= Pair.Stamp;
				}
				else
				{
					Pairs[NumMerged++] = Pair;
				}
			}
			Pairs.SetNum(NumMerged, EAllowShrinking::No);
		}

		/** True if both create the same relation and add the same zero-initialized relation row columns, without data. */
		bool CanMergeRelations(const Queries::FRelationToCreate& First, const Queries::FRelationToCreate& Second)
		{
			return First.RelationType == Second.RelationType && First.Match == Second.Match && First.OtherRow == Second.OtherRow
				&& First.RelationRowDataColumns.IsEmpty() && Second.RelationRowDataColumns.IsEmpty()
				&& Algo::Compare(First.RelationRowZeroInitColumns, Second.RelationRowZeroInitColumns);
		}

		/** True if a row leaving Leave takes away the pair that Create adds to the same row. */
		bool LeaveCoversCreation(const Queries::FRelationToLeave& Leave, const Queries::FRelationToCreate& Create)
		{
			using Queries::ERelationMatch;

			bool bCovers = false;
			if (Leave.RelationType == Create.RelationType)
			{
				switch (Leave.Match)
				{
				case ERelationMatch::IsIn:
					bCovers = true;
					break;
				case ERelationMatch::SubjectOf:
					// fallthrough
				case ERelationMatch::ObjectOf:
					bCovers = Create.Match == Leave.Match && Create.OtherRow == Leave.OtherRow;
					break;
				case ERelationMatch::HasObjects:
					bCovers = Create.Match == ERelationMatch::SubjectOf;
					break;
				case ERelationMatch::HasSubjects:
					bCovers = Create.Match == ERelationMatch::ObjectOf;
					break;
				default:
					break;
				}
			}
			return bCovers;
		}

		/** Orders staged relation creations so equal relations end up next to each other. */
		bool IsOrderedBefore(const Queries::FRelationToCreate& Lhs, const Queries::FRelationToCreate& Rhs)
		{
			if (Lhs.RelationType == Rhs.RelationType)
			{
				return Lhs.Match < Rhs.Match || (Lhs.Match == Rhs.Match && Lhs.OtherRow.AsNumber() < Rhs.OtherRow.AsNumber());
			}
			else
			{
				return Lhs.RelationType < Rhs.RelationType;
			}
		}

		bool IsSameRelation(const Queries::FRelationToCreate& Lhs, const Queries::FRelationToCreate& Rhs)
		{
			return Lhs.RelationType == Rhs.RelationType && Lhs.Match == Rhs.Match && Lhs.OtherRow == Rhs.OtherRow;
		}

		/**
		 * True if the rows creating Relation can't be created in one batch, because they'd all take the same exclusive slot of the
		 * relation's other row, or all become parents of the other row in a hierarchical relation type.
		 */
		bool RowsCompeteForOtherRow(const Queries::FRelationToCreate& Relation, const FTedsRelationTraits* Traits)
		{
			return Traits && ((Relation.Match == Queries::ERelationMatch::SubjectOf && Traits->Subject.bExclusive)
				|| (Relation.Match == Queries::ERelationMatch::ObjectOf
					&& (Traits->Object.bExclusive || Traits->HierarchyMode != EHierarchyMode::Disabled)));
		}
	} // namespace Private

	// TSet allocator backed by FMemStack. All allocations freed in one shot when FMemMark destructs.
	using FMemStackSetAllocator = TSetAllocator<TSparseArrayAllocator<TMemStackAllocator<>, TMemStackAllocator<>>, TMemStackAllocator<>>;

	// Maximum parent-chain walk depth. Guards against infinite loops from corrupt hierarchy cycles.
	constexpr int32 MaxHierarchyWalkDepth = 65536;

	//
	// Interval encoding (nested set model) for O(1) descendant queries.
	// Each node gets an interval [Left, Right] via DFS. Y is a descendant of X iff X.Left < Y.Left && Y.Right < X.Right.
	//

	// Maximum usable interval value. Half of int64 max to leave headroom for arithmetic.
	constexpr int64 MaxInterval = TNumericLimits<int64>::Max() / 2;

	// Minimum gap between adjacent intervals. Below this, rebalancing is triggered.
	constexpr int64 MinimumIntervalGap = 2;

	// Part of the interval range a rebalance spreads the existing trees over. The rest is left for roots that appear later.
	constexpr int64 RebalancedIntervalRange = MaxInterval / 2;

	// Width of the range reserved for a new root, as a multiple of the type's initial gap. New roots share the half of the range a
	// rebalance leaves free, so a wider range means fewer new roots fit before a rebalance. With the default gap this allows about
	// 33 million direct children per new root and about 34 million new roots between rebalances.
	constexpr int64 NewRootRangeScale = int64(1) << 26;

	struct FIntervalResult
	{
		int64 Left = 0;
		int64 Right = 0;
		bool bNeedsRebalance = false;
	};

	static bool IsIntervalDescendant(int64 TestLeft, int64 TestRight, int64 AncestorLeft, int64 AncestorRight)
	{
		return AncestorLeft < TestLeft && TestRight < AncestorRight;
	}

	static FIntervalResult CalculateDescendantInterval(
		int64 AncestorLeft,
		int64 AncestorRight,
		int64 ExistingSiblingRight,
		int64 InitialGap)
	{
		FIntervalResult Result;

		const int64 AvailableStart = ExistingSiblingRight + 1;
		const int64 AvailableEnd = AncestorRight - 1;
		const int64 AvailableSpace = AvailableEnd - AvailableStart;

		if (AvailableSpace < MinimumIntervalGap * 2 + 1)
		{
			Result.bNeedsRebalance = true;
			Result.Left = AvailableStart;
			Result.Right = AvailableStart + 1;
			return Result;
		}

		// Divide available space into three equal parts (gap before Left, node width, gap after Right).
		const int64 DesiredGap = FMath::Min(InitialGap, AvailableSpace / 3);
		Result.Left = AvailableStart + DesiredGap;
		Result.Right = Result.Left + DesiredGap;

		if (Result.Right >= AvailableEnd)
		{
			Result.bNeedsRebalance = true;
			Result.Left = AvailableStart + 1;
			Result.Right = AvailableEnd - 1;
		}

		return Result;
	}


//
// FTedsRelationAdapter
//

RelationTypeHandle FTedsRelationAdapter::RegisterRelationType(
	FMassEntityManager& EntityManager,
	FTableManager& TableManager,
	const FRelationRegistrationParams& Params)
{
	checkf(!Params.Name.IsNone(), TEXT("Unable to register a relation type without a name."));

	if (const RelationTypeHandle* ExistingHandle = NameToHandle.Find(Params.Name))
	{
		return *ExistingHandle;
	}

	// Create a dynamic UScriptStruct derived from FMassRelation.
	// This follows the DynamicColumnGenerator pattern used elsewhere in TEDS.
	const FName TagName = FName(*FString::Printf(TEXT("TedsRelation_%s"), *Params.Name.ToString()));

	UScriptStruct* NewRelationTag = NewObject<UScriptStruct>(GetTransientPackage(), TagName);
	NewRelationTag->AddToRoot();
	NewRelationTag->SetSuperStruct(FMassRelation::StaticStruct());
	NewRelationTag->Bind();
	NewRelationTag->PrepareCppStructOps();
	NewRelationTag->StaticLink(true);

	UE::Mass::Relations::FRelationTypeTraits MassTraits(NewRelationTag);
	MassTraits.RelationName = Params.Name;
	MassTraits.bHierarchical = (Params.Traits.HierarchyMode != EHierarchyMode::Disabled);
	// TEDS keeps depth in its own hierarchy metadata on the relation row and never reads Mass's depth groups,
	// so there is no reason to have Mass move participant rows between per-depth archetypes.
	MassTraits.bGroupParticipantsByDepth = false;

	auto MapRoleTraits = [](const FTedsRelationRoleTraits& TedsRole) -> UE::Mass::Relations::FRoleTraits
	{
		UE::Mass::Relations::FRoleTraits MassRole;
		MassRole.bExclusive = TedsRole.bExclusive;

		// Mass's observer infrastructure and RoleMap (used by GetRelationSubjects/Objects,
		// GatherHierarchy, etc.) require RequiresExternalMapping = Yes. Without it,
		// observers crash when accessing the RoleMap. A null Element makes Mass fall back to
		// the relation tag, so subject and object rows carry that tag as well. That means a
		// query on the relation's table matches its participants too.
		MassRole.Element = nullptr;
		MassRole.RequiresExternalMapping = UE::Mass::Relations::EExternalMappingRequired::Yes;

		switch (TedsRole.DestructionPolicy)
		{
		case FTedsRelationRoleTraits::EDestructionPolicy::CleanUp:
			MassRole.DestructionPolicy = UE::Mass::Relations::ERemovalPolicy::CleanUp;
			break;
		case FTedsRelationRoleTraits::EDestructionPolicy::Cascade:
			MassRole.DestructionPolicy = UE::Mass::Relations::ERemovalPolicy::Destroy;
			break;
		case FTedsRelationRoleTraits::EDestructionPolicy::Orphan:
			// Orphan uses Custom policy; TEDS handles the observer
			MassRole.DestructionPolicy = UE::Mass::Relations::ERemovalPolicy::Custom;
			break;
		}

		return MassRole;
	};

	MassTraits.RoleTraits[static_cast<uint8>(UE::Mass::Relations::ERelationRole::Subject)] =
		MapRoleTraits(Params.Traits.Subject);
	MassTraits.RoleTraits[static_cast<uint8>(UE::Mass::Relations::ERelationRole::Object)] =
		MapRoleTraits(Params.Traits.Object);

	// When bBuiltInTypesRegistered is true (normal runtime), RegisterType calls
	// OnNewTypeRegistered which populates the RelationsDataMap automatically.
	UE::Mass::FTypeHandle MassHandle = EntityManager.GetTypeManager().RegisterType(MoveTemp(MassTraits));

	const RelationTypeHandle TedsHandle = static_cast<RelationTypeHandle>(RegisteredTypes.Num());

	FRegisteredType& NewType = RegisteredTypes.AddDefaulted_GetRef();
	NewType.Name = Params.Name;
	NewType.TedsTraits = Params.Traits;
	NewType.MassHandle = MassHandle;
	NewType.DynamicRelationTag.Reset(NewRelationTag);

	// Claim the table up front so queries can reference the relation by name before any instance of it exists. Mass builds a relation
	// entity from FMassRelationFragment plus the relation tag, so listing the fragment as this table's only column and using the tag as
	// both identity tags produces that exact composition. Relations without hierarchy metadata therefore land in this table directly;
	// hierarchical ones gain a metadata column on creation and land in a variant of it instead.
	const UScriptStruct* RelationFragment = FMassRelationFragment::StaticStruct();
	TableManager.Register({&RelationFragment, 1}, TagName, {}, ETableType::Relation, NewRelationTag, NewRelationTag);

	NameToHandle.Add(Params.Name, TedsHandle);
	return TedsHandle;
}

RelationTypeHandle FTedsRelationAdapter::FindRelationType(const FName& Name) const
{
	if (const RelationTypeHandle* Handle = NameToHandle.Find(Name))
	{
		return *Handle;
	}
	return InvalidRelationTypeHandle;
}

bool FTedsRelationAdapter::IsValidRelationType(RelationTypeHandle Type) const
{
	return Type != InvalidRelationTypeHandle &&
		   static_cast<int32>(Type) < RegisteredTypes.Num();
}

const FTedsRelationTraits* FTedsRelationAdapter::GetTraits(RelationTypeHandle Type) const
{
	if (!IsValidRelationType(Type))
	{
		return nullptr;
	}
	return &RegisteredTypes[static_cast<int32>(Type)].TedsTraits;
}

UE::Mass::FTypeHandle FTedsRelationAdapter::GetMassHandle(RelationTypeHandle TedsHandle) const
{
	if (!IsValidRelationType(TedsHandle))
	{
		return UE::Mass::FTypeHandle();
	}
	return RegisteredTypes[static_cast<int32>(TedsHandle)].MassHandle;
}

const UScriptStruct* FTedsRelationAdapter::GetSubjectChangedColumn(RelationTypeHandle Type) const
{
	if (!IsValidRelationType(Type))
	{
		return nullptr;
	}
	return RegisteredTypes[static_cast<int32>(Type)].SubjectChangedColumn;
}

const UScriptStruct* FTedsRelationAdapter::GetObjectChangedColumn(RelationTypeHandle Type) const
{
	if (!IsValidRelationType(Type))
	{
		return nullptr;
	}
	return RegisteredTypes[static_cast<int32>(Type)].ObjectChangedColumn;
}

void FTedsRelationAdapter::SetChangedColumns(RelationTypeHandle Type, const UScriptStruct* SubjectChanged, const UScriptStruct* ObjectChanged)
{
	if (!IsValidRelationType(Type))
	{
		return;
	}
	FRegisteredType& Entry = RegisteredTypes[static_cast<int32>(Type)];
	Entry.SubjectChangedColumn = SubjectChanged;
	Entry.ObjectChangedColumn = ObjectChanged;
}

FName FTedsRelationAdapter::GetTypeName(RelationTypeHandle Type) const
{
	if (!IsValidRelationType(Type))
	{
		return NAME_None;
	}
	return RegisteredTypes[static_cast<int32>(Type)].Name;
}

bool FTedsRelationAdapter::IsHierarchical(RelationTypeHandle Type) const
{
	if (!IsValidRelationType(Type))
	{
		return false;
	}
	return RegisteredTypes[static_cast<int32>(Type)].TedsTraits.HierarchyMode != EHierarchyMode::Disabled;
}

bool FTedsRelationAdapter::HasExclusiveObject(RelationTypeHandle Type) const
{
	if (!IsValidRelationType(Type))
	{
		return false;
	}
	return RegisteredTypes[static_cast<int32>(Type)].TedsTraits.Object.bExclusive;
}


const UScriptStruct* FTedsRelationAdapter::GetRelationTag(RelationTypeHandle Type) const
{
	if (!IsValidRelationType(Type))
	{
		return nullptr;
	}
	return RegisteredTypes[static_cast<int32>(Type)].DynamicRelationTag.Get();
}

bool FTedsRelationAdapter::HasMassRelationData(RelationTypeHandle Type) const
{
	if (!IsValidRelationType(Type))
	{
		return false;
	}
	return RegisteredTypes[static_cast<int32>(Type)].bHasMassRelationData;
}

void FTedsRelationAdapter::SetHasMassRelationData(RelationTypeHandle Type)
{
	if (IsValidRelationType(Type))
	{
		RegisteredTypes[static_cast<int32>(Type)].bHasMassRelationData = true;
	}
}

void FTedsRelationAdapter::ListTypes(TFunctionRef<void(RelationTypeHandle, const FName&)> Callback) const
{
	for (int32 Index = 0; Index < RegisteredTypes.Num(); ++Index)
	{
		Callback(static_cast<RelationTypeHandle>(Index), RegisteredTypes[Index].Name);
	}
}

RowHandle FTedsRelationAdapter::CreateRelation(FEnvironment& Environment, ICoreProvider& Provider, RelationTypeHandle Type,
	RowHandle Subject, RowHandle Object)
{
	RowHandle RelationRow = InvalidRowHandle;
	const FTedsRelationTraits* Traits = GetTraits(Type);
	const bool bRowsAreValid = Traits && Provider.IsRowAssigned(Subject) && Provider.IsRowAssigned(Object)
		&& ensureMsgf(Subject != Object, TEXT("CreateRelation: self-relations (Subject == Object) are not supported."));
	// An exclusive slot that's taken refuses the new pair. Subject.bExclusive allows one subject per object, Object.bExclusive one
	// object per subject.
	const bool bSlotIsFree = bRowsAreValid
		&& !(Traits->Subject.bExclusive && Provider.HasRelationSubject(Type, Object))
		&& !(Traits->Object.bExclusive && Provider.HasRelationObject(Type, Subject));
	if (bSlotIsFree)
	{
		FMassEntityManager& EntityManager = Environment.GetMassEntityManager();
		EnsureMassRelationData(EntityManager, Type);
		// The participants get their changed columns in the same change as the relation's tag, so observers would see them before the
		// hierarchy metadata is set up. The lock holds the notifications until it is.
		TSharedRef<FMassObserverManager::FObserverLock> ObserverLock = EntityManager.GetOrMakeObserversLock();
		// The relation row is created with its hierarchy metadata, so it doesn't move to another table to get it.
		const UScriptStruct* MetadataStruct = Private::GetHierarchyMetadataStruct(*Traits);
		const UScriptStruct* SubjectChanged = GetSubjectChangedColumn(Type);
		const UScriptStruct* ObjectChanged = GetObjectChangedColumn(Type);
		FMassEntityHandle MassSubject = FMassEntityHandle::FromNumber(Subject.AsNumber());
		FMassEntityHandle MassObject = FMassEntityHandle::FromNumber(Object.AsNumber());
		const TArray<FMassEntityHandle> MassRelationEntities = EntityManager.GetRelationManager().CreateRelationInstances(
			GetMassHandle(Type), TArrayView<FMassEntityHandle>(&MassSubject, 1), TArrayView<FMassEntityHandle>(&MassObject, 1),
			UE::Mass::FRelationCreationParams
			{
				.AdditionalRelationElements = MetadataStruct
					? TConstArrayView<const UScriptStruct*>(&MetadataStruct, 1) : TConstArrayView<const UScriptStruct*>(),
				.AdditionalSubjectElements = SubjectChanged
					? TConstArrayView<const UScriptStruct*>(&SubjectChanged, 1) : TConstArrayView<const UScriptStruct*>(),
				.AdditionalObjectElements = ObjectChanged
					? TConstArrayView<const UScriptStruct*>(&ObjectChanged, 1) : TConstArrayView<const UScriptStruct*>()
			});
		if (!MassRelationEntities.IsEmpty())
		{
			RelationRow = RowHandle{ MassRelationEntities[0].AsNumber() };
			if (Traits->HierarchyMode != EHierarchyMode::Disabled)
			{
				Environment.GetHierarchicalRelationManager().InitializeHierarchyMetadata(Provider, Type, RelationRow, Subject, Object);
			}
		}
	}
	return RelationRow;
}

void FTedsRelationAdapter::CreateRelations(FEnvironment& Environment, ICoreProvider& Provider, RelationTypeHandle Type,
	TConstArrayView<RowHandle> Subjects, TConstArrayView<RowHandle> Objects, const FCreationParams& Params,
	TArray<RowHandle>* OutRelationRows)
{
	if (OutRelationRows)
	{
		OutRelationRows->Reset();
	}

	const FTedsRelationTraits* Traits = GetTraits(Type);
	if (Traits && !Subjects.IsEmpty() && !Objects.IsEmpty())
	{
		FMassEntityManager& EntityManager = Environment.GetMassEntityManager();
		EnsureMassRelationData(EntityManager, Type);
		// The participants get their changed columns in the same change as the relation's tag, so observers would see them before the
		// hierarchy metadata and the relation row data are set up. The lock holds the notifications until they are.
		TSharedRef<FMassObserverManager::FObserverLock> ObserverLock = EntityManager.GetOrMakeObserversLock();

		// Arrays that outgrow their inline space spill into the mem stack, which is freed when the mark goes out of scope.
		FMemMark Mark(FMemStack::Get());
		TArray<FMassEntityHandle, TInlineAllocator<8, TMemStackAllocator<>>> MassSubjects;
		TArray<FMassEntityHandle, TInlineAllocator<8, TMemStackAllocator<>>> MassObjects;
		MassSubjects.Reserve(Subjects.Num());
		MassObjects.Reserve(Objects.Num());
		for (RowHandle Row : Subjects)
		{
			MassSubjects.Add(FMassEntityHandle::FromNumber(Row.AsNumber()));
		}
		for (RowHandle Row : Objects)
		{
			MassObjects.Add(FMassEntityHandle::FromNumber(Row.AsNumber()));
		}

		const UScriptStruct* SubjectChanged = GetSubjectChangedColumn(Type);
		const UScriptStruct* ObjectChanged = GetObjectChangedColumn(Type);
		const UScriptStruct* MetadataStruct = Private::GetHierarchyMetadataStruct(*Traits);

		// The pairs that hold the exclusive slots are recorded up front, so once the new pairs exist they can be stamped and their
		// hierarchy mapping removed like any other destroyed relation. Nothing is destroyed before Mass accepted the new pair. Replaced
		// objects are keyed by subject, replaced subjects by object.
		const bool bRecordReplacedObjects = Traits->Object.bExclusive;
		const bool bRecordReplacedSubjects = Traits->Subject.bExclusive;
		const bool bPairsLineUp = Subjects.Num() == Objects.Num() || Subjects.Num() == 1 || Objects.Num() == 1;
		Private::FRowPairs ReplacedObjects;
		Private::FRowPairs ReplacedSubjects;
		if (bPairsLineUp && (bRecordReplacedObjects || bRecordReplacedSubjects))
		{
			const int32 NumRequestedPairs = FMath::Max(Subjects.Num(), Objects.Num());
			for (int32 Index = 0; Index < NumRequestedPairs; ++Index)
			{
				const RowHandle Subject = Subjects[Subjects.Num() == 1 ? 0 : Index];
				const RowHandle Object = Objects[Objects.Num() == 1 ? 0 : Index];
				// A participant removed under the Orphan policy leaves its pair behind, and the lookup returns whichever row took its slot.
				// That row isn't in the pair, so a participant is only recorded when the pair is found with it.
				const RowHandle CurrentObject = bRecordReplacedObjects ? Provider.GetRelationObject(Type, Subject) : InvalidRowHandle;
				if (CurrentObject != InvalidRowHandle && CurrentObject != Object
					&& Provider.FindRelation(Type, Subject, CurrentObject) != InvalidRowHandle)
				{
					ReplacedObjects.Emplace(Subject, CurrentObject);
				}
				const RowHandle CurrentSubject = bRecordReplacedSubjects ? Provider.GetRelationSubject(Type, Object) : InvalidRowHandle;
				if (CurrentSubject != InvalidRowHandle && CurrentSubject != Subject
					&& Provider.FindRelation(Type, CurrentSubject, Object) != InvalidRowHandle)
				{
					ReplacedSubjects.Emplace(Object, CurrentSubject);
				}
			}
			Private::SortRowPairs(ReplacedObjects);
			Private::SortRowPairs(ReplacedSubjects);
		}

		// The relation rows are created with their hierarchy metadata and relation row columns, so they don't move to another table.
		TArray<const UScriptStruct*, TInlineAllocator<8, TMemStackAllocator<>>> RelationRowElements;
		if (MetadataStruct)
		{
			RelationRowElements.Add(MetadataStruct);
		}
		RelationRowElements.Append(Params.RelationRowZeroInitColumns);
		for (const FColumnCreationInfo& Info : Params.RelationRowDataColumns)
		{
			RelationRowElements.Add(Info.ColumnType);
		}

		// The participants of the new pairs get their changed columns in the same change as the relation's tag, or on their own when they
		// have the tag already.
		const TArray<FMassEntityHandle> MassRelationEntities = EntityManager.GetRelationManager().CreateRelationInstances(
			GetMassHandle(Type), MassSubjects, MassObjects,
			UE::Mass::FRelationCreationParams
			{
				.AdditionalRelationElements = RelationRowElements,
				.AdditionalSubjectElements = SubjectChanged
					? TConstArrayView<const UScriptStruct*>(&SubjectChanged, 1) : TConstArrayView<const UScriptStruct*>(),
				.AdditionalObjectElements = ObjectChanged
					? TConstArrayView<const UScriptStruct*>(&ObjectChanged, 1) : TConstArrayView<const UScriptStruct*>()
			});

		if (OutRelationRows)
		{
			OutRelationRows->Reserve(MassRelationEntities.Num());
		}

		// CreateRelationInstances compacts rejected pairs to the tail of MassSubjects and MassObjects, so the returned entities align
		// with those arrays, not with Subjects and Objects. A broadcast side holds a single element shared by every pair and is never
		// reordered. The predicates mirror Mass's own broadcast detection.
		const int32 NumPairs = FMath::Max(MassSubjects.Num(), MassObjects.Num());
		const bool bBroadcastSubjects = MassSubjects.Num() < NumPairs;
		const bool bBroadcastObjects = MassObjects.Num() < NumPairs;

		// The participants that lose a pair to an exclusive slot are collected here, so each changed column is added to them in one change.
		// Duplicates are fine, adding a column to a row that already got it in this batch doesn't move the row again.
		FRowsToStamp RowsToStamp;
		// Every replaced pair is cleaned up before any new pair's hierarchy metadata is set up, as cleaning up removes the subject's
		// hierarchy mapping. Pairs that swap exclusive slots in one batch replace each other's old pairs, so cleaning up one pair's
		// replacements after an earlier pair was set up would remove that pair's new mapping.
		for (int32 Index = 0; Index < MassRelationEntities.Num(); ++Index)
		{
			const RowHandle SubjectRow{ MassSubjects[bBroadcastSubjects ? 0 : Index].AsNumber() };
			const RowHandle ObjectRow{ MassObjects[bBroadcastObjects ? 0 : Index].AsNumber() };

			// Mass doesn't replace the old pair for every exclusive role, so one that's still there is destroyed here. A pair Mass
			// already replaced only needs its participant stamped.
			const RowHandle ReplacedObject = Private::FindPairedRow(ReplacedObjects, SubjectRow);
			if (ReplacedObject != InvalidRowHandle
				&& !DestroyRelation(Environment, Provider, Type, SubjectRow, ReplacedObject, EStampParticipants::Object, RowsToStamp)
				&& ObjectChanged)
			{
				RowsToStamp.Objects.Add(ReplacedObject);
			}
			const RowHandle ReplacedSubject = Private::FindPairedRow(ReplacedSubjects, ObjectRow);
			if (ReplacedSubject != InvalidRowHandle
				&& !DestroyRelation(Environment, Provider, Type, ReplacedSubject, ObjectRow, EStampParticipants::Subject, RowsToStamp))
			{
				if (SubjectChanged)
				{
					RowsToStamp.Subjects.Add(ReplacedSubject);
				}
				if (MetadataStruct)
				{
					Environment.GetHierarchicalRelationManager().RemoveHierarchyMetadata(Provider, Type, ReplacedSubject, ObjectRow);
				}
			}
		}

		for (int32 Index = 0; Index < MassRelationEntities.Num(); ++Index)
		{
			const RowHandle RelationRow{ MassRelationEntities[Index].AsNumber() };
			if (OutRelationRows)
			{
				OutRelationRows->Add(RelationRow);
			}

			if (MetadataStruct)
			{
				const RowHandle SubjectRow{ MassSubjects[bBroadcastSubjects ? 0 : Index].AsNumber() };
				const RowHandle ObjectRow{ MassObjects[bBroadcastObjects ? 0 : Index].AsNumber() };
				Environment.GetHierarchicalRelationManager().InitializeHierarchyMetadata(Provider, Type, RelationRow, SubjectRow,
					ObjectRow);
			}
			for (const FColumnCreationInfo& Info : Params.RelationRowDataColumns)
			{
				checkf(Info.CopyConstructor, TEXT("Relation row data columns need a copy constructor, as every relation row gets a copy."));
				Queries::ConstructOverFragment(*Info.ColumnType, Info.CopyConstructor, Provider.GetColumnData(RelationRow, Info.ColumnType),
					Info.ColumnData);
			}
		}

		StampParticipants(Provider, Type, RowsToStamp);
	}
}

void FTedsRelationAdapter::CreateRelations(FEnvironment& Environment, ICoreProvider& Provider, TConstArrayView<RowHandle> Rows,
	TConstArrayView<Queries::FRelationToCreate> Relations)
{
	for (const Queries::FRelationToCreate& Relation : Relations)
	{
		CreateRelationForRows(Environment, Provider, Rows, Relation);
	}
}

bool FTedsRelationAdapter::DestroyRelation(FEnvironment& Environment, ICoreProvider& Provider, RelationTypeHandle Type,
	RowHandle Subject, RowHandle Object)
{
	const FPairToDestroy Pair{ .Type = Type, .Subject = Subject, .Object = Object, .Stamp = EStampParticipants::Both };
	// Arrays that outgrow their inline space spill into the mem stack, which is freed when the mark goes out of scope.
	FMemMark Mark(FMemStack::Get());
	return DestroyPairs(Environment, Provider, MakeConstArrayView(&Pair, 1), nullptr, nullptr) > 0;
}

bool FTedsRelationAdapter::DestroyRelation(FEnvironment& Environment, ICoreProvider& Provider, RelationTypeHandle Type,
	RowHandle Subject, RowHandle Object, EStampParticipants Stamp, FRowsToStamp& OutRowsToStamp)
{
	const FPairToDestroy Pair{ .Type = Type, .Subject = Subject, .Object = Object, .Stamp = Stamp };
	// The caller's mark holds the rows to stamp, so no mark of its own here, which would free what they grow into.
	return DestroyPairs(Environment, Provider, MakeConstArrayView(&Pair, 1), &OutRowsToStamp, nullptr) > 0;
}

void FTedsRelationAdapter::CollectPairsToLeave(FMassEntityManager& EntityManager, TConstArrayView<RowHandle> Rows,
	const Queries::FRelationToLeave& Relation, FPairsToDestroy& OutPairs) const
{
	using namespace Queries;

	// Without Mass's data for the type no relation of it was ever created.
	if (HasMassRelationData(Relation.RelationType))
	{
		const UE::Mass::FRelationManager& RelationManager = EntityManager.GetRelationManager();
		const UE::Mass::FTypeHandle MassHandle = GetMassHandle(Relation.RelationType);
		const bool bLeaveAsSubject = Relation.Match == ERelationMatch::IsIn || Relation.Match == ERelationMatch::HasObjects;
		const bool bLeaveAsObject = Relation.Match == ERelationMatch::IsIn || Relation.Match == ERelationMatch::HasSubjects;
		auto AddPair = [&OutPairs, Type = Relation.RelationType](RowHandle Row, RowHandle Subject, RowHandle Object, RowHandle RelationRow)
			{
				const EStampParticipants Stamp = (Subject != Row ? EStampParticipants::Subject : EStampParticipants::None)
					| (Object != Row ? EStampParticipants::Object : EStampParticipants::None);
				OutPairs.Add(FPairToDestroy{ .Type = Type, .Subject = Subject, .Object = Object, .Stamp = Stamp, .RelationRow = RelationRow });
			};
		// The pairs come from the relation rows rather than from the other participant's current row, so a pair whose other row was
		// removed under the Orphan policy is left too. A relation row whose index another row took doesn't name Row, so it's skipped.
		// The relation rows go with the pairs, so destroying them doesn't look up each pair again.
		const UE::Mass::FRelationData& RelationData = RelationManager.GetRelationDataChecked(MassHandle);
		auto AddPairsOf = [&EntityManager, &AddPair](RowHandle Row, FMassEntityHandle Entity,
			const UE::Mass::FRelationData::FRelationInstanceData& Instances, UE::Mass::Relations::ERelationRole RowRole,
			UE::Mass::Relations::ERelationRole OtherRole)
			{
				for (const FMassRelationRoleInstanceHandle Instance : Instances[OtherRole])
				{
					const FMassEntityHandle RelationEntity = Instance.GetRelationEntityHandle(EntityManager);
					const FMassRelationFragment* Pair = EntityManager.GetFragmentDataPtr<FMassRelationFragment>(RelationEntity);
					if (Pair && Pair->GetRole(RowRole) == Entity)
					{
						AddPair(Row, RowHandle{ Pair->Subject.AsNumber() }, RowHandle{ Pair->Object.AsNumber() },
							RowHandle{ RelationEntity.AsNumber() });
					}
				}
			};
		for (const RowHandle Row : Rows)
		{
			// Mass's reads find the relations of a row that was removed in the meantime as well, so they're still cleaned up. A pair
			// named by its other row is added either way, and the destroy reports whether it existed.
			const FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
			if (Relation.Match == ERelationMatch::SubjectOf)
			{
				AddPair(Row, Row, Relation.OtherRow, InvalidRowHandle);
			}
			else if (Relation.Match == ERelationMatch::ObjectOf)
			{
				AddPair(Row, Relation.OtherRow, Row, InvalidRowHandle);
			}
			// IsIn leaves both roles, which read the same entry.
			const UE::Mass::FRelationData::FRelationInstanceData* Instances = (bLeaveAsSubject || bLeaveAsObject)
				? RelationData.RoleMap.Find(Entity) : nullptr;
			if (Instances && bLeaveAsSubject)
			{
				AddPairsOf(Row, Entity, *Instances, UE::Mass::Relations::ERelationRole::Subject, UE::Mass::Relations::ERelationRole::Object);
			}
			if (Instances && bLeaveAsObject)
			{
				AddPairsOf(Row, Entity, *Instances, UE::Mass::Relations::ERelationRole::Object, UE::Mass::Relations::ERelationRole::Subject);
			}
		}
	}
}

void FTedsRelationAdapter::StampParticipants(ICoreProvider& Provider, RelationTypeHandle Type, FRowsToStamp& RowsToStamp) const
{
	const UScriptStruct* SubjectChanged = GetSubjectChangedColumn(Type);
	const UScriptStruct* ObjectChanged = GetObjectChangedColumn(Type);
	TArray<RowHandle, TInlineAllocator<8, TMemStackAllocator<>>>& Subjects = RowsToStamp.Subjects;
	TArray<RowHandle, TInlineAllocator<8, TMemStackAllocator<>>>& Objects = RowsToStamp.Objects;

	// Any sort buffer goes on the mem stack of the caller's mark, which also holds the lists.
	auto SortAndRemoveDuplicates = [](TArray<RowHandle, TInlineAllocator<8, TMemStackAllocator<>>>& Rows)
		{
			SortByRow(MakeArrayView(Rows), [](RowHandle Row)
				{
					return Row;
				});
			Rows.SetNum(Algo::Unique(Rows), EAllowShrinking::No);
		};
	SortAndRemoveDuplicates(Subjects);
	SortAndRemoveDuplicates(Objects);

	constexpr FRowHandleArrayView::EFlags SortedUnique = FRowHandleArrayView::EFlags::IsSorted | FRowHandleArrayView::EFlags::IsUnique;
	if (!Subjects.IsEmpty() && SubjectChanged)
	{
		Provider.AddColumns(FRowHandleArrayView(Subjects, SortedUnique), MakeConstArrayView(&SubjectChanged, 1));
	}
	if (!Objects.IsEmpty() && ObjectChanged)
	{
		Provider.AddColumns(FRowHandleArrayView(Objects, SortedUnique), MakeConstArrayView(&ObjectChanged, 1));
	}
}

int32 FTedsRelationAdapter::DestroyPairs(FEnvironment& Environment, ICoreProvider& Provider, TConstArrayView<FPairToDestroy> Pairs,
	FRowsToStamp* OutRowsToStamp, FRowStamps* OutLeaveStamps)
{
	// The pairs are sorted by type, so they all have one type when the first and the last do.
	checkSlow(!OutRowsToStamp || Pairs.IsEmpty() || Pairs[0].Type == Pairs.Last().Type);
	UE::Mass::FRelationManager& RelationManager = Environment.GetMassEntityManager().GetRelationManager();

	// The arrays spill into the caller's mark once they outgrow their inline space.
	TArray<FMassEntityHandle, TInlineAllocator<8, TMemStackAllocator<>>> MassSubjects;
	TArray<FMassEntityHandle, TInlineAllocator<8, TMemStackAllocator<>>> MassObjects;
	TArray<FMassEntityHandle, TInlineAllocator<8, TMemStackAllocator<>>> MassRelations;
	FRowsToStamp LocalRowsToStamp;
	FRowsToStamp& RowsToStamp = OutRowsToStamp ? *OutRowsToStamp : LocalRowsToStamp;
	TBitArray<> Destroyed;
	int32 NumDestroyed = 0;
	const FPairToDestroy* Pair = Pairs.GetData();
	const FPairToDestroy* const End = Pair + Pairs.Num();
	while (Pair != End)
	{
		const RelationTypeHandle Type = Pair->Type;
		const FPairToDestroy* const TypeBegin = Pair;
		while (Pair != End && Pair->Type == Type)
		{
			++Pair;
		}
		const TConstArrayView<FPairToDestroy> TypePairs(TypeBegin, static_cast<int32>(Pair - TypeBegin));

		// Without Mass's data for the type no relation of it was ever created.
		if (HasMassRelationData(Type))
		{
			MassSubjects.Reset();
			MassObjects.Reset();
			MassRelations.Reset();
			bool bEveryPairHasRelationRow = true;
			for (const FPairToDestroy& TypePair : TypePairs)
			{
				MassSubjects.Add(FMassEntityHandle::FromNumber(TypePair.Subject.AsNumber()));
				MassObjects.Add(FMassEntityHandle::FromNumber(TypePair.Object.AsNumber()));
				MassRelations.Add(FMassEntityHandle::FromNumber(TypePair.RelationRow.AsNumber()));
				bEveryPairHasRelationRow &= TypePair.RelationRow != InvalidRowHandle;
			}
			// Looking a pair up scans its participant's relations, so destroying a row's relations pair by pair grows with the square of
			// their number. Pairs read from their relation rows skip that. A batch that mixes in pairs named by their rows looks them all up.
			NumDestroyed += bEveryPairHasRelationRow
				? RelationManager.DestroyRelationEntities(GetMassHandle(Type), MassRelations, &Destroyed)
				: RelationManager.DestroyRelationInstances(GetMassHandle(Type), MassSubjects, MassObjects, &Destroyed);

			const bool bHierarchical = IsHierarchical(Type);
			const UScriptStruct* SubjectChanged = GetSubjectChangedColumn(Type);
			const UScriptStruct* ObjectChanged = GetObjectChangedColumn(Type);
			if (!OutRowsToStamp)
			{
				LocalRowsToStamp.Subjects.Reset();
				LocalRowsToStamp.Objects.Reset();
			}
			for (int32 Index = 0; Index < TypePairs.Num(); ++Index)
			{
				if (Destroyed[Index])
				{
					const FPairToDestroy& TypePair = TypePairs[Index];
					// The removal observer cleans up the hierarchy metadata too, but only once its command is flushed, so this keeps
					// the hierarchy correct right away.
					if (bHierarchical)
					{
						Environment.GetHierarchicalRelationManager().RemoveHierarchyMetadata(Provider, Type, TypePair.Subject, TypePair.Object);
					}
					if (SubjectChanged && EnumHasAnyFlags(TypePair.Stamp, EStampParticipants::Subject)
						&& Provider.IsRowAssigned(TypePair.Subject))
					{
						RowsToStamp.Subjects.Add(TypePair.Subject);
					}
					if (ObjectChanged && EnumHasAnyFlags(TypePair.Stamp, EStampParticipants::Object)
						&& Provider.IsRowAssigned(TypePair.Object))
					{
						RowsToStamp.Objects.Add(TypePair.Object);
					}
					if (OutLeaveStamps)
					{
						if (SubjectChanged && !EnumHasAnyFlags(TypePair.Stamp, EStampParticipants::Subject)
							&& Provider.IsRowAssigned(TypePair.Subject))
						{
							OutLeaveStamps->Add(FRowStamp{ .Row = TypePair.Subject, .Column = SubjectChanged });
						}
						if (ObjectChanged && !EnumHasAnyFlags(TypePair.Stamp, EStampParticipants::Object)
							&& Provider.IsRowAssigned(TypePair.Object))
						{
							OutLeaveStamps->Add(FRowStamp{ .Row = TypePair.Object, .Column = ObjectChanged });
						}
					}
				}
			}

			if (!OutRowsToStamp)
			{
				StampParticipants(Provider, Type, LocalRowsToStamp);
			}
		}
	}
	return NumDestroyed;
}

void FTedsRelationAdapter::LeaveRelations(FEnvironment& Environment, ICoreProvider& Provider, TConstArrayView<RowHandle> Rows,
	TConstArrayView<Queries::FRelationToLeave> Relations, FRowStamps& OutLeaveStamps)
{
	// Every pair is collected before any is destroyed, as destroying a relation changes the lists being walked. The caller's mark holds
	// what the arrays grow into, along with OutLeaveStamps, so no mark of its own here.
	FPairsToDestroy Pairs;
	for (const Queries::FRelationToLeave& Relation : Relations)
	{
		CollectPairsToLeave(Environment.GetMassEntityManager(), Rows, Relation, Pairs);
	}
	Private::SortAndMergePairs(Pairs);
	DestroyPairs(Environment, Provider, Pairs, nullptr, &OutLeaveStamps);
}

void FTedsRelationAdapter::ForEachStampedColumn(FRowStamps& Stamps,
	TFunctionRef<void(const UScriptStruct* Column, FRowHandleArrayView Rows)> Callback)
{
	// Groups the stamps by column, with the rows sorted within each group.
	Algo::Sort(Stamps, [](const FRowStamp& Lhs, const FRowStamp& Rhs)
		{
			return Lhs.Column != Rhs.Column
				? reinterpret_cast<UPTRINT>(Lhs.Column) < reinterpret_cast<UPTRINT>(Rhs.Column)
				: Lhs.Row.AsNumber() < Rhs.Row.AsNumber();
		});

	constexpr FRowHandleArrayView::EFlags SortedUnique = FRowHandleArrayView::EFlags::IsSorted | FRowHandleArrayView::EFlags::IsUnique;
	TArray<RowHandle, TInlineAllocator<8, TMemStackAllocator<>>> Rows;
	const FRowStamp* Stamp = Stamps.GetData();
	const FRowStamp* const End = Stamp + Stamps.Num();
	while (Stamp != End)
	{
		const UScriptStruct* Column = Stamp->Column;
		Rows.Reset();
		for (; Stamp != End && Stamp->Column == Column; ++Stamp)
		{
			// A row that left several pairs in the same role is in Stamps once for each, and gets the column once.
			if (Rows.IsEmpty() || Rows.Last() != Stamp->Row)
			{
				Rows.Add(Stamp->Row);
			}
		}
		Callback(Column, FRowHandleArrayView(Rows, SortedUnique));
	}
}

FTedsRelationAdapter::FPreparedRelationChanges FTedsRelationAdapter::PrepareStagedRelationChanges(FEnvironment& Environment,
	ICoreProvider& Provider, TConstArrayView<Queries::FStagedColumnRegistry::FStagedRelationRecord> Records,
	TConstArrayView<FStagedCreation> PendingCreations)
{
	// Queries has a Private namespace of its own, which makes an unqualified Private ambiguous here.
	namespace Helpers = UE::Editor::DataStorage::Private;
	using namespace Queries;

	// One entry per row and staged relation change. Only one of the two pointers is set.
	struct FRowChange
	{
		RowHandle Row;
		const FRelationToLeave* Leave;
		const FRelationToCreate* Create;
		/** Set on a creation that's applied in the order it was staged rather than sorted to batch with the same relation. */
		bool bKeepStagedOrder = false;
	};

	// Arrays that outgrow their inline space spill into the mem stack. The caller's mark frees them along with the result, since the
	// result's size is only known once they're built.
	TArray<FRowChange, TInlineAllocator<8, TMemStackAllocator<>>> RowChanges;
	// The creations of an earlier round come first, as they were staged before Records. The sort below keeps them first on their row.
	for (const FStagedCreation& Pending : PendingCreations)
	{
		RowChanges.Add(FRowChange{ .Row = Pending.Row, .Leave = nullptr, .Create = Pending.Relation });
	}
	for (const FStagedColumnRegistry::FStagedRelationRecord& Record : Records)
	{
		for (const RowHandle Row : Record.Rows)
		{
			for (const FRelationToLeave& Leave : Record.RelationsToLeave)
			{
				RowChanges.Add(FRowChange{ .Row = Row, .Leave = &Leave, .Create = nullptr });
			}
			for (const FRelationToCreate& Create : Record.RelationsToCreate)
			{
				RowChanges.Add(FRowChange{ .Row = Row, .Leave = nullptr, .Create = &Create });
			}
		}
	}
	// The sort is stable, so the changes of a row keep the order they were staged in on one thread.
	SortByRow(MakeArrayView(RowChanges), &FRowChange::Row);

	// Each row's changes are combined, so its later changes win over its earlier ones once every leave is applied before every creation.
	// A leave drops the creations staged on the row before it, and for an exclusive role a creation drops the one it replaces. The same
	// pair staged again replaces nothing, so its relation row gets the columns of both, as when the scopes are flushed one after the
	// other. A creation that CreateRelationForRows skips replaces nothing, as with a direct column change.
	TArray<FRowChange, TInlineAllocator<8, TMemStackAllocator<>>> Leaves;
	TArray<FRowChange, TInlineAllocator<8, TMemStackAllocator<>>> Creates;
	TArray<FRowChange, TInlineAllocator<4, TMemStackAllocator<>>> RowCreates;
	const FRowChange* Change = RowChanges.GetData();
	const FRowChange* const End = Change + RowChanges.Num();
	while (Change != End)
	{
		const RowHandle Row = Change->Row;
		for (; Change != End && Change->Row == Row; ++Change)
		{
			if (Change->Leave)
			{
				RowCreates.RemoveAll([Leave = Change->Leave](const FRowChange& Staged)
					{
						return Helpers::LeaveCoversCreation(*Leave, *Staged.Create);
					});
				Leaves.Add(*Change);
			}
			else
			{
				const FTedsRelationTraits* Traits = GetTraits(Change->Create->RelationType);
				const bool bReplacesObject = Traits && Traits->Object.bExclusive && Change->Create->Match == ERelationMatch::SubjectOf;
				const bool bReplacesSubject = Traits && Traits->Subject.bExclusive && Change->Create->Match == ERelationMatch::ObjectOf;
				const RowHandle OtherRow = Change->Create->OtherRow;
				if ((bReplacesObject || bReplacesSubject) && OtherRow != Row && Provider.IsRowAssigned(OtherRow))
				{
					RowCreates.RemoveAll([Create = Change->Create](const FRowChange& Staged)
						{
							return Staged.Create->RelationType == Create->RelationType && Staged.Create->Match == Create->Match
								&& Staged.Create->OtherRow != Create->OtherRow;
						});
				}
				const bool bHierarchicalParent = Traits && Traits->HierarchyMode != EHierarchyMode::Disabled
					&& Change->Create->Match == ERelationMatch::SubjectOf;
				RowCreates.Add(FRowChange{ .Row = Row, .Leave = nullptr, .Create = Change->Create, .bKeepStagedOrder = bHierarchicalParent });
			}
		}
		// The parent created last holds a row's hierarchy metadata, so a row with more than one parent staged in a hierarchical type creates
		// them in the order they were staged. A single parent batches like any other creation, as does a row's only creation, which most
		// rows have. A staged relation whose creations end up in more than one batch is read by each of them, so none may move its relation
		// row data.
		if (RowCreates.Num() == 1)
		{
			RowCreates[0].bKeepStagedOrder = false;
		}
		else if (RowCreates.Num() > 1)
		{
			const SIZE_T NumParents = Algo::CountIf(RowCreates, [](const FRowChange& Staged)
				{
					return Staged.bKeepStagedOrder;
				});
			for (FRowChange& Staged : RowCreates)
			{
				if (!Staged.bKeepStagedOrder || NumParents < 2)
				{
					Staged.bKeepStagedOrder = false;
				}
				else
				{
					for (FColumnCreationInfo& Info : Staged.Create->RelationRowDataColumns)
					{
						Info.MoveConstructor = nullptr;
					}
				}
			}
		}
		Creates.Append(RowCreates);
		RowCreates.Reset();
	}

	// The pairs every leave destroys are looked up once the changes are combined. Every leave is applied before every creation, so these
	// are the pairs ApplyStagedLeaves destroys.
	FPairsToDestroy Pairs;
	for (const FRowChange& Leave : Leaves)
	{
		CollectPairsToLeave(Environment.GetMassEntityManager(), MakeConstArrayView(&Leave.Row, 1), *Leave.Leave, Pairs);
	}
	Helpers::SortAndMergePairs(Pairs);

	// Sorted so rows creating the same relation are next to each other. The sort is stable, so the rows stay sorted within a relation.
	// The creations that keep their staged order go last and stay in row order. Neighbors among them that create the same relation still
	// batch, which keeps each row's order.
	Algo::StableSort(Creates, [](const FRowChange& Lhs, const FRowChange& Rhs)
		{
			return Lhs.bKeepStagedOrder == Rhs.bKeepStagedOrder
				? !Lhs.bKeepStagedOrder && Helpers::IsOrderedBefore(*Lhs.Create, *Rhs.Create)
				: Rhs.bKeepStagedOrder;
		});

	// Copied to the mem stack, as the arrays above can keep their data inline on the call stack.
	static_assert(std::is_trivially_destructible_v<FPairToDestroy>, "Popping the mem stack doesn't destruct the pairs to destroy.");
	static_assert(std::is_trivially_copyable_v<FPairToDestroy>, "The pairs to destroy are copied to the mem stack with Memcpy.");
	static_assert(std::is_trivially_destructible_v<FStagedCreation>, "Popping the mem stack doesn't destruct the staged creations.");
	FPreparedRelationChanges Changes;
	if (!Pairs.IsEmpty())
	{
		const TArrayView<FPairToDestroy> PairsToDestroy(New<FPairToDestroy>(FMemStack::Get(), Pairs.Num(), alignof(FPairToDestroy)),
			Pairs.Num());
		FMemory::Memcpy(PairsToDestroy.GetData(), Pairs.GetData(), Pairs.NumBytes());
		Changes.PairsToDestroy = PairsToDestroy;
	}
	if (!Creates.IsEmpty())
	{
		const TArrayView<FStagedCreation> Creations(New<FStagedCreation>(FMemStack::Get(), Creates.Num(), alignof(FStagedCreation)),
			Creates.Num());
		for (int32 Index = 0; Index < Creates.Num(); ++Index)
		{
			Creations[Index] = FStagedCreation{ .Row = Creates[Index].Row, .Relation = Creates[Index].Create };
		}
		Changes.Creations = Creations;
	}
	return Changes;
}

void FTedsRelationAdapter::ApplyStagedLeaves(FEnvironment& Environment, ICoreProvider& Provider, const FPreparedRelationChanges& Changes,
	FRowStamps& OutLeaveStamps)
{
	DestroyPairs(Environment, Provider, Changes.PairsToDestroy, nullptr, &OutLeaveStamps);
}

void FTedsRelationAdapter::ApplyStagedCreations(FEnvironment& Environment, ICoreProvider& Provider,
	const FPreparedRelationChanges& Changes)
{
	using Queries::FRelationToCreate;

	// Rows creating the same relation without relation row data do so in one batch. Data differs per staged scope, so a creation with
	// data only batches the rows of its own scope.
	struct FCreationBatch
	{
		const FRelationToCreate* Relation;
		TArray<RowHandle, TInlineAllocator<8, TMemStackAllocator<>>> Rows;
	};
	TArray<FCreationBatch, TInlineAllocator<4, TMemStackAllocator<>>> Batches;
	// The batch of each staged relation, so a creation finds the batch of its own staged scope without a scan. Only batches without
	// data can take creations from other scopes, and there's one of those per distinct list of zero-initialized columns.
	TMap<const FRelationToCreate*, int32, FMemStackSetAllocator> BatchOfRelation;
	TArray<int32, TInlineAllocator<4, TMemStackAllocator<>>> MergeableBatches;
	const FStagedCreation* Create = Changes.Creations.GetData();
	const FStagedCreation* const CreatesEnd = Create + Changes.Creations.Num();
	while (Create != CreatesEnd)
	{
		const FRelationToCreate& First = *Create->Relation;
		Batches.Reset();
		BatchOfRelation.Reset();
		MergeableBatches.Reset();
		const FStagedCreation* const RunStart = Create;
		bool bRunSplit = false;
		for (; Create != CreatesEnd && Private::IsSameRelation(*Create->Relation, First); ++Create)
		{
			// A row that creates the pair again from another staged scope ends the run, so the batches so far are applied first. Applied
			// together, a batch seen earlier for another row could run after this row's later creation and overwrite its relation row data.
			if (Create != RunStart && Create->Row == (Create - 1)->Row && Create->Relation != (Create - 1)->Relation)
			{
				bRunSplit = true;
				break;
			}
			const FRelationToCreate* Relation = Create->Relation;
			int32 BatchIndex = INDEX_NONE;
			if (const int32* KnownBatch = BatchOfRelation.Find(Relation))
			{
				BatchIndex = *KnownBatch;
			}
			else
			{
				const bool bMergeable = Relation->RelationRowDataColumns.IsEmpty();
				if (bMergeable)
				{
					// A linear search, but it only runs the first time a staged relation is seen and only covers the batches without
					// data. There's one of those per distinct list of zero-initialized columns, which is almost always just one. If many
					// distinct lists become common, key a map on a hash of the zero-initialized list instead.
					const int32* MergeBatch = MergeableBatches.FindByPredicate([&Batches, Relation](int32 Index)
						{
							return Private::CanMergeRelations(*Batches[Index].Relation, *Relation);
						});
					BatchIndex = MergeBatch ? *MergeBatch : INDEX_NONE;
				}
				if (BatchIndex == INDEX_NONE)
				{
					BatchIndex = Batches.Emplace(FCreationBatch{ .Relation = Relation });
					if (bMergeable)
					{
						MergeableBatches.Add(BatchIndex);
					}
				}
				BatchOfRelation.Add(Relation, BatchIndex);
			}
			FCreationBatch& Batch = Batches[BatchIndex];
			if (Batch.Rows.IsEmpty() || Batch.Rows.Last() != Create->Row)
			{
				Batch.Rows.Add(Create->Row);
			}
		}
		if (bRunSplit)
		{
			// A staged relation in these batches can be read again by a later run, so none of them may move its relation row data.
			for (const FCreationBatch& Batch : Batches)
			{
				for (FColumnCreationInfo& Info : Batch.Relation->RelationRowDataColumns)
				{
					Info.MoveConstructor = nullptr;
				}
			}
		}
		for (const FCreationBatch& Batch : Batches)
		{
			// Rows that each take the other row's exclusive slot, or that all become parents of the other row in a hierarchical relation
			// type, can't be created in one batch, which would be refused as a whole. They're created one at a time, as if their scopes
			// were flushed one after the other, so one of them ends up with the slot, or each of them becomes a parent.
			if (Batch.Rows.Num() > 1 && Private::RowsCompeteForOtherRow(*Batch.Relation, GetTraits(Batch.Relation->RelationType)))
			{
				// Every row reads the same relation row data, so none of them may move it. A row that has the pair already adds the
				// data to its relation row, which moves the value when it can, and the next row's relation row would get what's left.
				// The data is the staged scope's own scratch copy and this batch is its only reader, so it's changed in place.
				for (FColumnCreationInfo& Info : Batch.Relation->RelationRowDataColumns)
				{
					Info.MoveConstructor = nullptr;
				}
				for (const RowHandle Row : Batch.Rows)
				{
					CreateRelationForRows(Environment, Provider, MakeConstArrayView(&Row, 1), *Batch.Relation);
				}
			}
			else
			{
				CreateRelationForRows(Environment, Provider, Batch.Rows, *Batch.Relation);
			}
		}
	}
}

void FTedsRelationAdapter::CreateRelationForRows(FEnvironment& Environment, ICoreProvider& Provider, TConstArrayView<RowHandle> Rows,
	const Queries::FRelationToCreate& Relation)
{
	using namespace Queries;

	// An invalid type was recorded for a relation type that isn't registered, which the builder already reported. A pair with a row
	// that isn't assigned, for example one removed earlier in the same flush, is skipped as CreateRelation does.
	const RowHandle OtherRow = Relation.OtherRow;
	const UScriptStruct* RelationTag = Relation.RelationType != InvalidRelationTypeHandle ? GetRelationTag(Relation.RelationType) : nullptr;
	if (RelationTag && Provider.IsRowAssigned(OtherRow))
	{
		const bool bRowsAreSubjects = Relation.Match == ERelationMatch::SubjectOf;
		const UScriptStruct* OtherRowChanged = bRowsAreSubjects
			? GetObjectChangedColumn(Relation.RelationType) : GetSubjectChangedColumn(Relation.RelationType);

		// Arrays that outgrow their inline space spill into the mem stack, which is freed when the mark goes out of scope.
		FMemMark Mark(FMemStack::Get());

		const bool bHasRelationRowColumns =
			!Relation.RelationRowDataColumns.IsEmpty() || !Relation.RelationRowZeroInitColumns.IsEmpty();
		TArray<RowHandle, TInlineAllocator<8, TMemStackAllocator<>>> NewPairRows;
		TArray<RowHandle, TInlineAllocator<8, TMemStackAllocator<>>> ExistingRelationRows;
		bool bAnyRowTakesPart = false;
		for (const RowHandle Row : Rows)
		{
			if (testableEnsureMsgf(Row != OtherRow, "A relation between a row and itself was added, which isn't supported.")
				&& Provider.IsRowAssigned(Row))
			{
				bAnyRowTakesPart = true;
				const RowHandle ExistingRelationRow = bRowsAreSubjects
					? Provider.FindRelation(Relation.RelationType, Row, OtherRow)
					: Provider.FindRelation(Relation.RelationType, OtherRow, Row);
				if (ExistingRelationRow == InvalidRowHandle)
				{
					NewPairRows.Add(Row);
				}
				else if (bHasRelationRowColumns)
				{
					ExistingRelationRows.Add(ExistingRelationRow);
				}
			}
		}

		// The other row gets the tag and its changed column in one change, once a row takes part, so a pair that's skipped for every
		// row doesn't leave the tag on it. Both are a no-op when the row has them already.
		if (bAnyRowTakesPart)
		{
			TArray<const UScriptStruct*, TInlineAllocator<2, TMemStackAllocator<>>> OtherRowColumns;
			OtherRowColumns.Add(RelationTag);
			if (OtherRowChanged)
			{
				OtherRowColumns.Add(OtherRowChanged);
			}
			Provider.AddColumns(OtherRow, OtherRowColumns);
		}

		// The rows got the tag with the column change, so creating the pairs only adds their changed column. A removal of the tag in
		// the same column change, from the same chain or staged for the same rows, is applied after the addition, so those rows get the
		// tag back here in the same change.
		if (!NewPairRows.IsEmpty())
		{
			const TConstArrayView<RowHandle> OtherRows(&OtherRow, 1);
			const FCreationParams Params
			{
				.RelationRowDataColumns = Relation.RelationRowDataColumns,
				.RelationRowZeroInitColumns = Relation.RelationRowZeroInitColumns
			};
			CreateRelations(Environment, Provider, Relation.RelationType, bRowsAreSubjects ? TConstArrayView<RowHandle>(NewPairRows) : OtherRows,
				bRowsAreSubjects ? OtherRows : TConstArrayView<RowHandle>(NewPairRows), Params, nullptr);
		}

		// Added after the new relation rows were created, as adding the data here may move it out of its source.
		if (!ExistingRelationRows.IsEmpty())
		{
			const FRowHandleArrayView RelationRowsView(ExistingRelationRows, FRowHandleArrayView::EFlags::None);
			if (Relation.RelationRowDataColumns.IsEmpty())
			{
				Provider.AddColumns(RelationRowsView, Relation.RelationRowZeroInitColumns);
			}
			else if (Relation.RelationRowZeroInitColumns.IsEmpty())
			{
				Provider.AddColumns(RelationRowsView, Relation.RelationRowDataColumns);
			}
			else
			{
				Provider.AddColumns(RelationRowsView, Relation.RelationRowDataColumns, Relation.RelationRowZeroInitColumns);
			}
		}
	}
}

void FTedsRelationAdapter::EnsureMassRelationData(FMassEntityManager& EntityManager, RelationTypeHandle Type)
{
	// FTypeManager::RegisterType only populates Mass's RelationsDataMap once its built-in types are registered. A type TEDS registered
	// before that point gets its data on first use.
	if (!HasMassRelationData(Type))
	{
		EntityManager.OnNewTypeRegistered(GetMassHandle(Type));
		SetHasMassRelationData(Type);
	}
}

//
// FTedsHierarchicalRelationManager
//

void FTedsHierarchicalRelationManager::RegisterHierarchyMode(
	RelationTypeHandle Type, EHierarchyMode Mode, int64 InitialGap, bool bExclusiveObject, const UScriptStruct* RelationTag)
{
	TypeSettings.Add(Type, { Mode, InitialGap, bExclusiveObject });
	if (Mode == EHierarchyMode::IntervalEncoded)
	{
		TypeVersions.Add(Type, 1u);  // Start at 1; 0 means "never stamped"
		IntervalEncodedTypeTags.Add({ RelationTag, Type });
	}
	else if (Mode == EHierarchyMode::WalkOnly)
	{
		WalkOnlyTypeTags.Add({ RelationTag, Type });
	}
}

bool FTedsHierarchicalRelationManager::ClaimRemovalObserver(EHierarchyMode Mode)
{
	bool* bClaimed = (Mode == EHierarchyMode::IntervalEncoded) ? &bIntervalEncodedRemovalObserverClaimed
		: (Mode == EHierarchyMode::WalkOnly) ? &bWalkOnlyRemovalObserverClaimed
		: nullptr;
	if (!bClaimed || *bClaimed)
	{
		return false;
	}
	*bClaimed = true;
	return true;
}

TConstArrayView<FTedsHierarchicalRelationManager::FTypeTag> FTedsHierarchicalRelationManager::GetTypeTags(EHierarchyMode Mode) const
{
	return (Mode == EHierarchyMode::IntervalEncoded) ? IntervalEncodedTypeTags : WalkOnlyTypeTags;
}

RowHandle FTedsHierarchicalRelationManager::FindRelationRow(RelationTypeHandle Type, RowHandle Subject) const
{
	if (const TMap<RowHandle, RowHandle>* TypeMap = SubjectToRelationRow.Find(Type))
	{
		if (const RowHandle* FoundRelationRow = TypeMap->Find(Subject))
		{
			return *FoundRelationRow;
		}
	}
	return InvalidRowHandle;
}

int32 FTedsHierarchicalRelationManager::ReadDepth(
	const ICoreProvider& Provider, RelationTypeHandle Type, RowHandle RelationRow) const
{
	const FHierarchySettings* SettingsPtr = TypeSettings.Find(Type);
	if (!SettingsPtr)
	{
		return 0;
	}
	const FHierarchySettings& Settings = *SettingsPtr;
	const EHierarchyMode Mode = Settings.Mode;
	if (Mode == EHierarchyMode::IntervalEncoded)
	{
		if (const auto* Metadata = static_cast<const FIntervalEncodedHierarchyMetadata*>(
				Provider.GetColumnData(RelationRow, FIntervalEncodedHierarchyMetadata::StaticStruct())))
		{
			return Metadata->Depth;
		}
	}
	else
	{
		if (const auto* Metadata = static_cast<const FWalkOnlyHierarchyMetadata*>(
				Provider.GetColumnData(RelationRow, FWalkOnlyHierarchyMetadata::StaticStruct())))
		{
			return Metadata->Depth;
		}
	}
	return 0;
}

RowHandle FTedsHierarchicalRelationManager::ReadRoot(
	const ICoreProvider& Provider, RelationTypeHandle Type, RowHandle RelationRow) const
{
	const FHierarchySettings* SettingsPtr = TypeSettings.Find(Type);
	if (!SettingsPtr)
	{
		return InvalidRowHandle;
	}
	const FHierarchySettings& Settings = *SettingsPtr;
	const EHierarchyMode Mode = Settings.Mode;
	if (Mode == EHierarchyMode::IntervalEncoded)
	{
		if (const auto* Metadata = static_cast<const FIntervalEncodedHierarchyMetadata*>(
				Provider.GetColumnData(RelationRow, FIntervalEncodedHierarchyMetadata::StaticStruct())))
		{
			return Metadata->Root;
		}
	}
	else
	{
		if (const auto* Metadata = static_cast<const FWalkOnlyHierarchyMetadata*>(
				Provider.GetColumnData(RelationRow, FWalkOnlyHierarchyMetadata::StaticStruct())))
		{
			return Metadata->Root;
		}
	}
	return InvalidRowHandle;
}

const FIntervalEncodedHierarchyMetadata* FTedsHierarchicalRelationManager::ReadIntervalMetadata(
	const ICoreProvider& Provider, RowHandle RelationRow) const
{
	return static_cast<const FIntervalEncodedHierarchyMetadata*>(
		Provider.GetColumnData(RelationRow, FIntervalEncodedHierarchyMetadata::StaticStruct()));
}

FIntervalEncodedHierarchyMetadata* FTedsHierarchicalRelationManager::ReadIntervalMetadataMutable(
	ICoreProvider& Provider, RowHandle RelationRow) const
{
	return static_cast<FIntervalEncodedHierarchyMetadata*>(
		Provider.GetColumnData(RelationRow, FIntervalEncodedHierarchyMetadata::StaticStruct()));
}

FWalkOnlyHierarchyMetadata* FTedsHierarchicalRelationManager::ReadWalkOnlyMetadataMutable(
	ICoreProvider& Provider, RowHandle RelationRow) const
{
	return static_cast<FWalkOnlyHierarchyMetadata*>(
		Provider.GetColumnData(RelationRow, FWalkOnlyHierarchyMetadata::StaticStruct()));
}

void FTedsHierarchicalRelationManager::InitializeHierarchyMetadata(
	ICoreProvider& Provider,
	RelationTypeHandle Type,
	RowHandle RelationRow,
	RowHandle Subject,
	RowHandle Object)
{
	// Self-relations would corrupt hierarchy metadata: FindRelationRow(Type, Object)
	// would return the freshly-inserted but uninitialized row for the subject itself.
	if (Subject == Object)
	{
		ensureMsgf(false, TEXT("InitializeHierarchyMetadata: self-relation (Subject == Object) is not supported for hierarchical types."));
		return;
	}

	SubjectToRelationRow.FindOrAdd(Type).Add(Subject, RelationRow);

	const FHierarchySettings* SettingsPtr = TypeSettings.Find(Type);
	if (!SettingsPtr)
	{
		return;
	}
	const EHierarchyMode Mode = SettingsPtr->Mode;

	// Look up the ancestor's (Object's) hierarchy metadata to compute descendant depth and root.
	// The ancestor's relation row is the one where the ancestor is the Subject (ancestor-to-root edge).
	int32 AncestorDepth = 0;
	RowHandle Root = Object;

	const RowHandle AncestorRelationRow = FindRelationRow(Type, Object);
	if (AncestorRelationRow != InvalidRowHandle)
	{
		AncestorDepth = ReadDepth(Provider, Type, AncestorRelationRow);
		RowHandle AncestorRoot = ReadRoot(Provider, Type, AncestorRelationRow);
		if (AncestorRoot != InvalidRowHandle)
		{
			Root = AncestorRoot;
		}
	}

	if (Mode == EHierarchyMode::WalkOnly)
	{
		FWalkOnlyHierarchyMetadata* Metadata = ReadWalkOnlyMetadataMutable(Provider, RelationRow);
		if (!Metadata)
		{
			return;
		}
		Metadata->Depth = AncestorDepth + 1;
		Metadata->Root = Root;
		// A row that moves with its descendants takes them to the new root and depth as well.
		if (Provider.HasRelationSubjects(Type, Subject))
		{
			UpdateDescendantRootAndDepth(Provider, Type, Mode, Subject, Root, Metadata->Depth);
		}
		return;
	}

	// IntervalEncoded path
	FIntervalEncodedHierarchyMetadata* Metadata = ReadIntervalMetadataMutable(Provider, RelationRow);
	if (!Metadata)
	{
		return;
	}

	Metadata->Depth = AncestorDepth + 1;
	Metadata->Root = Root;

	// Subject is no longer a root, so it gives up the range reserved for its tree. Only a root with children has one, apart from a
	// root that got a parent before the removal of its last child was handled, which keeps it until the next rebalance.
	const bool bHasDescendants = Provider.HasRelationSubjects(Type, Subject);
	if (bHasDescendants)
	{
		if (FTypeRootRanges* TypeRootRanges = RootRanges.Find(Type))
		{
			TypeRootRanges->Ranges.Remove(Subject);
		}
		// The descendants' intervals wait for the rebalance below, but their root and depth are current right away.
		UpdateDescendantRootAndDepth(Provider, Type, Mode, Subject, Root, Metadata->Depth);
	}

	int64 AncestorLeft = 0;
	int64 AncestorRight = MaxInterval;

	// A root's range is always current. A parent with a relation row may still wait for the rebalance after a move.
	bool bAncestorIntervalCurrent = AncestorRelationRow == InvalidRowHandle;
	if (AncestorRelationRow != InvalidRowHandle)
	{
		if (const FIntervalEncodedHierarchyMetadata* AncestorIntervalMeta = ReadIntervalMetadata(Provider, AncestorRelationRow))
		{
			AncestorLeft = AncestorIntervalMeta->IntervalLeft;
			AncestorRight = AncestorIntervalMeta->IntervalRight;
			bAncestorIntervalCurrent = AncestorIntervalMeta->IntervalVersion == TypeVersions.FindRef(Type);
		}
	}
	else
	{
		const FRootRange Range = FindOrAddRootRange(Type, Object, SettingsPtr->InitialGap);
		AncestorLeft = Range.Left;
		AncestorRight = Range.Right;
	}

	// Find the rightmost existing sibling's interval to place the new descendant after it.
	int64 MaxSiblingRight = AncestorLeft;
	Provider.ForEachRelationSubject(Type, Object, [&](RowHandle SiblingRow)
	{
		if (SiblingRow == Subject)
		{
			return;
		}
		const RowHandle SiblingRelationRow = FindRelationRow(Type, SiblingRow);
		if (SiblingRelationRow != InvalidRowHandle)
		{
			if (const FIntervalEncodedHierarchyMetadata* SiblingMetadata = ReadIntervalMetadata(Provider, SiblingRelationRow))
			{
				MaxSiblingRight = FMath::Max(MaxSiblingRight, SiblingMetadata->IntervalRight);
			}
		}
	});

	FIntervalResult Interval = CalculateDescendantInterval(
		AncestorLeft, AncestorRight, MaxSiblingRight, SettingsPtr->InitialGap);

	Metadata->IntervalLeft = Interval.Left;
	Metadata->IntervalRight = Interval.Right;

	// Non-leaf reparent: existing children's intervals are stale relative to the new
	// parent interval. Advance the type version so IsDescendantOf falls back to tree walk
	// for stale rows until ProcessRebalancing restamps them at FrameEnd.
	if (bHasDescendants)
	{
		++TypeVersions.FindOrAdd(Type);
		MarkForRebalance(Type);
	}
	// An interval inside a parent's stale interval is stale too, so the row stays unstamped and walks until the rebalance numbers it.
	Metadata->IntervalVersion = bAncestorIntervalCurrent ? TypeVersions.FindRef(Type) : 0;

	if (Interval.bNeedsRebalance)
	{
		// The emergency interval may violate strict containment (Right == AncestorRight).
		// Bump the type version so TryIntervalDescendantCheck sees a mismatch and falls
		// back to the parent-chain walk for this node until ProcessRebalancing corrects it.
		++TypeVersions.FindOrAdd(Type);
		MarkForRebalance(Type);
	}
}

void FTedsHierarchicalRelationManager::RemoveHierarchyMetadata(
	ICoreProvider& Provider, RelationTypeHandle Type, RowHandle Subject, RowHandle Object)
{
	if (TMap<RowHandle, RowHandle>* TypeMap = SubjectToRelationRow.Find(Type))
	{
		if (TypeMap->Contains(Subject))
		{
			RemapOrDetachSubject(Provider, Type, *TypeMap, Subject, Object);
		}
	}
}

void FTedsHierarchicalRelationManager::HandleRelationRowRemoved(
	ICoreProvider& Provider,
	RelationTypeHandle Type,
	RowHandle Subject,
	RowHandle Object,
	RowHandle RelationRow)
{
	// Runs for every removal path, including DestroyRelation, so this is where a root's range goes once its last child is gone.
	if (FTypeRootRanges* TypeRootRanges = RootRanges.Find(Type))
	{
		if (TypeRootRanges->Ranges.Contains(Object) && !Provider.HasRelationSubjects(Type, Object))
		{
			TypeRootRanges->Ranges.Remove(Object);
		}
	}

	if (TMap<RowHandle, RowHandle>* TypeMap = SubjectToRelationRow.Find(Type))
	{
		// The entry is already gone after DestroyRelation, or belongs to a newer relation if Subject got a new parent since.
		const RowHandle* MappedRelationRow = TypeMap->Find(Subject);
		if (MappedRelationRow && *MappedRelationRow == RelationRow)
		{
			RemapOrDetachSubject(Provider, Type, *TypeMap, Subject, Object);
		}
	}
}

/**
 * Shared interval-based fast path for IsDescendantOf.
 *
 * Attempts the O(1) interval containment check when intervals are valid and version
 * stamps match. Returns an optional: set to true/false if the interval check was
 * conclusive, or unset if a parent-chain walk fallback is needed.
 *
 * @param ReadMetadataFunction Callable: (RowHandle RelationRow) -> const FIntervalEncodedHierarchyMetadata*
 */
template<typename ReadMetadataFunctionType>
static TOptional<bool> TryIntervalDescendantCheck(
	RowHandle DescendantRelationRow,
	RowHandle AncestorRelationRow,
	EHierarchyMode Mode,
	uint32 CurrentTypeVersion,
	ReadMetadataFunctionType&& ReadMetadataFunction)
{
	if (Mode != EHierarchyMode::IntervalEncoded)
	{
		// Interval data is only maintained for IntervalEncoded relations.
		// For WalkOnly (and any future non-interval mode), skip to the parent-chain walk.
		return {};
	}

	if (DescendantRelationRow == InvalidRowHandle)
	{
		return false;
	}

	const FIntervalEncodedHierarchyMetadata* DescendantMetadata = ReadMetadataFunction(DescendantRelationRow);
	if (!DescendantMetadata)
	{
		return false;
	}

	const FIntervalEncodedHierarchyMetadata* AncestorMetadata = (AncestorRelationRow != InvalidRowHandle)
		? ReadMetadataFunction(AncestorRelationRow)
		: nullptr;

	// A relation row without metadata was removed and its cleanup hasn't run yet. The walk reads the relations as they are now.
	if (AncestorRelationRow != InvalidRowHandle && !AncestorMetadata)
	{
		return {};
	}

	// Attempt O(1) interval containment when both version stamps match the current type version.
	// Root ancestors (no relation row, so no metadata) always require the parent-chain walk.
	if (Mode == EHierarchyMode::IntervalEncoded && AncestorMetadata != nullptr)
	{
		const bool bDescendantValid =
			DescendantMetadata->IntervalLeft != 0 &&
			DescendantMetadata->IntervalVersion == CurrentTypeVersion;
		const bool bAncestorValid =
			AncestorMetadata->IntervalLeft != 0 &&
			AncestorMetadata->IntervalVersion == CurrentTypeVersion;

		if (bDescendantValid && bAncestorValid)
		{
			return IsIntervalDescendant(
				DescendantMetadata->IntervalLeft, DescendantMetadata->IntervalRight,
				AncestorMetadata->IntervalLeft,   AncestorMetadata->IntervalRight);
		}
	}

	// Interval check was not conclusive; caller must walk the parent chain.
	return {};
}

/**
 * Shared upward walk for IsDescendantOf.
 *
 * Follows every Object edge from Descendant until Ancestor is reached or no unvisited row
 * remains. A row reachable through several objects is expanded once.
 *
 * @param ForEachObjectFunction Callable: (RowHandle Subject, TFunctionRef<void(RowHandle Object)> Callback)
 */
template<typename ForEachObjectFunctionType>
static bool WalkObjectsToAncestor(RowHandle Descendant, RowHandle Ancestor, bool bAssertOnRevisit, ForEachObjectFunctionType&& ForEachObjectFunction)
{
	FMemMark Mark(FMemStack::Get());
	TSet<RowHandle, DefaultKeyFuncs<RowHandle>, FMemStackSetAllocator> VisitedRows;
	VisitedRows.Add(Descendant);
	// Intentionally not an FRowHandleArray: this is a scratch stack that needs Pop and inline storage, not sorted-set tracking.
	TArray<RowHandle, TInlineAllocator<64>> Stack;
	Stack.Push(Descendant);

	bool bReachedAncestor = false;
	while (!bReachedAncestor && !Stack.IsEmpty())
	{
		const RowHandle CurrentRow = Stack.Pop();
		ForEachObjectFunction(CurrentRow, [Ancestor, bAssertOnRevisit, &VisitedRows, &Stack, &bReachedAncestor](RowHandle ObjectRow)
		{
			if (ObjectRow == Ancestor)
			{
				bReachedAncestor = true;
			}
			else if (VisitedRows.Contains(ObjectRow))
			{
				ensureMsgf(!bAssertOnRevisit, TEXT("IsDescendantOf: cycle detected in hierarchy"));
			}
			else
			{
				VisitedRows.Add(ObjectRow);
				Stack.Push(ObjectRow);
			}
		});
	}
	return bReachedAncestor;
}

bool FTedsHierarchicalRelationManager::IsDescendantOf(
	const ICoreProvider& Provider,
	RelationTypeHandle Type,
	RowHandle Descendant,
	RowHandle Ancestor,
	bool bIncludeSelf,
	bool bExclusiveObject) const
{
	if (Ancestor == InvalidRowHandle || Descendant == InvalidRowHandle)
	{
		return false;
	}

	if (Descendant == Ancestor)
	{
		return bIncludeSelf;
	}

	// Intervals describe a single parent per row, so they only answer for exclusive-Object types.
	const FHierarchySettings* Settings = bExclusiveObject ? TypeSettings.Find(Type) : nullptr;
	if (Settings)
	{
		auto ReadMetadataViaProvider = [this, &Provider](RowHandle RelationRow) -> const FIntervalEncodedHierarchyMetadata*
		{
			return ReadIntervalMetadata(Provider, RelationRow);
		};

		TOptional<bool> IntervalResult = TryIntervalDescendantCheck(
			FindRelationRow(Type, Descendant),
			FindRelationRow(Type, Ancestor),
			Settings->Mode, TypeVersions.FindRef(Type), ReadMetadataViaProvider);

		if (IntervalResult.IsSet())
		{
			return IntervalResult.GetValue();
		}
	}

	return WalkObjectsToAncestor(Descendant, Ancestor, bExclusiveObject,
		[&Provider, Type](RowHandle Subject, TFunctionRef<void(RowHandle)> Callback)
		{
			Provider.ForEachRelationObject(Type, Subject, Callback);
		});
}

bool FTedsHierarchicalRelationManager::IsDescendantOf(
	FMassEntityManager& EntityManager,
	const FTedsRelationAdapter& RelationAdapter,
	RelationTypeHandle Type,
	RowHandle Descendant,
	RowHandle Ancestor,
	bool bIncludeSelf) const
{
	if (Ancestor == InvalidRowHandle || Descendant == InvalidRowHandle)
	{
		return false;
	}

	if (Descendant == Ancestor)
	{
		return bIncludeSelf;
	}

	// Mass only allocates relation data on the first edge, so a type without it has nothing to reach.
	if (!RelationAdapter.HasMassRelationData(Type))
	{
		return false;
	}

	// Intervals describe a single parent per row, so they only answer for exclusive-Object types.
	const bool bExclusiveObject = RelationAdapter.HasExclusiveObject(Type);
	const FHierarchySettings* Settings = bExclusiveObject ? TypeSettings.Find(Type) : nullptr;
	if (Settings)
	{
		// Read FIntervalEncodedHierarchyMetadata via Mass fragment access (no ICoreProvider needed)
		auto ReadMetadataFromMass = [&EntityManager](RowHandle RelationRow) -> const FIntervalEncodedHierarchyMetadata*
		{
			const FMassEntityHandle Entity = FMassEntityHandle::FromNumber(RelationRow.AsNumber());
			if (!EntityManager.IsEntityActive(Entity))
			{
				return nullptr;
			}
			FStructView View = EntityManager.GetFragmentDataStruct(Entity, FIntervalEncodedHierarchyMetadata::StaticStruct());
			if (!View.IsValid())
			{
				return nullptr;
			}
			return reinterpret_cast<const FIntervalEncodedHierarchyMetadata*>(View.GetMemory());
		};

		TOptional<bool> IntervalResult = TryIntervalDescendantCheck(
			FindRelationRow(Type, Descendant),
			FindRelationRow(Type, Ancestor),
			Settings->Mode, TypeVersions.FindRef(Type), ReadMetadataFromMass);

		if (IntervalResult.IsSet())
		{
			return IntervalResult.GetValue();
		}
	}

	const UE::Mass::FTypeHandle MassHandle = RelationAdapter.GetMassHandle(Type);
	return WalkObjectsToAncestor(Descendant, Ancestor, bExclusiveObject,
		[&EntityManager, MassHandle](RowHandle Subject, TFunctionRef<void(RowHandle)> Callback)
		{
			EntityManager.GetRelationManager().ForEachRelationObject(MassHandle, FMassEntityHandle::FromNumber(Subject.AsNumber()),
				[&Callback](FMassEntityHandle Object)
				{
					Callback(FTedsRowHandle{ Object.AsNumber() });
				});
		});
}

RowHandle FTedsHierarchicalRelationManager::GetHierarchyRoot(
	const ICoreProvider& Provider,
	RelationTypeHandle Type,
	RowHandle Row) const
{


	// Root nodes have no relation row; they ARE the root.
	const RowHandle RelationRow = FindRelationRow(Type, Row);
	if (RelationRow == InvalidRowHandle)
	{
		return Row;
	}

	const RowHandle Root = ReadRoot(Provider, Type, RelationRow);
	if (Root != InvalidRowHandle)
	{
		return Root;
	}

	// Fallback: walk ancestor chain to the root (with cycle guard).
	RowHandle CurrentRow = Row;
	RowHandle AncestorRow = Provider.GetRelationObject(Type, CurrentRow);
	int32 WalkDepth = 0;
	while (AncestorRow != InvalidRowHandle && ++WalkDepth < MaxHierarchyWalkDepth)
	{
		CurrentRow = AncestorRow;
		AncestorRow = Provider.GetRelationObject(Type, CurrentRow);
	}
	ensureMsgf(WalkDepth < MaxHierarchyWalkDepth,
		TEXT("GetHierarchyRoot: ancestor-chain depth exceeded limit, possible hierarchy cycle"));
	return CurrentRow;
}

int32 FTedsHierarchicalRelationManager::GetHierarchyDepth(
	const ICoreProvider& Provider,
	RelationTypeHandle Type,
	RowHandle Row) const
{


	const RowHandle RelationRow = FindRelationRow(Type, Row);
	if (RelationRow == InvalidRowHandle)
	{
		return 0;
	}

	return ReadDepth(Provider, Type, RelationRow);
}

int32 FTedsHierarchicalRelationManager::CountDescendants(
	const ICoreProvider& Provider,
	RelationTypeHandle Type,
	RowHandle Row,
	bool bAssertOnRevisit) const
{
	int32 Count = 0;
	auto CountRow = [&Count](RowHandle, RowHandle, int32)
	{
		++Count;
	};
	ICoreProvider::FRelationTraversalCallback Callback(CountRow);
	TraversePreOrder(Provider, Type, Row, TNumericLimits<int32>::Max(), bAssertOnRevisit, Callback);
	return Count;
}

void FTedsHierarchicalRelationManager::GetDescendants(
	const ICoreProvider& Provider,
	RelationTypeHandle Type,
	RowHandle Row,
	bool bAssertOnRevisit,
	TArray<RowHandle>& OutDescendants) const
{
	OutDescendants.Reset();

	// Iterative DFS with FMemStack-backed allocations (freed in one shot when Mark destructs).
	FMemMark Mark(FMemStack::Get());
	TSet<RowHandle, DefaultKeyFuncs<RowHandle>, FMemStackSetAllocator> VisitedRows;
	TArray<RowHandle, TMemStackAllocator<>> WorkStack;
	VisitedRows.Add(Row);
	Provider.ForEachRelationSubject(Type, Row, [&WorkStack](RowHandle DescendantRow) { WorkStack.Add(DescendantRow); });

	while (!WorkStack.IsEmpty())
	{
		const RowHandle CurrentRow = WorkStack.Pop();
		if (VisitedRows.Contains(CurrentRow))
		{
			ensureMsgf(!bAssertOnRevisit, TEXT("GetDescendants: cycle detected in hierarchy"));
			continue;
		}
		VisitedRows.Add(CurrentRow);
		OutDescendants.Add(CurrentRow);

		Provider.ForEachRelationSubject(Type, CurrentRow, [&WorkStack](RowHandle DescendantRow) { WorkStack.Add(DescendantRow); });
	}
}

void FTedsHierarchicalRelationManager::GetAncestors(
	const ICoreProvider& Provider,
	RelationTypeHandle Type,
	RowHandle Row,
	TArray<RowHandle>& OutAncestors) const
{

	OutAncestors.Reset();

	RowHandle CurrentRow = Provider.GetRelationObject(Type, Row);
	int32 WalkDepth = 0;
	while (CurrentRow != InvalidRowHandle && ++WalkDepth < MaxHierarchyWalkDepth)
	{
		OutAncestors.Add(CurrentRow);
		CurrentRow = Provider.GetRelationObject(Type, CurrentRow);
	}
	ensureMsgf(WalkDepth < MaxHierarchyWalkDepth,
		TEXT("GetAncestors: parent-chain depth exceeded limit, possible hierarchy cycle"));
}

void FTedsHierarchicalRelationManager::TraverseDescendants(
	const ICoreProvider& Provider,
	RelationTypeHandle Type,
	RowHandle Row,
	bool bAssertOnRevisit,
	ICoreProvider::FRelationTraversalCallback Callback,
	ICoreProvider::ETraversalOrder Order,
	int32 MaxDepth) const
{
	if (Order == ICoreProvider::ETraversalOrder::PreOrder)
	{
		TraversePreOrder(Provider, Type, Row, MaxDepth, bAssertOnRevisit, Callback);
	}
	else
	{
		TraversePostOrder(Provider, Type, Row, MaxDepth, bAssertOnRevisit, Callback);
	}
}

void FTedsHierarchicalRelationManager::TraversePreOrder(
	const ICoreProvider& Provider,
	RelationTypeHandle Type,
	RowHandle StartRow,
	int32 MaxDepth,
	bool bAssertOnRevisit,
	ICoreProvider::FRelationTraversalCallback& Callback) const
{
	struct FTraversalEntry
	{
		RowHandle Row;
		RowHandle AncestorRow;
		int32 Depth;
	};

	TSet<RowHandle> VisitedRows;
	VisitedRows.Add(StartRow);
	TArray<FTraversalEntry, TInlineAllocator<64>> Stack;
	Stack.Push({StartRow, InvalidRowHandle, 0});

	while (!Stack.IsEmpty())
	{
		const FTraversalEntry Entry = Stack.Pop();

		if (Entry.Depth > 0)
		{
			if (VisitedRows.Contains(Entry.Row))
			{
				ensureMsgf(!bAssertOnRevisit, TEXT("TraversePreOrder: cycle detected in hierarchy"));
				continue;
			}
			VisitedRows.Add(Entry.Row);
			Callback(Entry.Row, Entry.AncestorRow, Entry.Depth);
		}

		if (Entry.Depth < MaxDepth)
		{
			Provider.ForEachRelationSubject(Type, Entry.Row, [&Stack, &Entry](RowHandle DescendantRow)
			{
				Stack.Push({DescendantRow, Entry.Row, Entry.Depth + 1});
			});
		}
	}
}

void FTedsHierarchicalRelationManager::TraversePostOrder(
	const ICoreProvider& Provider,
	RelationTypeHandle Type,
	RowHandle StartRow,
	int32 MaxDepth,
	bool bAssertOnRevisit,
	ICoreProvider::FRelationTraversalCallback& Callback) const
{
	// Uses enter/exit markers: descendants are visited before their ancestor.
	struct FTraversalEntry
	{
		RowHandle Row;
		RowHandle AncestorRow;
		int32 Depth;
		bool bExiting;
	};

	TSet<RowHandle> VisitedRows;
	VisitedRows.Add(StartRow);
	TArray<FTraversalEntry, TInlineAllocator<64>> Stack;
	Stack.Push({StartRow, InvalidRowHandle, 0, false});

	while (!Stack.IsEmpty())
	{
		const FTraversalEntry Entry = Stack.Pop();

		if (Entry.bExiting)
		{
			if (Entry.Depth > 0)
			{
				Callback(Entry.Row, Entry.AncestorRow, Entry.Depth);
			}
			continue;
		}

		if (Entry.Depth > 0)
		{
			if (VisitedRows.Contains(Entry.Row))
			{
				ensureMsgf(!bAssertOnRevisit, TEXT("TraversePostOrder: cycle detected in hierarchy"));
				continue;
			}
			VisitedRows.Add(Entry.Row);
		}

		// Push exit marker (processed after all descendants)
		Stack.Push({Entry.Row, Entry.AncestorRow, Entry.Depth, true});

		if (Entry.Depth < MaxDepth)
		{
			Provider.ForEachRelationSubject(Type, Entry.Row, [&Stack, &Entry](RowHandle DescendantRow)
			{
				Stack.Push({DescendantRow, Entry.Row, Entry.Depth + 1, false});
			});
		}
	}
}

void FTedsHierarchicalRelationManager::MarkForRebalance(RelationTypeHandle Type)
{
	TypesNeedingRebalance.Add(Type);
}

void FTedsHierarchicalRelationManager::ProcessRebalancing(ICoreProvider& Provider)
{


	if (TypesNeedingRebalance.IsEmpty())
	{
		return;
	}

	for (RelationTypeHandle Type : TypesNeedingRebalance)
	{
		// IsDescendantOf only uses intervals when a row has a single parent. With several parents a row can be reached twice, which
		// the traversal would report as a cycle.
		const FHierarchySettings* SettingsPtr = TypeSettings.Find(Type);
		if (!SettingsPtr || !SettingsPtr->bExclusiveObject)
		{
			continue;
		}

		// Rows the rebalance doesn't reach, such as an orphaned subtree whose cleanup command hasn't run yet, walk until renumbered.
		++TypeVersions.FindOrAdd(Type);

		// Collect all unique hierarchy roots for this type by scanning all known subjects.
		TSet<RowHandle> RootsToRebalance;

		if (const TMap<RowHandle, RowHandle>* SubjectMap = SubjectToRelationRow.Find(Type))
		{
			for (const auto& [SubjectRow, SubjectRelationRow] : *SubjectMap)
			{
				if (!Provider.IsRowAvailable(SubjectRow))
				{
					continue;
				}
				// A subject whose object has no relation row is a child of a root. The recorded Root can't be used here,
				// since rows under a detached subtree still record the root of the tree they left.
				const FMassRelationFragment* Relation = static_cast<const FMassRelationFragment*>(
					Provider.GetColumnData(SubjectRelationRow, FMassRelationFragment::StaticStruct()));
				const RowHandle ObjectRow = Relation ? RowHandle{ Relation->Object.AsNumber() } : InvalidRowHandle;
				const bool bObjectIsRoot = ObjectRow != InvalidRowHandle && FindRelationRow(Type, ObjectRow) == InvalidRowHandle;
				if (bObjectIsRoot && Provider.IsRowAvailable(ObjectRow))
				{
					RootsToRebalance.Add(ObjectRow);
				}
			}
		}

		TArray<RowHandle, TInlineAllocator<16>> RootsWithDescendants;
		int64 TotalDescendantCount = 0;
		for (RowHandle RootRow : RootsToRebalance)
		{
			// Only types with a single parent per row get here, so a revisit is a genuine cycle.
			const int32 DescendantCount = CountDescendants(Provider, Type, RootRow, /*bAssertOnRevisit*/ true);
			if (DescendantCount > 0)
			{
				RootsWithDescendants.Add(RootRow);
				TotalDescendantCount += DescendantCount;
			}
		}

		// Number all trees of the type in one sequence, so rows of different trees never share an interval.
		// Every row takes two gaps and every tree one more to close its range.
		const int64 GapCount = FMath::Max<int64>(1, TotalDescendantCount * 2 + RootsWithDescendants.Num());
		const int64 Gap = FMath::Max<int64>(MinimumIntervalGap, RebalancedIntervalRange / GapCount);

		FTypeRootRanges& TypeRootRanges = RootRanges.FindOrAdd(Type);
		TypeRootRanges.Ranges.Reset();
		int64 RangeStart = 0;
		for (RowHandle RootRow : RootsWithDescendants)
		{
			const int64 RangeEnd = AssignIntervals(Provider, Type, RootRow, RangeStart, Gap) + Gap;
			TypeRootRanges.Ranges.Add(RootRow, FRootRange{ RangeStart, RangeEnd });
			RangeStart = RangeEnd;
		}
		TypeRootRanges.NextRangeStart = RangeStart;
	}

	TypesNeedingRebalance.Empty();
}

int64 FTedsHierarchicalRelationManager::AssignIntervals(
	ICoreProvider& Provider,
	RelationTypeHandle Type,
	RowHandle Row,
	int64 StartInterval,
	int64 Gap)
{
	// Iterative DFS with two-phase (Enter/Exit) processing:
	//   Enter: assign IntervalLeft, push children
	//   Exit:  assign IntervalRight and version stamp
	struct FIntervalEntry
	{
		RowHandle Row;
		int32 Depth;
		bool bExiting;
	};

	// Cache the version pointer once (nullptr for WalkOnly types, valid for IntervalEncoded).
	const uint32* TypeVersion = TypeVersions.Find(Type);

	int64 CurrentInterval = StartInterval;
	FMemMark Mark(FMemStack::Get());
	TSet<RowHandle, DefaultKeyFuncs<RowHandle>, FMemStackSetAllocator> VisitedRows;
	TArray<FIntervalEntry, TMemStackAllocator<>> Stack;
	Stack.Push({Row, 0, false});

	while (!Stack.IsEmpty())
	{
		const auto [CurrentRow, CurrentDepth, bExiting] = Stack.Pop();

		// On exit, assign IntervalRight (only for non-root rows that have metadata).
		if (bExiting)
		{
			const RowHandle RelationRow = FindRelationRow(Type, CurrentRow);
			if (RelationRow != InvalidRowHandle)
			{
				if (FIntervalEncodedHierarchyMetadata* Metadata = ReadIntervalMetadataMutable(Provider, RelationRow))
				{
					CurrentInterval += Gap;
					Metadata->IntervalRight = CurrentInterval;

					if (TypeVersion)
					{
						Metadata->IntervalVersion = *TypeVersion;
					}
				}
			}
			continue;
		}

		// Cycle detection (shared for both root and non-root nodes).
		if (VisitedRows.Contains(CurrentRow))
		{
			ensureMsgf(false, TEXT("AssignIntervals: cycle detected in hierarchy"));
			continue;
		}
		VisitedRows.Add(CurrentRow);

		// Assign IntervalLeft for non-root rows that have metadata.
		const RowHandle RelationRow = FindRelationRow(Type, CurrentRow);
		if (RelationRow != InvalidRowHandle)
		{
			if (FIntervalEncodedHierarchyMetadata* Metadata = ReadIntervalMetadataMutable(Provider, RelationRow))
			{
				CurrentInterval += Gap;
				Metadata->IntervalLeft = CurrentInterval;
				// Every row of the tree records the root it is numbered under and its depth below it.
				Metadata->Root = Row;
				Metadata->Depth = CurrentDepth;
			}
		}

		// Push exit marker, then descendants in reverse order for left-to-right DFS.
		Stack.Push({CurrentRow, CurrentDepth, true});

		TArray<RowHandle, TInlineAllocator<16>> DescendantRows;
		Provider.ForEachRelationSubject(Type, CurrentRow, [&DescendantRows](RowHandle DescendantRow) { DescendantRows.Add(DescendantRow); });
		for (int32 Index = DescendantRows.Num() - 1; Index >= 0; --Index)
		{
			Stack.Push({DescendantRows[Index], CurrentDepth + 1, false});
		}
	}

	return CurrentInterval;
}

FTedsHierarchicalRelationManager::FRootRange FTedsHierarchicalRelationManager::FindOrAddRootRange(
	RelationTypeHandle Type,
	RowHandle Root,
	int64 InitialGap)
{
	FTypeRootRanges& TypeRootRanges = RootRanges.FindOrAdd(Type);
	FRootRange* Range = TypeRootRanges.Ranges.Find(Root);
	if (!Range)
	{
		// Clamped so a large IntervalGap can't overflow the multiplication.
		const int64 Width = FMath::Min(InitialGap, MaxInterval / NewRootRangeScale) * NewRootRangeScale;
		const bool bFits = TypeRootRanges.NextRangeStart < MaxInterval - Width;
		const int64 Right = bFits ? TypeRootRanges.NextRangeStart + Width : MaxInterval;
		if (!bFits)
		{
			// The root gets whatever space is left, and a rebalance makes room for the roots after it.
			MarkForRebalance(Type);
		}
		Range = &TypeRootRanges.Ranges.Add(Root, FRootRange{ TypeRootRanges.NextRangeStart, Right });
		TypeRootRanges.NextRangeStart = Right;
	}
	return *Range;
}

void FTedsHierarchicalRelationManager::RemapOrDetachSubject(
	ICoreProvider& Provider, RelationTypeHandle Type, TMap<RowHandle, RowHandle>& TypeMap, RowHandle Subject, RowHandle RemovedObject)
{
	// With several parents Subject can still have another one, which then holds its hierarchy metadata.
	const FHierarchySettings* SettingsPtr = TypeSettings.Find(Type);
	if (SettingsPtr && !SettingsPtr->bExclusiveObject)
	{
		const RowHandle MappedRelationRow = TypeMap.FindRef(Subject);
		RowHandle RemainingRelationRow = InvalidRowHandle;
		RowHandle RemainingObject = InvalidRowHandle;
		bool bMappedRelationRemains = false;
		Provider.ForEachRelationBySubject(Type, Subject,
			[RemovedObject, MappedRelationRow, &RemainingRelationRow, &RemainingObject, &bMappedRelationRemains](RowHandle RelationRow,
				RowHandle Object)
			{
				if (Object != RemovedObject)
				{
					RemainingRelationRow = RelationRow;
					RemainingObject = Object;
					bMappedRelationRemains |= RelationRow == MappedRelationRow;
				}
			});
		if (RemainingRelationRow != InvalidRowHandle)
		{
			// Removing a pair that doesn't hold the metadata leaves Subject and its descendants as they are.
			if (!bMappedRelationRemains)
			{
				TypeMap.Add(Subject, RemainingRelationRow);
				// Only the relation row holding a row's metadata follows its ancestors when they move, so the remaining one can still
				// have the root and depth it got when it was created. They're taken from its parent again, as on creation.
				const RowHandle ParentRelationRow = FindRelationRow(Type, RemainingObject);
				RowHandle Root = RemainingObject;
				int32 Depth = 1;
				if (ParentRelationRow != InvalidRowHandle)
				{
					Depth += ReadDepth(Provider, Type, ParentRelationRow);
					const RowHandle ParentRoot = ReadRoot(Provider, Type, ParentRelationRow);
					if (ParentRoot != InvalidRowHandle)
					{
						Root = ParentRoot;
					}
				}
				if (SettingsPtr->Mode == EHierarchyMode::WalkOnly)
				{
					if (FWalkOnlyHierarchyMetadata* Metadata = ReadWalkOnlyMetadataMutable(Provider, RemainingRelationRow))
					{
						Metadata->Depth = Depth;
						Metadata->Root = Root;
					}
				}
				else if (FIntervalEncodedHierarchyMetadata* Metadata = ReadIntervalMetadataMutable(Provider, RemainingRelationRow))
				{
					Metadata->Depth = Depth;
					Metadata->Root = Root;
				}
				// Subject's descendants took the removed parent's root and depth, so they take the remaining parent's instead.
				if (Provider.HasRelationSubjects(Type, Subject))
				{
					UpdateDescendantRootAndDepth(Provider, Type, SettingsPtr->Mode, Subject, Root, Depth);
				}
			}
			return;
		}
	}

	TypeMap.Remove(Subject);
	// Subject is a root now, so its descendants take it as their root. A removed row's children are detached one by one.
	if (SettingsPtr && Provider.IsRowAvailable(Subject) && Provider.HasRelationSubjects(Type, Subject))
	{
		UpdateDescendantRootAndDepth(Provider, Type, SettingsPtr->Mode, Subject, Subject, 0);
	}
	RenumberDetachedSubtree(Provider, Type, Subject, SettingsPtr);
}

void FTedsHierarchicalRelationManager::RenumberDetachedSubtree(
	ICoreProvider& Provider, RelationTypeHandle Type, RowHandle Subject, const FHierarchySettings* SettingsPtr)
{
	// IsDescendantOf only uses intervals when a row has a single parent. With several parents a row can be reached twice, which
	// the traversal would report as a cycle.
	const bool bUsesIntervals = SettingsPtr && SettingsPtr->Mode == EHierarchyMode::IntervalEncoded && SettingsPtr->bExclusiveObject;
	if (!bUsesIntervals || !Provider.IsRowAvailable(Subject) || !Provider.HasRelationSubjects(Type, Subject))
	{
		return;
	}

	// Descendants of the detached row keep intervals inside its old parent's interval. Subject is a root now, so its subtree
	// is spread over a range of its own, which leaves the rest of the type's intervals valid.
	const int32 DescendantCount = CountDescendants(Provider, Type, Subject, /*bAssertOnRevisit*/ true);
	const FRootRange Range = FindOrAddRootRange(Type, Subject, SettingsPtr->InitialGap);
	const int64 Gap = (Range.Right - Range.Left) / (int64(DescendantCount) * 2 + 1);
	if (Gap >= MinimumIntervalGap)
	{
		AssignIntervals(Provider, Type, Subject, Range.Left, Gap);
	}
	else
	{
		// The subtree doesn't fit the range, so its rows walk until the rebalance renumbers the whole type.
		++TypeVersions.FindOrAdd(Type);
		MarkForRebalance(Type);
	}
}

void FTedsHierarchicalRelationManager::UpdateDescendantRootAndDepth(
	ICoreProvider& Provider, RelationTypeHandle Type, EHierarchyMode Mode, RowHandle Subject, RowHandle Root, int32 SubjectDepth)
{
	struct FDescendantEntry
	{
		RowHandle Row;
		int32 Depth;
	};

	FMemMark Mark(FMemStack::Get());
	TSet<RowHandle, DefaultKeyFuncs<RowHandle>, FMemStackSetAllocator> VisitedRows;
	TArray<FDescendantEntry, TMemStackAllocator<>> Stack;
	VisitedRows.Add(Subject);
	Stack.Push({ Subject, SubjectDepth });
	while (!Stack.IsEmpty())
	{
		const FDescendantEntry Parent = Stack.Pop();
		Provider.ForEachRelationSubject(Type, Parent.Row, [&](RowHandle Child)
		{
			const RowHandle RelationRow = FindRelationRow(Type, Child);
			if (RelationRow != InvalidRowHandle && RelationRow == Provider.FindRelation(Type, Child, Parent.Row))
			{
				bool bAlreadyVisited = false;
				VisitedRows.Add(Child, &bAlreadyVisited);
				if (ensureMsgf(!bAlreadyVisited, TEXT("UpdateDescendantRootAndDepth: cycle detected in hierarchy")))
				{
					const int32 ChildDepth = Parent.Depth + 1;
					if (Mode == EHierarchyMode::WalkOnly)
					{
						if (FWalkOnlyHierarchyMetadata* Metadata = ReadWalkOnlyMetadataMutable(Provider, RelationRow))
						{
							Metadata->Depth = ChildDepth;
							Metadata->Root = Root;
						}
					}
					else if (FIntervalEncodedHierarchyMetadata* Metadata = ReadIntervalMetadataMutable(Provider, RelationRow))
					{
						Metadata->Depth = ChildDepth;
						Metadata->Root = Root;
					}
					Stack.Push({ Child, ChildDepth });
				}
			}
		});
	}
}

} // namespace UE::Editor::DataStorage
