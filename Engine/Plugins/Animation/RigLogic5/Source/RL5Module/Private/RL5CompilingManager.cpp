// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RL5CompilingManager.h"

#if WITH_EDITOR

#include "DNA3Asset.h"
#include "HAL/PlatformTime.h"
#include "Misc/App.h"
#include "Misc/AssertionMacros.h"
#include "RL5Residency.h"
#include "RL5SharedRig.h"

namespace UE::RL5Module::Private
{
	FRigCompilingManager::FRigCompilingManager()
		: Notification(GetAssetNameFormat())
	{
	}

	FName FRigCompilingManager::GetAssetTypeName() const
	{
		return TEXT("RigLogic5-Rig");
	}

	FTextFormat FRigCompilingManager::GetAssetNameFormat() const
	{
		return NSLOCTEXT("RL5SharedRigs", "RigNameFormat", "{0}|plural(one=RigLogic 5 Rig,other=RigLogic 5 Rigs)");
	}

	TArrayView<FName> FRigCompilingManager::GetDependentTypeNames() const
	{
		return TArrayView<FName>();
	}

	int32 FRigCompilingManager::GetNumRemainingAssets() const
	{
		return IsInGameThread() ? CountFirstUsesInFlight() : NumRemainingAssets.load(std::memory_order_relaxed);
	}

	void FRigCompilingManager::FinishAllCompilation()
	{
		check(IsInGameThread());
		if (Rigs != nullptr)
		{
			const double NowSeconds = FApp::GetCurrentTime();
			const double WallSeconds = FPlatformTime::Seconds();
			const TOptional<FRL5FrameEnd> FrameEnd = Rigs->MakeFrameEnd();
			TArray<TSharedRef<FRL5Residency>> Residencies;
			Rigs->Residencies.GenerateValueArray(Residencies);
			for (const TSharedRef<FRL5Residency>& Each : Residencies)
			{
				Each->Finish(NowSeconds, WallSeconds, FrameEnd.GetPtrOrNull());
			}
		}
		RecordNumRemainingAssets();
		Notification.Update(NumRemainingAssets.load(std::memory_order_relaxed));
	}

	void FRigCompilingManager::Shutdown()
	{
		check(IsInGameThread());
		if (Rigs == nullptr)
		{
			return;
		}
		TArray<TSharedRef<FRL5Residency>> Residencies;
		Rigs->Residencies.GenerateValueArray(Residencies);
		Residencies.Append(Rigs->PendingRelease);
		for (const TSharedRef<FRL5Residency>& Each : Residencies)
		{
			Each->WaitForTask();
		}
	}

	void FRigCompilingManager::SetRigs(URL5SharedRigs* InRigs)
	{
		check(IsInGameThread());
		Rigs = InRigs;
		RecordNumRemainingAssets();
	}

	void FRigCompilingManager::RecordNumRemainingAssets()
	{
		NumRemainingAssets.store(CountFirstUsesInFlight(), std::memory_order_relaxed);
	}

	void FRigCompilingManager::ProcessAsyncTasks(bool bLimitExecutionTime)
	{
		check(IsInGameThread());
		if (Rigs != nullptr)
		{
			const double WallSeconds = FPlatformTime::Seconds();
			for (const TPair<TObjectKey<const UDNA3Asset>, TSharedRef<FRL5Residency>>& Each : Rigs->Residencies)
			{
				Each.Value->TakeCompletedTask(WallSeconds, nullptr, nullptr);
			}
		}
		RecordNumRemainingAssets();
		Notification.Update(NumRemainingAssets.load(std::memory_order_relaxed));
	}

	int32 FRigCompilingManager::CountFirstUsesInFlight() const
	{
		check(IsInGameThread());
		if (Rigs == nullptr)
		{
			return 0;
		}
		int32 NumTasks = 0;
		for (const TPair<TObjectKey<const UDNA3Asset>, TSharedRef<FRL5Residency>>& Each : Rigs->Residencies)
		{
			NumTasks += Each.Value->HasFirstUseInFlight() ? 1 : 0;
		}
		return NumTasks;
	}
}

#endif
