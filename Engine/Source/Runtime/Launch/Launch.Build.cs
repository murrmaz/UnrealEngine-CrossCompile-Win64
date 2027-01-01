// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using System.IO;
using System.Linq;
using UnrealBuildTool;
using EpicGames.Core;

public class Launch : ModuleRules
{
	[ConfigFile(ConfigHierarchyType.Engine, "/Script/IOSRuntimeSettings.IOSRuntimeSettings")]
	bool bEnableIOSCrashDump = false;

	protected virtual bool EnableIOSCrashDump
	{
		get
		{
			ConfigCache.ReadSettings(DirectoryReference.FromFile(Target.ProjectFile), Target.Platform, this);
			return bEnableIOSCrashDump;
		}
	}
	
	protected virtual bool bAllowSwiftMain => Target.IsInPlatformGroup(UnrealPlatformGroup.Apple) && Target.Type != TargetType.Editor;
	
	// Whether the platform's RHI modules build without Engine
	protected virtual bool bAllowRenderStepsWithoutEngine => Target.Platform.IsInGroup(UnrealPlatformGroup.Windows) || Target.IsInPlatformGroup(UnrealPlatformGroup.Linux)
		|| (Target.IsInPlatformGroup(UnrealPlatformGroup.Apple) && Target.Platform != UnrealTargetPlatform.VisionOS);

	public Launch(ReadOnlyTargetRules Target) : base(Target)
	{
		bRequiresPlatformSDK = true;

		// Everything that only the WITH_ENGINE code in this module uses is added under this flag, so that a target
		// with bCompileAgainstEngine = false gets a Launch module that does not pull in Engine, Slate or the renderer.
		bool bWithEngine = Target.bCompileAgainstEngine;

		PrivateIncludePathModuleNames.AddRange(new string[] {
				"AutomationTest",
		});

		if (bWithEngine)
		{
			PrivateIncludePathModuleNames.AddRange(new string[] {
					"AutomationController",
			});
		}

		PublicDependencyModuleNames.AddRange(new string[] {
				"BuildSettings",
		});

		PrivateDependencyModuleNames.AddRange(new string[] {
				"Core",
				"CoreUObject",
				"PakFile",
				"Projects",
				"SandboxFile",
				"ApplicationCore",
				"TraceLog",
				"MainLoop",
			});

		if (bWithEngine)
		{
			PrivateDependencyModuleNames.AddRange(new string[] {
					"Engine",
					"InputCore",
					"MaterialShaderQualitySettings",
					"MoviePlayer",
					"MoviePlayerProxy",
					"Networking",
					"RenderCore",
					"RHI",
					"Serialization",
					"Slate",
					"SlateCore",
					"Sockets",
					"Overlay",
					"PreLoadScreen",
					"InstallBundleManager",
				});
		}

		// A game without Engine gets its window, RHI and shaders from MainLoopRenderSteps.inl and
		// MainLoopShaderSteps.inl. EngineRuntime is only linked in: its registered steps load the global
		// shaders, and Launch includes none of its headers but loads it by name. With Engine, Engine brings it.
		bool bWithRenderSteps = !bWithEngine && Target.Type != TargetType.Program && Target.Type != TargetType.Server
			&& bAllowRenderStepsWithoutEngine;
		if (bWithRenderSteps)
		{
			PrivateDefinitions.Add("UE_LAUNCH_RENDER_STEPS=1");
			PrivateDependencyModuleNames.AddRange(new string[] { "EngineCore", "EngineRuntime", "RenderCore", "RHI" });
		}

		// The remote console server runs console commands through Engine
		if (!bWithEngine)
		{
			PrivateDefinitions.Add("WITH_REMOTE_CONSOLE_SERVER=0");
		}

		// Set a macro allowing us to switch between debuggame/development configuration
		if (Target.Configuration == UnrealTargetConfiguration.DebugGame)
		{
			PrivateDefinitions.Add("UE_BUILD_DEVELOPMENT_WITH_DEBUGGAME=1");
		}
		else
		{
			PrivateDefinitions.Add("UE_BUILD_DEVELOPMENT_WITH_DEBUGGAME=0");
		}

		// Enable the LauncherCheck module to be used for platforms that support the Launcher.
		// Projects should set Target.bUseLauncherChecks in their Target.cs to enable the functionality.
		if (Target.bUseLauncherChecks &&
			((Target.Platform == UnrealTargetPlatform.Win64) ||
			(Target.Platform == UnrealTargetPlatform.Mac)))
		{
			PrivateDependencyModuleNames.Add("LauncherCheck");
			PublicDefinitions.Add("WITH_LAUNCHERCHECK=1");
		}
		else
		{
			PublicDefinitions.Add("WITH_LAUNCHERCHECK=0");
		}
		
		PublicDefinitions.Add("UE_ENABLE_IOS_CRASHDUMP=" + (EnableIOSCrashDump ? "1" : "0"));

		if (bWithEngine && Target.Type != TargetType.Server)
		{
			PrivateDependencyModuleNames.AddRange(new string[] {
					"HeadMountedDisplay",
				"MediaUtils",
					"MRMesh",
			});

			if (Target.Platform == UnrealTargetPlatform.Win64)
			{
				DynamicallyLoadedModuleNames.AddRange(new string[] {
					"WindowsPlatformFeatures",
				});
			}

			DynamicallyLoadedModuleNames.AddRange(new string[] {
					"AudioMixerPlatformAudioLink",
					"AudioMixerPlatformNull",
				});

			if (Target.Platform.IsInGroup(UnrealPlatformGroup.Windows))
			{
				PrivateDependencyModuleNames.Add("AgilitySDK");
				DynamicallyLoadedModuleNames.AddRange(new string[] {
					"AudioMixerXAudio2",
					"AudioMixerWasapi",
				});
			}
			else if (Target.Platform == UnrealTargetPlatform.Mac)
			{
				DynamicallyLoadedModuleNames.AddRange(new string[] {
					"AudioMixerCoreAudio",
				});
			}
			else if (Target.IsInPlatformGroup(UnrealPlatformGroup.Unix))
			{
				DynamicallyLoadedModuleNames.Add("AudioMixerSDL");
				PrivateDependencyModuleNames.Add("Json");
			}

			PrivateIncludePathModuleNames.AddRange(new string[] {
				"Media",
					"SlateNullRenderer",
				"SlateRHIRenderer",
			});

			DynamicallyLoadedModuleNames.AddRange(new string[] {
				"Media",
					"SlateNullRenderer",
				"SlateRHIRenderer",
			});
		}

		// UFS clients are not available in shipping builds
		if (Target.Configuration != UnrealTargetConfiguration.Shipping)
		{
			PrivateDependencyModuleNames.AddRange(new string[] {
					"NetworkFile",
					"StreamingFile",
			});

			if (bWithEngine)
			{
				PrivateDependencyModuleNames.Add("AutomationWorker");
			}
		}

		if (bWithEngine && Target.Type != TargetType.Server)
		{
			DynamicallyLoadedModuleNames.Add("Renderer");
		}

		if (Target.bCompileAgainstEngine)
		{
			PrivateIncludePathModuleNames.AddRange(new string[] {
					"MessagingCommon",
			});

			PublicDependencyModuleNames.Add("SessionServices");

			if (Target.bBuildWithEditorOnlyData)
			{
				PrivateDependencyModuleNames.Add("DerivedDataCache");
			}
			else
			{
				PrivateIncludePathModuleNames.Add("DerivedDataCache");
			}

			// LaunchLoop.cpp will still attempt to load XMPP but not all projects require it so it will silently fail unless referenced by the project's build.cs file.
			// DynamicallyLoadedModuleNames.Add("XMPP");

			DynamicallyLoadedModuleNames.AddRange(new string[] {
				"HTTP",
				"MediaAssets",
			});

			PrivateDependencyModuleNames.AddRange(new string[] {
				"ClothingSystemRuntimeNv",
				"ClothingSystemRuntimeInterface"
			});

			if (Target.Configuration != UnrealTargetConfiguration.Shipping)
			{
				PrivateDependencyModuleNames.AddRange(new string[] {
					"FunctionalTesting"
				});
			}
		}

		if (bWithEngine && Target.Configuration != UnrealTargetConfiguration.Shipping)
		{
			DynamicallyLoadedModuleNames.AddRange(new string[] {
				"ProfileVisualizer",
			});
		}

		// The engine can use AutomationController in any connfiguration besides shipping.  This module is loaded
		// dynamically in LaunchLoop.cpp in non-shipping configurations
		if (Target.bCompileAgainstEngine && Target.Configuration != UnrealTargetConfiguration.Shipping)
		{
			DynamicallyLoadedModuleNames.AddRange(new string[] { "AutomationController" });
		}

		if (Target.bBuildEditor == true)
		{
			PrivateDependencyModuleNames.AddRange(new string[] {
					"SourceControl",
					"EditorFramework",
					"UnrealEd",
					"DeveloperToolSettings",
					"DesktopPlatform",
			});

			// Include-path only (no link): the -fuel fast boot loads the FuelRuntime
			// plugin by name and calls it through IFuelRuntimeModule. The interface lives in the
			// low-tier FuelRuntimeAPI module so this stays an engine->engine reference (an
			// engine->plugin reference is forbidden by UBT's module hierarchy). See FuelBoot.cpp.
			PrivateIncludePathModuleNames.Add("FuelRuntimeAPI");

			// ExtraModules that are loaded when WITH_EDITOR=1 is true
			DynamicallyLoadedModuleNames.AddRange(new string[] {
					"AutomationWindow",
					"DerivedDataBuildExecutor",
					"OutputLog",
					"TextureCompressor",
					"MeshUtilities",
					"SourceCodeAccess",
					"EditorStyle"
			});

			if (Target.Platform == UnrealTargetPlatform.Mac)
			{
				PrivateDependencyModuleNames.AddRange(new string[] {
					"MainFrame",
					"Settings",
				});
			}
			else
			{
				DynamicallyLoadedModuleNames.Add("MainFrame");
			}
		}

		if (bWithEngine && Target.IsInPlatformGroup(UnrealPlatformGroup.Android))
		{
			PrivateDependencyModuleNames.Add("OpenGLDrv");
			PrivateDependencyModuleNames.Add("AudioMixerAndroid");

			// these are, for now, only for basic android
			if (Target.Platform == UnrealTargetPlatform.Android)
			{
				DynamicallyLoadedModuleNames.Add("AndroidRuntimeSettings");
				DynamicallyLoadedModuleNames.Add("AndroidLocalNotification");
			}
		}

		if (bAllowSwiftMain)
		{
			SwiftInteropHeader = Path.Combine(ModuleDirectory, "Private/Apple/LaunchCPPToSwift.h");
		}

		if (bWithEngine && ((Target.Platform == UnrealTargetPlatform.Win64) ||
			(Target.IsInPlatformGroup(UnrealPlatformGroup.Linux) && Target.Type != TargetType.Server)))
		{
			// TODO: re-enable after implementing resource tables for OpenGL.
			DynamicallyLoadedModuleNames.Add("OpenGLDrv");
		}

		if (Target.IsInPlatformGroup(UnrealPlatformGroup.Unix))
		{
			PrivateDependencyModuleNames.Add("UnixCommonStartup");
		}

		if (Target.Configuration != UnrealTargetConfiguration.Shipping)
		{
			PrivateDependencyModuleNames.Add("StorageServerClient");
			if (bWithEngine)
			{
				PrivateDependencyModuleNames.Add("StorageServerClientDebug");
			}

			if (Target.Type != TargetType.Program)
			{
				PublicDependencyModuleNames.Add("CookOnTheFly");
			}
		}

	}
}
