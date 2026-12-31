// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/Set.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "Async/Mutex.h"
#include "Delegates/Delegate.h"
#include "Delegates/IDelegateInstance.h"
#include "Online/Trace/TraceNameRegistry.h"
#include "Online/Trace/TracingBootConfig.h"
#include "Online/Trace/TracingReplay.h"
#include "Templates/Function.h"
#include "UObject/NameTypes.h"

#include <atomic>

class FOutputDevice;
class FRunnable;
class FRunnableThread;
enum class EForkProcessRole : uint8;
enum class EModuleChangeReason;

namespace UE::Online::Trace
{

class FTracingProvider;
class FTracingResource;
struct FTracingSchema;

/** The process facts the Resource's fallback is made of. */
struct FTracingResourceFallback
{
	FString ProjectName;
	/** Such as Game, Client or Server. */
	FString TargetType;
	FString EngineVersion;
	/** A dedicated server may report host keys. */
	bool bDedicatedServer = false;
};

enum class ETracingTarget : uint8
{
	/** A game client or a dedicated server. */
	Game,
	Editor,
	Commandlet,
	/** Such as a tool or a test program: it never installs. */
	Program,
};

/** What the installer reads from the process and does to it, so a test can give its own. */
class ITracingInstallHost
{
public:
	virtual ~ITracingInstallHost() = default;

	/** Applies the Engine ini's [ConsoleVariables] boot settings, then the editor's, so ReadBootConfig sees them. */
	virtual void ApplyIniBootSettings() = 0;

	/** As given, before clamping. */
	virtual FTracingBootConfig ReadBootConfig() = 0;

	/** Once the boot settings allow an install, so a boot variable changed after Read is reported. */
	virtual void NoteBootConfigRead(const FTracingBootConfig& Read) = 0;

	virtual ETracingTarget GetTarget() const = 0;

	/** False, after one Warning, when the registry was already made. */
	[[nodiscard]] virtual bool ConfigureRegistry(const FTraceNameRegistryConfig& Config) = 0;

	/** Made with the default caps if nothing made it yet. */
	[[nodiscard]] virtual FTraceNameRegistry& GetRegistry() = 0;

	/** Whether the registry is made, without making it. */
	[[nodiscard]] virtual bool IsRegistryMade() const = 0;

	virtual TArray<FString> ReadEnabledScopes() const = 0;

	/** bTracingEnabled in the [OnlineTracing] section; true when absent. */
	virtual bool ReadTracingEnabled() const = 0;

	/** Whether IniFilename is the file that holds the kill switch. */
	virtual bool IsLiveConfigFile(const FString& IniFilename) const = 0;

	/** ModulesToLoad in the [OnlineTracing] section. */
	virtual TArray<FString> ReadModulesToLoad() const = 0;

	virtual bool IsEngineStartupModuleLoadingComplete() const = 0;

	virtual bool LoadModule(const FString& ModuleName) = 0;

	/**
	 * Runs Callback once on this thread after the caller's StartupModule returns, so a module it loads shuts down
	 * first. The process host runs it holding the module manager's change-notification lock: the callback, and every
	 * StartupModule it runs, must not wait on a thread that subscribes to or broadcasts that notification, or loads a
	 * module. One call is kept at a time; CancelDeferred drops it if it has not run.
	 */
	virtual void Defer(TFunction<void()>&& Callback) = 0;
	virtual void CancelDeferred() = 0;

	/**
	 * On the game thread. Null with bOutCallerTicks set means the caller's thread ticks the drainer; null without it
	 * means no thread could be made, and the drainer does not run.
	 */
	virtual FRunnableThread* CreateDrainerThread(FRunnable& Runnable, bool& bOutCallerTicks) = 0;

	/** Reported on the install line; not counted in the fixed boot bytes. */
	virtual uint32 GetDrainerStackBytes() const = 0;

	/** Whether a forked child gets threads only at the end of the fork's frame, so its drainer starts then. */
	virtual bool StartsDrainerAtChildEndOfFrame() const = 0;

	virtual uint16 GetForkedChildIndex() const = 0;

	virtual FTracingResourceFallback ReadResourceFallback() const = 0;

#if !UE_BUILD_SHIPPING
	/**
	 * On the game thread: registers OnlineTracing.Status, which writes WriteStatus's text to its output device. Returns
	 * the handle for UnregisterStatusCommand, or null when none was made.
	 */
	virtual void* RegisterStatusCommand(TFunction<void(FOutputDevice& Out)>&& WriteStatus) = 0;

	/** Nothing for null. */
	virtual void UnregisterStatusCommand(void* Handle) = 0;
#endif
};

#if UE_ONLINE_TRACING_TEST_SEAMS
/** Defined only by tests; nothing else may define it. */
struct FTracingProcessHostTestAccess;
#endif

/** The process's own host. It names no enabled scope. */
class FTracingProcessHost final : public ITracingInstallHost
{
public:
	FTracingProcessHost() = default;
	/** A deferred call binds the host's address, so it can be neither copied nor moved. */
	UE_NONCOPYABLE(FTracingProcessHost)
	ONLINETRACING_API virtual ~FTracingProcessHost() override;

	virtual void ApplyIniBootSettings() override;
	virtual FTracingBootConfig ReadBootConfig() override;
	virtual void NoteBootConfigRead(const FTracingBootConfig& Read) override;
	virtual ETracingTarget GetTarget() const override;
	virtual bool ConfigureRegistry(const FTraceNameRegistryConfig& Config) override;
	virtual FTraceNameRegistry& GetRegistry() override;
	virtual bool IsRegistryMade() const override;
	virtual TArray<FString> ReadEnabledScopes() const override;
	virtual bool ReadTracingEnabled() const override;
	virtual bool IsLiveConfigFile(const FString& IniFilename) const override;
	virtual TArray<FString> ReadModulesToLoad() const override;
	virtual bool IsEngineStartupModuleLoadingComplete() const override;
	virtual bool LoadModule(const FString& ModuleName) override;
	virtual void Defer(TFunction<void()>&& Callback) override;
	virtual void CancelDeferred() override;
	virtual FRunnableThread* CreateDrainerThread(FRunnable& Runnable, bool& bOutCallerTicks) override;
	virtual uint32 GetDrainerStackBytes() const override;
	virtual bool StartsDrainerAtChildEndOfFrame() const override;
	virtual uint16 GetForkedChildIndex() const override;
	virtual FTracingResourceFallback ReadResourceFallback() const override;
#if !UE_BUILD_SHIPPING
	virtual void* RegisterStatusCommand(TFunction<void(FOutputDevice& Out)>&& WriteStatus) override;
	virtual void UnregisterStatusCommand(void* Handle) override;
#endif

private:
#if UE_ONLINE_TRACING_TEST_SEAMS
	friend FTracingProcessHostTestAccess;
#endif

	using FModulesChangedRegistration = TTSMulticastDelegateRegistration<void(FName ModuleName, EModuleChangeReason ChangeReason)>;

	/** Runs the deferred call, once, when OnlineTracing has loaded. */
	void HandleModulesChanged(FName ModuleName, EModuleChangeReason Reason);

	/** The module manager's notification, or the event a test gives instead. */
	FModulesChangedRegistration& GetModulesChangedEvent() const;

#if UE_ONLINE_TRACING_TEST_SEAMS
	/** Set only by tests, so they never broadcast the process-wide notification. */
	FModulesChangedRegistration* ModulesChangedForTest = nullptr;
#endif

	/** Held until the deferred call runs or is cancelled. */
	FDelegateHandle DeferredHandle;
	TFunction<void()> Deferred;
};

#if UE_ONLINE_TRACING_TEST_SEAMS
/** Defined only by tests; nothing else may define it. */
struct FTracingInstallerTestAccess;
#endif

class FTracingInstaller;

/**
 * What failure replay reads, from any thread, to reach the installed provider. Apart from the installer, so a replay
 * that races engine exit never reads a freed installer.
 */
class FTracingReplayEntry
{
public:
	/** Null before install and after shutdown. */
	FTracingProvider* GetProvider() const
	{
		return Provider.load(std::memory_order_acquire);
	}

	/** Nothing, with one Log line that says why, when no provider is installed. */
	ONLINETRACING_API FTracingReplayResult Flush(const FTracingReplayFilter& Filter, int32 MaxBytes) const;

private:
	friend FTracingInstaller;
#if UE_ONLINE_TRACING_TEST_SEAMS
	friend FTracingInstallerTestAccess;
#endif

	std::atomic<FTracingProvider*> Provider = nullptr;
	/** Set at shutdown, before Provider is cleared, so a replay after it says so. */
	std::atomic<bool> bShutDown = false;
};

/** Never destroyed. */
ONLINETRACING_API FTracingReplayEntry& GetProcessTracingReplayEntry();

/**
 * The OnlineTracing module's install path, against a host. Call Startup once, then Shutdown, on one thread; Shutdown
 * may be called again. It never frees the provider it installed.
 */
class FTracingInstaller
{
public:
	/** Uses its own replay entry. */
	ONLINETRACING_API explicit FTracingInstaller(ITracingInstallHost& InHost);
	/** InReplayEntry must outlive any replay. */
	ONLINETRACING_API FTracingInstaller(ITracingInstallHost& InHost, FTracingReplayEntry& InReplayEntry);
	ONLINETRACING_API ~FTracingInstaller();

	FTracingInstaller(const FTracingInstaller&) = delete;
	FTracingInstaller& operator=(const FTracingInstaller&) = delete;

	/**
	 * Installs the provider when the boot settings and the program allow and none is installed; otherwise it makes and
	 * binds nothing. Loads ModulesToLoad once engine module loading is complete, never inside its own StartupModule.
	 */
	ONLINETRACING_API void Startup();

	/**
	 * Latches shutdown, tries twice to drain every ended span and stops the drainer, each wait bounded. A span already
	 * past its scope check may still start; the provider stays installed, and a span ending later stays pending.
	 */
	ONLINETRACING_API void Shutdown();

	/** Clamped, with the registry's caps in effect once it installed. */
	const FTracingBootConfig& GetBootConfig() const
	{
		return BootConfig;
	}

	uint32 GetDrainerStackBytes() const
	{
		return Host.GetDrainerStackBytes();
	}

#if !UE_BUILD_SHIPPING
	/**
	 * The OnlineTracing.Status text. Reads atomics only, never the drain lock, so the game thread never waits on a
	 * sink.
	 */
	ONLINETRACING_API void WriteStatus(FOutputDevice& Out) const;
#endif

	/** Game thread only; false, with one Log line, when no provider is installed or after shutdown. */
	ONLINETRACING_API bool SetTracingResource(const FTracingResource& Resource);

	/** As SetTracingResource. */
	ONLINETRACING_API bool RegisterTracingSchema(const FTracingSchema& Schema);

	/** As SetTracingResource. In every build, so tests on a target without the editor reach it. */
	ONLINETRACING_API bool SetPlayInEditorNetMode(int32 InstanceId, FAnsiStringView NetMode);

	/**
	 * As the provider's FlushFailureReplay, with an empty result and one Log line when none is installed or shutdown
	 * has begun. During a crash, call only on the crashing thread: on any other the log's flush is a no-op, so nothing
	 * reaches the file.
	 */
	ONLINETRACING_API FTracingReplayResult FlushFailureReplay(const FTracingReplayFilter& Filter, int32 MaxBytes);

	FTracingProvider* GetProvider()
	{
		return Provider;
	}

	const FTracingProvider* GetProvider() const
	{
		return Provider;
	}

private:
#if UE_ONLINE_TRACING_TEST_SEAMS
	friend FTracingInstallerTestAccess;
#endif

	enum class EState : uint8
	{
		NotStarted,
		Installed,
		NotInstalled,
		ShutDown,
	};

	/** Under the module's LLM scope; true when it installed a provider. */
	bool Install();

	void PublishFallbackResource(FTracingProvider& Target);

	void StartDrainer();

	/**
	 * Reads the kill switch again, since a plugin config merged at boot broadcasts no change, then loads ModulesToLoad.
	 */
	void HandleModuleLoadingComplete();

	/**
	 * Runs on the broadcasting thread, serialized with other broadcasts by the delegate's lock; Shutdown's unbinding
	 * waits for a call in progress. Changes nothing once shut down.
	 */
	void HandleConfigSectionsChanged(const FString& IniFilename, const TSet<FString>& SectionNames);

	/** On the game thread, so a child inherits no drainer; the pre-fork drain is bounded. */
	void HandlePreFork();

	/**
	 * The engine broadcasts nothing after a failed fork: the parent's drainer then stays stopped until a later fork.
	 */
	void HandlePostFork(EForkProcessRole Role);

	/** Starts a child's drainer, now on a real thread, if not started yet. */
	void HandleChildEndFramePostFork();

	/** On the game thread; each only notes the time in atomics for the drain's next cycle. */
	void HandleEnteredBackground();
	void HandleEnteredForeground();

	/** Asks the drainer for a summary, reading only atomics, until shutdown. */
	void HandleWillDeactivate();

	/**
	 * Whether it changed the provider's kill switch. The compare and the apply share ApplyMutex, so overlapping calls
	 * cannot leave the two values apart; the read runs outside it and repeats until it gives the value applied.
	 */
	bool ApplyTracingEnabled();

	/**
	 * The fixed boot memory budget: the pool, the replay ring, the log exporter and the registry; above it,
	 * MaxLiveSpans is lowered until they fit.
	 */
	static constexpr SIZE_T MaxFixedBootBytes = 4 * 1024 * 1024;

	ITracingInstallHost& Host;
	FTracingBootConfig BootConfig;
	FTracingProvider* Provider = nullptr;
	/** A provider made but not kept because another was installed first; never freed in production. */
	FTracingProvider* RefusedProvider = nullptr;
	FDelegateHandle ModuleLoadingCompleteHandle;
	FDelegateHandle ConfigSectionsChangedHandle;
	FDelegateHandle PreForkHandle;
	FDelegateHandle PostForkHandle;
	FDelegateHandle ChildEndFramePostForkHandle;
	FDelegateHandle EnteredBackgroundHandle;
	FDelegateHandle EnteredForegroundHandle;
	FDelegateHandle WillDeactivateHandle;
	/** Shutdown cancels a deferred load. */
	bool bModuleLoadingDeferred = false;
	bool bDedicatedServer = false;
	bool bResourceSet = false;
	/** Released at shutdown. */
	void* StatusCommand = nullptr;
	/** As last applied to the provider. */
	std::atomic<bool> bAppliedTracingEnabled = true;
	/** Taken before KillSwitchLock and the scope list's lock; no config read and no log under it. */
	UE::FMutex ApplyMutex;
	EState State = EState::NotStarted;
	FTracingReplayEntry OwnReplayEntry;
	/** Any thread reads it. */
	FTracingReplayEntry& ReplayEntry;
	/** Shutdown's drains that gave up their wait for the drain lock. */
	std::atomic<int32> NumSkippedShutdownDrains = 0;
	static constexpr double ShutdownReplayWaitSeconds = 0.1;
	static constexpr double ShutdownDrainWaitSeconds = 0.1;
};

} // UE::Online::Trace
