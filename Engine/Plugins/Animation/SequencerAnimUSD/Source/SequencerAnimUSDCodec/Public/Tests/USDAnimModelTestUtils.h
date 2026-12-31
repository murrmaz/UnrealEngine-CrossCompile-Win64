// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_DEV_AUTOMATION_TESTS

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "Curves/RichCurve.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/AutomationTest.h"
#include "UObject/Class.h"
#include "USDAnimTypes.h"
#include "USDAnimValidator.h"

/** Model helpers for the SequencerAnimUSDCodec and SequencerAnimUSDEditor tests. */
namespace UE::SequencerAnimUSD::Tests
{
	/** One curve key, in the units of FUSDAnimChannel. */
	struct FTestKey
	{
		int32 Time = 0;
		double Value = 0.0;
		ERichCurveInterpMode InterpMode = RCIM_Cubic;
		ERichCurveTangentMode TangentMode = RCTM_User;
		float ArriveTangent = 0.0f;
		float LeaveTangent = 0.0f;
		ERichCurveTangentWeightMode WeightMode = RCTWM_WeightedNone;
		float ArriveWeight = 0.0f;
		float LeaveWeight = 0.0f;
	};

	inline FUSDAnimChannel MakeCurveChannel(const FString& Name, EUSDAnimChannelType Type, const TArray<FTestKey>& Keys)
	{
		FUSDAnimChannel Channel;
		Channel.Name = Name;
		Channel.Type = Type;
		for (const FTestKey& Key : Keys)
		{
			Channel.Times.Add(Key.Time);
			Channel.Values.Add(Key.Value);
			Channel.InterpModes.Add(static_cast<uint8>(Key.InterpMode));
			Channel.TangentModes.Add(static_cast<uint8>(Key.TangentMode));
			Channel.TangentWeightModes.Add(static_cast<uint8>(Key.WeightMode));
			Channel.ArriveTangents.Add(Key.ArriveTangent);
			Channel.LeaveTangents.Add(Key.LeaveTangent);
			Channel.ArriveTangentWeights.Add(Key.ArriveWeight);
			Channel.LeaveTangentWeights.Add(Key.LeaveWeight);
		}
		return Channel;
	}

	inline FUSDAnimChannel MakeDiscreteChannel(const FString& Name, EUSDAnimChannelType Type, const TArray<int32>& Times, const TArray<double>& Values)
	{
		FUSDAnimChannel Channel;
		Channel.Name = Name;
		Channel.Type = Type;
		Channel.Times = Times;
		Channel.Values = Values;
		return Channel;
	}

	/** Compares every property of two structs; on a difference, reports where their exported text first differs. */
	template<typename StructType>
	bool TestStructsEqual(FAutomationTestBase& Test, const TCHAR* What, const StructType& Expected, const StructType& Actual)
	{
		const UScriptStruct* Struct = StructType::StaticStruct();
		if (Struct->CompareScriptStruct(&Expected, &Actual, PPF_None))
		{
			return true;
		}

		FString ExpectedText;
		FString ActualText;
		Struct->ExportText(ExpectedText, &Expected, nullptr, nullptr, PPF_None, nullptr);
		Struct->ExportText(ActualText, &Actual, nullptr, nullptr, PPF_None, nullptr);
		int32 Index = 0;
		const int32 CommonLength = FMath::Min(ExpectedText.Len(), ActualText.Len());
		while (Index < CommonLength && ExpectedText[Index] == ActualText[Index])
		{
			++Index;
		}
		const int32 Start = FMath::Max(0, Index - 160);
		Test.AddError(FString::Printf(TEXT("%s differ at character %d.\n  Expected: ...%s\n  Actual:   ...%s"),
			What, Index, *ExpectedText.Mid(Start, 320), *ActualText.Mid(Start, 320)));
		return false;
	}

	/** Reports every error and warning of an operation as a test error. */
	inline void TestNoMessages(FAutomationTestBase& Test, const TCHAR* What, const FUSDAnimMessages& Messages)
	{
		for (const FString& Error : Messages.Errors)
		{
			Test.AddError(FString::Printf(TEXT("%s: error: %s"), What, *Error));
		}
		for (const FString& Warning : Messages.Warnings)
		{
			Test.AddError(FString::Printf(TEXT("%s: warning: %s"), What, *Warning));
		}
	}

	/** Validates a file and reports each finding as a test error. */
	inline void TestValidates(FAutomationTestBase& Test, const TCHAR* What, const FString& FilePath)
	{
		FUSDAnimMessages Messages;
		Test.TestTrue(FString::Printf(TEXT("%s: the file opens"), What), ValidateFile(FilePath, Messages));
		TestNoMessages(Test, What, Messages);
	}
}

#endif // WITH_DEV_AUTOMATION_TESTS
