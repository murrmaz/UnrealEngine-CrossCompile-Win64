// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "AutoRTFM.h"
#include "Modules/ModuleInterface.h"
#include "Stats/Stats.h"
#include "Tasks/Pipe.h"
#include "Templates/PimplPtr.h"
#include "Templates/UniquePtr.h"

RL5MODULE_API DECLARE_LOG_CATEGORY_EXTERN(LogRL5, Log, All);

// Shown by the console command "stat RigLogic5".
DECLARE_STATS_GROUP(TEXT("RigLogic5"), STATGROUP_RigLogic5, STATCAT_Advanced);

class IConsoleObject;
class IDNA3ImageExtension;

namespace UE::RL5Module::Private
{
	class FRigCompilingManager;

	// Whether the caller runs closed, inside a transaction of the engine's transactional memory (AutoRTFM), where a
	// hand-off to another thread or to the frame end - a queue's push, a task's launch, an atomic read-modify-write - ends
	// the process: there the work MakeHandOff makes, the caller's own call made again holding what it reads by value or by
	// an owning reference, runs at the outermost transaction's commit, and on no abort, which rolls back what the caller
	// wrote; the caller returns. IsClosed() is false where AutoRTFM is not compiled in and a constant in each variant
	// AutoRTFM compiles of a function: outside a transaction this is false and no code, MakeHandOff never called.
	template <typename FMakeHandOff>
	UE_FORCEINLINE_HINT bool DeferredToCommit(FMakeHandOff&& MakeHandOff)
	{
		if (AutoRTFM::IsClosed())
		{
			AutoRTFM::OnCommit(MakeHandOff());
			return true;
		}
		return false;
	}
}

class FRL5Module : public IModuleInterface
{
public:
	FRL5Module();
	virtual ~FRL5Module();
	// Registers the image extension, the rigs' compiling manager (the editor's) and the console command
	// a.RigLogic5.ListResidencies, and gives the console variables URL5Settings' values.
	virtual void StartupModule() override;
	virtual void ShutdownModule() override;
	virtual bool SupportsDynamicReloading() override;

	// The loaded module's pipe of the releases a residency hands to a worker; empty when the module ends.
	RL5MODULE_API static UE::Tasks::FPipe& GetReleasePipe();
#if WITH_EDITOR
	// The loaded module's compiling manager of the rigs.
	static UE::RL5Module::Private::FRigCompilingManager& GetCompilingManager();
#endif

private:
	// Registered with FDNA3Module from StartupModule to ShutdownModule.
	TUniquePtr<IDNA3ImageExtension> ImageExtension;
	IConsoleObject* ListResidenciesCommand = nullptr;
	UE::Tasks::FPipe ReleasePipe{TEXT("RL5ResidencyRelease")};
#if WITH_EDITOR
	// Registered with the engine's asset compiling manager from StartupModule to ShutdownModule, so it outlives
	// URL5SharedRigs at both ends. The module loads at PreDefault: it registers ahead of, and unregisters behind, every
	// module of the Default phase, where a thread that walks the engine's managers with no lock starts and is joined (the
	// stage monitor's frame provider, made with its module's object and joined at that object's end).
	TPimplPtr<UE::RL5Module::Private::FRigCompilingManager> CompilingManager;
#endif
};
