// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#include "QueryEngine/QueryArguments.h"

#include "HAL/UnrealMemory.h"
#include "Templates/AlignmentTemplates.h"
#include "uLang/Common/Text/UTF8StringView.h"

// The base identity before the arguments leaves them aligned as they are in the record of the query, which has the arguments only
static_assert(sizeof(FQueryHash::ByteArray) % GMaxPackedAlignment == 0);

FQueryRequestBytes::FQueryRequestBytes(uint64 InSize)
	: Size(InSize)
{
	Data = Size <= sizeof(Inline) ? Inline : static_cast<uint8*>(FMemory::Malloc(Size, GMaxPackedAlignment));
}

FQueryRequestBytes::~FQueryRequestBytes()
{
	if (Data != Inline)
	{
		FMemory::Free(Data);
	}
}

uint64 GetSizedArgumentEnd(uint64 Offset, uint64 Size)
{
	return Offset + sizeof(uint64) + Size;
}

uint64 WriteSizedArgument(uint8* Bytes, uint64 Offset, const void* Data, uint64 Size)
{
	FMemory::Memcpy(Bytes + Offset, &Size, sizeof(uint64));
	FMemory::Memcpy(Bytes + Offset + sizeof(uint64), Data, Size);
	return GetSizedArgumentEnd(Offset, Size);
}

// Where the packed bytes of an argument that starts at Offset are
static uint64 GetPackedArgumentData(uint64 Offset)
{
	return Align(Offset + sizeof(uint64), static_cast<uint64>(GMaxPackedAlignment));
}

uint64 GetPackedArgumentEnd(uint64 Offset, uint64 PackedSize)
{
	return GetPackedArgumentData(Offset) + PackedSize;
}

uint64 WritePackedArgument(uint8* Bytes, uint64 Offset, const FDataPacker& Packer)
{
	const uint64 PackedSize = Packer.GetPackedSize();
	const uint64 DataOffset = GetPackedArgumentData(Offset);
	const uint64 SizeOffset = DataOffset - sizeof(uint64);

	FMemory::Memzero(Bytes + Offset, SizeOffset - Offset);
	FMemory::Memcpy(Bytes + SizeOffset, &PackedSize, sizeof(uint64));
	Packer.Write(Bytes + DataOffset);
	return DataOffset + PackedSize;
}

FQueryArgumentReader::FQueryArgumentReader(FMemoryView InBytes)
	: NumBytes(InBytes.GetSize())
	, Remaining(InBytes)
{
}

void FQueryArgumentReader::Read(void* OutData, uint64 Size)
{
	check(Remaining.GetSize() >= Size);
	FMemory::Memcpy(OutData, Remaining.GetData(), Size);
	Remaining += Size;
}

FMemoryView FQueryArgumentReader::ReadSized()
{
	uint64 Size = 0;
	Read(&Size, sizeof(Size));
	check(Remaining.GetSize() >= Size);

	const FMemoryView Sized = Remaining.Left(Size);
	Remaining += Size;
	return Sized;
}

FMemoryView FQueryArgumentReader::ReadPacked()
{
	const uint64 Offset = NumBytes - Remaining.GetSize();
	const uint64 SizeOffset = GetPackedArgumentData(Offset) - sizeof(uint64);
	check(Remaining.GetSize() >= SizeOffset - Offset);
	Remaining += SizeOffset - Offset;
	return ReadSized();
}

void TQueryArgumentPacker<uLang::CUTF8String>::Unpack(FQueryArgumentReader& Reader, uLang::CUTF8String& OutValue)
{
	const FMemoryView Text = Reader.ReadSized();
	OutValue = uLang::CUTF8String(uLang::CUTF8StringView(static_cast<const char*>(Text.GetData()), static_cast<size_t>(Text.GetSize())));
}
