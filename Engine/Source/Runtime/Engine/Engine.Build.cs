// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;
using System.IO;

[FileSetWatch("ShaderCacheCode", "Private/Materials/**/*.h", "Private/Materials/**/*.cpp")]
[FileSetWatch("ShaderCacheCode", "Private/ShaderCompiler/**/*.h", "Private/ShaderCompiler/**/*.cpp")]
[FileSetWatch("ShaderCacheCode", "Private/Shader/**/*.h", "Private/Shader/**/*.cpp")]
[FileSetWatch("ShaderCacheCode", "Public/MaterialCompiler.h")]
[FileSetWatch("ShaderCacheCode", "Public/ShaderCompiler.h")]
[FileSetWatch("ShaderCacheCode", "Public/Shader/**/*.h", "Public/Shader/**/*.inl")]
public class Engine : ModuleRules
{
	public Engine(ReadOnlyTargetRules Target) : base(Target)
	{
		NumIncludedBytesPerUnityCPPOverride = 589824; // best unity size found from using UBT ProfileUnitySizes mode

		PrivatePCHHeaderFile = "Private/EnginePrivatePCH.h";

		SharedPCHHeaderFile = "Public/EngineSharedPCH.h";

		PublicIncludePathModuleNames.AddRange([
			"AudioExtensions",
			"AudioMixerCore",
			"InputCore",
			"MovieSceneCapture", 
			"PacketHandler", 
			"Renderer",
			"RHI",
			"Shaders",
			"DownlinkBandwidthAllocator",
		]);

		PrivateIncludePaths.AddRange([
			Path.Combine(GetModuleDirectory("NetCore"), "Private"),
		]);

		PrivateIncludePathModuleNames.AddRange([
			"DerivedDataCache",
			"DesktopPlatform",
			"DistributedBuildInterface",
			"TargetPlatform",
			"ImageWrapper",
			"ImageWriteQueue",
			"HeadMountedDisplay",
			"EyeTracker",
			"MRMesh",
			"Advertising",
			"AutomationWorker",
			"DownlinkBandwidthAllocator",
		]);

		if (Target.Configuration != UnrealTargetConfiguration.Shipping || Target.bCompileAgainstEditor)
		{
			PrivateIncludePathModuleNames.AddRange([
				"SlateReflector",
				"TranslationEditor",
			]);

			DynamicallyLoadedModuleNames.AddRange([
				"SlateReflector",
				"TranslationEditor",
			]);

			PrivateDependencyModuleNames.AddRange([
				"EditorAnalyticsSession"
			]);
		}

		PublicDependencyModuleNames.AddRange([
				"AnimationCore",
				"Core",
				"CoreOnline",
				"CoreUObject",
				"FieldNotification",
				"NetCore",
				"ImageCore",
				"Json",
				"JsonUtilities",
				"SlateCore",
				"Slate",
				"InputCore",
				"Messaging",
				"MessagingCommon",
				"RenderCore",
				"Curves",
				"EngineCore",
				"RenderAssets",
				"ShaderCompiling",
				"AnalyticsET",
				"RHI",
				"Sockets",
				"AssetRegistry", // Here until we update all modules using AssetRegistry to add a dependency on it
				"EngineMessages",
				"EngineSettings",
				"SynthBenchmark",
				"PacketHandler",
				"RenderScene",
				"AudioPlatformConfiguration",
				"MeshDescription",
				"StaticMeshDescription",
				"SkeletalMeshDescription",
				"PakFile",
				"NetworkReplayStreaming",
				"PhysicsCore",
				"SignalProcessing",
				"StateStream",
				"AudioExtensions",
				"DeveloperSettings",
				"AudioLinkCore",
				"CookOnTheFly",
				"IoStoreOnDemandCore",
				"ToolsetCore"
		]);

		// Dependents of Engine keep linking what moved to these modules.
		PublicLinkDependencyModuleNames.AddRange([
			"AnimationCore", // FBoneReference
			"Curves",
			"EngineCore",
			"RenderAssets",
			"RenderCore", // FRenderTarget
			"RenderScene",
			"ShaderCompiling",
		]);

		// No public header of Engine includes EngineRuntime: a module that calls it adds it itself
		PrivateDependencyModuleNames.Add("EngineRuntime");

		if (Target.bCompileAgainstApplicationCore)
		{
			PublicDependencyModuleNames.Add("ApplicationCore");
			// Dependents of Engine keep linking FSystemResolution, which moved there
			PublicLinkDependencyModuleNames.Add("ApplicationCore");
		}

		if (Target.bCompileIoStoreOnDemand)
		{
			PrivateDependencyModuleNames.Add("IoStoreOnDemand");
			PublicDefinitions.Add("UE_WITH_IOSTOREONDEMAND=1");
		}

		// Launch loads these by name when UE_USE_DOWNLINK_BANDWIDTH_TOOLS is 1, and BandwidthDebugDelegates loads the visualizer by name
		if (DownlinkBandwidthAllocator.IsDownlinkBandwidthToolingEnabled(Target))
		{
			DynamicallyLoadedModuleNames.AddRange(["BandwidthDebugDelegates", "DownlinkBandwidthMeasurementTool", "ClientBandwidthDebugVisualizer", "DownlinkBandwidthAllocator"]);
		}

		PublicIncludePathModuleNames.AddRange([
				"TypedElementFramework",
				"TypedElementRuntime",
				"NetCore",
				"RenderCore",
				"CoreUObject",
				"CoreOnline",
				"PhysicsCore",
				"ChaosCore",
				"DeveloperSettings",
				"NetCommon",
				"Slate",
				"Sockets",
				"MeshDescription",
				"MaterialShaderQualitySettings"
		]);

		PrivateDependencyModuleNames.AddRange([
				"AutoRTFM",
				"AppFramework",
				"BuildSettings",
				"Networking",
				"Projects",
				"TypedElementFramework",
				"TypedElementRuntime",
				"MaterialShaderQualitySettings",
				"MoviePlayerProxy",
				"Analytics",
				"AudioMixerCore",
				"IntelISPC",
				"TraceLog",
				"Icmp",
				"UniversalObjectLocator",
				"XmlParser",
				"IoStoreOnDemand",
				"HTTP",
				"GeometryCore",
				"AsyncFunctionResult",
		]);

		if (Target.bBuildWithEditorOnlyData)
		{
			// IEditorMeshBuilderProvider, the static mesh derived data key inputs, and the Nanite builder's mesh sections
			// (Nanite/NaniteMeshDataSection.h, NaniteResources.cpp). Public, and linked into Engine's dependents: the static
			// mesh source models and their editor data partial (Engine/StaticMeshSourceData.h, StaticMeshEditorData.h) live
			// there, and the modules that use them include them only where editor-only data is built, which is where they
			// reach MeshBuild through Engine.
			PublicDependencyModuleNames.Add("MeshBuild");
			PublicLinkDependencyModuleNames.Add("MeshBuild");
		}

		if (Target.bBuildWithEditorOnlyData && Target.bBuildEditor)
		{
			// The SparseVolumeTexture module containing the importer is only loaded and used in the editor.
			DynamicallyLoadedModuleNames.Add("SparseVolumeTexture");
			AddEngineThirdPartyPrivateStaticDependencies(Target,
				"UEWavComp"
				);
		}

		// Cross platform Audio Codecs: (we build here, but don't depend on them directly)
		DynamicallyLoadedModuleNames.Add("RadAudioDecoder");
		DynamicallyLoadedModuleNames.Add("BinkAudioDecoder");
		DynamicallyLoadedModuleNames.Add("VorbisAudioDecoder");
		DynamicallyLoadedModuleNames.Add("OpusAudioDecoder");
		DynamicallyLoadedModuleNames.Add("AdpcmAudioDecoder");
		
		DynamicallyLoadedModuleNames.Add("EyeTracker");

		if (Target.Configuration != UnrealTargetConfiguration.Shipping)
		{
			PrivateIncludePathModuleNames.Add("Localization");
			DynamicallyLoadedModuleNames.Add("Localization");
		}

		// to prevent "causes WARNING: Non-editor build cannot depend on non-redistributable modules."
		if (Target.bCompileAgainstEditor)
		{

			PublicDependencyModuleNames.AddRange([
				"TextureBuildUtilities",
				"Horde"
			]);

			// for now we depend on these
			PrivateDependencyModuleNames.AddRange([
				"RawMesh",
				"Zen"
			]);

			// editor telemetry events
			PrivateDependencyModuleNames.Add("EditorToolEvents");
		}

		PrivateIncludePathModuleNames.AddRange([
			"MessagingRpc",
			"PortalRpc",
			"PortalServices",
		]);

		if (Target.bCompileAgainstEditor)
		{
			// these modules require variadic templates
			PrivateDependencyModuleNames.AddRange([
				"MessagingRpc",
				"PortalRpc",
				"PortalServices",
			]);
		}

		if (Target.bCompileAgainstEditor)
		{
			PrivateIncludePathModuleNames.Add("Foliage");
		}

		DynamicallyLoadedModuleNames.AddRange([
			"AudioMixer",
			"AnimGraphRuntime",
			"CinematicCamera",
			"GameplayTags",
			"MovieScene",
			"MovieSceneCapture",
			"MovieSceneTracks",
			"Landscape",
			"LevelSequence",
			"HeadMountedDisplay",
			"MRMesh",
			"StreamingPauseRendering",
			"TimeManagement",
			"UMG",
		]);

		if (Target.Type != TargetType.Server)
		{
			PrivateIncludePathModuleNames.AddRange([
				"Media",
				"SlateNullRenderer",
				"SlateRHIRenderer"
			]);

			DynamicallyLoadedModuleNames.AddRange([
				"Media",
				"SlateNullRenderer",
				"SlateRHIRenderer"
			]);
		}

		if (Target.Type == TargetType.Server || Target.Type == TargetType.Editor)
		{
			PrivateDependencyModuleNames.Add("PerfCounters");
		}

		if (Target.bCompileAgainstEditor)
		{
			PrivateIncludePathModuleNames.Add("MeshUtilities");
			DynamicallyLoadedModuleNames.Add("MeshUtilities");

			PrivateIncludePathModuleNames.Add("MeshUtilitiesCommon");

			PublicIncludePathModuleNames.Add("AnimationDataController");
			DynamicallyLoadedModuleNames.Add("AnimationDataController");

			PublicIncludePathModuleNames.Add("AnimationBlueprintEditor");
			DynamicallyLoadedModuleNames.Add("AnimationBlueprintEditor");

			PrivateDependencyModuleNames.AddRange([
				"RawMesh"
			]);

			// CollisionAnalyzer's ICollisionAnalyzer interface now lives in Engine; the module is reached
			// via GetCollisionAnalyzer() (by-name load + modular feature), so it is dynamically loaded
			// rather than linked to avoid a circular module reference (CollisionAnalyzer depends on Engine).
			DynamicallyLoadedModuleNames.Add("CollisionAnalyzer");

			// LogVisualizer is only loaded by name (see VisualLogger.cpp exec command) and has no
			// link-time use from Engine, so it is dynamically loaded rather than linked to avoid a
			// circular module reference (LogVisualizer depends on Engine).
			DynamicallyLoadedModuleNames.Add("LogVisualizer");

			// MaterialEditor is loaded by name at editor startup (see FEngineLoop::LoadStartupCoreModules) and binds
			// FMaterialEditorBridge so Engine can reach its editor-only material helpers without a link/circular reference.
			DynamicallyLoadedModuleNames.Add("MaterialEditor");

			if (Target.Platform == UnrealTargetPlatform.Win64)
			{
				DynamicallyLoadedModuleNames.AddRange([
					"WindowsTargetPlatform",
					"WindowsPlatformEditor",
				]);
			}
			else if (Target.Platform == UnrealTargetPlatform.Mac)
			{
				DynamicallyLoadedModuleNames.AddRange([
					"MacTargetPlatform",
					"MacPlatformEditor",
				]);
			}
			else if (Target.IsInPlatformGroup(UnrealPlatformGroup.Unix))
			{
				DynamicallyLoadedModuleNames.AddRange([
					"LinuxTargetPlatform",
					"LinuxPlatformEditor",
				]);
			}
		}

		DynamicallyLoadedModuleNames.AddRange([
			"NullNetworkReplayStreaming",
			"LocalFileNetworkReplayStreaming",
			"HttpNetworkReplayStreaming",
			"Advertising"
		]);

		if (Target.bWithLiveCoding)
		{
			DynamicallyLoadedModuleNames.Add("LiveCoding");
		}

		if (Target.Type != TargetType.Server)
		{
			DynamicallyLoadedModuleNames.AddRange([
				"ImageWrapper"
			]);
		}

		AllowedRestrictedFolders.Add("Private/NotForLicensees");

		if (!Target.bBuildRequiresCookedData && Target.bCompileAgainstEngine)
		{
			PrivateDependencyModuleNames.Add("DeveloperToolSettings");


		}

		DynamicallyLoadedModuleNames.Add("MassCore");
		DynamicallyLoadedModuleNames.Add("MassEntity");
		DynamicallyLoadedModuleNames.Add("MassSignals");

		if (Target.bBuildEditor == true)
		{
			PublicIncludePathModuleNames.AddRange([
				"InterchangeCore",
				"ToolMenus",
			]);

			PrivateIncludePathModuleNames.AddRange([
				"AssetTools",
				"AssetDefinition",
				"Documentation",
				"HierarchicalLODUtilities",
				"NaniteBuilder",
			]);

			PrivateDependencyModuleNames.AddRange([
				"DerivedDataCache",
				"NetworkCacheStores",
				"TextureCompressor"
			]);


			DynamicallyLoadedModuleNames.AddRange([
				"AnimationModifiers",
				"AssetTools",
				"DataLayerEditor", // GetEditorDataLayerStateProvider
				"HierarchicalLODUtilities",
				"LevelInstanceEditor",
				"MeshBuilder", // GetEditorMeshBuilderProvider (MeshBuild) loads it by name
				"NaniteBuilder",
				"MassEntityEditor",
				"SVGDistanceField"
			]);
		}

		SetupModulePhysicsSupport(Target);

		// Engine public headers need to know about some types (enums etc.)
		PublicIncludePathModuleNames.Add("ClothingSystemRuntimeInterface");
		PublicDependencyModuleNames.Add("ClothingSystemRuntimeInterface");

		if (Target.bBuildEditor)
		{
			PrivateDependencyModuleNames.Add("ClothingSystemEditorInterface");
			PublicDependencyModuleNames.Add("MaterialBuild");
			PublicLinkDependencyModuleNames.Add("MaterialBuild");
			PublicDependencyModuleNames.Add("RenderCooker");
			PublicLinkDependencyModuleNames.Add("RenderCooker");
			PrivateIncludePathModuleNames.Add("ClothingSystemEditorInterface");
			PrivateDependencyModuleNames.Add("DesktopPlatform");
		}

		if (Target.Platform == UnrealTargetPlatform.Mac)
		{
			// Allow VirtualTextureUploadCache to use the UpdateTexture path.
			PublicDefinitions.Add("ALLOW_UPDATE_TEXTURE=1");

			PublicFrameworks.AddRange(["AVFoundation", "CoreVideo", "CoreMedia"]);
		}

		if (Target.IsInPlatformGroup(UnrealPlatformGroup.Android))
		{
			PrivateIncludePathModuleNames.Add("AndroidRuntimeSettings");
			PrivateDefinitions.Add("ENABLE_PLATFORM_COMPRESSION_OVERRIDES=1");
		}

		if (Target.IsInPlatformGroup(UnrealPlatformGroup.IOS))
		{
			PublicIncludePathModuleNames.Add("IOSPlatformFeatures");
			PrivateIncludePathModuleNames.Add("IOSRuntimeSettings");
			PrivateDefinitions.Add("ENABLE_PLATFORM_COMPRESSION_OVERRIDES=1");
		}

		PublicDefinitions.Add("GPUPARTICLE_LOCAL_VF_ONLY=0");

		// Add a reference to the stats HTML files referenced by UEngine::DumpFPSChartToHTML. Previously staged by CopyBuildToStagingDirectory.
		if (Target.bBuildEditor || Target.Configuration != UnrealTargetConfiguration.Shipping)
		{
			RuntimeDependencies.Add("$(EngineDir)/Content/Stats/...", StagedFileType.UFS);
		}

		if (Target.bBuildEditor == false && Target.Configuration != UnrealTargetConfiguration.Shipping)
		{
			PublicDefinitions.Add("WITH_ODSC=1");
		}
        else
        {
			PublicDefinitions.Add("WITH_ODSC=0");
		}

		const bool bIrisAddAsPublicDependency = true;
		SetupIrisSupport(Target, bIrisAddAsPublicDependency);

		PrivateDefinitions.Add("UE_DEPRECATE_LEGACY_MATH_CONSTANT_MACRO_NAMES=1");

		bAllowUETypesInNamespaces = true;
	}
}
