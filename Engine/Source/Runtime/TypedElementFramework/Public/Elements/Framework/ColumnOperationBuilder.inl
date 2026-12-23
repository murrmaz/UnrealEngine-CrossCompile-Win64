// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

namespace UE::Editor::DataStorage::Queries
{
	inline FColumnOperationState::FColumnOperationState(FColumnOperationState&& Other)
		: DataColumns(MoveTemp(Other.DataColumns))
		, ZeroInitColumns(MoveTemp(Other.ZeroInitColumns))
		, RemoveColumns(MoveTemp(Other.RemoveColumns))
		, RelationsToLeave(MoveTemp(Other.RelationsToLeave))
		, RelationsToCreate(MoveTemp(Other.RelationsToCreate))
		, OperationFlags(Other.OperationFlags)
		, RelationRowDataColumns(MoveTemp(Other.RelationRowDataColumns))
		, RelationRowZeroInitColumns(MoveTemp(Other.RelationRowZeroInitColumns))
	{
		RebaseRelationRowColumns();
	}

	inline FColumnOperationState::~FColumnOperationState()
	{
#if DO_CHECK
		bStateAlive = false;
#endif
	}

	inline FColumnOperationState& FColumnOperationState::operator=(FColumnOperationState&& Other)
	{
		DataColumns = MoveTemp(Other.DataColumns);
		ZeroInitColumns = MoveTemp(Other.ZeroInitColumns);
		RemoveColumns = MoveTemp(Other.RemoveColumns);
		RelationsToLeave = MoveTemp(Other.RelationsToLeave);
		RelationsToCreate = MoveTemp(Other.RelationsToCreate);
		OperationFlags = Other.OperationFlags;
		RelationRowDataColumns = MoveTemp(Other.RelationRowDataColumns);
		RelationRowZeroInitColumns = MoveTemp(Other.RelationRowZeroInitColumns);
		RebaseRelationRowColumns();
		return *this;
	}

#if DO_CHECK
	inline void FColumnOperationState::CheckNoAddRemoveOverlap() const
	{
		for (const UScriptStruct* RemovedType : RemoveColumns)
		{
			for (const FColumnCreationInfo& Info : DataColumns)
			{
				checkf(Info.ColumnType != RemovedType,
					TEXT("'%s' is both added and removed in one column operation. A column type may only appear in one or the other."),
					*RemovedType->GetName());
			}
			for (const UScriptStruct* ZeroInitType : ZeroInitColumns)
			{
				checkf(ZeroInitType != RemovedType,
					TEXT("'%s' is both added and removed in one column operation. A column type may only appear in one or the other."),
					*RemovedType->GetName());
			}
		}
	}
#endif

	inline void FColumnOperationState::AddRelationRowDataColumn(FColumnCreationInfo&& Info)
	{
		// The last entry's columns are at the end, so only its view grows. A reallocation moves the columns of the others.
		FRelationToCreate& Relation = RelationsToCreate.Last();
		const int32 NumColumns = Relation.RelationRowDataColumns.Num() + 1;
		const FColumnCreationInfo* PreviousData = RelationRowDataColumns.GetData();
		RelationRowDataColumns.Add(MoveTemp(Info));
		Relation.RelationRowDataColumns =
			MakeArrayView(RelationRowDataColumns).Slice(RelationRowDataColumns.Num() - NumColumns, NumColumns);
		if (RelationRowDataColumns.GetData() != PreviousData)
		{
			RebaseRelationRowColumns();
		}
	}

	inline void FColumnOperationState::AddRelationRowZeroInitColumn(const UScriptStruct* ColumnType)
	{
		// Grows the same way as AddRelationRowDataColumn.
		FRelationToCreate& Relation = RelationsToCreate.Last();
		const int32 NumColumns = Relation.RelationRowZeroInitColumns.Num() + 1;
		const UScriptStruct* const* PreviousData = RelationRowZeroInitColumns.GetData();
		RelationRowZeroInitColumns.Add(ColumnType);
		Relation.RelationRowZeroInitColumns =
			MakeConstArrayView(RelationRowZeroInitColumns).Slice(RelationRowZeroInitColumns.Num() - NumColumns, NumColumns);
		if (RelationRowZeroInitColumns.GetData() != PreviousData)
		{
			RebaseRelationRowColumns();
		}
	}

	inline void FColumnOperationState::RebaseRelationRowColumns()
	{
		int32 FirstDataColumn = 0;
		int32 FirstZeroInitColumn = 0;
		for (FRelationToCreate& Relation : RelationsToCreate)
		{
			const int32 NumDataColumns = Relation.RelationRowDataColumns.Num();
			Relation.RelationRowDataColumns = MakeArrayView(RelationRowDataColumns).Slice(FirstDataColumn, NumDataColumns);
			FirstDataColumn += NumDataColumns;

			const int32 NumZeroInitColumns = Relation.RelationRowZeroInitColumns.Num();
			Relation.RelationRowZeroInitColumns =
				MakeConstArrayView(RelationRowZeroInitColumns).Slice(FirstZeroInitColumn, NumZeroInitColumns);
			FirstZeroInitColumn += NumZeroInitColumns;
		}
	}

	inline FColumnOperationState* TColumnOperationStateHolder<true>::Get()
	{
		return &State;
	}

	inline TColumnOperationStateHolder<false>::TColumnOperationStateHolder(FColumnOperationState* InState)
		: StatePointer(InState)
	{
	}

	inline FColumnOperationState* TColumnOperationStateHolder<false>::Get()
	{
		return StatePointer;
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	TColumnOperationBuilder<Flags, TContextType, TTarget>::TColumnOperationBuilder(
		TContextType& InContext, TTarget InTarget)
		: Context(InContext)
		, Target(InTarget)
	{
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	TColumnOperationBuilder<Flags, TContextType, TTarget>::TColumnOperationBuilder(
		TContextType& InContext, TTarget InTarget, FColumnOperationState* InState, TBuilderScopeImpl<TTarget>* InScope)
		: Context(InContext)
		, Target(InTarget)
		, StateHolder(InState)
		, ScopePtr(InScope)
	{
	}

	// AddZeroed

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	template<TColumnOperationType... Ts>
	auto TColumnOperationBuilder<Flags, TContextType, TTarget>::AddZeroed() &&
	{
		(AddZeroedType<Ts>(), ...);
		bCommitted = true;
		constexpr EColumnOperationFlags AddedFlags = (TRelationSelectorType<Ts> || ...)
			? EColumnOperationFlags::HasZeroInit | EColumnOperationFlags::HasRelations
			: EColumnOperationFlags::HasZeroInit;
		return MakeNextBuilder<AddedFlags>();
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	template<TDynamicColumnTemplate T, TVariantName Id>
	auto TColumnOperationBuilder<Flags, TContextType, TTarget>::AddZeroed() &&
		requires TContextSupportsDynamicColumns<TContextType>
	{
		static const FName Name = Id.GetName();
		if (const UScriptStruct* ColumnType = Context.GenerateDynamicColumnType(*T::StaticStruct(), Name))
		{
			AddZeroInitColumn(ColumnType);
		}
		bCommitted = true;
		return MakeNextBuilder<EColumnOperationFlags::HasZeroInit>();
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	template<TDynamicColumnTemplate T>
	auto TColumnOperationBuilder<Flags, TContextType, TTarget>::AddZeroed(FName Identifier) &&
		requires TContextSupportsDynamicColumns<TContextType>
	{
		if (const UScriptStruct* ColumnType = Context.GenerateDynamicColumnType(*T::StaticStruct(), Identifier))
		{
			AddZeroInitColumn(ColumnType);
		}
		bCommitted = true;
		return MakeNextBuilder<EColumnOperationFlags::HasZeroInit>();
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	auto TColumnOperationBuilder<Flags, TContextType, TTarget>::AddZeroed(const UScriptStruct* ColumnType) &&
	{
		checkf(ColumnType, TEXT("AddZeroed was called with a null column type."));
		checkf(ColumnType->IsChildOf(FColumn::StaticStruct()) || ColumnType->IsChildOf(FTag::StaticStruct()),
			TEXT("AddZeroed was given '%s', which is neither a column nor a tag."), ColumnType ? *ColumnType->GetName() : TEXT("<unknown>"));
		AddZeroInitColumn(ColumnType);
		bCommitted = true;
		return MakeNextBuilder<EColumnOperationFlags::HasZeroInit>();
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	template<ERelationMatch MatchType, TVariantName Name>
	auto TColumnOperationBuilder<Flags, TContextType, TTarget>::AddZeroed(const TRelation<MatchType, Name>& Relation) &&
	{
		CheckRelationCapabilities();
		CheckAddableRelation<MatchType>();
		if constexpr (TContextSupportsRelationColumns<TContextType>)
		{
			AddRelation(Relation);
		}
		bCommitted = true;
		if constexpr (MatchType == ERelationMatch::SubjectOf || MatchType == ERelationMatch::ObjectOf)
		{
			constexpr EColumnOperationFlags NextFlags = (Flags | EColumnOperationFlags::HasZeroInit | EColumnOperationFlags::HasRelations
				| EColumnOperationFlags::RelationPairAdded) & ~EColumnOperationFlags::OwnsState;
			return TColumnOperationBuilder<NextFlags, TContextType, TTarget>{Context, Target, StateHolder.Get(), ScopePtr};
		}
		else
		{
			return MakeNextBuilder<EColumnOperationFlags::HasZeroInit | EColumnOperationFlags::HasRelations>();
		}
	}

	// Relations

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	template<typename T>
	constexpr void TColumnOperationBuilder<Flags, TContextType, TTarget>::CheckRelationContext()
	{
		static_assert(std::is_default_constructible_v<T>, "A relation passed as a template argument needs a compile-time name and no "
			"row, e.g. TRelation<ERelationMatch::IsIn, \"ChildOf\">. Pass a relation that's only known at runtime or that refers to "
			"another row as an argument instead.");
		CheckRelationCapabilities();
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	constexpr void TColumnOperationBuilder<Flags, TContextType, TTarget>::CheckRelationCapabilities()
	{
		static_assert(TContextSupportsRelationColumns<TContextType>, "Adding or removing a relation as a column requires the "
			"RelationInfo capability.");
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	template<ERelationMatch MatchType>
	constexpr void TColumnOperationBuilder<Flags, TContextType, TTarget>::CheckAddableRelation()
	{
		CheckNotInRelationRowClause();
		static_assert(MatchType == ERelationMatch::IsIn || MatchType == ERelationMatch::SubjectOf || MatchType == ERelationMatch::ObjectOf,
			"Only relations matched with ERelationMatch::IsIn, SubjectOf or ObjectOf can be added. HasObjects and HasSubjects can only be "
			"removed, and DescendantOf and AncestorOf can only be used in queries.");
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	template<ERelationMatch MatchType>
	constexpr void TColumnOperationBuilder<Flags, TContextType, TTarget>::CheckRemovableRelation()
	{
		CheckNotInRelationRowClause();
		static_assert(MatchType != ERelationMatch::DescendantOf && MatchType != ERelationMatch::AncestorOf,
			"Relations matched with ERelationMatch::DescendantOf or AncestorOf describe a query and can't be removed. Remove the relation "
			"that links the rows directly instead, e.g. with SubjectOf.");
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	constexpr void TColumnOperationBuilder<Flags, TContextType, TTarget>::CheckNotInRelationRowClause()
	{
		static_assert(!bRelationRowClause, "Inside OnRelationRow() only columns can be added to the relation rows. End the clause with "
			"CommitRelationRow() to remove columns or change relations on the target rows.");
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	template<TColumnOperationType T>
	void TColumnOperationBuilder<Flags, TContextType, TTarget>::AddZeroedType()
	{
		if constexpr (TRelationSelectorType<T>)
		{
			CheckRelationContext<T>();
			CheckAddableRelation<T::RelationMatch>();
			if constexpr (std::is_default_constructible_v<T> && TContextSupportsRelationColumns<TContextType>)
			{
				AddRelation(T());
			}
		}
		else
		{
			AddZeroInitColumn(T::StaticStruct());
		}
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	template<TColumnOperationType T>
	void TColumnOperationBuilder<Flags, TContextType, TTarget>::RemoveType()
	{
		CheckNotInRelationRowClause();
		if constexpr (TRelationSelectorType<T>)
		{
			CheckRelationContext<T>();
			CheckRemovableRelation<T::RelationMatch>();
			if constexpr (std::is_default_constructible_v<T> && TContextSupportsRelationColumns<TContextType>)
			{
				RemoveRelation(T());
			}
		}
		else
		{
			GetState().RemoveColumns.Add(T::StaticStruct());
		}
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	template<ERelationMatch MatchType, TVariantName Name>
	void TColumnOperationBuilder<Flags, TContextType, TTarget>::AddRelation(const TRelation<MatchType, Name>& Relation)
	{
		const RelationTypeHandle RelationType = FindRelationType(Relation);
		const UScriptStruct* ColumnType = Context.GetRelationTag(RelationType);
		if (ensureMsgf(ColumnType, TEXT("A relation type that isn't registered was added (name '%s', handle %s)."),
			*Relation.RelationName.ToString(),
			Relation.RelationType != InvalidRelationTypeHandle ? *LexToString(static_cast<uint64>(Relation.RelationType)) : TEXT("invalid")))
		{
			GetState().ZeroInitColumns.Add(ColumnType);
		}
		if constexpr (MatchType == ERelationMatch::SubjectOf || MatchType == ERelationMatch::ObjectOf)
		{
			// The target rows' changed column joins this operation. The other row's is added with its tag when the pair is created.
			const UScriptStruct* ChangedColumn = MatchType == ERelationMatch::SubjectOf
				? Context.GetRelationSubjectChangedColumn(RelationType)
				: Context.GetRelationObjectChangedColumn(RelationType);
			if (ColumnType)
			{
				// A new pair overrides every IsIn removal of its type in the same operation, also one listed more than once. Every leave
				// is applied before every creation, so the row keeps the tag. Creating the pair stamps the target rows, so it also
				// overrides a removal of their changed column. A removal that follows checks IsStampedByCreatedPair.
				FColumnOperationState& State = GetState();
				State.RemoveColumns.RemoveSwap(ColumnType, EAllowShrinking::No);
				if (ChangedColumn)
				{
					State.RemoveColumns.RemoveSwap(ChangedColumn, EAllowShrinking::No);
					State.ZeroInitColumns.Add(ChangedColumn);
				}
			}

			// Also recorded for a type that isn't registered, so a following OnRelationRow() refers to this pair. It's skipped when
			// the operation is applied.
			GetState().RelationsToCreate.Add(FRelationToCreate
				{
					.RelationType = ColumnType ? RelationType : InvalidRelationTypeHandle,
					.Match = MatchType,
					.OtherRow = Relation.TargetRow
				});
		}
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	bool TColumnOperationBuilder<Flags, TContextType, TTarget>::IsStampedByCreatedPair(const UScriptStruct* ColumnType)
	{
		if constexpr (TContextSupportsRelationColumns<TContextType>)
		{
			// Only a column that's already added can be a pair's changed column, so the pairs are only looked at then.
			const FColumnOperationState& State = GetState();
			if (!State.RelationsToCreate.IsEmpty() && State.ZeroInitColumns.Contains(ColumnType))
			{
				return State.RelationsToCreate.ContainsByPredicate([this, ColumnType](const FRelationToCreate& Created)
					{
						return Created.RelationType != InvalidRelationTypeHandle
							&& ColumnType == (Created.Match == ERelationMatch::SubjectOf
								? Context.GetRelationSubjectChangedColumn(Created.RelationType)
								: Context.GetRelationObjectChangedColumn(Created.RelationType));
					});
			}
		}
		return false;
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	template<ERelationMatch MatchType, TVariantName Name>
	void TColumnOperationBuilder<Flags, TContextType, TTarget>::RemoveRelation(const TRelation<MatchType, Name>& Relation)
	{
		const RelationTypeHandle RelationType = FindRelationType(Relation);
		// No tag means the type isn't registered, so no row can be in it.
		if (const UScriptStruct* ColumnType = Context.GetRelationTag(RelationType))
		{
			FColumnOperationState& State = GetState();
			if constexpr (MatchType == ERelationMatch::IsIn)
			{
				// A new pair of this type in the same operation keeps the tag, see AddRelation.
				const bool bCreatesPair = State.RelationsToCreate.ContainsByPredicate([RelationType](const FRelationToCreate& Created)
					{
						return Created.RelationType == RelationType;
					});
				if (!bCreatesPair)
				{
					State.RemoveColumns.Add(ColumnType);
				}
			}

			// The target rows' changed columns are added once the operation is applied, for the roles they turn out to leave a pair in.
			State.RelationsToLeave.Add(FRelationToLeave
				{
					.RelationType = RelationType,
					.Match = MatchType,
					.OtherRow = Relation.TargetRow
				});
		}
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	template<ERelationMatch MatchType, TVariantName Name>
	RelationTypeHandle TColumnOperationBuilder<Flags, TContextType, TTarget>::FindRelationType(
		const TRelation<MatchType, Name>& Relation) const
	{
		return Relation.RelationType != InvalidRelationTypeHandle ? Relation.RelationType : Context.FindRelationType(Relation.RelationName);
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	FColumnOperationState& TColumnOperationBuilder<Flags, TContextType, TTarget>::GetState()
	{
		return *StateHolder.Get();
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	template<EColumnOperationFlags AddedFlags>
	auto TColumnOperationBuilder<Flags, TContextType, TTarget>::MakeNextBuilder()
	{
		constexpr EColumnOperationFlags ContentFlags = bRelationRowClause ? EColumnOperationFlags::None : AddedFlags;
		constexpr EColumnOperationFlags NextFlags =
			(Flags | ContentFlags) & ~(EColumnOperationFlags::OwnsState | EColumnOperationFlags::RelationPairAdded);
		return TColumnOperationBuilder<NextFlags, TContextType, TTarget>{Context, Target, StateHolder.Get(), ScopePtr};
	}

	// MakeDataColumnInfo helper

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	template<typename T> requires TAnyDataColumnType<std::decay_t<T>>
	FColumnCreationInfo TColumnOperationBuilder<Flags, TContextType, TTarget>::MakeDataColumnInfo(const UScriptStruct* ColumnType, T&& Value)
	{
		using ValueType = std::decay_t<T>;
		FColumnCreationInfo Info
		{
			.ColumnType = ColumnType,
			// Without a move constructor the source is only ever read, so casting away const is safe.
			.ColumnData = const_cast<ValueType*>(std::addressof(Value)),
			.CopyConstructor = [](const UScriptStruct&, void* Destination, void* Source)
			{
				new(Destination) ValueType(*static_cast<const ValueType*>(Source));
			}
		};
		if constexpr (!std::is_lvalue_reference_v<T> && !std::is_const_v<std::remove_reference_t<T>>)
		{
			Info.MoveConstructor = [](const UScriptStruct&, void* Destination, void* Source)
			{
				new(Destination) ValueType(MoveTemp(*static_cast<ValueType*>(Source)));
			};
		}
		return Info;
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	void TColumnOperationBuilder<Flags, TContextType, TTarget>::AddZeroInitColumn(const UScriptStruct* ColumnType)
	{
		FColumnOperationState& State = GetState();
		if constexpr (bRelationRowClause)
		{
			State.AddRelationRowZeroInitColumn(ColumnType);
		}
		else
		{
			State.ZeroInitColumns.Add(ColumnType);
		}
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	void TColumnOperationBuilder<Flags, TContextType, TTarget>::ReplaceOrAddDataColumn(FColumnCreationInfo&& Info)
	{
		FColumnOperationState& State = GetState();
		if constexpr (bRelationRowClause)
		{
			if (!ReplaceDataColumn(State.RelationsToCreate.Last().RelationRowDataColumns, Info))
			{
				State.AddRelationRowDataColumn(MoveTemp(Info));
			}
		}
		else if (!ReplaceDataColumn(State.DataColumns, Info))
		{
			State.DataColumns.Add(MoveTemp(Info));
		}
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	bool TColumnOperationBuilder<Flags, TContextType, TTarget>::ReplaceDataColumn(TArrayView<FColumnCreationInfo> Columns,
		FColumnCreationInfo& Info)
	{
		bool bReplaced = false;
		for (FColumnCreationInfo& Existing : Columns)
		{
			if (!bReplaced && Existing.ColumnType == Info.ColumnType)
			{
				Existing = MoveTemp(Info);
				bReplaced = true;
			}
		}
		return bReplaced;
	}

	// AddData

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	template<typename... Ts>
	auto TColumnOperationBuilder<Flags, TContextType, TTarget>::AddData(Ts&&... Values) &&
		requires ((TAnyDataColumnType<std::decay_t<Ts>> && !std::is_lvalue_reference_v<Ts>) && ...)
	{
		(ReplaceOrAddDataColumn(MakeDataColumnInfo(std::decay_t<Ts>::StaticStruct(), Forward<Ts>(Values))), ...);
		bCommitted = true;
		return MakeNextBuilder<EColumnOperationFlags::HasData>();
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	template<TVariantName Id, typename T>
	auto TColumnOperationBuilder<Flags, TContextType, TTarget>::AddData(T&& Value) &&
		requires TContextSupportsDynamicColumns<TContextType> && TDataDynamicColumnType<std::decay_t<T>>
			&& (!std::is_lvalue_reference_v<T>)
	{
		static const FName Name = Id.GetName();
		if (const UScriptStruct* ColumnType = Context.GenerateDynamicColumnType(*std::decay_t<T>::StaticStruct(), Name))
		{
			ReplaceOrAddDataColumn(MakeDataColumnInfo(ColumnType, Forward<T>(Value)));
		}
		bCommitted = true;
		return MakeNextBuilder<EColumnOperationFlags::HasData>();
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	template<typename T>
	auto TColumnOperationBuilder<Flags, TContextType, TTarget>::AddData(const FName& Identifier, T&& Value) &&
		requires TContextSupportsDynamicColumns<TContextType> && TDataDynamicColumnType<std::decay_t<T>>
			&& (!std::is_lvalue_reference_v<T>)
	{
		if (const UScriptStruct* ColumnType = Context.GenerateDynamicColumnType(*std::decay_t<T>::StaticStruct(), Identifier))
		{
			ReplaceOrAddDataColumn(MakeDataColumnInfo(ColumnType, Forward<T>(Value)));
		}
		bCommitted = true;
		return MakeNextBuilder<EColumnOperationFlags::HasData>();
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	template<typename TTemplate>
	auto TColumnOperationBuilder<Flags, TContextType, TTarget>::AddData(const UScriptStruct* DynamicColumnType, TTemplate&& TemplateValue) &&
		requires TDataDynamicColumnType<std::decay_t<TTemplate>> && (!std::is_lvalue_reference_v<TTemplate>)
	{
		const UScriptStruct* TemplateType = std::decay_t<TTemplate>::StaticStruct();
		checkf(DynamicColumnType, TEXT("AddData was called with a null dynamic column type."));
		checkf(ColumnUtils::IsDerivedFromDynamicTemplate(DynamicColumnType) && DynamicColumnType->GetSuperStruct() == TemplateType,
			TEXT("AddData was given '%s', which is not a dynamic column type generated from '%s'."),
			DynamicColumnType ? *DynamicColumnType->GetName() : TEXT("<unknown>"), *TemplateType->GetName());
		ReplaceOrAddDataColumn(MakeDataColumnInfo(DynamicColumnType, Forward<TTemplate>(TemplateValue)));
		bCommitted = true;
		return MakeNextBuilder<EColumnOperationFlags::HasData>();
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	auto TColumnOperationBuilder<Flags, TContextType, TTarget>::AddStructData(const UScriptStruct* ColumnType, const void* ColumnData) &&
	{
		checkf(ColumnType, TEXT("AddStructData was called with a null column type."));
		checkf(ColumnType->IsChildOf(FColumn::StaticStruct()),
			TEXT("AddStructData was given '%s', which is not a data column."), ColumnType ? *ColumnType->GetName() : TEXT("<unknown>"));
		checkf(ColumnData, TEXT("AddStructData was called without data for column type '%s'."),
			ColumnType ? *ColumnType->GetName() : TEXT("<unknown>"));
		ReplaceOrAddDataColumn(FColumnCreationInfo
		{
			.ColumnType = ColumnType,
			// Without a move constructor the source is only ever read, so casting away const is safe.
			.ColumnData = const_cast<void*>(ColumnData),
			.CopyConstructor = &ColumnUtils::CopyConstructColumn
		});
		bCommitted = true;
		return MakeNextBuilder<EColumnOperationFlags::HasData>();
	}

	// Remove

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	template<TColumnOperationType... Ts>
	auto TColumnOperationBuilder<Flags, TContextType, TTarget>::Remove() &&
	{
		(RemoveType<Ts>(), ...);
		bCommitted = true;
		// An operation with relations always goes through the overloads with zero-initialized columns, as the target rows get their
		// changed columns with it.
		constexpr EColumnOperationFlags AddedFlags = (TRelationSelectorType<Ts> || ...)
			? EColumnOperationFlags::HasRemoves | EColumnOperationFlags::HasZeroInit | EColumnOperationFlags::HasRelations
			: EColumnOperationFlags::HasRemoves;
		return MakeNextBuilder<AddedFlags>();
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	template<TDynamicColumnTemplate T, TVariantName Id>
	auto TColumnOperationBuilder<Flags, TContextType, TTarget>::Remove() &&
		requires TContextSupportsDynamicColumns<TContextType>
	{
		CheckNotInRelationRowClause();
		static const FName Name = Id.GetName();
		if (const UScriptStruct* ColumnType = Context.FindDynamicColumnType(*T::StaticStruct(), Name))
		{
			if (!IsStampedByCreatedPair(ColumnType))
			{
				GetState().RemoveColumns.Add(ColumnType);
			}
		}
		bCommitted = true;
		return MakeNextBuilder<EColumnOperationFlags::HasRemoves>();
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	template<TDynamicColumnTemplate T>
	auto TColumnOperationBuilder<Flags, TContextType, TTarget>::Remove(FName Identifier) &&
		requires TContextSupportsDynamicColumns<TContextType>
	{
		CheckNotInRelationRowClause();
		if (const UScriptStruct* ColumnType = Context.FindDynamicColumnType(*T::StaticStruct(), Identifier))
		{
			if (!IsStampedByCreatedPair(ColumnType))
			{
				GetState().RemoveColumns.Add(ColumnType);
			}
		}
		bCommitted = true;
		return MakeNextBuilder<EColumnOperationFlags::HasRemoves>();
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	auto TColumnOperationBuilder<Flags, TContextType, TTarget>::Remove(const UScriptStruct* ColumnType) &&
	{
		CheckNotInRelationRowClause();
		checkf(ColumnType, TEXT("Remove was called with a null column type."));
		checkf(ColumnType->IsChildOf(FColumn::StaticStruct()) || ColumnType->IsChildOf(FTag::StaticStruct()),
			TEXT("Remove was given '%s', which is neither a column nor a tag."), ColumnType ? *ColumnType->GetName() : TEXT("<unknown>"));
		if (!IsStampedByCreatedPair(ColumnType))
		{
			GetState().RemoveColumns.Add(ColumnType);
		}
		bCommitted = true;
		return MakeNextBuilder<EColumnOperationFlags::HasRemoves>();
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	template<ERelationMatch MatchType, TVariantName Name>
	auto TColumnOperationBuilder<Flags, TContextType, TTarget>::Remove(const TRelation<MatchType, Name>& Relation) &&
	{
		CheckRelationCapabilities();
		CheckRemovableRelation<MatchType>();
		if constexpr (TContextSupportsRelationColumns<TContextType>)
		{
			RemoveRelation(Relation);
		}
		bCommitted = true;
		// An operation with relations always goes through the overloads with zero-initialized columns, as the target rows get their
		// changed columns with it.
		constexpr EColumnOperationFlags AddedFlags =
			EColumnOperationFlags::HasRemoves | EColumnOperationFlags::HasZeroInit | EColumnOperationFlags::HasRelations;
		return MakeNextBuilder<AddedFlags>();
	}

	// OnRelationRow

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	auto TColumnOperationBuilder<Flags, TContextType, TTarget>::OnRelationRow() &&
		requires (EnumHasAnyFlags(Flags, EColumnOperationFlags::RelationPairAdded))
	{
		bCommitted = true;
		constexpr EColumnOperationFlags ClauseFlags = (Flags | EColumnOperationFlags::RelationRowClause)
			& ~(EColumnOperationFlags::OwnsState | EColumnOperationFlags::RelationPairAdded);
		return TColumnOperationBuilder<ClauseFlags, TContextType, TTarget>{Context, Target, StateHolder.Get(), ScopePtr};
	}

	// Destructor, Commit, DoCommit

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	TColumnOperationBuilder<Flags, TContextType, TTarget>::~TColumnOperationBuilder()
	{
		if constexpr (bRelationRowClause)
		{
			if constexpr (bScopedBuilder)
			{
				// What the clause adds isn't in the content flags, so the data for the relation rows is secured whenever a clause step
				// ends, while the caller's expression temporaries are still alive. Data that's already secured is skipped.
				ScopePtr->SecureDataColumns(GetState());
			}
			else
			{
				checkf(bCommitted, TEXT("OnRelationRow() clause destroyed without calling CommitRelationRow(). "
					"End the clause with .CommitRelationRow() and the ChangeColumns chain with .Commit()."));
			}
		}
		else if constexpr (!bOwnsState && !bScopedBuilder)
		{
			checkf(bCommitted, TEXT("ChangeColumns chain destroyed without calling Commit(). "
				"End every ChangeColumns chain with .Commit()."));
		}
		else if constexpr (bOwnsState)
		{
			checkf(bCommitted, TEXT("ChangeColumns builder constructed but no chain method was called. "
				"Did you forget to add operations (AddZeroed/AddData/Remove)?"));
		}
		else if constexpr (bScopedBuilder)
		{
			// Record the content flags accumulated by this chain step into the shared state
			// so the scope's dispatch can determine which non-templated overload to call.
			FColumnOperationState& State = GetState();
			constexpr EColumnOperationFlags ContentFlagsMask =
				EColumnOperationFlags::HasData | EColumnOperationFlags::HasZeroInit | EColumnOperationFlags::HasRemoves;
			State.OperationFlags |= (Flags & ContentFlagsMask);
			// Secure any data column pointers while the caller's expression temporaries are still alive.
			if constexpr (bHasData)
			{
				ScopePtr->SecureDataColumns(State);
			}
		}
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	auto TColumnOperationBuilder<Flags, TContextType, TTarget>::CommitRelationRow() &&
		requires (EnumHasAnyFlags(Flags, EColumnOperationFlags::RelationRowClause))
	{
		bCommitted = true;
		return TColumnOperationBuilder<Flags & ~EColumnOperationFlags::RelationRowClause, TContextType, TTarget>{
			Context, Target, StateHolder.Get(), ScopePtr};
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	void TColumnOperationBuilder<Flags, TContextType, TTarget>::Commit() &&
		requires (!EnumHasAnyFlags(Flags, EColumnOperationFlags::RelationRowClause))
	{
		if constexpr (!bScopedBuilder)
		{
			checkf(!bCommitted, TEXT("ChangeColumns Commit() called twice."));
			bCommitted = true;
			DoCommit();
		}
		else
		{
			// Scoped builder: mark the chain done without dispatching.
			// The actual dispatch happens in TBuilderScopeImpl::~TBuilderScopeImpl() via RAII.
			bCommitted = true;
		}
	}

	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	void TColumnOperationBuilder<Flags, TContextType, TTarget>::DoCommit()
	{
#if DO_CHECK
		checkf(GetState().bStateAlive, TEXT("ChangeColumns committed after the owning builder was destroyed. "
			"Do not store the result of a ChangeColumns() chain across statement boundaries."));
		if constexpr (bHasRemoves && (bHasData || bHasZeroInit))
		{
			GetState().CheckNoAddRemoveOverlap();
		}
#endif

		FColumnOperationState& State = GetState();
		if constexpr (bHasRelations && TContextSupportsRelationColumns<TContextType>)
		{
			// Adding or removing a relation always records its columns among the zero-initialized ones. The relation's column is among
			// the target rows' own columns, so it's added and removed along with their other column changes in the same operation that
			// leaves and creates the relations. Only removes can leave relations. Either list may be empty, which the context checks.
			static_assert(bHasZeroInit, "An operation with relations is expected to have zero-initialized columns.");
			if constexpr (bHasRemoves && bHasData)
			{
				Context.AddRemoveColumns(Target, State.DataColumns, State.ZeroInitColumns, State.RemoveColumns,
					State.RelationsToLeave, State.RelationsToCreate);
			}
			else if constexpr (bHasRemoves)
			{
				Context.AddRemoveColumns(Target, State.ZeroInitColumns, State.RemoveColumns, State.RelationsToLeave, State.RelationsToCreate);
			}
			else if constexpr (bHasData)
			{
				Context.AddColumns(Target, State.DataColumns, State.ZeroInitColumns, State.RelationsToCreate);
			}
			else
			{
				Context.AddColumns(Target, State.ZeroInitColumns, State.RelationsToCreate);
			}
		}
		else if constexpr (bHasRemoves)
		{
			if constexpr (!bHasData && !bHasZeroInit)
			{
				if (!State.RemoveColumns.IsEmpty())
				{
					Context.RemoveColumns(Target, State.RemoveColumns);
				}
			}
			else if constexpr (bHasData && bHasZeroInit)
			{
				Context.AddRemoveColumns(Target, State.DataColumns, State.ZeroInitColumns, State.RemoveColumns);
			}
			else if constexpr (bHasData)
			{
				Context.AddRemoveColumns(Target, State.DataColumns, State.RemoveColumns);
			}
			else if (!State.ZeroInitColumns.IsEmpty() || !State.RemoveColumns.IsEmpty())
			{
				Context.AddRemoveColumns(Target, State.ZeroInitColumns, State.RemoveColumns);
			}
		}
		else
		{
			if constexpr (bHasData && bHasZeroInit)
			{
				Context.AddColumns(Target, State.DataColumns, State.ZeroInitColumns);
			}
			else if constexpr (bHasData)
			{
				Context.AddColumns(Target, State.DataColumns);
			}
			else if constexpr (bHasZeroInit)
			{
				Context.AddColumns(Target, State.ZeroInitColumns);
			}
		}
	}

	template<typename TTarget>
	TBuilderScopeImpl<TTarget>::TBuilderScopeImpl(TBuilderScopeImpl&& Other)
		: StateStorage(MoveTemp(Other.StateStorage))
		, ContextPtr(Other.ContextPtr)
		, DispatchFn(Other.DispatchFn)
		, SecureFn(Other.SecureFn)
		, DispatchTarget(MoveTemp(Other.DispatchTarget))
	{
		Other.ContextPtr = nullptr;
		Other.DispatchFn = nullptr;
		Other.SecureFn = nullptr;
	}

	template<typename TTarget>
	void TBuilderScopeImpl<TTarget>::SecureDataColumns(FColumnOperationState& State)
	{
		if (SecureFn)
		{
			SecureFn(ContextPtr, State);
		}
	}

	template<typename TTarget>
	TBuilderScopeImpl<TTarget>::TBuilderScopeImpl(void* InContextPtr, FDispatchFn InDispatch, TTarget InTarget, FSecureFn InSecure)
		: ContextPtr(InContextPtr)
		, DispatchFn(InDispatch)
		, SecureFn(InSecure)
		, DispatchTarget(MoveTemp(InTarget))
	{
		checkf(DispatchFn != nullptr, TEXT("TBuilderScopeImpl requires a valid dispatch function."));
		checkf(ContextPtr != nullptr, TEXT("TBuilderScopeImpl requires a valid context pointer."));
	}

	template<typename TTarget>
	TBuilderScopeImpl<TTarget>::~TBuilderScopeImpl()
	{
		if (DispatchFn)
		{
#if DO_CHECK
			StateStorage.CheckNoAddRemoveOverlap();
#endif
			DispatchFn(ContextPtr, DispatchTarget, StateStorage);
		}
	}

	template<typename TTarget>
	bool TBuilderScopeImpl<TTarget>::IsValid() const
	{
		// ContextPtr is set and cleared together with DispatchFn, so either identifies a valid scope.
		return DispatchFn != nullptr;
	}

	template<typename TTarget>
	FColumnOperationState& TBuilderScopeImpl<TTarget>::GetSharedState()
	{
		checkf(DispatchFn != nullptr, TEXT("Attempting to use a default-constructed or moved-from TBuilderScopeImpl."));
		return StateStorage;
	}

} // namespace UE::Editor::DataStorage::Queries
