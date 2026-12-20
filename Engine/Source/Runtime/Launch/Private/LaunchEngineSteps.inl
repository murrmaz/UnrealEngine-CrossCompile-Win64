// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Part of LaunchLoop.cpp, which programs compile into their own module, so this cannot be a source file of Launch.
// What an engine target starts between FEngineLoop::AppInit and the RHI, as one step table that runs top to bottom.

#if WITH_ENGINE

// allow for game explorer processing (including parental controls) and firewalls installation
static void RunCommandLineCommands(UE::MainLoop::FContext&)
{
	if (!FPlatformMisc::CommandLineCommands())
	{
		FPlatformMisc::RequestExit(false, TEXT("FEngineLoop::PreInitPreStartupScreen.CommandLineCommands"));
	}
}

#if !UE_EDITOR
// UE_EDITOR doesn't care the meaning of the token except for a few special cases (FooCommandlet, -run=, -game, -server)
// But when running without UE_EDITOR, we look up the token as a class to see if it is a commandlet name prefix
static void SelectLateCommandletMode(UE::MainLoop::FContext& Context)
{
	FLaunchMode& Mode = *Context.Find<FLaunchMode>(GLaunchModeStep);
	FString LateCommandletName;
	if (!Mode.IsModeSelected())
	{
		//@hack: We need to set these before calling StaticLoadClass so all required data gets loaded for the commandlets.
		TGuardValue<bool> ScopedGIsClient(GIsClient, true);
		TGuardValue<bool> ScopedGIsServer(GIsServer, true);
#if WITH_EDITOR
		TGuardValue<bool> ScopedGIsEditor(GIsEditor, true);
#endif // WITH_EDITOR
		TGuardValue<bool> ScopedGIsRunningCommandlet(PRIVATE_GIsRunningCommandlet, true);

		// Take the first non-switch command-line parameter (i.e. one not starting with a dash). We will check if it's possibly a commandlet.
		const FString* NonSwitchParam = Mode.TokenArray.FindByPredicate(
			[](const FString& Token)
			{
				return Token[0] != TCHAR('-');
			}
		);

		bool bIsPossiblyCommandletName = NonSwitchParam != nullptr;
		if (bIsPossiblyCommandletName)
		{
			FString CommandletName = *NonSwitchParam;

			if (!CommandletName.EndsWith(TEXT("Commandlet")))
			{
				CommandletName += TEXT("Commandlet");
			}

			UClass* TempCommandletClass = FindFirstObject<UClass>(*CommandletName, EFindFirstObjectOptions::None, ELogVerbosity::Warning, TEXT("Looking for commandlet class"));
			if (TempCommandletClass)
			{
				checkf(TempCommandletClass->IsChildOf(UCommandlet::StaticClass()), TEXT("It is not valid to have a class that ends with \"Commandlet\" that is not a UCommandlet subclass."));

				LateCommandletName = CommandletName;
			}
		}
	}
	if (!LateCommandletName.IsEmpty())
	{
		Mode.SetIsRunningAsCommandlet(LateCommandletName);
	}

	// In non-UE_EDITOR configuration this is the point where know enough to finish the mode decision and decide between commandlet or client
	if (!Mode.IsModeSelected())
	{
		Mode.SetIsRunningAsRegularClient();
	}
}
#endif

#if UE_ALLOW_ENGINE_STDIO_OUTPUT
// If std out device hasn't been initialized yet (there was no -stdout param in the command line) and
// we meet all the criteria, initialize it now.
static void InitLateStdOut(UE::MainLoop::FContext& Context)
{
	const FLaunchMode& Mode = *Context.Find<FLaunchMode>(GLaunchModeStep);
	if (!GScopedStdOut && !Mode.bHasEditorToken && !Mode.bIsRegularClient && !Mode.bIsRunningAsDedicatedServer)
	{
		SCOPED_BOOT_TIMING("InitializeStdOutDevice");

		InitializeStdOutDevice();
	}
}
#endif // UE_ALLOW_ENGINE_STDIO_OUTPUT

#if WITH_EDITOR
static void CheckCookTargetPlatforms(UE::MainLoop::FContext& Context)
{
	if (IsRunningCookCommandlet())
	{
		ITargetPlatformManagerModule* TargetPlatformManager = GetTargetPlatformManager(false);
		FString InitErrors;
		if (TargetPlatformManager && TargetPlatformManager->HasInitErrors(&InitErrors))
		{
			RequestEngineExit(InitErrors);
			Context.RequestExit(TEXT("The target platforms of the cook failed to initialize"), 1);
		}
	}
}
#endif

static void LoadPlatformFeatures(UE::MainLoop::FContext&)
{
	SCOPED_BOOT_TIMING("IPlatformFeaturesModule::Get()");
	// allow the platform to start up any features it may need
	IPlatformFeaturesModule::Get();
}

static void InitPhysics(UE::MainLoop::FContext& Context)
{
	SCOPED_BOOT_TIMING("InitGamePhys");
	// Init physics engine before loading anything, in case we want to do things like cook during post-load.
	if (!InitGamePhys())
	{
		// If we failed to initialize physics we cannot continue.
		Context.RequestExit(TEXT("Failed to initialize physics"), 1);
	}
}

static void CleanShaderWorkingDirectory(UE::MainLoop::FContext&)
{
	bool bShouldCleanShaderWorkingDirectory = true;

	// Only clean the shader working directory if we are the first instance, to avoid deleting files in use by other instances
	//@todo - check if any other instances are running right now
	bShouldCleanShaderWorkingDirectory = FPlatformProcess::IsFirstInstance();

	if (bShouldCleanShaderWorkingDirectory && !FParse::Param(FCommandLine::Get(), TEXT("Multiprocess")))
	{
		SCOPED_BOOT_TIMING("FPlatformProcess::CleanShaderWorkingDirectory");

		// get shader path, and convert it to the userdirectory
		for (const auto& SHaderSourceDirectoryEntry : AllShaderSourceDirectoryMappings())
		{
			FString ShaderDir = FString(FPlatformProcess::BaseDir()) / SHaderSourceDirectoryEntry.Value;
			FString UserShaderDir = IFileManager::Get().ConvertToAbsolutePathForExternalAppForWrite(*ShaderDir);
			FPaths::CollapseRelativeDirectories(ShaderDir);

			// make sure we don't delete from the source directory
			if (ShaderDir != UserShaderDir)
			{
				IFileManager::Get().DeleteDirectory(*UserShaderDir, false, true);
			}
		}

		FPlatformProcess::CleanShaderWorkingDir();
	}
}

#if !UE_BUILD_SHIPPING
static void InitDemoMode(UE::MainLoop::FContext&)
{
	GIsDemoMode = FParse::Param(FCommandLine::Get(), TEXT("DEMOMODE"));
}
#endif

// InitEngineTextLocalization loads Paks, needs Oodle to be setup before here
static void InitEngineTextLocalizationStep(UE::MainLoop::FContext&)
{
	InitEngineTextLocalization();
}

static void InitHighDPI(UE::MainLoop::FContext&)
{
	bool bForceEnableHighDPI = false;
	// This must be called before any window (including the splash screen is created
	FSlateApplication::InitHighDPI(bForceEnableHighDPI);
}

static void InitStringTableBridge(UE::MainLoop::FContext&)
{
	UStringTable::InitializeEngineBridge();
}

static void InitAudioThread(UE::MainLoop::FContext&)
{
	if (FApp::ShouldUseThreadingForPerformance() && FPlatformMisc::AllowAudioThread())
	{
		bool bUseThreadedAudio = false;
		if (!GIsEditor)
		{
			GConfig->GetBool(TEXT("Audio"), TEXT("UseAudioThread"), bUseThreadedAudio, GEngineIni);
		}
		FAudioThread::SetUseThreadedAudio(bUseThreadedAudio);
	}
}

// Ensure engine localization has loaded before we show the splash
static void WaitForEngineLocalization(UE::MainLoop::FContext&)
{
	FTextLocalizationManager::Get().WaitForAsyncTasks();
}

static void CreateSlateApplication(UE::MainLoop::FContext& Context)
{
	const FLaunchMode& Mode = *Context.Find<FLaunchMode>(GLaunchModeStep);
	// Are we creating a slate application?
	bool bSlateApplication = !IsRunningDedicatedServer() && (Mode.bIsRegularClient || Mode.bHasEditorToken);
	if (bSlateApplication)
	{
		if (FPlatformProcess::SupportsMultithreading() && !FParse::Param(FCommandLine::Get(), TEXT("RenderOffScreen")))
		{
			SCOPED_BOOT_TIMING("FPlatformSplash::Show()");
			FPlatformSplash::Show();
		}

#if WITH_EDITOR
		// -game runs use the cooked game's default. It is set at constructor priority so config and the command line can still override it.
		if (Mode.bIsRegularClient)
		{
			if (IConsoleVariable* CVar = IConsoleManager::Get().FindConsoleVariable(TEXT("Slate.EnableGlobalInvalidation")))
			{
				CVar->Set(true, ECVF_SetByConstructor);
			}
		}
#endif

		{
			// Init platform application
			SCOPED_BOOT_TIMING("FSlateApplication::Create()");
			FSlateApplication::Create();
		}
		
		// Start the dedicated input-poller thread (no-op when input.UseInputThread is 0 or the platform doesn't support it)
#if WITH_APPLICATION_CORE
		{
			SCOPED_BOOT_TIMING("FInputThread::Startup()");
			FInputThread::Startup();
		}
#endif
	}
	else
	{
		// If we're not creating the slate application there is some basic initialization
		// that it does that still must be done. The key table is filled by the EngineRuntime keys step.
		FSlateApplication::InitializeCoreStyle();
	}
}

static void LoadAllCultureData(UE::MainLoop::FContext&)
{
	if (GIsEditor && GPreloadAllCultureData)
	{
		// The editor makes use of all cultures in its UI, so pre-load the resource data now to avoid a hitch later
		FInternationalization::Get().LoadAllCultureData();
	}

	FEmbeddedCommunication::ForceTick(3);

	GLaunch.PreInit.SlowTaskPtr->EnterProgressFrame(5);
}

#if USE_LOCALIZED_PACKAGE_CACHE
static void InitPackageLocalizationCache(UE::MainLoop::FContext&)
{
	FPackageLocalizationManager::Get().InitializeFromLazyCallback([](FPackageLocalizationManager& InPackageLocalizationManager)
	{
		InPackageLocalizationManager.InitializeFromCache(MakeShareable(new FEnginePackageLocalizationCache()));
	});
}
#endif	// USE_LOCALIZED_PACKAGE_CACHE

static void CommitShaderParametersMetadata(UE::MainLoop::FContext&)
{
	SCOPED_BOOT_TIMING("FShaderParametersMetadataRegistration::CommitAll()");
	FShaderParametersMetadataRegistration::CommitAll();
}

static void CommitShaderTypes(UE::MainLoop::FContext&)
{
	SCOPED_BOOT_TIMING("FShaderTypeRegistration::CommitAll()");
	FShaderTypeRegistration::CommitAll();
}

static void InitUniformBufferStructs(UE::MainLoop::FContext&)
{
	SCOPED_BOOT_TIMING("FUniformBufferStruct::InitializeStructs()");
	FShaderParametersMetadata::InitializeAllUniformBufferStructs();
}

static const UE::MainLoop::FStep GLaunchEngineSteps[] =
{
	{ .Id = "Launch.CommandLineCommands", .Function = RunCommandLineCommands },
#if !UE_EDITOR
	{ .Id = "Launch.LateCommandletMode", .Function = SelectLateCommandletMode },
#endif
#if UE_ALLOW_ENGINE_STDIO_OUTPUT
	{ .Id = "Launch.LateStdOut", .Function = InitLateStdOut },
#endif
#if WITH_EDITOR
	{ .Id = "Launch.CookTargetPlatforms", .Function = CheckCookTargetPlatforms },
#endif
	{ .Id = "Launch.PlatformFeatures", .Function = LoadPlatformFeatures },
	{ .Id = "Launch.Physics", .Function = InitPhysics },
	{ .Id = "Launch.CleanShaderWorkingDirectory", .Function = CleanShaderWorkingDirectory },
#if !UE_BUILD_SHIPPING
	{ .Id = "Launch.DemoMode", .Function = InitDemoMode },
#endif
	{ .Id = "Launch.EngineTextLocalization", .Function = InitEngineTextLocalizationStep },
	{ .Id = "Launch.HighDPI", .Function = InitHighDPI },
	{ .Id = "Launch.StringTableBridge", .Function = InitStringTableBridge },
	{ .Id = "Launch.AudioThread", .Function = InitAudioThread },
	{ .Id = "Launch.EngineLocalizationWait", .Function = WaitForEngineLocalization },
	{ .Id = "Launch.SlateApplication", .Function = CreateSlateApplication },
	{ .Id = "Launch.CultureData", .Function = LoadAllCultureData },
#if USE_LOCALIZED_PACKAGE_CACHE
	{ .Id = "Launch.PackageLocalizationCache", .Function = InitPackageLocalizationCache },
#endif
	{ .Id = "Launch.ShaderParametersMetadata", .Function = CommitShaderParametersMetadata },
	{ .Id = "Launch.ShaderTypesCommit", .Function = CommitShaderTypes },
	{ .Id = "Launch.UniformBufferStructs", .Function = InitUniformBufferStructs },
};

#endif // WITH_ENGINE
