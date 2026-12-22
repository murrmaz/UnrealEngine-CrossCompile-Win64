// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "NessCtti.h"
#include "NessBindTraits.h"
#include "NessReflectLeaf.h"
#include "NessSplitTypes.h"
#include "NessTypename.h"
#include "Containers/StaticArray.h"
#include "Containers/StringView.h"
#include "Delegates/IntegerSequence.h"
#include <array>
#include <tuple>

namespace Ness
{

// Struct named via Ids' type tag
//
// Tagged name has precedence over TTypename + GetOuterScope() and reflected names
// NameStruct may return FStructId, FSplitStructId, FType, FSplitType, TType<...> or TSplitType<...>
// NameStruct overloads used by multiple .cpp files must be defined in the struct header
template <class Ids, class T>
concept TaggedStruct = requires { NameStruct(typename Ids::template Tag<T>{}); };

// Enum named via Ids' type tag
//
// Tagged name has precedence over TTypename + GetOuterScope() and reflected names
// NameEnum must return FEnumId
// NameEnum overloads used by multiple .cpp files must be defined in the enum header
template <class Ids, typename E>
concept TaggedEnum = requires { NameEnum(typename Ids::template Tag<E>{}); };

template <class Ids, typename T>
concept TaggedType = TaggedStruct<Ids, T> || TaggedEnum<Ids, T>;

////////////////////////////////////////////////////////////////////////////////////////////////

inline FAnsiStringView ToAnsiView(std::string_view Str) { return FAnsiStringView(Str.data(), Str.length()); }

template<typename T>
using RangeBind = typename TRangeBind<T>::Type;

template<typename T>
using CustomBind = typename TCustomBind<T>::Type;

template <typename T>
using StaticArrayBind = TStaticArrayBind<std::remove_cv_t<T>>;

////////////////////////////////////////////////////////////////////////////////////////////////

// Register TTypename from CTTI, lower prio than TaggedType
template<CttiReflected T>
struct TTypename<T> 
{
	inline static constexpr std::string_view DeclName = CttiOf<T>::Name;
	inline static constexpr std::string_view Namespace = CttiOf<T>::Namespace;
};

////////////////////////////////////////////////////////////////////////////////////////////////

// TStaticArray binding
template <typename T, uint32 N, uint32 Alignment>
struct TStaticArrayBind<TStaticArray<T, N, Alignment>>
{
    using ElementType = T;
    static constexpr std::size_t Extent = N;
};

// std::array binding
template <typename T, std::size_t N>
struct TStaticArrayBind<std::array<T, N>> {
    using ElementType = T;
    static constexpr std::size_t Extent = N;
};

template <typename T>
concept StaticArray = requires { StaticArrayBind<T>::Extent; };

namespace Private
{
// Collapses multi-dimensional static array names, 
// e.g. int[1][2] or std::array<std::array<int, 2>, 1> -> std::tuple<int,1,2> -> "static_array<int,1,2>"
template <typename ElementType, std::size_t... Extents>
struct StaticArrayParameters
{
    using Type = std::tuple<ElementType, TDecimalTypename<Extents>...>;   // innermost element + extents
};

template <StaticArray T, std::size_t... Extents>
struct StaticArrayParameters<T, Extents...>
: StaticArrayParameters<typename StaticArrayBind<T>::ElementType, Extents..., StaticArrayBind<T>::Extent>
{};
} // namespace Private

struct FStaticArrayTypename
{
	inline static constexpr std::string_view DeclName = "static_array";
	inline static constexpr std::string_view Namespace;
};

template<StaticArray T>
struct TTypename<T> : FStaticArrayTypename
{
	using Parameters = typename Private::StaticArrayParameters<T>::Type;
};

////////////////////////////////////////////////////////////////////////////////////////////////

template<class Ids, class Typename>
FScopeId IndexScope()
{
	return Ids::template GetOuterScope<Typename>();
}

template <class Ids>
concept NamespaceScopedIds = requires { Ids::IndexNamespace(FAnsiStringView{}); };

template<NamespaceScopedIds Ids, typename Typename>
FScopeId IndexScope() requires (Typename::Namespace.size() > 0)
{
	FScopeId Outer = Ids::template GetOuterScope<Typename>();
	FFlatScopeId Namespace = Ids::IndexNamespace(ToAnsiView(Typename::Namespace));
	return Outer ? Ids::GetIndexer().NestFlatScope(Outer, Namespace) : FScopeId(Namespace);
}

////////////////////////////////////////////////////////////////////////////////////////////////

namespace Private
{
	template<class Ids> FType		ResolveEnum(FEnumId Id)		{ return Ids::GetIndexer().Resolve(Id); }
	template<class Ids> FType		ResolveEnum(FType Name)		{ return Name; }
	template<class Ids> FEnumId		IndexEnum(FEnumId Id)		{ return Id; }
	template<class Ids> FEnumId		IndexEnum(FType Name)		{ return Ids::IndexEnum(Name); }

	template<class T>
	concept Typenamed = requires { TTypename<T>{}; };
}

// Index name of E in Ids namespace
template<class Ids, Enumeration E>
FType IndexEnumName()
{
	static_assert(Private::Typenamed<E>, "Unnamed enum! Add NameEnum(Tag<E>), TTypename<E> + GetOuterScope() or CTTI");
	using Typename = TTypename<E>;
	return { IndexScope<Ids, Typename>(), FTypenameId(Ids::IndexTypename(ToAnsiView(Typename::DeclName))) };
}

template<class Ids, Enumeration E>
FType IndexEnumName() requires (TaggedEnum<Ids, E>)
{
	return Private::ResolveEnum<Ids>(NameEnum(typename Ids::template Tag<E>{}));
}

template<class Ids, EnumProxy T>
FType IndexEnumName()
{
	return IndexEnumName<Ids, typename TEnumProxy<T>::Enum>();
}

////////////////////////////////////////////////////////////////////////////////////////////////

namespace Private // IndexStruct helpers
{

// Recursively determine if a parameteric type contains any split name
template<class Ids, typename ...Ts>
consteval bool HasSplitParameters(std::tuple<Ts...>*);

template<class Ids, class Typename>
consteval bool IsSplitTypename()
{
    return ExplicitBindName<Typename>;
}

template<class Ids, ParametricName Typename>
consteval bool IsSplitTypename() requires (!ExplicitBindName<Typename>)
{
    using Tuple = typename Typename::Parameters;
	return HasSplitParameters<Ids>((Tuple*)nullptr);
}

template<class Ids, typename ReturnType>
consteval bool IsSplitTaggedName()
{
	if constexpr (std::is_base_of_v<FStructId, ReturnType> || std::is_same_v<FType, ReturnType>)
	{
		return false; // FStructId, FDualStructId, FType
	}
	else if constexpr (std::is_same_v<FSplitStructId, ReturnType> || std::is_base_of_v<FSplitType, ReturnType>)
	{
		return true; // FSplitStructId, FSplitType, TSplitType<...>
	}
	else // TType<...>
	{
		static_assert(std::is_base_of_v<FType, ReturnType>);
		using Tuple = typename ReturnType::Parameters;
		return HasSplitParameters<Ids>((Tuple*)nullptr);
	}
}

template<class Ids, typename T>
consteval bool IsSplitStructName()
{
	return IsSplitTypename<Ids, TTypename<T>>();
}

template<class Ids, typename T>
consteval bool IsSplitStructName() requires (TaggedStruct<Ids,T>)
{
	return IsSplitTaggedName<Ids, decltype(NameStruct(typename Ids::template Tag<T>{}))>();
}

template<class Ids, typename T>
consteval bool IsSplitParameterName()
{
	if constexpr (LeafType<T> || DecimalTypename<T>)
	{
		return EnumProxy<T>;
	}
	else if constexpr (std::is_void_v<RangeBind<T>>)
	{
		return IsSplitStructName<Ids, T>();
	}
	// Range parameters are always split, range decl name is type-erased
	return true;
}

template<class Ids, typename ...Ts>
consteval bool HasSplitParameters(std::tuple<Ts...>*)
{
	return (IsSplitParameterName<Ids, Ts>() || ...);
}

////////////////////////////////////////////////////////////////////////////////////////////////

inline FSplitType Split(FType Dual) { return {Dual, Dual}; }
inline FSplitType Split(FSplitType Both) { return Both; }

template<class Ids, Arithmetic T>
FType IndexParameterName()
{
	static constexpr FUnpackedLeafType Leaf = ReflectArithmetic<T>;
	return { NoId, FTypenameId(Ids::IndexTypename(ToAnsiView(ArithmeticName<Leaf.Type, Leaf.Width>))) };
}

template<class Ids, Enumeration Enum>
auto IndexParameterName()
{
	return IndexEnumName<Ids, Enum>();
}

template<class Ids, EnumProxy T>
FSplitType IndexParameterName()
{
	const FType DeclType = IndexEnumName<Ids, T>();
	const FType BindName = { NoId, FTypenameId(Ids::IndexTypename(ToAnsiView(TEnumProxy<T>::BindName))) };
	return { .BindType = Ids::GetIndexer().MakeParametricType(BindName, MakeArrayView(&DeclType, 1)), .DeclType = DeclType };
}

template<class Ids, DecimalTypename Constant>
auto IndexParameterName()
{
	return FType { NoId, FTypenameId(Ids::IndexDecimal(Constant::Value)) };
}

// IndexStructName fwd declaration
template<class Ids, typename T>
auto IndexStructParameterName();

template<class Ids, typename T>
auto IndexParameterName()
{
	using RangeBinding = RangeBind<T>;
	if constexpr (std::is_void_v<RangeBinding>)
	{
		return IndexStructParameterName<Ids, T>();
	}
	else
	{
		FSplitType ItemParam = Split(IndexParameterName<Ids, typename RangeBinding::ItemType>());
		FType SizeParam = Ids::GetIndexer().MakeRangeParameter(RangeSizeOf(typename RangeBinding::SizeType{}));

		// Type-erase range decl name for persistent serialization
		FType RangeDeclType = Ids::GetIndexer().MakeAnonymousParametricType({ItemParam.DeclType, SizeParam});

		// The range bind name should be unique for in-memory serialization
		FType RangeBindName = { NoId, FTypenameId(Ids::IndexTypename(ToAnsiView(RangeBinding::RangeBindName))) };
		FType RangeBindType = Ids::GetIndexer().MakeParametricType(RangeBindName, {ItemParam.BindType, SizeParam});

		return FSplitType { .BindType = RangeBindType, .DeclType = RangeDeclType};
	}
}

template<class Ids, typename... Ts>
FType IndexParametricType(FType TemplatedType, const std::tuple<Ts...>*)
{
	FType Parameters[] = { (IndexParameterName<Ids, Ts>())... };
	return Ids::GetIndexer().MakeParametricType(TemplatedType, Parameters);
}

template<class Ids, typename... Ts>
FSplitType IndexParametricType(FSplitType TemplatedType, const std::tuple<Ts...>*)
{
	const FSplitType Params[] = { Split(IndexParameterName<Ids, Ts>())... };

	auto IndexParametricMember = [&]<uint32... Is>(FType FSplitType::* Member, TIntegerSequence<uint32, Is...>)
	{
		const FType MemberParams[] = { Params[Is].*Member... };
		return Ids::GetIndexer().MakeParametricType(TemplatedType.*Member, MemberParams);
	};

	constexpr auto Seq = TMakeIntegerSequence<uint32, sizeof...(Ts)>();

	return { .BindType = IndexParametricMember(&FSplitType::BindType, Seq),
			 .DeclType = IndexParametricMember(&FSplitType::DeclType, Seq) };
}

////////////////////////////////////////////////////////////////////////////////////////////////

template<class Ids, typename Typename>
FTypenameId IndexDeclName()
{
	return FTypenameId(Ids::IndexTypename(ToAnsiView(Typename::DeclName)));
}

template<class Ids, typename Typename>
FTypenameId IndexBindName()
{
	return FTypenameId(Ids::IndexTypename(ToAnsiView(Typename::BindName)));
}

template<class Type, class Ids, class Typename>
Type IndexBaseTypenameAs()
{
	FType Out = { IndexScope<Ids, Typename>(), IndexDeclName<Ids, Typename>() };

	if constexpr (std::is_same_v<Type, FType>)	return Out;
	else										return Split(Out);
}

template<class Type, class Ids, ExplicitBindName Typename>
Type IndexBaseTypenameAs()
{
	FScopeId Scope = IndexScope<Ids, Typename>();
	return FSplitType { .BindType = { Scope, IndexBindName<Ids, Typename>() },
						.DeclType = { Scope, IndexDeclName<Ids, Typename>() } };
}

template<class Type, class Ids, class Typename>
Type IndexStructTypenameAs()
{
	Type BaseName = IndexBaseTypenameAs<Type, Ids, Typename>();
	if constexpr (ParametricName<Typename>)
	{
		return IndexParametricType<Ids>(BaseName, (typename Typename::Parameters*)nullptr);
	}
	return BaseName;
}

template<class Ids, class T>
auto IndexStructTypename()
{
	using Typename = TTypename<T>;
	if constexpr (IsSplitTypename<Ids, Typename>())
	{
		return IndexStructTypenameAs<FSplitType, Ids, Typename>();
	}
	else
	{
		return IndexStructTypenameAs<FType, Ids, Typename>();
	}
}

template<class Ids>
FDualStructId IndexStructId(FType Dual)
{
	return FDualStructId(Ids::IndexStruct(Dual));
}

template<class Ids>
FSplitStructId IndexStructId(FSplitType Both)
{
	return { FBindId{Ids::IndexStruct(Both.BindType)},
			 FDeclId{Ids::IndexStruct(Both.DeclType)} };
}

// Index TType/TSplitType -> parametric FType/FSplitType
template<class Ids, ParametricName Type>
auto IndexTaggedParameters(Type TemplatedType)
{
	static constexpr typename Type::Parameters* Tuple = nullptr;
	if constexpr (std::is_base_of_v<FSplitType, Type> || HasSplitParameters<Ids>(Tuple))
	{
		return IndexParametricType<Ids>(Split(TemplatedType), Tuple);
	}
	else
	{
		return IndexParametricType<Ids>(TemplatedType, Tuple);
	}
}

template<class Ids, class Type>
auto IndexTaggedStructId(Type Name)
{
	if constexpr (std::is_same_v<FSplitStructId, Type> || std::is_same_v<FDualStructId, Type>)
	{
		return Name;
	}
	else if constexpr (std::is_same_v<FStructId, Type>)
	{
		// NameStruct returning FStructId implies the name isn't split
		return FDualStructId(Name);
	}
	else
	{
		static_assert(!std::is_base_of_v<FStructId, Type>);
		return IndexStructId<Ids>(Name);
	}
}

template<class Ids, ParametricName Type>
auto IndexTaggedStructId(Type TemplatedType)
{
	return IndexStructId<Ids>(IndexTaggedParameters<Ids>(TemplatedType));
}

template<class Ids> FType		ResolveType(FType Name)			{ return Name; }
template<class Ids> FSplitType	ResolveType(FSplitType Name)	{ return Name; }
template<class Ids> FType		ResolveType(FStructId Id)		{ return Ids::GetIndexer().Resolve(Id); }
template<class Ids> FSplitType	ResolveType(FSplitStructId Id)	{ return { .BindType = ResolveType<Ids>(Id.BindId), .DeclType = ResolveType<Ids>(Id.DeclId) }; }

template<class Ids, class T>
auto IndexStructName()
{
	return IndexStructTypename<Ids, T>();
}

template<class Ids, class T>
auto IndexStructName() requires (TaggedStruct<Ids,T>)
{
	auto Name = NameStruct(typename Ids::template Tag<T>{});
	if constexpr (ParametricName<decltype(Name)>)
	{
		return IndexTaggedParameters<Ids>(Name);
	}
	else
	{
		return ResolveType<Ids>(Name);
	}
}

template<class Ids, typename T>
auto IndexStructParameterName()
{
	return IndexStructName<Ids, T>();
}

} // end namespace Private (IndexStruct helpers)

////////////////////////////////////////////////////////////////////////////////////////////////

// Index name of T in Ids namespace
//
// @return FSplitStructId or FDualStructId
template<class Ids, class T>
auto IndexStruct()
{
	static_assert(Private::Typenamed<T>, "Unnamed struct! Add NameStruct(Tag<T>), TTypename<T> + GetOuterScope() or CTTI");
	return Private::IndexStructId<Ids>(Private::IndexStructTypename<Ids, T>());
}

template<class Ids, class T>
auto IndexStruct() requires (TaggedStruct<Ids, T>)
{
	return Private::IndexTaggedStructId<Ids>(NameStruct(typename Ids::template Tag<T>{}));
}

// Index name of E in Ids namespace
template<class Ids, Enumeration E>
FEnumId IndexEnum()
{
	return Ids::IndexEnum(IndexEnumName<Ids, E>());
}

template<class Ids, Enumeration E>
FEnumId IndexEnum() requires (TaggedEnum<Ids, E>)
{
	return Private::IndexEnum<Ids>(NameEnum(typename Ids::template Tag<E>{}));
}

template<class Ids, EnumProxy T>
FEnumId IndexEnum()
{
	return IndexEnum<Ids, typename TEnumProxy<T>::Enum>();
}

////////////////////////////////////////////////////////////////////////////////////////////////
// Below caching heuristics are not tuned, code bloat might be more important than perf.
// Currently only member struct ids use cache, parameter ids and TScopedStructBinding do not.
// Tagged names are uncached since they're likely cached inside NameStruct

// IndexStruct() with cache for TTypename literal
//
// @return FSplitStructId or FDualStructId
template<class Ids, class T>
auto GetStructId()
{
	static auto FromTypename = IndexStruct<Ids, T>();
	return FromTypename;
}
template<class Ids, class T>
auto GetStructId() requires (TaggedStruct<Ids, T>)
{
	return IndexStruct<Ids, T>();
}

// IndexEnum() with cache for TTypename literal
template<class Ids, EnumLeaf E>
FEnumId GetEnumId()
{
	static auto FromTypename = IndexEnum<Ids, E>();
	return FromTypename;
}
template<class Ids, EnumLeaf E>
FEnumId GetEnumId() requires (TaggedEnum<Ids, E>)
{
	return IndexEnum<Ids, E>();
}

} // namespace Ness