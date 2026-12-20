// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "QueryEngine/NessBlob.h"
#include "QueryEngine/QueryHandle.h"

#include "Containers/Array.h"
#include "Delegates/IntegerSequence.h"
#include "HAL/Platform.h"
#include "Memory/MemoryView.h"
#include "Misc/AssertionMacros.h"
#include "NessLoadMember.h"
#include "NessSaveMember.h"
#include "NessSpecify.h"
#include "Templates/Tuple.h"
#include "uLang/Common/Text/UTF8String.h"

#include <string_view>
#include <tuple>
#include <type_traits>

// The bytes of a request: the base identity of its query, then its arguments. Aligned for packed data, and on the
// stack unless they are many. Made once the size is known.
class FQueryRequestBytes
{
public:
	explicit FQueryRequestBytes(uint64 InSize);
	~FQueryRequestBytes();

	FQueryRequestBytes(const FQueryRequestBytes&) = delete;
	FQueryRequestBytes& operator=(const FQueryRequestBytes&) = delete;

	uint8* GetData() { return Data; }
	uint64 GetSize() const { return Size; }

private:
	alignas(GMaxPackedAlignment) uint8 Inline[256];
	uint8* Data = nullptr;
	uint64 Size = 0;
};

// The bytes of an argument that has its size before it. Each takes where the argument starts in the bytes of its
// request, and gives where it ends.
uint64 GetSizedArgumentEnd(uint64 Offset, uint64 Size);
uint64 WriteSizedArgument(uint8* Bytes, uint64 Offset, const void* Data, uint64 Size);

// As a sized argument, with zeroes before the size so that the packed bytes are aligned to GMaxPackedAlignment
uint64 GetPackedArgumentEnd(uint64 Offset, uint64 PackedSize);
uint64 WritePackedArgument(uint8* Bytes, uint64 Offset, const FDataPacker& Packer);

// Reads the arguments of a request, in the order they were written
class FQueryArgumentReader
{
public:
	explicit FQueryArgumentReader(FMemoryView InBytes);

	void Read(void* OutData, uint64 Size);

	// The bytes of a sized argument
	FMemoryView ReadSized();

	// The bytes of a packed argument
	FMemoryView ReadPacked();

	bool IsAtEnd() const { return Remaining.IsEmpty(); }

private:
	uint64 NumBytes = 0;
	FMemoryView Remaining;
};

// How an argument of a type is written and read. Each has a fixed size or its size before it, so that two lists of
// arguments of the same types have the same bytes only if every argument does.
// A request writes an argument in two steps: its layout gives where it ends, and with that the size of the request's
// bytes, then it is written into them. A struct is laid out by itself, packed, as a handle saves it.
template <typename T>
struct TQueryArgumentLayout
{
	static_assert(CUsesPackedSerializer<T>, "A struct that is a query argument uses the packed serializer: see CUsesPackedSerializer.");

	explicit TQueryArgumentLayout(const T& Value)
		: Packer(&Value, GetPackedType<T>(), 1)
	{
	}

	uint64 GetEnd(uint64 Offset) const { return GetPackedArgumentEnd(Offset, Packer.GetPackedSize()); }
	uint64 Write(uint8* Bytes, uint64 Offset) const { return WritePackedArgument(Bytes, Offset, Packer); }

	FDataPacker Packer;
};

// How an argument of a type is read. A packed struct is not loaded into a value: it is read in place, see TLoadedQueryArgument.
template <typename T>
struct TQueryArgumentPacker
{
	static_assert(CUsesPackedSerializer<T>, "A struct that is a query argument uses the packed serializer: see CUsesPackedSerializer.");
};

// A number or an enum is its bytes
template <typename T>
	requires (std::is_arithmetic_v<T> || std::is_enum_v<T>)
struct TQueryArgumentLayout<T>
{
	explicit TQueryArgumentLayout(const T& InValue)
		: Value(InValue)
	{
	}

	uint64 GetEnd(uint64 Offset) const { return Offset + sizeof(T); }

	uint64 Write(uint8* Bytes, uint64 Offset) const
	{
		FMemory::Memcpy(Bytes + Offset, &Value, sizeof(T));
		return Offset + sizeof(T);
	}

	T Value;
};

template <typename T>
	requires (std::is_arithmetic_v<T> || std::is_enum_v<T>)
struct TQueryArgumentPacker<T>
{
	static void Unpack(FQueryArgumentReader& Reader, T& OutValue)
	{
		Reader.Read(&OutValue, sizeof(T));
	}
};

// A handle is its identity
template <typename T>
	requires std::is_base_of_v<TQueryHandleUntyped, T>
struct TQueryArgumentLayout<T>
{
	explicit TQueryArgumentLayout(const T& Handle)
		: Identity(Handle.Identity)
	{
	}

	uint64 GetEnd(uint64 Offset) const { return Offset + sizeof(FQueryHash::ByteArray); }

	uint64 Write(uint8* Bytes, uint64 Offset) const
	{
		FMemory::Memcpy(Bytes + Offset, Identity.GetBytes(), sizeof(FQueryHash::ByteArray));
		return Offset + sizeof(FQueryHash::ByteArray);
	}

	FQueryHash Identity;
};

template <typename T>
	requires std::is_base_of_v<TQueryHandleUntyped, T>
struct TQueryArgumentPacker<T>
{
	static void Unpack(FQueryArgumentReader& Reader, T& OutValue)
	{
		Reader.Read(OutValue.Identity.GetBytes(), sizeof(FQueryHash::ByteArray));
	}
};

// A string is its bytes, sized
template <>
struct TQueryArgumentLayout<uLang::CUTF8String>
{
	explicit TQueryArgumentLayout(const uLang::CUTF8String& InValue)
		: Value(InValue)
	{
	}

	uint64 GetEnd(uint64 Offset) const { return GetSizedArgumentEnd(Offset, static_cast<uint64>(Value.ByteLen())); }
	uint64 Write(uint8* Bytes, uint64 Offset) const { return WriteSizedArgument(Bytes, Offset, Value.AsCString(), static_cast<uint64>(Value.ByteLen())); }

	const uLang::CUTF8String& Value;
};

template <>
struct TQueryArgumentPacker<uLang::CUTF8String>
{
	static void Unpack(FQueryArgumentReader& Reader, uLang::CUTF8String& OutValue);
};

// An argument of a request for as long as its query runs: what the query function is called with
template <typename T>
struct TLoadedQueryArgument
{
	void Unpack(FQueryArgumentReader& Reader)
	{
		TQueryArgumentPacker<T>::Unpack(Reader, Value);
	}

	const T& Get() const { return Value; }

	T Value{};
};

// A packed argument is read in place, in the bytes of its request
template <CUsesPackedSerializer T>
struct TLoadedQueryArgument<T>
{
	void Unpack(FQueryArgumentReader& Reader)
	{
		FMemoryView Packed = Reader.ReadPacked();
		if (!IsAligned(Packed.GetData(), GMaxPackedAlignment))
		{
			AlignedCopy = TArray64<uint8>(static_cast<const uint8*>(Packed.GetData()), static_cast<int64>(Packed.GetSize()));
			Packed = MakeMemoryView(AlignedCopy);
		}
		Value = ViewPackedData<T>(Packed);
	}

	const T& Get() const { return *Value; }

	const T* Value = nullptr;

	// Of a request whose bytes are too few to have been allocated aligned
	TArray64<uint8> AlignedCopy;
};

// The arguments of a request, read into the input types of its query
template <typename... Ts>
void UnpackQueryArguments(FMemoryView Bytes, TTuple<Ts...>& OutArguments)
{
	FQueryArgumentReader Reader(Bytes);
	VisitTupleElements([&Reader]<typename T>(T& Argument)
	{
		TQueryArgumentPacker<T>::Unpack(Reader, Argument);
	}, OutArguments);
	check(Reader.IsAtEnd());
}

// The input types of a query, as one struct that Ness knows: it names the signature and has the schema of the
// arguments. A request does not make one, see TQueryArgumentPacker.
template <typename... Ts>
struct TQueryArguments
{
	TTuple<Ts...> Values;
};

// One member per argument, named by its position.
template <typename... Ts>
struct TQueryArgumentsNessBinding : Ness::ICustomBinding
{
	using Type = TQueryArguments<Ts...>;
	static constexpr uint32 N = sizeof...(Ts);

	const Ness::FMemberId MemberIds[N];
	const TTuple<Ness::TMemberSerializer<Ts>...> Serializers;

	template <class Ids>
	TQueryArgumentsNessBinding(Ness::TCustomSpecifier<Ids, N>& Spec)
		: TQueryArgumentsNessBinding(Spec, TMakeIntegerSequence<uint32, sizeof...(Ts)>())
	{
	}

	template <class Ids, uint32... Indices>
	TQueryArgumentsNessBinding(Ness::TCustomSpecifier<Ids, N>& Spec, TIntegerSequence<uint32, Indices...>)
		: MemberIds{Ids::IndexNumeral(static_cast<uint16>(Indices))...}
		, Serializers(Ness::TMemberSerializer<Ts>(Spec, MakeArrayView({MemberIds[Indices]}))...)
	{
		Spec.SetMembers(Serializers.template Get<Indices>().SpecMember()...);
	}

	void Save(Ness::FMemberBuilder& Dst, const Type& Src, const Type* Default, const Ness::FSaveContext& Context) const
	{
		SaveMembers(Dst, Src, Context, TMakeIntegerSequence<uint32, sizeof...(Ts)>());
	}

	void Load(Type& Dst, Ness::FStructLoadView Src, Ness::ECustomLoadMethod Method) const
	{
		Ness::FMemberLoader Members(Src);
		LoadMembers(Dst, Members, Method, TMakeIntegerSequence<uint32, sizeof...(Ts)>());
	}

	template <typename TContext>
	bool Diff(const Type& A, const Type& B, TContext& Context) const
	{
		return DiffMembers(A, B, Context, TMakeIntegerSequence<uint32, sizeof...(Ts)>());
	}

private:
	template <uint32... Indices>
	void SaveMembers(Ness::FMemberBuilder& Dst, const Type& Src, const Ness::FSaveContext& Context, TIntegerSequence<uint32, Indices...>) const
	{
		(Dst.Add(MemberIds[Indices], Serializers.template Get<Indices>().SaveMember(Src.Values.template Get<Indices>(), Context)), ...);
	}

	template <uint32... Indices>
	void LoadMembers(Type& Dst, Ness::FMemberLoader& Members, Ness::ECustomLoadMethod Method, TIntegerSequence<uint32, Indices...>) const
	{
		if (Method == Ness::ECustomLoadMethod::Construct)
		{
			(Serializers.template Get<Indices>().ConstructAndLoadMember(&Dst.Values.template Get<Indices>(), Members), ...);
		}
		else
		{
			(Serializers.template Get<Indices>().LoadMember(Dst.Values.template Get<Indices>(), Members), ...);
		}
	}

	template <typename TContext, uint32... Indices>
	bool DiffMembers(const Type& A, const Type& B, TContext& Context, TIntegerSequence<uint32, Indices...>) const
	{
		return (Serializers.template Get<Indices>().DiffMember(A.Values.template Get<Indices>(), B.Values.template Get<Indices>(), MemberIds[Indices], Context) || ...);
	}
};

namespace Ness
{
template <typename... Ts>
struct TTypename<TQueryArguments<Ts...>>
{
	inline static constexpr std::string_view DeclName = "QueryArguments";
	using Parameters = std::tuple<Ts...>;
};
template <typename... Ts> struct TOccupancyOf<TQueryArguments<Ts...>> : FRequireAll {};
template <typename... Ts> struct TCustomBind<TQueryArguments<Ts...>> { using Type = TQueryArgumentsNessBinding<Ts...>; };
} // namespace Ness

// The arguments' own types are bound before the struct that holds them.
template <typename... Ts>
struct TBindNessMember<TQueryArguments<Ts...>>
{
	static void Bind()
	{
		(TBindNessMember<Ts>::Bind(), ...);
		Ness::BindCustomStructOnce<TQueryArguments<Ts...>, TQueryArgumentsNessBinding<Ts...>, FNessRuntime>();
	}
};
