// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/Set.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "HAL/RunnableThread.h"
#include "Misc/Fork.h"
#include "Misc/Optional.h"
#include "Online/Trace/TraceNameRegistry.h"
#include "Online/Trace/TraceProvider.h"
#include "Online/Trace/TracingBootConfig.h"
#include "Online/Trace/TracingInstaller.h"
#include "Online/Trace/TracingProvider.h"
#include "SpanPoolTestUtils.h"
#include "Templates/UniquePtr.h"
#include "TestHarness.h"

#include <atomic>

namespace UE::Online::Trace
{

/** Drives the installer's handlers as the engine's delegates would, and frees the provider a test's installer made. */
struct FTracingInstallerTestAccess
{
	/** How many of shutdown's drains gave up their wait for the drain lock. */
	static int32 GetNumSkippedShutdownDrains(const FTracingInstaller& Installer)
	{
		return Installer.NumSkippedShutdownDrains.load(std::memory_order_relaxed);
	}

	/** Entry's shut-down flag, so a test that installs on the process's entry can put back the value it found. */
	static bool IsReplayEntryShutDown(const FTracingReplayEntry& Entry)
	{
		return Entry.bShutDown.load(std::memory_order_acquire);
	}

	static void SetReplayEntryShutDown(FTracingReplayEntry& Entry, const bool bShutDown)
	{
		Entry.bShutDown.store(bShutDown, std::memory_order_release);
	}

	/** Whether a thread holds the kill switch's apply lock; a test-only check that takes and releases it when free. */
	static bool IsApplyLockHeld(FTracingInstaller& Installer)
	{
		if (Installer.ApplyMutex.TryLock())
		{
			Installer.ApplyMutex.Unlock();
			return false;
		}
		return true;
	}

	static void ModuleLoadingComplete(FTracingInstaller& Installer)
	{
		Installer.HandleModuleLoadingComplete();
	}

	/** Bypasses the delegate's lock Shutdown's unbinding relies on, so a test may run it beside Shutdown. */
	static void ConfigSectionsChanged(FTracingInstaller& Installer, const FString& IniFilename, const TSet<FString>& SectionNames)
	{
		Installer.HandleConfigSectionsChanged(IniFilename, SectionNames);
	}

	/**
	 * The fork's handlers, as the engine's fork delegates would call them; a test of a child runs them in its process.
	 */
	static void PreFork(FTracingInstaller& Installer)
	{
		Installer.HandlePreFork();
	}

	static void PostFork(FTracingInstaller& Installer, const EForkProcessRole Role)
	{
		Installer.HandlePostFork(Role);
	}

	static void ChildEndFramePostFork(FTracingInstaller& Installer)
	{
		Installer.HandleChildEndFramePostFork();
	}

	/** The app lifecycle's handlers, as the engine's delegates would call them. */
	static void EnteredBackground(FTracingInstaller& Installer)
	{
		Installer.HandleEnteredBackground();
	}

	static void EnteredForeground(FTracingInstaller& Installer)
	{
		Installer.HandleEnteredForeground();
	}

	static void WillDeactivate(FTracingInstaller& Installer)
	{
		Installer.HandleWillDeactivate();
	}

	/** The most bytes the pool's fixed storage and the registry's may take together at install. */
	static constexpr SIZE_T GetMaxFixedBootBytes()
	{
		return FTracingInstaller::MaxFixedBootBytes;
	}

	/** Frees the providers it made, which production never does; call it only once neither is installed. */
	static void FreeProvider(FTracingInstaller& Installer)
	{
		delete Installer.Provider;
		Installer.Provider = nullptr;
		delete Installer.RefusedProvider;
		Installer.RefusedProvider = nullptr;
	}
};

namespace TestUtils
{

/** An install host with a config of its own, which reads no console variable, ini or module of the process. */
class FTestInstallHost final : public ITracingInstallHost
{
public:
	/** Enabled in every build, and the volume caps at their tops, since tests start roots in bursts. */
	FTestInstallHost()
	{
		BootConfig.bEnabled = true;
		BootConfig.MaxSampledRootsPerSecond = FTracingBootConfig::SampledPerSecondRange.Max;
		BootConfig.MaxRemoteSampledSpansPerSecond = FTracingBootConfig::SampledPerSecondRange.Max;
	}

	virtual void ApplyIniBootSettings() override
	{
		Calls.Add(TEXT("ApplyIniBootSettings"));
	}

	virtual FTracingBootConfig ReadBootConfig() override
	{
		Calls.Add(TEXT("ReadBootConfig"));
		return BootConfig;
	}

	virtual void NoteBootConfigRead(const FTracingBootConfig& Read) override
	{
		Calls.Add(TEXT("NoteBootConfigRead"));
	}

	virtual ETracingTarget GetTarget() const override
	{
		return Target;
	}

	virtual bool ConfigureRegistry(const FTraceNameRegistryConfig& Config) override
	{
		ProviderWhenRegistryConfigured = GetTraceProvider();
		bRegistryConfigured = true;
		return Registry.Configure(Config);
	}

	virtual FTraceNameRegistry& GetRegistry() override
	{
		return Registry.Get();
	}

	virtual bool IsRegistryMade() const override
	{
		return Registry.IsMade();
	}

	virtual TArray<FString> ReadEnabledScopes() const override
	{
		if (InstallWhileStarting)
		{
			SetTraceProvider(InstallWhileStarting);
		}
		return EnabledScopes;
	}

	virtual bool ReadTracingEnabled() const override
	{
		if (OnTracingEnabledRead)
		{
			OnTracingEnabledRead();
		}
		const bool bRead = bTracingEnabled.load();
		if (NumTracingEnabledReads.fetch_add(1, std::memory_order_relaxed) == 0 && TracingEnabledAfterFirstRead.IsSet())
		{
			bTracingEnabled = TracingEnabledAfterFirstRead.GetValue();
		}
		return bRead;
	}

	virtual bool IsLiveConfigFile(const FString& IniFilename) const override
	{
		return IniFilename == LiveConfigFile;
	}

	virtual TArray<FString> ReadModulesToLoad() const override
	{
		return ModulesToLoad;
	}

	virtual bool IsEngineStartupModuleLoadingComplete() const override
	{
		return bEngineStartupModuleLoadingComplete;
	}

	virtual bool LoadModule(const FString& ModuleName) override
	{
		LoadedModules.Add(ModuleName);
		return !FailingModules.Contains(ModuleName);
	}

	/** Keeps the call for the test to run, as the module-loaded notification would. */
	virtual void Defer(TFunction<void()>&& Callback) override
	{
		++NumDeferred;
		Deferred = MoveTemp(Callback);
	}

	virtual void CancelDeferred() override
	{
		if (Deferred)
		{
			++NumDeferredCancelled;
			Deferred.Reset();
		}
	}

	/** Runs the deferred call, once. */
	void RunDeferred()
	{
		TFunction<void()> Run = MoveTemp(Deferred);
		Deferred.Reset();
		if (Run)
		{
			Run();
		}
	}

	bool HasDeferred() const
	{
		return static_cast<bool>(Deferred);
	}

	TFunction<void()> Deferred;
	int32 NumDeferred = 0;
	int32 NumDeferredCancelled = 0;

	/** Counts every drainer thread it is asked for, and makes one as DrainerThread says. */
	virtual FRunnableThread* CreateDrainerThread(FRunnable& Runnable, bool& bOutCallerTicks) override
	{
		++NumDrainerThreadsMade;
		bOutCallerTicks = DrainerThread == EDrainerThread::None;
		return DrainerThread == EDrainerThread::Real ? FRunnableThread::Create(&Runnable, TEXT("OnlineTracingTestDrainer")) : nullptr;
	}

	virtual uint32 GetDrainerStackBytes() const override
	{
		return DrainerStackBytes;
	}

	virtual bool StartsDrainerAtChildEndOfFrame() const override
	{
		return bThreadsAtChildEndOfFrame;
	}

	virtual uint16 GetForkedChildIndex() const override
	{
		return ForkedChildIndex;
	}

	virtual FTracingResourceFallback ReadResourceFallback() const override
	{
		return ResourceFallback;
	}

	/** What the Resource's fallback is made from: no project or engine global of the process. */
	FTracingResourceFallback ResourceFallback{ TEXT("TracingTestProject"), TEXT("Game"), TEXT("5.99.0-123456"), /*bDedicatedServer*/ false };

#if !UE_BUILD_SHIPPING
	/** Keeps the callback, so a test runs the command without a console object made process-wide. */
	virtual void* RegisterStatusCommand(TFunction<void(FOutputDevice& Out)>&& InWriteStatus) override
	{
		++NumStatusRegistrations;
		WriteStatus = MoveTemp(InWriteStatus);
		return &WriteStatus;
	}

	virtual void UnregisterStatusCommand(void* const Handle) override
	{
		if (Handle == &WriteStatus)
		{
			++NumStatusUnregistrations;
			WriteStatus.Reset();
		}
	}

	/** The status command's body while it is registered. */
	TFunction<void(FOutputDevice& Out)> WriteStatus;
	int32 NumStatusRegistrations = 0;
	int32 NumStatusUnregistrations = 0;
#endif

	/** None by default, so a test ticks the drainer; Fails makes none and says nothing ticks it. */
	enum class EDrainerThread : uint8
	{
		None,
		Real,
		Fails,
	};

	FTracingBootConfig BootConfig;
	ETracingTarget Target = ETracingTarget::Game;
	TArray<FString> EnabledScopes;
	/** The kill switch as the host's ini holds it; any thread may set it. */
	mutable std::atomic<bool> bTracingEnabled = true;
	/** The kill switch the ini holds once the installer first read it, as a change that no broadcast reports. */
	TOptional<bool> TracingEnabledAfterFirstRead;
	mutable std::atomic<int32> NumTracingEnabledReads = 0;
	/** Runs at each read of the kill switch, before it is read, as a listener of the engine's config reads would. */
	TFunction<void()> OnTracingEnabledRead;
	FString LiveConfigFile = TEXT("OnlineTracingTestEngine.ini");
	TArray<FString> ModulesToLoad;
	TSet<FString> FailingModules;
	/** Whether the engine has finished loading its startup modules when the installer starts. */
	bool bEngineStartupModuleLoadingComplete = false;
	/** Every module the installer asked to load, in order. */
	TArray<FString> LoadedModules;
	/** A provider installed while the installer starts, as another install could, before it installs its own. */
	ITraceProvider* InstallWhileStarting = nullptr;
	/** Whether ConfigureRegistry ran, and the provider installed when it did. */
	bool bRegistryConfigured = false;
	ITraceProvider* ProviderWhenRegistryConfigured = nullptr;
	/** The boot-settings calls the installer made, in order. */
	TArray<FString> Calls;
	EDrainerThread DrainerThread = EDrainerThread::None;
	/** The stack it reports for the drainer's thread; its threads take the platform's default whatever this says. */
	uint32 DrainerStackBytes = 0;
	/** The drainer threads the installer asked for, a thread of none included. */
	int32 NumDrainerThreadsMade = 0;
	/** Whether a forked child gets threads only at the end of the fork's frame, and the index a child has. */
	bool bThreadsAtChildEndOfFrame = false;
	uint16 ForkedChildIndex = 1;
	/** The registry this host's installer configures, in place of the process-wide one. */
	FTraceNameRegistryHolder Registry;
};

/**
 * Runs the module's install path against its own host, restoring the provider installed before when done; touches no
 * console variable and not the module. Create and destroy it while no other thread starts spans.
 */
class FScopedTracingInstall
{
public:
	FScopedTracingInstall()
		: Previous(SetTraceProvider(nullptr))
	{
	}

	/** As above, with failure replay's entry state in ReplayEntry, which must outlive it. */
	explicit FScopedTracingInstall(FTracingReplayEntry& ReplayEntry)
		: Installer(Host, ReplayEntry)
		, Previous(SetTraceProvider(nullptr))
	{
	}

	~FScopedTracingInstall()
	{
		Installer.Shutdown();
		ITraceProvider* const Replaced = SetTraceProvider(Previous);
		// A failed check, so a test that unwinds from a failed REQUIRE with another provider installed reports that.
		if (Replaced != Installer.GetProvider())
		{
			FAIL_CHECK("An install test left a provider installed that is not its installer's.");
		}
		if (FTracingProvider* const Provider = Installer.GetProvider())
		{
			DrainAndCheckEmpty(*Provider, "An install test freed its provider while a span was still live.");
			if (Provider->GetNumLiveSpans() != 0)
			{
				// Leaked on purpose, with the host whose registry it reads: a handle may still point at it.
				static_cast<void>(OwnedHost.Release());
				return;
			}
		}
		FTracingInstallerTestAccess::FreeProvider(Installer);
	}

	FScopedTracingInstall(const FScopedTracingInstall&) = delete;
	FScopedTracingInstall& operator=(const FScopedTracingInstall&) = delete;

	void Startup()
	{
		Installer.Startup();
	}

	/** Enables the test scope in the host's config, then starts. */
	void StartupWithTestScope()
	{
		Host.EnabledScopes.Add(TEXT("OnlineTracing.Test"));
		Startup();
	}

	/** The provider Startup installed, which the test requires. */
	FTracingProvider& GetInstalledProvider()
	{
		FTracingProvider* const Provider = Installer.GetProvider();
		REQUIRE(Provider != nullptr);
		return *Provider;
	}

	/** Drains the installed provider's pool, which the test requires. */
	int32 Pump()
	{
		return FTracingProviderTestAccess::Pump(GetInstalledProvider());
	}

	/** Sets the kill switch in the host's ini and reports [OnlineTracing] changed in that file. */
	void SetTracingEnabled(const bool bEnabled)
	{
		Host.bTracingEnabled = bEnabled;
		FTracingInstallerTestAccess::ConfigSectionsChanged(Installer, Host.LiveConfigFile, { TEXT("OnlineTracing") });
	}

	/** Takes the drain's first-drop Warnings, as the pool helper does; declared first, so it outlives the install. */
	FScopedWarningCapture FirstDrops{ FirstDropWarningText };

private:
	/** On the heap, so a provider leaked on purpose keeps the registry it reads. */
	TUniquePtr<FTestInstallHost> OwnedHost = MakeUnique<FTestInstallHost>();

public:
	FTestInstallHost& Host = *OwnedHost;
	FTracingInstaller Installer{ Host };

private:
	ITraceProvider* const Previous;
};

} // TestUtils

} // UE::Online::Trace
