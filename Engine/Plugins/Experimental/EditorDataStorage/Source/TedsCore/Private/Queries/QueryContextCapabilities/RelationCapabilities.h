// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "DataStorage/CommonTypes.h"
#include "Elements/Framework/TypedElementQueryCapabilities.h"
#include "Elements/Framework/TypedElementRowHandleArrayView.h"
#include "Queries/QueryContextCapabilities/ContextEnvironment.h"

class FName;
class UScriptStruct;

namespace UE::Editor::DataStorage
{
	class FEnvironment;
	class FScratchBuffer;
}

namespace UE::Editor::DataStorage::Queries
{
	class FRelationInfoContextCapability : public ImplementsContextCapability<RelationInfo>
	{
	public:
		static RelationTypeHandle FindRelationType(const IContextEnvironment& Environment, const FName& RelationName);
		static const UScriptStruct* GetRelationTag(const IContextEnvironment& Environment, RelationTypeHandle Type);
		static const UScriptStruct* GetRelationSubjectChangedColumn(const IContextEnvironment& Environment, RelationTypeHandle Type);
		static const UScriptStruct* GetRelationObjectChangedColumn(const IContextEnvironment& Environment, RelationTypeHandle Type);
	};

	/** Copies and stages the relation changes of a column operation. */
	class FRelationChanges
	{
	public:
		/** Copies the relations to leave into the scratch buffer, for work that runs after the caller's values are gone. */
		static TConstArrayView<FRelationToLeave> CopyRelationsToLeaveToScratch(FScratchBuffer& Scratch,
			TConstArrayView<FRelationToLeave> Relations);
		/** Copies the relations to create into the scratch buffer, with their relation row columns. The data is copied or moved there. */
		static TConstArrayView<FRelationToCreate> CopyRelationsToCreateToScratch(FScratchBuffer& Scratch,
			TConstArrayView<FRelationToCreate> Relations);

		/**
		 * Stages leaving and creating the relations. The rows' own column changes aren't staged here, and the flush stages the other
		 * row's columns of each new pair. Thread-safe.
		 */
		static void StageRelationChanges(FEnvironment& Environment, FRowHandleArrayView Rows,
			TConstArrayView<FRelationToLeave> RelationsToLeave, TConstArrayView<FRelationToCreate> RelationsToCreate);

	private:
		/**
		 * Stages leaving the relations for a staged scope, in the staged column registry. Staged leaves are applied before the staged
		 * column changes and staged creations after them. @see FTedsRelationAdapter::ApplyStagedLeaves
		 */
		static void StageLeaveRelations(FEnvironment& Environment, FRowHandleArrayView Rows, TConstArrayView<FRelationToLeave> Relations);

		/** Stages creating the relations for a staged scope. @see StageLeaveRelations */
		static void StageCreateRelations(FEnvironment& Environment, FRowHandleArrayView Rows, TConstArrayView<FRelationToCreate> Relations);
	};
} // namespace UE::Editor::DataStorage::Queries
