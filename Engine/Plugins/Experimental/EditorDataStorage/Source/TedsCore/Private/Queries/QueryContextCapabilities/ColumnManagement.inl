// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

namespace UE::Editor::DataStorage::Queries
{
	template<typename TEnvironment>
	void FCurrentRowColumnManagementContextCapability::AddColumnsToCurrentRow(
		TEnvironment& Environment, TConstArrayView<const UScriptStruct*> ZeroInitializedColumns)
	{
		FColumnManagementContextCapability::AddColumns(Environment, Environment.CurrentRow, ZeroInitializedColumns);
	}

	template<typename TEnvironment>
	void FCurrentRowColumnManagementContextCapability::AddColumnsToCurrentRow(
		TEnvironment& Environment, TArrayView<FColumnCreationInfo> DataColumns)
	{
		FColumnManagementContextCapability::AddColumns(Environment, Environment.CurrentRow, DataColumns);
	}

	template<typename TEnvironment>
	void FCurrentRowColumnManagementContextCapability::AddColumnsToCurrentRow(TEnvironment& Environment,
		TArrayView<FColumnCreationInfo> DataColumns, TConstArrayView<const UScriptStruct*> ZeroInitializedColumns)
	{
		FColumnManagementContextCapability::AddColumns(Environment, Environment.CurrentRow, DataColumns, ZeroInitializedColumns);
	}

	template<typename TEnvironment>
	void FCurrentRowColumnManagementContextCapability::RemoveColumnsFromCurrentRow(
		TEnvironment& Environment, TConstArrayView<const UScriptStruct*> Columns)
	{
		FColumnManagementContextCapability::RemoveColumns(Environment, Environment.CurrentRow, Columns);
	}

	template<typename TEnvironment>
	FBuilderScope FCurrentRowColumnManagementContextCapability::CreateBuilderScopeForCurrentRow(TEnvironment& Environment)
	{
		return FColumnManagementContextCapability::CreateBuilderScope(Environment, Environment.CurrentRow);
	}

	template<typename TEnvironment>
	FBuilderScope FCurrentRowColumnManagementContextCapability::CreateStagedBuilderScopeForCurrentRow(TEnvironment& Environment)
	{
		return FColumnManagementContextCapability::CreateStagedBuilderScope(Environment, Environment.CurrentRow);
	}

	template<typename TEnvironment>
	void FCurrentRowColumnManagementContextCapability::AddRemoveColumnsOnCurrentRow(TEnvironment& Environment,
		TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove)
	{
		FColumnManagementContextCapability::AddRemoveColumns(
			Environment, Environment.CurrentRow, ZeroInitializedColumnsToAdd, ColumnsToRemove);
	}

	template<typename TEnvironment>
	void FCurrentRowColumnManagementContextCapability::AddRemoveColumnsOnCurrentRow(TEnvironment& Environment,
		TArrayView<FColumnCreationInfo> DataColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove)
	{
		FColumnManagementContextCapability::AddRemoveColumns(Environment, Environment.CurrentRow, DataColumnsToAdd, ColumnsToRemove);
	}

	template<typename TEnvironment>
	void FCurrentRowColumnManagementContextCapability::AddRemoveColumnsOnCurrentRow(TEnvironment& Environment,
		TArrayView<FColumnCreationInfo> DataColumnsToAdd,
		TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove)
	{
		FColumnManagementContextCapability::AddRemoveColumns(
			Environment, Environment.CurrentRow, DataColumnsToAdd, ZeroInitializedColumnsToAdd, ColumnsToRemove);
	}

	template<typename TEnvironment>
	void FCurrentBatchColumnManagementContextCapability::AddColumnsToCurrentBatch(
		TEnvironment& Environment, TConstArrayView<const UScriptStruct*> ZeroInitializedColumns)
	{
		FColumnManagementContextCapability::AddColumns(Environment, Environment.GetBatchRows(), ZeroInitializedColumns);
	}

	template<typename TEnvironment>
	void FCurrentBatchColumnManagementContextCapability::AddColumnsToCurrentBatch(
		TEnvironment& Environment, TArrayView<FColumnCreationInfo> DataColumns)
	{
		FColumnManagementContextCapability::AddColumns(Environment, Environment.GetBatchRows(), DataColumns);
	}

	template<typename TEnvironment>
	void FCurrentBatchColumnManagementContextCapability::AddColumnsToCurrentBatch(TEnvironment& Environment,
		TArrayView<FColumnCreationInfo> DataColumns, TConstArrayView<const UScriptStruct*> ZeroInitializedColumns)
	{
		FColumnManagementContextCapability::AddColumns(Environment, Environment.GetBatchRows(), DataColumns, ZeroInitializedColumns);
	}

	template<typename TEnvironment>
	void FCurrentBatchColumnManagementContextCapability::RemoveColumnsFromCurrentBatch(
		TEnvironment& Environment, TConstArrayView<const UScriptStruct*> Columns)
	{
		FColumnManagementContextCapability::RemoveColumns(Environment, Environment.GetBatchRows(), Columns);
	}

	template<typename TEnvironment>
	FBatchBuilderScope FCurrentBatchColumnManagementContextCapability::CreateBuilderScopeForCurrentBatch(TEnvironment& Environment)
	{
		return FColumnManagementContextCapability::CreateBuilderScope(Environment, Environment.GetBatchRows());
	}

	template<typename TEnvironment>
	FBatchBuilderScope FCurrentBatchColumnManagementContextCapability::CreateStagedBuilderScopeForCurrentBatch(TEnvironment& Environment)
	{
		return FColumnManagementContextCapability::CreateStagedBuilderScope(Environment, Environment.GetBatchRows());
	}

	template<typename TEnvironment>
	void FCurrentBatchColumnManagementContextCapability::AddRemoveColumnsOnCurrentBatch(TEnvironment& Environment,
		TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove)
	{
		FColumnManagementContextCapability::AddRemoveColumns(
			Environment, Environment.GetBatchRows(), ZeroInitializedColumnsToAdd, ColumnsToRemove);
	}

	template<typename TEnvironment>
	void FCurrentBatchColumnManagementContextCapability::AddRemoveColumnsOnCurrentBatch(TEnvironment& Environment,
		TArrayView<FColumnCreationInfo> DataColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove)
	{
		FColumnManagementContextCapability::AddRemoveColumns(Environment, Environment.GetBatchRows(), DataColumnsToAdd, ColumnsToRemove);
	}

	template<typename TEnvironment>
	void FCurrentBatchColumnManagementContextCapability::AddRemoveColumnsOnCurrentBatch(TEnvironment& Environment,
		TArrayView<FColumnCreationInfo> DataColumnsToAdd,
		TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove)
	{
		FColumnManagementContextCapability::AddRemoveColumns(
			Environment, Environment.GetBatchRows(), DataColumnsToAdd, ZeroInitializedColumnsToAdd, ColumnsToRemove);
	}

	template<typename TEnvironment>
	void FColumnManagementContextCapability::AddColumns(TEnvironment& Environment, TConstArrayView<RowHandle> Rows,
		TConstArrayView<FDynamicColumnDescription> DynamicColumnDescriptions)
	{
		TArray<const UScriptStruct*, TInlineAllocator<8>> ColumnTypes;
		ColumnTypes.Reserve(DynamicColumnDescriptions.Num());
		for (const FDynamicColumnDescription& Description : DynamicColumnDescriptions)
		{
			if (const UScriptStruct* ColumnType = FDynamicColumnInfoContextCapability::GenerateDynamicColumnType(
				Environment, *Description.TemplateType, Description.Identifier))
			{
				ColumnTypes.Add(ColumnType);
			}
		}
		AddColumns(Environment, FRowHandleArrayView(Rows, FRowHandleArrayView::EFlags::None), ColumnTypes);
	}

	namespace Private
	{
		inline FRowHandleArrayView ToRowHandleArrayView(const RowHandle& Row)
		{
			return FRowHandleArrayView(&Row, 1, FRowHandleArrayView::EFlags::IsSorted | FRowHandleArrayView::EFlags::IsUnique);
		}

		inline FRowHandleArrayView ToRowHandleArrayView(FRowHandleArrayView Rows)
		{
			return Rows;
		}
	} // namespace Private

	template<typename TEnvironment, typename TTarget>
		requires (std::is_same_v<TTarget, RowHandle> || std::is_same_v<TTarget, FRowHandleArrayView>)
	void FColumnManagementContextCapability::AddColumns(TEnvironment& Environment, TTarget Target,
		TConstArrayView<const UScriptStruct*> ZeroInitializedColumns, TConstArrayView<FRelationToCreate> RelationsToCreate)
	{
		if (RelationsToCreate.IsEmpty())
		{
			AddColumns(Environment, Target, ZeroInitializedColumns);
		}
		else
		{
			Private::ApplyColumnChangesWithRelations(Environment, Private::ToRowHandleArrayView(Target),
				Private::FColumnOperationLists{ .ZeroInitColumns = ZeroInitializedColumns, .RelationsToCreate = RelationsToCreate });
		}
	}

	template<typename TEnvironment, typename TTarget>
		requires (std::is_same_v<TTarget, RowHandle> || std::is_same_v<TTarget, FRowHandleArrayView>)
	void FColumnManagementContextCapability::AddColumns(TEnvironment& Environment, TTarget Target, TArrayView<FColumnCreationInfo> DataColumns,
		TConstArrayView<const UScriptStruct*> ZeroInitializedColumns, TConstArrayView<FRelationToCreate> RelationsToCreate)
	{
		if (RelationsToCreate.IsEmpty())
		{
			AddColumns(Environment, Target, DataColumns, ZeroInitializedColumns);
		}
		else
		{
			Private::ApplyColumnChangesWithRelations(Environment, Private::ToRowHandleArrayView(Target),
				Private::FColumnOperationLists
				{
					.DataColumns = DataColumns,
					.ZeroInitColumns = ZeroInitializedColumns,
					.RelationsToCreate = RelationsToCreate
				});
		}
	}

	template<typename TEnvironment, typename TTarget>
		requires (std::is_same_v<TTarget, RowHandle> || std::is_same_v<TTarget, FRowHandleArrayView>)
	void FColumnManagementContextCapability::AddRemoveColumns(TEnvironment& Environment, TTarget Target,
		TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove,
		TConstArrayView<FRelationToLeave> RelationsToLeave, TConstArrayView<FRelationToCreate> RelationsToCreate)
	{
		if (!RelationsToLeave.IsEmpty() || !RelationsToCreate.IsEmpty())
		{
			Private::ApplyColumnChangesWithRelations(Environment, Private::ToRowHandleArrayView(Target),
				Private::FColumnOperationLists
				{
					.ZeroInitColumns = ZeroInitializedColumnsToAdd,
					.RemoveColumns = ColumnsToRemove,
					.RelationsToLeave = RelationsToLeave,
					.RelationsToCreate = RelationsToCreate
				});
		}
		else if (!ZeroInitializedColumnsToAdd.IsEmpty())
		{
			AddRemoveColumns(Environment, Target, ZeroInitializedColumnsToAdd, ColumnsToRemove);
		}
		else if (!ColumnsToRemove.IsEmpty())
		{
			// Removing a relation type that isn't registered records nothing, so the list can be empty.
			RemoveColumns(Environment, Target, ColumnsToRemove);
		}
	}

	template<typename TEnvironment, typename TTarget>
		requires (std::is_same_v<TTarget, RowHandle> || std::is_same_v<TTarget, FRowHandleArrayView>)
	void FColumnManagementContextCapability::AddRemoveColumns(TEnvironment& Environment, TTarget Target,
		TArrayView<FColumnCreationInfo> DataColumnsToAdd, TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd,
		TConstArrayView<const UScriptStruct*> ColumnsToRemove, TConstArrayView<FRelationToLeave> RelationsToLeave,
		TConstArrayView<FRelationToCreate> RelationsToCreate)
	{
		if (!RelationsToLeave.IsEmpty() || !RelationsToCreate.IsEmpty())
		{
			Private::ApplyColumnChangesWithRelations(Environment, Private::ToRowHandleArrayView(Target),
				Private::FColumnOperationLists
				{
					.DataColumns = DataColumnsToAdd,
					.ZeroInitColumns = ZeroInitializedColumnsToAdd,
					.RemoveColumns = ColumnsToRemove,
					.RelationsToLeave = RelationsToLeave,
					.RelationsToCreate = RelationsToCreate
				});
		}
		else
		{
			AddRemoveColumns(Environment, Target, DataColumnsToAdd, ZeroInitializedColumnsToAdd, ColumnsToRemove);
		}
	}

	namespace Private
	{
		// Routes a column operation to the matching AddColumns or AddRemoveColumns overload for the given environment and row target.
		// Each flag is tested exactly once. The overloads leave and create the relations in the same operation, and fall back to the
		// overloads without relations when there are none.
		template<typename TEnvironment, typename TTarget>
		void ApplyColumnChanges(TEnvironment& Environment, TTarget Target, EColumnOperationFlags Flags, const FColumnOperationLists& Lists)
		{
			const bool bHasData = EnumHasAnyFlags(Flags, EColumnOperationFlags::HasData);
			const bool bHasZeroInit = EnumHasAnyFlags(Flags, EColumnOperationFlags::HasZeroInit);
			const bool bHasRemoves = EnumHasAnyFlags(Flags, EColumnOperationFlags::HasRemoves);
			if (bHasRemoves)
			{
				if (bHasData)
				{
					FColumnManagementContextCapability::AddRemoveColumns(Environment, Target, Lists.DataColumns, Lists.ZeroInitColumns,
						Lists.RemoveColumns, Lists.RelationsToLeave, Lists.RelationsToCreate);
				}
				else
				{
					FColumnManagementContextCapability::AddRemoveColumns(
						Environment, Target, Lists.ZeroInitColumns, Lists.RemoveColumns, Lists.RelationsToLeave, Lists.RelationsToCreate);
				}
			}
			else if (bHasData)
			{
				FColumnManagementContextCapability::AddColumns(
					Environment, Target, Lists.DataColumns, Lists.ZeroInitColumns, Lists.RelationsToCreate);
			}
			else if (bHasZeroInit)
			{
				FColumnManagementContextCapability::AddColumns(Environment, Target, Lists.ZeroInitColumns, Lists.RelationsToCreate);
			}
		}

		// Routes a fully accumulated FColumnOperationState, see above.
		template<typename TEnvironment, typename TTarget>
		void ApplyColumnChanges(TEnvironment& Environment, TTarget Target, FColumnOperationState& State)
		{
			ApplyColumnChanges(Environment, Target, State.OperationFlags,
				FColumnOperationLists
				{
					.DataColumns = State.DataColumns,
					.ZeroInitColumns = State.ZeroInitColumns,
					.RemoveColumns = State.RemoveColumns,
					.RelationsToLeave = State.RelationsToLeave,
					.RelationsToCreate = State.RelationsToCreate
				});
		}
	} // namespace Private

	// Secures the data of the target rows and of the relation rows, for scopes that hold on to it past the statement that added it.
	inline void SecureOperationDataToScratch(FScratchBuffer& Scratch, FColumnOperationState& State)
	{
		SecureDataColumnsToScratch(Scratch, State.DataColumns);
		SecureDataColumnsToScratch(Scratch, State.GetRelationRowDataColumns());
	}

	template<typename TEnvironment>
	void FColumnManagementContextCapability::ApplyColumnOps(TEnvironment& Environment, RowHandle Row, FColumnOperationState& State)
	{
		Private::ApplyColumnChanges(Environment, Row, State);
	}

	template<typename TEnvironment>
	void FColumnManagementContextCapability::ApplyColumnOps(TEnvironment& Environment, FRowHandleArrayView Rows, FColumnOperationState& State)
	{
		Private::ApplyColumnChanges(Environment, Rows, State);
	}

	template<typename TEnvironment>
	FBuilderScope FColumnManagementContextCapability::CreateBuilderScope(TEnvironment& Environment, RowHandle Row)
	{
		auto DispatchFn = [](void* ContextPtr, const RowHandle& TargetRow, FColumnOperationState& State)
		{
			TEnvironment* Env = static_cast<TEnvironment*>(ContextPtr);
			ApplyColumnOps(*Env, TargetRow, State);
		};
		auto SecureFn = [](void* ContextPtr, FColumnOperationState& State)
		{
			TEnvironment* Env = static_cast<TEnvironment*>(ContextPtr);
			SecureOperationDataToScratch(Env->GetEnvironment()->GetScratchBuffer(), State);
		};
		return FBuilderScope{&Environment, DispatchFn, Row, SecureFn};
	}

	template<typename TEnvironment>
	FBatchBuilderScope FColumnManagementContextCapability::CreateBuilderScope(TEnvironment& Environment, FRowHandleArrayView Rows)
	{
		auto DispatchFn = [](void* ContextPtr, const FRowHandleArrayView& TargetRows, FColumnOperationState& State)
		{
			TEnvironment* Env = static_cast<TEnvironment*>(ContextPtr);
			ApplyColumnOps(*Env, TargetRows, State);
		};
		auto SecureFn = [](void* ContextPtr, FColumnOperationState& State)
		{
			TEnvironment* Env = static_cast<TEnvironment*>(ContextPtr);
			SecureOperationDataToScratch(Env->GetEnvironment()->GetScratchBuffer(), State);
		};
		return FBatchBuilderScope{&Environment, DispatchFn, Rows, SecureFn};
	}

} // namespace UE::Editor::DataStorage::Queries
