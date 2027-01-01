// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/ArrayView.h"
#include "Containers/RingBuffer.h"
#include "Cooker/CookArtifact.h"
#include "Cooker/CookEnvironment.h"
#include "CookOnTheSide/CookLog.h"
#include "CookPackageSplitter.h"
#include "HAL/PlatformMemory.h"
#include "INetworkFileSystemModule.h"
#include "Logging/LogMacros.h"
#include "Misc/EnumClassFlags.h"
#include "Misc/Optional.h"
#include "Misc/PackageAccessTracking.h"
#include "Serialization/PackageWriter.h"
#include "Templates/Function.h"
#include "Templates/RefCounting.h"
#include "Templates/SharedPointer.h"
#include "Templates/UniquePtr.h"
#include "UObject/ICookInfo.h"
#include "UObject/Object.h"
#include "UObject/ObjectMacros.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/WeakObjectPtr.h"

#define UE_API COOKER_API

class FAssetRegistryGenerator;
class FAsyncIODelete;
class FDiffPackageWriter;
class FIncrementalValidatePackageWriter;
class FJsonObject;
class FLayeredCookArtifactView;
class FLooseFilesCookArtifactView;
class FReferenceCollector;
class FSavePackageContext;
class IAssetRegistry;
class IPlugin;
class ITargetPlatform;
enum class EPackageWriterResult : uint8;
namespace UE::Cook { class ICookArtifactView; }
namespace UE::Cook { class ICookHost; }
namespace UE::LinkerLoad { enum class EImportBehavior : uint8; }
namespace UE::PackageStoreWriter { struct FCommitEventArgs; }
struct FBeginCookContext;
struct FCrashContextExtendedWriter;
struct FGenericMemoryStats;
struct FResourceSizeEx;

namespace UE::Cook
{
enum class ECookInitializationFlags
{
	None =										0x00000000, // No flags
	//unused =									0x00000001, 
	LegacyIterative UE_DEPRECATED(6.0, "LegacyIterative cooks are no longer supported and this flag is ignored. Use -cookincremental instead.") = 0x00000002,
	SkipEditorContent =							0x00000004, // do not cook any content in the content\editor directory
	Unversioned =								0x00000008, // save the cooked packages without a version number
	//unused =									0x00000010,
	AsyncSave =									0x00000020, // save packages async
	// unused =									0x00000040,
	IncludeServerMaps =							0x00000080, // should we include the server maps when cooking
	// unused = 								0x00000100,
	//unused =									0x00000200,
	// unused =									0x00000400,
	OutputVerboseCookerWarnings =				0x00000800, // output additional cooker warnings about content issues
	EnablePartialGC =							0x00001000, // mark up with an object flag objects which are in packages which we are about to use or in the middle of using, this means we can gc more often but only gc stuff which we have finished with
	TestCook =									0x00002000, // test the cooker garbage collection process and cooking (cooker will never end just keep testing).
	//unused =									0x00004000,
	LogDebugInfo =								0x00008000, // enables additional debug log information
	LegacyIterativeSharedBuild UE_DEPRECATED(6.0, "LegacyIterative cooks are no longer supported and this flag is ignored.") = 0x00010000,
	IgnoreIniSettingsOutOfDate UE_DEPRECATED(6.0, "LegacyIterative cooks are no longer supported and this flag is ignored.") = 0x00020000,
	IgnoreScriptPackagesOutOfDate UE_DEPRECATED(6.0, "LegacyIterative cooks are no longer supported and this flag is ignored.") = 0x00040000,
	//unused =									0x00080000,
	CookEditorOptional =						0x00100000,	// enable producing the cooked output of optional editor packages that can be use in the editor when loading cooked data
};
ENUM_CLASS_FLAGS(ECookInitializationFlags);

enum class ECookByTheBookOptions
{
	None =								0x00000000, // no flags
	CookAll	=							0x00000001, // cook all maps and content in the content directory
	MapsOnly =							0x00000002, // cook only maps
	NoDevContent =						0x00000004, // don't include dev content
	ForceDisableCompressed =			0x00000010, // force compression to be disabled even if the cooker was initialized with it enabled
	ForceEnableCompressed =				0x00000020, // force compression to be on even if the cooker was initialized with it disabled
	ForceDisableSaveGlobalShaders =		0x00000040, // force global shaders to not be saved (used if cooking multiple times for the same platform and we know we are up todate)
	NoGameAlwaysCookPackages =			0x00000080, // don't include the packages specified by the game in the cook (this cook will probably be missing content unless you know what you are doing)
	NoAlwaysCookMaps =					0x00000100, // don't include always cook maps (this cook will probably be missing content unless you know what you are doing)
	NoDefaultMaps =						0x00000200, // don't include default cook maps (this cook will probably be missing content unless you know what you are doing)
	NoStartupPackages =					0x00000400, // Don't include packages that are loaded by engine startup (this cook will probably be missing content unless you know what you are doing)
	NoInputPackages =					0x00000800, // don't include slate content (this cook will probably be missing content unless you know what you are doing)
	SkipSoftReferences =				0x00001000, // Don't follow soft references when cooking. Usually not viable for a real cook and the results probably wont load properly, but can be useful for debugging
	SkipHardReferences =				0x00002000, // Don't follow hard references when cooking. Not viable for a real cook, only useful for debugging
	// Unused=							0x00004000,
	CookAgainstFixedBase =				0x00010000, // If cooking DLC, assume that the base content can not be modified. 
	DlcLoadMainAssetRegistry =			0x00020000, // If cooking DLC, populate the main game asset registry
	ZenStore =							0x00040000, // Store cooked data in Zen Store
	DlcReevaluateUncookedAssets =		0x00080000, // If cooking DLC, ignore assets in the base asset registry that were not cooked, so that this cook has an opportunity to cook the assets
	RunAssetValidation =				0x00100000, // Run asset validation (EditorValidatorSubsystem) on assets loaded during cook
	RunMapValidation =					0x00200000, // Run map validation (MapCheck) on maps loaded during cook
	ValidationErrorsAreFatal =			0x00400000, // Consider validation errors (from RunAssetValidation or RunMapValidation) as fatal (preventing the package from being cooked)
	NoMaterialShaderCompile =			0x00800000, // Cook material shader maps empty, apart from the default materials. The client draws the default material until an ODSC server supplies the shaders
};
ENUM_CLASS_FLAGS(ECookByTheBookOptions);

enum class ECookListOptions
{
	None =								0x00000000,
	ShowRejected =						0x00000001,
};
ENUM_CLASS_FLAGS(ECookListOptions);

enum class ECookMode : int
{
	/** Run a server that network machines connect to; cook and return the packages they request. */
	CookOnTheFly,
	/** Cook all requested packages and their transitive dependencies and exit. */
	CookByTheBook,
	/** Commandlet helper for a separate coordinator process. Coordinator might be in any of the other modes. */
	CookWorker,
};
inline bool IsCookByTheBookMode(ECookMode CookMode)
{
	return CookMode == ECookMode::CookByTheBook;
}
inline bool IsCookOnTheFlyMode(ECookMode CookMode)
{
	return CookMode == ECookMode::CookOnTheFly;
}
inline bool IsCookWorkerMode(ECookMode CookMode)
{
	return CookMode == ECookMode::CookWorker;
}

enum class ETickFlags : uint8
{
	None =									0x00000000, /* no flags */
	MarkupInUsePackages =					0x00000001, /** Markup packages for partial gc */
	HideProgressDisplay =					0x00000002, /** Hides the progress report */
};
ENUM_CLASS_FLAGS(ETickFlags);

/** MPCook Behavior set from config/commandline that decides where generatedpackages should be assigned. */
enum class EMPCookGeneratorSplit : uint8
{
	AnyWorker,
	AllOnSameWorker,
	SomeOnSameWorker,
	NoneOnSameWorker,
};

// Cooker internals forward declares
class FAssetRegistryMPCollector;
class FBaseGameAssetRegistry;
class FBuildDefinitions;
class FCookCoordinator;
class FCookInternalsAccess;
class FCookGCDiagnosticContext;
class FCookSandbox;
class FCookWorkerClient;
class FCookWorkerServer;
class FDiffModeUtils;
class FIncrementallyModifiedDiagnostics;
class FGlobalCookArtifact;
class FLogHandler;
class FPackagePreloader;
class FPackageWriterMPCollector;
class FRequestCluster;
class FRequestQueue;
class FRuntimeDependencyCache;
class FSaveCookedPackageContext;
class FSoftGCHistory;
class FStallDetector;
class FValidationCookArtifact;
class FWorkerRequestsLocal;
class FWorkerRequestsRemote;
class ICookOnTheFlyRequestManager;
class ICookOnTheFlyNetworkServer;
class ILogHandler;
class IWorkerRequests;
enum class ECachedCookedPlatformDataEvent : uint8;
enum class ECookPhase : uint8;
enum class EDiscoveredEdgeType : uint8;
enum class EPackageState : uint8;
enum class EPollStatus : uint8;
enum class EReachability : uint8;
enum class EStartCookByTheBookCheckPoint : uint8;
enum class EStateChangeReason : uint8;
enum class ESuppressCookReason : uint8;
enum class ESendFlags : uint8;
enum class EUrgency : uint8;
namespace Private { class FRegisteredCookPackageSplitter; }
struct FBeginCookConfigSettings;
struct FCachedObjectInOuter;
struct FConstructPackageData;
struct FCookByTheBookOptions;
struct FCookImportsChecker;
struct FCookOnTheFlyOptions;
struct FCookerTimer;
struct FCookGenerationInfo;
struct FCookSavePackageContext;
struct FDiscoveredPlatformSet;
struct FGenerationHelper;
struct FIncrementalCookAttachments;
struct FInitializeConfigSettings;
struct FPackageData;
struct FPackageDatas;
struct FPackagePlatformData;
struct FPackageTracker;
struct FPendingCookedPlatformData;
struct FPlatformManager;
struct FScopeFindCookReferences;
struct FTickStackData;

struct FStatHistoryInt
{
public:
	void Initialize(int64 InitialValue);
	void AddInstance(int64 CurrentValue);
	int64 GetMinimum() const { return Minimum; }
	int64 GetMaximum() const { return Maximum; }

private:
	int64 Minimum = 0;
	int64 Maximum = 0;
};

/**
 * The class that directs the cook. It determines which packages should be cooked and runs their load/transform/save
 * operations. It caches data and orders cook operations to attempt to optimize performance, and it supports several
 * modes of operation. It uses many subsystems to manage the searching, caching, and cook operations.
 *
 * One supported mode of operation is MultiProcess Cook. In that case, each CookWorker process has its own FCookDirector,
 * which communicates with the FCookDirector on the CookCoordinator process.
 */
class FCookDirector : public ICookInfo,
	public UE::PackageWriter::Private::ICookerInterface
{
public:
	UE_API explicit FCookDirector(ICookHost& InHost, FCookEnvironment InEnvironment = {});

private:
	ICookHost& Host;
	FCookEnvironment Environment;

	using FPollFunction = TUniqueFunction<void(FTickStackData&)>;
	/**
	 * Wrapper around a function for cooker tasks that need to be ticked on a schedule.
	 * Includes data to support calling it on a schedule or triggering it manually.
	 */
	struct FPollable : public FRefCountedObject
	{
	public:
		enum EManualTrigger {};
		UE_API FPollable(const TCHAR* InDebugName, float InPeriodSeconds, float InPeriodIdleSeconds, FPollFunction&& InFunction);
		UE_API FPollable(const TCHAR* InDebugName, EManualTrigger, FPollFunction&& InFunction);

	public:
		/** Trigger the pollable to execute on the next PumpPollables */
		UE_API void Trigger(FCookDirector& Cooker);
		/**
		 * Run the pollable's callback function now. Note this means running it outside of its normal location which is not valid for all pollables.
		 * PumpPollables is not thread safe, so this must be called on the scheduler thread.
		 */
		void RunNow(FCookDirector& Cooker);

	public:
		const TCHAR* DebugName = TEXT("");
		FPollFunction PollFunction;
		/** Time when this should be next called, if the cooker is idle. (See also NextTimeSeconds). */
		double NextTimeIdleSeconds = 0.;
		float PeriodSeconds = 60.f;
		float PeriodIdleSeconds = 5.f;

	public: // To be called only by PumpPollables
		/** Run the pollable's callback function, from PumpPollables. Calculate the new time and store it in the output. */
		void RunDuringPump(FTickStackData& StackData, double& OutNewCurrentTime, double& OutNextTimeSeconds);
		/** Update the position of this in the Pollables queue, called from Trigger or for a deferred Trigger. */
		void TriggerInternal(FCookDirector& Cooker);
		/** Update the position of this in the Pollables queue, called from RunNow or for a deferred RunNow. */
		void RunNowInternal(FCookDirector& Cooker, double LastTimeRun);
	};
	/** A key/value pair for storing Pollables in a priority queue, keyed by next call time. */
	struct FPollableQueueKey
	{
	public:
		FPollableQueueKey() = default;
		UE_API explicit FPollableQueueKey(FPollable* InPollable);
		UE_API explicit FPollableQueueKey(const TRefCountPtr<FPollable>& InPollable);
		UE_API explicit FPollableQueueKey(TRefCountPtr<FPollable>&& InPollable);
		bool operator<(const FPollableQueueKey& Other) const
		{
			return NextTimeSeconds < Other.NextTimeSeconds;
		}

	public:
		TRefCountPtr<FPollable> Pollable;
		/**
		 * Time when the pollable be next called, if the cooker is not idle. Stored here rather than
		 * on the FPollable to support fast access in the queue.
		 */
		double NextTimeSeconds = 0.;
	};

	//////////////////////////////////////////////////////////////////////////
	// Cook on the fly server interface adapter
	class FCookOnTheFlyServerInterface;
	TUniquePtr<FCookOnTheFlyServerInterface> CookOnTheFlyServerInterface;

	/** Current cook mode the cook on the fly server is running in */
	ECookMode CurrentCookMode = ECookMode::CookOnTheFly;
	/** CookMode of the Cook Coordinator, equal to CurrentCookMode if not a CookWorker, otherwise equal to Coordinator's CurrentCookMode */
	ECookMode CoordinatorCookMode = ECookMode::CookOnTheFly;
	/** Directory to output to instead of the default should be empty in the case of DLC cooking */
	FString OutputDirectoryOverride;

	TUniquePtr<FCookByTheBookOptions> CookByTheBookOptions;
	TUniquePtr<FPlatformManager> PlatformManager;

	//////////////////////////////////////////////////////////////////////////
	// Cook on the fly options

	TUniquePtr<FCookOnTheFlyOptions> CookOnTheFlyOptions;
	/** Cook on the fly server uses the NetworkFileServer */
	TArray<class INetworkFileServer*> NetworkFileServers;
	TUniquePtr<ICookOnTheFlyRequestManager> CookOnTheFlyRequestManager;
	TSharedPtr<ICookOnTheFlyNetworkServer> CookOnTheFlyNetworkServer;

	//////////////////////////////////////////////////////////////////////////
	// General cook options

	/** Number of packages to load before performing a garbage collect. Set to 0 to never GC based on number of loaded packages */
	uint32 PackagesPerGC;
	/** Amount of time that is allowed to be idle before forcing a garbage collect. Set to 0 to never force GC due to idle time */
	double IdleTimeToGC;
	/** Amount of time to wait when save and load are busy waiting on async operations before trying them again. */
	float CookProgressRetryBusyPeriodSeconds = 0.f;

	// Memory Limits for when to Collect Garbage
	UE_DEPRECATED(5.6, "MemoryMaxUsedVirtual is deprecated and will be removed in future version.")
	uint64 MemoryMaxUsedVirtual;

	UE_DEPRECATED(5.6, "MemoryMaxUsedPhysical is deprecated and will be removed in future version.")
	uint64 MemoryMaxUsedPhysical;

	uint64 MemoryMinFreeVirtual;
	uint64 MemoryMinFreePhysical;
	FGenericPlatformMemoryStats::EMemoryPressureStatus MemoryTriggerGCAtPressureLevel;
	float MemoryExpectedFreedToSpreadRatio;
	/** Max number of packages to save before we partial gc */
	int32 MaxNumPackagesBeforePartialGC;
	/** Max number of concurrent shader jobs reducing this too low will increase cook time */
	int32 MaxConcurrentShaderJobs;
	/** Min number of free UObject indices before the cooker should partial gc */
	int32 MinFreeUObjectIndicesBeforeGC;
	double LastGCTime = 0.;
	double LastFullGCTime = 0.;
	double LastSoftGCTime = 0.;
	int64 SoftGCNextAvailablePhysicalTarget = -1;
	int32 SoftGCStartNumerator = 5;
	int32 SoftGCDenominator = 10;
	float SoftGCTimeFractionBudget = 0.05f;
	float SoftGCMinimumPeriodSeconds = 30.f;
	TUniquePtr<FSoftGCHistory> SoftGCHistory;
	bool bUseSoftGC = false;
	bool bWarnedExceededMaxMemoryWithinGCCooldown = false;
	bool bGarbageCollectTypeSoft = false;
	bool bSaveGCDataForEvaluation = false;

	/**
	 * The maximum number of packages that should be preloaded at once. Once this is full, packages in LoadPrepare will
	 * remain unpreloaded in LoadPrepare until the existing preloaded packages exit {LoadPrepare,LoadReady} state.
	 */
	uint32 MaxPreloadAllocated;
	/**
	 * A knob to tune performance - How many packages should be present in the SaveQueue before we start processing the
	 * SaveQueue. If number is less, we will find other work to do and save packages only if all other work is done.
	 * This allows us to have enough population in the SaveQueue to get benefit from the asynchronous work done on
	 * packages in the SaveQueue.
	 */
	uint32 DesiredSaveQueueLength;
	/**
	 * A knob to tune performance - How many packages should be present in the LoadPrepare+LoadReady queues before we
	 * start processing the LoadQueue. If number is less, we will find other work to do, and load packages only if all
	 * other work is done.
	 * This allows us to have enough population in the LoadQueue to get benefit from the asynchronous work done
	 * on preloading packages.
	 */
	uint32 DesiredLoadQueueLength;
	/** A knob to tune performance - how many packages to pull off in each call to PumpRequests. */
	uint32 RequestBatchSize;
	/** A knob to tune performance - how many packages to load in each call to PumpLoads. */
	int32 LoadBatchSize;

	ECookInitializationFlags CookFlags = ECookInitializationFlags::None;
	TUniquePtr<FCookSandbox> SandboxFile;
	FString SandboxFileOutputDirectory;
	TUniquePtr<FAsyncIODelete> AsyncIODelete; // Helper for deleting the old cook directory asynchronously

	/**
	 * Set to true during CookOnTheFly if a plugin is calling RequestPackage and we should therefore not make
	 * assumptions about when platforms are done cooking
	 */
	bool bCookOnTheFlyExternalRequests = false;

	/** max number of objects of a specific type which are allowed to async cache at once */
	TMap<FName, int32> MaxAsyncCacheForType;
	/** max number of objects of a specific type which are allowed to async cache at once */
	mutable TMap<FName, int32> CurrentAsyncCacheForType;

	/** List of additional plugin directories to remap into the sandbox as needed */
	TArray<TSharedRef<IPlugin> > PluginsToRemap;

	TMultiMap<UClass*, Private::FRegisteredCookPackageSplitter*> RegisteredSplitDataClasses;

	/**
	 * In DLCPluginOnly cooks, maps packages in the plugin to the generators outside of the plugin that they need, as
	 * reported by ICookPackageSplitter::ReportExternalGenerators. Only set on the cook director.
	 */
	TMultiMap<FName, FName> ExternalGeneratorsForPackages;

	//////////////////////////////////////////////////////////////////////////

	int32 LastCookPendingCount = 0;
	int32 LastCookedPackagesCount = 0;
	double LastProgressDisplayTime = 0;
	double LastDiagnosticsDisplayTime = 0;

	/** Cached copy of asset registry */
	IAssetRegistry* AssetRegistry = nullptr;

	void OnRequestClusterCompleted(const FRequestCluster& RequestCluster);

	/* Initializing Platforms must be done on the tickloop thread; Platform data is read only on other threads */
	void AddCookOnTheFlyPlatformFromGameThread(ITargetPlatform* TargetPlatform);
	/* Start the session for the given platform in response to the first client connection. */
	void StartCookOnTheFlySessionFromGameThread(ITargetPlatform* TargetPlatform);

	/* Callback to recalculate all ITargetPlatform* pointers when they change due to modules reloading */
	void OnTargetPlatformsInvalidated();

	/* Update polled fields used by CookOnTheFly's network request handlers */
	void TickNetwork();

	/** Tick the cook for the current cook mode: request, load, save, finish. */
	void TickMainCookLoop(FTickStackData& StackData);

	/** Execute operations that need to be done after each Scheduler task, such as checking for new external requests. */
	void TickCookStatus(FTickStackData& StackData);
	void SetSaveBusy(bool bInSaveBusy, int32 NumAsyncWorkRetired);
	void SetLoadBusy(bool bInLoadBusy);
	enum class EIdleStatus
	{
		Active,
		Idle,
		Done
	};
	void SetIdleStatus(FTickStackData& StackData, EIdleStatus InStatus);
	void UpdateDisplay(FTickStackData& StackData, bool bForceDisplay);
	FString GetCookSettingsForMemoryLogText() const;
	enum class ECookAction
	{
		Done,			// The cook is complete; no requests remain in any non-idle state
		Request,		// Process the RequestQueue
		Load,			// Process the LoadQueue
		LoadLimited,	// Process the LoadQueue, stopping when loadqueuelength reaches the desired population level
		Save,			// Process the SaveQueue
		SaveLimited,	// Process the SaveQueue, stopping when savequeuelength reaches the desired population level
		Poll,			// Execute pollables which have exceeded their period
		PollIdle,		// Execute pollables which have exceeded their idle period
		KickBuildDependencies, // Find all packages that are build dependencies and request them for cook
		WaitForAsync,	// Sleep for a time slice while we wait for async tasks to complete
		YieldTick,		// Progress is blocked by an async result. Temporarily exit TickMainCookLoop.
	};
	/** Inspect all tasks the scheduler could do and return which one it should do. */
	ECookAction DecideNextCookAction(FTickStackData& StackData);
	/** How many packages are assigned to the CookDirector for saving/loading? Returns 0 if the current process is not a CookCoordinator. */
	int32 NumMultiprocessLocalWorkerAssignments() const;
	/** Execute any existing external callbacks and push any existing external cook requests into new RequestClusters. */
	void PumpExternalRequests(const FCookerTimer& CookerTimer);
	/** Send the PackageData back to request state to create a request cluster, if it has not yet been explored. */
	bool TryCreateRequestCluster(FPackageData& PackageData);
	/** Inspect the next package in the RequestQueue and push it on to its next state. Report the number of PackageDatas that were pushed to load. */
	void PumpRequests(FTickStackData& StackData, int32& OutNumPushed);
	/**
	 * Assign the requests found in PumpRequests; either pushing them to ReadyRequests if SingleProcess Cook or
	 * to CookWorkers if MultiProcess. Input Requests have been sorted by leaf to root load order.
	 */
	void AssignRequests(TArrayView<FPackageData*> Requests, FRequestQueue& RequestQueue,
		TMap<FPackageData*, TArray<FPackageData*>>&& RequestGraph);
	/**
	 * Multiprocess cook: Notify the CookCoordinator that a package it assigned to a worker was demoted
	 * due to e.g. cancelled cook and should be removed from the CookWorker.
	 */
	void NotifyRemovedFromWorker(FPackageData& PackageData);

	/** Load packages in the LoadQueue until it's time to break. Report the number of loads that were pushed to save. */
	void PumpLoads(FTickStackData& StackData, uint32 DesiredQueueLength, int32& OutNumPushed, bool& bOutBusy);

	/**
	 * Load the given PackageData that was in the load queue and send it on to its next state.
	 * Report the number of PackageDatas that were pushed to save (0 or 1)
	 */
	void LoadPackageInQueue(FPackageData& PackageData, uint32& ResultFlags, int32& OutNumPushed);
	/** Mark that the given PackageData failed to load and return it to idle. */
	void RejectPackageToLoad(FPackageData& PackageData, ESuppressCookReason Reason);

	/**
	 * Try to save all packages in the SaveQueue until it's time to break.
	 * Report the number of requests that were completed (either skipped or successfully saved or failed to save)
	 */
	void PumpSaves(FTickStackData& StackData, uint32 DesiredQueueLength, int32& OutNumPushed,
		bool& bOutBusy, int32& OutNumAsyncWorkRetired);
	void PumpRuntimeSaves(FTickStackData& StackData, uint32 DesiredQueueLength, int32& OutNumPushed,
		bool& bOutBusy, int32& OutNumAsyncWorkRetired);
	void PumpBuildDependencySaves(FTickStackData& StackData, uint32 DesiredQueueLength, int32& OutNumPushed,
		bool& bOutBusy, int32& OutNumAsyncWorkRetired);

	/** Find all packages that are build dependencies and request them for cook. */
	void KickBuildDependencies(FTickStackData& StackData);

	/**
	 * Send a fence to CookWorkers, and record its number for use by PumpPhaseTransitionFence. Noop if not
	 * in MPCook or not on Coordinator.
	 */
	void InsertPhaseTransitionFence();
	/**
	 * Check whether the fence inserted by the last InsertPhaseTransitionFence has been passed if it exists.
	 * Return bOutCompleted=true only when the fence does not exist or has been passed.
	 * Noop if not MPCook or not on coordinator; no fence is used and the function sets bOutComplete=true whenever called.
	 */
	void PumpPhaseTransitionFence(bool& bOutComplete);

	/**
	 * Inspect the given package and queue it for saving if necessary.
	 *
	 * @param PackageData	The PackageData to be considered for saving.
	 * @param EdgeType		Is the reference a guessed edge from e.g. AssetRegistry or a confirmed edge from e.g.
	 *                      SavePackage? @see UE::Cook::EDiscoveredEdgeType.
	 */
	void QueueDiscoveredPackage(FPackageData& PackageData, FInstigator&& Instigator,
		FDiscoveredPlatformSet&& ReachablePlatforms, EDiscoveredEdgeType EdgeType,
		EUrgency Urgency, FGenerationHelper* ParentGenerationHelper = nullptr);
	void QueueDiscoveredPackage(FPackageData& PackageData, FInstigator&& Instigator,
		FDiscoveredPlatformSet&& ReachablePlatforms, EDiscoveredEdgeType EdgeType);
	void QueueDiscoveredPackageOnCoordinator(FPackageData& PackageData, FInstigator&& Instigator,
		FDiscoveredPlatformSet&& ReachablePlatforms, EUrgency Urgency);

	/** Called when a package is cancelled and returned to idle. Notifies CookCoordinator when on a CookWorker. */
	void DemoteToIdle(FPackageData& PackageData, ESendFlags SendFlags, ESuppressCookReason Reason);
	/**
	 * Called when a package is sent back to requestcluster for a change in request data. Notifies CookCoordinator when
	 * on a CookWorker.
	 */
	void DemoteToRequest(FPackageData& PackageData, ESendFlags SendFlags, ESuppressCookReason Reason);
	/** Called when a package completes its save and returns to idle. Notifies the CookCoordinator when on a CookWorker. */
	void PromoteToSaveComplete(FPackageData& PackageData, ESendFlags SendFlags);

	/**
	 * Remove all request data about the given platform from any data in the CookDirector.
	 * Called when a platform is removed from the list of session platforms e.g. because it has not been recently
	 * used by CookOnTheFly. Does not modify Cooked platforms.
	 */
	void OnRemoveSessionPlatform(const ITargetPlatform* TargetPlatform, int32 RemovedIndex);
	/** Update structures that have data per platfrom when COTF adds a new SessionPlatform. */
	void OnBeforePlatformAddedToSession(const ITargetPlatform* TargetPlatform);
	void OnPlatformAddedToSession(const ITargetPlatform* TargetPlatform);

	void InitializePollables();
	void PumpPollables(FTickStackData& StackData, bool bIsIdle);
	TRefCountPtr<FPollable> CreatePollableLLM();
	TRefCountPtr<FPollable> CreatePollableLLM_UMR();
	TRefCountPtr<FPollable> CreatePollableTriggerGC();
	void PollGarbageCollection(FTickStackData& StackData);
	void PollQueuedCancel(FTickStackData& StackData);
	void WaitForAsync(FTickStackData& StackData);

public:

	enum ECookOnTheSideResult
	{
		COSR_None					= 0x00000000,
		COSR_CookedMap				= 0x00000001,
		COSR_CookedPackage			= 0x00000002,
		COSR_ErrorLoadingPackage	= 0x00000004,
		COSR_RequiresGC				= 0x00000008,
		COSR_WaitingOnCache			= 0x00000010,
		COSR_MarkedUpKeepPackages	= 0x00000040,
		COSR_RequiresGC_OOM			= 0x00000080,
		COSR_RequiresGC_PackageCount= 0x00000100,
		COSR_RequiresGC_Periodic	= 0x00000200,
		COSR_YieldTick				= 0x00000400,
		COSR_RequiresGC_Soft		= 0x00000800,
		COSR_RequiresGC_IdleTimer   UE_DEPRECATED(5.6, "Use COSR_RequiresGC_Periodic") = 0x40000000,
		COSR_RequiresGC_Soft_OOM	UE_DEPRECATED(5.6, "Use COSR_RequiresGC_Soft or COSR_RequiresGC_Periodic") = 0x80000000,
	};

	struct FCookByTheBookStartupOptions
	{
	public:
		TArray<ITargetPlatform*> TargetPlatforms;
		TArray<FString> CookMaps;
		TArray<FString> CookDirectories;
		TArray<FString> NeverCookDirectories;
		TArray<FString> CookCultures;
		TArray<FString> IniMapSections;
		/** list of packages we should cook, used to specify specific packages to cook */
		TArray<FString> CookPackages;
		ECookByTheBookOptions CookOptions = ECookByTheBookOptions::None;
		FString DLCName;
		FString CreateReleaseVersion;
		FString BasedOnReleaseVersion;
		bool bGenerateStreamingInstallManifests = false;
		bool bGenerateDependenciesForMaps = false;
		/** this is a flag for dlc, will cause the cooker to error if the dlc references engine content */
		bool bErrorOnEngineContentUse = false;
		/** True if CookByTheBook is being run in cooklist mode and will not be loading/saving packages. */
		bool bCookList = false;
	};

	struct FCookOnTheFlyStartupOptions
	{
		static constexpr int32 AnyPort = 0;
		static constexpr int32 DefaultPort = -1;

		/** What port the network file server or the I/O store connection server should bind to */
		int32 Port = DefaultPort;
		/** Whether to save the cooked output to the Zen storage server. */
		bool bZenStore = false;
		/**
		 * Whether the network file server should use a platform-specific communication protocol instead of TCP
		 * (used when bZenStore == false)
		 */
		bool bPlatformProtocol = false;
		/** Target platforms */
		TArray<ITargetPlatform*> TargetPlatforms;
	};

	UE_API virtual ~FCookDirector();

	ECookMode GetCookMode() const { return CurrentCookMode; }
	ECookInitializationFlags GetCookFlags() const { return CookFlags; }

	// ICookInfo interface
	UE_API virtual FInstigator GetInstigator(FName PackageName) const override;
	UE_API virtual TArray<FInstigator> GetInstigatorChain(FName PackageName) const override;
	UE_API virtual ECookType GetCookType() const override;
	UE_API virtual ERequiredReachability GetRequiredReachability() const override;
	UE_API virtual ECookingDLC GetCookingDLC() const override;
	UE_API virtual FString GetDLCName() const override;
	UE_API virtual FString GetBasedOnReleaseVersion() const override;
	UE_API virtual FString GetCreateReleaseVersion() const override;
	UE_API virtual EProcessType GetProcessType() const override;
	UE_API virtual ECookValidationOptions GetCookValidationOptions() const override;
	UE_API virtual bool IsIncremental() const override;
	UE_API virtual TArray<const ITargetPlatform*> GetSessionPlatforms() const override;
	UE_API virtual FString GetCookOutputFolder(const ITargetPlatform* TargetPlatform) const override;
	UE_API virtual FString GetCookMetadataOutputFolder(const ITargetPlatform* TargetPlatform) const override;	
	UE_API virtual const TSet<IPlugin*>* GetEnabledPlugins(const ITargetPlatform* TargetPlatform) const override;
	UE_API virtual ICookedPackageWriter::FCookCapabilities GetCookCapabilities(const ITargetPlatform* TargetPlatform) const override;

	UE_API virtual void RegisterCollector(IMPCollector* Collector,
		EProcessType ProcessType = EProcessType::AllMPCook) override;
	UE_API virtual void UnregisterCollector(IMPCollector* Collector) override;
	UE_API virtual void RegisterArtifact(ICookArtifact* Artifact) override;
	UE_API virtual void UnregisterArtifact(ICookArtifact* Artifact) override;

	UE_API virtual void GetCulturesToCook(TArray<FString>& OutCulturesToCook) const override;
	// End ICookInfo interface

	// UE::PackageWriter::Private::ICookerInterface
	UE_API virtual EPackageWriterResult CookerBeginCacheForCookedPlatformData(
		UE::PackageWriter::Private::FBeginCacheForCookedPlatformDataInfo& Info) override;
	UE_API virtual void RegisterDeterminismHelper(ICookedPackageWriter* PackageWriter, UObject* SourceObject,
		const TRefCountPtr<IDeterminismHelper>& DeterminismHelper) override;
	UE_API virtual bool IsDeterminismDebug() const override;
	UE_API virtual void WriteFileOnCoordinator(const UE::PackageWriter::Private::FWriteFileData& FileData,
		FMD5& AccumulatedHash, const TRefCountPtr<FPackageHashes>& PackageHashes,
		IPackageWriter::EWriteOptions WriteOptions) override;
	UE_API virtual ICookSandbox* GetCookSandbox() override;
	UE_API virtual bool InternalTryReadClassesOfExportsInUnloadedPackage(FName PackageName,
		TMap<FString, FString>& OutObjectPathToClassPath) const override;
	// End UE::PackageWriter::Private::ICookerInterface

	/** Read from disk the class of every export in the given package, for SoftObjectPath NeedsCook calculations. */
	UE_API static bool ReadClassesOfExportsInUnloadedPackage(FName PackageName, TMap<FString, FString>& OutObjectPathToClassPath);

	/** Dumps cooking stats to the log. */
	UE_API void DumpStats();

	/** Initialize *this so that either CookOnTheFly or CookByTheBook can be started and ticked */
	UE_API void Initialize( ECookMode DesiredCookMode, ECookInitializationFlags InCookInitializationFlags,
		const FString& OutputDirectoryOverride = FString() );

	/**
	 * Initialize cook on the fly server
	 *
	 * @param InCookOnTheFlyOptions Cook on the fly startup options
	 *
	 * @return true on success, false otherwise.
	 */
	UE_API bool StartCookOnTheFly(FCookOnTheFlyStartupOptions InCookOnTheFlyOptions);

	/** Shutdown *this from running in CookOnTheFly mode */
	UE_API void ShutdownCookOnTheFly();

	/**
	* Start a cook by the book session
	* Cook on the fly can't run at the same time as cook by the book
	*/
	UE_API void StartCookByTheBook( const FCookByTheBookStartupOptions& CookByTheBookStartupOptions );

	/** Queue a cook by the book cancel (can be called from any thread) */
	UE_API void QueueCancelCookByTheBook();

	/** Cancel the currently running cook by the book (needs to be called from the game thread) */
	UE_API void CancelCookByTheBook();

	/** Connect to the CookCoordinator host, Initialize this FCookDirector, and start the CookWorker session */
	UE_API bool TryInitializeCookWorker();

	/** Log stats for the CookWorker; this is called before the connection to the coordinator is terminated. */
	UE_API void LogCookWorkerStats();

	/** Terminate the CookWorker session */
	UE_API void ShutdownCookAsCookWorker();

	/**
	 * Is the local CookDirector in a cook session in any CookMode?
	 * Used to restrict operations when cooking and reduce cputime when not cooking.
	 */
	UE_API bool IsInSession() const;
	/** Is the local CookDirector in a cook session in CookByTheBook Mode? */
	UE_API bool IsCookByTheBookRunning() const;

	/** Execute class-specific special case cook postloads and reference discovery on a given package. */
	UE_API void PostLoadPackageFixup(FPackageData& PackageData, UPackage* Package);

	/** Execute validation on a loaded source package. */
	UE_API EDataValidationResult ValidateSourcePackage(FPackageData& PackageData, UPackage* Package);

	/** Tick CBTB until it finishes or needs to yield. Should only be called when in CookByTheBook Mode. */
	UE_API uint32 TickCookByTheBook(const float TimeSlice, ETickFlags TickFlags = ETickFlags::None);
	/** Tick COTF until it finishes or needs to yield. Should only be called when in CookOnTheFly Mode. */
	UE_API uint32 TickCookOnTheFly(const float TimeSlice, ETickFlags TickFlags = ETickFlags::None);
	/** Tick CookWorker until it finishes or needs to yield. Should only be called when in CookWorker Mode. */
	UE_API uint32 TickCookWorker();
	/** Log a list of all of the transitively requested packages. */
	UE_API void RunCookList(ECookListOptions CookListOptions);

	/** Clear all the previously cooked data all cook requests from now on will be considered recook requests */
	UE_API void ClearAllCookedData();

	/** Demote PackageDatas in any queue back to Idle, and eliminate pending requests. Used when canceling a cook. */
	UE_API void CancelAllQueues();

	/**
	 * Clear any cached cooked platform data for a platform and call ClearCachedCookedPlatformData on all UObjects.
	 * 
	 * @param TargetPlatform platform to clear all the cached data for
	 */
	UE_API void ClearCachedCookedPlatformDataForPlatform(const ITargetPlatform* TargetPlatform);

	/**
	 * Clear all the previously cooked data for the platform passed in 
	 * 
	 * @param TargetPlatform the platform to clear the cooked packages for
	 */
	UE_API void ClearPlatformCookedData(const ITargetPlatform* TargetPlatform);

	/**
	 * Clear platforms' explored flags for all PackageDatas and optionally clear the cookresult flags.
	 *
	 * @param TargetPlatforms List of pairs with targetplatforms to reset and bool bResetResults indicating whether
	 *        the platform should clear CookResults in addition to clearing IsExplored.
	 */
	UE_API void ResetCook(TConstArrayView<TPair<const ITargetPlatform*, bool>> TargetPlatforms);

	UE_API void TickRequestManager();

	/**
	 * Return whether the tick needs to take any action for the current session. If not, the session is done.
	 * Used for external managers of the cooker to know when to tick it.
	 */
	UE_API bool HasRemainingWork() const;
	UE_API void WaitForRequests(int TimeoutMs);

	UE_API uint32 NumConnections() const;

	/** Is the local CookDirector initialized to run CookByTheBook (find all required packages and cook them)? */
	UE_API bool IsCookByTheBookMode() const;
	/**
	 * Is the CookCoordinator (local CookDirector for SPCook or MPCoordinator, or the remote MPCoordinator for a
	 * CookWorker) initialized to run CookByTheBook?
	 */
	UE_API bool IsCoordinatorCookByTheBook() const;

	/**
	 * Is the local CookDirector using ZenStore (cooked packages are stored in Zen's Cache storage rather
	 * than as loose files on disk)?
	 */
	UE_API bool IsUsingZenStore() const;
	/** Whether the package store keeps the oplog attachments incremental cooks record their dependencies in. */
	UE_API bool HasOplogAttachments() const;
	/** Is the databuild using IoStore (cooked packages will be stored in iostore containers rather than pak files)? */
	UE_API bool IsUsingIoStore() const;

	/**
	 * Is the local CookDirector initialized to run CookOnTheFly (accept connections from game executables,
	 * cook what they ask for)?
	 */
	UE_API bool IsCookOnTheFlyMode() const;
	/**
	 * Is the CookCoordinator (local CookDirector for SPCook or MPCoordinator, or the remote MPCoordinator for a
	 * CookWorker) initialized to run CookOnTheFly?
	 */
	UE_API bool IsCoordinatorCookOnTheFly() const;

	/**
	 * Is the local CookDirector initialized to run as a CookWorker (connect to a Coordinator cooker cooking
	 * CBTB or COTF, cook what it assigns to us)?
	 */
	UE_API bool IsCookWorkerMode() const;

	/** Returns the configured number of packages to process before GC */
	UE_API uint32 GetPackagesPerGC() const;

	/** Returns the configured number of packages to process before partial GC */
	UE_API uint32 GetPackagesPerPartialGC() const;

	/** Returns the configured amount of idle time before forcing a GC */
	UE_API double GetIdleTimeToGC() const;

	UE_DEPRECATED(5.2, "FCookDirector now uses a more complicated private GC scheme; HasExceededMaxMemory is no longer used and returns false")
	bool HasExceededMaxMemory() { return false; }
	UE_API void SetGarbageCollectType(uint32 ResultFlagsFromTick);
	UE_API void ClearGarbageCollectType();

	UE_API void OnCookerStartCollectGarbage(uint32& ResultFlagsFromTick);
	UE_API void OnCookerEndCollectGarbage(uint32& ResultFlagsFromTick);
	UE_API int32 NumLoadedPackages() const;
	UE_API void EvaluateGarbageCollectionResults(bool bWasDueToOOM, bool bWasPartialGC, uint32 ResultFlags,
		int32 NumObjectsBeforeGC, const FPlatformMemoryStats& MemStatsBeforeGC, int32 NumPackagesBeforeGC,
		const FGenericMemoryStats& AllocatorStatsBeforeGC,
		int32 NumObjectsAfterGC, const FPlatformMemoryStats& MemStatsAfterGC, int32 NumPackagesAfterGC,
		const FGenericMemoryStats& AllocatorStatsAfterGC,
		float GCDurationSeconds);
	UE_API bool NeedsDiagnosticSecondGC() const;

	UE_API bool IsStalled();

	/**
	 * RequestPackage to be cooked
	 *
	 * @param StandardFileName FileName of the package in standard format as returned by FPaths::MakeStandardFilename
	 * @param TargetPlatforms The TargetPlatforms we want this package cooked for
	 * @param bForceFrontOfQueue should package go to front of the cook queue (next to be processed) or the end
	 */
	UE_API bool RequestPackage(const FName& StandardFileName, const TArrayView<const ITargetPlatform* const>& TargetPlatforms,
		const bool bForceFrontOfQueue);

	/**
	 * RequestPackage to be cooked
	 * This function can only be called while the cooker is in cook by the book mode
	 *
	 * @param StandardPackageFName name of the package in standard format as returned by FPaths::MakeStandardFilename
	 * @param bForceFrontOfQueue should package go to front of the cook queue (next to be processed) or the end
	 */
	UE_API bool RequestPackage(const FName& StandardPackageFName, const bool bForceFrontOfQueue);


	/**
	 * MaybeMarkPackageAsAlreadyLoaded
	 * Mark the package as already loaded if we have already cooked the package for all requested target platforms
	 * this hints to the objects on load that we don't need to load all our bulk data
	 * 
	 * @param Package to mark as not requiring reload
	 */
	UE_API void MaybeMarkPackageAsAlreadyLoaded(UPackage* Package);

	// Callbacks from UObject globals
	UE_API void PreGarbageCollect();
	UE_API void CookerAddReferencedObjects(FReferenceCollector& Ar);
	UE_API void PostGarbageCollect();

	/** The work the artifacts run in the background, see ICookArtifact. */
	UE_API bool HasArtifactAsyncWork() const;
	UE_API int32 GetNumRemainingArtifactAsyncJobs() const;
	UE_API void ProcessArtifactAsyncResults(float TimeSlice);
	UE_API void OnMachineResourcesChanged(int32 NumCores, int32 NumCoresIncludingHyperthreads);
	UE_API void GetArtifactCookStats(FJsonObject& Stats) const;
	/** Calls Function for the registered artifacts, in registration order. */
	UE_API void ForEachArtifact(TFunctionRef<void(ICookArtifact&)> Function) const;

	/** Print detailed stats from the cook. */
	UE_API void PrintDetailedCookStats();

	/** Is the local CookDirector cooking a DLC plugin rather than a Project+Engine+EmbeddedPlugins? */
	UE_API bool IsCookingDLC() const;

	/** Is the local CookDirector ONLY cooking a DLC plugin, ignoring all references outside the plugin path? */
	UE_API bool IsCookingDLCPluginOnly() const;

private:

	FInstigator GetInstigatorAny(FName PackageName, EReachability Reachability) const;
	bool PumpHasExceededMaxMemory(uint32& OutResultFlags);
	/**
	 * Called after each cooker garbage collection has finished purging. Frees the loader read buffers of packages
	 * that stayed loaded and are not being saved.
	 */
	void ReleaseMemoryAfterGarbageCollect();

	/**
	 * Is the local CookDirector initialized to run in CookOnTheFly AND using the legacy scheduling method
	 * that predates COTF2?
	 */
	bool IsUsingLegacyCookOnTheFlyScheduling() const;

	void BeginCookPackageWriters(FBeginCookContext& BeginContext);
	void BeginCookCoordinator(FBeginCookContext& BeginContext, EStartCookByTheBookCheckPoint Checkpoint);
	/**
	 * Initialization for systems that persist across CookSessions but that are not available during Initialize.
	 * We initialize these as late as possible: at the beginning of the first session, or for CookOnTheFly at the
	 * first cook request.
	 */
	void InitializeAtFirstSession();
	/** Initialize steps that are reexecuted at the beginning of every cook session. */
	void InitializeSession();

	//////////////////////////////////////////////////////////////////////////
	// cook by the book specific functions
	const FCookByTheBookStartupOptions& BlockOnPrebootCookGate(bool& bOutAbortCook,
		const FCookByTheBookStartupOptions& CookByTheBookStartupOptions,
		TOptional<FCookByTheBookStartupOptions>& ModifiedStartupOptions);
	/** Construct the on-stack data for StartCook functions, based on the arguments to StartCookByTheBook */
	FBeginCookContext CreateBeginCookByTheBookContext(const FCookByTheBookStartupOptions& StartupOptions);
	/** Set the PlatformManager's session platforms and finish filling out the BeginContext for StartCookByTheBook */
	void SelectSessionPlatforms(FBeginCookContext& BeginContext);

	/** Calculate the global dependencies hashes for every platform being cooked. This needs to be called after SelectSessionPlatforms.*/
	void CalculateGlobalDependenciesHashes();

	/** CollectFilesToCook and add them as external requests. */
	void GenerateInitialRequests(FBeginCookContext& BeginContext);
	/** If cooking DLC, initialize cooked PackageDatas for all of the packages cooked by the base release. */
	void RecordDLCPackagesFromBaseGame(FBeginCookContext& BeginContext);
	/**
	 * If cooking DLC that skipped load of basegame packages for performance, selectively load the basegame package
	 * list and report which of the PossiblePackages exist in the basegame.
	 */
	void SelectivelyRecordDLCPackagesFromBaseGame(const TSet<FName>& PossiblePackages,
		const ITargetPlatform* TargetPlatform);
	/**
	 * If cooking a DLC plugin only, report as available at runtime the PossiblePackages that are in plugins the DLC
	 * plugin depends on, because those are expected to be cooked by the cooks of those plugins. Plugins that were
	 * enabled in the basegame cook are excluded if the basegame's CookMetadata is available; call
	 * SelectivelyRecordDLCPackagesFromBaseGame for those.
	 */
	void RecordDLCPackagesFromPluginDependencies(const TSet<FName>& PossiblePackages,
		const ITargetPlatform* TargetPlatform);

	void RegisterCookByTheBookDelegates();
	void UnregisterCookByTheBookDelegates();
	/** Return whether Content is Missing from Cook warnings (and related validation) should be collected and logged. */
	bool IsCookImportsCheckerEnabled() const;
	/** Start the collection of Content is Missing from Cook diagnostics for the cook, if applicable. */
	void BeginCookCookImportsChecker(FBeginCookContext& BeginContext);
	/** If enabled, verify the CookImports for the given platform, and (even if not enabled) write its artifacts. */
	void FinalizeCookImportsChecker(const ITargetPlatform* TargetPlatform, ICookedPackageWriter& CookWriter,
		FCookImportsChecker& CookImportsChecker);

	/** Collect all the files which need to be cooked for a cook by the book session */
	void CollectFilesToCook(TArray<FName>& FilesInPath, TMap<FName, FInstigator>& Instigators,
		const TArray<FString>& CookMaps, const TArray<FString>& CookDirectories, 
		const TArray<FString>& IniMapSections, ECookByTheBookOptions FilesToCookFlags,
		const TArrayView<const ITargetPlatform* const>& TargetPlatforms,
		const TMap<FName, TArray<FName>>& GameDefaultObjects);

	/*
	 * Collect filespackages that should not be cooked from ini settings and commandline.
	 * Does not include checking UAssetManager, which has to be queried later
	 * This function is const because it is not always called and should avoid side effects
	 */
	TArray<FName> GetNeverCookPackageNames(TArrayView<const FString> ExtraNeverCookDirectories
		= TArrayView<const FString>()) const;

	/** AddFileToCook add file to cook list */
	void AddFileToCook( TArray<FName>& InOutFilesToCook, TMap<FName, FInstigator>& InOutInstigators,
		const FString &InFilename, const FInstigator& Instigator) const;
	/** AddFileToCook add file to cook list */
	void AddFlexPathToCook(TArray<FName>& InOutFilesToCook, TMap<FName, FInstigator>& InOutInstigators,
		const FString& InFlexPath, const FInstigator& Instigator) const;

	void RegisterValidationCookArtifact();

	/** Called at the end of CookByTheBook to write aggregated data such as AssetRegistry and shaders. */
	void CookByTheBookFinished();
	void CookByTheBookFinishedInternal();
	/** Called at end of cook to display Staged instigators when RequiredReachability is TargetPlatform. */
	void DisplayStagedInstigators();
	/** Called at end of cook: Write which packages were found to be incrementally modified and why. */
	void WriteIncrementallyModifiedDiagnostics();
	bool IsForceNoFilterAssetsFromAssetRegistry();

	/** Clears session-lifetime data from Cooker and CookPackageDatas. */
	void ShutdownCookSession();

	/** Print some stats when finishing or cancelling CookByTheBook */
	void PrintFinishStats();

	/** Build a map of the package dependencies used by each Map Package. */
	TMap<FName, TSet<FName>> BuildMapDependencyGraph(const ITargetPlatform* TargetPlatform);

	/** Write a MapDependencyGraph to a metadata file in the sandbox for the given platform. */
	void WriteMapDependencyGraph(const ITargetPlatform* TargetPlatform, TMap<FName, TSet<FName>>& MapDependencyGraph);

	/** Generates the CachedEditorThumbnails.bin file */
	void GenerateCachedEditorThumbnails();

	void InitializeAllCulturesToCook(TConstArrayView<FString> CookCultures);
	void CompileDLCLocalization(FBeginCookContext& BeginContext);
	/** Find localization dependencies for all packages, used to add required localization files as soft references. */
	void GenerateLocalizationReferences();
	void RegisterLocalizationChunkDataGenerator();

	//////////////////////////////////////////////////////////////////////////
	// cook on the fly specific functions

	/** Construct the on-stack data for StartCook functions, based on the arguments to StartCookOnTheFly */
	FBeginCookContext CreateBeginCookOnTheFlyContext(const FCookOnTheFlyStartupOptions& Options);
	/** Construct the on-stack data for StartCook functions, based on the arguments when adding a COTF platform */
	FBeginCookContext CreateAddPlatformContext(ITargetPlatform* TargetPlatform);
	void GetCookOnTheFlyUnsolicitedFiles(const ITargetPlatform* TargetPlatform, const FString& PlatformName,
		TArray<FString>& UnsolicitedFiles, const FString& Filename, bool bIsCookable);

	//////////////////////////////////////////////////////////////////////////
	// CookWorker specific functions
	/** Start a CookWorker Session */
	void StartCookAsCookWorker();
	/** Construct the on-stack data for StartCook functions, based on the CookWorker's configuration */
	FBeginCookContext CreateCookWorkerContext();
	void CookAsCookWorkerFinished();
	/** Return the best packages to retract and give to other workers -the ones with least effort spent so far. */
	void GetPackagesToRetract(int32 NumToRetract, TArray<FName>& OutRetractionPackages);

	//////////////////////////////////////////////////////////////////////////
	// general functions

	/** Perform any special processing for freshly loaded packages */
	void ProcessUnsolicitedPackages(TArray<FName>* OutDiscoveredPackageNames = nullptr,
		TMap<FName, FInstigator>* OutInstigators = nullptr);

	/**
	 * Loads a package and prepares it for cooking
	 *  this is the same as a normal load but also ensures that the sublevels are loaded if they are streaming sublevels
	 *
	 * @param BuildFilename long package name of the package to load 
	 * @param OutPackage UPackage of the package loaded, non-null on success, may be non-null on failure if
	 *        the UPackage existed but had another failure
	 * @param PreloadReferencer PackageData which references this package and directed us to preload it, or nullptr if
	 *        we're loading it per se because we need to save it.
	 * @return Whether LoadPackage was completely successful and the package can be cooked
	 */
	bool LoadPackageForCooking(FPackageData& PackageData, UPackage*& OutPackage,
		FPackageData* PreloadReferencer = nullptr);

	/**
	 * Read information about the previous cook from disk and set whether the current cook is incremental based on
	 * previous cook, config, and commandline.
	 */
	void LoadBeginCookIncrementalFlags(FBeginCookContext& BeginContext);
	/** const because it is not always calledand should avoid sideeffects */
	void LoadBeginCookIncrementalFlagsLocal(FBeginCookContext& BeginContext);
	/** Initialize the sandbox for a new cook session */
	void BeginCookSandbox(FBeginCookContext& BeginContext);

	/** Set parameters that rely on config settings from startup and don't depend on StartCook* functions. */
	void LoadInitializeConfigSettings(const FString& InOutputDirectoryOverride);
	void SetInitializeConfigSettings(FInitializeConfigSettings&& Settings);
	void ParseCookFilters();
	void ParseCookFilters(const TCHAR* Parameter, const TCHAR* Message, TSet<FName>& OutFilterClasses);

	/** Set parameters that rely on config and CookByTheBook settings. */
	void LoadBeginCookConfigSettings(FBeginCookContext& BeginContext);
	void SetBeginCookConfigSettings(FBeginCookContext& BeginContext, FBeginCookConfigSettings&& Settings);
	void SetNeverCookPackageConfigSettings(FBeginCookContext& BeginContext, FBeginCookConfigSettings& Settings);

	/** Finalize the package store. Behaves differently on Coordinator or Worker, and CookImportsChecker is null on worker. */
	void FinalizePackageStore(const ITargetPlatform* TargetPlatform, const TSet<FName>& CookedPackageNames,
		FCookImportsChecker* CookImportsChecker);
	/**
	 * Calculate which Plugins (and also /Game and /Engine) had packages referenced in the current session,
	 * this is important to know for DLC cooks.
	 */
	void CalculateReferencedPlugins(const ITargetPlatform* TargetPlatform,
		const TSet<FName>& CookedPackageNames, ICookedPackageWriter::FReferencedPluginsInfo& OutReferencedPluginsInfo);
	/** Empties SavePackageContexts and deletes the contents */
	void ClearPackageStoreContexts();

	/**
	 * Some content plugins does not support all target platforms.
	 * Build up a map of unsupported packages per platform that can be checked before saving.
	 * const because it is not always called and should avoid side effects
	 */
	void DiscoverPlatformSpecificNeverCookPackages(
		const TArrayView<const ITargetPlatform* const>& TargetPlatforms, const TArray<FString>& UBTPlatformStrings,
		FBeginCookConfigSettings& Settings) const;

	/**
	 * GetDependentPackages
	 * get package dependencies according to the asset registry
	 * 
	 * @param Packages List of packages to use as the root set for dependency checking
	 * @param Found return value, all objects which package is dependent on
	 */
	void GetDependentPackages( const TSet<UPackage*>& Packages, TSet<FName>& Found);

	/**
	 * GetDependentPackages
	 * get package dependencies according to the asset registry
	 *
	 * @param Root set of packages to use when looking for dependencies
	 * @param FoundPackages list of packages which were found
	 */
	void GetDependentPackages(const TSet<FName>& RootPackages, TSet<FName>& FoundPackages);

	/**
	 * ContainsWorld
	 * use the asset registry to determine if a Package contains a UWorld or ULevel object
	 * 
	 * @param PackageName to return if it contains the a UWorld object or a ULevel
	 * @return true if the Package contains a UWorld or ULevel false otherwise
	 */
	bool ContainsMap(const FName& PackageName) const;

	/**
	 * Prepares save by calling BeginCacheForCookedPlatformData on all UObjects in the package. 
	 * Also splits the package if an object of this package has its class registered to a corresponding 
	 * FRegisteredCookPackageSplitter and an instance of this splitter class returns true ShouldSplitPackage 
	 * for this UObject.
	 *
	 * @param PackageData the PackageData used to gather all uobjects from
	 * @param bIsPrecaching true if called for precaching
	 * @param OutDemotionRequestedReason Value is ESuppressCookReason::NotSuppressed if no suppression is requested,
	 *        or if returned PollStatus is not InComplete. It can be set to a different value, requesting suppression,
	 *        and returned PollStatus will be InComplete. If caller handles demotion, the caller should
	 *        demote the package with the given reason. It is valid to call PrepareSave again later if caller does not
	 *        handle demotion.
	 * @return false if time slice was reached, true if all objects have had BeginCacheForCookedPlatformData called
	 */
	EPollStatus PrepareSave(FPackageData& PackageData, FCookerTimer& Timer,
		bool bPrecaching, ESuppressCookReason& OutDemotionRequestedReason);
	EPollStatus PrepareSaveInternal(FPackageData& PackageData, FCookerTimer& Timer,
		bool bPrecaching, ESuppressCookReason& OutDemotionRequestedReason);
	/** Call BeginCacheForCookedPlatformData on all objects currently found in the PackageData. */
	EPollStatus CallBeginCacheOnObjects(FPackageData& PackageData, UPackage* Package,
		TArray<FCachedObjectInOuter>& Objects, int32& NextIndex, FCookerTimer& Timer);

	/**
	 * Frees all the memory used to call BeginCacheForCookedPlatformData on all the objects in PackageData.
	 * If the calls were incomplete because the PackageData's save was cancelled, handles canceling them and
	 * leaving any required CancelManagers in PendingCookedPlatformDatas
	 * 
	 * @param bCompletedSave If false, data that can not be efficiently recomputed will be preserved to try
	 *        the save again. If true, all data will be wiped.
	 * @param ReleaseSaveReason Why the save data is being released, allows specifying how much to tear down
	 */
	void ReleaseCookedPlatformData(FPackageData& PackageData, EStateChangeReason ReleaseSaveReason,
		EPackageState NewState);

	/** Get the path to the CookSettings file for the given artifact in the output directory for the given platform. */
	FString GetCookSettingsFileName(const ITargetPlatform* TargetPlatform, const FString& ArtifactName) const;
	/** Load the CookSettings configfile for the given ArtifactName from output directory for the given platform. */
	UE_API FConfigFile LoadCookSettings(const ITargetPlatform* TargetPlatform, const FString& ArtifactName);
	/** Save the CookSettings configfile for the given ArtifactName to the output directory for the given platform. */
	void SaveCookSettings(const FConfigFile& ConfigFile, const ITargetPlatform* TargetPlatform, const FString& ArtifactName) const;
	/** Load the global CookSettings written at beginning of cook and rewrite them with CookInProgress flag removed. */
	void ClearCookInProgressFlagFromGlobalCookSettings(const ITargetPlatform* TargetPlatform) const;

	/**
	 * Convert a path to a full sandbox path. Is effected by the cooking dlc settings.
	 * This function should be used instead of calling the FSandbox Sandbox->ConvertToSandboxPath functions.
	 */
	UE_API FString ConvertToFullSandboxPath( const FString &FileName, bool bForWrite = false ) const;
	UE_API FString ConvertToFullSandboxPath( const FString &FileName, bool bForWrite, const FString& PlatformName ) const;

	/**
	 * GetSandboxAssetRegistryFilename
	 * 
	 * @return full path of the asset registry in the sandbox
	 */
	FString GetSandboxAssetRegistryFilename();

	FString GetCookedAssetRegistryFilename(const FString& PlatformName);
	FString GetCookMetadataOutputFolderInternal(const ITargetPlatform* TargetPlatform) const;

	// Return the filename to use for the cook metadata file, adjusted for DLC, sandbox, and platform.
	FString GetCookedCookMetadataFilename(const ITargetPlatform* TargetPlatform);
	void WriteCookMetadata(const ITargetPlatform* InTargetPlatform, uint64 InDevelopmentAssetRegistryHash);
	void WriteReferencedSet(const ITargetPlatform* InTargetPlatform, TArray<FName>&& CookedPackageNames);

	/* @return Full path of the CachedEditorThumbnails.bin file in the sandbox */
	FString GetSandboxCachedEditorThumbnailsFilename();

	/**
	 * Get the sandbox root directory for that platform. Is effected by the CookingDlc settings.
	 * This should be used instead of calling the Sandbox function.
	 */
	UE_API FString GetSandboxDirectory( const FString& PlatformName ) const;

	/* Create the delete-old-cooked-directory helper.*/
	FAsyncIODelete& GetAsyncIODelete();

	/** Is the local CookDirector cooking a Project+Engine+EmbeddedPlugin Patch based on a previous Release? */
	bool IsCookingAgainstFixedBase() const;

	/** Returns whether or not we should populate the Asset Registry using the main game content */
	bool ShouldPopulateFullAssetRegistry() const;

	/**
	 * GetBaseDirectoryForDLC
	 * 
	 * @return return the path to the DLC
	 */
	FString GetBaseDirectoryForDLC() const;

	UE_API FString GetContentDirectoryForDLC() const;

	FString GetMountedAssetPathForDLC() const;

	static FString GetMountedAssetPathForPlugin(const FString& InPluginName);

	UE_API FString GetMetadataDirectory() const;

	/**
	 * Is the local CookDirector cooking a Project+Engine+EmbeddedPlugin Release that can be used as a
	 * base for future DLC or Patches?
	 */
	bool IsCreatingReleaseVersion();

	/** Does the local CookDirector have all flags in InCookFlags set to true? */
	bool IsCookFlagSet( const ECookInitializationFlags& InCookFlags ) const 
	{
		return (CookFlags & InCookFlags) != ECookInitializationFlags::None;
	}

	void RouteBeginCacheForCookedPlatformData(FPackageData& PackageData, UObject* Obj,
		const ITargetPlatform* TargetPlatform, ECachedCookedPlatformDataEvent* ExistingEvent);
	bool RouteIsCachedCookedPlatformDataLoaded(FPackageData& PackageData, UObject* Obj,
		const ITargetPlatform* TargetPlatform, ECachedCookedPlatformDataEvent* ExistingEvent);
	EPackageWriterResult SavePackageBeginCacheForCookedPlatformData(FName PackageName,
		const ITargetPlatform* TargetPlatform, TConstArrayView<UObject*> SaveableObjects, uint32 SaveFlags);

	UE::Tasks::TTask<TSharedPtr<FSaveCookedPackageContext>> SaveCookedPackageAsync(TSharedPtr<FSaveCookedPackageContext> Context);

	/** Cook (save) a package and process the results */
	void SaveCookedPackage(FSaveCookedPackageContext& Context);
	/** Commit the data that the cook records about a package, without saving a cooked package for it. */
	void CommitUncookedPackage(FSaveCookedPackageContext& Context);
	/** Helper for package saves using ExternalActors: record ExternalActors for incremental builds. */
	void RecordExternalActorDependencies(TConstArrayView<FName> ExternalActorDependencies);

	/** Create sandbox file in directory using current settings supplied */
	void CreateSandboxFile(FBeginCookContext& BeginContext);
	/** Gets the output directory respecting any command line overrides */
	FString GetOutputDirectoryOverride(FBeginCookContext& BeginContext) const;

	/**
	 * Populate cooked packages from the PackageWriter's previous manifest and assetregistry of cooked output.
	 * Delete any out of date packages from the PackageWriter's manifest.
	 */
	void PopulateCookedPackages(const TConstArrayView<const ITargetPlatform*> TargetPlatforms);

	/** Waits for the AssetRegistry to complete so that we know any missing assets are missing on disk */
	void BlockOnAssetRegistry(TConstArrayView<FString> CommandlinePackages);
	/** Waits for initial loading to complete so we can identify which packages are startup packages. */
	void BlockOnStartupPackages();

	/** Construct or refresh-for-filechanges the platform-specific asset registry for the given platforms */
	void RefreshPlatformAssetRegistries(const TArrayView<const ITargetPlatform* const>& TargetPlatforms);

	/** Generates long package names for all files to be cooked */
	void GenerateLongPackageNames(TArray<FName>& FilesInPath, TMap<FName, FInstigator>& Instigators);

	/** Generate the list of cook-time-created packages created by the generator package. */
	EPollStatus QueueGeneratedPackages(FGenerationHelper& GenerationHelper,
		FPackageData& PackageData);
	/** Run additional steps in PrepareSave required when the package is a Generator or a GeneratedPackage. */
	EPollStatus PrepareSaveGenerationPackage(FGenerationHelper& GenerationHelper,
		FPackageData& PackageData, FCookerTimer& Timer, bool bPrecaching);
	/**
	 * Call BeginCacheForCookedPlatformData on objects the CookPackageSplitter plans to move
	 * into its main UPackage.
	 */
	EPollStatus BeginCacheObjectsToMove(FGenerationHelper& GenerationHelper,
		FCookGenerationInfo& Info, FCookerTimer& Timer,
		TArray<ICookPackageSplitter::FGeneratedPackageForPopulate>& GeneratedPackagesForPopulate);
	/** Call the CookPackageSplitter's PreSaveGeneratorPackage to create/move objects into its main UPackage. */
	EPollStatus PreSaveGeneratorPackage(FPackageData& PackageData,
		FGenerationHelper& GenerationHelper, FCookGenerationInfo& Info,
		TArray<ICookPackageSplitter::FGeneratedPackageForPopulate>& GeneratedPackagesForPopulate);
	/** Construct the list of generated packages that is required for some CookPackageSplitter interface calls. */
	bool TryConstructGeneratedPackagesForPopulate(FPackageData& PackageData,
		FGenerationHelper& GenerationHelper,
		TArray<ICookPackageSplitter::FGeneratedPackageForPopulate>& GeneratedPackagesForPopulate);
	/**
	 * Call BeginCacheForCookedPlatformData on any undeclared objects in the CookPackageSplitter's main UPackage
	 * after the move.
	 */
	EPollStatus BeginCachePostMove(FGenerationHelper& GenerationHelper,
		FCookGenerationInfo& Info, FCookerTimer& Timer);

	/** Try calling the CookPackageSplitter's PreSave hook on the package. */
	EPollStatus TryPreSaveGeneratedPackage(FGenerationHelper& GenerationHelper,
		FCookGenerationInfo& GeneratedInfo);

	ICookArtifactView& FindOrCreateCookArtifactReader(const ITargetPlatform* TargetPlatform);
	const ICookArtifactView* FindCookArtifactReader(const ITargetPlatform* TargetPlatform) const;
	UE_API ICookedPackageWriter& FindOrCreatePackageWriter(const ITargetPlatform* TargetPlatform);
	const ICookedPackageWriter* FindPackageWriter(const ITargetPlatform* TargetPlatform) const;
	void FindOrCreateSaveContexts(TConstArrayView<const ITargetPlatform*> TargetPlatforms);
	UE_API FCookSavePackageContext& FindOrCreateSaveContext(const ITargetPlatform* TargetPlatform);
	UE_API FCookSavePackageContext* FindSaveContext(const ITargetPlatform* TargetPlatform);
	UE_API const FCookSavePackageContext* FindSaveContext(const ITargetPlatform* TargetPlatform) const;
	/** Allocate a new FCookSavePackageContext and ICookedPackageWriter for the given platform. */
	FCookSavePackageContext* CreateSaveContext(const ITargetPlatform* TargetPlatform);

	// Hooks for diagnostics
	void DebugRecordDiscoveredPackageFromCallstack(FName DependencyName, FName ReferencerName,
		const FInstigator& Instigator);
	void DebugRecordDiscoveredPackage(FPackageData& DependencyData, FPackageData& ReferencerData,
		const FInstigator& Instigator);
	void DebugRecordCompletedPackage(FPackageData& PackageData);

	// Hooks for public events
	void BroadcastCookStarted();
	void BroadcastCookFinished();

	/** Returns the current Phase of the cook; this is separate axis of behavior from CookMode. @see ECookPhase. */
	ECookPhase GetCookPhase() const;
	/** Sets the current phase of the cook to the TargetPhase, and updates per-state data. */
	void SetCookPhase(ECookPhase TargetPhase);

	/** Clear temporary data that is allocated during GarbageCollect for use by AddReferencedObjects and PostGC evaluation. */
	void ClearGCData();

	/** Callback from ZenWriter on the coordinator when the (usually async) commit of a package has finished. */
	void OnOplogCommitComplete(const UE::PackageStoreWriter::FCommitEventArgs& EventArgs);

	/**
	 * Queue for discovery/reachability the list of references reported during the cook save of a package, and
	 * cache them in the RuntimeDependencyCache.
	 */
	void ReportCookedRuntimeReferencesOnCoordinator(FPackageData& Referencer,
		const ITargetPlatform* TargetPlatform,
		TArray<TPair<FPackageData*, EInstigator>>&& RuntimeReferences);
	/** Apply the commit completions collected since the last tick to the RuntimeDependencyCache. */
	void PumpAsyncCommitCompletes();

	/**
	 * Modify Reachability that is being applied to a PackageData based on RequiredReachability settings; expand
	 * it to include bits that are automatically applied for more permissive RequiredReachabilities.
	 */
	void ExpandAppliedReachabilityForPermissiveCooks(EReachability& InOutReachability);

	uint32		StatLoadedPackageCount = 0;
	uint32		StatSavedPackageCount = 0;
	int32		PackageDataFromOtherCooksNum = 0;
	FStatHistoryInt NumObjectsHistory;
	FStatHistoryInt NumPackagesHistory;
	FStatHistoryInt VirtualMemoryHistory;

	// Diagnostics for ERequiredReachability::TargetPlatform cooks
	int32 RuntimeDependencyCacheUsedNum = 0;
	int32 RuntimeDependencyCacheUsedFromCacheNum = 0;
	int32 RuntimeDependencyCacheUsedFromOplogNum = 0;
	int32 RuntimeDependencyCacheUsedMissingNum = 0;

	/** Classes (and all subclasses) that were listed as the only classes that should be cooked in the filter settings. */
	TSet<FName> CookFilterIncludedClasses;
	/** Classes (and all subclasses) that were listed as the only asset classes that should be cooked in the filter settings. */
	TSet<FName> CookFilterIncludedAssetClasses;
	/** Packages that were requested on commandline as -forcerecook */
	TSet<FName> ForceRecookPackages;
	/**
	 * Test functionality from -cook.debug.forcerecookchance=<float>: the probability in [0,1] that an incremental cook
	 * marks a package as incrementally modified even if it is unmodified.
	 */
	float ForceRecookChance = 0.f;

	ELogVerbosity::Type CookerIdleWarningSeverity = ELogVerbosity::Warning;
	ELogVerbosity::Type UnexpectedLoadWarningSeverity = ELogVerbosity::Warning;
	EMPCookGeneratorSplit MPCookGeneratorSplit = EMPCookGeneratorSplit::AnyWorker;
	/** Config value that specifies what kind of references are followed to decide what gets cooked. */
	ERequiredReachability RequiredReachability = ERequiredReachability::UsedInGame;
	/** True when PumpLoads has detected it is blocked on async work and CookDirector should do work elsewhere. */
	bool bLoadBusy = false;
	/** True when PumpSaves has detected it is blocked on async work and CookDirector should do work elsewhere. */
	bool bSaveBusy = false;
	/** We need to track whether the compiler has been inactive for a long time before issuing a warning about it. */
	bool bShaderCompilerWasActiveOnPreviousBusyReport = true;
	/**
	 * After cooking all requested packages in CookByTheBook we need to search for any build dependencies and request them
	 * for commit as build dependencies. This bool records whether we have done that for the current session.
	 */
	bool bKickedBuildDependencies = false;
	/**
	 * If preloading is enabled, we call TryPreload until it returns true before sending the package to LoadReady,
	 * otherwise we skip TryPreload and it goes immediately.
	 */
	bool bPreloadingEnabled = false;
	/**
	 * Whether we record the dependencies of each cooked package and store them, with the TargetDomainKey hash
	 * calculated from them, in the oplog. A later cook can cook incrementally only from results that have this data;
	 * it decides that a package is already cooked when its TargetDomainKey hash is unchanged.
	 *
	 * False when the PackageWriter cannot store the data, or when turned off by commandline to improve performance.
	 * Packages are never incrementally skipped when it is false; see FPlatformData::bAllowIncrementalResults.
	 */
	bool bDependencyTrackingEnabled = true;
	bool bCookIncrementalAllowAllClasses = false;
	bool bRuntimeDependenciesDebug = false;
	bool bIncrementallyModifiedDiagnostics = false;
	bool bFirstCookInThisProcessInitialized = false;
	bool bFirstCookInThisProcess = true;
	bool bImportBehaviorCallbackInstalled = false;
	/** True if a session is started for any mode. If started, then we have at least one TargetPlatform specified. */
	bool bSessionRunning = false;
	/** Whether we're using ZenStore for storage of cook results. If false, we are using LooseCookedPackageWriter. */
	bool bZenStore = false;
	/** Multithreaded synchronization of Pollables, accessible only inside PollablesLock. */
	bool bPollablesInTick = false;
	/** True if we're running cooklist; tweak output */
	bool bCookListMode = false;
	/**
	 * True if we want to randomize cook order, for robustness validation or to avoid encountering the same DDC
	 * build jobs when multiple machines are cooking at the same time.
	 */
	bool bRandomizeCookOrder = false;
	/** True if commandline arguments specified that we suppress the cook of packages based on filter criteria. */
	bool bCookFilter = false;
	/** True if experimental optimizations for fast startup should be used. */
	bool bCookFastStartup = false;
	/**
	 * Experimental feature to correctly invoke the BeginCacheForCookedPlatformData contracts for
	 * objects created by PreSave
	 */
	bool bCallIsCachedOnSaveCreatedObjects = false;
	/** Whether to skip saving packages that are cooked. When true, the cook will only load and process packages but not write them to disk */
	bool bSkipSave = false;
	/** Whether cooked packages should store extra data to debug indeterminism. */
	bool bDeterminismDebug = false;
	/**
	 * True (on CookWorkers and CookCoordinator) if and only if commandline requested CookingDLCBaseGamePlugin. Only used during DLCCooks,
	 * and exposed to system-specific code to e.g. do different validation based on whether the DLC will be welded into the base game or
	 * released separately.
	 */
	bool bCookingDLCBaseGamePlugin = false;
	/** Timers for tracking how long we have been busy, to manage retries and warnings of deadlock */
	double SaveBusyStartTimeSeconds = MAX_flt;
	double SaveBusyRetryTimeSeconds = MAX_flt;
	double SaveBusyWarnTimeSeconds = MAX_flt;
	double LoadBusyStartTimeSeconds = MAX_flt;
	double LoadBusyRetryTimeSeconds = MAX_flt;
	double LoadBusyWarnTimeSeconds = MAX_flt;
	/** Tracking for the ticking of tickable cook objects */
	double LastCookableObjectTickTime = 0.;
	bool bCookImportsCheckerEnabled = true;

	/**
	 * Number of packages requested in CookByTheBook, set to 0 in other modes. Used to inform heuristics such as
	 * number of cookworkers.
	 */
	int32 InitialRequestCount = 0;

	// These structs are TUniquePtr rather than inline members so we can keep their headers private.
	// See class header comments for their purpose.
	TUniquePtr<FPackageTracker> PackageTracker;
	TUniquePtr<FPackageDatas> PackageDatas;
	TUniquePtr<IWorkerRequests> WorkerRequests;
	TUniquePtr<FBuildDefinitions> BuildDefinitions;
	TUniquePtr<FCookCoordinator> Coordinator;
	TUniquePtr<FCookWorkerClient> CookWorkerClient;
	TUniquePtr<FLayeredCookArtifactView> AllContextArtifactReader;
	TSharedPtr<FLooseFilesCookArtifactView> SharedLooseFilesCookArtifactReader;
	TUniquePtr<FCookGCDiagnosticContext> GCDiagnosticContext;
	TUniquePtr<ILogHandler> LogHandler;
	// These structs are TUniquePtr both for implementation hiding and because they are only sometimes needed.
	TUniquePtr<FIncrementallyModifiedDiagnostics> IncrementallyModifiedDiagnostics;
	TUniquePtr<FRuntimeDependencyCache> RuntimeDependencyCache;

	TArray<FCookSavePackageContext*> SavePackageContexts;
	/**
	 * Objects that were collected during the single-threaded PreGarbageCollect callback and that should be reported
	 * as referenced in CookerAddReferencedObjects.
	 */
	TArray<TObjectPtr<UObject>> GCKeepObjects;
	/** Used during garbagecolletion: a flat array of all the elements in UPackage::SoftGCPackageToObjectList arrayviews. */
	TArray<UObject*> SoftGCPackageToObjectListBuffer;
	/** Packages that were expected to be freed by the last Soft GC and we expect not to load again. */
	TSet<FName> ExpectedFreedPackageNames;
	/** The set of package data currently being saved and not in the queue. Used by GC. */
	TSet<FPackageData*> SavingPackageData;
	/** Helper struct for running cooking in diagnostic modes */
	TUniquePtr<FDiffModeUtils> DiffModeHelper;

	TRefCountPtr<IMPCollector> ConfigCollector;

	/** Override for the platform-dependent base device profile used for cooking, parsed from the commandline (-DeviceProfile=) */
	FName OverrideDeviceProfileName;

	/** Override for Cook.CVarControl, parsed from the commandline (-CookCVarControl=) */
	int32 OverrideCookCVarControl = -1;

	TArray<TRefCountPtr<ICookArtifact>> CookArtifacts;
	FGlobalCookArtifact* GlobalArtifact = nullptr;
	FValidationCookArtifact* ValidationArtifact = nullptr;

	/**
	 * Heap of Pollables to tick, ordered by NextTimeSeconds.
	 * Only accessible by PumpPollables when bPollablesInTick==true, can be accessed outside of PollablesLock.
	 * or elsewhere when bPollablesInTick==false, must be accessed inside PollablesLock.
	 */
	TArray<FPollableQueueKey> Pollables;
	/**
	 * List of pollables that were triggered during PumpPollables and need to be updated when the Pump is done.
	 * Accessible only inside PollablesLock.
	 */
	TArray<FPollableQueueKey> PollablesDeferredTriggers;
	/** Together with bPollablesInTick, provides a lock around Pollables. */
	FCriticalSection PollablesLock;
	TRefCountPtr<FPollable> QueuedCancelPollable;
	TRefCountPtr<FPollable> CoordinatorPollable;
	double PollNextTimeSeconds = 0.;
	double PollNextTimeIdleSeconds = 0.;
	double IdleStatusStartTime = 0.0;
	double IdleStatusLastReportTime = 0.0;
	uint32 CookedPackageCountSinceLastGC = 0;
	float WaitForAsyncSleepSeconds = 0.0f;
	float DisplayUpdatePeriodSeconds = 0.0f;
	int32 PhaseTransitionFence = -1;
	EIdleStatus IdleStatus = EIdleStatus::Done;

	TUniquePtr<FStallDetector> StallDetector;

	/** Lock and storage for asynchronous commit completions; these are used to update the RuntimeDependencyCache. */
	FCriticalSection AsyncCommitCompleteLock;
	TArray<TPair<FName, FName>> AsyncCommitCompleteReports;

	friend FAssetRegistryGenerator;
	friend FCookImportsChecker;
	friend FDiffPackageWriter;
	friend FIncrementalValidatePackageWriter;
	friend FAssetRegistryMPCollector;
	friend FBaseGameAssetRegistry;
	friend FBeginCookConfigSettings;
	friend FCookCoordinator;
	friend FCookGCDiagnosticContext;
	friend FCookGenerationInfo;
	friend FCookInternalsAccess;
	friend FCookSavePackageContext;
	friend FCookWorkerClient;
	friend FCookWorkerServer;
	friend FGenerationHelper;
	friend FGlobalCookArtifact;
	friend FInitializeConfigSettings;
	friend FLogHandler;
	friend FPackageData;
	friend FPackageDatas;
	friend FPackagePlatformData;
	friend FPackagePreloader;
	friend FPackageTracker;
	friend FPackageWriterMPCollector;
	friend FPendingCookedPlatformData;
	friend FPlatformManager;
	friend FRequestCluster;
	friend FSaveCookedPackageContext;
	friend FScopeFindCookReferences;
	friend FSoftGCHistory;
	friend FWorkerRequestsLocal;
	friend FWorkerRequestsRemote;
};

/**
 * Public function for systems that track dependencies for the cooker and need to disable the tracking as early as
 * possible for performance when commandline or config settings disable CookIncremental dependency tracking. If this
 * function returns false, systems can turn off dependency tracking or reporting to the cooker.
 */
UE_API bool IsDependencyTrackingEnabled();

}

#undef UE_API
