// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include <memory>
#include <type_traits>

#include "DataStorage/Queries/Conditions.h"
#include "Elements/Framework/TypedElementColumnUtils.h"
#include "Elements/Framework/TypedElementRowHandleArrayView.h"
#include "Misc/EnumClassFlags.h"

namespace UE::Editor::DataStorage::Queries
{

	/**
	 * Tracks which column categories have been accumulated and whether this builder owns
	 * the underlying FColumnOperationState. The single Flags parameter replaces four
	 * separate booleans for more readable template signatures and return types.
	 */
	enum class EColumnOperationFlags : uint8
	{
		None = 0,
		HasData = 1 << 0,
		HasZeroInit = 1 << 1,
		HasRemoves = 1 << 2,
		/** Set only on the initial builder returned by ChangeColumns(). Cleared on every chain step. */
		OwnsState = 1 << 3,
		/**
		 * Marks a builder returned by ChangeColumns(FBuilderScope&). Commit() accumulates into
		 * the scope's shared state but does not dispatch; the scope's destructor dispatches once.
		 * The destructor does not assert if Commit() was not called.
		 */
		ScopedBuilder = 1 << 4,
		/** Set on the builder returned by adding a relation to another row. Only then can OnRelationRow() follow. */
		RelationPairAdded = 1 << 5,
		/**
		 * Set on the builders between OnRelationRow() and CommitRelationRow(). Their changes go to the relation row of the pair added last
		 * and aren't recorded in the content flags, which stay those of the targets.
		 */
		RelationRowClause = 1 << 6,
		/** Set once AddZeroed or Remove was given a relation, so committing only looks for relations to leave or create then. */
		HasRelations = 1 << 7,
	};
	ENUM_CLASS_FLAGS(EColumnOperationFlags);

	/** A relation the target rows of a column operation leave when it's applied. */
	struct FRelationToLeave
	{
		RelationTypeHandle RelationType = InvalidRelationTypeHandle;
		/**
		 * Which of the target rows' relations of this type are left:
		 *   IsIn: all of them, as subject or as object.
		 *   SubjectOf: the one where the target row is the subject and OtherRow the object.
		 *   ObjectOf: the one where OtherRow is the subject and the target row the object.
		 *   HasObjects: all of them where the target row is the subject.
		 *   HasSubjects: all of them where the target row is the object.
		 */
		ERelationMatch Match = ERelationMatch::IsIn;
		/** Only used by SubjectOf and ObjectOf. */
		RowHandle OtherRow = InvalidRowHandle;
	};

	/** A relation created between each target row of a column operation and another row when it's applied. */
	struct FRelationToCreate
	{
		RelationTypeHandle RelationType = InvalidRelationTypeHandle;
		/** SubjectOf when the target rows become subjects of OtherRow, ObjectOf when they become its objects. */
		ERelationMatch Match = ERelationMatch::SubjectOf;
		RowHandle OtherRow = InvalidRowHandle;
		/** The columns added to each relation row, set up by OnRelationRow(). */
		TArrayView<FColumnCreationInfo> RelationRowDataColumns;
		TConstArrayView<const UScriptStruct*> RelationRowZeroInitColumns;
	};

	/**
	 * Accumulated column lists for a single ChangeColumns operation.
	 *
	 * Either owned by value inside the initial TColumnOperationBuilder (OwnsState flag)
	 * returned by ChangeColumns(), or pointed to by a pointer in subsequent chain builders.
	 * No arrays are copied during chaining, only the pointer propagates.
	 */
	struct FColumnOperationState
	{
		TArray<FColumnCreationInfo, TInlineAllocator<8>> DataColumns;
		TArray<const UScriptStruct*, TInlineAllocator<8>> ZeroInitColumns;
		TArray<const UScriptStruct*, TInlineAllocator<8>> RemoveColumns;
		/**
		 * Relations the target rows leave when the operation is applied. They're left before the column changes of the target rows.
		 * Leaving all relations of a type also puts its column in RemoveColumns.
		 */
		TArray<FRelationToLeave, TInlineAllocator<2>> RelationsToLeave;
		/** Relations created once the columns have been changed, so the relation's column is on the target rows by then. */
		TArray<FRelationToCreate, TInlineAllocator<2>> RelationsToCreate;

#if DO_CHECK
		/**
		 * Set to false in the destructor. DoCommit checks it to catch a stored chain in debug builds. This is best effort, since
		 * reading it after destruction is itself undefined.
		 */
		bool bStateAlive = true;
#endif

		/**
		 * OR'd with the content flags (HasData, HasZeroInit, HasRemoves) of each scoped builder
		 * chain as it completes. Used by TBuilderScopeImpl dispatch to determine which
		 * non-templated overload to call at the final Commit point.
		 */
		EColumnOperationFlags OperationFlags = EColumnOperationFlags::None;

		FColumnOperationState() = default;
		/** Moving can relocate the relation row columns, so the views of RelationsToCreate are pointed at their new place. */
		FColumnOperationState(FColumnOperationState&& Other);
		FColumnOperationState(const FColumnOperationState&) = delete;
		~FColumnOperationState();

		FColumnOperationState& operator=(FColumnOperationState&& Other);
		FColumnOperationState& operator=(const FColumnOperationState&) = delete;

#if DO_CHECK
		/**
		 * Asserts that no column type is both added and removed. Mass subtracts removals after applying additions, so the add would
		 * be discarded and any value supplied for it lost without a trace.
		 */
		void CheckNoAddRemoveOverlap() const;
#endif

		/**
		 * The relation row data columns of every entry in RelationsToCreate, so their values can be secured. The elements can be
		 * changed but the array can't, since the views of RelationsToCreate point into it.
		 */
		TArrayView<FColumnCreationInfo> GetRelationRowDataColumns()
		{
			return RelationRowDataColumns;
		}

	private:
		// Only an OnRelationRow() clause adds relation row columns, which guarantees a relation in RelationsToCreate.
		template<EColumnOperationFlags, typename, typename> friend class TColumnOperationBuilder;

		/** Adds a data column to the relation rows of the last entry in RelationsToCreate. */
		void AddRelationRowDataColumn(FColumnCreationInfo&& Info);
		/** Adds a zero-initialized column to the relation rows of the last entry in RelationsToCreate. */
		void AddRelationRowZeroInitColumn(const UScriptStruct* ColumnType);

		/** Points the views of RelationsToCreate at the relation row columns again, after those may have moved. */
		void RebaseRelationRowColumns();

		/**
		 * Storage for the relation row columns of RelationsToCreate, whose views point into it. The columns of each entry follow those of
		 * the entry before it. Only add to them through AddRelationRowDataColumn and AddRelationRowZeroInitColumn.
		 */
		TArray<FColumnCreationInfo, TInlineAllocator<2>> RelationRowDataColumns;
		TArray<const UScriptStruct*, TInlineAllocator<2>> RelationRowZeroInitColumns;
	};

	/** Owns the state as a value member. Used when OwnsState is set. */
	template<bool bOwnsState>
	struct TColumnOperationStateHolder;

	template<>
	struct TColumnOperationStateHolder<true>
	{
		FColumnOperationState State;
		FColumnOperationState* Get();
	};

	/** Holds a non-owning pointer to state owned by the initial builder. */
	template<>
	struct TColumnOperationStateHolder<false>
	{
		FColumnOperationState* StatePointer;
		explicit TColumnOperationStateHolder(FColumnOperationState* InState);
		FColumnOperationState* Get();
	};

	/**
	 * Scope object for accumulating ChangeColumns ops across multiple statements.
	 *
	 * Use when a callback needs to issue conditional or data-dependent column changes that cannot
	 * be expressed as a single fluent chain. Target row(s) are captured at construction; any number
	 * of ChangeColumns(Scope) chains can then append ops to the same shared state. All ops are
	 * dispatched as a single table transition when the scope destructs.
	 *
	 * The timing of that transition depends on which factory created the scope:
	 *   CreateBuilderScope:       dispatches on scope destruction the same way a single ChangeColumns() chain does,
	 *                             so it applies immediately from a direct call and through the command buffer
	 *                             from a processor.
	 *   CreateStagedBuilderScope: defers to the stage's flush point and merges with ops that other callbacks staged
	 *                             on the same rows, so each row moves once.
	 *                             Data columns may be constructed in parallel during the flush, so
	 *                             their copy, move and destructor must be safe off the game thread.
	 *
	 * Example:
	 *   FBuilderScope Scope = Context.CreateBuilderScope(Row);
	 *   Context.ChangeColumns(Scope).AddZeroed<FIsMoving>();
	 *   if (bNeedsBigColumn)
	 *       Context.ChangeColumns(Scope).AddData(FLargeColumn{...});
	 *   // Scope destructs, applying all accumulated changes as one transition.
	 *
	 * Performance: both scope types copy data column values into local storage to guarantee
	 * their lifetime across statement boundaries, making them slightly more expensive than a
	 * single-expression ChangeColumns() chain when no branching is needed.
	 * CreateStagedBuilderScope additionally batches rows at the phase-end flush: rows are
	 * grouped by their composition change and moved together, which is significantly cheaper
	 * than per-row table moves when many processor invocations apply the same column change but
	 * add some bookkeeping cost.
	 */
	template<typename TTarget>
	class TBuilderScopeImpl
	{
		template<typename> friend struct IColumnManagement;
		friend class FColumnManagementContextCapability;
		template<EColumnOperationFlags, typename, typename> friend class TColumnOperationBuilder;

	public:
		/**
		 * No-op default constructor: satisfies UE::MakeDefault<FBuilderScope>() in generated
		 * error branches and enables construction of test/mock scopes. DispatchFn is null; the
		 * destructor does nothing. GetSharedState() asserts non-null before any use.
		 */
		TBuilderScopeImpl() = default;

		/**
		 * Null-clearing move: the moved-from scope has DispatchFn = nullptr and does nothing on
		 * destruction. The moved-to scope retains the valid ContextPtr and moving a live scope past its
		 * creation frame is a programmer error (dangling ContextPtr on dispatch). GetSharedState()
		 * asserts non-null DispatchFn.
		 */
		TBuilderScopeImpl(TBuilderScopeImpl&& Other);

		/** Calls the stored dispatch function on destruction. */
		~TBuilderScopeImpl();

		TBuilderScopeImpl(const TBuilderScopeImpl&) = delete;
		TBuilderScopeImpl& operator=(const TBuilderScopeImpl&) = delete;
		TBuilderScopeImpl& operator=(TBuilderScopeImpl&&) = delete;

		/** Returns false for a default-constructed or moved-from scope, which targets no row and can't be used with ChangeColumns. */
		bool IsValid() const;

	private:
		/**
		 * Type of the dispatch function stored at construction by Context.CreateBuilderScope().
		 * The void* receives the same pointer that was passed to the constructor; each dispatch
		 * instantiation casts it back to the exact TContext* it was stored as, making the cast safe.
		 */
		using FDispatchFn = void(*)(void* ContextPtr, const TTarget& Target, FColumnOperationState& State);
		/** Invokes SecureFn(ContextPtr, State) if set. Called by scoped TColumnOperationBuilder
		 *  destructors with bHasData to copy unsecured ColumnData pointers into stable storage
		 *  while caller temporaries are still alive at the statement boundary. */
		using FSecureFn = void(*)(void* ContextPtr, FColumnOperationState& State);

		/**
		 * Constructs a scope with a context pointer, dispatch function, and target row(s).
		 * Uses mandatory copy elision, so it is constructed directly in the caller's variable.
		 * Only callable via Context.CreateBuilderScope / Context.CreateStagedBuilderScope etc.
		 */
		TBuilderScopeImpl(void* InContextPtr, FDispatchFn InDispatch, TTarget InTarget, FSecureFn InSecure = nullptr);

		/**
		 * Returns the single shared FColumnOperationState for this scope.
		 * All ChangeColumns(Scope) builders point at this same state.
		 */
		FColumnOperationState& GetSharedState();

		/** Calls SecureFn(ContextPtr, State) if set. Called by scoped TColumnOperationBuilder
		 *  destructors when data was committed to the shared state, while the caller's
		 *  expression temporaries are still alive at the statement boundary. */
		void SecureDataColumns(FColumnOperationState& State);

		FColumnOperationState StateStorage;
		void* ContextPtr = nullptr;
		FDispatchFn DispatchFn = nullptr;
		FSecureFn SecureFn = nullptr;
		TTarget DispatchTarget;
	};

	/** Scope for single-row multi-statement ChangeColumns. Dispatches on destructor. */
	using FBuilderScope = TBuilderScopeImpl<RowHandle>;
	/**
	 * Scope for batch multi-row multi-statement ChangeColumns. Dispatches on destructor. The scope keeps a view of the rows it was
	 * created with, so they have to outlive it.
	 */
	using FBatchBuilderScope = TBuilderScopeImpl<FRowHandleArrayView>;

	/** Anything that can be passed as a template argument to AddZeroed or Remove: a column or tag, or a relation. */
	template<typename T>
	concept TColumnOperationType = TConcreteColumnType<T> || TRelationSelectorType<T>;

	/**
	 * Satisfied by context types that can add and remove relations as columns, which takes the RelationInfo capability and the column
	 * changes that leave and create relations in the same operation.
	 */
	template<typename T>
	concept TContextSupportsRelationColumns =
		requires(T& Context, const FName& Name, RelationTypeHandle Type, RowHandle Row, TConstArrayView<const UScriptStruct*> Columns,
			TConstArrayView<FRelationToLeave> ToLeave, TConstArrayView<FRelationToCreate> ToCreate)
		{
			{ Context.FindRelationType(Name) } -> UE::convertible_to<RelationTypeHandle>;
			{ Context.GetRelationTag(Type) } -> UE::convertible_to<const UScriptStruct*>;
			{ Context.GetRelationSubjectChangedColumn(Type) } -> UE::convertible_to<const UScriptStruct*>;
			{ Context.GetRelationObjectChangedColumn(Type) } -> UE::convertible_to<const UScriptStruct*>;
			Context.AddColumns(Row, Columns, ToCreate);
			Context.AddRemoveColumns(Row, Columns, Columns, ToLeave, ToCreate);
		};

	/**
	 * Fluent builder for column operations on rows. Accumulates AddZeroed, AddData and Remove
	 * calls and dispatches to the correct non-templated overload when Commit() is called.
	 *
	 * Relations are added and removed through TRelation, the same way as columns. Adding with SubjectOf or ObjectOf also creates the pair
	 * with the TRelation's row, and OnRelationRow() can follow to add columns to its relation row:
	 *   .AddZeroed(TRelation<ERelationMatch::SubjectOf>(ChildOf, Parent))
	 *       .OnRelationRow()
	 *           .AddData(FWeight{ .Value = 2.0f })
	 *       .CommitRelationRow()
	 * Only removing with IsIn removes the relation's column. The other forms only leave the matching relations.
	 *
	 * All chaining methods are &&-qualified, so they can only be called on an rvalue (a temporary in a fluent chain).
	 * A chain has to end in Commit() within the statement that started it. Holding an intermediate builder, for example with auto,
	 * compiles but leaves it pointing at state that was destroyed at the end of that statement.
	 *
	 * The destructor depends on the builder's role:
	 *   OwnsState: returned by ChangeColumns() and holds FColumnOperationState by value. Asserts if no chain method was called.
	 *   Non-owning, unscoped: returned by AddZeroed/AddData/Remove and points at the owner's state. Asserts if Commit() was
	 *     never called.
	 *   Scoped: returned when chaining from ChangeColumns(Scope). Records the chain's content flags into the scope's shared
	 *     state and secures any data column values, leaving dispatch to the scope's destructor.
	 */
	template<EColumnOperationFlags Flags, typename TContextType, typename TTarget>
	class TColumnOperationBuilder
	{
		template<EColumnOperationFlags, typename, typename> friend class TColumnOperationBuilder;

		static constexpr bool bHasData = EnumHasAnyFlags(Flags, EColumnOperationFlags::HasData);
		static constexpr bool bHasZeroInit = EnumHasAnyFlags(Flags, EColumnOperationFlags::HasZeroInit);
		static constexpr bool bHasRemoves = EnumHasAnyFlags(Flags, EColumnOperationFlags::HasRemoves);
		static constexpr bool bOwnsState = EnumHasAnyFlags(Flags, EColumnOperationFlags::OwnsState);
		static constexpr bool bScopedBuilder = EnumHasAnyFlags(Flags, EColumnOperationFlags::ScopedBuilder);
		static constexpr bool bRelationPairAdded = EnumHasAnyFlags(Flags, EColumnOperationFlags::RelationPairAdded);
		static constexpr bool bRelationRowClause = EnumHasAnyFlags(Flags, EColumnOperationFlags::RelationRowClause);
		static constexpr bool bHasRelations = EnumHasAnyFlags(Flags, EColumnOperationFlags::HasRelations);

		/** Constructs a non-owning chain builder. Used by chain methods on owning builders. InScope is the
		 *  owning TBuilderScopeImpl for a scoped builder, stored so the destructor can call
		 *  SecureDataColumns when bHasData, and null for an unscoped one. Chain methods pass it on
		 *  unconditionally so every builder in the chain can reach the scope. */
		TColumnOperationBuilder(TContextType& InContext, TTarget InTarget,
			FColumnOperationState* InState, TBuilderScopeImpl<TTarget>* InScope);

		// Capability WithWrappers code that creates scoped builders via {*this, Target, &Scope.GetSharedState(), &Scope}.
		// Targeted friendship so the constructor stays private to general callers.
		template<typename> friend struct IColumnManagement;
		template<typename> friend struct ICurrentRowColumnManagement;
		template<typename> friend struct ICurrentBatchColumnManagement;

	public:
		/**
		 * Constructs the owning (initial) builder with empty state. Used by ChangeColumns().
		 * Public so that the capability's ChangeColumns() factory can construct it without requiring
		 * a complex friend declaration into the macro-generated capability class templates.
		 */
		explicit TColumnOperationBuilder(TContextType& InContext, TTarget InTarget);

		TColumnOperationBuilder(const TColumnOperationBuilder&) = delete;
		TColumnOperationBuilder(TColumnOperationBuilder&&) = delete;
		TColumnOperationBuilder& operator=(const TColumnOperationBuilder&) = delete;
		TColumnOperationBuilder& operator=(TColumnOperationBuilder&&) = delete;

		~TColumnOperationBuilder();

		/**
		 * Adds one or more zero-initialized static columns or tags, unnamed dynamic column templates used as plain columns, or relations
		 * with a compile-time name. These can be mixed freely.
		 */
		template<TColumnOperationType... Ts>
		[[nodiscard]] auto AddZeroed() &&;

		/** Generates or retrieves the named dynamic column instance and zero-initializes it. */
		template<TDynamicColumnTemplate T, TVariantName Id>
		[[nodiscard]] auto AddZeroed() && requires TContextSupportsDynamicColumns<TContextType>;

		/** Generates or retrieves the named dynamic column instance and zero-initializes it. */
		template<TDynamicColumnTemplate T>
		[[nodiscard]] auto AddZeroed(FName Identifier) && requires TContextSupportsDynamicColumns<TContextType>;

		/** Zero-initializes a column or tag whose type is only known at runtime. */
		[[nodiscard]] auto AddZeroed(const UScriptStruct* ColumnType) &&;

		/**
		 * Adds the column of a relation named by handle or by name, e.g. AddZeroed(TRelation(ChildOfHandle)). With SubjectOf or ObjectOf
		 * this also creates the relation between each target row and the TRelation's row, and OnRelationRow() can follow. The relation
		 * type has to be registered.
		 */
		template<ERelationMatch MatchType, TVariantName Name>
		[[nodiscard]] auto AddZeroed(const TRelation<MatchType, Name>& Relation) &&;

		/**
		 * Adds one or more static or unnamed dynamic data columns initialized from their respective values. The values have to be
		 * rvalues, since they're only moved into the row when the change is applied. Pass a copy, for instance FFoo(Value), to keep Value.
		 */
		template<typename... Ts>
		[[nodiscard]] auto AddData(Ts&&... Values) &&
			requires ((TAnyDataColumnType<std::decay_t<Ts>> && !std::is_lvalue_reference_v<Ts>) && ...);

		/** Generates or retrieves the named dynamic data column instance and initializes it from Value, which has to be an rvalue. */
		template<TVariantName Id, typename T>
		[[nodiscard]] auto AddData(T&& Value) &&
			requires TContextSupportsDynamicColumns<TContextType> && TDataDynamicColumnType<std::decay_t<T>>
				&& (!std::is_lvalue_reference_v<T>);

		/** Generates or retrieves the named dynamic data column instance and initializes it from Value, which has to be an rvalue. */
		template<typename T>
		[[nodiscard]] auto AddData(const FName& Identifier, T&& Value) &&
			requires TContextSupportsDynamicColumns<TContextType> && TDataDynamicColumnType<std::decay_t<T>>
				&& (!std::is_lvalue_reference_v<T>);

		/**
		 * Adds a dynamic data column whose type is only known at runtime, initialized from TemplateValue, which has to be an rvalue.
		 * DynamicColumnType is recorded as the column's type and has to be generated from TTemplate, so it shares the template's layout.
		 */
		template<typename TTemplate>
		[[nodiscard]] auto AddData(const UScriptStruct* DynamicColumnType, TTemplate&& TemplateValue) &&
			requires TDataDynamicColumnType<std::decay_t<TTemplate>> && (!std::is_lvalue_reference_v<TTemplate>);

		/** Adds a data column whose type is only known at runtime, copied from ColumnData, which has to be a live ColumnType. */
		[[nodiscard]] auto AddStructData(const UScriptStruct* ColumnType, const void* ColumnData) &&;

		/**
		 * Removes one or more static columns or tags, unnamed dynamic column templates used as plain columns, or relations with a
		 * compile-time name. These can be mixed freely.
		 */
		template<TColumnOperationType... Ts>
		[[nodiscard]] auto Remove() &&;

		/** Looks up and removes the named dynamic column instance. Silent no-op if not found. */
		template<TDynamicColumnTemplate T, TVariantName Id>
		[[nodiscard]] auto Remove() && requires TContextSupportsDynamicColumns<TContextType>;

		/** Looks up and removes the named dynamic column instance. Silent no-op if not found. */
		template<TDynamicColumnTemplate T>
		[[nodiscard]] auto Remove(FName Identifier) && requires TContextSupportsDynamicColumns<TContextType>;

		/** Removes a column or tag whose type is only known at runtime. */
		[[nodiscard]] auto Remove(const UScriptStruct* ColumnType) &&;

		/**
		 * Takes the rows out of relations of the type named by handle or by name. IsIn leaves all of them and removes the relation's
		 * column, SubjectOf and ObjectOf leave one pair, HasObjects and HasSubjects leave the ones in that role. Silent no-op if the type
		 * isn't registered. In a staged scope, every staged leave is applied before every staged creation, so this never removes a pair
		 * another row staged in the same flush. IsIn next to a new pair of the same type in one operation leaves the other pairs and
		 * keeps the relation's column.
		 */
		template<ERelationMatch MatchType, TVariantName Name>
		[[nodiscard]] auto Remove(const TRelation<MatchType, Name>& Relation) &&;

		/**
		 * Starts adding columns to the relation rows of the pair added just before. Only Add* calls can follow, and the clause ends with
		 * CommitRelationRow(), which continues the chain on the target rows.
		 */
		[[nodiscard]] auto OnRelationRow() && requires (EnumHasAnyFlags(Flags, EColumnOperationFlags::RelationPairAdded));

		/** Ends an OnRelationRow() clause and continues the chain on the target rows. */
		[[nodiscard]] auto CommitRelationRow() && requires (EnumHasAnyFlags(Flags, EColumnOperationFlags::RelationRowClause));

		/** Commits the operation. Must be called exactly once on non-owning builders. */
		void Commit() && requires (!EnumHasAnyFlags(Flags, EColumnOperationFlags::RelationRowClause));

	private:
		void DoCommit();

		/** Returns the builder for the next step of the chain. Content flags of a relation row clause aren't recorded. */
		template<EColumnOperationFlags AddedFlags>
		auto MakeNextBuilder();

		template<TColumnOperationType T>
		void AddZeroedType();

		template<TColumnOperationType T>
		void RemoveType();

		/** Whether a pair this operation creates stamps the target rows with ColumnType. */
		bool IsStampedByCreatedPair(const UScriptStruct* ColumnType);

		template<typename T>
		static constexpr void CheckRelationContext();

		static constexpr void CheckRelationCapabilities();

		template<ERelationMatch MatchType>
		static constexpr void CheckAddableRelation();

		template<ERelationMatch MatchType>
		static constexpr void CheckRemovableRelation();

		static constexpr void CheckNotInRelationRowClause();

		/** Adds the relation's column and, for SubjectOf and ObjectOf, the pair to create. */
		template<ERelationMatch MatchType, TVariantName Name>
		void AddRelation(const TRelation<MatchType, Name>& Relation);

		template<ERelationMatch MatchType, TVariantName Name>
		void RemoveRelation(const TRelation<MatchType, Name>& Relation);

		/** Returns the handle the relation names directly, or looks it up by name. */
		template<ERelationMatch MatchType, TVariantName Name>
		RelationTypeHandle FindRelationType(const TRelation<MatchType, Name>& Relation) const;

		FColumnOperationState& GetState();

		template<typename T> requires TAnyDataColumnType<std::decay_t<T>>
		static FColumnCreationInfo MakeDataColumnInfo(const UScriptStruct* ColumnType, T&& Value);

		/** Adds a zero-initialized column to the target rows, or inside a relation row clause to the relation rows. */
		void AddZeroInitColumn(const UScriptStruct* ColumnType);

		/**
		 * Replaces an existing data column with the same ColumnType, or appends if none exists. Inside a relation row clause this applies
		 * to the relation rows.
		 */
		void ReplaceOrAddDataColumn(FColumnCreationInfo&& Info);

		/** Moves Info over the entry in Columns with the same ColumnType. Returns false if there's none. */
		static bool ReplaceDataColumn(TArrayView<FColumnCreationInfo> Columns, FColumnCreationInfo& Info);

		TContextType& Context;
		TTarget Target;
		TColumnOperationStateHolder<bOwnsState> StateHolder;
		TBuilderScopeImpl<TTarget>* ScopePtr = nullptr;
		bool bCommitted = false;
	};

} // namespace UE::Editor::DataStorage::Queries

#include "Elements/Framework/ColumnOperationBuilder.inl"
