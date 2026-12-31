// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_DEV_AUTOMATION_TESTS

#include "Blueprint/BlueprintExceptionInfo.h"
#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "Delegates/IDelegateInstance.h"
#include "Engine/World.h"
#include "Kismet/KismetSystemLibrary.h"
#include "Templates/Function.h"
#include "Tests/USDAnimModelTestUtils.h"
#include "UObject/Class.h"
#include "UObject/Package.h"
#include "UObject/Script.h"
#include "UObject/Stack.h"

namespace UE::SequencerAnimUSD::Tests
{
	/** Collects the script errors raised while alive: pushes a script frame so raised errors report, and claims the exception broadcast. */
	struct FScriptErrorCapture
	{
		FScriptErrorCapture()
			: Frame(GetMutableDefault<UKismetSystemLibrary>(),
				UKismetSystemLibrary::StaticClass()->FindFunctionByName(GET_FUNCTION_NAME_CHECKED(UKismetSystemLibrary, RaiseScriptError)), nullptr)
		{
			Handle = FBlueprintCoreDelegates::OnScriptException.AddLambda(
				[this](const UObject*, const FFrame&, const FBlueprintExceptionInfo& Info)
				{
					Errors.Add(Info.GetDescription().ToString());
				});
		}

		~FScriptErrorCapture()
		{
			FBlueprintCoreDelegates::OnScriptException.Remove(Handle);
		}

		FScriptErrorCapture(const FScriptErrorCapture&) = delete;
		FScriptErrorCapture& operator=(const FScriptErrorCapture&) = delete;

		TArray<FString> Errors;
		FScopedClaimScriptException Claim;
		FFrame Frame;
		FDelegateHandle Handle;
	};

	/** Runs Func inside a script frame and returns each script error it raised, in order. */
	inline TArray<FString> CaptureScriptErrors(TFunctionRef<void()> Func)
	{
		FScriptErrorCapture Capture;
		Func();
		return MoveTemp(Capture.Errors);
	}

	/** Puts the editor world's package back to its dirty state after a test spawns actors in it. */
	struct FEditorWorldDirtyGuard
	{
		explicit FEditorWorldDirtyGuard(const UWorld* World)
			: Package(World ? World->GetOutermost() : nullptr)
			, bWasDirty(Package && Package->IsDirty())
		{
		}

		~FEditorWorldDirtyGuard()
		{
			if (Package)
			{
				Package->SetDirtyFlag(bWasDirty);
			}
		}

		UPackage* Package = nullptr;
		bool bWasDirty = false;
	};
}

#endif // WITH_DEV_AUTOMATION_TESTS
