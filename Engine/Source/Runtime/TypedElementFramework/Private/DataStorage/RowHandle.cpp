// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "DataStorage/RowHandle.h"

#include "Containers/UnrealString.h"
#include "DataStorage/RowSort.h"
#include "HAL/IConsoleManager.h"
#include "Misc/CString.h"

static TAutoConsoleVariable<int32> CVarRowSortRadixThreshold(
	TEXT("TEDS.Feature.RowSort.RadixSortThreshold"), 256,
	TEXT("Minimum number of items before sorting by row uses a radix sort. Below this threshold a stable comparison sort is used "
		"instead, which avoids the radix sort's fixed setup cost."));

bool FTedsRowHandle::ExportTextItem(
	FString& ValueStr, const FTedsRowHandle& DefaultValue, UObject* Parent, int32 PortFlags, UObject* ExportRootScope) const
{
	ValueStr += LexToString(RowHandle);
	return true;
}

bool FTedsRowHandle::ImportTextItem(const TCHAR*& Buffer, int32 PortFlags, UObject* Parent, FOutputDevice* ErrorText)
{
	const TCHAR* End = Buffer;
	while (FChar::IsDigit(*End))
	{
		++End;
	}
	const bool bImported = End != Buffer;
	if (bImported)
	{
		RowHandle = FCString::Strtoui64(Buffer, nullptr, 10);
		Buffer = End;
	}
	return bImported;
}

namespace UE::Editor::DataStorage
{
	int32 GetRowSortRadixThreshold()
	{
		return CVarRowSortRadixThreshold.GetValueOnAnyThread();
	}
} // namespace UE::Editor::DataStorage
