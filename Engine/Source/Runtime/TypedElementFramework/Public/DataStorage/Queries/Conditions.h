// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include <algorithm>
#include "DataStorage/CommonTypes.h"
#include "Templates/SubclassOf.h"
#include "UObject/WeakObjectPtrTemplates.h"

class UScriptStruct;

namespace UE::Editor::DataStorage
{
	class ICoreProvider;

namespace Queries
{
	struct FColumnBase
	{
		/** Compile-time marker required by TColumnSelectorType. Allows TColumn<> instances to be used in descriptor-based overloads. */
		using ColumnMarker = void;

		TWeakObjectPtr<const UScriptStruct> TypeInfo = nullptr;
		FName Identifier = NAME_None;

	protected:
		FColumnBase() = default;
		explicit FColumnBase(TWeakObjectPtr<const UScriptStruct> ColumnTypeInfo, const FName& InIdentifier)
			: TypeInfo(ColumnTypeInfo)
			, Identifier(InIdentifier)
		{}
	};

	template<TColumnParamType T, TVariantName Id = TVariantName<0>()>
	struct TColumn final : public FColumnBase
	{
		using DescribedType = T;
		explicit TColumn() : FColumnBase(T::StaticStruct(), NAME_None) {}
		explicit TColumn(const FName& Identifier) : FColumnBase(T::StaticStruct(), Identifier) {}
	};

	template<TColumnParamType T, TVariantName Id> requires (decltype(Id)::Size > 0)
	struct TColumn<T, Id> final : public FColumnBase
	{
		using DescribedType = T;
		explicit TColumn() : FColumnBase(T::StaticStruct(), []()
			{
				static FName Name = Id.GetName();
				return Name;
			}()) {}
	};

	template<>
	struct TColumn<void> final : public FColumnBase
	{
		using DescribedType = void;
		explicit TColumn(TWeakObjectPtr<const UScriptStruct> ColumnTypeInfo) : FColumnBase(ColumnTypeInfo, NAME_None) {}
		explicit TColumn(TWeakObjectPtr<const UScriptStruct> ColumnTypeInfo, const FName& Identifier)
			: FColumnBase(ColumnTypeInfo, Identifier)
		{
		}

		explicit TColumn(TWeakObjectPtr<UScriptStruct> ColumnTypeInfo) : FColumnBase(ColumnTypeInfo, NAME_None) {}
		explicit TColumn(TWeakObjectPtr<UScriptStruct> ColumnTypeInfo, const FName& Identifier)
			: FColumnBase(ColumnTypeInfo, Identifier)
		{
		}

		explicit TColumn(const UScriptStruct* ColumnTypeInfo) : FColumnBase(ColumnTypeInfo, NAME_None) {}
		explicit TColumn(const UScriptStruct* ColumnTypeInfo, const FName& Identifier)
			: FColumnBase(ColumnTypeInfo, Identifier)
		{
		}

		explicit TColumn(UScriptStruct* ColumnTypeInfo) : FColumnBase(ColumnTypeInfo, NAME_None) {}
		explicit TColumn(UScriptStruct* ColumnTypeInfo, const FName& Identifier)
			: FColumnBase(ColumnTypeInfo, Identifier)
		{
		}

		// Prevent the most vexing parse by rejecting other raw pointers.
		// UScriptStruct-derived pointers are excluded so they fall through to the UScriptStruct* constructor via base conversion.
		template<typename T> requires (!std::is_base_of_v<UScriptStruct, T>)
		TColumn(T*) = delete;
	};
	TColumn(TWeakObjectPtr<const UScriptStruct>) -> TColumn<void>;
	TColumn(TWeakObjectPtr<const UScriptStruct>, const FName&) -> TColumn<void>;
	TColumn(TWeakObjectPtr<UScriptStruct>) -> TColumn<void>;
	TColumn(TWeakObjectPtr<UScriptStruct>, const FName&) -> TColumn<void>;
	TColumn(const UScriptStruct*) -> TColumn<void>;
	TColumn(const UScriptStruct*, const FName&) -> TColumn<void>;
	TColumn(UScriptStruct*) -> TColumn<void>;
	TColumn(UScriptStruct*, const FName&) -> TColumn<void>;

	template<typename T>
	concept TColumnSelectorType = requires { typename UE::remove_cvref_t<T>::ColumnMarker; };

	/** Satisfied by TColumn instances whose described type is dynamic (TDynamicColumnTemplate or void). */
	template<typename T>
	concept TDynamicColumnSelectorType = TColumnSelectorType<T> &&
		(std::is_void_v<typename UE::remove_cvref_t<T>::DescribedType> ||
		 TDynamicColumnTemplate<typename UE::remove_cvref_t<T>::DescribedType>);

	/** Satisfied by context types that support generating and looking up dynamic column instances. */
	template<typename T>
	concept TContextSupportsDynamicColumns = requires(T& Context, const UScriptStruct& S, const FName& N)
	{
		{ Context.GenerateDynamicColumnType(S, N) } -> UE::convertible_to<const UScriptStruct*>;
		{ Context.FindDynamicColumnType(S, N) } -> UE::convertible_to<const UScriptStruct*>;
	};

	/** Any static or dynamic column/tag type. Includes both concrete static columns and dynamic column templates. */
	template<typename T>
	concept TConcreteColumnType = TColumnType<T> || TDynamicColumnTemplate<T>;

	/** Satisfied by FColumn-derived dynamic column templates. Excludes FTag-derived dynamic templates, which carry no data. */
	template<typename T>
	concept TDataDynamicColumnType = TDynamicColumnTemplate<T> && UE::derived_from<T, FColumn>;

	/** Satisfied by any data-bearing column type, both static data columns and dynamic data column templates. */
	template<typename T>
	concept TAnyDataColumnType = TDataColumnType<T> || TDataDynamicColumnType<T>;

	/**
	 * How a row has to take part in a relation to match. IsIn is checked per table, all other matches need a check per row.
	 * SubjectOf and ObjectOf are pinned to a specific counterpart row. HasObjects and HasSubjects, and their hierarchy aliases
	 * HasParents and HasChildren, match any counterpart.
	 */
	enum class ERelationMatch : uint8
	{
		/** Participates in any role. */
		IsIn,
		/** Is a subject of a specific object row. */
		SubjectOf,
		/** Is an object of a specific subject row. */
		ObjectOf,
		/** Has at least one object in this relation, so the row is a subject of something. */
		HasObjects,
		/** Has at least one subject in this relation, so the row is an object of something. */
		HasSubjects,
		/** Is a descendant of a specific reference row. Only for relation types that form a hierarchy. */
		DescendantOf,
		/** Is an ancestor of a specific reference row. Only for relation types that form a hierarchy. */
		AncestorOf,
		/** Alias for HasObjects, named for hierarchies. */
		HasParents = HasObjects,
		/** Alias for HasSubjects, named for hierarchies. */
		HasChildren = HasSubjects
	};

	/** Whether DescendantOf and AncestorOf also match the reference row itself. */
	enum class ERelationIncludeSelf : uint8
	{
		No,
		Yes
	};

	/** The data every TRelation holds, so the general template and the compile-time name specialization have the same members. */
	struct FRelationBase
	{
		/** Name the relation type was registered under. Only used when RelationType isn't set. */
		FName RelationName = NAME_None;
		RelationTypeHandle RelationType = InvalidRelationTypeHandle;
		/** The counterpart row for SubjectOf and ObjectOf, or the reference row for DescendantOf and AncestorOf. */
		RowHandle TargetRow = InvalidRowHandle;
		/** Only used by DescendantOf and AncestorOf. */
		ERelationIncludeSelf IncludeSelf = ERelationIncludeSelf::No;
	};

	/**
	 * Describes a relation the same way TColumn describes a column. It only holds the description, what is done with it depends on where
	 * it's used, such as a table's composition, a column change or a query.
	 *
	 * Usage:
	 *   TRelation(FName("ChildOf"))
	 *   TRelation(ChildOfHandle)
	 *   TRelation<ERelationMatch::SubjectOf>(FName("ChildOf"), ObjectRow)
	 *   TRelation<ERelationMatch::ObjectOf>(FName("ChildOf"), SubjectRow)
	 *   TRelation<ERelationMatch::HasObjects>(FName("ChildOf")) for a row with any objects, so a subject.
	 *   TRelation<ERelationMatch::HasSubjects>(FName("ChildOf")) for a row with any subjects, so an object.
	 *   TRelation<ERelationMatch::DescendantOf>(FName("ChildOf"), AncestorRow, ERelationIncludeSelf::No)
	 *   TRelation<ERelationMatch::AncestorOf>(FName("ChildOf"), DescendantRow, ERelationIncludeSelf::No)
	 *   TRelation<ERelationMatch::HasParents>(FName("ChildOf")), an alias for HasObjects.
	 *   TRelation<ERelationMatch::HasChildren>(FName("ChildOf")), an alias for HasSubjects.
	 *   TRelation<ERelationMatch::IsIn, "ChildOf">()
	 *   TRelation<ERelationMatch::SubjectOf, "ChildOf">(ObjectRow)
	 *   TRelation<ERelationMatch::HasObjects, "ChildOf">()
	 * Every form that takes a name also takes a RelationTypeHandle.
	 */
	template<ERelationMatch MatchType = ERelationMatch::IsIn, TVariantName Name = TVariantName<0>()>
	struct TRelation final : public FRelationBase
	{
		/** Compile-time marker required by TRelationSelectorType. */
		using RelationMarker = void;
		static constexpr ERelationMatch RelationMatch = MatchType;

		/** IsIn: runtime relation name. */
		explicit TRelation(const FName& InRelationName) requires (MatchType == ERelationMatch::IsIn)
			: FRelationBase{ .RelationName = InRelationName }
		{
		}

		/** IsIn: pre-resolved handle. */
		explicit TRelation(RelationTypeHandle InRelationType) requires (MatchType == ERelationMatch::IsIn)
			: FRelationBase{ .RelationType = InRelationType }
		{
		}

		/** SubjectOf or ObjectOf: runtime relation name, pinned counterpart row. */
		TRelation(const FName& InRelationName, RowHandle InTargetRow)
			requires (MatchType == ERelationMatch::SubjectOf || MatchType == ERelationMatch::ObjectOf)
			: FRelationBase{ .RelationName = InRelationName, .TargetRow = InTargetRow }
		{
		}

		/** SubjectOf or ObjectOf: pre-resolved handle, pinned counterpart row. */
		TRelation(RelationTypeHandle InRelationType, RowHandle InTargetRow)
			requires (MatchType == ERelationMatch::SubjectOf || MatchType == ERelationMatch::ObjectOf)
			: FRelationBase{ .RelationType = InRelationType, .TargetRow = InTargetRow }
		{
		}

		/** HasObjects or HasSubjects: runtime relation name, any counterpart. */
		explicit TRelation(const FName& InRelationName)
			requires (MatchType == ERelationMatch::HasObjects || MatchType == ERelationMatch::HasSubjects)
			: FRelationBase{ .RelationName = InRelationName }
		{
		}

		/** HasObjects or HasSubjects: pre-resolved handle, any counterpart. */
		explicit TRelation(RelationTypeHandle InRelationType)
			requires (MatchType == ERelationMatch::HasObjects || MatchType == ERelationMatch::HasSubjects)
			: FRelationBase{ .RelationType = InRelationType }
		{
		}

		/** DescendantOf or AncestorOf: runtime relation name, reference row, optional self-inclusion. */
		TRelation(const FName& InRelationName, RowHandle ReferenceRow, ERelationIncludeSelf InIncludeSelf)
			requires (MatchType == ERelationMatch::DescendantOf || MatchType == ERelationMatch::AncestorOf)
			: FRelationBase{ .RelationName = InRelationName, .TargetRow = ReferenceRow, .IncludeSelf = InIncludeSelf }
		{
		}

		/** DescendantOf or AncestorOf: pre-resolved handle, reference row, optional self-inclusion. */
		TRelation(RelationTypeHandle InRelationType, RowHandle ReferenceRow, ERelationIncludeSelf InIncludeSelf)
			requires (MatchType == ERelationMatch::DescendantOf || MatchType == ERelationMatch::AncestorOf)
			: FRelationBase{ .RelationType = InRelationType, .TargetRow = ReferenceRow, .IncludeSelf = InIncludeSelf }
		{
		}
	};

	/** Compile-time name partial specialization. RelationType is always unset, the relation type is looked up by name. */
	template<ERelationMatch MatchType, TVariantName Name> requires (decltype(Name)::Size > 0)
	struct TRelation<MatchType, Name> final : public FRelationBase
	{
		/** Compile-time marker required by TRelationSelectorType. */
		using RelationMarker = void;
		static constexpr ERelationMatch RelationMatch = MatchType;

		/** IsIn, HasObjects or HasSubjects. */
		TRelation()
			requires (MatchType == ERelationMatch::IsIn || MatchType == ERelationMatch::HasObjects
				|| MatchType == ERelationMatch::HasSubjects)
			: FRelationBase{ .RelationName = GetStaticName() }
		{
		}

		/** SubjectOf or ObjectOf: pinned counterpart row. */
		explicit TRelation(RowHandle InTargetRow)
			requires (MatchType == ERelationMatch::SubjectOf || MatchType == ERelationMatch::ObjectOf)
			: FRelationBase{ .RelationName = GetStaticName(), .TargetRow = InTargetRow }
		{
		}

		/** DescendantOf or AncestorOf: reference row, optional self-inclusion. */
		TRelation(RowHandle ReferenceRow, ERelationIncludeSelf InIncludeSelf)
			requires (MatchType == ERelationMatch::DescendantOf || MatchType == ERelationMatch::AncestorOf)
			: FRelationBase{ .RelationName = GetStaticName(), .TargetRow = ReferenceRow, .IncludeSelf = InIncludeSelf }
		{
		}

	private:
		static FName GetStaticName()
		{
			static const FName StaticName = Name.GetName();
			return StaticName;
		}
	};
	TRelation(const FName&) -> TRelation<ERelationMatch::IsIn>;
	TRelation(RelationTypeHandle) -> TRelation<ERelationMatch::IsIn>;

	template<typename T>
	concept TRelationSelectorType = requires { typename UE::remove_cvref_t<T>::RelationMarker; };

	/*
	 * Compile Context used to resolve dynamic columns when FConditions are compiled
	 */
	class IQueryConditionCompileContext
	{
	public:
		virtual ~IQueryConditionCompileContext() = default;
		virtual const UScriptStruct* GenerateDynamicColumnType(
			const UScriptStruct& TemplateType, const FName& Identifier) const = 0;
	};

	/*
	 * Specialized compile context that accepts an ICoreProvider
	 */
	class FEditorStorageQueryConditionCompileContext : public IQueryConditionCompileContext
	{
	public:
		TYPEDELEMENTFRAMEWORK_API explicit FEditorStorageQueryConditionCompileContext(ICoreProvider* InDataStorage);
		TYPEDELEMENTFRAMEWORK_API virtual const UScriptStruct* GenerateDynamicColumnType(
			const UScriptStruct& TemplateType, const FName& Identifier) const override;

	private:
		ICoreProvider* DataStorage;
	};


	/**
	 * Product of boolean combination of multiple columns. This can be used to verify if a collection of columns match
	 * the stored columns.
	 * NOTE: You must call Compile() before you call any members accessing the conditions
	 */
	class FConditions final
	{
	public:
		using ContainsCallback = TFunctionRef<bool(uint8_t ColumnIndex, TWeakObjectPtr<const UScriptStruct> Column)>;

		TYPEDELEMENTFRAMEWORK_API friend FConditions operator&&(const FConditions& Lhs, FColumnBase Rhs);
		TYPEDELEMENTFRAMEWORK_API friend FConditions operator&&(const FConditions& Lhs, const FConditions& Rhs);
		TYPEDELEMENTFRAMEWORK_API friend FConditions operator&&(FColumnBase Lhs, FColumnBase Rhs);
		TYPEDELEMENTFRAMEWORK_API friend FConditions operator&&(FColumnBase Lhs, const FConditions& Rhs);

		TYPEDELEMENTFRAMEWORK_API friend FConditions operator||(const FConditions& Lhs, FColumnBase Rhs);
		TYPEDELEMENTFRAMEWORK_API friend FConditions operator||(const FConditions& Lhs, const FConditions& Rhs);
		TYPEDELEMENTFRAMEWORK_API friend FConditions operator||(FColumnBase Lhs, FColumnBase Rhs);
		TYPEDELEMENTFRAMEWORK_API friend FConditions operator||(FColumnBase Lhs, const FConditions& Rhs);

		TYPEDELEMENTFRAMEWORK_API FConditions();
		// Not marked as "explicit" to allow conversion from a column. This means that conditions with a single
		// argument can be written in the same way as ones that use combinations.
		TYPEDELEMENTFRAMEWORK_API FConditions(FColumnBase Column);

		// Compile must be called before using any functions that access the columns
		TYPEDELEMENTFRAMEWORK_API FConditions& Compile(const IQueryConditionCompileContext& CompileContext);

		// Check whether these query conditions have been compiled
		TYPEDELEMENTFRAMEWORK_API bool IsCompiled() const;

		/** Convert the conditions into a string and append them to the provided string. */
		TYPEDELEMENTFRAMEWORK_API void AppendToString(FString& Output) const;

		/** Runs the provided list of columns through the conditions and returns true if a valid combination of columns is found. */
		TYPEDELEMENTFRAMEWORK_API bool Verify(TConstArrayView<FColumnBase> AvailableColumns) const;
		/**
		 * Runs the provided list of columns through the conditions and returns true if a valid combination of columns is found.
		 * This version returns a list of the columns that were used to match the condition.
		 */
		TYPEDELEMENTFRAMEWORK_API bool Verify(
			TArray<TWeakObjectPtr<const UScriptStruct>>& MatchedColumns,
			TConstArrayView<FColumnBase> AvailableColumns,
			bool AvailableColumnsAreSorted = false) const;
		/** Runs the provided list of columns through the conditions and returns true if a valid combination of columns is found. */
		TYPEDELEMENTFRAMEWORK_API bool Verify(TConstArrayView<TWeakObjectPtr<const UScriptStruct>> AvailableColumns,
			bool AvailableColumnsAreSorted = false) const;
		/**
		 * Runs the provided list of columns through the conditions and returns true if a valid combination of columns is found.
		 * This version returns a list of the columns that were used to match the condition.
		 */
		TYPEDELEMENTFRAMEWORK_API bool Verify(
			TArray<TWeakObjectPtr<const UScriptStruct>>& MatchedColumns,
			TConstArrayView<TWeakObjectPtr<const UScriptStruct>> AvailableColumns,
			bool AvailableColumnsAreSorted = false) const;
		/** Runs the provided list of columns through the conditions and returns true if a valid combination of columns is found. */
		TYPEDELEMENTFRAMEWORK_API bool Verify(TSet<TWeakObjectPtr<const UScriptStruct>> AvailableColumns) const;
		/** Runs through the list of query conditions and uses the callback to verify if a column is available. */
		TYPEDELEMENTFRAMEWORK_API bool Verify(ContainsCallback Callback) const;

		/** Returns the minimum number of columns needed for a successful match. */
		TYPEDELEMENTFRAMEWORK_API uint8_t MinimumColumnMatchRequired() const;
		/** Returns a list of all columns used. This can include duplicate columns. */
		TYPEDELEMENTFRAMEWORK_API TConstArrayView<TWeakObjectPtr<const UScriptStruct>> GetColumns() const;
		/** Whether or not there are any columns registered for operation.*/
		TYPEDELEMENTFRAMEWORK_API bool IsEmpty() const;
		/** Whether the conditions contain any columns that are dynamic templates. */
		TYPEDELEMENTFRAMEWORK_API bool UsesDynamicTemplates() const;

	private:
		template<typename AvailableColumnType, typename ProjectionFunction>
		bool VerifyWithDynamicColumn(TConstArrayView<AvailableColumnType> AvailableColumns, uint64& OutMatches, ProjectionFunction Projection) const;
		
		void AppendName(FString& Output, TWeakObjectPtr<const UScriptStruct> TypeInfo) const;

		bool EntersScopeNext(uint8_t Index) const;
		bool EntersScope(uint8_t Index) const;
		bool Contains(TWeakObjectPtr<const UScriptStruct> ColumnType, const TArray<FColumnBase>& AvailableColumns) const;

		bool VerifyBootstrap(ContainsCallback Contains) const;
		bool VerifyRange(uint8_t& TokenIndex, uint8_t& ColumnIndex, ContainsCallback Contains) const;

		void ConvertColumnBitToArray(TArray<TWeakObjectPtr<const UScriptStruct>>& MatchedColumns, uint64 ColumnBits) const;

		uint8_t MinimumColumnMatchRequiredRange(uint8_t& Front) const;

		static void AppendQuery(FConditions& Target, const FConditions& Source);

		static constexpr SIZE_T MaxColumnCount = 32;
		static constexpr SIZE_T MaxTokenCount = 64;

		enum class Token : uint8_t
		{
			None,
			And,
			Or,
			ScopeOpen,
			ScopeClose
		};

		enum class EColumnFlags : uint8_t
		{
			DynamicColumnTemplate = 1 << 0
		};
		FRIEND_ENUM_CLASS_FLAGS(EColumnFlags);
		
		using ColumnArray = TArray<TWeakObjectPtr<const UScriptStruct>, TInlineAllocator<MaxColumnCount>>;
		using TokenArray = TArray<Token, TInlineAllocator<MaxTokenCount>>;
		using IdentifierArray = TArray<FName, TInlineAllocator<MaxColumnCount>>;
		using ColumnFlagArray = TArray<EColumnFlags, TInlineAllocator<MaxColumnCount>>;

		ColumnArray Columns;
		ColumnFlagArray ColumnFlags;
		TokenArray Tokens;
		IdentifierArray Identifiers;
		uint8_t ColumnCount = 0;
		uint8_t TokenCount = 0;
		bool bIsCompiled = false;
	};

	TYPEDELEMENTFRAMEWORK_API FConditions operator&&(const FConditions& Lhs, FColumnBase Rhs);
	TYPEDELEMENTFRAMEWORK_API FConditions operator&&(const FConditions& Lhs, const FConditions& Rhs);
	TYPEDELEMENTFRAMEWORK_API FConditions operator&&(FColumnBase Lhs, FColumnBase Rhs);
	TYPEDELEMENTFRAMEWORK_API FConditions operator&&(FColumnBase Lhs, const FConditions& Rhs);

	TYPEDELEMENTFRAMEWORK_API FConditions operator||(const FConditions& Lhs, FColumnBase Rhs);
	TYPEDELEMENTFRAMEWORK_API FConditions operator||(const FConditions& Lhs, const FConditions& Rhs);
	TYPEDELEMENTFRAMEWORK_API FConditions operator||(FColumnBase Lhs, FColumnBase Rhs);
	TYPEDELEMENTFRAMEWORK_API FConditions operator||(FColumnBase Lhs, const FConditions& Rhs);
} // namespace Queries
} // namespace UE::Editor::DataStorage

