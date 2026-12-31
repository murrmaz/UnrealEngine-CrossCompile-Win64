// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/ArrayView.h"
#include "Containers/StringView.h"
#include "CoreTypes.h"

namespace UE::Online::Trace
{

/**
 * Writes ASCII-only JSON into a fixed buffer and never past it: what does not fit is counted, so the caller can cut
 * and write again. Invalid UTF-8 or a lone surrogate becomes U+FFFD, and '=' in a string is escaped. Allocates nothing.
 */
class FTracingJsonWriter
{
public:
	/** With a null Buffer it only measures. */
	FTracingJsonWriter(ANSICHAR* InBuffer, int32 InCapacity)
		: Buffer(InBuffer)
		, Capacity(InBuffer ? InCapacity : 0)
	{
	}

	/** Must already be ASCII JSON. */
	void Raw(FAnsiStringView Text);

	void String(FUtf8StringView Text);
	void String(FAnsiStringView Text);
#if !PLATFORM_TCHAR_IS_UTF8CHAR
	// With UTF-8 TCHARs this is the UTF-8 overload.
	void String(FStringView Text);
#endif

	/** Lowercase hex. */
	void Hex(TConstArrayView<uint8> Bytes);

	/** Quoted decimal, as OTLP's JSON writes one. */
	void QuotedInt64(int64 Value);

	void Number(int64 Value);

	/** Non-finite values as the quoted "NaN", "Infinity" or "-Infinity" of proto3's JSON. */
	void Double(double Value);

	/** At up to seventeen significant digits. */
	static constexpr int32 MaxNumberChars = 40;

	/**
	 * As %.<Precision>g in the "C" locale, whatever the process's locale, unless its decimal separator holds an ASCII
	 * digit. Precision is 1 to 17 (checked).
	 */
	static int32 FormatFiniteNumber(ANSICHAR (&OutText)[MaxNumberChars], double Value, int32 Precision);

	/**
	 * Rewrites a %g number's decimal separator to '.', in place; the new length. A separator holding an ASCII digit, or
	 * ending in 'e' or 'E' and a sign, cannot be told apart.
	 */
	static int32 NormalizeFormattedNumber(ANSICHAR* InOutText, int32 Num);

	/** Bytes the output needs, including any past the capacity. */
	int32 Len() const
	{
		return Length;
	}

	/** Len() is then past the capacity, and the buffer holds a prefix. */
	bool HasOverflowed() const
	{
		return Buffer == nullptr ? false : Length > Capacity;
	}

private:
	void Put(ANSICHAR Char)
	{
		if (Length < Capacity)
		{
			Buffer[Length] = Char;
		}
		++Length;
	}

	/** Escaped as a string's content. */
	void PutCodePoint(uint32 CodePoint);

	void PutEscapedUnit(uint32 Unit);

	ANSICHAR* Buffer;
	int32 Capacity;
	int32 Length = 0;
};

} // UE::Online::Trace
