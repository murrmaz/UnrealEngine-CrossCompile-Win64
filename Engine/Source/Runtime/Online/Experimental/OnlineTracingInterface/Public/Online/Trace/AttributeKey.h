// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Algo/AllOf.h"
#include "Concepts/SameAs.h"
#include "Containers/StringView.h"
#include "CoreTypes.h"
#include "Misc/AssertionMacros.h"
#include "Online/Trace/TraceLiteral.h"
#include "Online/Trace/TraceNameCacheWord.h"
#include "Online/Trace/TraceTypes.h"
#include "Templates/UnrealTemplate.h"

#include <type_traits>

namespace UE::Online::Trace
{

class FTraceNameCache;

/** A declared attribute name, with the value type it accepts and the privacy class of its values. */
class FAttributeKey
{
public:
	constexpr FAnsiStringView GetName() const
	{
		return Name;
	}

	constexpr EAttributeType GetType() const
	{
		return Type;
	}

	/** Decides where the key's values may go once recorded. */
	constexpr EAttributeSensitivity GetSensitivity() const
	{
		return Sensitivity;
	}

	/** Scalar for every Bool, Int64 and Double key, and for no String key. */
	constexpr EAttributeShape GetShape() const
	{
		return Shape;
	}

	/** 1 to MaxStringBytes for a String key; 0 for another type. */
	constexpr uint16 GetMaxBytes() const
	{
		return MaxBytes;
	}

	/** The largest byte cap a String key may declare. */
	static constexpr int32 MaxStringBytes = 4096;

protected:
	constexpr FAttributeKey(const FAnsiStringView InName, const EAttributeType InType, const EAttributeSensitivity InSensitivity, const EAttributeShape InShape, const uint16 InMaxBytes)
		: Name(InName)
		, Type(InType)
		, Sensitivity(InSensitivity)
		, Shape(InShape)
		, MaxBytes(InMaxBytes)
	{
	}

private:
	friend FTraceNameCache;
#if UE_ONLINE_TRACING_TEST_SEAMS
	friend struct FTraceNameCacheWordTestAccess;
#endif

	FAnsiStringView Name;
	EAttributeType Type;
	EAttributeSensitivity Sensitivity;
	/** In the bytes the alignment of CacheWord leaves after the class, so a key stays 32 bytes on 64-bit targets. */
	EAttributeShape Shape;
	uint16 MaxBytes;
	/** The registry id this key was last given; each module's copy of a declared key has its own. */
	FTraceNameCacheWord CacheWord;
};

static_assert(sizeof(void*) != 8 || sizeof(FAttributeKey) == 32, "A declared key's shape and byte cap fit in its padding.");

namespace Private
{
	/** Not constexpr, like TraceNameMustBePrintableAsciiAndNotEmpty: reaching it at compile time fails the compilation. */
	inline void AttributeKeyMustBeNonePiiOrSensitive()
	{
		checkf(false, TEXT("An attribute key must be declared None, Pii or Sensitive; providers drop the values of an Unclassified key."));
	}

	/** Fails, at compile time when evaluated there, unless Sensitivity is None, Pii or Sensitive. */
	constexpr void CheckAttributeSensitivity(const EAttributeSensitivity Sensitivity)
	{
		switch (Sensitivity)
		{
		case EAttributeSensitivity::None:
		case EAttributeSensitivity::Pii:
		case EAttributeSensitivity::Sensitive:
			break;
		case EAttributeSensitivity::Unclassified:
		default:
			AttributeKeyMustBeNonePiiOrSensitive();
			break;
		}
	}

	/** The key a span's error code is exported under, which no declared key may take. */
	inline constexpr ANSICHAR ReservedErrorTypeKey[] = "error.type";

	/** In any case. */
	constexpr bool IsReservedAttributeKeyName(const ANSICHAR* Name, const int32 Length)
	{
		if (Length != UE_ARRAY_COUNT(ReservedErrorTypeKey) - 1)
		{
			return false;
		}
		for (int32 Index = 0; Index < Length; ++Index)
		{
			const ANSICHAR Char = Name[Index];
			const ANSICHAR Lower = Char >= 'A' && Char <= 'Z' ? static_cast<ANSICHAR>(Char - 'A' + 'a') : Char;
			if (Lower != ReservedErrorTypeKey[Index])
			{
				return false;
			}
		}
		return true;
	}

	/** Not constexpr: reaching it at compile time fails the compilation. */
	inline void StringKeyMustHaveATextShapeAndACapOf1To4096()
	{
		checkf(false, TEXT("A String key's shape is Enumerated, Identifier or FreeText, and its byte cap is 1 to 4096."));
	}

	/** Fails, at compile time when evaluated there, unless Shape is a String key's and MaxBytes is in its range. */
	constexpr void CheckStringKey(const EAttributeShape Shape, const int32 MaxBytes)
	{
		if (Shape == EAttributeShape::Scalar || static_cast<uint8>(Shape) > static_cast<uint8>(EAttributeShape::FreeText) || MaxBytes < 1 || MaxBytes > FAttributeKey::MaxStringBytes)
		{
			StringKeyMustHaveATextShapeAndACapOf1To4096();
		}
	}
}

/** A key whose value type is part of its C++ type, so a value of another type does not compile. */
template <EAttributeType InType>
class TAttributeKey final : public FAttributeKey
{
public:
	/** A Bool, Int64 or Double key, whose shape is Scalar. */
	template <int32 NameSize>
		requires (InType != EAttributeType::String)
	consteval TAttributeKey(const ANSICHAR (&InName)[NameSize], const EAttributeSensitivity InSensitivity)
		: FAttributeKey(FAnsiStringView(InName, NameSize - 1), InType, InSensitivity, EAttributeShape::Scalar, 0)
	{
		Private::CheckTraceLiteral(InName, NameSize - 1);
		Private::CheckAttributeSensitivity(InSensitivity);
	}

	/** A String key; MaxBytes, 1 to 4096, is checked at compile time. */
	template <int32 NameSize>
		requires (InType == EAttributeType::String)
	consteval TAttributeKey(const ANSICHAR (&InName)[NameSize], const EAttributeSensitivity InSensitivity, const EAttributeShape InShape, const int32 InMaxBytes)
		: FAttributeKey(FAnsiStringView(InName, NameSize - 1), InType, InSensitivity, InShape, static_cast<uint16>(InMaxBytes))
	{
		Private::CheckTraceLiteral(InName, NameSize - 1);
		Private::CheckAttributeSensitivity(InSensitivity);
		Private::CheckStringKey(InShape, InMaxBytes);
	}
};

namespace Private
{
	/** The character types, which hold text rather than numbers. Not TIsCharType: it counts uint16 as a character. */
	template <typename ValueType>
	inline constexpr bool TIsCharacter_V = std::is_same_v<ValueType, char> || std::is_same_v<ValueType, wchar_t>
		|| std::is_same_v<ValueType, char8_t> || std::is_same_v<ValueType, char16_t> || std::is_same_v<ValueType, char32_t>;

	/**
	 * Integers that fit an int64 unchanged, decided by type so a write compiles alike on every target: not bool, not
	 * characters, nothing wider than 64 bits, and no unsigned type wider than unsigned int, as unsigned long is 64 bits
	 * on some targets.
	 */
	template <typename ValueType, typename IntegerType = std::remove_cv_t<std::remove_reference_t<ValueType>>>
	inline constexpr bool TIsAttributeInteger_V = std::is_integral_v<IntegerType> && !std::is_same_v<IntegerType, bool> && !TIsCharacter_V<IntegerType>
		&& !std::is_same_v<IntegerType, unsigned long> && !std::is_same_v<IntegerType, unsigned long long> && sizeof(IntegerType) <= sizeof(int64);

	template <typename ValueType>
	inline constexpr bool TIsAttributeString_V =
		std::is_convertible_v<ValueType, FStringView> || std::is_convertible_v<ValueType, FUtf8StringView> || std::is_convertible_v<ValueType, FAnsiStringView>;
}

/**
 * True when a value of ValueType can be written to a key of type Type: exactly bool for Bool, an integer that
 * fits an int64 for Int64, a floating-point value or such an integer for Double, and TCHAR, UTF-8 or narrow text
 * for String. A uint64, unsigned long or size_t is refused: cast it to int64 yourself. An integer written to a
 * Double key is rounded above 2^53.
 */
template <typename ValueType, EAttributeType Type>
concept CAttributeValueOf =
	(Type == EAttributeType::Bool && std::is_same_v<std::remove_cv_t<std::remove_reference_t<ValueType>>, bool>)
	|| (Type == EAttributeType::Int64 && Private::TIsAttributeInteger_V<ValueType>)
	|| (Type == EAttributeType::Double && (std::is_floating_point_v<std::remove_cv_t<std::remove_reference_t<ValueType>>> || Private::TIsAttributeInteger_V<ValueType>))
	|| (Type == EAttributeType::String && Private::TIsAttributeString_V<ValueType>);

/**
 * An attribute value as a provider receives it. String values are not copied: they are valid only until the
 * write that carries them returns. Narrow text is passed on as UTF-8, so it must be ASCII, which builds with ensures
 * report. Visit() reads any value; each Get function requires GetType() to match, and for String, call
 * GetTcharString() when IsTcharString() is true, else GetUtf8String().
 */
class FAttributeValue
{
public:
	/** Takes exactly bool, so a pointer such as a string never becomes a Bool value. */
	template <UE::CSameAs<bool> BoolType>
	explicit FAttributeValue(const BoolType bInValue)
		: Type(EAttributeType::Bool)
		, bValue(bInValue)
	{
	}

	explicit FAttributeValue(const int64 InValue)
		: Type(EAttributeType::Int64)
		, IntValue(InValue)
	{
	}

	explicit FAttributeValue(const double InValue)
		: Type(EAttributeType::Double)
		, DoubleValue(InValue)
	{
	}

	explicit FAttributeValue(const FUtf8StringView InValue)
		: Type(EAttributeType::String)
		, StringValue{ InValue.GetData(), InValue.Len() }
	{
	}

	explicit FAttributeValue(const FStringView InValue)
		: Type(EAttributeType::String)
		, bTcharString(true)
		, StringValue{ InValue.GetData(), InValue.Len() }
	{
	}

	EAttributeType GetType() const
	{
		return Type;
	}

	/**
	 * Each Get function below on another type than the value's, or the other kind of String, is a checked error.
	 * Where the check does not stop it, it returns that type's default: false, 0, 0.0 or an empty view.
	 */
	bool GetBool() const
	{
		if (Type != EAttributeType::Bool)
		{
			checkNoEntry();
			return false;
		}
		return bValue;
	}

	int64 GetInt64() const
	{
		if (Type != EAttributeType::Int64)
		{
			checkNoEntry();
			return 0;
		}
		return IntValue;
	}

	double GetDouble() const
	{
		if (Type != EAttributeType::Double)
		{
			checkNoEntry();
			return 0.0;
		}
		return DoubleValue;
	}

	/** True for a String value held as TCHAR text, false for one held as UTF-8. */
	bool IsTcharString() const
	{
		return Type == EAttributeType::String && bTcharString;
	}

	FUtf8StringView GetUtf8String() const
	{
		if (Type != EAttributeType::String || bTcharString)
		{
			checkNoEntry();
			return FUtf8StringView();
		}
		return FUtf8StringView(static_cast<const UTF8CHAR*>(StringValue.Data), StringValue.Length);
	}

	FStringView GetTcharString() const
	{
		if (Type != EAttributeType::String || !bTcharString)
		{
			checkNoEntry();
			return FStringView();
		}
		return FStringView(static_cast<const TCHAR*>(StringValue.Data), StringValue.Length);
	}

	/**
	 * Calls Visitor with the value as the type it holds, bool, int64, double, FUtf8StringView or FStringView, and
	 * returns what Visitor returns, which must be the same type for each. Reads the value without picking a getter.
	 */
	template <typename VisitorType>
	decltype(auto) Visit(VisitorType&& Visitor) const
	{
		switch (Type)
		{
		case EAttributeType::Bool:
			return Visitor(bValue);
		case EAttributeType::Int64:
			return Visitor(IntValue);
		case EAttributeType::Double:
			return Visitor(DoubleValue);
		case EAttributeType::String:
			if (bTcharString)
			{
				return Visitor(GetTcharString());
			}
			return Visitor(GetUtf8String());
		default:
			checkNoEntry();
			return Visitor(false);
		}
	}

private:
	struct FStringData
	{
		const void* Data;
		int32 Length;
	};

	EAttributeType Type;
	bool bTcharString = false;
	union
	{
		bool bValue;
		int64 IntValue;
		double DoubleValue;
		FStringData StringValue;
	};
};

namespace Private
{
	template <EAttributeType Type, typename ValueType>
	FAttributeValue MakeAttributeValue(ValueType&& Value)
	{
		if constexpr (Type == EAttributeType::Bool)
		{
			return FAttributeValue(static_cast<bool>(Value));
		}
		else if constexpr (Type == EAttributeType::Int64)
		{
			return FAttributeValue(static_cast<int64>(Value));
		}
		else if constexpr (Type == EAttributeType::Double)
		{
			return FAttributeValue(static_cast<double>(Value));
		}
		else if constexpr (std::is_convertible_v<ValueType, FStringView>)
		{
			return FAttributeValue(FStringView(Value));
		}
		else if constexpr (std::is_convertible_v<ValueType, FAnsiStringView>)
		{
			// Tested before UTF-8, which narrow text also converts to: it is passed on as UTF-8, correct only for ASCII.
			const FAnsiStringView Narrow(Value);
#if DO_ENSURE
			ensureMsgf(Algo::AllOf(Narrow, [](const ANSICHAR Char) { return static_cast<uint8>(Char) < 0x80; }),
				TEXT("Narrow attribute text must be ASCII; pass other text as UTF-8 or TCHAR."));
#endif
			return FAttributeValue(FUtf8StringView(reinterpret_cast<const UTF8CHAR*>(Narrow.GetData()), Narrow.Len()));
		}
		else
		{
			return FAttributeValue(FUtf8StringView(Value));
		}
	}

	struct FSpanAccess;
}

/**
 * Carries one write's key and value to the provider, which copies what it keeps. It views text without copying it,
 * so only the write path builds one, inside the write, and it can be neither copied nor moved: it ends with the write
 * and nothing keeps it longer. Providers read it through const references.
 */
class FSpanAttribute
{
public:
	FSpanAttribute(const FSpanAttribute&) = delete;
	FSpanAttribute(FSpanAttribute&&) = delete;
	FSpanAttribute& operator=(const FSpanAttribute&) = delete;
	FSpanAttribute& operator=(FSpanAttribute&&) = delete;

	const FAttributeKey& GetKey() const
	{
		return *Key;
	}

	/** A String value is valid only until the write returns, so a provider copies the text it keeps. */
	const FAttributeValue& GetValue() const
	{
		return Value;
	}

private:
	/** Builds each attribute inside the call that writes it, so a temporary string it views outlives it. */
	friend struct Private::FSpanAccess;

	/** A Bool, Int64 or Double value, held by value. */
	template <EAttributeType Type, typename ValueType>
		requires (Type != EAttributeType::String) && CAttributeValueOf<ValueType, Type>
	FSpanAttribute(const TAttributeKey<Type>& InKey, ValueType&& InValue)
		: Key(&InKey)
		, Value(Private::MakeAttributeValue<Type>(Forward<ValueType>(InValue)))
	{
	}

	/**
	 * A String value from text that owns its characters, such as an FString, viewed and not copied: the attribute
	 * must not outlive InValue, so a named attribute built from a temporary string is flagged where lifetimebound is
	 * checked.
	 */
	template <typename ValueType>
		requires CAttributeValueOf<const ValueType&, EAttributeType::String> && (!std::is_trivially_copyable_v<ValueType>)
	FSpanAttribute(const TAttributeKey<EAttributeType::String>& InKey, const ValueType& InValue UE_LIFETIMEBOUND)
		: Key(&InKey)
		, Value(Private::MakeAttributeValue<EAttributeType::String>(InValue))
	{
	}

	/**
	 * A String value from a pointer, array or view, viewed and not copied: the attribute must not outlive the text it
	 * points to. Not marked lifetimebound, which would bind the attribute to the pointer or view itself.
	 */
	template <typename ValueType>
		requires CAttributeValueOf<ValueType, EAttributeType::String> && std::is_trivially_copyable_v<std::remove_cv_t<std::remove_reference_t<ValueType>>>
	FSpanAttribute(const TAttributeKey<EAttributeType::String>& InKey, ValueType&& InValue)
		: Key(&InKey)
		, Value(Private::MakeAttributeValue<EAttributeType::String>(Forward<ValueType>(InValue)))
	{
	}

	const FAttributeKey* Key;
	FAttributeValue Value;
};

namespace Private
{
	template <typename KeyType>
	inline constexpr bool TIsAttributeKey_V = false;

	template <EAttributeType Type>
	inline constexpr bool TIsAttributeKey_V<TAttributeKey<Type>> = true;

	/** True when KeyType, already stripped of references and const, is an attribute key that takes ValueType. */
	template <typename KeyType, typename ValueType>
	inline constexpr bool TIsEventAttribute_V = false;

	template <EAttributeType Type, typename ValueType>
	inline constexpr bool TIsEventAttribute_V<TAttributeKey<Type>, ValueType> = CAttributeValueOf<ValueType, Type>;

	/** Reads an event's flat argument list as Key, Value pairs. */
	template <typename... ArgTypes>
	struct TEventAttributeArguments
	{
		static constexpr bool bPaired = true;
		static constexpr bool bKeysAreKeys = true;
		static constexpr bool bValuesMatchKeys = true;
	};

	template <typename KeyType>
	struct TEventAttributeArguments<KeyType>
	{
		static constexpr bool bPaired = false;
		static constexpr bool bKeysAreKeys = TIsAttributeKey_V<std::remove_cv_t<std::remove_reference_t<KeyType>>>;
		static constexpr bool bValuesMatchKeys = true;
	};

	template <typename KeyType, typename ValueType, typename... RestTypes>
	struct TEventAttributeArguments<KeyType, ValueType, RestTypes...>
	{
		using FKey = std::remove_cv_t<std::remove_reference_t<KeyType>>;
		using FRest = TEventAttributeArguments<RestTypes...>;

		static constexpr bool bPaired = FRest::bPaired;
		static constexpr bool bKeysAreKeys = TIsAttributeKey_V<FKey> && FRest::bKeysAreKeys;
		static constexpr bool bValuesMatchKeys = TIsEventAttribute_V<FKey, ValueType> && FRest::bValuesMatchKeys;
	};

	/**
	 * An event's attributes as UE_ONLINE_TRACE_ADD_EVENT takes them: Key, Value pairs, each value of its key's type.
	 * A value matches only a key, so bValuesMatchKeys implies bKeysAreKeys.
	 */
	template <typename... ArgTypes>
	concept CEventAttributeArguments = TEventAttributeArguments<ArgTypes...>::bPaired && TEventAttributeArguments<ArgTypes...>::bValuesMatchKeys;

	/** The rule an event's arguments break, if any: only the first, so one mistake raises one message. */
	template <typename... ArgTypes>
	struct TEventAttributeMistake
	{
		using FArguments = TEventAttributeArguments<ArgTypes...>;

		static constexpr bool bOddCount = !FArguments::bPaired;
		static constexpr bool bNotAKey = FArguments::bPaired && !FArguments::bKeysAreKeys;
		static constexpr bool bWrongType = FArguments::bPaired && FArguments::bKeysAreKeys && !FArguments::bValuesMatchKeys;
	};

	/** Says which rule an event's attributes break; UE_ONLINE_TRACE_ADD_EVENT asserts it, compiled in or out. */
	template <typename... ArgTypes>
	struct TCheckEventAttributeArguments
	{
		static_assert(!TEventAttributeMistake<ArgTypes...>::bOddCount,
			"UE_ONLINE_TRACE_ADD_EVENT takes Key, Value pairs: there is an odd number of arguments after the event name.");
		static_assert(!TEventAttributeMistake<ArgTypes...>::bNotAKey,
			"UE_ONLINE_TRACE_ADD_EVENT: each pair starts with a key declared by UE_ONLINE_TRACE_DECLARE_ATTRIBUTE.");
		static_assert(!TEventAttributeMistake<ArgTypes...>::bWrongType,
			"UE_ONLINE_TRACE_ADD_EVENT: a value does not match the type its key was declared with.");

		static constexpr bool bChecked = true;
	};

	/** Never called: names the check for an event's arguments, in an unevaluated operand. */
	template <typename... ArgTypes>
	TCheckEventAttributeArguments<ArgTypes...> CheckEventAttributeArguments(ArgTypes&&... Args);
}

} // UE::Online::Trace

/** Refuses error.type, in any case, which carries the code UE_ONLINE_TRACE_SET_ERROR sets. */
#define UE_ONLINE_TRACE_PRIVATE_CHECK_KEY_NAME(Name) \
	static_assert(!::UE::Online::Trace::Private::IsReservedAttributeKeyName(Name, sizeof(Name) - 1), \
		"No attribute key may be named error.type, in any case: UE_ONLINE_TRACE_SET_ERROR sets it.")

/**
 * Declares a typed, classified attribute key in a header, inside a namespace.
 * Type is Bool, Int64 or Double, and String does not compile: declare a String key with
 * UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE. Name is a plain string literal; Sensitivity is None, Pii or Sensitive, and
 * Unclassified does not compile.
 */
#define UE_ONLINE_TRACE_DECLARE_ATTRIBUTE(Key, Type, Name, Sensitivity) \
	static_assert(::UE::Online::Trace::EAttributeType::Type != ::UE::Online::Trace::EAttributeType::String, \
		"A String key is declared with UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(Key, Name, Sensitivity, Shape, MaxBytes), which gives its shape and byte cap."); \
	UE_ONLINE_TRACE_PRIVATE_CHECK_KEY_NAME(Name); \
	inline constexpr ::UE::Online::Trace::TAttributeKey<::UE::Online::Trace::EAttributeType::Type> Key(Name, ::UE::Online::Trace::EAttributeSensitivity::Sensitivity)

/**
 * Declares a classified String attribute key in a header, inside a namespace, checked at compile time. MaxBytes, 1 to
 * 4096, caps a value's UTF-8 bytes; a FreeText key is dropped on every sink unless a schema keeps it.
 */
#define UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(Key, Name, Sensitivity, Shape, MaxBytes) \
	UE_ONLINE_TRACE_PRIVATE_CHECK_KEY_NAME(Name); \
	inline constexpr ::UE::Online::Trace::TAttributeKey<::UE::Online::Trace::EAttributeType::String> Key(Name, \
		::UE::Online::Trace::EAttributeSensitivity::Sensitivity, ::UE::Online::Trace::EAttributeShape::Shape, MaxBytes)
