// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "LaunchLoop.h"
#include "LaunchEngineLoop.h"

#include "AutoRTFM/AutoRTFMUE.h"
#include "BuildSettings.h"
#include "HAL/PlatformStackWalk.h"
#include "HAL/PlatformOutputDevices.h"
#include "HAL/LowLevelMemTracker.h"
#include "HAL/MallocFrameProfiler.h"
#include "Misc/MessageDialog.h"
#include "Misc/ScopedSlowTask.h"
#include "Misc/QueuedThreadPool.h"
#include "Misc/QueuedThreadPoolWrapper.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformAffinity.h"
#include "HAL/PlatformAtomics.h"
#include "HAL/DiskUtilizationTracker.h"
#if WITH_APPLICATION_CORE
#include "HAL/InputThread.h"
#endif
#include "Misc/FileHelper.h"
#include "Internationalization/TextLocalizationManagerGlobals.h"
#include "Logging/LogSuppressionInterface.h"
#include "Logging/StructuredLog.h"
#include "Async/TaskGraphInterfaces.h"
#include "Async/Fundamental/Scheduler.h"
#include "MemPro/MemProProfiler.h"
#include "Misc/AsciiSet.h"
#include "Misc/TimeGuard.h"
#include "Misc/Paths.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/CoreMisc.h"
#include "Misc/ConfigUtilities.h"
#include "Misc/OutputDeviceHelper.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/CommandLineStartup.h"
#include "Misc/App.h"
#include "Misc/OutputDeviceConsole.h"
#include "Misc/OutputDeviceStdOut.h"
#include "Misc/ScopeExit.h"
#include "Misc/StringBuilder.h"
#include "Misc/TrackedActivity.h"
#include "HAL/PlatformFileManager.h"
#include "HAL/PlatformMemoryHelpers.h"
#include "HAL/FileManagerGeneric.h"
#include "HAL/ExceptionHandling.h"
#include "HAL/IPlatformFileManagedStorageWrapper.h"
#include "Serialization/CompactBinary.h"
#include "Serialization/CompactBinarySerialization.h"
#include "Serialization/CompactBinaryWriter.h"
#include "Stats/StatsSystem.h"
#include "Stats/ThreadIdleStats.h"
#include "Tasks/TaskTiming.h"
#include "Trace/Trace.inl"
#include "ProfilingDebugging/TraceAuxiliary.h"
#include "ProfilingDebugging/CsvProfiler.h"
#include "ProfilingDebugging/BootProfiling.h"
#if WITH_ENGINE
#include "HAL/PlatformSplash.h"
#include "RenderTimer.h"
#include "SceneInterface.h"
#include "StereoRenderUtils.h"
#include "DataDrivenShaderPlatformInfo.h"
#endif
#if WITH_APPLICATION_CORE
#include "HAL/PlatformApplicationMisc.h"
#endif
#include "HAL/ThreadManager.h"
#include "ProfilingDebugging/ExternalProfiler.h"
#include "ProfilingDebugging/StallDetector.h"
#include "Containers/StringView.h"
#include "Containers/Ticker.h"

#include "Interfaces/IPluginManager.h"
#include "ProjectDescriptor.h"
#include "Interfaces/IProjectManager.h"
#include "ProjectStartup.h"
#include "Misc/EngineVersion.h"

#include "Misc/CoreDelegates.h"
#include "Misc/DelayedAutoRegister.h"
#include "Modules/ModuleManager.h"
#include "Runtime/Launch/Resources/Version.h"
#include "Modules/BuildVersion.h"
#include "UObject/DevObjectVersion.h"
#include "HAL/ThreadHeartBeat.h"

#include "Misc/NetworkVersion.h"
#include "Templates/UniquePtr.h"

#include "Compression/OodleDataCompression.h"
#include "Misc/Compression.h"

#if !(IS_PROGRAM || WITH_EDITOR)
#include "IPlatformFilePak.h"
#endif

#ifndef USE_IO_DISPATCHER
#define USE_IO_DISPATCHER (WITH_ENGINE || WITH_IOSTORE_IN_EDITOR || !(IS_PROGRAM || WITH_EDITOR))
#endif
#if USE_IO_DISPATCHER
#include "IO/IoDispatcher.h"
#endif

#if !defined(UE_WITH_IOSTOREONDEMAND)
#define UE_WITH_IOSTOREONDEMAND 0
#endif

// Comes from DownlinkBandwidthAllocator through Engine; programs that include this file without Engine don't get it
#if !defined(UE_USE_DOWNLINK_BANDWIDTH_TOOLS)
#define UE_USE_DOWNLINK_BANDWIDTH_TOOLS 0
#endif

#include "MainLoopFrame.h"

#if WITH_COREUOBJECT
	#include "UObject/CoreRedirects.h"
	#include "Internationalization/PackageLocalizationManager.h"
	#include "Misc/PackageName.h"
	#include "UObject/UObjectHash.h"
	#include "UObject/Package.h"
	#include "UObject/Linker.h"
	#include "UObject/LinkerLoad.h"
	#include "UObject/PackageResourceManager.h"
	#include "UObject/UObjectBase.h"
	#include "VerseVM/VVMVerse.h"

	#if WITH_VERSE_VM || defined(__INTELLISENSE__)
		#include "VerseVM/VVMWriteBarrier.h"
	#endif
#endif

#if WITH_EDITOR
	#include "Blueprint/BlueprintSupport.h"
#if WITH_ENGINE
	#include "Styling/AppStyle.h"
#endif// WITH_ENGINE
	#include "Misc/RemoteConfigIni.h"
#if WITH_ENGINE
	#include "EditorCommandLineUtils.h"
	#include "Input/Reply.h"
	#include "Styling/CoreStyle.h"
	#include "RenderingThread.h"
	#include "RenderDeferredCleanup.h"
	#include "Editor/EditorEngine.h"
	#include "UnrealEdMisc.h"
	#include "UnrealEdGlobals.h"
	#include "UObject/StrongObjectPtr.h"
	#include "Editor/UnrealEdEngine.h"
	#include "Settings/EditorExperimentalSettings.h"
#endif// WITH_ENGINE
	#include "Serialization/BulkDataRegistry.h"
	#include "Virtualization/VirtualizationSystem.h"
#if WITH_ENGINE
	#include "AnimationUtils.h"
#endif// WITH_ENGINE
	#include "UObject/ICookInfo.h"

	#if PLATFORM_WINDOWS
		#include "Windows/AllowWindowsPlatformTypes.h"
			#include <objbase.h>
		#include "Windows/HideWindowsPlatformTypes.h"
		#include "Windows/WindowsPlatformPerfCounters.h"
	#endif
#endif //WITH_EDITOR

#if WITH_ENGINE
	#include "AssetCompilingManager.h"
	#include "Engine/GameEngine.h"
	#include "Engine/GameViewportClient.h"
	#include "StateStream/StateStreamGameInterface.h"
	#include "UnrealClient.h"
	#include "Engine/LocalPlayer.h"
	#include "GameFramework/PlayerController.h"
	#include "GameFramework/GameUserSettings.h"
	#include "Features/IModularFeatures.h"
	#include "GameFramework/WorldSettings.h"
	#include "SystemSettings.h"
	#include "EngineStats.h"
	#include "EngineGlobals.h"
	#include "AudioThread.h"
	#include "AudioDeviceManager.h"
#if !UE_BUILD_SHIPPING
	#include "IAutomationControllerModule.h"
#endif // !UE_BUILD_SHIPPING
#if WITH_EDITORONLY_DATA
	#include "DerivedDataBuild.h"
	#include "DerivedDataCache.h"
#endif // WITH_EDITORONLY_DATA
	#include "MaterialShaderQualitySettings.h"
	#include "Serialization/DerivedData.h"
	#include "ShaderCompiler.h"
	#include "DistanceFieldAtlas.h"
	#include "MeshCardBuild.h"
	#include "GlobalShader.h"
	#include "ShaderCodeLibrary.h"
	#include "Materials/MaterialInterface.h"
	#include "TextureResource.h"
	#include "Engine/Texture2D.h"
	#include "Internationalization/StringTable.h"
	#include "SceneUtils.h"
	#include "PhysicsPublic.h"
	#include "PlatformFeatures.h"
	#include "DeviceProfiles/DeviceProfileManager.h"
	#include "Commandlets/Commandlet.h"
	#include "EngineService.h"
	#include "TraceService.h"
	#include "ContentStreaming.h"
	#include "HighResScreenshot.h"
	#include "Misc/HotReloadInterface.h"
	#include "ISessionServicesModule.h"
	#include "Net/OnlineEngineInterface.h"
	#include "Internationalization/EnginePackageLocalizationCache.h"
	#include "Rendering/SlateRenderer.h"
	#include "RenderFrame.h"
	#include "RenderFrameBoundary.h"
	#include "Layout/WidgetPath.h"
	#include "Framework/Application/SlateApplication.h"
	#include "IMessagingModule.h"
	#include "Engine/DemoNetDriver.h"
	#include "LongGPUTask.h"
	#include "RenderUtils.h"
	#include "DynamicResolutionState.h"
	#include "EngineModule.h"
	#include "DumpGPU.h"
	#include "PSOPrecacheMaterial.h"
	
#if !UE_SERVER
	#include "AppMediaTimeSource.h"
	#include "IHeadMountedDisplayModule.h"
	#include "IMediaModule.h"
	#include "HeadMountedDisplay.h"
	#include "MRMeshModule.h"
	#include "Interfaces/ISlateRHIRendererModule.h"
	#include "Interfaces/ISlateNullRendererModule.h"
	#include "EngineFontServices.h"
#endif

	#include "MoviePlayer.h"
	#include "MoviePlayerProxy.h"
	#include "PreLoadScreenManager.h"
	#include "InstallBundleManagerInterface.h"

	#include "ShaderPipelineCache.h"

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
	#include "ProfileVisualizerModule.h"
#endif

#if WITH_AUTOMATION_WORKER
	#include "IAutomationWorkerModule.h"
#endif

#if WITH_ODSC
	#include "ODSC/ODSCManager.h"
#endif
#endif  //WITH_ENGINE

#include "Misc/EmbeddedCommunication.h"

#if WITH_ENGINE
	#include "Tests/RHIUnitTests.h"
#endif

class FSlateRenderer;
class SViewport;
class IPlatformFile;
class FExternalProfiler;
class FFeedbackContext;

#if WITH_EDITOR && WITH_ENGINE
	#include "FeedbackContextEditor.h"
	static FFeedbackContextEditor UnrealEdWarn;
#endif	// WITH_EDITOR

#if UE_EDITOR
	#include "DesktopPlatformModule.h"
	#include "TargetReceipt.h"
#endif

#define LOCTEXT_NAMESPACE "LaunchEngineLoop"

#if PLATFORM_WINDOWS
	#include "Windows/AllowWindowsPlatformTypes.h"
	#include <ObjBase.h>
	#include "Windows/HideWindowsPlatformTypes.h"
	#include <DbgHelp.h>
#endif

#if WITH_ENGINE
	#include "EngineDefines.h"
	#if ENABLE_VISUAL_LOG
		#include "VisualLogger/VisualLogger.h"
	#endif
	#include "FramePro/FrameProProfiler.h"
#endif

#if defined(WITH_LAUNCHERCHECK) && WITH_LAUNCHERCHECK
	#include "ILauncherCheckModule.h"
#endif
#include "String/ParseTokens.h"

#if WITH_COREUOBJECT
	#ifndef USE_LOCALIZED_PACKAGE_CACHE
		#define USE_LOCALIZED_PACKAGE_CACHE 1
	#endif
#else
	#define USE_LOCALIZED_PACKAGE_CACHE 0
#endif

#if WITH_ENGINE
	CSV_DECLARE_CATEGORY_MODULE_EXTERN(CORE_API, Basic);
#endif

#ifndef WITH_CONFIG_PATCHING
#define WITH_CONFIG_PATCHING 0
#endif

#if WITH_APPLICATION_CORE && (PLATFORM_IOS || PLATFORM_TVOS)
#include "IOS/IOSAppDelegate.h"
#endif

#ifndef UE_MERGED_MODULES
#define UE_MERGED_MODULES 0
#endif

#if CPUPROFILERTRACE_ENABLED
UE_TRACE_EVENT_BEGIN(Cpu, Frame, NoSync)
	UE_TRACE_EVENT_FIELD(UE::Trace::WideString, Name)
UE_TRACE_EVENT_END()
#endif // CPUPROFILERTRACE_ENABLED

#if ENABLE_NAMED_EVENTS
// Different levels of color for scoped named events 
static const FColor FrameColor = FColor::Red;
static const FColor SystemColor = FColor::Orange;
static const FColor CoreDelegatesColor = FColor::Cyan;
#endif // ENABLE_NAMED_EVENTS

bool GIsConsoleExecutable = false;

// Never destroyed: a process that leaves without EngineExit must not run exit steps at static destruction.
UE::MainLoop::FLoop& GLaunchLoop = *new UE::MainLoop::FLoop(*new UE::MainLoop::FContext);

// Exits the game/editor if any of the specified phrases appears in the log output
class FOutputDeviceTestExit : public FOutputDevice
{
	TArray<FString> ExitPhrases;
	FString* FoundExitPhrase = nullptr;
public:
	FOutputDeviceTestExit(TArray<FString>&& InExitPhrases)
		: ExitPhrases(InExitPhrases)
	{
	}
	virtual ~FOutputDeviceTestExit()
	{
	}
	bool RequestExit() { return !IsEngineExitRequested() && FoundExitPhrase; }
	FString RequestExitPhrase() { return FoundExitPhrase ? *FoundExitPhrase : FString(); }
	virtual void Serialize(const TCHAR* V, ELogVerbosity::Type Verbosity, const class FName& Category) override
	{
		if (FoundExitPhrase || IsEngineExitRequested())
		{
			return;
		}

		for (auto& Phrase : ExitPhrases)
		{
			// look for the exit phrase, but ignore the output of the actual commandline string
			if (FCString::Stristr(V, *Phrase) && !FCString::Stristr(V, TEXT("-testexit=")))
			{
				FoundExitPhrase = &Phrase;
				break;
			}
		}
	}
};

static TUniquePtr<FOutputDeviceTestExit> GScopedTestExit;

void LaunchAddTestExit(TArray<FString>&& ExitPhrases)
{
	GScopedTestExit = MakeUnique<FOutputDeviceTestExit>(MoveTemp(ExitPhrases));
	GLog->AddOutputDevice(GScopedTestExit.Get());
}

void LaunchCheckTestExit()
{
#if !UE_BUILD_SHIPPING
	if (GScopedTestExit.IsValid() && GScopedTestExit->RequestExit())
	{
		UE_LOGF(LogExit, Display, "**** TestExit: %ls ****", *GScopedTestExit->RequestExitPhrase());
		FPlatformMisc::RequestExit(true, TEXT("FEngineLoop::Tick.GScopedTestExit"));
	}
#endif
}

// What the launch steps share that FEngineLoop used to hold
struct FLaunchState
{
	FPreInitContext PreInit;
	bool bErrorExitAfterSettingUpLogging = false;
#if WITH_ENGINE
	FScopedSlowTask* InitSlowTask = nullptr;
	FEngineService* EngineService = nullptr;
	FTraceService* TraceService = nullptr;
	TSharedPtr<ISessionService> SessionService;
#endif
};

static FLaunchState GLaunch;

static FString OriginalProjectModuleName;
static FString ReplacementProjectModuleName;

[[maybe_unused]] static constexpr UE::MainLoop::FStepId GLaunchRHIStep("Launch.RHI");

DECLARE_CYCLE_STAT(TEXT("FEngineLoop::PreInitPreStartupScreen.AfterStats"), STAT_FEngineLoop_PreInitPreStartupScreen_AfterStats, STATGROUP_LoadTime);
DECLARE_CYCLE_STAT(TEXT("FEngineLoop::PreInitPostStartupScreen.AfterStats"), STAT_FEngineLoop_PreInitPostStartupScreen_AfterStats, STATGROUP_LoadTime);

static bool GPreloadAllCultureData = false;
static FAutoConsoleVariableRef CVarPreloadAllCultureData(
	TEXT("Localization.PreloadAllCultureData"),
	GPreloadAllCultureData,
	TEXT("Pre-load every available culture's resource data on editor/commandlet boot (many small synchronous file reads) instead of on first use. Disabling moves the cost to the first UI that enumerates all cultures."));

#include "MainLoopSteps.inl"
// Set by Launch.Build.cs. Programs compile this file in their own module and never have it.
#ifndef UE_LAUNCH_RENDER_STEPS
#define UE_LAUNCH_RENDER_STEPS 0
#endif
#if UE_LAUNCH_RENDER_STEPS
#include "MainLoopRenderSteps.inl"
#include "MainLoopShaderSteps.inl"
#endif
#include "LaunchSupport.inl"
#include "LaunchFrame.inl"
#include "LaunchMode.inl"
#include "LaunchStartupSteps.inl"
#include "LaunchEditorSteps.inl"
#include "LaunchExitSteps.inl"
#include "LaunchFileSystemSteps.inl"
#include "LaunchAppSteps.inl"
#include "LaunchEngineSteps.inl"
#include "LaunchRenderingSteps.inl"
#include "LaunchPostStartupSteps.inl"
#include "LaunchInitSteps.inl"

static void AddLaunchSteps(UE::MainLoop::FLoop& Loop)
{
	using namespace UE::MainLoop;

	UE::MainLoop::FContext& Context = Loop.GetContext();
	Context.CommandLine = FCommandLine::Get();

	UE::MainLoop::FThreadPoolSettings& ThreadPoolSettings = Context.Add<UE::MainLoop::FThreadPoolSettings>(UE::MainLoop::Steps::ThreadPools);
#if WITH_EDITOR
	ThreadPoolSettings.StackSize = 1024 * 1024;
#endif
	// we are only going to give dedicated servers one pool thread
	if (FPlatformProperties::IsServerOnly())
	{
		ThreadPoolSettings.NumBackgroundThreads = 1;
	}

	// FEngineLoop::Tick is not driven by steps yet, so with the engine the core update steps are listed but never run.
	Loop.Add(UE::MainLoop::GetCoreSteps());
#if UE_MAINLOOP_COREUOBJECT_STEPS && !WITH_ENGINE
	// Not part of the core steps: a program without an engine, such as a standalone game, loads packages in its frame.
	// With the engine, FEngineLoop::Tick ticks loading and this loop's update never runs (see EngineTick in Launch.cpp).
	Loop.Add(UE::MainLoop::GetAsyncLoadingSteps());
#endif
#if WITH_EDITOR && PLATFORM_WINDOWS
	Loop.Add(GLaunchEditorSteps);
#endif
#if WITH_ENGINE
	Loop.Add(GLaunchExitSteps);
#endif
	Loop.AddRegistered();
}

// Adds a step table and runs it top to bottom, or several tables whose steps order themselves. False if a step requested exit.
static bool LaunchRun(TConstArrayView<UE::MainLoop::FStep> Steps, TConstArrayView<UE::MainLoop::FStep> MoreSteps = {})
{
	for (TConstArrayView<UE::MainLoop::FStep> Table : { Steps, MoreSteps })
	{
		GLaunchLoop.Add(Table);
		for (const UE::MainLoop::FStep& Step : Table)
		{
			GLaunchLoop.Require({ Step.Id });
		}
	}
	return GLaunchLoop.Init();
}

#if UE_LAUNCH_RENDER_STEPS
// Only a game that draws needs cooked shaders, so one without content still starts.
static bool LaunchDraws()
{
	const UE::MainLoop::FWindowSettings* Settings = GLaunchLoop.GetContext().Find<UE::MainLoop::FWindowSettings>(UE::MainLoop::Steps::WindowSettings);
	return Settings && Settings->Draw;
}

// EngineRuntime's global shader steps join the shader steps, and wait out of the plan without them. A game that draws
// requires them, so a build without them does not start. Launch calls nothing in EngineRuntime, so a modular build can
// leave its library unloaded: load it by name, which registers its steps.
static bool LaunchRunRenderSteps()
{
	const bool bDraws = LaunchDraws();
	if (bDraws)
	{
		FModuleManager::Get().LoadModule(TEXT("EngineRuntime"));
		GLaunchLoop.AddRegistered();
		GLaunchLoop.Require({ UE::MainLoop::Steps::GlobalShaders });
	}
	return LaunchRun(UE::MainLoop::GetRenderSteps(), bDraws ? UE::MainLoop::GetShaderSteps() : TConstArrayView<UE::MainLoop::FStep>());
}
#endif

/*-----------------------------------------------------------------------------
	FEngineLoop implementation.
-----------------------------------------------------------------------------*/

FEngineLoop::FEngineLoop()
{ }

void FEngineLoop::OverrideProjectModule(const FString& InOriginalProjectModuleName, const FString& InReplacementProjectModuleName)
{
	OriginalProjectModuleName = InOriginalProjectModuleName;
	ReplacementProjectModuleName = InReplacementProjectModuleName;
	FPlatformMisc::LowLevelOutputDebugStringf(TEXT("OverrideProjectModule : OriginalProjectModuleName=%s, ReplacementProjectModuleName=%s\n"), *OriginalProjectModuleName, *ReplacementProjectModuleName);

}

int32 FEngineLoop::PreInit(int32 ArgC, TCHAR* ArgV[], const TCHAR* AdditionalCommandline)
{
	FString CmdLine = FCommandLine::BuildFromArgV(nullptr, ArgC, ArgV, AdditionalCommandline);

	// send the command line without the exe name
	return GEngineLoop.PreInit(*CmdLine);
}

int32 FEngineLoop::PreInitPreStartupScreen(const TCHAR* CmdLine)
{
	ON_SCOPE_EXIT { FBootProfiling::OnPreInitPreStartupScreenComplete(); };
	SCOPED_BOOT_TIMING("FEngineLoop::PreInitPreStartupScreen");

	UE::MainLoop::FContext& Context = GLaunchLoop.GetContext();
	Context.CommandLine = CmdLine;

#if IS_PROGRAM
	ON_SCOPE_EXIT
	{
		const FLaunchLogBacklog* Backlog = Context.Find<FLaunchLogBacklog>(GLaunchLogBacklogStep);
		if (Backlog && Backlog->bDisable)
		{
			GLog->EnableBacklog(false);
		}
	};
#endif

	GLaunchLoop.Add(GLaunchProcessSteps);
	if (!GLaunchLoop.Init())
	{
		return Context.GetExitCode();
	}

	LLM_SCOPE(ELLMTag::EnginePreInitMemory);

	GLaunchLoop.Add(GLaunchDiagnosticsSteps);
	GLaunchLoop.Add(GLaunchProjectSteps);
	if (!GLaunchLoop.Init())
	{
		return Context.GetExitCode();
	}

	const UE::Projects::FBinariesRoots& BinariesRoots = *Context.Find<UE::Projects::FBinariesRoots>(GLaunchBinariesRootsStep);

	if (!LaunchRun(GLaunchFileSystemSteps))
	{
		return Context.GetExitCode();
	}

	AddLaunchSteps(GLaunchLoop);

	// FEngineLoop still does the rest of init itself between the steps, so they are required and run in stages.
	GLaunchLoop.Require({ UE::MainLoop::Steps::TaskGraph, UE::MainLoop::Steps::ThreadPools });
	if (!GLaunchLoop.Init())
	{
		return GLaunchLoop.GetContext().GetExitCode();
	}

#if WITH_EDITOR && PLATFORM_WINDOWS
	GLaunchLoop.Require({ GPerfCountersStep });
	if (!GLaunchLoop.Init())
	{
		return GLaunchLoop.GetContext().GetExitCode();
	}
#endif

#if !IS_PROGRAM && !IS_MONOLITHIC
	if (FApp::HasProjectName() && FCString::Strcmp(FPlatformFileManager::Get().GetPlatformFile().GetName(), TEXT("PakFile")) == 0)
	{
		IPluginManager::Get().SetBinariesRootDirectories(BinariesRoots.Engine, BinariesRoots.Project);
		IPluginManager::Get().SetPreloadBinaries();
	}
#endif

	GLaunchLoop.Require({ UE::MainLoop::Steps::Stats });
	if (!GLaunchLoop.Init())
	{
		return GLaunchLoop.GetContext().GetExitCode();
	}
#if !WITH_ENGINE
	// Run by EngineInit.
	GLaunchLoop.Require({ UE::MainLoop::Steps::Time, UE::MainLoop::Steps::FrameLimit });
#endif

	FScopeCycleCounter CycleCount_AfterStats(GET_STATID(STAT_FEngineLoop_PreInitPreStartupScreen_AfterStats));

	if (!LaunchRun(GLaunchPreAppInitSteps))
	{
		return Context.GetExitCode();
	}

	// Start the application
	{
		SCOPED_BOOT_TIMING("AppInit");
		if (GLaunch.bErrorExitAfterSettingUpLogging)
		{
			AppInitLoggingOnly();
			return 1;
		}
		else
		{
			if (!AppInit())
			{
				return 1;
			}
		}
	}

	const bool bInitialized = LaunchRun(GLaunchPostAppInitSteps)
#if WITH_ENGINE
		&& LaunchRun(GLaunchEngineSteps)
		&& LaunchRun(GLaunchRenderingSteps)
#elif UE_LAUNCH_RENDER_STEPS
		&& LaunchRunRenderSteps()
#endif
		&& LaunchRun(GLaunchPreStartupScreenEndSteps);
	return bInitialized ? 0 : Context.GetExitCode();
}

int32 FEngineLoop::PreInitPostStartupScreen(const TCHAR* CmdLine)
{
	ON_SCOPE_EXIT{ FBootProfiling::OnPreInitPostStartupScreenComplete(); };
	SCOPED_BOOT_TIMING("FEngineLoop::PreInitPostStartupScreen");
	LLM_SCOPE(ELLMTag::EnginePreInitMemory);

	if (IsEngineExitRequested())
	{
		return 0;
	}

	InitializeConsoleExecutable();

	FScopeCycleCounter CycleCount_AfterStats(GET_STATID(STAT_FEngineLoop_PreInitPostStartupScreen_AfterStats));

	if (!LaunchRun(GLaunchPostStartupSteps))
	{
		return GLaunchLoop.GetContext().GetExitCode();
	}

	// Handle commandlet execution (if applicable)
	bool bExecutedCommandlet = false;
	int32 Result = HandleCommandletExecution(CycleCount_AfterStats, bExecutedCommandlet);
	if (Result != 0 || bExecutedCommandlet)
	{
		return Result;
	}
	
	// Finalize pre-init
	Result = FinalizePreInit();
	if (Result != 0)
	{
		return Result;
	}

	GLaunch.PreInit.Cleanup();

	// Note we still have 20% remaining on the slow task: this will be used by the Editor/Engine initialization next
	return 0;
}

int32 FEngineLoop::PreInit(const TCHAR* CmdLine)
{
	AutoRTFM::UnreachableIfClosed();

#if UE_ENABLE_ARRAY_SLACK_TRACKING
	// Any array allocations before this point won't have array slack tracking, although subsequent reallocations of existing arrays
	// will gain tracking if that occurs.  The goal is to filter out startup constructors which run before Main, which introduce a
	// ton of noise into slack reports.  Especially the roughly 30,000 static FString constructors in the code base, each with a
	// unique call stack, and all having a little bit of slack due to malloc bucket size rounding.
	ArraySlackTrackInit();
#endif

	FBootProfiling::InitCounters();

#if UE_TASK_TIMING_ENABLE
	UE::Tasks::Timing::DeclareThreadStage(UE::Tasks::Timing::EStageKind::CpuThread, TEXT("GameThread"));
#endif

	int32 Return = PreInitPreStartupScreen(CmdLine);
	if (Return == 0)
	{
		Return = PreInitPostStartupScreen(CmdLine);
	}

	GLaunch.PreInit.Cleanup();

	return Return;
}

bool FEngineLoop::LoadCoreModules()
{
#if WITH_COREUOBJECT
	return LoadCoreUObjectModule();
#else
	return true;
#endif
}


void FEngineLoop::CleanupPreInitContext()
{
	GLaunch.PreInit.Cleanup();
}

void FEngineLoop::LoadPreInitModules()
{
	DECLARE_SCOPE_CYCLE_COUNTER(TEXT("Loading PreInit Modules"), STAT_PreInitModules, STATGROUP_LoadTime);

	// GGetMapNameDelegate is initialized here
#if WITH_ENGINE
	FModuleManager::Get().LoadModule(TEXT("Engine"));

#if !UE_SERVER
	FModuleManager::Get().LoadModule(TEXT("Renderer"));
#endif

	FModuleManager::Get().LoadModule(TEXT("AnimGraphRuntime"));

	FPlatformApplicationMisc::LoadPreInitModules();

#if !UE_SERVER
	if (!IsRunningDedicatedServer() )
	{
		if (!GUsingNullRHI)
		{
			// This needs to be loaded before InitializeShaderTypes is called
			FModuleManager::Get().LoadModuleChecked<ISlateRHIRendererModule>("SlateRHIRenderer");
		}
	}
#endif

	FModuleManager::Get().LoadModule(TEXT("Landscape"));

	FModuleManager::Get().LoadModule(TEXT("RHICore"));

	// Initialize ShaderCore before loading or compiling any shaders,
	// But after Renderer and any other modules which implement shader types.
	FModuleManager::Get().LoadModule(TEXT("RenderCore"));

#if WITH_EDITORONLY_DATA
	// Load the texture compressor module before any textures load. They may
	// compress asynchronously and that can lead to a race condition.
	FModuleManager::Get().LoadModule(TEXT("TextureCompressor"));
#endif

	if (!FPlatformProperties::RequiresCookedData())
	{
		FModuleManager::Get().LoadModule(TEXT("Virtualization"));
	}
#endif // WITH_ENGINE

#if WITH_EDITOR
	// Load audio editor module before engine class CDOs are loaded
	FModuleManager::Get().LoadModule(TEXT("AudioEditor"));

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST) // todo: revist
	FModuleManager::Get().LoadModule(TEXT("AnimationModifiers"));
#endif // !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
#endif // WITH_EDITOR
}

#if WITH_ENGINE

bool FEngineLoop::LoadStartupCoreModules()
{
	FScopedSlowTask SlowTask(100);

	DECLARE_SCOPE_CYCLE_COUNTER(TEXT("Loading Startup Modules"), STAT_StartupModules, STATGROUP_LoadTime);

	bool bSuccess = true;

	// Load all Runtime modules
	SlowTask.EnterProgressFrame(10);
	{
		FModuleManager::Get().LoadModule(TEXT("Core"));
		FModuleManager::Get().LoadModule(TEXT("Networking"));
	}

	// Enable the live coding module if it's a developer build
#if WITH_LIVE_CODING
	FModuleManager::Get().LoadModule("LiveCoding");
#endif

	SlowTask.EnterProgressFrame(10);
	FPlatformApplicationMisc::LoadStartupModules();

	// initialize messaging
	SlowTask.EnterProgressFrame(10);
	if (FPlatformProcess::SupportsMultithreading())
	{
		FModuleManager::LoadModuleChecked<IMessagingModule>("Messaging");
	}

	// Init Scene Reconstruction support
#if !UE_SERVER
	if (!IsRunningDedicatedServer())
	{
		FModuleManager::LoadModuleChecked<IMRMeshModule>("MRMesh");
	}
#endif

	SlowTask.EnterProgressFrame(10);
#if WITH_EDITOR
	FModuleManager::Get().LoadModuleChecked("UnrealEd");
	FModuleManager::Get().LoadModuleChecked("LandscapeEditorUtilities");
	FModuleManager::Get().LoadModuleChecked("SubobjectDataInterface");
#endif //WITH_EDITOR

	// Load UI modules
	SlowTask.EnterProgressFrame(10);
	if ( !IsRunningDedicatedServer() )
	{
		FModuleManager::Get().LoadModule("SlateCore");
		FModuleManager::Get().LoadModule("Slate");

#if !UE_BUILD_SHIPPING
		// Need to load up the SlateReflector module to initialize the WidgetSnapshotService
		FModuleManager::Get().LoadModule("SlateReflector");
#endif // !UE_BUILD_SHIPPING
	}

#if WITH_EDITOR
	FModuleManager::Get().LoadModule("EditorStyle");
	// In dedicated server builds with the editor, we need to load UMG/UMGEditor for compiling blueprints.
	// UMG must be loaded for runtime and cooking.
	FModuleManager::Get().LoadModule("UMG");
	// ScriptableEditorWidgets was refactored out of UMG, load it now so that we don't break existing
	// projets that are not listing it in their uproject or uplugin:
	FModuleManager::Get().LoadModule("ScriptableEditorWidgets");
#else
	if ( !IsRunningDedicatedServer() )
	{
		// UMG must be loaded for runtime and cooking.
		FModuleManager::Get().LoadModule("UMG");
	}
#endif //WITH_EDITOR

	// Load all Development modules
	SlowTask.EnterProgressFrame(20);
	if (!IsRunningDedicatedServer())
	{
#if WITH_UNREAL_DEVELOPER_TOOLS
		FModuleManager::Get().LoadModule("MessageLog");
#endif	// WITH_UNREAL_DEVELOPER_TOOLS
#if WITH_EDITOR
		FModuleManager::Get().LoadModule("CollisionAnalyzer");
#endif	// WITH_EDITOR
	}

#if WITH_UNREAL_DEVELOPER_TOOLS
		FModuleManager::Get().LoadModule("FunctionalTesting");
#endif	//WITH_UNREAL_DEVELOPER_TOOLS

	SlowTask.EnterProgressFrame(30);
#if (WITH_EDITOR && !(UE_BUILD_SHIPPING || UE_BUILD_TEST)) // todo: revisit
	// HACK: load BT editor as early as possible for statically initialized assets (non cooked BT assets needs it)
	// cooking needs this module too
	FModuleManager::Get().LoadModule(TEXT("BehaviorTreeEditor"));

	// Ability tasks are based on GameplayTasks, so we need to make sure that module is loaded as well
	FModuleManager::Get().LoadModule(TEXT("GameplayTasksEditor"));
#endif

#if (WITH_EDITOR && !(UE_BUILD_SHIPPING || UE_BUILD_TEST)) // todo: revisit
	// Load the StringTableEditor module to register its asset actions
	FModuleManager::Get().LoadModule("StringTableEditor");

	if( !IsRunningDedicatedServer() )
	{
		// VREditor needs to be loaded in non-server editor builds early, so engine content Blueprints can be loaded during DDC generation
		FModuleManager::Get().LoadModule(TEXT("VREditor"));
	}

	if (IsRunningCommandlet())
	{
		FModuleManager::Get().LoadModule(TEXT("Blutility"));
	}

#endif //(WITH_EDITOR && !(UE_BUILD_SHIPPING || UE_BUILD_TEST))

#if WITH_EDITOR
	if (!IsRunningDedicatedServer())
	{
		FModuleManager::Get().LoadModule(TEXT("MaterialEditor"));
	}
#endif // WITH_EDITOR

#if WITH_ENGINE
	// Load runtime client modules (which are also needed at cook-time)
	if( !IsRunningDedicatedServer() )
	{
		FModuleManager::Get().LoadModule(TEXT("Overlay"));
	}

	FModuleManager::Get().LoadModule(TEXT("MediaAssets"));
#endif

	FModuleManager::Get().LoadModule(TEXT("ClothingSystemRuntimeNv"));
#if WITH_EDITOR
	FModuleManager::Get().LoadModule(TEXT("ClothingSystemEditor"));
	FModuleManager::Get().LoadModule(TEXT("AnimationDataController"));

	// Required during serialization of AnimSequence which could happen from async loading thread.
	// See UAnimSequence::UpdateFrameRate().
	FModuleManager::Get().LoadModule(TEXT("TimeManagement"));

	// Required during construction of UAnimBlueprint which could happen from async loading thread.
	// See UAnimBlueprint::UAnimBlueprint().
	FModuleManager::Get().LoadModule(TEXT("AnimGraph"));

	FModuleManager::Get().LoadModule(TEXT("WorldBookmark"));

	FModuleManager::Get().LoadModule(TEXT("WorldPartitionEditor"));
#endif

	FModuleManager::Get().LoadModule(TEXT("PacketHandler"));
	FModuleManager::Get().LoadModule(TEXT("NetworkReplayStreaming"));

	FModuleManager::Get().LoadModule(TEXT("MassEntity"));

	return bSuccess;
}


bool FEngineLoop::LoadStartupModules()
{
	FScopedSlowTask SlowTask(3);
	LLM_SCOPE_BYNAME(TEXT("Modules"));
	SlowTask.EnterProgressFrame(1);
	// Load any modules that want to be loaded before default modules are loaded up.
	if (!UE::Projects::LoadModulesForPhase(ELoadingPhase::PreDefault))
	{
		return false;
	}

	SlowTask.EnterProgressFrame(1);
	// Load modules that are configured to load in the default phase
	if (!UE::Projects::LoadModulesForPhase(ELoadingPhase::Default))
	{
		return false;
	}

	SlowTask.EnterProgressFrame(1);
	// Load any modules that want to be loaded after default modules are loaded up.
	if (!UE::Projects::LoadModulesForPhase(ELoadingPhase::PostDefault))
	{
		return false;
	}

	return true;
}


void FEngineLoop::InitTime()
{
	// Init variables used for benchmarking and ticking.
	FApp::SetCurrentTime(FPlatformTime::Seconds());
	TotalTickTime				= 0;

	const UE::MainLoop::FMainLoopLimits Limits = UE::MainLoop::FMainLoopLimits::ReadCommandLine(FCommandLine::Get());
	MaxTickTime					= Limits.MaxSeconds;
	MaxFrameCounter				= Limits.MaxFrames;
}

int32 FEngineLoop::Init()
{
	ON_SCOPE_EXIT
	{ 
#if TRACK_DISK_UTILIZATION
		CSV_METADATA(TEXT("BootMBLoaded"), *FString::FromInt(GDiskUtilizationTracker.GetLongTermStats().TotalBytesRead / (1024 * 1024)));
#endif
		FBootProfiling::OnInitComplete();
	};
	LLM_SCOPE(ELLMTag::EngineInitMemory);
	SCOPED_BOOT_TIMING("FEngineLoop::Init");

	DECLARE_SCOPE_CYCLE_COUNTER( TEXT( "FEngineLoop::Init" ), STAT_FEngineLoop_Init, STATGROUP_LoadTime );

	FScopedSlowTask SlowTask(100);
	GLaunch.InitSlowTask = &SlowTask;
	ON_SCOPE_EXIT { GLaunch.InitSlowTask = nullptr; };
	return LaunchRun(GLaunchInitSteps) ? 0 : GLaunchLoop.GetContext().GetExitCode();
}

// 5.4.2 local change to avoid modifying public headers
namespace PipelineStateCache
{
	// Waits for any pending tasks to complete.
	extern RHI_API void WaitForAllTasks();

}

void FEngineLoop::Exit()
{
	STAT_ADD_CUSTOMMESSAGE_NAME( STAT_NamedMarker, TEXT( "EngineLoop.Exit" ) );
	SCOPED_NAMED_EVENT_TEXT("FEngineLoop::Exit", FrameColor);
	TRACE_BOOKMARK(TEXT("EngineLoop.Exit"));
	
	// Reset all ticker elements. Registered lambda ticker functions can hold on to resources in their captures,
	// so we want to make sure those are released before shutting down.
	FTSTicker::GetCoreTicker().Reset();

	ClearPendingCleanupObjects();

	GIsRunning	= 0;
	GLogConsole	= nullptr;

	IInstallBundleManager::InstallBundleCompleteDelegate.RemoveAll(this);

	if (FPreLoadScreenManager::Get())
	{
		// If we exit before the preload screen is done, clean it up before shutting down
		if (FPreLoadScreenManager::Get()->HasActivePreLoadScreenType(EPreLoadScreenTypes::EngineLoadingScreen))
		{
			FPreLoadScreenManager::Get()->SetEngineLoadingComplete(true);
			FPreLoadScreenManager::Get()->WaitForEngineLoadingScreenToFinish();
		}

		FPreLoadScreenManager::Destroy();
	}

	// shutdown visual logger and flush all data
#if ENABLE_VISUAL_LOG
	FVisualLogger::Get().TearDown();
#endif

	FAssetCompilingManager::Get().Shutdown();

#if WITH_ENGINE
	// shut down messaging
	delete GLaunch.EngineService;
	GLaunch.EngineService = nullptr;

	delete GLaunch.TraceService;
	GLaunch.TraceService = nullptr;

	if (GLaunch.SessionService.IsValid())
	{
		GLaunch.SessionService->Stop();
		GLaunch.SessionService.Reset();
	}

	if (GDistanceFieldAsyncQueue)
	{
		delete GDistanceFieldAsyncQueue;
		GDistanceFieldAsyncQueue = nullptr;
	}

	if (GCardRepresentationAsyncQueue)
	{
		delete GCardRepresentationAsyncQueue;
		GCardRepresentationAsyncQueue = nullptr;
	}
#endif // WITH_ENGINE

	// Make sure we're not in the middle of loading something after this point as some
	// systems are shut down during PreExit and it can cause issues and crashes if loading continues
	// beyond this point.
	FlushAsyncLoading();

#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
	// Release material shader code for RFLS.
	{
		extern ENGINE_API void TrimRuntimeFeatureLevelSwitchMaterialResidencyForExit();
		TrimRuntimeFeatureLevelSwitchMaterialResidencyForExit();
	}
#endif

	if ( GEngine != nullptr )
	{
#if WITH_EDITOR
		if (GIsEditor)
		{
			// PIE is still running if exit was requested without the editor close path (e.g. a signal).
			// End it before PreExit starts tearing down the systems its teardown uses.
			if (GEditor && GEditor->PlayWorld)
			{
				GEditor->EndPlayMap();
			}

			SCOPED_NAMED_EVENT_TEXT("FCoreDelegates::OnEditorPreExit", CoreDelegatesColor);
			FEditorDelegates::OnEditorPreExit.Broadcast();
		}
#endif // WITH_EDITOR

		GEngine->PreExit();
	}

	if (GEngine != nullptr)
	{
		GEngine->ReleaseAudioDeviceManager();
	}


	// Make sure we're not in the middle of loading something.
	{
		FlushAsyncLoading();

		// From now on it's not allowed to request new async loads
		// any new requests done during the scope of the flush should have been flushed as well, now prevent any new requests
		SetAsyncLoadingAllowed(false);
	}

	// Block till all outstanding resource streaming requests are fulfilled.
	if (!IStreamingManager::HasShutdown())
	{
		UTexture2D::CancelPendingTextureStreaming();
		if (FStreamingManagerCollection* StreamingManager = IStreamingManager::Get_Concurrent())
		{
			StreamingManager->BlockTillAllRequestsFinished();
		}
	}
	FAudioDeviceManager::Shutdown();

#if WITH_APPLICATION_CORE
	FInputThread::Shutdown();
#endif

	// close all windows
	FSlateApplication::Shutdown();

#if WITH_EDITOR
	// These module must be shut down first because other modules may try to access them during shutdown.
	// Accessing these modules at shutdown causes instability since the object system will have been shut down and these modules uses uobjects internally.
	FModuleManager::Get().UnloadModule("AssetTools", true);

#endif // WITH_EDITOR
	FModuleManager::Get().UnloadModule("WorldBrowser", true);


#if WITH_ENGINE	
	// Reset any in progress PSO compile requests, reduces pipelinestatecache task wait time.
	ClearMaterialPSORequests();
	// A collection task can release precached PSOs after PipelineStateCache::Shutdown; WaitForAllTasks only waits for compiles.
	WaitForPendingMaterialPSOCollectionTasks();
#endif

	// Wait for any pending tasks to complete.
	PipelineStateCache::WaitForAllTasks();

	AppPreExit();

#if WITH_ENGINE
	// While the rendering thread runs and before RenderCore's FDependencyManager::CheckIdle. AppPreExit's exit purge has destroyed every world, and with it every scene; the renderer ensures none is left.
	if (FModuleManager::Get().IsModuleLoaded(TEXT("Renderer")))
	{
		GetRendererModule().DestroyExtensions();
	}
#endif

#if !UE_SERVER
	// Must outlive AppPreExit: OnPreExit/OnExit listeners can run a regular GC whose dying components still measure text through UFont.
	if ( FEngineFontServices::IsInitialized() )
	{
		FEngineFontServices::Destroy();
	}
#endif

	TermGamePhys();

#if WITH_EDITOR
	IBulkDataRegistry::Shutdown();
#endif

#if WITH_COREUOBJECT
	// PackageResourceManager depends on AssetRegistry, so must be shutdown before we unload the AssetRegistry module
	IPackageResourceManager::Shutdown();
#endif
	FModuleManager::Get().UnloadModule("AssetRegistry", true);

	// Stop the rendering thread.
	ShutdownRenderingThread();

	// Disable the PSO cache
	FShaderPipelineCache::Shutdown();

#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
	// Release global shader code for RFLS.
	{
		extern ENGINE_API void ReleaseRuntimeFeatureLevelSwitchGlobalMapForExit();
		ReleaseRuntimeFeatureLevelSwitchGlobalMapForExit();
	}
#endif

	// Free the global shader map, needs to happen before FShaderCodeLibrary::Shutdown to avoid warnings
	// about leaking RHI references.
	ShutdownGlobalShaderMap();

	// Close shader code map, if any
	FShaderCodeLibrary::Shutdown();

	// Stop IoDispatcher after FShaderCodeLibrary, as it holds on to file requests
#if WITH_ENGINE
	UE::DerivedData::IoStore::TearDownIoDispatcher();
#endif

	// The core exit steps with GLaunchExitSteps slotted in between them
	GLaunchLoop.Exit();

#if WITH_ENGINE && FRAMEPRO_ENABLED
	FFrameProProfiler::TearDown();
#endif // FRAMEPRO_ENABLED

	UE::Trace::Exit();
}


void FEngineLoop::ProcessLocalPlayerSlateOperations() const
{
	FSlateApplication& SlateApp = FSlateApplication::Get();

	// For all the game worlds drill down to the player controller for each game viewport and process it's slate operation
	for ( const FWorldContext& Context : GEngine->GetWorldContexts() )
	{
		UWorld* CurWorld = Context.World();
		if ( CurWorld && CurWorld->IsGameWorld() )
		{
			UGameViewportClient* GameViewportClient = CurWorld->GetGameViewport();
			TSharedPtr< SViewport > ViewportWidget = GameViewportClient ? GameViewportClient->GetGameViewportWidget() : nullptr;

			if ( ViewportWidget.IsValid() )
			{
				FWidgetPath PathToWidget;
				SlateApp.GeneratePathToWidgetUnchecked(ViewportWidget.ToSharedRef(), PathToWidget);

				if (PathToWidget.IsValid())
				{
					for (FConstPlayerControllerIterator Iterator = CurWorld->GetPlayerControllerIterator(); Iterator; ++Iterator)
					{
						APlayerController* PlayerController = Iterator->Get();
						if (PlayerController)
						{
							if (ULocalPlayer* LocalPlayer = Cast<ULocalPlayer>(PlayerController->Player))
							{
								TOptional<int32> UserIndex = SlateApp.GetUserIndexForController(LocalPlayer->GetControllerId());
								if (UserIndex.IsSet())
								{
									FReply& TheReply = LocalPlayer->GetSlateOperations();
									SlateApp.ProcessExternalReply(PathToWidget, TheReply, UserIndex.GetValue());

									TheReply = FReply::Unhandled();
								}
							}
						}
					}
				}
			}
		}
	}
}

bool FEngineLoop::ShouldUseIdleMode() const
{
	static const auto CVarIdleWhenNotForeground = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("t.IdleWhenNotForeground"));
	bool bIdleMode = false;

	// Yield cpu usage if desired
	if (FApp::IsGame()
		&& FPlatformProperties::SupportsWindowedMode()
		&& CVarIdleWhenNotForeground->GetValueOnGameThread()
		&& !FApp::HasFocus())
	{
		bIdleMode = true;
	}
	
#if BUILD_EMBEDDED_APP
	if (FEmbeddedCommunication::IsAwakeForTicking() == false)
	{
		bIdleMode = true;
	}
#endif

	if (bIdleMode)
	{
		for (const FWorldContext& Context : GEngine->GetWorldContexts())
		{
			if (!Context.World()->AreAlwaysLoadedLevelsLoaded())
			{
				bIdleMode = false;
				break;
			}
		}
	}

	return bIdleMode;
}

void FEngineLoop::Tick()
{
	SCOPED_NAMED_EVENT_TEXT("FEngineLoop::Tick", FrameColor);
	SCOPE_STALL_COUNTER(FEngineLoop::Tick, 2.0);

#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST && MALLOC_GT_HOOKS
	FScopedSampleMallocChurn ChurnTracker;
#endif
	// let the low level mem tracker pump once a frame to update states
	LLM(FLowLevelMemTracker::Get().UpdateStatsPerFrame());

	LLM_SCOPE(ELLMTag::EngineMisc);

	BeginExitIfRequested();
	LaunchCheckTestExit();

	{
		SCOPED_NAMED_EVENT(FEngineLoop_HeartBeat, SystemColor);
		// Send a heartbeat for the diagnostics thread
		FThreadHeartBeat::Get().HeartBeat();

		FGameThreadHitchHeartBeat::Get().FrameStart();
	}

	// Must be called on the game thread outside of any frame breadcrumbs.
	LatchRenderThreadConfiguration();

	// Make sure something is ticking the rendering tickables in -onethread mode to avoid leaks/bugs.
	if (!GUseThreadedRendering)
	{
		SCOPED_NAMED_EVENT(Tick_RenderingTickables, SystemColor);
		TickRenderingTickables(FRHICommandListImmediate::Get());
	}

	// Ensure we aren't starting a frame while loading or playing a loading movie
	FMoviePlayerProxy::BlockingForceFinished();
	// A detached hold keeps its movie up across frames by design, until StopMovie or its timeout tears it down.
	ensure(!IsMoviePlayerEnabled() || GetMoviePlayer()->IsDetachedBackgroundPresentActive() || (GetMoviePlayer()->IsLoadingFinished() && !GetMoviePlayer()->IsMovieCurrentlyPlaying()));

    // Frame profiling kickoff
#if UE_EXTERNAL_PROFILING_ENABLED
	FExternalProfiler* ActiveProfiler = FActiveExternalProfilerBase::GetActiveProfiler();
	if (ActiveProfiler)
	{
		ActiveProfiler->FrameSync();
	}
#endif // UE_EXTERNAL_PROFILING_ENABLED

	FPlatformMisc::BeginNamedEventFrame();

	uint64 CurrentFrameCounter = GFrameCounter;

#if ENABLE_NAMED_EVENTS
	bool bTraceCpuChannelEnabled = false;
#if CPUPROFILERTRACE_ENABLED
	bTraceCpuChannelEnabled = UE_TRACE_CHANNELEXPR_IS_ENABLED(CpuChannel);
	static FAutoNamedEventsToggler TraceNamedEventsToggler;
	TraceNamedEventsToggler.Update(bTraceCpuChannelEnabled && UE::Trace::IsTracing());
#endif // CPUPROFILERTRACE_ENABLED

	// Generate the Frame event string
	TCHAR IndexedFrameString[32] = { 0 };
	const TCHAR* FrameStringPrefix = bTraceCpuChannelEnabled ? TEXT(" ") : TEXT("Frame ");
#if CSV_PROFILER
	if (FCsvProfiler::Get()->IsCapturing())
	{
		FCString::Snprintf(IndexedFrameString, 32, TEXT("Csv%s%d"), FrameStringPrefix, FCsvProfiler::Get()->GetCaptureFrameNumber());
	}
	else
#endif // CSV_PROFILER
	{
		FCString::Snprintf(IndexedFrameString, 32, TEXT("%s%d"), FrameStringPrefix, CurrentFrameCounter);
	}
	const TCHAR* FrameString = IndexedFrameString;
#if CPUPROFILERTRACE_ENABLED
	UE_TRACE_LOG_SCOPED_T(Cpu, Frame, CpuChannel) 
		<< Frame.Name(FrameString);
#endif // CPUPROFILERTRACE_ENABLED

#if PLATFORM_LIMIT_PROFILER_UNIQUE_NAMED_EVENTS
	FrameString = TEXT("FEngineLoop");
#endif
	SCOPED_NAMED_EVENT_TCHAR_CONDITIONAL(FrameString, FrameColor, !bTraceCpuChannelEnabled);
#endif // ENABLE_NAMED_EVENTS

	// execute callbacks for cvar changes
	{
		SCOPED_NAMED_EVENT(FEngineLoop_CallAllConsoleVariableSinks, SystemColor);
		IConsoleManager::Get().CallAllConsoleVariableSinks();
	}

	TRACE_BEGIN_FRAME(TraceFrameType_Game);

	{
		SCOPE_CYCLE_COUNTER(STAT_FrameTime);

#if WITH_ENGINE && CSV_PROFILER
		UpdateCoreCsvStats_BeginFrame();
#endif

		{
			SCOPED_NAMED_EVENT_TEXT("FCoreDelegates::OnBeginFrame", CoreDelegatesColor);
			FCoreDelegates::OnBeginFrame.Broadcast();
		}

		// flush debug output which has been buffered by other threads
		{
			SCOPED_NAMED_EVENT(FEngineLoop_FlushThreadedLogs, SystemColor);
			UE::MainLoop::FlushThreadedLogs();
		}

		// exit if frame limit is reached in benchmark mode, or if time limit is reached
		if ((FApp::IsBenchmarking() && MaxFrameCounter && (GFrameCounter > MaxFrameCounter)) ||
			(MaxTickTime && (TotalTickTime > MaxTickTime)))
		{
			FPlatformMisc::RequestExit(false, TEXT("FEngineLoop::Tick.Benchmarking"));
		}

		// set FApp::CurrentTime, FApp::DeltaTime and potentially wait to enforce max tick rate
		{
			SCOPED_NAMED_EVENT(FEngineLoop_UpdateTimeAndHandleMaxTickRate, SystemColor);
			GEngine->UpdateTimeAndHandleMaxTickRate();
			GEngine->SetSimulationLatencyMarkerStart(CurrentFrameCounter);
#if WITH_ENGINE && CSV_PROFILER
			FCsvProfiler::Get()->UpdateFrameTime();
#endif
		}

		// beginning of RHI frame
		{
			SCOPED_NAMED_EVENT(Render_BeginFrame, SystemColor);

#if WITH_RHI_BREADCRUMBS
			// Uses _NOMARKER to avoid intersecting "BeginFrame" scope with the "Frame" breadcrumb from BeginFrameRenderThread().
			ENQUEUE_RENDER_COMMAND_NOMARKER(BeginFrame)([CurrentFrameCounter](FRHICommandListImmediate& RHICmdList)
			{
				UE::RenderCore::BeginFrameRenderThread(RHICmdList, CurrentFrameCounter);
			});
#else // WITH_RHI_BREADCRUMBS
			ENQUEUE_RENDER_COMMAND(BeginFrame)([CurrentFrameCounter](FRHICommandListImmediate& RHICmdList)
			{
				UE::RenderCore::BeginFrameRenderThread(RHICmdList, CurrentFrameCounter);
			});
#endif // WITH_RHI_BREADCRUMBS

#if !UE_SERVER
			for (FSceneInterface* Scene : GetRendererModule().GetAllocatedScenes())
			{
				ENQUEUE_RENDER_COMMAND(FScene_StartFrame)([Scene](FRHICommandListImmediate& RHICmdList)
				{
					Scene->StartFrame();
				});
			}
#endif

			UE::RenderCommandPipe::StartRecording();

#if !UE_SERVER && WITH_ENGINE
			if (!GIsEditor && GEngine->GameViewport && GEngine->GameViewport->GetWorld() && GEngine->GameViewport->GetWorld()->IsCameraMoveable())
			{
				// When not in editor, we emit dynamic resolution's begin frame right after RHI's.
				GEngine->EmitDynamicResolutionEvent(EDynamicResolutionStateEvent::BeginFrame);
			}
#endif
		}

		// tick performance monitoring
		{
			SCOPED_NAMED_EVENT(Tick_PerformanceMonitoring, SystemColor);
			GEngine->TickPerformanceMonitoring( FApp::GetDeltaTime() );

			extern COREUOBJECT_API void ResetAsyncLoadingStats();
			ResetAsyncLoadingStats();
		}

#if UPDATE_MALLOC_STATS
		// update memory allocator stats
		{
			SCOPED_NAMED_EVENT(Malloc_UpdateStats, SystemColor);
			UE::Private::GMalloc->UpdateStats();
		}
#endif
	}

	UE::Stats::FStats::AdvanceFrame( false, UE::Stats::FStats::FOnAdvanceRenderingThreadStats::CreateStatic( &AdvanceRenderingThreadStatsGT ) );

	{
		SCOPE_CYCLE_COUNTER( STAT_FrameTime );

		// Calculates average FPS/MS (outside STATS on purpose)
		CalculateFPSTimings();

		// handle some per-frame tasks on the rendering thread
		ENQUEUE_RENDER_COMMAND(ResetDeferredUpdates)(
			[](FRHICommandListImmediate& RHICmdList)
			{
				FDeferredUpdateResource::ResetNeedsUpdate();
			});

		// Don't pump messages if we're running embedded as the outer application
		// will pass us messages instead.
		if (!GUELibraryOverrideSettings.bIsEmbedded)
		{
			GEngine->SetInputSampleLatencyMarker(CurrentFrameCounter);

			SCOPED_NAMED_EVENT(FEngineLoop_PumpMessages, SystemColor);
			FPlatformApplicationMisc::PumpMessages(true);
		}

		bool bIdleMode;
		{
			SCOPED_NAMED_EVENT(FEngineLoop_Idle, SystemColor);

			// Idle mode prevents ticking and rendering completely
			bIdleMode = ShouldUseIdleMode();
			if (bIdleMode)
			{
				// Yield CPU time
				FPlatformProcess::Sleep(.1f);
			}
		}

		// @todo vreditor urgent: Temporary hack to allow world-to-meters to be set before
		// input is polled for motion controller devices each frame.
		extern ENGINE_API float GNewWorldToMetersScale;
		if( GNewWorldToMetersScale != 0.0f  )
		{
#if WITH_ENGINE
			UWorld* WorldToScale = GWorld;

#if WITH_EDITOR
			if( GIsEditor && GEditor->PlayWorld != nullptr && GEditor->bIsSimulatingInEditor )
			{
				WorldToScale = GEditor->PlayWorld;
			}
#endif //WITH_EDITOR

			if( WorldToScale != nullptr )
			{
				if( GNewWorldToMetersScale != WorldToScale->GetWorldSettings()->WorldToMeters )
				{
					WorldToScale->GetWorldSettings()->WorldToMeters = GNewWorldToMetersScale;
				}
			}

			GNewWorldToMetersScale = 0.0f;
		}
#endif //WITH_ENGINE

		// tick active platform files
		FPlatformFileManager::Get().TickActivePlatformFile();

		// Roughly track the time when the input was sampled
		{
			SCOPED_NAMED_EVENT_TEXT("FCoreDelegates::OnSamplingInput", CoreDelegatesColor);
			FCoreDelegates::OnSamplingInput.Broadcast();
		}

		// process accumulated Slate input
		if (FSlateApplication::IsInitialized() && !bIdleMode)
		{
			CSV_SCOPED_TIMING_STAT_EXCLUSIVE(Input);
			SCOPE_TIME_GUARD(TEXT("SlateInput"));
			SCOPED_NAMED_EVENT(Tick_SlateInput, SystemColor);
			LLM_SCOPE(ELLMTag::UI);

			FSlateApplication& SlateApp = FSlateApplication::Get();
            {
				TRACE_CPUPROFILER_EVENT_SCOPE(PollGameDeviceState);
                SlateApp.PollGameDeviceState();
            }
			// Gives widgets a chance to process any accumulated input
            {
				TRACE_CPUPROFILER_EVENT_SCOPE(FinishedInputThisFrame);
                SlateApp.FinishedInputThisFrame();
            }
		}

		// Lets systems run immediately after input sampling and before doing the full world tick.
		{
			SCOPED_NAMED_EVENT_TEXT("FCoreDelegates::OnPostSamplingInput", CoreDelegatesColor);
			FCoreDelegates::OnPostSamplingInput.Broadcast();
		}
		
		{
			SCOPED_NAMED_EVENT(Tick_Engine, SystemColor);
			// main game engine tick (world, game objects, etc.)
			UE::RenderFrame::FRenderFrameBuilder TickFrame(UE::RenderFrame::ERenderFrameCapture::FromFirstStep);
			GEngine->Tick(FEngineTickContext{TickFrame, static_cast<float>(FApp::GetDeltaTime()), bIdleMode});
			UE::RenderFrame::SubmitRenderFrame(TickFrame.Finish());
		}

		// Latch ownership before teardown so Slate cannot present a stale viewport when this tick skipped the scene render.
		const bool bMovieOwnedBackBufferBeforeWait = FMoviePlayerProxy::IsMovieOwningBackBuffer();

		// If a movie that is blocking the game thread has been playing,
		// wait for it to finish before we continue to tick or tick again
		// We do this right after GEngine->Tick() because that is where user code would initiate a load / movie.
		{
            if (FPreLoadScreenManager::Get())
            {
                if (FPreLoadScreenManager::Get()->HasRegisteredPreLoadScreenType(EPreLoadScreenTypes::EngineLoadingScreen))
                {
                    //Wait for any Engine Loading Screen to stop
                    if (FPreLoadScreenManager::Get()->HasActivePreLoadScreenType(EPreLoadScreenTypes::EngineLoadingScreen))
                    {
                        FPreLoadScreenManager::Get()->WaitForEngineLoadingScreenToFinish();
                    }

                    //Switch Game Window Back
                    UGameEngine* GameEngine = Cast<UGameEngine>(GEngine);
                    if (GameEngine)
                    {
                        GameEngine->SwitchGameWindowToUseGameViewport();
                    }
                }

#if !UE_SERVER
				// Is it ok to start up the movie player?
				if (IsMoviePlayerEnabled() && !GetMoviePlayer()->IsMovieCurrentlyPlaying())
				{
					// Enable the MoviePlayer now that the preload screen manager is done.
					if (FSlateRenderer* Renderer = FSlateApplication::Get().GetRenderer())
					{
						GetMoviePlayer()->Initialize(*Renderer, FPreLoadScreenManager::Get()->GetRenderWindow());
					}
				}
#endif // !UE_SERVER

                //Destroy / Clean Up PreLoadScreenManager as we are now done
                FPreLoadScreenManager::Destroy();
            }
			else if (IsMoviePlayerEnabled())
			{
				TRACE_CPUPROFILER_EVENT_SCOPE(WaitForMovieToFinish);
				GetMoviePlayer()->WaitForMovieToFinish(true);
			}
		}

		FAssetCompilingManager::Get().ProcessAsyncTasks(true);

		FMoviePlayerProxy::BlockingForceFinished();
		// Tick the platform and input portion of Slate application, we need to do this before we run things
		// concurrent with networking.
		if (FSlateApplication::IsInitialized() && !bIdleMode)
		{
			{
				SCOPED_NAMED_EVENT(ProcessLocalPlayerSlateOperations, SystemColor);
				check(!IsRunningDedicatedServer());

				// Process slate operations accumulated in the world ticks.
				ProcessLocalPlayerSlateOperations();
			}

			FSlateApplication::Get().Tick(ESlateTickType::PlatformAndInput);
		}

#if WITH_ENGINE
		// process concurrent Slate tasks
		FGraphEventRef ConcurrentTask;
		FEvent* ConcurrentTaskCompleteEvent = nullptr;
		const bool bDoConcurrentSlateTick = GEngine->ShouldDoAsyncEndOfFrameTasks();

		const UGameViewportClient* const GameViewport = GEngine->GameViewport;
		const UWorld* const GameViewportWorld = GameViewport ? GameViewport->GetWorld() : nullptr;
		UDemoNetDriver* const CurrentDemoNetDriver = GameViewportWorld ? GameViewportWorld->GetDemoNetDriver() : nullptr;

		const bool bValidateReplicatedProperties = CurrentDemoNetDriver && CVarDoAsyncEndOfFrameTasksValidateReplicatedProperties.GetValueOnGameThread() != 0;

		if (bDoConcurrentSlateTick)
		{
			const float DeltaSeconds = FApp::GetDeltaTime();

			if (CurrentDemoNetDriver && CurrentDemoNetDriver->ShouldTickFlushAsyncEndOfFrame())
			{
				ConcurrentTaskCompleteEvent = FPlatformProcess::GetSynchEventFromPool();
				check(ConcurrentTaskCompleteEvent);

				ConcurrentTask = TGraphTask<FExecuteConcurrentWithSlateTickTask>::CreateTask(nullptr, ENamedThreads::GameThread).ConstructAndDispatchWhenReady(
					[CurrentDemoNetDriver, DeltaSeconds]()
				{
					if (CVarDoAsyncEndOfFrameTasksRandomize.GetValueOnAnyThread(true) > 0)
					{
						FPlatformProcess::Sleep(FMath::RandRange(0.0f, .003f)); // this shakes up the threading to find race conditions
					}

					if (CurrentDemoNetDriver != nullptr)
					{
						CurrentDemoNetDriver->TickFlushAsyncEndOfFrame(DeltaSeconds);
					}
				},
				ConcurrentTaskCompleteEvent);
				check(ConcurrentTask.IsValid());

				// If we're validating, we want to only test the slate tick so wait for the task
				if (bValidateReplicatedProperties)
				{
					CSV_SCOPED_SET_WAIT_STAT(ConcurrentWithSlate);

					TRACE_CPUPROFILER_EVENT_SCOPE(ConcurrentWithSlateTickTasks_Wait);
					check(ConcurrentTaskCompleteEvent);
					ConcurrentTaskCompleteEvent->Wait();
					FPlatformProcess::ReturnSynchEventToPool(ConcurrentTaskCompleteEvent);
					ConcurrentTaskCompleteEvent = nullptr;
					ConcurrentTask = nullptr;
				}
			}
		}

		// Optionally validate that Slate has not modified any replicated properties for client replay recording.
		FDemoSavedPropertyState PreSlateObjectStates;
		if (bValidateReplicatedProperties)
		{
			PreSlateObjectStates = CurrentDemoNetDriver->SavePropertyState();
		}
#endif

		// Tick(Advance) Time for the application and then tick and paint slate application widgets.
		// We split separate this action from the one above to permit running network replication concurrent with slate widget ticking and painting.
		if (FSlateApplication::IsInitialized() && !bIdleMode)
		{
			// A movie presenting off the game thread owns the backbuffer, so the game thread must not draw into it.
			const bool bMovieOwnsBackBuffer = FMoviePlayerProxy::IsMovieOwningBackBuffer();

			// On the frame the movie hands the screen back after the game drew underneath it (MoviePlayer.DetachedHoldExtraFrames above 0), show that game picture instead of skipping a frame.
			const bool bRenderingSuspended = GEngine->IsRenderingSuspended() || (bMovieOwnedBackBufferBeforeWait && !FMoviePlayerProxy::IsMovieHandBackFrame()) || bMovieOwnsBackBuffer;

			FMoviePlayerProxy::SetIsSlateThreadAllowed(false);

			FSlateTickAndDrawResult SlateDraw = FSlateApplication::Get().TickAndDraw(bRenderingSuspended ? ESlateTickType::Time : ESlateTickType::TimeAndWidgets);

			UE::RenderFrame::FRenderFrame RenderFrame;
			RenderFrame.Composite = MoveTemp(SlateDraw.Draw.Composite);
			UE::RenderFrame::SubmitRenderFrame(MoveTemp(RenderFrame));

			FSlateApplication::Get().FinishTickAndDraw(SlateDraw);

			FMoviePlayerProxy::SetIsSlateThreadAllowed(true);
		}

#if WITH_ENGINE
		if (bValidateReplicatedProperties)
		{
			const bool bReplicatedPropertiesDifferent = CurrentDemoNetDriver->ComparePropertyState(PreSlateObjectStates);
			if (bReplicatedPropertiesDifferent)
			{
				UE_LOGF(LogInit, Log, "Replicated properties changed during Slate tick!");
			}
		}

		if (ConcurrentTask.GetReference())
		{
			CSV_SCOPED_SET_WAIT_STAT(ConcurrentWithSlate);

			TRACE_CPUPROFILER_EVENT_SCOPE(ConcurrentWithSlateTickTasks_Wait);
			check(ConcurrentTaskCompleteEvent);
			ConcurrentTaskCompleteEvent->Wait();
			FPlatformProcess::ReturnSynchEventToPool(ConcurrentTaskCompleteEvent);
			ConcurrentTaskCompleteEvent = nullptr;
			ConcurrentTask = nullptr;
		}
#endif

#if STATS
		// Clear any stat group notifications we have pending just in case they weren't claimed during FSlateApplication::Get().Tick
		extern CORE_API void ClearPendingStatGroups();
		ClearPendingStatGroups();
#endif

#if WITH_EDITOR && !UE_BUILD_SHIPPING
		// tick automation controller (Editor only)
		{
			SCOPED_NAMED_EVENT(Tick_AutomationController, SystemColor);
			static FName AutomationController("AutomationController");
			if (FModuleManager::Get().IsModuleLoaded(AutomationController))
			{
				FModuleManager::GetModuleChecked<IAutomationControllerModule>(AutomationController).Tick();
			}
		}
#endif

#if WITH_ENGINE && WITH_AUTOMATION_WORKER
		// tick automation worker
		{
			SCOPED_NAMED_EVENT(Tick_AutomationWorker, SystemColor);
			static const FName AutomationWorkerModuleName = "AutomationWorker";
			if (FModuleManager::Get().IsModuleLoaded(AutomationWorkerModuleName))
			{
				FModuleManager::GetModuleChecked<IAutomationWorkerModule>(AutomationWorkerModuleName).Tick();
			}
		}
#endif

		{
			SCOPED_NAMED_EVENT(Render_UpdateFrame, SystemColor);

			UE::RenderCommandPipe::StopRecording();

#if !UE_SERVER
			for (FSceneInterface* Scene : GetRendererModule().GetAllocatedScenes())
			{
				ENQUEUE_SCENE_UPDATE(FScene_EndFrame, Scene)([Scene, TickTime = Scene->GetTickTime()](FRHICommandListImmediate& RHICmdList)
				{
					Scene->EndFrame(RHICmdList, TickTime);
				});
			}
#endif

			// tick render hardware interface
			{			
				SCOPE_CYCLE_COUNTER(STAT_RHITickTime);
				RHITick( FApp::GetDeltaTime() ); // Update RHI.
			}
		}

		// We need to set this marker before EndFrameRenderThread is enqueued. 
		// If multithreaded rendering is off, it can cause a bad ordering of game and rendering markers.
		GEngine->SetSimulationLatencyMarkerEnd(CurrentFrameCounter);

		// Disregard first few ticks for total tick time as it includes loading and such.
		if (GFrameCounter > 5)
		{
			TotalTickTime += FApp::GetDeltaTime();
		}

		// Find the objects which need to be cleaned up the next frame.
		FPendingCleanupObjects* PreviousPendingCleanupObjects = PendingCleanupObjects;
		PendingCleanupObjects = GetPendingCleanupObjects();

		// This could be perhaps moved down to get greater parallelism
		// Sync game and render/RHI threads.
		FFrameEndSync::Sync(FFrameEndSync::EFlushMode::EndFrame);

		// tick core ticker, threads & deferred commands
		{
			SCOPE_CYCLE_COUNTER(STAT_DeferredTickTime);
			CSV_SCOPED_TIMING_STAT_EXCLUSIVE(DeferredTickTime);
			// Delete the objects which were enqueued for deferred cleanup before the previous frame.

			{
				SCOPED_NAMED_EVENT(DeletePendingCleanupObjects, SystemColor);

				delete PreviousPendingCleanupObjects;
#if WITH_COREUOBJECT
				DeleteLoaders(); // destroy all linkers pending delete
#endif
			}

			{
				SCOPED_NAMED_EVENT(Tick_Core, SystemColor);
				FTSTicker::GetCoreTicker().Tick(FApp::GetDeltaTime());
				FThreadManager::Get().Tick();
			}

			{
				SCOPED_NAMED_EVENT(Tick_DeferredCommands, SystemColor);
				GEngine->TickDeferredCommands();
			}
		}
		FMoviePlayerProxy::BlockingForceFinished();

#if !UE_SERVER
		// tick media framework
		static const FName MediaModuleName("Media");
		IMediaModule* MediaModule = FModuleManager::LoadModulePtr<IMediaModule>(MediaModuleName);
		if (MediaModule != nullptr)
		{
			SCOPED_NAMED_EVENT(Tick_PostRender, SystemColor);
			MediaModule->TickPostRender();
		}
#endif

		{
			SCOPED_NAMED_EVENT_TEXT("FCoreDelegates::OnEndFrame", CoreDelegatesColor);
			CSV_SCOPED_TIMING_STAT_EXCLUSIVE(OnEndFrame);
			FCoreDelegates::OnEndFrame.Broadcast();
		}

		// Increment global frame counter. Once for each engine tick.
		// The store is atomic because log line formatting reads the frame counter from other threads.
		FPlatformAtomics::AtomicStore_Relaxed(reinterpret_cast<volatile int64*>(&GFrameCounter), static_cast<int64>(GFrameCounter + 1));

		ENQUEUE_RENDER_COMMAND(FrameCounter)(
			[CurrentFrameCounter = GFrameCounter](FRHICommandListImmediate& RHICmdList)
		{
			GFrameCounterRenderThread = CurrentFrameCounter;
		});

#if WITH_ENGINE
		// Make sure per frame memory stats are cached at a fixed point immediately after FrameCounter increments. This guarantees that 
		// cached memory stats are canonically updated at this same point each frame, as opposed to arbitrarily in various other code paths.
		PlatformMemoryHelpers::GetFrameMemoryStats();
#if CSV_PROFILER
		UpdateCoreCsvStats_EndFrame();
#endif
#endif //WITH_ENGINE
		{
			SCOPED_NAMED_EVENT(Render_EndFrame, SystemColor);

			// Tick DumpGPU to start/stop frame dumps
#if WITH_ENGINE && WITH_DUMPGPU
				UE::RenderCore::DumpGPU::TickEndFrame();
#endif

#if !UE_SERVER && WITH_ENGINE
			{
				// We emit dynamic resolution's end frame right before RHI's. GEngine is going to ignore it if no BeginFrame was done.
				GEngine->EmitDynamicResolutionEvent(EDynamicResolutionStateEvent::EndFrame);
			}
#endif

			// end of RHI frame
			ENQUEUE_RENDER_COMMAND(EndFrame)(
				[CurrentFrameCounter](FRHICommandListImmediate& RHICmdList)
				{
					UE::RenderCore::EndFrameRenderThread(RHICmdList, CurrentFrameCounter);
				});
		}

		// Set CPU utilization stats.
		const FCPUTime CPUTime = FPlatformTime::GetCPUTime();
		SET_FLOAT_STAT( STAT_CPUTimePct, CPUTime.CPUTimePct );
		SET_FLOAT_STAT( STAT_CPUTimePctRelative, CPUTime.CPUTimePctRelative );

		// Set the UObject count stat
#if !UE_BUILD_TEST && !UE_BUILD_SHIPPING
		SET_DWORD_STAT(STAT_Hash_NumObjects, GUObjectArray.GetObjectArrayNumMinusAvailable());
#endif // !UE_BUILD_TEST && !UE_BUILD_SHIPPING
	}

	TRACE_END_FRAME(TraceFrameType_Game);

#if BUILD_EMBEDDED_APP
	static double LastSleepTime = FPlatformTime::Seconds();
	double TimeNow = FPlatformTime::Seconds();
	if (LastSleepTime > 0 && TimeNow - LastSleepTime >= CVarSecondsBeforeEmbeddedAppSleeps.GetValueOnAnyThread())
	{
		LastSleepTime = 0;
		FEmbeddedCommunication::AllowSleep(TEXT("FirstTicks"));
	}
#endif
	
#if PLATFORM_MAC
	// drain the apple async task queue from the game thread
	FMacPlatformApplicationMisc::ProcessAsyncTasks();
#endif
}


void FEngineLoop::ClearPendingCleanupObjects()
{
	FlushRenderingCommands();
	delete PendingCleanupObjects;
	PendingCleanupObjects = nullptr;
}

#endif // WITH_ENGINE

bool FEngineLoop::AppInit()
{
	return LaunchRun(GLaunchLoggingSteps) && LaunchRun(GLaunchAppInitSteps);
}

void FEngineLoop::AppInitLoggingOnly()
{
	LaunchRun(GLaunchLoggingSteps);
}

void FEngineLoop::AppPreExit( )
{
	SCOPED_BOOT_TIMING("AppPreExit");

	UE::MainLoop::BroadcastPreExit();

#if WITH_EDITOR
	FRemoteConfig::Flush();
#endif

	UE::MainLoop::BroadcastExit();

#if UE_LAUNCH_RENDER_STEPS
	// Let the render thread finish the last frame before ExitIoThreadPool overwrites its frame number
	FlushRenderingCommands();
#endif // UE_LAUNCH_RENDER_STEPS
	UE::MainLoop::ExitIoThreadPool();

#if WITH_COREUOBJECT
	Verse::ShutdownRuntime();
#endif

#if WITH_ENGINE
	if ( GShaderCompilingManager )
	{
		delete GShaderCompilingManager;
		GShaderCompilingManager = nullptr;
	}
	if(GShaderCompilerStats)
	{
		delete GShaderCompilerStats;
		GShaderCompilerStats = nullptr;
	}

#if WITH_ODSC
	if (GODSCManager)
	{
		delete GODSCManager;
		GODSCManager = nullptr;
	}
#endif

#else
#if WITH_COREUOBJECT
	// Shutdown the PackageResourceManager in AppPreExit for programs that do not call FEngineLoop::Exit
	IPackageResourceManager::Shutdown();
#endif
#endif

}


void FEngineLoop::AppExit()
{
	AutoRTFM::UnreachableIfClosed();

	static bool bCalledOnce;
	if (bCalledOnce)
	{
		return;
	}
	bCalledOnce = true;

	// Programs call AppPreExit and AppExit without Exit. With the engine the steps exit in Exit: a platform that
	// skips it leaves the world and scene alive, so nothing may unload under them here.
#if !WITH_ENGINE
	GLaunchLoop.Exit();
#endif

#if WITH_APPLICATION_CORE
	FPlatformApplicationMisc::TearDown();
#endif
	UE::MainLoop::ExitPlatform();
	UE::MainLoop::ExitConfig();
	UE::MainLoop::ExitLogging();
	FTraceAuxiliary::Shutdown();
	AutoRTFM::Shutdown();
}

void FEngineLoop::PostInitRHI()
{
#if WITH_ENGINE
	TArray<uint32> PixelFormatByteWidth;
	PixelFormatByteWidth.AddUninitialized(PF_MAX);
	for (int i = 0; i < PF_MAX; i++)
	{
		PixelFormatByteWidth[i] = GPixelFormats[i].BlockBytes;
	}
	RHIPostInit(PixelFormatByteWidth);

	if (FApp::CanEverRender())
	{
		// perform an early check of hardware capabilities
		EShaderPlatform ShaderPlatform = GMaxRHIShaderPlatform;

		const UE::StereoRenderUtils::FStereoShaderAspects Aspects(ShaderPlatform);

		UE::StereoRenderUtils::LogISRInit(Aspects);
		
		// Initialize system textures
		ENQUEUE_RENDER_COMMAND(InitializeSystemTextures)([](FRHICommandListImmediate& RHICmdList)
		{
			GetRendererModule().InitializeSystemTextures(RHICmdList);
		});
	}

#endif
}

void FEngineLoop::PreInitHMDDevice()
{
#if WITH_ENGINE && !UE_SERVER
	if (!FParse::Param(FCommandLine::Get(), TEXT("nohmd")) && !FParse::Param(FCommandLine::Get(), TEXT("emulatestereo")))
	{
		// Get a list of modules that implement this feature
		FName Type = IHeadMountedDisplayModule::GetModularFeatureName();
		IModularFeatures& ModularFeatures = IModularFeatures::Get();
		TArray<IHeadMountedDisplayModule*> HMDModules = ModularFeatures.GetModularFeatureImplementations<IHeadMountedDisplayModule>(Type);

		// Check whether the user passed in an explicit HMD module on the command line
		FString ExplicitHMDName;
		bool bUseExplicitHMDName = FParse::Value(FCommandLine::Get(), TEXT("hmd="), ExplicitHMDName);

		// Iterate over modules, checking ExplicitHMDName and calling PreInit
		for (auto HMDModuleIt = HMDModules.CreateIterator(); HMDModuleIt; ++HMDModuleIt)
		{
			IHeadMountedDisplayModule* HMDModule = *HMDModuleIt;


			bool bUnregisterHMDModule = false;
			if (bUseExplicitHMDName)
			{
				TArray<FString> HMDAliases;
				HMDModule->GetModuleAliases(HMDAliases);
				HMDAliases.Add(HMDModule->GetModuleKeyName());

				bUnregisterHMDModule = true;
				for (const FString& HMDModuleName : HMDAliases)
				{
					if (ExplicitHMDName.Equals(HMDModuleName, ESearchCase::IgnoreCase))
					{
						bUnregisterHMDModule = !HMDModule->PreInit();
						break;
					}
				}
			}
			else
			{
				bUnregisterHMDModule = !HMDModule->PreInit();
			}

			if (bUnregisterHMDModule)
			{
				// Unregister modules which don't match ExplicitHMDName, or which fail PreInit
				ModularFeatures.UnregisterModularFeature(Type, HMDModule);
			}
		}
		// Note we do not disable or warn here if no HMD modules matched ExplicitHMDName, as not all HMD plugins have been loaded yet.
	}
#endif // #if WITH_ENGINE && !UE_SERVER
}

void FPreInitContext::Cleanup()
{
#if WITH_ENGINE && !UE_SERVER
	SlateRenderer = nullptr;
#endif // WITH_ENGINE && !UE_SERVER

	delete SlowTaskPtr;
	SlowTaskPtr = nullptr;
}

#undef LOCTEXT_NAMESPACE
