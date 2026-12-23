// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "DataStorage/CommonTypes.h"
#include "DataStorage/Queries/Types.h"
#include "Elements/Framework/ColumnOperationBuilder.h"
#include "Elements/Framework/TypedElementQueryCapabilities.h"
#include "Elements/Framework/TypedElementRowHandleArrayView.h"
#include "Queries/QueryContextCapabilities/ColumnOperations.h"
#include "Queries/QueryContextCapabilities/ContextEnvironment.h"
#include "Queries/QueryContextCapabilities/EditorDataStorageDynamicColumnInfo.h"
#include "Queries/QueryContextCapabilities/RelationCapabilities.h"

struct FMassEntityManager;

namespace UE::Editor::DataStorage::Queries
{
	struct FColumnOperationState;
	struct FDirectContextEnvironment;
	struct FProcessorContextEnvironment;
	struct IContextEnvironment;


	/**
	 * Direct API implementation of the ColumnManagement capability. All column add/remove operations
	 * on explicitly provided rows route through this class.
	 */
	class FColumnManagementContextCapability : public ImplementsContextCapability<ColumnManagement>
	{
	public:
		// AddColumns: direct context, single row
		static void AddColumns(FDirectContextEnvironment& Environment, RowHandle Row,
			TConstArrayView<const UScriptStruct*> ZeroInitializedColumns);
		static void AddColumns(FDirectContextEnvironment& Environment, RowHandle Row,
			TArrayView<FColumnCreationInfo> DataColumns);
		static void AddColumns(FDirectContextEnvironment& Environment, RowHandle Row,
			TArrayView<FColumnCreationInfo> DataColumns, TConstArrayView<const UScriptStruct*> ZeroInitializedColumns);

		// AddColumns: direct context, multiple rows
		static void AddColumns(FDirectContextEnvironment& Environment, FRowHandleArrayView Rows,
			TConstArrayView<const UScriptStruct*> ZeroInitializedColumns);
		static void AddColumns(FDirectContextEnvironment& Environment, FRowHandleArrayView Rows,
			TArrayView<FColumnCreationInfo> DataColumns);
		static void AddColumns(FDirectContextEnvironment& Environment, FRowHandleArrayView Rows,
			TArrayView<FColumnCreationInfo> DataColumns, TConstArrayView<const UScriptStruct*> ZeroInitializedColumns);

		// RemoveColumns: direct context
		static void RemoveColumns(FDirectContextEnvironment& Environment, RowHandle Row,
			TConstArrayView<const UScriptStruct*> Columns);
		static void RemoveColumns(FDirectContextEnvironment& Environment, FRowHandleArrayView Rows,
			TConstArrayView<const UScriptStruct*> Columns);

		// AddRemoveColumns: direct context, single row
		static void AddRemoveColumns(FDirectContextEnvironment& Environment, RowHandle Row,
			TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove);
		static void AddRemoveColumns(FDirectContextEnvironment& Environment, RowHandle Row,
			TArrayView<FColumnCreationInfo> DataColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove);
		static void AddRemoveColumns(FDirectContextEnvironment& Environment, RowHandle Row,
			TArrayView<FColumnCreationInfo> DataColumnsToAdd, TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd,
			TConstArrayView<const UScriptStruct*> ColumnsToRemove);

		// AddRemoveColumns: direct context, multiple rows
		static void AddRemoveColumns(FDirectContextEnvironment& Environment, FRowHandleArrayView Rows,
			TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove);
		static void AddRemoveColumns(FDirectContextEnvironment& Environment, FRowHandleArrayView Rows,
			TArrayView<FColumnCreationInfo> DataColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove);
		static void AddRemoveColumns(FDirectContextEnvironment& Environment, FRowHandleArrayView Rows,
			TArrayView<FColumnCreationInfo> DataColumnsToAdd, TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd,
			TConstArrayView<const UScriptStruct*> ColumnsToRemove);

		// AddColumns: processor context, single row
		static void AddColumns(FProcessorContextEnvironment& Environment, RowHandle Row,
			TConstArrayView<const UScriptStruct*> ZeroInitializedColumns);
		static void AddColumns(FProcessorContextEnvironment& Environment, RowHandle Row,
			TArrayView<FColumnCreationInfo> DataColumns);
		static void AddColumns(FProcessorContextEnvironment& Environment, RowHandle Row,
			TArrayView<FColumnCreationInfo> DataColumns, TConstArrayView<const UScriptStruct*> ZeroInitializedColumns);

		// AddColumns: processor context, multiple rows
		static void AddColumns(FProcessorContextEnvironment& Environment, FRowHandleArrayView Rows,
			TConstArrayView<const UScriptStruct*> ZeroInitializedColumns);
		static void AddColumns(FProcessorContextEnvironment& Environment, FRowHandleArrayView Rows,
			TArrayView<FColumnCreationInfo> DataColumns);
		static void AddColumns(FProcessorContextEnvironment& Environment, FRowHandleArrayView Rows,
			TArrayView<FColumnCreationInfo> DataColumns, TConstArrayView<const UScriptStruct*> ZeroInitializedColumns);

		// RemoveColumns: processor context
		static void RemoveColumns(FProcessorContextEnvironment& Environment, RowHandle Row,
			TConstArrayView<const UScriptStruct*> Columns);
		static void RemoveColumns(FProcessorContextEnvironment& Environment, FRowHandleArrayView Rows,
			TConstArrayView<const UScriptStruct*> Columns);

		// AddRemoveColumns: processor context, single row
		static void AddRemoveColumns(FProcessorContextEnvironment& Environment, RowHandle Row,
			TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove);
		static void AddRemoveColumns(FProcessorContextEnvironment& Environment, RowHandle Row,
			TArrayView<FColumnCreationInfo> DataColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove);
		static void AddRemoveColumns(FProcessorContextEnvironment& Environment, RowHandle Row,
			TArrayView<FColumnCreationInfo> DataColumnsToAdd, TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd,
			TConstArrayView<const UScriptStruct*> ColumnsToRemove);

		// AddRemoveColumns: processor context, multiple rows
		static void AddRemoveColumns(FProcessorContextEnvironment& Environment, FRowHandleArrayView Rows,
			TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove);
		static void AddRemoveColumns(FProcessorContextEnvironment& Environment, FRowHandleArrayView Rows,
			TArrayView<FColumnCreationInfo> DataColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove);
		static void AddRemoveColumns(FProcessorContextEnvironment& Environment, FRowHandleArrayView Rows,
			TArrayView<FColumnCreationInfo> DataColumnsToAdd, TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd,
			TConstArrayView<const UScriptStruct*> ColumnsToRemove);

		// AddColumns: any context, dynamic columns resolved to their generated types
		template<typename TEnvironment>
		static void AddColumns(TEnvironment& Environment, TConstArrayView<RowHandle> Rows,
			TConstArrayView<FDynamicColumnDescription> DynamicColumnDescriptions);

		// AddColumns and AddRemoveColumns that also leave and create relations: any context, single or multiple rows
		template<typename TEnvironment, typename TTarget>
			requires (std::is_same_v<TTarget, RowHandle> || std::is_same_v<TTarget, FRowHandleArrayView>)
		static void AddColumns(TEnvironment& Environment, TTarget Target,
			TConstArrayView<const UScriptStruct*> ZeroInitializedColumns, TConstArrayView<FRelationToCreate> RelationsToCreate);
		template<typename TEnvironment, typename TTarget>
			requires (std::is_same_v<TTarget, RowHandle> || std::is_same_v<TTarget, FRowHandleArrayView>)
		static void AddColumns(TEnvironment& Environment, TTarget Target, TArrayView<FColumnCreationInfo> DataColumns,
			TConstArrayView<const UScriptStruct*> ZeroInitializedColumns, TConstArrayView<FRelationToCreate> RelationsToCreate);
		template<typename TEnvironment, typename TTarget>
			requires (std::is_same_v<TTarget, RowHandle> || std::is_same_v<TTarget, FRowHandleArrayView>)
		static void AddRemoveColumns(TEnvironment& Environment, TTarget Target,
			TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove,
			TConstArrayView<FRelationToLeave> RelationsToLeave, TConstArrayView<FRelationToCreate> RelationsToCreate);
		template<typename TEnvironment, typename TTarget>
			requires (std::is_same_v<TTarget, RowHandle> || std::is_same_v<TTarget, FRowHandleArrayView>)
		static void AddRemoveColumns(TEnvironment& Environment, TTarget Target, TArrayView<FColumnCreationInfo> DataColumnsToAdd,
			TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove,
			TConstArrayView<FRelationToLeave> RelationsToLeave, TConstArrayView<FRelationToCreate> RelationsToCreate);

		template<typename TEnvironment>
		static FBuilderScope CreateBuilderScope(TEnvironment& Environment, RowHandle Row);
		template<typename TEnvironment>
		static FBatchBuilderScope CreateBuilderScope(TEnvironment& Environment, FRowHandleArrayView Rows);

		static FBuilderScope CreateStagedBuilderScope(IContextEnvironment& Environment, RowHandle Row);
		static FBatchBuilderScope CreateStagedBuilderScope(IContextEnvironment& Environment, FRowHandleArrayView Rows);

		// ApplyColumnOps: dispatch a fully accumulated FColumnOperationState as a single table transition.
		// The FMassEntityManager overload applies ops directly (no active/deferred split) and takes the
		// element sets already built by the caller. Used by FlushAll at phase boundary where all rows are
		// guaranteed active.
		static void ApplyColumnOps(FMassEntityManager& EntityManager, RowHandle Row,
			TArrayView<FColumnCreationInfo> DataColumns, FMassElementBitSet ElementsToAdd, FMassElementBitSet ElementsToRemove);
		template<typename TEnvironment>
		static void ApplyColumnOps(TEnvironment& Environment, RowHandle Row, FColumnOperationState& State);
		template<typename TEnvironment>
		static void ApplyColumnOps(TEnvironment& Environment, FRowHandleArrayView Rows, FColumnOperationState& State);
	};

	namespace Private
	{
		/** The lists of one column operation that leaves or creates relations. */
		struct FColumnOperationLists
		{
			TArrayView<FColumnCreationInfo> DataColumns;
			TConstArrayView<const UScriptStruct*> ZeroInitColumns;
			TConstArrayView<const UScriptStruct*> RemoveColumns;
			TConstArrayView<FRelationToLeave> RelationsToLeave;
			TConstArrayView<FRelationToCreate> RelationsToCreate;
		};

		/**
		 * Applies a column operation that leaves or creates relations. The relations are left first, then the target rows' columns are
		 * changed and the relations are created last. From the direct API this happens right away. From a query callback the operation is
		 * queued as one command, which applies it when the callback's phase is flushed, along with the callback's other column changes.
		 *
		 * Operations without relations don't come here. The command buffer flushes commands grouped by type rather than in the order
		 * they were pushed, so the leave, the column change and the create can't be separate commands and have to share one lambda
		 * command, with every list copied to the scratch buffer. A plain column change has nothing to order around it, so it uses the
		 * typed add and remove commands instead, which avoids those copies and lets the command buffer batch it with the other
		 * column changes of the phase.
		 */
		void ApplyColumnChangesWithRelations(FDirectContextEnvironment& Environment, FRowHandleArrayView Rows,
			const FColumnOperationLists& Operation);
		void ApplyColumnChangesWithRelations(FProcessorContextEnvironment& Environment, FRowHandleArrayView Rows,
			const FColumnOperationLists& Operation);
	} // namespace Private

	/** 
	 * Capability implementation for the current-row context. Extracts the current row and delegates. Works with any context type that has 
	 * CurrentRow and the matching FColumnManagementContextCapability overloads.
	 */
	class FCurrentRowColumnManagementContextCapability
		: public ImplementsContextCapability<CurrentRowColumnManagement>
	{
	public:
		template<typename TEnvironment>
		static void AddColumnsToCurrentRow(TEnvironment& Environment, TConstArrayView<const UScriptStruct*> ZeroInitializedColumns);
		template<typename TEnvironment>
		static void AddColumnsToCurrentRow(TEnvironment& Environment, TArrayView<FColumnCreationInfo> DataColumns);
		template<typename TEnvironment>
		static void AddColumnsToCurrentRow(TEnvironment& Environment, TArrayView<FColumnCreationInfo> DataColumns,
			TConstArrayView<const UScriptStruct*> ZeroInitializedColumns);

		template<typename TEnvironment>
		static void RemoveColumnsFromCurrentRow(TEnvironment& Environment, TConstArrayView<const UScriptStruct*> Columns);

		template<typename TEnvironment>
		static FBuilderScope CreateBuilderScopeForCurrentRow(TEnvironment& Environment);
		template<typename TEnvironment>
		static FBuilderScope CreateStagedBuilderScopeForCurrentRow(TEnvironment& Environment);

		template<typename TEnvironment>
		static void AddRemoveColumnsOnCurrentRow(TEnvironment& Environment,
			TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove);
		template<typename TEnvironment>
		static void AddRemoveColumnsOnCurrentRow(TEnvironment& Environment,
			TArrayView<FColumnCreationInfo> DataColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove);
		template<typename TEnvironment>
		static void AddRemoveColumnsOnCurrentRow(TEnvironment& Environment, TArrayView<FColumnCreationInfo> DataColumnsToAdd,
			TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove);
	};

	/** 
	 * Capability implementation for the current-batch context. Extracts the batch rows and delegates. Works with any context type that has 
	 * GetBatchRows() and the matching FColumnManagementContextCapability overloads.
	 */
	class FCurrentBatchColumnManagementContextCapability
		: public ImplementsContextCapability<CurrentBatchColumnManagement>
	{
	public:
		template<typename TEnvironment>
		static void AddColumnsToCurrentBatch(TEnvironment& Environment, TConstArrayView<const UScriptStruct*> ZeroInitializedColumns);
		template<typename TEnvironment>
		static void AddColumnsToCurrentBatch(TEnvironment& Environment, TArrayView<FColumnCreationInfo> DataColumns);
		template<typename TEnvironment>
		static void AddColumnsToCurrentBatch(TEnvironment& Environment, TArrayView<FColumnCreationInfo> DataColumns,
			TConstArrayView<const UScriptStruct*> ZeroInitializedColumns);

		template<typename TEnvironment>
		static void RemoveColumnsFromCurrentBatch(TEnvironment& Environment, TConstArrayView<const UScriptStruct*> Columns);

		template<typename TEnvironment>
		static FBatchBuilderScope CreateBuilderScopeForCurrentBatch(TEnvironment& Environment);
		template<typename TEnvironment>
		static FBatchBuilderScope CreateStagedBuilderScopeForCurrentBatch(TEnvironment& Environment);

		template<typename TEnvironment>
		static void AddRemoveColumnsOnCurrentBatch(TEnvironment& Environment,
			TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove);
		template<typename TEnvironment>
		static void AddRemoveColumnsOnCurrentBatch(TEnvironment& Environment, TArrayView<FColumnCreationInfo> DataColumnsToAdd,
			TConstArrayView<const UScriptStruct*> ColumnsToRemove);
		template<typename TEnvironment>
		static void AddRemoveColumnsOnCurrentBatch(TEnvironment& Environment, TArrayView<FColumnCreationInfo> DataColumnsToAdd,
			TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove);
	};

} // namespace UE::Editor::DataStorage::Queries

#include "Queries/QueryContextCapabilities/ColumnManagement.inl"
