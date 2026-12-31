// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "USDAnimSchema.h"

#include "HAL/IConsoleManager.h"
#include "Misc/CString.h"
#include "USDMemory.h"

#include <atomic>

#if USE_USD_SDK
#include "USDIncludesStart.h"
#include "pxr/base/tf/token.h"
#include "pxr/usd/usd/primDefinition.h"
#include "pxr/usd/usd/schemaRegistry.h"
#include "USDIncludesEnd.h"
#endif // USE_USD_SDK

namespace UE::SequencerAnimUSD::Schema
{
	namespace Private
	{
		static TAutoConsoleVariable<bool> CVarParallelIO(
			TEXT("SequencerAnimUSD.ParallelIO"),
			true,
			TEXT("When false, SequencerAnimUSD builds splines and reads files on one thread, for timing and debugging."));

		static_assert(RCCE_Cycle == 0 && RCCE_CycleWithOffset == 1 && RCCE_Oscillate == 2 && RCCE_Linear == 3 && RCCE_Constant == 4 && RCCE_None == 5);
		constexpr const char* ExtrapolationNames[] = { "Cycle", "CycleWithOffset", "Oscillate", "Linear", "Constant", "None" };

		/** Returns nullptr for a value outside the table. */
		template<int32 NumNames>
		const char* ToName(int32 Value, const char* const (&Names)[NumNames])
		{
			return Value >= 0 && Value < NumNames ? Names[Value] : nullptr;
		}

		template<typename EnumType, int32 NumNames>
		bool FromName(const char* ValueName, const char* const (&Names)[NumNames], EnumType& OutValue)
		{
			if (ValueName)
			{
				for (int32 Index = 0; Index < NumNames; ++Index)
				{
					if (FCStringAnsi::Strcmp(ValueName, Names[Index]) == 0)
					{
						OutValue = static_cast<EnumType>(Index);
						return true;
					}
				}
			}
			return false;
		}
	}

	const char* ExtrapolationToName(ERichCurveExtrapolation Extrapolation)
	{
		return Private::ToName(static_cast<int32>(Extrapolation), Private::ExtrapolationNames);
	}

	bool NameToExtrapolation(const char* ValueName, ERichCurveExtrapolation& OutExtrapolation)
	{
		return Private::FromName(ValueName, Private::ExtrapolationNames, OutExtrapolation);
	}

	bool AreSchemasRegistered(FString& OutError)
	{
#if USE_USD_SDK
		static std::atomic<bool> bRegistered = false;
		if (bRegistered)
		{
			return true;
		}

		FScopedUsdAllocs UsdAllocs;
		if (pxr::UsdSchemaRegistry::GetInstance().FindAppliedAPIPrimDefinition(pxr::TfToken(SequenceAPI)))
		{
			bRegistered = true;
			return true;
		}

		OutError = TEXT("USD doesn't know the sequencerAnim schemas: the USD schema registry was created before the SequencerAnimUSD plugin registered them at startup.");
		return false;
#else
		OutError = TEXT("USD isn't available on this platform.");
		return false;
#endif // USE_USD_SDK
	}

	bool IsParallelIOEnabled()
	{
		return Private::CVarParallelIO.GetValueOnAnyThread();
	}
}
