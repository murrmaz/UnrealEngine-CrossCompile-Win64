// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Mechanic to declare TEDS capabilities.
// Do not include #pragma once here or any other guards against repeated inclusion as this file is meant to be included multiple times.
// This file contains the definitions of all available query capabilities. The macros get expended in various ways to generate interfaces,
// function forwarders, contexts, etc.

// Adding an additional line to see if this works after a change, plus some more.

/**
 * Capability to provide information about tables.
 */
CapabilityStart(TableInfo, EContextCapabilityFlags::SupportsSingle | EContextCapabilityFlags::SupportsBatch)
	/** Checks if the provided table handle is pointing to a valid table. A table handle of value `InvalidTableHandle` is considered invalid. */
	ConstFunction1(TableInfo, bool, IsTableValid, (TableHandle, Table))
	/**
	 * Returns a previously registered table with the provided name or InvalidTableHandle if not found.
	 * This function will always return the registered version of the table and never any of the dynamically created variants.
	 */
	ConstFunction1(TableInfo, TableHandle, FindTable, (const FName&, TableName))
	/** Finds the table the row is stored in. */
	ConstFunction1(TableInfo, TableHandle, FindTable, (RowHandle, Row))
	/** Lists the handles for all tables. */
	ConstFunction1(TableInfo, void, ListTables, (TFunctionRef<void(TableHandle)>, Callback))
	/** Lists the handles for all tables of a specific type. */
	ConstFunction2(TableInfo, void, ListTables, (ETableType, TableType), (TFunctionRef<void(TableHandle)>, Callback))
	/** Lists all the columns in a table. */
	ConstFunction2(TableInfo, void, ListTableColumns, (TableHandle, Table), (TFunctionRef<bool(const UScriptStruct*)>, Callback))
	/** Returns true if the table contains the requested columns, otherwise false. */
	ConstFunction2(TableInfo, bool, TableHasColumns, (TableHandle, Table), (TConstArrayView<const UScriptStruct*>, Columns))
	/**
	 * Returns various bits of information about the table. If the handle doesn't reference a valid table the returned view
	 * is empty, with Type set to ETableType::Invalid and both tags null.
	 */
	ConstFunction1(TableInfo, FTableInfoView, GetTableInfo, (TableHandle, Table))
	/**
	 * Returns various bits of information about the table registered under the given name. If no table is registered under
	 * that name the returned view is empty, with Type set to ETableType::Invalid and both tags null.
	 */
	ConstFunction1(TableInfo, FTableInfoView, GetTableInfo, (const FName&, TableName))
	/** Lists all rows in a table. The callback may be called multiple times, once for each chunk in the table. */
	ConstFunction2(TableInfo, void, ListTableRows, (TableHandle, Table), (TFunctionRef<void(FRowHandleArrayView)>, Callback))
	/** Lists all the domain names for foreign keys that have been registered with this table. */
	ConstFunction3(TableInfo, void, ListTableForeignKeyDomains, (TableHandle, Table), (bool, bIncludeSources), (TFunctionRef<void(const FName&)>, Callback))

	/**
	 * Returns true if the given row belongs to the provided table or any of its dynamic variants.
	 * Rows in derivative tables are not matched, as derivative tables are considered distinct from their source table.
	 * Returns false if the handle doesn't reference a valid table.
	 */
	ConstFunction2(TableInfo, bool, IsInTable, (RowHandle, Row), (TableHandle, Table))
	/**
	 * Returns true if the given row belongs to the table registered under the given name, or any of its dynamic variants.
	 * Rows in derivative tables are not matched, as derivative tables are considered distinct from their source table.
	 * Returns false if no table is registered under that name.
	 */
	ConstFunction2(TableInfo, bool, IsInTable, (RowHandle, Row), (const FName&, TableName))
	/**
	 * Returns true if the given row belongs to the provided table, one of its dynamic variants, or any table derived
	 * from it. The table itself is included, so this is a superset of IsInTable; use it when derivative tables should match too.
	 * Returns false if the handle doesn't reference a valid table.
	 */
	ConstFunction2(TableInfo, bool, IsDerivedFromTable, (RowHandle, Row), (TableHandle, Table))
	/**
	 * Returns true if the given row belongs to the table registered under the given name, one of its dynamic variants,
	 * or any table derived from it. The table itself is included.
	 * Returns false if no table is registered under that name.
	 */
	ConstFunction2(TableInfo, bool, IsDerivedFromTable, (RowHandle, Row), (const FName&, TableName))

#if defined(WithWrappers)
	/** Returns true if the table contains the requested columns, otherwise false. */
	template<TColumnType... ColumnTypes>
	bool TableHasColumns(TableHandle Table) const
	{
		return this->TableHasColumns(Table, TConstArrayView<const UScriptStruct*>({ ColumnTypes::StaticStruct()... }));
	}

	DeprecatedFunction(6.0, "Use `GetTableInfo` and retrieve the id tag.")
	inline const UScriptStruct* GetTagForTable(TableHandle Table) const
	{
		FTableInfoView Info = this->GetTableInfo(Table);
		return Info.Type == ETableType::Invalid ? nullptr : Info.IdTag;
	}
	DeprecatedFunction(6.0, "Use `GetTableInfo` and retrieve the id tag.")
	inline const UScriptStruct* GetTagForTable(const FName& TableName) const
	{
		FTableInfoView Info = this->GetTableInfo(TableName);
		return Info.Type == ETableType::Invalid ? nullptr : Info.IdTag;
	}
#endif
CapabilityEnd(TableInfo)

/**
 * Capability to provide information about the currently active table.
 */
CapabilityStart(CurrentTableInfo, EContextCapabilityFlags::SupportsSingle | EContextCapabilityFlags::SupportsBatch)
	/** Returns the handle to the table that's currently being used in the context. */
	ConstFunction0(CurrentTableInfo, TableHandle, GetCurrentTable)
	/** Returns true if the current table contains the requested columns, otherwise false. */
	ConstFunction1(CurrentTableInfo, bool, CurrentTableHasColumns, (TConstArrayView<const UScriptStruct*>, Columns))
	/** Returns various bits of information about the table currently being processed. */
	ConstFunction0(CurrentTableInfo, FTableInfoView, GetInfoForCurrentTable)

#if defined(WithWrappers)
	/** Returns true if the current table contains the requested columns, otherwise false. */
	template<TColumnType... ColumnTypes>
	bool CurrentTableHasColumns() const
	{
		return this->CurrentTableHasColumns(TConstArrayView<const UScriptStruct*>({ ColumnTypes::StaticStruct()... }));
	}

	DeprecatedFunction(6.0, "Use `GetInfoForCurrentTable` and retrieve the id tag.")
	inline const UScriptStruct* GetTagForCurrentTable() const
	{
		FTableInfoView Info = this->GetInfoForCurrentTable();
		return Info.Type == ETableType::Invalid ? nullptr : Info.IdTag;
	}
#endif
CapabilityEnd(CurrentTableInfo)

/**
 * Capability to allow managing tables.
 */
CapabilityStart(TableManagement, EContextCapabilityFlags::SupportsSingle | EContextCapabilityFlags::SupportsBatch)
	/** Register a table by name. */
	Function2(TableManagement, TableHandle, RegisterTable, (TConstArrayView<const UScriptStruct*>, Columns), (const FName&, TableName))
	/** Register a table by name with additional configuration options. */
	Function3(TableManagement, TableHandle, RegisterTable, \
		(TConstArrayView<const UScriptStruct*>, Columns), (const FName&, TableName), (FTableRegistrationOptions, Options))
	/**
	 * Register a table by name with relations as part of its composition. Rows of the table, and of tables derived from it, don't move
	 * to another table when they join one of the listed relations. The relation types have to be registered before the table. A row
	 * in such a table doesn't necessarily take part in the relation, so check through the relation functions rather than the columns.
	 */
	Function4(TableManagement, TableHandle, RegisterTable, (TConstArrayView<const UScriptStruct*>, Columns), \
		(TConstArrayView<Queries::TRelation<Queries::ERelationMatch::IsIn>>, Relations), (const FName&, TableName), \
		(FTableRegistrationOptions, Options))
	/**
	 * Register a function that's used to generate a foreign key for a particular row. Foreign keys create a unique identifier that
	 * represents the row for a specific domain.
	 */
	Function3(TableManagement, void, RegisterTableForeignKey, \
		(TableHandle, Table), (const FName&, Domain), (const Queries::TConstQueryFunction<FForeignKey>&, KeyConstructor))
	/**
	 * Register a function that's used to generate a foreign key for a particular row. Foreign keys create a unique identifier that
	 * represents the row for a specific domain.
	 */
	Function3(TableManagement, void, RegisterTableForeignKey, \
		(TableHandle, Table), (const FName&, Domain), (Queries::TConstQueryFunction<FForeignKey>&&, KeyConstructor))
	/**
	 * Removes every row stored in the table, including rows in its variants but not in tables derived from it. The table itself stays
	 * registered. A variant is part of the table it was generated from, so passing a variant clears that table as a whole. Relation
	 * tables aren't supported, use DestroyRelation for their rows instead.
	 */
	Function1(TableManagement, void, RemoveAllRowsInTable, (TableHandle, Table))

	/** Creates a foreign key for the provided row using the table the row is stored in and the assigned domain. */
	ConstFunction2(TableManagement, FForeignKey, BuildForeignKey, (const FName&, Domain), (RowHandle, Row))

#if defined(WithWrappers)
	/**
	 * Register a table by name. Columns, tags and relations with a compile-time name can be freely mixed as template arguments, for
	 * instance RegisterTable<FMyColumn, TRelation<ERelationMatch::IsIn, "ChildOf">>(Name).
	 */
	template<Queries::TTableCompositionType... Types>
	TableHandle RegisterTable(const FName& TableName)
	{
		return this->template RegisterTable<Types...>(
			TableName, TConstArrayView<Queries::TRelation<Queries::ERelationMatch::IsIn>>(), FTableRegistrationOptions{});
	}

	/** Register a table by name with additional configuration options. */
	template<Queries::TTableCompositionType... Types>
	TableHandle RegisterTable(const FName& TableName, const FTableRegistrationOptions& Options)
	{
		return this->template RegisterTable<Types...>(TableName, TConstArrayView<Queries::TRelation<Queries::ERelationMatch::IsIn>>(),
			Options);
	}

	/** Register a table by name with relations only known at runtime, e.g. RegisterTable<FMyColumn>(Name, { TRelation(ChildOf) }). */
	template<Queries::TTableCompositionType... Types>
	TableHandle RegisterTable(const FName& TableName, TConstArrayView<Queries::TRelation<Queries::ERelationMatch::IsIn>> Relations)
	{
		return this->template RegisterTable<Types...>(TableName, Relations, FTableRegistrationOptions{});
	}

	/** Register a table by name with relations that are only known at runtime and additional configuration options. */
	template<Queries::TTableCompositionType... Types>
	TableHandle RegisterTable(const FName& TableName, TConstArrayView<Queries::TRelation<Queries::ERelationMatch::IsIn>> Relations,
		const FTableRegistrationOptions& Options)
	{
		TArray<const UScriptStruct*, TInlineAllocator<sizeof...(Types) + 1>> Columns;
		TArray<Queries::TRelation<Queries::ERelationMatch::IsIn>, TInlineAllocator<sizeof...(Types) + 1>> AllRelations(Relations);
		(Queries::Private::AddToTableComposition<Types>(Columns, AllRelations), ...);
		return AllRelations.IsEmpty()
			? this->RegisterTable(TConstArrayView<const UScriptStruct*>(Columns), TableName, Options)
			: this->RegisterTable(TConstArrayView<const UScriptStruct*>(Columns),
				TConstArrayView<Queries::TRelation<Queries::ERelationMatch::IsIn>>(AllRelations), TableName, Options);
	}

	/**
	 * Register a function that's used to generate a foreign key for a particular row. Foreign keys create a unique identifier that
	 * represents the row for a specific domain.
	 */
	template<FunctionType Function>
	void RegisterTableForeignKey(TableHandle Table, const FName& Domain, Function&& Callback)
	{
		RegisterTableForeignKey(Table, Domain, BuildConstQueryFunction<FForeignKey>(Forward<Function>(Callback)));
	}

	DeprecatedFunction(5.8, "Use the version of `RegisterTable` that takes a `FTableRegistrationOptions`.")
	inline TableHandle RegisterTable(TableHandle SourceTable, TConstArrayView<const UScriptStruct*> ColumnList, const FName& TableName)
	{
		return this->RegisterTable(ColumnList, TableName, FTableRegistrationOptions{ .SourceTable = SourceTable });
	}

	template<TColumnType... ColumnTypes>
	DeprecatedFunction(5.8, "Use the version of `RegisterTable` that takes a `FTableRegistrationOptions`.")
	TableHandle RegisterTable(TableHandle SourceTable, const FName& TableName)
	{
		return this->RegisterTable(TConstArrayView<const UScriptStruct*>({ ColumnTypes::StaticStruct()... }),
			TableName, FTableRegistrationOptions{ .SourceTable = SourceTable });
	}
#endif
CapabilityEnd(TableManagement)

/**
 * Capability to manage rows.
 */
CapabilityStart(RowManagement, EContextCapabilityFlags::SupportsSingle | EContextCapabilityFlags::SupportsBatch)
	/**
	 * Reserves a row to be assigned to a table later. Columns added before the row is assigned are applied once it is. If the row
	 * is no longer needed before it's been assigned to a table, it should still be released with RemoveRow.
	 */
	Function0(RowManagement, RowHandle, ReserveRow)
	/**
	 * Removes a row that was added, or releases one that was only reserved. From the direct API this happens immediately, and an
	 * invalid or already removed row is ignored. From a query callback the removal is queued and applied when the callback's phase is
	 * flushed, where an invalid or already removed row is skipped.
	 */
	Function1(RowManagement, void, RemoveRow, (RowHandle, Row))
CapabilityEnd(RowManagement)

/**
 * Capability to add and remove columns on rows.
 */
CapabilityStart(ColumnManagement, EContextCapabilityFlags::SupportsSingle | EContextCapabilityFlags::SupportsBatch)
	/** Adds zero-initialized columns to a single row. */
	Function2(ColumnManagement, void, AddColumns, (RowHandle, Row), (TConstArrayView<const UScriptStruct*>, ZeroInitializedColumns))
	/** Adds custom-initialized data columns to a single row. */
	Function2(ColumnManagement, void, AddColumns, (RowHandle, Row), (TArrayView<FColumnCreationInfo>, DataColumns))
	/** Adds both custom-initialized data columns and zero-initialized columns to a single row. */
	Function3(ColumnManagement, void, AddColumns, \
		(RowHandle, Row), \
		(TArrayView<FColumnCreationInfo>, DataColumns), \
		(TConstArrayView<const UScriptStruct*>, ZeroInitializedColumns))

	/** Adds zero-initialized columns to multiple rows. */
	Function2(ColumnManagement, void, AddColumns, \
		(FRowHandleArrayView, Rows), (TConstArrayView<const UScriptStruct*>, ZeroInitializedColumns))
	/** Adds custom-initialized data columns to multiple rows. */
	Function2(ColumnManagement, void, AddColumns, (FRowHandleArrayView, Rows), (TArrayView<FColumnCreationInfo>, DataColumns))
	/** Adds both custom-initialized data columns and zero-initialized columns to multiple rows. */
	Function3(ColumnManagement, void, AddColumns, \
		(FRowHandleArrayView, Rows), \
		(TArrayView<FColumnCreationInfo>, DataColumns), \
		(TConstArrayView<const UScriptStruct*>, ZeroInitializedColumns))
	/** Adds zero-initialized dynamic columns to multiple rows, generating any column type that doesn't exist yet. */
	Function2(ColumnManagement, void, AddColumns, \
		(TConstArrayView<RowHandle>, Rows), (TConstArrayView<FDynamicColumnDescription>, DynamicColumnDescriptions))

	/** Removes columns from a single row. */
	Function2(ColumnManagement, void, RemoveColumns, (RowHandle, Row), (TConstArrayView<const UScriptStruct*>, Columns))
	/** Removes columns from multiple rows. */
	Function2(ColumnManagement, void, RemoveColumns, (FRowHandleArrayView, Rows), (TConstArrayView<const UScriptStruct*>, Columns))

	/** Adds zero-initialized columns to and removes columns from a single row in one archetype transition. */
	Function3(ColumnManagement, void, AddRemoveColumns, \
		(RowHandle, Row), \
		(TConstArrayView<const UScriptStruct*>, ZeroInitializedColumnsToAdd), \
		(TConstArrayView<const UScriptStruct*>, ColumnsToRemove))
	/** Adds custom-initialized data columns to and removes columns from a single row in one archetype transition. */
	Function3(ColumnManagement, void, AddRemoveColumns, \
		(RowHandle, Row), \
		(TArrayView<FColumnCreationInfo>, DataColumnsToAdd), \
		(TConstArrayView<const UScriptStruct*>, ColumnsToRemove))
	/** Adds both custom-initialized data columns and zero-initialized columns to, and removes columns from, a single row in one archetype transition. */
	Function4(ColumnManagement, void, AddRemoveColumns, \
		(RowHandle, Row), \
		(TArrayView<FColumnCreationInfo>, DataColumnsToAdd), \
		(TConstArrayView<const UScriptStruct*>, ZeroInitializedColumnsToAdd), \
		(TConstArrayView<const UScriptStruct*>, ColumnsToRemove))

	/** Adds zero-initialized columns to and removes columns from multiple rows in one archetype transition. */
	Function3(ColumnManagement, void, AddRemoveColumns, \
		(FRowHandleArrayView, Rows), \
		(TConstArrayView<const UScriptStruct*>, ZeroInitializedColumnsToAdd), \
		(TConstArrayView<const UScriptStruct*>, ColumnsToRemove))
	/** Adds custom-initialized data columns to and removes columns from multiple rows in one archetype transition. */
	Function3(ColumnManagement, void, AddRemoveColumns, \
		(FRowHandleArrayView, Rows), \
		(TArrayView<FColumnCreationInfo>, DataColumnsToAdd), \
		(TConstArrayView<const UScriptStruct*>, ColumnsToRemove))
	/** Adds both custom-initialized data columns and zero-initialized columns to, and removes columns from, multiple rows in one archetype transition. */
	Function4(ColumnManagement, void, AddRemoveColumns, \
		(FRowHandleArrayView, Rows), \
		(TArrayView<FColumnCreationInfo>, DataColumnsToAdd), \
		(TConstArrayView<const UScriptStruct*>, ZeroInitializedColumnsToAdd), \
		(TConstArrayView<const UScriptStruct*>, ColumnsToRemove))

	/**
	 * Adds zero-initialized columns to a single row and creates relations with it in one operation. The relation's column and
	 * changed column are expected among the columns to add. ChangeColumns() commits an operation that adds relations through this.
	 */
	Function3(ColumnManagement, void, AddColumns, \
		(RowHandle, Row), \
		(TConstArrayView<const UScriptStruct*>, ZeroInitializedColumns), \
		(TConstArrayView<FRelationToCreate>, RelationsToCreate))
	/** Adds both custom-initialized data columns and zero-initialized columns to a single row and creates relations with it in one operation. */
	Function4(ColumnManagement, void, AddColumns, \
		(RowHandle, Row), \
		(TArrayView<FColumnCreationInfo>, DataColumns), \
		(TConstArrayView<const UScriptStruct*>, ZeroInitializedColumns), \
		(TConstArrayView<FRelationToCreate>, RelationsToCreate))
	/** Adds zero-initialized columns to multiple rows and creates relations with them in one operation. */
	Function3(ColumnManagement, void, AddColumns, \
		(FRowHandleArrayView, Rows), \
		(TConstArrayView<const UScriptStruct*>, ZeroInitializedColumns), \
		(TConstArrayView<FRelationToCreate>, RelationsToCreate))
	/** Adds both custom-initialized data columns and zero-initialized columns to multiple rows and creates relations with them in one operation. */
	Function4(ColumnManagement, void, AddColumns, \
		(FRowHandleArrayView, Rows), \
		(TArrayView<FColumnCreationInfo>, DataColumns), \
		(TConstArrayView<const UScriptStruct*>, ZeroInitializedColumns), \
		(TConstArrayView<FRelationToCreate>, RelationsToCreate))

	/**
	 * Adds zero-initialized columns to and removes columns from a single row, leaving and creating relations in the same operation.
	 * The relations are left first, then the columns are changed and the relations are created last. Either list of relations may be
	 * empty. ChangeColumns() commits an operation that removes relations through this.
	 */
	Function5(ColumnManagement, void, AddRemoveColumns, \
		(RowHandle, Row), \
		(TConstArrayView<const UScriptStruct*>, ZeroInitializedColumnsToAdd), \
		(TConstArrayView<const UScriptStruct*>, ColumnsToRemove), \
		(TConstArrayView<FRelationToLeave>, RelationsToLeave), \
		(TConstArrayView<FRelationToCreate>, RelationsToCreate))
	/**
	 * Adds both custom-initialized data columns and zero-initialized columns to, and removes columns from, a single row, leaving and
	 * creating relations in the same operation.
	 */
	Function6(ColumnManagement, void, AddRemoveColumns, \
		(RowHandle, Row), \
		(TArrayView<FColumnCreationInfo>, DataColumnsToAdd), \
		(TConstArrayView<const UScriptStruct*>, ZeroInitializedColumnsToAdd), \
		(TConstArrayView<const UScriptStruct*>, ColumnsToRemove), \
		(TConstArrayView<FRelationToLeave>, RelationsToLeave), \
		(TConstArrayView<FRelationToCreate>, RelationsToCreate))
	/** Adds zero-initialized columns to and removes columns from multiple rows, leaving and creating relations in the same operation. */
	Function5(ColumnManagement, void, AddRemoveColumns, \
		(FRowHandleArrayView, Rows), \
		(TConstArrayView<const UScriptStruct*>, ZeroInitializedColumnsToAdd), \
		(TConstArrayView<const UScriptStruct*>, ColumnsToRemove), \
		(TConstArrayView<FRelationToLeave>, RelationsToLeave), \
		(TConstArrayView<FRelationToCreate>, RelationsToCreate))
	/**
	 * Adds both custom-initialized data columns and zero-initialized columns to, and removes columns from, multiple rows, leaving and
	 * creating relations in the same operation.
	 */
	Function6(ColumnManagement, void, AddRemoveColumns, \
		(FRowHandleArrayView, Rows), \
		(TArrayView<FColumnCreationInfo>, DataColumnsToAdd), \
		(TConstArrayView<const UScriptStruct*>, ZeroInitializedColumnsToAdd), \
		(TConstArrayView<const UScriptStruct*>, ColumnsToRemove), \
		(TConstArrayView<FRelationToLeave>, RelationsToLeave), \
		(TConstArrayView<FRelationToCreate>, RelationsToCreate))

	/** Creates a single-row builder scope that dispatches all accumulated ops as one table transition on destruction. */
	Function1(ColumnManagement, FBuilderScope, CreateBuilderScope, (RowHandle, Row))
	/**
	 * Creates a batch builder scope for multiple rows that dispatches all accumulated ops as one table transition on destruction.
	 * The scope keeps a view of Rows, so they have to outlive it.
	 */
	Function1(ColumnManagement, FBatchBuilderScope, CreateBuilderScope, (FRowHandleArrayView, Rows))
	/** Returns a builder scope for a single row whose ops are staged until the end of the stage:
	 *  direct call: at the next flush point.
	 *  processor: at the end of a phase.
	 *  observer: at the end of the phase when triggered from a processor, or at the end of the
	 *            initiating call when triggered from a direct call.
	 *  Ops staged onto the same row from several scopes are merged. A removal beats an add of the same column. Where a column is
	 *  added with data more than once, the last value staged wins when the scopes run in sequence, and callbacks staging from
	 *  parallel workers get one of the staged values.
	 *  Staged ops are applied after every unstaged op from the same stage, so on the same column a staged op
	 *  wins over an unstaged one regardless of call order.
	 *  Data columns may be constructed into their rows in parallel when the stage is flushed, so the column's copy
	 *  constructor, move constructor and destructor must be safe to run off the game thread.
	 */
	Function1(ColumnManagement, FBuilderScope, CreateStagedBuilderScope, (RowHandle, Row))
	/** Returns a builder scope for multiple rows whose ops are staged until the end of the stage. The scope keeps a view of Rows, so
	 *  they have to outlive it. Ops are applied:
	 *  direct call: at the next flush point.
	 *  processor: at the end of a phase.
	 *  observer: at the end of the phase when triggered from a processor, or at the end of the
	 *            initiating call when triggered from a direct call.
	 *  Ops staged onto the same row from several scopes are merged. A removal beats an add of the same column. Where a column is
	 *  added with data more than once, the last value staged wins when the scopes run in sequence, and callbacks staging from
	 *  parallel workers get one of the staged values.
	 *  Staged ops are applied after every unstaged op from the same stage, so on the same column a staged op
	 *  wins over an unstaged one regardless of call order.
	 *  Data columns may be constructed into their rows in parallel when the stage is flushed, so the column's copy
	 *  constructor, move constructor and destructor must be safe to run off the game thread.
	 */
	Function1(ColumnManagement, FBatchBuilderScope, CreateStagedBuilderScope, (FRowHandleArrayView, Rows))

#if defined(WithWrappers)
	/** Adds a single zero-initialized column to the row. */
	void AddColumn(RowHandle Row, const UScriptStruct* ColumnType)
	{
		this->AddColumns(Row, TConstArrayView<const UScriptStruct*>({ColumnType}));
	}

	/** Adds a single zero-initialized column type to the row. */
	template<TColumnType ColumnType>
	void AddColumn(RowHandle Row)
	{
		this->AddColumns<ColumnType>(Row);
	}

	/** Adds a single data column initialized from the provided value. */
	template<TDataColumnType ColumnType>
	void AddColumn(RowHandle Row, ColumnType&& Column)
	{
		this->ChangeColumns(Row).AddData(Forward<ColumnType>(Column)).Commit();
	}

	/** Generates and adds a zero-initialized named dynamic column instance to the row. */
	template<TDynamicColumnTemplate DynamicColumnTemplate>
	void AddColumn(RowHandle Row, const FName& Identifier)
	{
		this->ChangeColumns(Row).template AddZeroed<DynamicColumnTemplate>(Identifier).Commit();
	}

	/** Generates and adds a named dynamic data column instance initialized from the provided value. */
	template<TDataDynamicColumnType DynamicColumnTemplate>
	void AddColumn(RowHandle Row, const FName& Identifier, DynamicColumnTemplate&& TemplateInstance)
	{
		this->ChangeColumns(Row).AddData(Identifier, Forward<DynamicColumnTemplate>(TemplateInstance)).Commit();
	}

	/** Removes a single column from the row. */
	void RemoveColumn(RowHandle Row, const UScriptStruct* ColumnType)
	{
		this->RemoveColumns(Row, TConstArrayView<const UScriptStruct*>({ColumnType}));
	}

	/** Removes a single column type from the row. */
	template<TColumnType Column>
	void RemoveColumn(RowHandle Row)
	{
		this->RemoveColumns<Column>(Row);
	}

	/** Looks up and removes a named dynamic column instance from the row. */
	template<TDynamicColumnTemplate DynamicColumnTemplate>
	void RemoveColumn(RowHandle Row, const FName& Identifier)
	{
		this->ChangeColumns(Row).template Remove<DynamicColumnTemplate>(Identifier).Commit();
	}

	/** Zero-initializes all listed column types and adds them to the row. */
	template<TColumnType... ColumnTypes>
	void AddColumns(RowHandle Row)
	{
		this->AddColumns(Row, TConstArrayView<const UScriptStruct*>({ ColumnTypes::StaticStruct()... }));
	}

	/** Zero-initializes all listed column types and adds them to multiple rows. */
	template<TColumnType... ColumnTypes>
	void AddColumns(FRowHandleArrayView Rows)
	{
		this->AddColumns(Rows, TConstArrayView<const UScriptStruct*>({ ColumnTypes::StaticStruct()... }));
	}

	/** Removes all listed column types from the row. */
	template<TColumnType... ColumnTypes>
	void RemoveColumns(RowHandle Row)
	{
		this->RemoveColumns(Row, TConstArrayView<const UScriptStruct*>({ ColumnTypes::StaticStruct()... }));
	}

	/** Removes all listed column types from multiple rows. */
	template<TColumnType... ColumnTypes>
	void RemoveColumns(FRowHandleArrayView Rows)
	{
		this->RemoveColumns(Rows, TConstArrayView<const UScriptStruct*>({ ColumnTypes::StaticStruct()... }));
	}

	/**
	 * Returns a fluent builder for adding and removing columns on a single row. End every chain with .Commit(). Relations can be
	 * added and removed through ChangeColumns if the RelationInfo capability is included, see TColumnOperationBuilder.
	 */
	[[nodiscard]] auto ChangeColumns(RowHandle Target)
	{
		using FBuilder = TColumnOperationBuilder<EColumnOperationFlags::OwnsState, std::remove_reference_t<decltype(*this)>, RowHandle>;
		return FBuilder{*this, Target};
	}

	/** Returns a fluent builder for adding and removing columns on multiple rows. End every chain with .Commit(). */
	[[nodiscard]] auto ChangeColumns(FRowHandleArrayView Target)
	{
		using FBuilder = TColumnOperationBuilder<
			EColumnOperationFlags::OwnsState, std::remove_reference_t<decltype(*this)>, FRowHandleArrayView>;
		return FBuilder{*this, Target};
	}

	/** Accumulates into the scope's shared state. The scope decides when the ops are applied, see FBuilderScope. */
	template<typename TScopeTarget>
	[[nodiscard]] auto ChangeColumns(TBuilderScopeImpl<TScopeTarget>& Scope)
	{
		using FBuilder = TColumnOperationBuilder<EColumnOperationFlags::ScopedBuilder,
			std::remove_reference_t<decltype(*this)>, TScopeTarget>;
		return FBuilder{*this, TScopeTarget{}, &Scope.GetSharedState(), &Scope};
	}

#endif
CapabilityEnd(ColumnManagement)

/**
 * Capability to add and remove columns on the current row. Implicit row is extracted from the query
 * environment via GetCurrentRow().
 */
CapabilityStart(CurrentRowColumnManagement, EContextCapabilityFlags::SupportsSingle)
	/** Adds zero-initialized columns to the current row. */
	Function1(CurrentRowColumnManagement, void, AddColumnsToCurrentRow, (TConstArrayView<const UScriptStruct*>, ZeroInitializedColumns))
	/** Adds custom-initialized data columns to the current row. */
	Function1(CurrentRowColumnManagement, void, AddColumnsToCurrentRow, (TArrayView<FColumnCreationInfo>, DataColumns))
	/** Adds both custom-initialized data columns and zero-initialized columns to the current row. */
	Function2(CurrentRowColumnManagement, void, AddColumnsToCurrentRow, \
		(TArrayView<FColumnCreationInfo>, DataColumns), \
		(TConstArrayView<const UScriptStruct*>, ZeroInitializedColumns))

	/** Removes columns from the current row. */
	Function1(CurrentRowColumnManagement, void, RemoveColumnsFromCurrentRow, (TConstArrayView<const UScriptStruct*>, Columns))

	/** Returns a builder scope for the current row. The row is captured at construction; dispatch fires when the scope destructs. */
	Function0(CurrentRowColumnManagement, FBuilderScope, CreateBuilderScopeForCurrentRow)
	/** Returns a staged builder scope for the current row. Ops accumulate until phase end; dispatch fires when the scope destructs. */
	Function0(CurrentRowColumnManagement, FBuilderScope, CreateStagedBuilderScopeForCurrentRow)

	/** Adds zero-initialized columns to and removes columns from the current row in one archetype transition. */
	Function2(CurrentRowColumnManagement, void, AddRemoveColumnsOnCurrentRow, \
		(TConstArrayView<const UScriptStruct*>, ZeroInitializedColumnsToAdd), \
		(TConstArrayView<const UScriptStruct*>, ColumnsToRemove))
	/** Adds custom-initialized data columns to and removes columns from the current row in one archetype transition. */
	Function2(CurrentRowColumnManagement, void, AddRemoveColumnsOnCurrentRow, \
		(TArrayView<FColumnCreationInfo>, DataColumnsToAdd), \
		(TConstArrayView<const UScriptStruct*>, ColumnsToRemove))
	/** Adds both custom-initialized data columns and zero-initialized columns to, and removes columns from, the current row in one archetype transition. */
	Function3(CurrentRowColumnManagement, void, AddRemoveColumnsOnCurrentRow, \
		(TArrayView<FColumnCreationInfo>, DataColumnsToAdd), \
		(TConstArrayView<const UScriptStruct*>, ZeroInitializedColumnsToAdd), \
		(TConstArrayView<const UScriptStruct*>, ColumnsToRemove))

#if defined(WithWrappers)
	/** Returns a fluent builder for adding and removing columns on the current row. End every chain with .Commit(). */
	[[nodiscard]] auto ChangeColumnsOnCurrentRow()
	{
		using FContextType = std::remove_reference_t<decltype(*this)>;
		static_assert(
			requires(FContextType& Context) { Context.ChangeColumns(RowHandle{}); },
			"ChangeColumnsOnCurrentRow requires the ColumnManagement capability, listed after CurrentRowColumnManagement in the "
			"context's capabilities.");
		return this->ChangeColumns(this->GetCurrentRow());
	}
#endif

CapabilityEnd(CurrentRowColumnManagement)

/**
 * Capability to add and remove columns on the rows of the current batch. Implicit row set is extracted
 * from the query environment via GetBatchRowHandles().
 */
CapabilityStart(CurrentBatchColumnManagement, EContextCapabilityFlags::SupportsBatch)
	/** Adds zero-initialized columns to all rows in the current batch. */
	Function1(CurrentBatchColumnManagement, void, AddColumnsToCurrentBatch, (TConstArrayView<const UScriptStruct*>, ZeroInitializedColumns))
	/** Adds custom-initialized data columns to all rows in the current batch. */
	Function1(CurrentBatchColumnManagement, void, AddColumnsToCurrentBatch, (TArrayView<FColumnCreationInfo>, DataColumns))
	/** Adds both custom-initialized data columns and zero-initialized columns to all rows in the current batch. */
	Function2(CurrentBatchColumnManagement, void, AddColumnsToCurrentBatch, \
		(TArrayView<FColumnCreationInfo>, DataColumns), \
		(TConstArrayView<const UScriptStruct*>, ZeroInitializedColumns))

	/** Removes columns from all rows in the current batch. */
	Function1(CurrentBatchColumnManagement, void, RemoveColumnsFromCurrentBatch, (TConstArrayView<const UScriptStruct*>, Columns))

	/** Returns a builder scope for the current batch. The batch rows are captured at construction; dispatch fires when the scope destructs. */
	Function0(CurrentBatchColumnManagement, FBatchBuilderScope, CreateBuilderScopeForCurrentBatch)
	/** Returns a staged builder scope for the current batch. Ops accumulate until phase end; dispatch fires when the scope destructs. */
	Function0(CurrentBatchColumnManagement, FBatchBuilderScope, CreateStagedBuilderScopeForCurrentBatch)

	/** Adds zero-initialized columns to and removes columns from all rows in the current batch in one archetype transition. */
	Function2(CurrentBatchColumnManagement, void, AddRemoveColumnsOnCurrentBatch, \
		(TConstArrayView<const UScriptStruct*>, ZeroInitializedColumnsToAdd), \
		(TConstArrayView<const UScriptStruct*>, ColumnsToRemove))
	/** Adds custom-initialized data columns to and removes columns from all rows in the current batch in one archetype transition. */
	Function2(CurrentBatchColumnManagement, void, AddRemoveColumnsOnCurrentBatch, \
		(TArrayView<FColumnCreationInfo>, DataColumnsToAdd), \
		(TConstArrayView<const UScriptStruct*>, ColumnsToRemove))
	/** Adds both custom-initialized data columns and zero-initialized columns to, and removes columns from, all rows in the current batch in one archetype transition. */
	Function3(CurrentBatchColumnManagement, void, AddRemoveColumnsOnCurrentBatch, \
		(TArrayView<FColumnCreationInfo>, DataColumnsToAdd), \
		(TConstArrayView<const UScriptStruct*>, ZeroInitializedColumnsToAdd), \
		(TConstArrayView<const UScriptStruct*>, ColumnsToRemove))

#if defined(WithWrappers)
	/** Returns a fluent builder for adding and removing columns on all rows in the current batch. End every chain with .Commit(). */
	[[nodiscard]] auto ChangeColumnsOnCurrentBatch()
	{
		using FContextType = std::remove_reference_t<decltype(*this)>;
		static_assert(
			requires(FContextType& Context) { Context.ChangeColumns(FRowHandleArrayView{}); },
			"ChangeColumnsOnCurrentBatch requires the ColumnManagement capability, listed after CurrentBatchColumnManagement in the "
			"context's capabilities.");
		return this->ChangeColumns(this->GetBatchRowHandles());
	}
#endif

CapabilityEnd(CurrentBatchColumnManagement)

/**
 * Capability to provide information about the currently active row.
 */
CapabilityStart(CurrentRowInfo, EContextCapabilityFlags::SupportsSingle)
	/**
	 * Returns whether a column matches the requested type or not. This version only applies to current row. This version is faster than
	 * querying for an arbitrary row.
	 */
	DeprecatedFunction(5.8, "Use CurrentTableHasColumns instead. Make sure to add CurrentTableInfo to the query's context capabilities.")
	ConstFunction1(CurrentRowInfo, bool, CurrentRowHasColumns, (TConstArrayView<const UScriptStruct*>, Columns))
	/** Returns the currently active row. */
	ConstFunction0(CurrentRowInfo, RowHandle, GetCurrentRow)

#if defined(WithWrappers)
	/**
	 * Returns whether the current row's table has the requested columns.
	 * @deprecated Use CurrentTableHasColumns instead. Make sure to add CurrentTableInfo to the query's context capabilities.
	 */
	template<TColumnType... ColumnTypes>
	DeprecatedFunction(5.8, "Use CurrentTableHasColumns instead. Make sure to add CurrentTableInfo to the query's context capabilities.")
	bool CurrentRowHasColumns() const
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return this->CurrentRowHasColumns(TConstArrayView<const UScriptStruct*>({ ColumnTypes::StaticStruct()... }));
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}
#endif
CapabilityEnd(CurrentRowInfo)

/**
 * Capability to provide information about the currently active batch.
 */
CapabilityStart(CurrentBatchInfo, EContextCapabilityFlags::SupportsBatch)
	/** Returns the number of rows in the current batch. */
	ConstFunction0(CurrentBatchInfo, uint32, GetBatchRowCount)
	/** Returns an view with the rows used by this batch. */
	ConstFunction0(CurrentBatchInfo, FRowHandleArrayView, GetBatchRowHandles)
	/** Checks if the rows in the current batch have the requested columns. */
	DeprecatedFunction(5.8, "Use CurrentTableHasColumns instead. Make sure to add CurrentTableInfo to the query's context capabilities.")
	ConstFunction1(CurrentBatchInfo, bool, CurrentBatchTableHasColumns, (TConstArrayView<const UScriptStruct*>, Columns))
	/** Direct access to the const addresses of a column or null if not found in this query. */
	ConstFunction1(CurrentBatchInfo, const void*, GetColumnBatchAddress, (const UScriptStruct*, ColumnType))
	/** Direct access to the mutable addresses of a column or null if not found in this query. */
	Function1(CurrentBatchInfo, void*, GetMutableColumnBatchAddress, (const UScriptStruct*, ColumnType))

#if defined(WithWrappers)
	/**
	 * Checks if the rows in the current batch have the requested columns.
	 * @deprecated Use CurrentTableHasColumns instead. Make sure to add CurrentTableInfo to the query's context capabilities.
	 */
	template<TColumnType... ColumnTypes>
	DeprecatedFunction(5.8, "Use CurrentTableHasColumns instead. Make sure to add CurrentTableInfo to the query's context capabilities.")
	bool CurrentBatchTableHasColumns() const
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return this->CurrentBatchTableHasColumns(TConstArrayView<const UScriptStruct*>({ ColumnTypes::StaticStruct()... }));
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/**
	 * Utility function to iterate over each individual cell in the rows in this batch for the requested columns.
	 * Example: ForEachRow([](RowHandle Row, const ColumnA&, const ColumnB&), ArgA, ArgB);
	 *		where ArgA is a TBatch<ColumnA> or TConstBatch<ColumnA> (a.k.a. TBatch<const ColumnA>) and
	 *		ArgB is a TBatch<ColumnB> or TConstBatch<ColumnB> (a.k.a. TBatch<const ColumnB>) argument in the query callback function.
	 */
	template<typename CallbackType, typename... Args>
	void ForEachRow(CallbackType&& Callback, TBatch<Args>... Batches) const
	{
		TTuple<Args*...> AddressTuple = MakeTuple(Batches.GetData()...);
		for (RowHandle Row : GetBatchRowHandles())
		{
			AddressTuple.ApplyBefore([&](std::add_const_t<Args>*&... Pointers)
				{
					Callback(Row, (*Pointers++)...);
				});
		}
	}

	/**
	 * Utility function to iterate over each individual cell in the rows in this batch for the requested columns.
	 * Example: ForEachRow([](RowHandle Row, ColumnA&, const ColumnB&), ArgA, ArgB);
	 *		where ArgA is a TBatch<ColumnA> and ArgB is a TConstBatch<ColumnB> (a.k.a. TBatch<const ColumnB>)
	 *		or TBatch<ColumnB> argument in the query callback function.
	 */
	template<typename CallbackType, typename... Args>
	void ForEachRow(CallbackType&& Callback, TBatch<Args>... Batches)
	{
		TTuple<Args*...> AddressTuple = MakeTuple(Batches.GetData()...);
		for (RowHandle Row : GetBatchRowHandles())
		{
			AddressTuple.ApplyBefore([&](Args*&... Pointers)
				{
					Callback(Row, (*Pointers++)...);
				});
		}
	}
#endif
CapabilityEnd(CurrentBatchInfo)

/**
 * Capability to work with dynamic columns
 */
CapabilityStart(DynamicColumnInfo, EContextCapabilityFlags::SupportsSingle | EContextCapabilityFlags::SupportsBatch)
	/**
	 * Generates or retrieves the type information for a dynamic column instance.
	 * If the dynamic column has not been generated yet, it will be created and then returned.
	 * The TemplateType must be a type derived from FColumn or FTag and declared with
	 * meta=(EditorDataStorage_DynamicColumnTemplate). Passing anything else is a programmer error and triggers a
	 * fatal check. Returns nullptr if Identifier is None.
	 */
	Function2(DynamicColumnInfo, const UScriptStruct*, GenerateDynamicColumnType, (const UScriptStruct&, TemplateType), (const FName&, Identifier))

	/**
	 * Finds the type information for a dynamic column.
	 * If the dynamic column has not been generated, then return nullptr
	 * The TemplateType may be a type derived from either FColumn or FTag, anything else will return nullptr
	 */
	ConstFunction2(DynamicColumnInfo, const UScriptStruct*, FindDynamicColumnType, (const UScriptStruct&, TemplateType), (const FName&, Identifier))

	/**
	 * Executes the given callback for each known dynamic column that derives from the base template provided.
	 */
	ConstFunction2(DynamicColumnInfo, void, ForEachDynamicColumnType, (const UScriptStruct&, TemplateType), (TFunctionRef<void(const UScriptStruct& Type)>, Callback))

#if defined(WithWrappers)
	/**
	 * Generates or retrieves the type information for a dynamic column instance.
	 * The DynamicColumnTemplateType may be a type derived from either FColumn or FTag, anything else will result in a compile error. 
	 */
	template<TDynamicColumnTemplate DynamicColumnTemplateType>
	const UScriptStruct* GenerateDynamicColumnType(const FName& Identifier)
	{
		return this->GenerateDynamicColumnType(*DynamicColumnTemplateType::StaticStruct(), Identifier);
	}

	/**
	 * Generates or retrieves the type information for a dynamic column instance using a compile-time identifier.
	 * The DynamicColumnTemplateType may be a type derived from either FColumn or FTag, anything else will result in a compile error.
	 */
	template<TDynamicColumnTemplate DynamicColumnTemplateType, TVariantName Identifier>
	const UScriptStruct* GenerateDynamicColumnType()
	{
		return this->GenerateDynamicColumnType(*DynamicColumnTemplateType::StaticStruct(),
			[]()
			{
				static FName Name = Identifier.GetName();
				return Name;
			}());
	}

	/**
	 * Finds the type information for a dynamic column.
	 * If the dynamic column has not been generated, then return nullptr
	 * The DynamicColumnTemplateType may be a type derived from either FColumn or FTag, anything else will result in a compile error.
	 */
	template<TDynamicColumnTemplate DynamicColumnTemplateType>
	const UScriptStruct* FindDynamicColumnType(const FName& Identifier) const
	{
		return this->FindDynamicColumnType(*DynamicColumnTemplateType::StaticStruct(), Identifier);
	}

	/**
	 * Finds the type information for a dynamic column.
	 * If the dynamic column has not been generated, then return nullptr
	 * The DynamicColumnTemplateType may be a type derived from either FColumn or FTag, anything else will result in a compile error.
	 */
	template<TDynamicColumnTemplate DynamicColumnTemplateType, TVariantName Identifier>
	const UScriptStruct* FindDynamicColumnType() const
	{
		return this->FindDynamicColumnType(*DynamicColumnTemplateType::StaticStruct(),
			[]()
			{
				static FName Name = Identifier.GetName();
				return Name;
			}());
	}

	/**
	 * Finds the type information for a dynamic column, or nullptr if it has not been generated.
	 * ColumnType must describe a dynamic column template.
	 */
	template<TDynamicColumnSelectorType ColumnType>
	const UScriptStruct* FindDynamicColumnType(const ColumnType& Column) const
	{
		return Column.TypeInfo
			? this->FindDynamicColumnType(*Column.TypeInfo, Column.Identifier)
			: nullptr;
	}

	/**
	 * Executes the given callback for each known dynamic column that derives from the base template provided.
	 * The DynamicColumnTemplateType may be a type derived from either FColumn or FTag, anything else will result in a compile error.
	 */
	template<TDynamicColumnTemplate DynamicColumnTemplateType>
	void ForEachDynamicColumnType(TFunctionRef<void(const UScriptStruct& Type)> Callback) const
	{
		this->ForEachDynamicColumnType(*DynamicColumnTemplateType::StaticStruct(), Callback);
	}

	/** Deprecated at 6.0 as part of the *Type suffix rename. Use ForEachDynamicColumnType instead. */
	DeprecatedFunction(6.0, "Use ForEachDynamicColumnType instead.")
	void ForEachDynamicColumn(const UScriptStruct& Template, TFunctionRef<void(const UScriptStruct& Type)> Callback) const
	{
		this->ForEachDynamicColumnType(Template, Callback);
	}

	/** @see ForEachDynamicColumn(const UScriptStruct&, ...) */
	template<TDynamicColumnTemplate DynamicColumnTemplateType>
	DeprecatedFunction(6.0, "Use ForEachDynamicColumnType instead.")
	void ForEachDynamicColumn(TFunctionRef<void(const UScriptStruct& Type)> Callback) const
	{
		this->ForEachDynamicColumnType(*DynamicColumnTemplateType::StaticStruct(), Callback);
	}

	/** @deprecated Use a FindDynamicColumnType overload that takes a template type and identifier. */
	DeprecatedFunction(6.0, "Use one of the FindDynamicColumnType overloads that take a template type and identifier.")
	const UScriptStruct* FindDynamicColumnType(const FDynamicColumnDescription& Description) const
	{
		return Description.TemplateType ? this->FindDynamicColumnType(*Description.TemplateType, Description.Identifier) : nullptr;
	}

	/** @see FindDynamicColumnType(const FDynamicColumnDescription&) */
	DeprecatedFunction(6.0, "Use one of the FindDynamicColumnType overloads that take a template type and identifier.")
	const UScriptStruct* FindDynamicColumn(const FDynamicColumnDescription& Description) const
	{
		return Description.TemplateType ? this->FindDynamicColumnType(*Description.TemplateType, Description.Identifier) : nullptr;
	}
#endif
CapabilityEnd(DynamicColumnInfo)

/**
 * Capability to create and remove groups of statistics and to look statistics up. A group is a root row that statistics are added
 * below, and it can be found by its name alone.
 */
CapabilityStart(StatManagement, EContextCapabilityFlags::SupportsSingle | EContextCapabilityFlags::SupportsBatch)
	/**
	 * Returns the root of the group with the provided name, adding the group first if it doesn't exist yet. The description is only
	 * used when the group is added.
	 */
	Function2(StatManagement, RowHandle, FindOrAddStatGroup, (const FName&, Group), (const FText&, Description))
	/** Removes the root of the group, every statistic below it and the name the group was found by. */
	Function1(StatManagement, void, RemoveStatGroup, (const FName&, Group))
	/** Returns the statistic with the provided name directly below Parent, or InvalidRowHandle if there's none. */
	ConstFunction2(StatManagement, RowHandle, FindStat, (RowHandle, Parent), (const FName&, StatName))
	/** Calls the callback for every statistic directly below Parent. */
	ConstFunction2(StatManagement, void, ListStats, (RowHandle, Parent), (TFunctionRef<void(RowHandle)>, Callback))
CapabilityEnd(StatManagement)

/**
 * Capability to enable and disable the options that make the data storage collect information for debugging. Every enable has to be
 * paired with a disable, so an option stays enabled for as long as anyone still needs it.
 */
CapabilityStart(DebugManagement, EContextCapabilityFlags::SupportsSingle | EContextCapabilityFlags::SupportsBatch)
	/** Adds an enable to each of the provided options. Every call has to be paired with a call to DisableDebugOptions. */
	Function1(DebugManagement, void, EnableDebugOptions, (EDebugOptions, Options))
	/** Releases one enable of each of the provided options. An option is disabled once every enable has been released. */
	Function1(DebugManagement, void, DisableDebugOptions, (EDebugOptions, Options))
	/** Returns true if all the provided options are enabled. */
	ConstFunction1(DebugManagement, bool, AreDebugOptionsEnabled, (EDebugOptions, Options))
CapabilityEnd(DebugManagement)

/**
 * Capability to publish statistics. A statistic is a row with a name and optionally a description. Any other columns on
 * the row are its value, chosen by whoever publishes the statistic and written to directly. A statistic is added below the root of a
 * group, or below another statistic that it breaks down further.
 */
CapabilityStart(Stats, EContextCapabilityFlags::SupportsSingle | EContextCapabilityFlags::SupportsBatch)
	/** Returns the root of the group with the provided name, or InvalidRowHandle if the group hasn't been added. */
	ConstFunction1(Stats, RowHandle, FindStatGroup, (const FName&, Group))
	/**
	 * Adds a statistic below Parent, which is the root of a group or another statistic. Names have to be unique below a parent, so a
	 * statistic has to be removed before its replacement is added. A duplicate is reported where it can be detected and only once per
	 * session, but statistics queued in the same flush, still waiting for their group, or added from the direct API while their scope
	 * is still alive aren't checked. The returned scope targets the statistic's row, and the columns that make up its value are added
	 * to it through ChangeColumns, together with the name in one change. The caller is responsible for the scope, and every
	 * ChangeColumns chain on it has to end with Commit(). From the direct API the row is added and attached immediately, and the
	 * columns on the scope are applied when the scope is destroyed. From a query callback all of it is applied when the callback's
	 * phase is flushed, but the row handle can already be used, for instance as the parent of another statistic. If Parent is
	 * InvalidRowHandle, nothing is added and the returned scope isn't valid.
	 */
	Function3(Stats, FBuilderScope, AddStat, (RowHandle, Parent), (const FName&, StatName), (const FText&, Description))
	/**
	 * Adds a statistic below the root of the provided group. Names have to be unique below the group, so a statistic has to be
	 * removed before its replacement is added. A duplicate is reported where it can be detected and only once per session, but
	 * statistics queued in the same flush, still waiting for their group, or added from the direct API while their scope is still
	 * alive aren't checked. If the group hasn't been added yet, the statistic is attached to it during the first update after it is.
	 * The caller is responsible for the returned scope, the same as for the overload that takes a parent row. If Group is NAME_None,
	 * nothing is added and the returned scope isn't valid.
	 */
	Function3(Stats, FBuilderScope, AddStat, (const FName&, Group), (const FName&, StatName), (const FText&, Description))
	/**
	 * Adds a statistic below Parent in a row reserved through ReserveRow, so the row is known before the statistic is added. The
	 * row can't be assigned to a table yet and Parent has to be valid, otherwise nothing is added and the returned scope isn't valid.
	 * The caller is responsible for the returned scope, the same as for the overload without a reserved row.
	 */
	Function4(Stats, FBuilderScope, AddStat, \
		(RowHandle, ReservedRow), (RowHandle, Parent), (const FName&, StatName), (const FText&, Description))
	/**
	 * Adds a statistic below the root of the provided group in a row reserved through ReserveRow. The row can't be assigned to a
	 * table yet and Group has to have a name, otherwise nothing is added and the returned scope isn't valid. The caller is
	 * responsible for the returned scope, the same as for the overload without a reserved row.
	 */
	Function4(Stats, FBuilderScope, AddStat, \
		(RowHandle, ReservedRow), (const FName&, Group), (const FName&, StatName), (const FText&, Description))
	/**
	 * Removes the statistic and everything below it. Use RemoveStatGroup for the root of a group, so its name is released as well.
	 * RemoveStatGroup is only available through ICoreProvider.
	 */
	Function1(Stats, void, RemoveStat, (RowHandle, Stat))
	/** Returns the hierarchy that attaches statistics to their group or to the statistic they break down. */
	ConstFunction0(Stats, FHierarchyHandle, GetStatHierarchy)

#if defined(WithWrappers)
	/**
	 * Adds a statistic below Parent, which is the root of a group or another statistic, with the provided columns as its value, and
	 * returns its row, or InvalidRowHandle if the statistic wasn't added, for instance because Parent is invalid. The row is reserved
	 * first and released again if the statistic isn't added. Requires the RowManagement and ColumnManagement capabilities to be
	 * nested inside Stats.
	 */
	template<typename... ValueColumnTypes>
		requires (sizeof...(ValueColumnTypes) > 0 && (TDataColumnType<std::decay_t<ValueColumnTypes>> && ...))
	RowHandle AddStat(RowHandle Parent, const FName& StatName, const FText& Description, ValueColumnTypes&&... Values)
	{
		RowHandle Stat = this->ReserveRow();
		FBuilderScope Scope = this->AddStat(Stat, Parent, StatName, Description);
		if (Scope.IsValid())
		{
			this->ChangeColumns(Scope).AddData(Forward<ValueColumnTypes>(Values)...).Commit();
		}
		else
		{
			this->RemoveRow(Stat);
			Stat = InvalidRowHandle;
		}
		return Stat;
	}

	/**
	 * Adds a statistic below the root of the provided group, with the provided columns as its value, and returns its row, or
	 * InvalidRowHandle if the statistic wasn't added, for instance because Group is NAME_None. The row is reserved first and released
	 * again if the statistic isn't added. Requires the RowManagement and ColumnManagement capabilities to be nested inside Stats.
	 */
	template<typename... ValueColumnTypes>
		requires (sizeof...(ValueColumnTypes) > 0 && (TDataColumnType<std::decay_t<ValueColumnTypes>> && ...))
	RowHandle AddStat(const FName& Group, const FName& StatName, const FText& Description, ValueColumnTypes&&... Values)
	{
		RowHandle Stat = this->ReserveRow();
		FBuilderScope Scope = this->AddStat(Stat, Group, StatName, Description);
		if (Scope.IsValid())
		{
			this->ChangeColumns(Scope).AddData(Forward<ValueColumnTypes>(Values)...).Commit();
		}
		else
		{
			this->RemoveRow(Stat);
			Stat = InvalidRowHandle;
		}
		return Stat;
	}
#endif
CapabilityEnd(Stats)

/**
 * Capability to look up the relation types that have been registered.
 */
CapabilityStart(RelationInfo, EContextCapabilityFlags::SupportsSingle | EContextCapabilityFlags::SupportsBatch)
	/** Finds a previously registered relation type by name. Returns InvalidRelationTypeHandle if not found. */
	ConstFunction1(RelationInfo, RelationTypeHandle, FindRelationType, (const FName&, RelationName))
	/**
	 * Returns the unique tag struct that identifies rows participating in this relation type in any role.
	 * Returns nullptr for an invalid handle.
	 */
	ConstFunction1(RelationInfo, const UScriptStruct*, GetRelationTag, (RelationTypeHandle, Type))
	/**
	 * Returns the tag column type stamped on Subject rows when a relation of this type changes. Only non-null when the relation was
	 * registered with bEnableSubjectChangedColumn. Returns nullptr for an invalid handle.
	 */
	ConstFunction1(RelationInfo, const UScriptStruct*, GetRelationSubjectChangedColumn, (RelationTypeHandle, Type))
	/**
	 * Returns the tag column type stamped on Object rows when a relation of this type changes. Only non-null when the relation was
	 * registered with bEnableObjectChangedColumn. Returns nullptr for an invalid handle.
	 */
	ConstFunction1(RelationInfo, const UScriptStruct*, GetRelationObjectChangedColumn, (RelationTypeHandle, Type))
CapabilityEnd(RelationInfo)
