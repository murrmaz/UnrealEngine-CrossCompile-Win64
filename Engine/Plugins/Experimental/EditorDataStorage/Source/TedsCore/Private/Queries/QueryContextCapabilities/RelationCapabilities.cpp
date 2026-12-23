// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Queries/QueryContextCapabilities/RelationCapabilities.h"

#include "Queries/QueryContextCapabilities/ColumnOperations.h"
#include "Relations/EditorDataStorageRelationsImplementation.h"
#include "TypedElementDatabase.h"
#include "TypedElementDatabaseEnvironment.h"

namespace UE::Editor::DataStorage::Queries
{
	//
	// FRelationInfoContextCapability
	//

	RelationTypeHandle FRelationInfoContextCapability::FindRelationType(const IContextEnvironment& Environment, const FName& RelationName)
	{
		// The data storage can be asked before its environment is set up, or after it's been reset.
		const FEnvironment* TedsEnvironment = Environment.GetEnvironment();
		return TedsEnvironment ? TedsEnvironment->GetRelationAdapter().FindRelationType(RelationName) : InvalidRelationTypeHandle;
	}

	const UScriptStruct* FRelationInfoContextCapability::GetRelationTag(const IContextEnvironment& Environment, RelationTypeHandle Type)
	{
		const FEnvironment* TedsEnvironment = Environment.GetEnvironment();
		return TedsEnvironment ? TedsEnvironment->GetRelationAdapter().GetRelationTag(Type) : nullptr;
	}

	const UScriptStruct* FRelationInfoContextCapability::GetRelationSubjectChangedColumn(const IContextEnvironment& Environment,
		RelationTypeHandle Type)
	{
		const FEnvironment* TedsEnvironment = Environment.GetEnvironment();
		return TedsEnvironment ? TedsEnvironment->GetRelationAdapter().GetSubjectChangedColumn(Type) : nullptr;
	}

	const UScriptStruct* FRelationInfoContextCapability::GetRelationObjectChangedColumn(const IContextEnvironment& Environment,
		RelationTypeHandle Type)
	{
		const FEnvironment* TedsEnvironment = Environment.GetEnvironment();
		return TedsEnvironment ? TedsEnvironment->GetRelationAdapter().GetObjectChangedColumn(Type) : nullptr;
	}

	//
	// FRelationChanges
	//

	TConstArrayView<FRelationToLeave> FRelationChanges::CopyRelationsToLeaveToScratch(FScratchBuffer& Scratch,
		TConstArrayView<FRelationToLeave> Relations)
	{
		static_assert(std::is_trivially_copyable_v<FRelationToLeave>, "The relations are copied to the scratch buffer with Memcpy.");
		TArrayView<FRelationToLeave> ScratchRelations = Scratch.AllocateUninitializedArray<FRelationToLeave>(Relations.Num());
		FMemory::Memcpy(ScratchRelations.GetData(), Relations.GetData(), Relations.NumBytes());
		return ScratchRelations;
	}

	TConstArrayView<FRelationToCreate> FRelationChanges::CopyRelationsToCreateToScratch(FScratchBuffer& Scratch,
		TConstArrayView<FRelationToCreate> Relations)
	{
		TArrayView<FRelationToCreate> ScratchRelations = Scratch.AllocateUninitializedArray<FRelationToCreate>(Relations.Num());
		FRelationToCreate* Destination = ScratchRelations.GetData();
		for (const FRelationToCreate& Relation : Relations)
		{
			new(Destination++) FRelationToCreate
			{
				.RelationType = Relation.RelationType,
				.Match = Relation.Match,
				.OtherRow = Relation.OtherRow,
				.RelationRowDataColumns = Relation.RelationRowDataColumns.IsEmpty()
					? TArrayView<FColumnCreationInfo>()
					: CopyDataColumnsToScratch(Scratch, Relation.RelationRowDataColumns),
				.RelationRowZeroInitColumns = CopyColumnTypesToScratch(Scratch, Relation.RelationRowZeroInitColumns)
			};
		}
		return ScratchRelations;
	}

	void FRelationChanges::StageLeaveRelations(FEnvironment& Environment, FRowHandleArrayView Rows,
		TConstArrayView<FRelationToLeave> Relations)
	{
		if (!Rows.IsEmpty() && !Relations.IsEmpty())
		{
			FScratchBuffer& Scratch = Environment.GetScratchBuffer();
			Environment.GetStagedColumnRegistry().StageRelations(Scratch, CopyRowHandlesToScratch(Scratch, Rows),
				CopyRelationsToLeaveToScratch(Scratch, Relations), {});
		}
	}

	void FRelationChanges::StageCreateRelations(FEnvironment& Environment, FRowHandleArrayView Rows,
		TConstArrayView<FRelationToCreate> Relations)
	{
		if (!Rows.IsEmpty() && !Relations.IsEmpty())
		{
			FScratchBuffer& Scratch = Environment.GetScratchBuffer();
			Environment.GetStagedColumnRegistry().StageRelations(Scratch, CopyRowHandlesToScratch(Scratch, Rows), {},
				CopyRelationsToCreateToScratch(Scratch, Relations));
		}
	}

	void FRelationChanges::StageRelationChanges(FEnvironment& Environment, FRowHandleArrayView Rows,
		TConstArrayView<FRelationToLeave> RelationsToLeave, TConstArrayView<FRelationToCreate> RelationsToCreate)
	{
		StageLeaveRelations(Environment, Rows, RelationsToLeave);
		StageCreateRelations(Environment, Rows, RelationsToCreate);
	}
} // namespace UE::Editor::DataStorage::Queries
