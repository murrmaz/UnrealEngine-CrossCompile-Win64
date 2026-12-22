// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;
using System.IO;

public class UnrealEd : ModuleRules
{
	public UnrealEd(ReadOnlyTargetRules Target) : base(Target)
	{
		bRequiresPlatformSDK = true;

		if(!Target.bCompileAgainstEditor)
		{
			throw new BuildException("Unable to instantiate UnrealEd module for non-editor targets.");
		}

		bEnableExceptions = !Target.bUseAutoRTFMCompiler;

		PrivatePCHHeaderFile = "Private/UnrealEdPrivatePCH.h";
		SharedPCHHeaderFile = "Public/UnrealEdSharedPCH.h";

		PrivateIncludePathModuleNames.AddRange(
			new string[]
			{
				"DistributedBuildInterface",
				"StructViewer",
				"MainFrame",
				"TurnkeySupport",
				"MessagingCommon",
				"MovieSceneCapture",
				"PlacementMode",
				"Settings",
				"SettingsEditor",
				"ViewportSnapping",
				"SourceCodeAccess",
				"OutputLog",
				"PortalServices",
				"PhysicsAssetEditor",
				"Media",
				"VirtualTexturingEditor",
				"HotReload",
				"StaticMeshEditor",
				"WorkspaceMenuStructure",
				"LandscapeEditor",
				"Blutility",
				"SlateReflector",
				"PackagesDialog",
				"GraphEditor",
				"SourceControlWindows",
				"GameProjectGeneration", // FGameProjectGenerationModule, name-loaded
				"LevelEditor", // FLevelEditorModule vtable + ILevelEditorBridge, name-loaded
				"MaterialEditor", // IMaterialEditorModule vtable, name-loaded
				"Kismet", // IBlueprintEditor/BlueprintEditorModule.h type-only use; linked via IBlueprintEditorBridge
				"BlueprintGraph", // KismetEditorUtilities.h/KismetReinstanceUtilities.h/K2Node.h type-only use; linked via IBlueprintGraphBridge
			}
		);

		PublicDependencyModuleNames.AddRange(
			new string[]
			{
				"AssetDefinition",
				"Cooker",
				"Core",
				"CoreUObject",
				"ApplicationCore",
				"DirectoryWatcher",
				"Documentation",
				"Engine",
				"Json",
				"Projects",
				"PropertyEditor",
				"SandboxFile",
				"Slate",
				"SlateCore",
				"EditorFramework",
				"EditorViewport",
				"SourceControl",
				"UncontrolledChangelists",
				"UnrealEdMessages",
				"HTTP",
				"AutomationController",
				"Localization",
				"LocalizationPipeline",
				"NetworkFileSystem",
				"UMG",
				"NavigationSystem",
				"ISMPool",
				"MeshDescription",
				"StaticMeshDescription",
				"SkeletalMeshDescription",
				"MaterialShaderQualitySettings",
				"EditorSubsystem",
				"InteractiveToolsFramework",
				"TypedElementFramework",
				"TypedElementRuntime",
				"InterchangeCore",
				"InterchangeEngine",
				"DeveloperToolSettings",
				"SubobjectDataInterface",
				"PhysicsUtilities",
				"ToolWidgets",
				"WidgetRegistration",
				"GameplayTasks",
				"TargetPlatform",
				"CommonMenuExtensions",
				"InteractiveVisualizers",
				"ModelessTools",
				"AnimGraphRuntime",
				"ToolsetCore",
			}
		);

		PrivateDependencyModuleNames.AddRange(
			new string[]
			{
				"AutoRTFM",
				"ImageCore",
				"AssetRegistry",
				"EditorStyle",
				"AssetTagsEditor",
				"BSPUtils",
				"LevelSequence",
				"AppFramework",
				"CinematicCamera",
				"CookMetadata",
				"CurveEditor",
				"DerivedDataBuildExecutor",
				"DerivedDataCache",
				"Zen",
				"DesktopPlatform",
				"LauncherPlatform",
				"EngineRuntime", // Scalability::BenchmarkQualityLevels (EditorSettings.cpp)
				"MeshBuild", // GetEditorMeshBuilderProvider (FbxSkeletalMeshImport.cpp)
				"EngineSettings",
				"IESFile",
				"ImageWrapper",
				"ImageWriteQueue",
				"InputCore",
				"JsonObjectGraph",
				"LauncherServices",
				"MessageLog",
				"PakFile",
				"RawMesh",
				"MeshUtilitiesCommon",
				"SkeletalMeshUtilitiesCommon",
				"TextureUtilitiesCommon",
				"RenderCooker",
				"RenderCore",
				"RHI",
				"ShaderLibraryBuild",
				"Sockets",
				"SwarmInterface",
				"TargetPlatform",
				"TargetDeviceServices",
				"EditorWidgets",
				"JsonUtilities",
				"Landscape",
				"Foliage",
				"MaterialBuild",
				"MaterialUtilities",
				"AddContentDialog",
				"HierarchicalLODUtilities",
				"Analytics",
				"AnalyticsET",
				"MovieScene",
				"MovieSceneTracks",
				"ClothingSystemRuntimeInterface",
				"ClothingSystemRuntimeCommon",
				"PakFileUtilities",
				"TimeManagement",
				"ScriptDisassembler",
				"ToolMenus",
				"FreeImage",
				"IoStoreUtilities",
				"EditorInteractiveToolsFramework",
				"TraceLog",
				"TraceAnalysis",
				"TraceServices",
				"DeveloperSettings",
				"MaterialBaking",
				"CookOnTheFly",
				"CookOnTheFlyNetServer",
				"Zen",
				"BuildSettings",
				"HeadMountedDisplay",
				"FieldNotification",
				"GeometryCore",
				"Renderer",
				"AudioMixerCore",
				"SignalProcessing",
				"ViewportPanelStyle",
				"GameplayTags",
			}
		);

		DynamicallyLoadedModuleNames.AddRange(
			new string[]
			{
				"AnimGraph", // loaded by GetAnimBlueprintEditorBridge()
				"AssetTools",
				"GraphEditor", // name-loaded by the SGraphEditor shim (Public/GraphEditor.h) and FGraphEditorModule accessors
				"VirtualizationEditor",
				"UniversalObjectLocatorEditor",
				"ToolMenusEditor",
				"MaterialEditor",
				"ViewportInteraction",
				"GameProjectGeneration",
				"LevelEditor",
				"StatsViewer",
				"PixelInspectorModule",
				"FoliageEdit",
				"VREditor",
				"AudioEditor",
				"ClothingSystemEditor",
				"FontEditor",
				"StaticMeshEditor",
				"TextureEditor",
				"UMGEditor",
				"ClassViewer",
				"StructViewer",
				"CollectionManager",
				"ContentBrowser",
				"CurveTableEditor",
				"DataTableEditor",
				"EditorSettingsViewer",
				"InputBindingSettingsViewer",
				"LandscapeEditor",
				"Kismet", // resident from FUnrealEdModule::StartupModule on; bridge + provider bind at DLL static-init
				"BlueprintGraph", // resident from FUnrealEdModule::StartupModule on; bridge + Kismet2 providers bind at DLL static-init
				"DetailCustomizations",
				"ComponentVisualizers",
				"MainFrame",
				"TurnkeySupport",
				"PackagesDialog",
				"Persona",
				"PhysicsAssetEditor",
				"SettingsEditor",
				"StringTableEditor",
				"Blutility",
				"ScriptableEditorWidgets",
				"WorkspaceMenuStructure",
				"PlacementMode",
				"MeshUtilities",
				"MergeActors",
				"RenderResourceViewer",
				"ProjectSettingsViewer",
				"BehaviorTreeEditor",
				"ViewportSnapping",
				"GameplayTasksEditor",
				"UndoHistory",
				"SourceCodeAccess",
				"HotReload",
				"PortalProxies",
				"PortalServices",
				"OverlayEditor",
				"ClothPainter",
				"Media",
				"VirtualTexturingEditor",
				"WorldBookmark",
				"WorldPartitionEditor",
				"CSVtoSVG",
				"SourceControlWindowExtender",
				"AnimationSettings",
				"GameplayDebuggerEditor",
				"StructUtilsTestSuite"
			}
		);

		if (Target.bBuildTargetDeveloperTools)
		{
			PrivateIncludePathModuleNames.AddRange(
				new string[] {
					"ProjectTargetPlatformEditor",
				}
			);

			DynamicallyLoadedModuleNames.AddRange(
				new string[] {
					"SessionFrontend",
					"ProjectLauncher",
					"DeviceManager",
					"ProjectTargetPlatformEditor",
					"PListEditor",
					"TraceInsights",
				}
			);
		}

		// Add include directory for Lightmass
		PublicIncludePaths.Add("Programs/UnrealLightmass/Public");

		PublicIncludePathModuleNames.AddRange(
			new string[] {
				"AssetRegistry",
				"AssetTagsEditor",
				"AssetTools",
				"CollectionManager",
				"ContentBrowser",
				"MeshUtilities",
				"MeshBuild", // FOverlappingThresholds (FbxImporter.h)
				"GameplayTasks",
				"PropertyEditor",
				"ClassViewer",
			}
		);


		if (Target.Platform == UnrealTargetPlatform.Win64)
		{
			PublicDependencyModuleNames.Add("AudioMixerXAudio2");

			PrivateDependencyModuleNames.Add("WindowsPlatformFeatures");
			PrivateDependencyModuleNames.Add("GameplayMediaEncoder");
			PrivateDependencyModuleNames.Add("ASDCore");

			AddEngineThirdPartyPrivateStaticDependencies(Target,
				"UEOgg",
				"Vorbis",
				"VorbisFile"
			);
		}

		AddEngineThirdPartyPrivateStaticDependencies(Target,
			"FBX",
			"FreeType2"
		);

		SetupModulePhysicsSupport(Target);


		if (Target.bCompileRecast)
		{
			PrivateDependencyModuleNames.Add("Navmesh");
			PublicDefinitions.Add("WITH_RECAST=1");
			if (Target.bCompileNavmeshSegmentLinks)
			{
				PublicDefinitions.Add("WITH_NAVMESH_SEGMENT_LINKS=1");
			}
			else
			{
				PublicDefinitions.Add("WITH_NAVMESH_SEGMENT_LINKS=0");
			}

			if (Target.bCompileNavmeshClusterLinks)
			{
				PublicDefinitions.Add("WITH_NAVMESH_CLUSTER_LINKS=1");
			}
			else
			{
				PublicDefinitions.Add("WITH_NAVMESH_CLUSTER_LINKS=0");
			}
		}
		else
		{
			PublicDefinitions.Add("WITH_RECAST=0");
			PublicDefinitions.Add("WITH_NAVMESH_CLUSTER_LINKS=0");
			PublicDefinitions.Add("WITH_NAVMESH_SEGMENT_LINKS=0");
		}

		if (Target.bWithLiveCoding)
		{
			PrivateIncludePathModuleNames.Add("LiveCoding");
		}

		// Unreal editor adds delegates that are triggered in `UObject` construction and thus
		// requires transactional support.
		AutoRTFM.DefaultMode = AutoRTFMMode.Enabled;
	}
}
