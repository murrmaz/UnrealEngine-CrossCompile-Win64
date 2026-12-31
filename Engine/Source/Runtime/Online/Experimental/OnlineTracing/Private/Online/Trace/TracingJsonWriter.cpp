// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Online/Trace/TracingJsonWriter.h"

#include "Math/UnrealMathUtility.h"
#include "Misc/CString.h"
#include "String/BytesToHex.h"

namespace UE::Online::Trace
{

namespace
{
	constexpr uint32 ReplacementCharacter = 0xFFFD;

	/** Printable ASCII but the quote, the backslash and '='. */
	bool IsPlain(const uint8 Byte)
	{
		return Byte >= 0x20 && Byte < 0x7F && Byte != '"' && Byte != '\\' && Byte != '=';
	}
	constexpr ANSICHAR HexDigits[] = "0123456789abcdef";
}

void FTracingJsonWriter::Raw(const FAnsiStringView Text)
{
	// One copy per run, not one store per character, which the buffer's char type would make reload the length.
	const int32 Num = Text.Len();
	const int32 Room = FMath::Clamp(Capacity - Length, 0, Num);
	if (Room > 0)
	{
		FMemory::Memcpy(Buffer + Length, Text.GetData(), Room);
	}
	Length += Num;
}

void FTracingJsonWriter::PutEscapedUnit(const uint32 Unit)
{
	Put('\\');
	Put('u');
	Put(HexDigits[(Unit >> 12) & 0xF]);
	Put(HexDigits[(Unit >> 8) & 0xF]);
	Put(HexDigits[(Unit >> 4) & 0xF]);
	Put(HexDigits[Unit & 0xF]);
}

void FTracingJsonWriter::PutCodePoint(const uint32 CodePoint)
{
	switch (CodePoint)
	{
	case '"':
		Raw(ANSITEXTVIEW("\\\""));
		return;
	case '\\':
		Raw(ANSITEXTVIEW("\\\\"));
		return;
	case '\n':
		Raw(ANSITEXTVIEW("\\n"));
		return;
	case '\r':
		Raw(ANSITEXTVIEW("\\r"));
		return;
	case '\t':
		Raw(ANSITEXTVIEW("\\t"));
		return;
	case '=':
		// So a value cannot put a key=value field, such as trace_id=, on its log line.
		PutEscapedUnit(CodePoint);
		return;
	default:
		break;
	}
	if (CodePoint >= 0x20 && CodePoint < 0x7F)
	{
		Put(static_cast<ANSICHAR>(CodePoint));
	}
	else if (CodePoint < 0x10000)
	{
		PutEscapedUnit(CodePoint);
	}
	else
	{
		// Past the basic plane, as a surrogate pair.
		const uint32 Offset = CodePoint - 0x10000;
		PutEscapedUnit(0xD800 + (Offset >> 10));
		PutEscapedUnit(0xDC00 + (Offset & 0x3FF));
	}
}

void FTracingJsonWriter::String(const FUtf8StringView Text)
{
	Put('"');
	const uint8* const Bytes = reinterpret_cast<const uint8*>(Text.GetData());
	const int32 Num = Text.Len();
	int32 Index = 0;
	while (Index < Num)
	{
		int32 RunEnd = Index;
		while (RunEnd < Num && IsPlain(Bytes[RunEnd]))
		{
			++RunEnd;
		}
		if (RunEnd > Index)
		{
			Raw(FAnsiStringView(reinterpret_cast<const ANSICHAR*>(Bytes + Index), RunEnd - Index));
			Index = RunEnd;
			continue;
		}
		const uint8 Lead = Bytes[Index];
		if (Lead < 0x80)
		{
			PutCodePoint(Lead);
			++Index;
			continue;
		}
		// Its smallest code point, so an overlong form is refused.
		const int32 Size = (Lead & 0xE0) == 0xC0 ? 2 : (Lead & 0xF0) == 0xE0 ? 3 : (Lead & 0xF8) == 0xF0 ? 4 : 0;
		uint32 CodePoint = Size == 2 ? (Lead & 0x1Fu) : Size == 3 ? (Lead & 0x0Fu) : (Lead & 0x07u);
		bool bValid = Size != 0 && Index + Size <= Num;
		for (int32 Next = 1; bValid && Next < Size; ++Next)
		{
			const uint8 Continuation = Bytes[Index + Next];
			bValid = (Continuation & 0xC0) == 0x80;
			CodePoint = (CodePoint << 6) | (Continuation & 0x3Fu);
		}
		const uint32 Smallest = Size == 2 ? 0x80 : Size == 3 ? 0x800 : 0x10000;
		bValid = bValid && CodePoint >= Smallest && CodePoint <= 0x10FFFF && (CodePoint < 0xD800 || CodePoint > 0xDFFF);
		PutCodePoint(bValid ? CodePoint : ReplacementCharacter);
		Index += bValid ? Size : 1;
	}
	Put('"');
}

void FTracingJsonWriter::String(const FAnsiStringView Text)
{
	Put('"');
	const int32 Num = Text.Len();
	int32 Index = 0;
	while (Index < Num)
	{
		int32 RunEnd = Index;
		while (RunEnd < Num && IsPlain(static_cast<uint8>(Text[RunEnd])))
		{
			++RunEnd;
		}
		if (RunEnd > Index)
		{
			Raw(Text.Mid(Index, RunEnd - Index));
			Index = RunEnd;
			continue;
		}
		const uint32 Unit = static_cast<uint8>(Text[Index]);
		PutCodePoint(Unit < 0x80 ? Unit : ReplacementCharacter);
		++Index;
	}
	Put('"');
}

#if !PLATFORM_TCHAR_IS_UTF8CHAR
void FTracingJsonWriter::String(const FStringView Text)
{
	Put('"');
	const int32 Num = Text.Len();
	for (int32 Index = 0; Index < Num; ++Index)
	{
		const uint32 Unit = static_cast<uint32>(Text[Index]);
		if constexpr (sizeof(TCHAR) == 2)
		{
			if (Unit >= 0xD800 && Unit <= 0xDBFF && Index + 1 < Num)
			{
				const uint32 Low = static_cast<uint32>(Text[Index + 1]);
				if (Low >= 0xDC00 && Low <= 0xDFFF)
				{
					PutCodePoint(0x10000 + ((Unit - 0xD800) << 10) + (Low - 0xDC00));
					++Index;
					continue;
				}
			}
		}
		const bool bValid = Unit <= 0x10FFFF && (Unit < 0xD800 || Unit > 0xDFFF);
		PutCodePoint(bValid ? Unit : ReplacementCharacter);
	}
	Put('"');
}
#endif

void FTracingJsonWriter::Hex(const TConstArrayView<uint8> Bytes)
{
	// Ids are 16 bytes at most; longer input is written in pieces.
	constexpr int32 MaxBytesPerPiece = 16;
	ANSICHAR Text[2 * MaxBytesPerPiece];
	Put('"');
	for (int32 First = 0; First < Bytes.Num(); First += MaxBytesPerPiece)
	{
		const int32 Num = FMath::Min(MaxBytesPerPiece, Bytes.Num() - First);
		UE::String::BytesToHexLower(Bytes.Mid(First, Num), Text);
		Raw(FAnsiStringView(Text, 2 * Num));
	}
	Put('"');
}

void FTracingJsonWriter::Number(const int64 Value)
{
	ANSICHAR Digits[24];
	int32 Num = 0;
	// As unsigned, so the most negative value has a magnitude too.
	uint64 Magnitude = Value < 0 ? static_cast<uint64>(0) - static_cast<uint64>(Value) : static_cast<uint64>(Value);
	do
	{
		Digits[Num++] = static_cast<ANSICHAR>('0' + Magnitude % 10);
		Magnitude /= 10;
	}
	while (Magnitude != 0);
	ANSICHAR Text[24];
	int32 Len = 0;
	if (Value < 0)
	{
		Text[Len++] = '-';
	}
	while (Num > 0)
	{
		Text[Len++] = Digits[--Num];
	}
	Raw(FAnsiStringView(Text, Len));
}

void FTracingJsonWriter::QuotedInt64(const int64 Value)
{
	Put('"');
	Number(Value);
	Put('"');
}

void FTracingJsonWriter::Double(const double Value)
{
	if (FMath::IsNaN(Value))
	{
		Raw(ANSITEXTVIEW("\"NaN\""));
		return;
	}
	if (!FMath::IsFinite(Value))
	{
		Raw(Value > 0 ? ANSITEXTVIEW("\"Infinity\"") : ANSITEXTVIEW("\"-Infinity\""));
		return;
	}
	// Seventeen significant digits read back as the same double.
	ANSICHAR Text[MaxNumberChars];
	Raw(FAnsiStringView(Text, FormatFiniteNumber(Text, Value, 17)));
}

int32 FTracingJsonWriter::FormatFiniteNumber(ANSICHAR (&OutText)[MaxNumberChars], const double Value, const int32 Precision)
{
	check(Precision >= 1 && Precision <= 17);
	// Seventeen significant digits fit MaxNumberChars with room to spare, so nothing is cut.
	const int32 Num = FMath::Clamp(FCStringAnsi::Snprintf(OutText, MaxNumberChars, "%.*g", Precision, Value), 0, MaxNumberChars - 1);
	checkSlow(Num > 0 && Num < MaxNumberChars - 1);
	// The C library formats with the process's numeric locale, whose decimal separator may not be '.'.
	return NormalizeFormattedNumber(OutText, Num);
}

int32 FTracingJsonWriter::NormalizeFormattedNumber(ANSICHAR* const InOutText, const int32 Num)
{
	const auto IsDigit = [](const ANSICHAR Char)
	{
		return Char >= '0' && Char <= '9';
	};
	// The exponent, if any, ends the text: 'e' or 'E', a sign, then digits.
	int32 MantissaEnd = Num;
	int32 ExponentDigits = Num;
	while (ExponentDigits > 0 && IsDigit(InOutText[ExponentDigits - 1]))
	{
		--ExponentDigits;
	}
	if (ExponentDigits < Num && ExponentDigits >= 2 && (InOutText[ExponentDigits - 1] == '+' || InOutText[ExponentDigits - 1] == '-')
		&& (InOutText[ExponentDigits - 2] == 'e' || InOutText[ExponentDigits - 2] == 'E'))
	{
		MantissaEnd = ExponentDigits - 2;
	}
	// Rewritten in place: what is written never passes what is read.
	int32 Out = 0;
	int32 Index = 0;
	if (Index < MantissaEnd && InOutText[Index] == '-')
	{
		InOutText[Out++] = InOutText[Index++];
	}
	while (Index < MantissaEnd && IsDigit(InOutText[Index]))
	{
		InOutText[Out++] = InOutText[Index++];
	}
	// Every byte up to the fraction's first digit is the separator, of any length and value.
	while (Index < MantissaEnd && !IsDigit(InOutText[Index]))
	{
		++Index;
	}
	if (Index < MantissaEnd)
	{
		InOutText[Out++] = '.';
		while (Index < MantissaEnd && IsDigit(InOutText[Index]))
		{
			InOutText[Out++] = InOutText[Index++];
		}
	}
	for (Index = MantissaEnd; Index < Num; ++Index)
	{
		InOutText[Out++] = InOutText[Index];
	}
	return Out;
}

} // UE::Online::Trace
