// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.Diagnostics;
using System.Diagnostics.CodeAnalysis;
using System.Runtime.Versioning;
using System.Text;
using EpicGames.Core;
using EpicGames.SourceGenerators.Annotations;
using Microsoft.Extensions.Logging;
using Microsoft.Extensions.Logging.Abstractions;
using UnrealBuildBase;

namespace UnrealBuildTool
{
	public partial struct UnrealArch
	{
		/// <summary>
		/// Version of Arm64 that can interop with X64 (Emulation Compatible)
		/// </summary>
		public static UnrealArch Arm64ec { get; } = FindOrAddByName("arm64ec", isX64: false);

		private struct WindowsArchInfo
		{
			public string ToolChain;
			public string LibDir;
			public string SystemLibDir;

			public WindowsArchInfo(string toolChain, string libDir, string systemLibDir)
			{
				ToolChain = toolChain;
				LibDir = libDir;
				SystemLibDir = systemLibDir;
			}
		}

		private static readonly IReadOnlyDictionary<UnrealArch, WindowsArchInfo> s_windowsToolchainArchitectures = new Dictionary<UnrealArch, WindowsArchInfo>()
		{
			{ UnrealArch.Arm64,         new WindowsArchInfo("arm64", "arm64", "arm64") },
			{ UnrealArch.Arm64ec,       new WindowsArchInfo("arm64", "x64", "arm64") },
			{ UnrealArch.X64,           new WindowsArchInfo("x64", "x64", "x64") },
		};

		/// <summary>
		/// Windows-specific tool chain to compile with
		/// </summary>
		public string WindowsToolChain
		{
			get
			{
				if (s_windowsToolchainArchitectures.ContainsKey(this))
				{
					return s_windowsToolchainArchitectures[this].ToolChain;
				}

				throw new BuildException($"Unknown architecture {ToString()} passed to UnrealArch.WindowsToolChain");
			}
		}

		/// <summary>
		/// Windows-specific lib directory for this architecture
		/// </summary>
		public string WindowsLibDir
		{
			get
			{
				if (s_windowsToolchainArchitectures.ContainsKey(this))
				{
					return s_windowsToolchainArchitectures[this].LibDir;
				}

				throw new BuildException($"Unknown architecture {ToString()} passed to UnrealArch.WindowsLibDir");
			}
		}

		/// <summary>
		/// Windows-specific system lib directory for this architecture
		/// </summary>
		public string WindowsSystemLibDir
		{
			get
			{
				if (s_windowsToolchainArchitectures.ContainsKey(this))
				{
					return s_windowsToolchainArchitectures[this].SystemLibDir;
				}

				throw new BuildException($"Unknown architecture {ToString()} passed to UnrealArch.WindowsSystemLibDir");
			}
		}

		/// <summary>
		/// Windows-specific low level name for the generic platforms
		/// </summary>
		public string WindowsName
		{
			get
			{
				if (s_windowsToolchainArchitectures.ContainsKey(this))
				{
					return s_windowsToolchainArchitectures[this].ToolChain;
				}

				throw new BuildException($"Unknown architecture {ToString()} passed to UnrealArch.WindowsName");
			}
		}
	}

	/// <summary>
	/// Available compiler toolchains on Windows platform
	/// </summary>
	public enum WindowsCompiler
	{
		/// <summary>
		/// Use the default compiler. A specific value will always be used outside of configuration classes.
		/// </summary>
		Default,

		/// <summary>
		/// Use Clang for Windows, using the clang-cl driver.
		/// </summary>
		Clang,

		/// <summary>
		/// Use the Epic Clang variant optimized for compiling large Unreal projects, using the EpicClang-cl driver. Used when Target.bUseAutoRTFMCompiler is enabled.
		/// </summary>
		EpicClang,

		/// <summary>
		/// Use a custom version of Clang found using LLVM_CUSTOM_PATH environment variable.
		/// </summary>
		ClangCustom,

		/// <summary>
		/// Use the Intel oneAPI C++ compiler
		/// </summary>
		Intel,

		/// <summary>
		/// Visual Studio 2022 (Visual C++ 17.0)
		/// </summary>
		VisualStudio2022,

		/// <summary>
		/// Visual Studio 2026 (Visual C++ 19.0) or older
		/// </summary>
		VisualStudio2026,

		/// <summary>
		/// Any version of Visual Studio available
		/// </summary>
		VisualStudio = VisualStudio2026, // Should be set to the latest version of VisualStudio

		/// <summary>
		/// Unsupported Visual Studio
		/// Must be the last entry in WindowsCompiler enum and should only be used in limited circumstances
		/// </summary>
		[Obsolete("Unsupported Visual Studio WindowsCompiler, do not use this enum")]
		VisualStudioUnsupported,
	}

	/// <summary>
	/// Available runtime ray tracing modes on Windows platform
	/// </summary>
	public enum WindowsRayTracingRuntimeMode
	{
		/// <summary>
		/// Raytracing is disabled
		/// </summary>
		Disabled,

		/// <summary>
		/// Only inline raytracing is enabled
		/// </summary>
		Inline,

		/// <summary>
		/// Inline raytracing plus simplified material CHS
		/// </summary>
		SimplifiedMaterial,

		/// <summary>
		/// Full raytracing with RTPSOs and hit shaders are available
		/// </summary>
		Full,
	}

	/// <summary>
	/// Enum describing the release channel of a compiler
	/// </summary>
	internal enum WindowsCompilerChannel
	{
		Latest,
		Preview,
		Experimental,
		Any = Latest | Preview | Experimental
	}

	/// <summary>
	/// Extension methods for WindowsCompiler enum
	/// </summary>
	public static class WindowsCompilerExtensions
	{
		/// <summary>
		/// Returns if this compiler toolchain based on Clang
		/// </summary>
		/// <param name="compiler">The compiler to check</param>
		/// <returns>true if Clang based</returns>
		public static bool IsClang(this WindowsCompiler compiler)
		{
			return compiler == WindowsCompiler.Clang || compiler == WindowsCompiler.EpicClang || compiler == WindowsCompiler.ClangCustom || compiler == WindowsCompiler.Intel;
		}

		/// <summary>
		/// Returns if this compiler toolchain based on Intel
		/// </summary>
		/// <param name="compiler">The compiler to check</param>
		/// <returns>true if Intel based</returns>
		public static bool IsIntel(this WindowsCompiler compiler)
		{
			return compiler == WindowsCompiler.Intel;
		}

		/// <summary>
		/// Returns if this compiler toolchain based on MSVC
		/// </summary>
		/// <param name="compiler">The compiler to check</param>
		/// <returns>true if MSVC based</returns>
		public static bool IsMSVC(this WindowsCompiler compiler)
		{
			return compiler >= WindowsCompiler.VisualStudio2022;
		}
	}

#pragma warning disable IDE1006, SA1305 // Rules classes are used by Build.cs and Target.cs files, so their names can't change
	/// <summary>
	/// Windows-specific target settings
	/// </summary>
	[EpicGames.SourceGenerators.Annotations.ReadOnlyWrapper]
	public partial class WindowsTargetRules
	{
		/// <summary>
		/// The target rules which owns this object. Used to resolve some properties.
		/// </summary>
		readonly TargetRules _target;

		/// <summary>
		/// If enabled will set the ProductVersion embeded in windows executables and dlls to contain BUILT_FROM_CHANGELIST and BuildVersion
		/// Enabled by default for all precompiled and Shipping configurations. Regardless of this setting, the versions from Build.version will be available via the BuildSettings module
		/// Note: Embedding these versions will cause resource files to be recompiled whenever changelist is updated which will cause binaries to relink
		/// </summary>
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsTargetPlatform.WindowsTargetSettings", "SetResourceVersions")]
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-SetResourceVersions")]
		[CommandLine("-NoSetResourceVersions", Value = "false")]
		public bool bSetResourceVersions
		{
			get => _setResourceVersionPrivate ?? _target.bPrecompile || _target.Configuration == UnrealTargetConfiguration.Shipping;
			set => _setResourceVersionPrivate = value;
		}
		private bool? _setResourceVersionPrivate = null;

		/// <summary>
		/// If enabled, resource files will be shared between Modular target dlls for non-formal builds rather than linking in different resources to each dll.
		/// Additionally the build will instead call cvtres.exe to convert a compiled resource .res file into an object up front rather than offloading to link.exe,
		/// This is an optimization for Modular builds to prevent reprocessing the same resource for every dll which can be slow and spawn two additional processes per link.exe
		/// </summary>
		public bool bSharedResourceFiles
		{
			get => _sharedResourceFilesPrivate ?? _target.LinkType != TargetLinkType.Monolithic && !_target.bFormalBuild;
			set => _sharedResourceFilesPrivate = value;
		}
		private bool? _sharedResourceFilesPrivate = null;

		/// <summary>
		/// If -PGOOptimize is specified but the linker flags have changed since the last -PGOProfile, this will emit a warning and build without PGO instead of failing during link with LNK1268. 
		/// </summary>
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-IgnoreStalePGOData")]
		public bool bIgnoreStalePGOData { get; set; } = false;

		/// <summary>
		/// If specified along with -PGOProfile, then /FASTGENPROFILE will be used instead of /GENPROFILE. This usually means that the PGO data is generated faster, but the resulting data may not yield as efficient optimizations during -PGOOptimize
		/// </summary>
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-PGOFastGen")]
		public bool bUseFastGenProfile { get; set; } = false;

		/// <summary>
		/// If specified along with -PGOOptimize, will use the specified per-merged pgd file instead of the usual pgd file with loose pgc files.
		/// </summary>
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-PGOMergedPGD")]
		public string? PreMergedPgdFilename { get; set; } = null;

		/// <summary>
		/// If specified along with -PGOProfile, prevent the usage of extra counters. Please note that by default /FASTGENPROFILE doesnt use extra counters
		/// </summary>
		/// <seealso href="https://learn.microsoft.com/en-us/cpp/build/reference/genprofile-fastgenprofile-generate-profiling-instrumented-build">genprofile-fastgenprofile-generate-profiling-instrumented-build</seealso>
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-PGONoExtraCounters")]
		public bool bPGONoExtraCounters { get; set; } = false;

		/// <summary>
		/// If specified along with -PGOProfile, use sample-based PGO instead of instrumented. Currently Intel oneAPI 2024.0+ only.
		/// </summary>
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-SampleBasedPGO")]
		public bool bSampleBasedPGO { get; set; } = false;

		/// <summary>
		/// Which level to use for Inline Function Expansion when TargetRules.bUseInlining is enabled
		/// </summary>
		/// <seealso href="https://learn.microsoft.com/en-us/cpp/build/reference/ob-inline-function-expansion">ob-inline-function-expansion</seealso>
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsTargetPlatform.WindowsTargetSettings", "InlineFunctionExpansionLevel")]
		[XmlConfigFile(Category = "WindowsPlatform")]
		public int InlineFunctionExpansionLevel { get; set; } = 2;

		/// <summary>
		/// If specificed Visual Studio Dynamic Debugging support will be enabled, unless the compiler or linker is not MSVC or LTCG is enabled
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsTargetPlatform.WindowsTargetSettings", "bDynamicDebugging")]
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-DynamicDebugging")]
		public bool bDynamicDebugging { get; set; }

		/// <summary>
		/// Version of the compiler toolchain to use on Windows platform. A value of "default" will be changed to a specific version at UBT start up.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsTargetPlatform.WindowsTargetSettings", "Compiler")]
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-2022", Value = nameof(WindowsCompiler.VisualStudio2022))]
		[CommandLine("-2026", Value = nameof(WindowsCompiler.VisualStudio2026))]
		[CommandLine("-Compiler=")]
		public WindowsCompiler Compiler { get; set; } = WindowsCompiler.Default;

		/// <summary>
		/// Version of the toolchain to use on Windows platform when a non-msvc Compiler is in use, to locate include paths etc.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsTargetPlatform.WindowsTargetSettings", "Toolchain")]
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-VCToolchain=")]
		public WindowsCompiler ToolChain { get; set; } = WindowsCompiler.Default;

		/// <summary>
		/// Order of preference when Compiler is set to Default. If populated and none listed are available this will cause a warning.
		/// </summary>
		[XmlConfigFile(Category = "WindowsPlatform")]
		public string[] PreferredCompilers
		{
			get => _preferredCompilersPrivate ?? DefaultPreferredCompilers;
			set => _preferredCompilersPrivate = value;
		}
		private string[]? _preferredCompilersPrivate = null;

#pragma warning disable IDE0044 // Make field readonly - these private static fields are set by XML configuration.
		/// <summary>
		/// Default order of preference when Compiler is set to Default. If populated and none listed are available this will cause a warning.
		/// </summary>
		[XmlConfigFile(Category = "WindowsPlatform")]
		private string[] DefaultPreferredCompilers = [];
#pragma warning restore IDE0044

		/// <summary>
		/// Architecture of Target.
		/// </summary>
		public UnrealArch Architecture
		{
			get;
			internal set;
		}
		= UnrealArch.X64;

		/// <summary>
		/// Warning level when reporting toolchains that are not in the preferred version list
		/// </summary>
		/// <seealso cref="MicrosoftPlatformSDK.PreferredVisualCppVersions"/>
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsTargetPlatform.WindowsTargetSettings", "ToolchainVersionWarningLevel")]
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-ToolchainVersionWarningLevel=")]
		public WarningLevel ToolchainVersionWarningLevel { get; set; } = WarningLevel.Warning;

		/// <summary>
		/// The specific compiler version to use. This may be a specific version number (for example, "14.13.26128"), the string "Latest" to select the newest available version, or
		/// the string "Preview" to select the newest available preview version. By default, and if it is available, we use the toolchain version indicated by
		/// WindowsPlatform.DefaultToolChainVersion (otherwise, we use the latest version).
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsTargetPlatform.WindowsTargetSettings", "CompilerVersion")]
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-CompilerVersion")]
		public string? CompilerVersion { get; set; } = null;

		/// <summary>
		/// The specific msvc toolchain version to use if the compiler is not msvc. This may be a specific version number (for example, "14.13.26128"), the string "Latest" to select the newest available version, or
		/// the string "Preview" to select the newest available preview version. By default, and if it is available, we use the toolchain version indicated by
		/// WindowsPlatform.DefaultToolChainVersion (otherwise, we use the latest version).
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsTargetPlatform.WindowsTargetSettings", "ToolchainVersion")]
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-VCToolchainVersion")]
		// Legacy: Read-only wrapper has historically been differently-cased, don't break public API.
		[ReadOnlyWrapperIgnore]
		public string? ToolchainVersion { get; set; } = null;

		/// <summary>
		/// True if /fastfail should be passed to the msvc compiler and linker
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsTargetPlatform.WindowsTargetSettings", "bVCFastFail")]
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-VCFastFail")]
		public bool bVCFastFail { get; set; } = false;

		/// <summary>
		/// True if /d2ExtendedWarningInfo should be passed to the compiler and /d2:-ExtendedWarningInfo to the linker
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsTargetPlatform.WindowsTargetSettings", "bVCExtendedWarningInfo")]
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-VCExtendedWarningInfo")]
		[CommandLine("-VCDisableExtendedWarningInfo", Value = "false")]
		public bool bVCExtendedWarningInfo { get; set; } = true;

		/// <summary>
		/// True if optimizations to reduce the size of debug information should be disabled. Disabling this option can decrease pdb size but may degrade the debugging experience.
		/// See https://clang.llvm.org/docs/UsersManual.html#cmdoption-fstandalone-debug for more information
		/// </summary>
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsTargetPlatform.WindowsTargetSettings", "bClangStandaloneDebug")]
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-ClangStandaloneDebug")]
		[CommandLine("-NoClangStandaloneDebug", Value = "false")]
		public bool bClangStandaloneDebug { get; set; } = true;

		/// <summary>
		/// Obsolete, LLD is always used when compiling with Clang
		/// </summary>
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsTargetPlatform.WindowsTargetSettings", "bAllowClangLinker")]
		[XmlConfigFile(Category = "WindowsPlatform")]
		[Obsolete("Deprecated in UE6.0. Clang-based compilers always use the Clang linker (LLD).")]
		public bool bAllowClangLinker { get; set; } = true;

		/// <summary>
		/// True if we should use the Rad linker
		/// </summary>
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsTargetPlatform.WindowsTargetSettings", "bAllowRadLinker")]
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-RadLinker")]
		public bool bAllowRadLinker { get; set; } = false;

		/// <summary>
		/// True if we should have uba output radlinker specific compressed obj files (does not work with -nouba)
		/// </summary>
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsTargetPlatform.WindowsTargetSettings", "bAllowRadObj")]
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-RadObj")]
		[CommandLine("-NoRadObj", Value = "false")]
		public bool bAllowRadObj { get; set; } = false;

		/// <summary>
		/// The specific Windows SDK version to use. This may be a specific version number (for example, "8.1", "10.0" or "10.0.10150.0"), or the string "Latest", to select the newest available version.
		/// By default, and if it is available, we use the Windows SDK version indicated by WindowsPlatform.DefaultWindowsSdkVersion (otherwise, we use the latest version).
		/// </summary>
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsTargetPlatform.WindowsTargetSettings", "WindowsSDKVersion")]
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-WindowsSDKVersion")]
		public string? WindowsSdkVersion { get; set; } = null;

		/// <summary>
		/// Value for the WINVER macro, defining the minimum supported Windows version.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsTargetPlatform.WindowsTargetSettings", "TargetWindowsVersion")]
		public int TargetWindowsVersion
		{
			get => _targetWindowsVersionPrivate ?? GetTargetVersionFromPlatformSDK();
			set => _targetWindowsVersionPrivate = value;
		}
		private int? _targetWindowsVersionPrivate = null;
		private int GetTargetVersionFromPlatformSDK()
		{
			// due to some reflection property walking, this can actually be called with a non-Windows platform
			// in which case, just use Win7. This should never matter (but it's hard to skip due to reflection causing it)
			if (!_target.Platform.IsInGroup(UnrealPlatformGroup.Windows))
			{
				return 0x601;
			}

			// @todo some MS platforms are setting this hardcoded, they could move to their SDK.json
			string key = Architecture.bIsX64 ? "MinimumWindowsX64TargetVersion" : "MinimumWindowsArm64TargetVersion";
			UEBuildPlatformSDK sdk = UEBuildPlatformSDK.GetSDKForPlatform(_target.Platform.ToString())!;
			// the string in the .json will be eg. 0x601, so convert the string from hex
			return Convert.ToInt32(sdk.GetRequiredVersionFromConfig(key), 16);
		}

		/// <summary>
		/// Value for the NTDDI_VERSION macro, defining the minimum supported Windows version.
		/// https://learn.microsoft.com/en-us/windows/win32/winprog/using-the-windows-headers?redirectedfrom=MSDN#macros-for-conditional-declarations
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsTargetPlatform.WindowsTargetSettings", "TargetWindowsMinorVersion")]
		public int TargetWindowsMinorVersion
		{
			get => _targetWindowsMinorVersionPrivate ?? (TargetWindowsVersion << 16);
			set => _targetWindowsMinorVersionPrivate = value;
		}
		private int? _targetWindowsMinorVersionPrivate = null;

		/// <summary>
		/// Enable PIX debugging (automatically disabled in Shipping and Test configs)
		/// </summary>
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsTargetPlatform.WindowsTargetSettings", "bEnablePIXProfiling")]
		public bool bPixProfilingEnabled { get; set; } = true;

		/// <summary>
		/// Stage the D3D12 Agility SDK runtime (D3D12Core.dll and d3d12SDKLayers.dll) beside the executable.
		/// The D3D12 loader only uses it from an executable that exports D3D12SDKVersion and D3D12SDKPath,
		/// which the Launch module does. A program with its own entry point that never creates a D3D12 device
		/// can turn this off. Compilation against the Agility SDK headers is not affected.
		/// </summary>
		public bool bStageAgilitySDKRuntime { get; set; } = true;

		/// <summary>
		/// Enable building with the Win10 SDK instead of the older Win8.1 SDK 
		/// </summary>
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsTargetPlatform.WindowsTargetSettings", "bUseWindowsSDK10")]
		[Obsolete("Deprecated in UE5.8. Set MainVersion in Windows_SDK.json")]
		public bool bUseWindowsSDK10 { get; set; } = false;

		/// <summary>
		/// Enable building with the C++/WinRT language projection
		/// </summary>
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsTargetPlatform.WindowsTargetSettings", "bUseCPPWinRT")]
		public bool bUseCPPWinRT { get; set; } = false;
		
		/// <summary>
		/// Enables runtime ray tracing support.
		/// </summary>
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsTargetPlatform.WindowsTargetSettings", "RayTracingMode")]
		public WindowsRayTracingRuntimeMode RayTracingMode { get; set; } = WindowsRayTracingRuntimeMode.Disabled;

		/// <summary>
		/// The name of the company (author, provider) that created the project.
		/// </summary>
		[ConfigFile(ConfigHierarchyType.Game, "/Script/EngineSettings.GeneralProjectSettings", "CompanyName")]
		public string? CompanyName { get; set; }

		/// <summary>
		/// The project's copyright and/or trademark notices.
		/// </summary>
		[ConfigFile(ConfigHierarchyType.Game, "/Script/EngineSettings.GeneralProjectSettings", "CopyrightNotice")]
		public string? CopyrightNotice { get; set; }

		/// <summary>
		/// The product name.
		/// </summary>
		[ConfigFile(ConfigHierarchyType.Game, "/Script/EngineSettings.GeneralProjectSettings", "ProjectName")]
		public string? ProductName { get; set; }

		/// <summary>
		/// Enables address sanitizer (ASan)
		/// </summary>
		[XmlConfigFile(Category = "BuildConfiguration", Name = "bEnableAddressSanitizer")]
		[CommandLine("-EnableASan")]
		public bool bEnableAddressSanitizer { get; set; } = false;

		/// <summary>
		/// Enables undefined behavior sanitizer (UBSan)
		/// </summary>
		[XmlConfigFile(Category = "BuildConfiguration", Name = "bEnableUndefinedBehaviorSanitizer")]
		[CommandLine("-EnableUBSan")]
		public bool bEnableUndefinedBehaviorSanitizer { get; set; } = false;

		/// <summary>
		/// Enables AutoRTFM sanitizer (AutoRTFMSan)
		/// </summary>
		[XmlConfigFile(Category = "BuildConfiguration", Name = "bEnableAutoRTFMSanitizer")]
		[CommandLine("-EnableAutoRTFMSan")]
		[CommandLine("-EnableRTFMSan")]
		public bool bEnableAutoRTFMSanitizer { get; set; } = false;

		/// <summary>
		/// Enables instrumentation.
		/// </summary>
		[XmlConfigFile(Category = "BuildConfiguration", Name = "bEnableInstrumentation")]
		[CommandLine("-EnableInstrumentation")]
		public bool bEnableInstrumentation { get; set; } = false;

		/// <summary>
		/// Enables LibFuzzer.
		/// </summary>
		[XmlConfigFile(Category = "BuildConfiguration", Name = "bEnableLibFuzzer")]
		[CommandLine("-EnableLibFuzzer")]
		public bool bEnableLibFuzzer { get; set; } = false;

		/// <summary>
		/// Whether .sarif files containing errors and warnings are written alongside each .obj, if supported
		/// </summary>
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsTargetPlatform.WindowsTargetSettings", "bWriteSarif")]
		[XmlConfigFile(Category = "WindowsPlatform")]
		public bool bWriteSarif { get; set; } = true;

		/// <summary>
		/// Whether we should export a file containing .obj to source file mappings.
		/// </summary>
		[XmlConfigFile]
		[CommandLine("-ObjSrcMap")]
		public string? ObjSrcMapFile { get; set; } = null;

		/// <summary>
		/// Whether to have the linker or library tool to generate a link repro in the specified directory
		/// See https://learn.microsoft.com/en-us/cpp/build/reference/linkrepro for more information
		/// </summary>
		[CommandLine("-LinkRepro=")]
		public string? LinkReproDir { get; set; } = null;

		/// <summary>
		/// Provides a Module Definition File (.def) to the linker to describe various attributes of a DLL.
		/// Necessary when exporting functions by ordinal values instead of by name.
		/// </summary>
		public string? ModuleDefinitionFile { get; set; }

		/// <summary>
		/// Specifies the path to a manifest file for the linker to embed. Defaults to the manifest in Engine/Build/Windows/Resources.
		/// </summary>
		public string? ManifestFile { get; set; }

		/// <summary>
		/// Specifies the path to an .ico file to use as the appliction icon. Can be assigned to null and will default to Engine/Build/Windows/Resources/Default.ico for engine targets or Build/Windows/Application.ico for projects.
		/// </summary>
		public string? ApplicationIcon { get; set; }

		/// <summary>
		/// Whether to define or not the resource icon to be used in Default.rc2.
		/// </summary>
		[CommandLine("-NoDefineIconResource", Value ="false")]
		public bool bDefineIconResource { get; set; } = true;

		/// <summary>
		/// Enables strict standard conformance mode (/permissive-).
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-Strict")]
		public bool bStrictConformanceMode
		{
			get => _strictConformanceModePrivate ?? _target.DefaultBuildSettings >= BuildSettingsVersion.V4;
			set => _strictConformanceModePrivate = value;
		}
		private bool? _strictConformanceModePrivate;

		/// <summary>
		/// Enables updated __cplusplus macro (/Zc:__cplusplus).
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-UpdatedCPPMacro")]
		public bool bUpdatedCPPMacro { get; set; } = true;

		/// <summary>
		/// Enables inline conformance (Remove unreferenced COMDAT) (/Zc:inline).
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-NoStrictInline", Value = "false")]
		public bool bStrictInlineConformance { get; set; } = true;

		/// <summary>
		/// Enables preprocessor conformance (/Zc:preprocessor).
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		[Obsolete("Deprecated in UE5.8. Unreal Engine cannot be compiled without strict preprocessor conformance enabled.")]
		public bool bStrictPreprocessorConformance { get; set; } = true;

		/// <summary>
		/// Enables enum types conformance (/Zc:enumTypes).
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-StrictEnumTypes")]
		[CommandLine("-NoStrictEnumTypes", Value = "false")]
		public bool bStrictEnumTypesConformance { get; set; } = false;

		/// <summary>
		/// Enables enforcing standard C++ ODR violations (/Zc:checkGwOdr).
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-StrictODR")]
		public bool bStrictODRViolationConformance { get; set; } = false;

		/// <summary>
		/// Enables ISO standard volatile semantics (/volatile:iso). When disabled, the compiler default of /volatile:ms is used, which gives volatile accesses acquire/release semantics and can hide races that occur on other platforms.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		[XmlConfigFile(Category = "WindowsPlatform")]
		public bool bStrictVolatileConformance { get; set; } = false;

		/// <summary>
		/// Volatile Metadata is enabled by default and improves x64 emulation on arm64, but may come at a small performance cost (/volatileMetadata-).
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-DisableVolatileMetadata")]
		public bool bDisableVolatileMetadata { get; set; } = false;

		/// <summary>
		/// Controls how the members of a structure are packed into memory and specifies the same packing for all structures in a module.
		/// See https://learn.microsoft.com/en-us/cpp/build/reference/zp-struct-member-alignment
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		[XmlConfigFile(Category = "WindowsPlatform")]
		public int? StructMemberAlignment
		{
			get => _structMemberAlignmentPrivateSet ? _structMemberAlignmentPrivate : ((_target.DefaultBuildSettings < BuildSettingsVersion.V9) ? 8 : null);
			set
			{
				_structMemberAlignmentPrivate = value;
				_structMemberAlignmentPrivateSet = true;
			}
		}
		private int? _structMemberAlignmentPrivate;
		private bool _structMemberAlignmentPrivateSet;

		/// <summary>
		/// Whether to request the linker create a stripped pdb file as part of the build.
		/// If enabled the full debug pdb will have the extension .full.pdb
		/// </summary>
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-StripPrivateSymbols")]
		public bool bStripPrivateSymbols { get; set; } = false;

		/// <summary>
		/// If you supply -NoDebugInfo, windows platforms still create debug info while linking. Set this to true to not create debug info while linking in this circumstance
		/// </summary>
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-NoLinkerDebugInfo")]
		public bool bNoLinkerDebugInfo { get; set; } = false;

		/// <summary>
		/// Set page size to allow for larger than 4GB PDBs to be generated by the msvc linker.
		/// Will default to 16384 for monolithic editor builds.
		/// Values should be a power of two such as 4096, 8192, 16384, or 32768
		/// </summary>
		public uint? PdbPageSize { get; set; } = null;

		/// <summary>
		/// Specify an alternate location for the PDB file. This option does not change the location of the generated PDB file,
		/// it changes the name that is embedded into the executable. Path can contain %_PDB% which will be expanded to the original
		/// PDB file name of the target, without the directory.
		/// See https://learn.microsoft.com/en-us/cpp/build/reference/pdbaltpath-use-alternate-pdb-path
		/// </summary>
		[CommandLine("-PdbAltPath")]
		public string? PdbAlternatePath { get; set; } = null;

		/// VS2015 updated some of the CRT definitions but not all of the Windows SDK has been updated to match.
		/// Microsoft provides legacy_stdio_definitions library to enable building with VS2015 until they fix everything up.
		public bool bNeedsLegacyStdioDefinitionsLib => Compiler.IsMSVC() || Compiler.IsClang();

		/// <summary>
		/// The stack size when linking
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsTargetPlatform.WindowsTargetSettings")]
		public int DefaultStackSize { get; set; } = 12000000;

		/// <summary>
		/// The stack size to commit when linking
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsTargetPlatform.WindowsTargetSettings")]
		public int DefaultStackSizeCommit { get; set; }

		/// <summary>
		/// Whether the embedded manifest will indicate the application is DPI aware
		/// </summary>
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsTargetPlatform.WindowsTargetSettings")]
		public bool bForceHighDPIInGameMode { get; set; } = false;

		/// <summary>
		/// Max number of slots FWindowsPlatformTLS::AllocTlsSlot can allocate.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsRuntimeSettings.WindowsRuntimeSettings")]
		public int MaxNumTlsSlots { get; set; } = 0;

		/// <summary>
		/// Max number threads that can use FWindowsPlatformTLS at one time. A value of 0 or less means no cap.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsRuntimeSettings.WindowsRuntimeSettings")]
		public int ThreadsWithTlsSlotsMax { get; set; } = 0;

		/// <summary>
		/// Number of threads served from FWindowsPlatformTLS's statically reserved buffer before falling back to dynamic allocation.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsRuntimeSettings.WindowsRuntimeSettings")]
		public int ThreadsWithTlsSlotsInitial { get; set; } = 128;

		/// <summary>
		/// Number of ThreadDatas allocated at a time when FWindowsPlatformTLS runs out of ThreadData to serve threads.
		/// </summary>
		[RequiresUniqueBuildEnvironment]
		[ConfigFile(ConfigHierarchyType.Engine, "/Script/WindowsRuntimeSettings.WindowsRuntimeSettings")]
		public int ThreadsWithTlsSlotsBatchSize { get; set; } = 128;

		/// <summary>
		/// Determines the amount of memory that the compiler allocates to construct precompiled headers (/Zm).
		/// </summary>
		[XmlConfigFile(Category = "WindowsPlatform")]
		public int PCHMemoryAllocationFactor { get; set; } = 0;

		/// <summary>
		/// Allow the target to specify extra options for linking that aren't otherwise noted here
		/// </summary>
		[XmlConfigFile(Category = "WindowsPlatform")]
		public string AdditionalLinkerOptions { get; set; } = "";

		/// <summary>
		/// Create an image that can be hot patched (/FUNCTIONPADMIN)
		/// </summary>
		// Legacy: Read-only wrapper has historically been differently-cased, don't break public API.
		[ReadOnlyWrapperIgnore]
		public bool bCreateHotPatchableImage
		{
			get => _createHotPatchableImagePrivate ?? _target.bWithLiveCoding;
			set => _createHotPatchableImagePrivate = value;
		}
		private bool? _createHotPatchableImagePrivate;

		/// <summary>
		/// Strip unreferenced symbols (/OPT:REF)
		/// </summary>
		public bool bStripUnreferencedSymbols
		{
			get => _stripUnreferencedSymbolsPrivate ?? ((_target.Configuration == UnrealTargetConfiguration.Test || _target.Configuration == UnrealTargetConfiguration.Shipping) && !_target.bWithLiveCoding);
			set => _stripUnreferencedSymbolsPrivate = value;
		}
		private bool? _stripUnreferencedSymbolsPrivate;

		/// <summary>
		/// Merge identical COMDAT sections together (/OPT:ICF)
		/// </summary>
		public bool bMergeIdenticalCOMDATs
		{
			get => _mergeIdenticalCOMDATsPrivate ?? ((_target.Configuration == UnrealTargetConfiguration.Test || _target.Configuration == UnrealTargetConfiguration.Shipping) && !_target.bWithLiveCoding);
			set => _mergeIdenticalCOMDATsPrivate = value;
		}
		private bool? _mergeIdenticalCOMDATsPrivate;

		/// <summary>
		/// Write the PE image checksum (/RELEASE) for all non-incremental links, not just Shipping. Windows only verifies the
		/// checksum for drivers, but Wine's loader compares TimeDateStamp and CheckSum to cheaply tell loaded images apart before
		/// making a server call per loaded module. Deterministic MSVC links zero the timestamp, so without a checksum every
		/// load in a modular build is compared against every loaded module, which costs seconds of startup under Wine.
		/// </summary>
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-SetImageChecksum")]
		[CommandLine("-NoSetImageChecksum", Value = "false")]
		public bool bSetImageChecksum
		{
			get => _setImageChecksumPrivate ?? (_target.Platform == UnrealTargetPlatform.Win64);
			set => _setImageChecksumPrivate = value;
		}
		private bool? _setImageChecksumPrivate;

		/// <summary>
		/// Whether to put global symbols in their own sections (/Gw), allowing the linker to discard any that are unused.
		/// </summary>
		public bool bOptimizeGlobalData { get; set; } = true;

		/// <summary>
		/// Tells the compiler to check only the syntax of the source files on the command line. (/Zs)
		/// </summary>
		[XmlConfigFile(Category = "WindowsPlatform")]
		[CommandLine("-SyntaxCheckOnly")]
		public bool bSyntaxCheckOnly { get; set; } = false;

		/// <summary>
		/// Whether to reduce optimizations for huge functions over an instruction threshold to improve compile time
		/// https://devblogs.microsoft.com/cppblog/msvc-backend-updates-in-visual-studio-2019-versions-16-3-and-16-4/
		/// </summary>
		[XmlConfigFile(Category = "WindowsPlatform")]
		[RequiresUniqueBuildEnvironment]
		public bool bReducedOptimizeHugeFunctions { get; set; } = false;

		/// <summary>
		/// The instruction threshold to use when reducing optimizations for huge functions, default 20000.
		/// </summary>
		[XmlConfigFile(Category = "WindowsPlatform")]
		[RequiresUniqueBuildEnvironment]
		public int ReducedOptimizeHugeFunctionsThreshold { get; set; } = 20000;

		/// <summary>
		/// (Experimental) Appends the -ftime-trace argument to the command line for Clang to output a JSON file containing a timeline for the compile. 
		/// See http://aras-p.info/blog/2019/01/16/time-trace-timeline-flame-chart-profiler-for-Clang/ for more info.
		/// </summary>
		[XmlConfigFile(Category = "WindowsPlatform")]
		[Obsolete("Deprecated in UE 6.0 - use TargetRules.bPrintToolChainTimingInfo")]
		public bool bClangTimeTrace { get; set; } = false;

		/// <summary>
		/// Outputs compile timing information so that it can be analyzed.
		/// </summary>
		[XmlConfigFile(Category = "WindowsPlatform")]
		[Obsolete("Deprecated in UE 6.0 - use TargetRules.bPrintToolChainTimingInfo")]
		public bool bCompilerTrace { get; set; } = false;

		/// <summary>
		/// Print out files that are included by each source file
		/// </summary>
		[Obsolete("Deprecated in UE5.5 - Use bShowIncludes on TargetRules instead.")]
		public bool bShowIncludes { get; set; } = false;

		/// <summary>
		/// Bundle a working version of dbghelp.dll with the application, and use this to generate minidumps. This works around a bug with the Windows 10 Fall Creators Update (1709)
		/// where rich PE headers larger than a certain size would result in corrupt minidumps.
		/// </summary>
		public bool bUseBundledDbgHelp { get; set; } = true;

		/// <summary>
		/// Whether this build will use Microsoft's custom XCurl instead of libcurl
		/// Note that XCurl is not part of the normal Windows SDK and will require additional downloads
		/// </summary>
		[CommandLine("-UseXCurl")]
		public bool bUseXCurl { get; set; } = false;

		/// <summary>
		/// Settings for PVS studio
		/// </summary>
		public PVSTargetSettings PVS { get; set; } = new PVSTargetSettings();

		/// <summary>
		/// The Visual C++ environment to use for this target. Only initialized after all the target settings are finalized, in ValidateTarget().
		/// </summary>
		internal VCEnvironment? _environment;

		/// <summary>
		/// Directory containing the NETFXSDK
		/// </summary>
		[SuppressMessage("Interoperability", "CA1416:Validate platform compatibility", Justification = "Manually checked")]
#pragma warning disable CA1822 // Mark members as static - used in module build files, leave as-is
		public string? NetFxSdkDir
		{
			get
			{
				DirectoryReference? netFxSdkDir;
				if (OperatingSystem.IsWindows() && MicrosoftPlatformSDK.TryGetNetFxSdkInstallDir(out netFxSdkDir))
				{
					return netFxSdkDir.FullName;
				}
				return null;
			}
		}
#pragma warning restore CA1822

		/// <summary>
		/// Directory containing the DIA SDK
		/// </summary>
		public string? DiaSdkDir => MicrosoftPlatformSDK.FindDiaSdkDirs(_environment!.ToolChain).Select(x => x.FullName).FirstOrDefault();

		/// <summary>
		/// Directory containing the IDE package (Professional, Community, etc...)
		/// </summary>
		public string? IDEDir => MicrosoftPlatformSDK.FindVisualStudioInstallations(_environment!.ToolChain, _target.Logger)
			.OrderBy(x => x.BuildTools)
			.Select(x => x.BaseDir.FullName)
			.FirstOrDefault();

		/// <summary>
		/// Directory containing ThirdParty DirectX
		/// </summary>
#pragma warning disable CA1822 // Mark members as static - used in module build files, leave as-is
		[Obsolete("The bundled DirectX SDK has been removed; headers and import libraries come from the Windows SDK")]
		public string DirectXDir => Path.Combine(Unreal.EngineSourceDirectory.FullName, "ThirdParty", "Windows", "DirectX");
#pragma warning restore CA1822

		/// <summary>
		/// Directory containing ThirdParty DirectX libs
		/// </summary>
		[Obsolete("The bundled DirectX import libraries have been removed; link Windows SDK libraries by name via PublicSystemLibraries instead")]
		public string DirectXLibDir => Path.Combine(DirectXDir, "Lib", _target.Architecture.WindowsLibDir) + "/";

		/// <summary>
		/// Directory containing ThirdParty DirectX dlls
		/// </summary>
		[Obsolete("Use Path.Combine(Target.UEThirdPartyBinariesDirectory, \"Windows\", \"DirectX\", Target.Architecture.WindowsLibDir) instead")]
		public string DirectXDllDir => Path.Combine(Unreal.EngineDirectory.FullName, "Binaries", "ThirdParty", "Windows", "DirectX", _target.Architecture.WindowsLibDir) + "/";

		/// <summary>
		/// When using a Visual Studio compiler, returns the version name as a string
		/// </summary>
		/// <returns>The Visual Studio compiler version name (e.g. "2022")</returns>
		public string GetVisualStudioCompilerVersionName()
		{
			switch (Compiler)
			{
				case WindowsCompiler.Clang:
				case WindowsCompiler.EpicClang:
				case WindowsCompiler.ClangCustom:
				case WindowsCompiler.Intel:
				case WindowsCompiler.VisualStudio2022:
				case WindowsCompiler.VisualStudio2026:
					return "2015"; // VS2022+ is backwards compatible with VS2015 compiler

				default:
					throw new BuildException("Unexpected WindowsCompiler version for GetVisualStudioCompilerVersionName().  Either not using a Visual Studio compiler or switch block needs to be updated");
			}
		}

		/// <summary>
		/// Determines if a given compiler is installed and valid
		/// </summary>
		/// <param name="Compiler">Compiler to check for</param>
		/// <param name="Architecture">Architecture the compiler must support</param>
		/// <param name="Logger">Logger for output</param>
		/// <returns>True if the given compiler is installed and valid</returns>
		public static bool HasValidCompiler(WindowsCompiler Compiler, UnrealArch Architecture, ILogger Logger)
		{
			return MicrosoftPlatformSDK.HasValidCompiler(Compiler, Architecture, Logger);
		}

		/// <summary>
		/// Constructor
		/// </summary>
		/// <param name="target">The target rules which owns this object</param>
		internal WindowsTargetRules(TargetRules target)
		{
			_target = target;
		}
	}

	/// <summary>
	/// Read-only wrapper for Windows-specific target settings
	/// </summary>
	public partial class ReadOnlyWindowsTargetRules
	{
		/// <summary>
		/// Hand-written accessors not reproduced by the generator (renamed, computed, method and internal members).
		/// </summary>
		#region Read-only accessor properties
#pragma warning disable CS1591
		public string GetVisualStudioCompilerVersionName()
		{
			return Inner.GetVisualStudioCompilerVersionName();
		}

		// Legacy: Read-only wrapper has historically been differently-cased, don't break public API.
		/// <inheritdoc cref="WindowsTargetRules.bCreateHotPatchableImage"/>
		public bool bCreateHotpatchableImage => Inner.bCreateHotPatchableImage;

		// Legacy: Read-only wrapper has historically been mis-spelled, don't break public API.
		[Obsolete("Deprecated in UE 6.0 - mis-spelled, use ToolChainVersion.")]
		public string? ToolchainVerison => Inner.ToolchainVersion;

		internal VCEnvironment? Environment => Inner._environment;

		/// <inheritdoc cref="VCEnvironment.CompilerDir"/>
		public string? CompilerDir => Inner._environment?.CompilerDir.FullName ?? null;

		/// <inheritdoc cref="VCEnvironment.ToolChainDir"/>
		public string? ToolChainDir => Inner._environment?.ToolChainDir.FullName ?? null;
		
		// Legacy: Read-only wrapper has historically been differently-cased, don't break public API.
		/// <inheritdoc cref="WindowsTargetRules.ToolchainVersion"/>
		public string? ToolChainVersion => Inner._environment?.ToolChainVersion.ToString() ?? null;

		/// <inheritdoc cref="VCEnvironment.WindowsSdkDir"/>
		public string? WindowsSdkDir => Inner._environment?.WindowsSdkDir.ToString() ?? null;

#pragma warning restore CS1591
		#endregion
	}
#pragma warning restore IDE1006, SA1305

	/// <summary>
	/// Information about a particular Visual Studio package
	/// </summary>
	[DebuggerDisplay("{Id},{Version}")]
	record VisualStudioPackage(string Id, Version Version, bool IsExtension)
	{
		/// <summary>
		/// General package identifier
		/// </summary>
		public string Id { get; } = Id;

		/// <summary>
		/// Version of the package
		/// </summary>
		public Version Version { get; } = Version;

		/// <summary>
		/// Whether the package refers to an external extension
		/// </summary>
		public bool IsExtension { get; } = IsExtension;
	}

	/// <summary>
	/// Information about a particular Visual Studio installation
	/// </summary>
	[DebuggerDisplay("{BaseDir}")]
	record VisualStudioInstallation(WindowsCompiler Compiler, VersionNumber Version, DirectoryReference BaseDir, bool Community, bool BuildTools, WindowsCompilerChannel ReleaseChannel, IDictionary<string, VisualStudioPackage> Packages)
	{
		/// <summary>
		/// Compiler type
		/// </summary>
		public WindowsCompiler Compiler { get; } = Compiler;

		/// <summary>
		/// Version number for this installation
		/// </summary>
		public VersionNumber Version { get; } = Version;

		/// <summary>
		/// Base directory for the installation
		/// </summary>
		public DirectoryReference BaseDir { get; } = BaseDir;

		/// <summary>
		/// Whether it's a community edition of Visual Studio.
		/// </summary>
		public bool Community { get; } = Community;

		/// <summary>
		/// Whether it's a Build Tools installation, which has no IDE.
		/// </summary>
		public bool BuildTools { get; } = BuildTools;

		/// <summary>
		/// The release channel of this installation
		/// </summary>
		public WindowsCompilerChannel ReleaseChannel { get; } = ReleaseChannel;

		/// <summary>
		/// The packages added to this installation
		/// </summary>
		public IDictionary<string, VisualStudioPackage> Packages { get; } = Packages;
	}

	class WindowsArchitectureConfig : UnrealArchitectureConfig
	{
		public WindowsArchitectureConfig()
			: base(UnrealArchitectureMode.OneTargetPerArchitecture, [UnrealArch.X64, UnrealArch.Arm64, UnrealArch.Arm64ec])
		{

		}

		public override UnrealArchitectures ActiveArchitectures(FileReference? projectFile, string? targetName)
		{
			// for now always compile X64 unless overridden on commandline
			return new UnrealArchitectures(UnrealArch.X64);
		}

		public override bool RequiresArchitectureFilenames(UnrealArchitectures architectures)
		{
			// for now x64 only uses architecture-less filenames.
			return architectures.bIsMultiArch || !architectures.Contains(UnrealArch.X64);
		}

		public override UnrealArch GetHostArchitecture()
		{
			switch (System.Runtime.InteropServices.RuntimeInformation.ProcessArchitecture)
			{
				case System.Runtime.InteropServices.Architecture.Arm64:
					return UnrealArch.Arm64;
				default:
					return UnrealArch.X64;
			}
		}
	}

	class WindowsPlatform : UEBuildPlatform
	{
		/// <summary>
		/// Constructor
		/// </summary>
		/// <param name="inPlatform">Creates a windows platform with the given enum value</param>
		/// <param name="inSDK">The installed Windows SDK</param>
		/// <param name="inLogger">Logger instance</param>
		public WindowsPlatform(UnrealTargetPlatform inPlatform, MicrosoftPlatformSDK inSDK, ILogger inLogger)
			: this(inPlatform, inSDK, new WindowsArchitectureConfig(), inLogger)
		{
		}

		/// <summary>
		/// Constructor that takes an archConfig (for use by subclasses)
		/// </summary>
		/// <param name="inPlatform">Creates a windows platform with the given enum value</param>
		/// <param name="inSDK">The installed Windows SDK</param>
		/// <param name="archConfig">Achitecture configuration</param>
		/// <param name="inLogger">Logger instance</param>
		public WindowsPlatform(UnrealTargetPlatform inPlatform, MicrosoftPlatformSDK inSDK, UnrealArchitectureConfig archConfig, ILogger inLogger)
			: base(inPlatform, inSDK, archConfig, inLogger)
		{
		}
		/// <summary>
		/// Reset a target's settings to the default
		/// </summary>
		/// <param name="target"></param>
		public override void ResetTarget(TargetRules target)
		{
			base.ResetTarget(target);
		}

		/// <summary>
		/// Creates the VCEnvironment object used to control compiling and other tools. Virtual to allow other platforms to override behavior
		/// </summary>
		/// <param name="target">Stanard target object</param>
		/// <returns></returns>
		protected virtual VCEnvironment CreateVCEnvironment(TargetRules target)
		{
			return VCEnvironment.Create(target.WindowsPlatform.Compiler, target.WindowsPlatform.ToolChain, Platform, target.WindowsPlatform.Architecture, target.WindowsPlatform.CompilerVersion, target.WindowsPlatform.ToolchainVersion, target.WindowsPlatform.WindowsSdkVersion, null, target.WindowsPlatform.bUseCPPWinRT, target.WindowsPlatform.bAllowRadLinker, target.WindowsPlatform.bAllowRadObj, Logger);
		}

		/// <summary>
		/// Validate a target's settings
		/// </summary>
		public override void ValidateTarget(TargetRules target)
		{
			base.ValidateTarget(target);

			if (Platform == UnrealTargetPlatform.Win64)
			{
				target.WindowsPlatform.Architecture = target.Architecture;

				bool compilingForArm = !target.Architecture.bIsX64;
				if (compilingForArm && target.Name != "UnrealHeaderTool")
				{
					// VTune does not support ARM
					target.GlobalDefinitions.Add("UE_EXTERNAL_PROFILING_ENABLED=0");
				}

				// Win64 targets don't deploy by default, but package debugging assistance happens in the deploy step
				if (MSGamingDeploy.IsAvailable(target.Type))
				{
					target.bDeployAfterCompile = true;
				}
			}

			// Disable Simplygon support if compiling against the NULL RHI.
			if (target.GlobalDefinitions.Contains("USE_NULL_RHI=1"))
			{
				target.bCompileCEF3 = false;
			}

			// Intel compiler only supports x64
			if (target.WindowsPlatform.Compiler.IsIntel() && !target.Architecture.bIsX64)
			{
				target.WindowsPlatform.Compiler = WindowsCompiler.Default;
			}

			if (target.bUseAutoRTFMCompiler)
			{
				// We check the static analyzer, and only allow using the Auto-RTFM compiler if
				// we are not doing static analysis, or are explicitly wanting to use clang.
				switch (target.StaticAnalyzer)
				{
					// All other analysis cases should use the EpicClang compiler as requested
					default:
						target.WindowsPlatform.Compiler = WindowsCompiler.EpicClang;
						break;
				}
			}

			if (target.WindowsPlatform.bEnableAutoRTFMSanitizer)
			{
				target.WindowsPlatform.Compiler = WindowsCompiler.EpicClang;
			}

			if (target.WindowsPlatform.bEnableInstrumentation)
			{
				target.WindowsPlatform.Compiler = WindowsCompiler.EpicClang;

				// The race detector needs ISO semantics, otherwise /volatile:ms hides races that are real on every other platform.
				target.WindowsPlatform.bStrictVolatileConformance = true;
			}

			FileReference? engineReceiptFile = GetInstalledEngineReceiptFile(UEBuildTarget.GetAppName(target), target.Platform, target.Configuration, target.Architectures);
			WindowsCompiler engineCompiler = WindowsCompiler.Default;
			VersionNumber? engineCompilerVersion = null;
			bool hasEngineCompiler = engineReceiptFile != null && TryReadInstalledEngineCompiler(engineReceiptFile, out engineCompiler, out engineCompilerVersion);

			bool usesEngineCompiler = hasEngineCompiler && UseInstalledEngineCompiler(target, engineCompiler, compiler => MicrosoftPlatformSDK.HasValidCompiler(compiler, target.WindowsPlatform.Architecture, Logger));

			// MSVC does not run on a cross compiling host, so use the in-tree Clang unless another one was requested
			if (MicrosoftPlatformSDK.IsCrossCompiling && (target.WindowsPlatform.Compiler == WindowsCompiler.Default || target.WindowsPlatform.Compiler.IsMSVC()))
			{
				target.WindowsPlatform.Compiler = WindowsCompiler.EpicClang;
			}

			// Set the compiler version if necessary
			if (target.WindowsPlatform.Compiler == WindowsCompiler.Default)
			{
				target.WindowsPlatform.Compiler = GetDefaultCompiler(target, target.WindowsPlatform.Architecture, Logger, !Platform.IsInGroup(UnrealPlatformGroup.Microsoft));
			}

			if (target.WindowsPlatform.bEnableUndefinedBehaviorSanitizer)
			{
				// UBSan currently requires a clang toolchain
				if (!target.WindowsPlatform.Compiler.IsClang())
				{
					target.WindowsPlatform.Compiler = GetUndefinedBehaviorSanitizerCompiler(target.WindowsPlatform.Compiler, MicrosoftPlatformSDK.HasValidCompiler(WindowsCompiler.EpicClang, target.WindowsPlatform.Architecture, Logger));
				}
			}

			// Set the toolchain version if necessary
			if (target.WindowsPlatform.ToolChain == WindowsCompiler.Default)
			{
				target.WindowsPlatform.ToolChain = GetDefaultToolchain(target, target.WindowsPlatform.Architecture, Logger, !Platform.IsInGroup(UnrealPlatformGroup.Microsoft));
			}

			if (target.StaticAnalyzer == StaticAnalyzer.VisualCpp
				|| (target.StaticAnalyzer == StaticAnalyzer.Default && target.WindowsPlatform.Compiler.IsMSVC()))
			{
				// VisualCpp static analysis requires MSVC
				if (!target.WindowsPlatform.Compiler.IsMSVC())
				{
					target.WindowsPlatform.Compiler = WindowsCompiler.VisualStudio;
				}
				target.StaticAnalyzer = StaticAnalyzer.Default;
			}
			else if (target.StaticAnalyzer == StaticAnalyzer.Clang
				|| (target.StaticAnalyzer == StaticAnalyzer.Default && target.WindowsPlatform.Compiler.IsClang()))
			{
				// Clang static analysis requires a clang toolchain
				if (!target.WindowsPlatform.Compiler.IsClang())
				{
					target.WindowsPlatform.Compiler = WindowsCompiler.Clang;
				}
				target.StaticAnalyzer = StaticAnalyzer.Default;

				// Clang static analysis requires non unity builds
				target.bUseUnityBuild = false;
				if (target.bStaticAnalyzerIncludeGenerated)
				{
					target.bAlwaysUseUnityForGeneratedFiles = false;
				}
			}
			else if (target.StaticAnalyzer == StaticAnalyzer.PVSStudio)
			{
				// Disable PCHs for PVS studio analyzer.
				target.bUsePCHFiles = false;
			}

			if (target.bEnableCppModules && target.WindowsPlatform.Compiler.IsClang() && !target.bGenerateProjectFiles && target.IntermediateEnvironment != UnrealIntermediateEnvironment.GenerateClangDatabase)
			{
				throw new BuildLogEventException("{Target} sets bEnableCppModules, which requires MSVC, but its compiler for {Platform} is {Compiler}. In its .Target.cs file, set that compiler to WindowsCompiler.VisualStudio (WindowsPlatform.Compiler for Win64, or the compiler setting of the platform's own target rules), and turn off bUseAutoRTFMCompiler, WindowsPlatform.bEnableAutoRTFMSanitizer, WindowsPlatform.bEnableInstrumentation and WindowsPlatform.bEnableUndefinedBehaviorSanitizer, and do not use StaticAnalyzer.Clang, because these settings switch the compiler to a Clang compiler.", target.Name, Platform, target.WindowsPlatform.Compiler);
			}

			// VS2022 IDE is supported but compiler is not
			if (target.WindowsPlatform.Compiler == WindowsCompiler.VisualStudio2022)
			{
				target.WindowsPlatform.Compiler = WindowsCompiler.VisualStudio;
			}
			if (target.WindowsPlatform.ToolChain == WindowsCompiler.VisualStudio2022)
			{
				target.WindowsPlatform.ToolChain = WindowsCompiler.VisualStudio;
			}

			// Disable linking and ignore build outputs if we're using a static analyzer
			if (target.StaticAnalyzer != StaticAnalyzer.None)
			{
				if (target.StaticAnalyzer == StaticAnalyzer.ClangTidy)
				{
					throw new BuildLogEventException("StaticAnalyzer.ClangTidy is not currently supported for {Platform}.", Platform);
				}

				target.bDisableLinking = true;
				target.bIgnoreBuildOutputs = true;

				// Enable extended warnings when analyzing
				target.WindowsPlatform.bVCExtendedWarningInfo = true;

				// Disable Dynamic Debugging when analyzing
				target.WindowsPlatform.bDynamicDebugging = false;
			}

			// Disable chaining PCH files
			target.bChainPCHs = false;

			if (DisableEditAndContinueForClang(target) && Interlocked.Exchange(ref s_clangEditAndContinueWarningLogged, 1) == 0)
			{
				Logger.LogWarning("Edit and Continue is not supported by {Compiler}. bSupportEditAndContinue and bAdaptiveUnityEnablesEditAndContinue are ignored and regular debug info is used. Use -Compiler=VisualStudio for Edit and Continue, or use Live Coding.", target.WindowsPlatform.Compiler);
			}

			// E&C support.
			if (target.bSupportEditAndContinue || target.bAdaptiveUnityEnablesEditAndContinue)
			{
				target.bUseIncrementalLinking = true;
			}
			if (target.bAdaptiveUnityEnablesEditAndContinue && !target.bAdaptiveUnityDisablesPCH && !target.bAdaptiveUnityCreatesDedicatedPCH)
			{
				throw new BuildException("bAdaptiveUnityEnablesEditAndContinue requires bAdaptiveUnityDisablesPCH or bAdaptiveUnityCreatesDedicatedPCH");
			}

			// for monolithic or merged module editor builds, add the PDBPAGESIZE option, (VS 16.11, VC toolchain 14.29.30133), but the pdb will be too large without this
			// some monolithic game builds could be too large as well, but they can be added in a .Target.cs with:
			// TargetRules.WindowsPlatform.PdbPageSize = 8192;
			if (!target.WindowsPlatform.PdbPageSize.HasValue && (target.LinkType == TargetLinkType.Monolithic || target.bMergeModules) && target.Type == TargetType.Editor)
			{
				target.WindowsPlatform.PdbPageSize = 16384;
			}

			// If we're using PDB files and PCHs, the generated code needs to be compiled with the same options as the PCH.
			if ((target.bUsePDBFiles || target.bSupportEditAndContinue) && target.bUsePCHFiles)
			{
				target.bDisableDebugInfoForGeneratedCode = false;
			}

			if (target.WindowsPlatform.bDynamicDebugging)
			{
				// Monolithic or merged module targets always require increasing the pdb page size with Dynamic Debugging or linking may fail
				if ((target.LinkType == TargetLinkType.Monolithic || target.bMergeModules) && (target.WindowsPlatform.PdbPageSize ?? 0) < 16384)
				{
					target.WindowsPlatform.PdbPageSize = 16384;
				}

				// '/DYNAMICDEOPT' combined with '/OPT:ICF' has a degraded debugging experience;
				if (target.WindowsPlatform.bMergeIdenticalCOMDATs)
				{
					target.WindowsPlatform.bMergeIdenticalCOMDATs = false;
				}
			}

			if (target.bCSPGOProfile)
			{
				if (!target.WindowsPlatform.Compiler.IsClang())
				{
					throw new BuildException("Context-sensitive PGO requires a Clang compiler.");
				}
				if (target.WindowsPlatform.bSampleBasedPGO)
				{
					throw new BuildException("Context-sensitive PGO requires instrumented PGO and cannot be combined with -SampleBasedPGO.");
				}
				// Context-sensitive PGO cannot fall back to LTCG, so an unusable first-pass profile fails the build.
				target.CppCompileWarningSettings.UnusablePGODataWarningLevel = WarningLevel.Error;
			}

			// RadLink does not support linking LTCG targets (todo is to implement llvm ltcg but not supported yet. msvc format is not open)
			if (target.bAllowLTCG || target.bPGOProfile || target.bPGOOptimize || !target.Architecture.bIsX64)
			{
				target.WindowsPlatform.bAllowRadObj = false;
				target.WindowsPlatform.bAllowRadLinker = false;
			}

			// RadLink cannot resolve the UBSan runtime's /export aliases that refer to /alternatename symbols.
			// RadObj also needs to be disabled because it requires RadLink.
			if (target.WindowsPlatform.bEnableUndefinedBehaviorSanitizer)
			{
				target.WindowsPlatform.bAllowRadObj = false;
				target.WindowsPlatform.bAllowRadLinker = false;
			}

			// TODO: Arm64 rad binaries currently unavailable
			if (ArchitectureConfig.GetHostArchitecture() != UnrealArch.X64)
			{
				target.WindowsPlatform.bAllowRadObj = false;
			}

			// If using rad obj files we always need to use radlinker too
			if (target.WindowsPlatform.bAllowRadObj)
			{
				target.WindowsPlatform.bAllowRadLinker = true;
			}

			target.bCompileISPC = true;

			// Static analysis and sanitizers can replace the compiler of the installed engine above
			if (usesEngineCompiler && target.WindowsPlatform.Compiler == engineCompiler && Interlocked.Exchange(ref s_installedEngineCompilerLogged, 1) == 0)
			{
				Logger.LogInformation("Compiler set to {Compiler}, the compiler of the installed engine in {Receipt}", engineCompiler, engineReceiptFile);
			}

			// Without a Windows SDK a cross compiling host can still generate project files, so leave the environment unset as on other hosts
			bool crossCompiling = MicrosoftPlatformSDK.IsCrossCompiling && TryGetWindowsSdkDir(target.WindowsPlatform.WindowsSdkVersion, Logger, out _, out _);
			if (OperatingSystem.IsWindows() || crossCompiling)
			{
				// The version of the installed engine and the VC environment below replace CompilerVersion, so record first whether a version was requested
				string? requestedCompilerVersion = target.WindowsPlatform.CompilerVersion;

				// Runs after every compiler override, so the version is only copied to the compiler it belongs to
				if (hasEngineCompiler)
				{
					UseInstalledEngineCompilerVersion(target, engineCompiler, engineCompilerVersion, (compiler, version) => MicrosoftPlatformSDK.HasValidCompilerVersion(compiler, version, target.WindowsPlatform.Architecture, Logger));
				}

				// Initialize the VC environment for the target, and set all the version numbers to the concrete values we chose
				target.WindowsPlatform._environment = CreateVCEnvironment(target);

				// pull some things from it
				target.WindowsPlatform.Compiler = target.WindowsPlatform._environment.Compiler;
				target.WindowsPlatform.CompilerVersion = target.WindowsPlatform._environment.CompilerVersion.ToString();
				target.WindowsPlatform.ToolChain = target.WindowsPlatform._environment.ToolChain;
				target.WindowsPlatform.ToolchainVersion = target.WindowsPlatform._environment.ToolChainVersion.ToString();
				target.WindowsPlatform.WindowsSdkVersion = target.WindowsPlatform._environment.WindowsSdkVersion.ToString();

				ValidateToolchainVersion(target, requestedCompilerVersion, hasEngineCompiler, engineCompiler, engineCompilerVersion);

				VersionNumber headerUnitsVersion = new(14, 51, 36246);
				if (target.bUseHeaderUnitsForPch && target.WindowsPlatform.Compiler.IsClang())
				{
					Logger.LogInformation("Header units can only be used with the MSVC toolchain");
					target.bUseHeaderUnitsForPch = false;
				}
				else if (target.bUseHeaderUnitsForPch && target.WindowsPlatform._environment.CompilerVersion < headerUnitsVersion)
				{
					Logger.LogInformation("Compiler {Compiler} version {CompilerVersion} is too old to enable header units (requires {HeaderUnitsVersion} or newer)", target.WindowsPlatform.Compiler, target.WindowsPlatform._environment.CompilerVersion, headerUnitsVersion);
					target.bUseHeaderUnitsForPch = false;
				}
				else if (target.bUseHeaderUnitsForPch && target.bAllowLTCG)
				{
					Logger.LogInformation("Compiler {Compiler} does not currently support combining header units and LTCG", target.WindowsPlatform.Compiler);
					target.bUseHeaderUnitsForPch = false;
				}

				if (target.WindowsPlatform.Compiler.IsClang() && !target.bGenerateProjectFiles && !target.bDisableLinking)
				{
					ValidateClangRuntimes(target, target.WindowsPlatform._environment);
				}
			}

			if (target.WindowsPlatform.bEnableAddressSanitizer && target.WindowsPlatform.Compiler.IsClang() && target.Configuration == UnrealTargetConfiguration.Debug && target.bDebugBuildsActuallyUseDebugCRT)
			{
				Logger.LogInformation("{Compiler} does not support AddressSanitizer with the debug CRT; bDebugBuildsActuallyUseDebugCRT is ignored.", target.WindowsPlatform.Compiler);
				target.bDebugBuildsActuallyUseDebugCRT = false;
			}

			if (target.StaticAllocator == StaticAllocatorType.None)
			{
				target.StaticAllocator = StaticAllocatorType.Binned3;
			}
			if (target.WindowsPlatform.bEnableAddressSanitizer)
			{
				target.StaticAllocator = StaticAllocatorType.Ansi;
			}

			if (target.WindowsPlatform.ManifestFile == null)
			{
				string suffix = target.Platform.ToString();
				switch (target.Type)
				{
					case TargetType.Game:
					case TargetType.Client:
						if (target.WindowsPlatform.bForceHighDPIInGameMode)
						{
							suffix += "-dpiaware";
						}
						break;
				}
				if (target.Platform == UnrealTargetPlatform.Win64 && !target.Architecture.bIsX64)
				{
					suffix += "-arm64";
				}
				target.WindowsPlatform.ManifestFile = FileReference.Combine(Unreal.EngineDirectory, "Build", "Windows", "Resources", String.Format("Default-{0}.manifest", suffix)).FullName;
			}
		}

		/// <summary>
		/// Nonzero once the warning that a Clang compiler ignores Edit and Continue has been logged
		/// </summary>
		private static int s_clangEditAndContinueWarningLogged;

		/// <summary>
		/// Nonzero once the compiler taken from the receipt of the installed engine has been logged
		/// </summary>
		private static int s_installedEngineCompilerLogged;

		/// <summary>
		/// Turns off Edit and Continue when the compiler of the target is a Clang compiler
		/// </summary>
		/// <param name="target">The target rules</param>
		/// <returns>True if bSupportEditAndContinue or bAdaptiveUnityEnablesEditAndContinue was turned off; false otherwise</returns>
		internal static bool DisableEditAndContinueForClang(TargetRules target)
		{
			if (!target.WindowsPlatform.Compiler.IsClang() || (!target.bSupportEditAndContinue && !target.bAdaptiveUnityEnablesEditAndContinue))
			{
				return false;
			}

			target.bSupportEditAndContinue = false;
			target.bAdaptiveUnityEnablesEditAndContinue = false;
			return true;
		}

		/// <summary>
		/// Sets the compiler of a target with the default compiler to the compiler of the installed engine, if that compiler is valid and is not ClangCustom
		/// </summary>
		/// <param name="target">The target rules</param>
		/// <param name="engineCompiler">Compiler of the installed engine</param>
		/// <param name="isCompilerValid">Returns true if a compiler is installed and valid for the target</param>
		/// <returns>True if the compiler was set; false otherwise</returns>
		internal static bool UseInstalledEngineCompiler(TargetRules target, WindowsCompiler engineCompiler, Func<WindowsCompiler, bool> isCompilerValid)
		{
			// Each machine points LLVM_CUSTOM_PATH at its own Clang, and the toolchain search throws when it is not set
			if (target.WindowsPlatform.Compiler != WindowsCompiler.Default || engineCompiler == WindowsCompiler.ClangCustom || !isCompilerValid(engineCompiler))
			{
				return false;
			}

			target.WindowsPlatform.Compiler = engineCompiler;
			return true;
		}

		/// <summary>
		/// Sets the compiler version of a target that uses the Clang compiler of the installed engine and requests no version to the version of the installed engine, if that version is valid
		/// </summary>
		/// <param name="target">The target rules</param>
		/// <param name="engineCompiler">Compiler of the installed engine</param>
		/// <param name="engineCompilerVersion">Version of the compiler of the installed engine, or null if the receipt has none</param>
		/// <param name="isCompilerVersionValid">Returns true if a version of a compiler is installed and valid for the target</param>
		internal static void UseInstalledEngineCompilerVersion(TargetRules target, WindowsCompiler engineCompiler, VersionNumber? engineCompilerVersion, Func<WindowsCompiler, VersionNumber, bool> isCompilerVersionValid)
		{
			// A newer MSVC can link against the engine binaries, so only a Clang version has to match
			if (engineCompilerVersion != null && engineCompiler.IsClang() && target.WindowsPlatform.Compiler == engineCompiler && String.IsNullOrEmpty(target.WindowsPlatform.CompilerVersion) && isCompilerVersionValid(engineCompiler, engineCompilerVersion))
			{
				target.WindowsPlatform.CompilerVersion = engineCompilerVersion.ToString();
			}
		}

		/// <summary>
		/// Validate if a precompiled engine compiler is compatitable with the currently used compiler
		/// </summary>
		/// <param name="engineCompiler"></param>
		/// <param name="engineCompilerVersion"></param>
		/// <param name="currentCompiler"></param>
		/// <param name="currentCompilerVersion"></param>
		/// <exception cref="BuildLogEventException"></exception>
		public static void ValidateToolchainVersion(WindowsCompiler engineCompiler, VersionNumber? engineCompilerVersion, WindowsCompiler currentCompiler, VersionNumber? currentCompilerVersion)
		{
			ValidateToolchainVersion(engineCompiler, engineCompilerVersion, currentCompiler, currentCompilerVersion, "this installed (Launcher/binary) engine", Unreal.IsEngineInstalled());
		}

		/// <summary>
		/// Validates that the compiler of precompiled engine binaries is compatible with the current compiler
		/// </summary>
		/// <param name="engineCompiler">Compiler of the engine binaries</param>
		/// <param name="engineCompilerVersion">Version of the engine compiler, if known</param>
		/// <param name="currentCompiler">Compiler of the target</param>
		/// <param name="currentCompilerVersion">Version of the compiler of the target, if known</param>
		/// <param name="engineCompilerSource">Binaries that the engine compiler was read from, for the messages</param>
		/// <param name="engineCompilerFromReceipt">True if the engine compiler was read from the receipt of an installed engine, which a target with the default compiler follows</param>
		/// <exception cref="BuildLogEventException">The compilers are not compatible</exception>
		internal static void ValidateToolchainVersion(WindowsCompiler engineCompiler, VersionNumber? engineCompilerVersion, WindowsCompiler currentCompiler, VersionNumber? currentCompilerVersion, string engineCompilerSource, bool engineCompilerFromReceipt)
		{
			string sourceEngineFix = engineCompilerFromReceipt ? " Otherwise, use an engine built from source." : String.Empty;

			// Check for incompatible compilers
			if (engineCompiler.IsMSVC() != currentCompiler.IsMSVC()
				|| (engineCompiler.IsClang() && currentCompiler.IsClang() && engineCompiler != currentCompiler))
			{
				string defaultCompilerFix = engineCompilerFromReceipt ? "set Project Settings > Platforms > Windows > Toolchain > Compiler Version to Default, which follows the engine; " : String.Empty;
				throw new BuildLogEventException(
					"The {Compiler} compiler does not match the {EngineCompiler} compiler of {EngineCompilerSource}, and the precompiled engine binaries are not binary-compatible with it. " +
					"Install {RequiredCompiler} and select it in one of these ways: " + defaultCompilerFix +
					"add the line Compiler={IniCompiler} under [/Script/WindowsTargetPlatform.WindowsTargetSettings] in Config/DefaultEngine.ini of the project; " +
					"set WindowsPlatform.Compiler = WindowsCompiler.{TargetCompiler}; in the .Target.cs of the target; or pass -Compiler={CommandLineCompiler}. " +
					"A .Target.cs that sets WindowsPlatform.Compiler overrides the project settings and -Compiler. " +
					"Static analysis, sanitizer, AutoRTFM and instrumentation settings that need another compiler override all of these." + sourceEngineFix,
					WindowsPlatform.GetCompilerName(currentCompiler), WindowsPlatform.GetCompilerName(engineCompiler), engineCompilerSource, WindowsPlatform.GetCompilerName(engineCompiler), engineCompiler, engineCompiler, engineCompiler);
			}

			// Check for incompatible MSVC version (newer MSVC is allowed)
			if (engineCompiler.IsMSVC() && currentCompiler.IsMSVC() && currentCompiler < engineCompiler)
			{
				throw new BuildLogEventException(
					"The {EngineCompiler} compiler of {EngineCompilerSource} is newer than the currently selected {Compiler}. " +
					"The precompiled engine binaries may reference intrinsics the older compiler does not provide, which will cause linker errors. " +
					"Select {RequiredCompiler} or newer in one of these ways: set Project Settings > Platforms > Windows > Toolchain > Compiler Version; " +
					"add the line Compiler={IniCompiler} under [/Script/WindowsTargetPlatform.WindowsTargetSettings] in Config/DefaultEngine.ini of the project; " +
					"set WindowsPlatform.Compiler = WindowsCompiler.{TargetCompiler}; in the .Target.cs of the target; or pass -Compiler={CommandLineCompiler}. " +
					"A .Target.cs that sets WindowsPlatform.Compiler overrides the project settings and -Compiler." + sourceEngineFix,
					WindowsPlatform.GetCompilerName(engineCompiler), engineCompilerSource, WindowsPlatform.GetCompilerName(currentCompiler), WindowsPlatform.GetCompilerName(engineCompiler), engineCompiler, engineCompiler, engineCompiler);
			}

			// Check for incompatible Clang version
			if (engineCompiler.IsClang() && currentCompiler.IsClang() && engineCompiler == currentCompiler
				&& engineCompilerVersion != null && currentCompilerVersion != null
				&& engineCompilerVersion != currentCompilerVersion)
			{
				string defaultVersionFix = engineCompilerFromReceipt ? "set no compiler version, which follows the engine; " : String.Empty;
				throw new BuildLogEventException(
					"The compiler of {EngineCompilerSource} is {EngineCompiler} {EngineVersion} but the currently selected compiler is {Compiler} {Version}. " +
					"Modules built with a different compiler version cannot be linked against the precompiled engine binaries. " +
					"Install {RequiredCompiler} {RequiredVersion} and select it in one of these ways: " + defaultVersionFix +
					"add the line CompilerVersion={IniVersion} under [/Script/WindowsTargetPlatform.WindowsTargetSettings] in Config/DefaultEngine.ini of the project; " +
					"set WindowsPlatform.CompilerVersion = \"{TargetVersion}\"; in the .Target.cs of the target; or pass -CompilerVersion={CommandLineVersion}." + sourceEngineFix,
					engineCompilerSource, WindowsPlatform.GetCompilerName(engineCompiler), engineCompilerVersion, WindowsPlatform.GetCompilerName(currentCompiler), currentCompilerVersion, WindowsPlatform.GetCompilerName(engineCompiler), engineCompilerVersion, engineCompilerVersion, engineCompilerVersion, engineCompilerVersion);
			}
		}

		/// <summary>
		/// Gets the receipt of the installed engine target that a target builds against
		/// </summary>
		/// <param name="appName">App name of the target</param>
		/// <param name="platform">Platform of the target</param>
		/// <param name="configuration">Configuration of the target</param>
		/// <param name="architectures">Architectures of the target</param>
		/// <returns>The receipt file, or null if the engine is not installed</returns>
		internal static FileReference? GetInstalledEngineReceiptFile(string appName, UnrealTargetPlatform platform, UnrealTargetConfiguration configuration, UnrealArchitectures architectures) =>
			Unreal.IsEngineInstalled() ? TargetReceipt.GetDefaultPath(Unreal.EngineDirectory, appName, platform, configuration, architectures) : null;

		/// <summary>
		/// Reads the compiler of an installed engine target from its receipt
		/// </summary>
		/// <param name="receiptFile">Receipt of the engine target</param>
		/// <param name="engineCompiler">Receives the compiler of the engine target</param>
		/// <param name="engineCompilerVersion">Receives the version of the engine compiler, or null if the receipt has none</param>
		/// <returns>True if the receipt was read and names a compiler; false otherwise</returns>
		internal static bool TryReadInstalledEngineCompiler(FileReference receiptFile, out WindowsCompiler engineCompiler, out VersionNumber? engineCompilerVersion)
		{
			if (TargetReceipt.TryRead(receiptFile, Unreal.EngineDirectory, out TargetReceipt? engineReceipt) && engineReceipt.Compiler != null)
			{
				engineCompiler = engineReceipt.Compiler.Value;
				engineCompilerVersion = engineReceipt.CompilerVersion;
				return true;
			}

			engineCompiler = WindowsCompiler.Default;
			engineCompilerVersion = null;
			return false;
		}

		static bool s_toolchainWarningLogged = false;

		/// <summary>
		/// Validates the compiler and toolchain of a target against the installed engine and the preferred versions
		/// </summary>
		/// <param name="target">The target rules</param>
		/// <param name="requestedCompilerVersion">Compiler version that the target requested, or null for none</param>
		/// <param name="hasEngineCompiler">True if the receipt of the installed engine names a compiler</param>
		/// <param name="engineCompiler">Compiler of the installed engine</param>
		/// <param name="engineCompilerVersion">Version of the compiler of the installed engine, or null if the receipt has none</param>
		void ValidateToolchainVersion(TargetRules target, string? requestedCompilerVersion, bool hasEngineCompiler, WindowsCompiler engineCompiler, VersionNumber? engineCompilerVersion)
		{
			// An installed engine ships prebuilt binaries and objects that are only compatible with the compiler that produced them.
			// This runs before any module is set up so the mismatch is reported instead of causing a build or runtime issue.
			if (hasEngineCompiler && !target.bGenerateProjectFiles && !MicrosoftPlatformSDK.IgnoreToolchainErrors)
			{
				ValidateToolchainVersion(engineCompiler, engineCompilerVersion, target.WindowsPlatform.Compiler, target.WindowsPlatform._environment?.CompilerVersion);
			}

			if (s_toolchainWarningLogged || target.WindowsPlatform._environment == null)
			{
				return;
			}

			// Ensure we're using a recent enough version of Clang given the MSVC version
			if (target.WindowsPlatform.Compiler.IsClang() && !MicrosoftPlatformSDK.IgnoreToolchainErrors)
			{
				VersionNumber clangVersion = target.WindowsPlatform.Compiler == WindowsCompiler.Intel ? MicrosoftPlatformSDK.GetClangVersionForIntelCompiler(target.WindowsPlatform._environment.CompilerPath) : target.WindowsPlatform._environment.CompilerVersion;
				VersionNumber minimumClang = MicrosoftPlatformSDK.GetMinimumClangVersionForVcVersion(target.WindowsPlatform._environment.ToolChainVersion);
				if (clangVersion < minimumClang)
				{
					throw new BuildException("MSVC toolchain version {0} requires Clang compiler version {1} or later. The current Clang compiler version was detected as: {2}", target.WindowsPlatform._environment.ToolChainVersion, minimumClang, clangVersion);
				}
			}

			if (target.WindowsPlatform.ToolchainVersionWarningLevel != WarningLevel.Off)
			{
				if (!MicrosoftPlatformSDK.IsPreferredVersion(target.WindowsPlatform.Compiler, target.WindowsPlatform._environment.CompilerVersion))
				{
					s_toolchainWarningLogged = true;
					VersionNumber preferred = MicrosoftPlatformSDK.GetLatestPreferredVersion(target.WindowsPlatform.Compiler);
					if (!String.IsNullOrEmpty(requestedCompilerVersion))
					{
						// Name the request so the installation dump below reads as context rather than as a failed selection
						Logger.LogWarning("{Compiler} compiler version {Version} was requested explicitly (WindowsPlatform.CompilerVersion={Requested}) and is not a preferred version. The latest preferred version is {PreferredVersion}", WindowsPlatform.GetCompilerName(target.WindowsPlatform.Compiler), target.WindowsPlatform._environment.CompilerVersion, requestedCompilerVersion, preferred);
					}
					MicrosoftPlatformSDK.DumpAllToolChainInstallations(target.WindowsPlatform.Compiler, target.Architecture, Logger);
					if (target.WindowsPlatform.ToolchainVersionWarningLevel == WarningLevel.Error)
					{
						throw new BuildLogEventException("{Compiler} compiler version {Version} is not a preferred version. Please use the latest preferred version {PreferredVersion}", WindowsPlatform.GetCompilerName(target.WindowsPlatform.Compiler), target.WindowsPlatform._environment.CompilerVersion, preferred);
					}
					else if (target.WindowsPlatform._environment.CompilerVersion < preferred)
					{
						Logger.LogInformation("{Compiler} compiler version {Version} is not a preferred version. Please use the latest preferred version {PreferredVersion}", WindowsPlatform.GetCompilerName(target.WindowsPlatform.Compiler), target.WindowsPlatform._environment.CompilerVersion, preferred);
					}
					else
					{
						Logger.LogInformation("{Compiler} compiler version {Version} is newer than latest preferred version {PreferredVersion}. Please use caution as this compiler has not been heavily tested", WindowsPlatform.GetCompilerName(target.WindowsPlatform.Compiler), target.WindowsPlatform._environment.CompilerVersion, preferred);
					}
				}

				if (target.WindowsPlatform.Compiler != target.WindowsPlatform.ToolChain && !MicrosoftPlatformSDK.IsPreferredVersion(target.WindowsPlatform.ToolChain, target.WindowsPlatform._environment.ToolChainVersion))
				{
					s_toolchainWarningLogged = true;
					VersionNumber preferred = MicrosoftPlatformSDK.GetLatestPreferredVersion(target.WindowsPlatform.ToolChain);
					if (target.WindowsPlatform.ToolchainVersionWarningLevel == WarningLevel.Error)
					{
						throw new BuildLogEventException("{Toolchain} toolchain version {Version} is not a preferred version. Please use the latest preferred version {PreferredVersion}", WindowsPlatform.GetCompilerName(target.WindowsPlatform.ToolChain), target.WindowsPlatform._environment.ToolChainVersion, preferred);
					}
					else if (target.WindowsPlatform._environment.ToolChainVersion < preferred)
					{
						Logger.LogInformation("{Toolchain} toolchain version {Version} is not a preferred version. Please use a preferred toolchain such as {PreferredVersion}", WindowsPlatform.GetCompilerName(target.WindowsPlatform.ToolChain), target.WindowsPlatform._environment.ToolChainVersion, preferred);
					}
					else
					{
						Logger.LogInformation("{Toolchain} toolchain version {Version} is newer than latest preferred version {PreferredVersion}. Please use caution as this toolchain has not been heavily tested", WindowsPlatform.GetCompilerName(target.WindowsPlatform.ToolChain), target.WindowsPlatform._environment.ToolChainVersion, preferred);
					}
				}
			}
		}

		/// <summary>
		/// Gets the compiler of a target that enables UndefinedBehaviorSanitizer
		/// </summary>
		/// <param name="compiler">The compiler of the target</param>
		/// <param name="epicClangInstalled">Whether a valid EpicClang is installed for the target architecture</param>
		/// <returns>The compiler if it is Clang based, else EpicClang when installed, else Clang</returns>
		internal static WindowsCompiler GetUndefinedBehaviorSanitizerCompiler(WindowsCompiler compiler, bool epicClangInstalled)
		{
			if (compiler.IsClang())
			{
				return compiler;
			}
			return epicClangInstalled ? WindowsCompiler.EpicClang : WindowsCompiler.Clang;
		}

		/// <summary>
		/// Checks that the Clang runtimes of the enabled sanitizers and code coverage exist for the architecture of the target
		/// </summary>
		/// <param name="target">The target</param>
		/// <param name="environment">The VC environment of the target</param>
		private static void ValidateClangRuntimes(TargetRules target, VCEnvironment environment)
		{
			(bool Enabled, string Feature, string Name)[] runtimes =
			[
				(target.WindowsPlatform.bEnableAddressSanitizer, "AddressSanitizer", "clang_rt.asan_dynamic"),
				(target.WindowsPlatform.bEnableUndefinedBehaviorSanitizer, "UndefinedBehaviorSanitizer", "clang_rt.ubsan_standalone"),
				(target.bCodeCoverage, "code coverage", "clang_rt.profile"),
			];
			foreach ((bool Enabled, string Feature, string Name) runtime in runtimes.Where(x => x.Enabled))
			{
				if (environment.Architecture == UnrealArch.Arm64ec)
				{
					throw new BuildLogEventException("{Target} cannot use {Feature} on {Architecture} because Clang has no runtime for it. Build with -Architecture=arm64 or -Architecture=x64.", target.Name, runtime.Feature, environment.Architecture);
				}

				FileReference runtimeFile = FileReference.Combine(environment.ClangWindowsRuntimeDir, $"{runtime.Name}{VCToolChain.GetClangRuntimeSuffix(environment.Compiler, environment.Architecture)}.lib");
				if (!FileReference.Exists(runtimeFile))
				{
					string fix = environment.Architecture.bIsX64 ? "Build with a compiler that ships it." : "Build with -Architecture=x64 or with a compiler that ships it.";
					throw new BuildLogEventException("{Target} {Architecture} requires {RuntimeFile} for {Feature}, but the file is missing. {Fix}", target.Name, environment.Architecture, runtimeFile, runtime.Feature, fix);
				}
			}
		}

		/// <summary>
		/// Gets the default compiler which should be used, if it's not set explicitly by the target, command line, or config file.
		/// </summary>
		/// <returns>The default compiler version</returns>
		private static IEnumerable<WindowsCompiler> GetPreferredCompilers(TargetRules? targetRules)
		{
			if (targetRules == null)
			{
				yield break;
			}
			foreach (string enumString in targetRules.WindowsPlatform.PreferredCompilers)
			{
				if (Enum.TryParse(enumString, out WindowsCompiler result))
				{
					yield return result;
				}
			}
		}

		/// <summary>
		/// Gets the default compiler which should be used, if it's not set explicitly by the target, command line, or config file.
		/// </summary>
		/// <returns>The default compiler version</returns>
		internal static WindowsCompiler GetDefaultCompiler(TargetRules? targetRules, UnrealArch architecture, ILogger logger, bool skipWarning = false)
		{
			IEnumerable<WindowsCompiler> preferredCompilers = GetPreferredCompilers(targetRules);
			if (preferredCompilers.Any())
			{
				WindowsCompiler compiler = preferredCompilers.FirstOrDefault(x => MicrosoftPlatformSDK.HasValidCompiler(x, architecture, logger));
				if (compiler != default)
				{
					if (compiler != preferredCompilers.First())
					{
						logger.Log(skipWarning || MicrosoftPlatformSDK.IgnoreToolchainErrors ? LogLevel.Debug : LogLevel.Warning, "{Target} {Platform} {Architecture} preferred compiler {Preferred} not available, compiler set to {Compiler}", targetRules?.Name ?? "Default", targetRules?.Platform ?? UnrealTargetPlatform.Win64, architecture, preferredCompilers.First(), compiler);
					}
					else
					{
						logger.LogDebug("{Target} {Platform} {Architecture} Compiler set to preferred compiler {Compiler}", targetRules?.Name ?? "Default", targetRules?.Platform ?? UnrealTargetPlatform.Win64, architecture, compiler);
					}
					return compiler;
				}
				logger.Log(skipWarning || MicrosoftPlatformSDK.IgnoreToolchainErrors ? LogLevel.Debug : LogLevel.Warning, "{Target} {Platform} {Architecture} No preferred compilers available [{Preferred}]", targetRules?.Name ?? "Default", targetRules?.Platform ?? UnrealTargetPlatform.Win64, architecture, String.Join(',', preferredCompilers));
			}

			return GetDefaultToolchain(targetRules, architecture, logger, skipWarning);
		}

		/// <summary>
		/// Gets the default toolchain which should be used, if it's not set explicitly by the target, command line, or config file.
		/// </summary>
		/// <returns>The default toolchain version</returns>
		internal static WindowsCompiler GetDefaultToolchain(TargetRules? targetRules, UnrealArch architecture, ILogger logger, bool skipWarning = false)
		{
			// If the compiler is set to MSVC, it should also be used as the toolchain
			if (targetRules?.WindowsPlatform.Compiler.IsMSVC() == true)
			{
				return targetRules.WindowsPlatform.Compiler;
			}

			// Check if any valid compilers are installed so a warning can be shown if none are available
			bool compilerAvailable = MicrosoftPlatformSDK.HasValidCompiler(WindowsCompiler.VisualStudio, architecture, NullLogger.Instance);
			if (!compilerAvailable && !skipWarning && !MicrosoftPlatformSDK.IgnoreToolchainErrors && !MicrosoftPlatformSDK.IsCrossCompiling)
			{
				UEBuildPlatformSDK? sdk = GetSDK(UnrealTargetPlatform.Win64);
				VersionNumber? minimumMsvcVersion = sdk?.GetVersionNumberFromConfig("MinimumVisualCppVersion");
				VersionNumber? preferredMsvcVersion = sdk?.GetVersionNumberRangeArrayFromConfig("PreferredVisualCppVersions")?.FirstOrDefault()?.Min;
				string minimumMsvcVersionStr = minimumMsvcVersion?.ToString() ?? "Latest";
				string minimumVsVersionStr = GetMinimumVisualStudioVersionString();
				string preferredMsvcVersionStr = preferredMsvcVersion?.ToString() ?? "Latest";
				string preferredComponentStr = GetMsvcComponentName(architecture);

				// If we do have a Visual Studio installation, but we're missing just the C++ parts, warn about that.
				if (MicrosoftPlatformSDK.FindVisualStudioInstallations(NullLogger.Instance).Any())
				{
					logger.LogWarning("Visual Studio is installed, but is out of date or missing a valid C++ toolchain (minimum version {MinVersion}, preferred version {PreferredVersion}). Please update to Visual Studio {MinimumVsVersionStr} or later and verify that the \"{Component}\" component is selected in the Visual Studio installation options.",
						minimumMsvcVersionStr,
						preferredMsvcVersionStr,
						minimumVsVersionStr,
						preferredComponentStr);
				}
				else
				{
					logger.LogWarning("No valid Visual C++ toolchain was found (minimum version {MinVersion}, preferred version {PreferredVersion}). Please download and install Visual Studio {MinimumVsVersionStr} or later and verify that the \"{Component}\" component is selected in the Visual Studio installation options.",
						minimumMsvcVersionStr,
						preferredMsvcVersionStr,
						minimumVsVersionStr,
						preferredComponentStr);
				}
			}

			// Default to any available visual studio compiler
			return WindowsCompiler.VisualStudio;
		}

		/// <summary>
		/// Gets the name of the Visual Studio Installer component of the preferred MSVC toolchain
		/// </summary>
		/// <param name="architecture">The target architecture</param>
		/// <returns>The component name</returns>
		internal static string GetMsvcComponentName(UnrealArch architecture) => GetMsvcComponentName(GetSDK(UnrealTargetPlatform.Win64)?.GetVersionNumberRangeArrayFromConfig("PreferredVisualCppVersions")?.FirstOrDefault()?.Min, architecture);

		/// <summary>
		/// Gets the name of the Visual Studio Installer component of an MSVC toolchain
		/// </summary>
		/// <param name="msvcVersion">The MSVC version, or null for the latest</param>
		/// <param name="architecture">The target architecture</param>
		/// <returns>The component name</returns>
		internal static string GetMsvcComponentName(VersionNumber? msvcVersion, UnrealArch architecture)
		{
			string archStr = architecture == UnrealArch.X64 ? "x64/x86" : "ARM64/ARM64EC";
			return msvcVersion != null ?
				$"MSVC Build Tools v{String.Join('.', msvcVersion.Components.Take(2))} for {archStr}" :
				$"MSVC Build Tools for {archStr} (Latest)";
		}

		/// <summary>
		/// Gets the minimum Visual Studio version to install for a valid MSVC toolchain
		/// </summary>
		/// <returns>The year and the minimum Visual Studio 2026 version, or "Latest" if the version is not configured</returns>
		internal static string GetMinimumVisualStudioVersionString()
		{
			VersionNumber? minimumVsVersion = GetSDK(UnrealTargetPlatform.Win64)?.GetVersionNumberFromConfig("MinimumVisualStudio2026Version");
			return minimumVsVersion != null ? $"2026 {minimumVsVersion}" : "Latest";
		}

		/// <summary>
		/// Returns the human-readable name of the given compiler
		/// </summary>
		/// <param name="compiler">The compiler value</param>
		/// <returns>Name of the compiler</returns>
		public static string GetCompilerName(WindowsCompiler compiler)
		{
			return MicrosoftPlatformSDK.GetCompilerName(compiler);
		}

		/// <summary>
		/// Get the first Visual Studio install directory for the given compiler version. Note that it is possible for the compiler toolchain to be installed without
		/// Visual Studio.
		/// </summary>
		/// <param name="compiler">Version of the toolchain to look for.</param>
		/// <param name="logger">Logger for output</param>
		/// <returns>True if the directory was found, false otherwise.</returns>
		public static IEnumerable<DirectoryReference>? TryGetVSInstallDirs(WindowsCompiler compiler, ILogger logger)
		{
			List<VisualStudioInstallation> installations = MicrosoftPlatformSDK.FindVisualStudioInstallations(compiler, logger);
			if (installations.Count == 0)
			{
				return null;
			}

			return installations.Select(x => x.BaseDir);
		}

		/// <summary>
		/// Determines if a given compiler is installed and valid
		/// </summary>
		/// <param name="compiler">Compiler to check for</param>
		/// <param name="architecture">Architecture the compiler must support</param>
		/// <param name="logger">Logger for output</param>
		/// <returns>True if the given compiler is installed and valid</returns>
		public static bool HasCompiler(WindowsCompiler compiler, UnrealArch architecture, ILogger logger)
		{
			return MicrosoftPlatformSDK.HasCompiler(compiler, architecture, logger);
		}

		/// <summary>
		/// Determines the directory containing the MSVC toolchain
		/// </summary>
		/// <param name="compiler">Major version of the compiler to use</param>
		/// <param name="compilerVersion">The minimum compiler version to use</param>
		/// <param name="architecture">Architecture that is required</param>
		/// <param name="logger">Logger for output</param>
		/// <param name="outToolChainVersion">Receives the chosen toolchain version</param>
		/// <param name="outToolChainDir">Receives the directory containing the toolchain</param>
		/// <param name="outRedistDir">Receives the optional directory containing redistributable components</param>
		/// <returns>True if the toolchain directory was found correctly</returns>
		public static bool TryGetToolChainDir(WindowsCompiler compiler, string? compilerVersion, UnrealArch architecture, ILogger logger, [NotNullWhen(true)] out VersionNumber? outToolChainVersion, [NotNullWhen(true)] out DirectoryReference? outToolChainDir, out DirectoryReference? outRedistDir)
		{
			return MicrosoftPlatformSDK.TryGetToolChainDir(compiler, compilerVersion, architecture, logger, out outToolChainVersion, out outToolChainDir, out outRedistDir);
		}

		public static string GetArchitectureName(UnrealArch arch)
		{
			return arch.ToString();
		}

		public static bool TryGetWindowsSdkDir(string? desiredVersion, ILogger logger, [NotNullWhen(true)] out VersionNumber? outSdkVersion, [NotNullWhen(true)] out DirectoryReference? outSdkDir)
		{
			return MicrosoftPlatformSDK.TryGetWindowsSdkDir(desiredVersion, logger, out outSdkVersion, out outSdkDir);
		}

		/// <summary>
		/// Gets the platform name that should be used.
		/// </summary>
		public override string GetPlatformName()
		{
			return "Windows";
		}

		/// <summary>
		/// If this platform can be compiled with SN-DBS
		/// </summary>
		public override bool CanUseSNDBS()
		{
			return true;
		}

		public override IReadOnlyDictionary<string, string>? GetSNDBSToolTemplates()
		{
			return s_sndbsToolTemplates;
		}

		/// <summary>
		/// If this platform can be compiled with FASTBuild
		/// </summary>
		public override bool CanUseFASTBuild()
		{
			return true;
		}

		public override bool ShouldCreateImportLibrariesSeparately()
		{
			return true;
		}

		/// <summary>
		/// Whether this platform supports context-sensitive PGO training and optimization.
		/// </summary>
		public override bool SupportsContextSensitivePGO()
		{
			// Platforms derived from Windows need their own profile runtime link setup for context-sensitive training.
			return Platform == UnrealTargetPlatform.Win64;
		}

		/// <summary>
		/// Determines if the given name is a build product for a target.
		/// </summary>
		/// <param name="fileName">The name to check</param>
		/// <param name="namePrefixes">Target or application names that may appear at the start of the build product name (eg. "UnrealEditor", "ShooterGameEditor")</param>
		/// <param name="nameSuffixes">Suffixes which may appear at the end of the build product name</param>
		/// <returns>True if the string matches the name of a build product, false otherwise</returns>
		public override bool IsBuildProduct(string fileName, string[] namePrefixes, string[] nameSuffixes)
		{
			IEnumerable<string> extensions = [
				".exe",
				".dll",
				".dll.response",
				".dll.rsp",
				".lib",
				".pdb",
				".full.pdb",
				".exp",
				".obj",
				".map",
				".objpaths",
				".natvis",
				".natstepfilter",
				".natjmc"
			];

			return extensions.Any(x => IsBuildProductName(fileName, namePrefixes, nameSuffixes, x))
				|| extensions.Select(x => $".alt{x}").Any(x => IsBuildProductName(fileName, namePrefixes, nameSuffixes, x));

		}

		/// <summary>
		/// Get the extension to use for the given binary type
		/// </summary>
		/// <param name="inBinaryType"> The binrary type being built</param>
		/// <returns>string    The binary extenstion (ie 'exe' or 'dll')</returns>
		public override string GetBinaryExtension(UEBuildBinaryType inBinaryType)
		{
			switch (inBinaryType)
			{
				case UEBuildBinaryType.DynamicLinkLibrary:
					return ".dll";
				case UEBuildBinaryType.Executable:
					return ".exe";
				case UEBuildBinaryType.StaticLibrary:
					return ".lib";
			}
			return base.GetBinaryExtension(inBinaryType);
		}

		/// <summary>
		/// Get the extensions to use for debug info for the given binary type
		/// </summary>
		/// <param name="target">The target being built</param>
		/// <param name="inBinaryType"> The binary type being built</param>
		/// <returns>string[]    The debug info extensions (i.e. 'pdb')</returns>
		public override string[] GetDebugInfoExtensions(ReadOnlyTargetRules target, UEBuildBinaryType inBinaryType)
		{
			switch (inBinaryType)
			{
				case UEBuildBinaryType.DynamicLinkLibrary:
				case UEBuildBinaryType.Executable:
					return [".pdb"];
			}
			return [];
		}

		public override bool HasDefaultBuildConfig(UnrealTargetPlatform platform, DirectoryReference projectPath)
		{
			// check the base settings
			return base.HasDefaultBuildConfig(platform, projectPath);
		}

		/// <summary>
		/// Modify the rules for a newly created module, where the target is a different host platform.
		/// This is not required - but allows for hiding details of a particular platform.
		/// </summary>
		/// <param name="moduleName">The name of the module</param>
		/// <param name="rules">The module rules</param>
		/// <param name="target">The target being build</param>
		public override void ModifyModuleRulesForOtherPlatform(string moduleName, ModuleRules rules, ReadOnlyTargetRules target)
		{
			// Only x64 Linux hosts can cook for Windows, since DXC is not built for Linux on Arm64. WinGDK and other derived platforms are not supported.
			if (Platform != UnrealTargetPlatform.Win64 || target.Platform != UnrealTargetPlatform.Linux)
			{
				return;
			}

			// don't do any target platform stuff if the platform is not available
			if (!UEBuildPlatform.IsPlatformAvailableForTarget(Platform, target, ignoreSDKCheck: true))
			{
				return;
			}

			bool buildTargetPlatform = moduleName == "Engine" && !target.bBuildRequiresCookedData && target.bBuildDeveloperTools;

			// allow standalone tools to use target platform modules, without needing Engine
			buildTargetPlatform |= moduleName == "TargetPlatform" && target.bForceBuildTargetPlatforms;

			if (buildTargetPlatform)
			{
				rules.DynamicallyLoadedModuleNames.Add("WindowsTargetPlatformSettings");
				rules.DynamicallyLoadedModuleNames.Add("WindowsTargetPlatformControls");
				rules.DynamicallyLoadedModuleNames.Add("WindowsTargetPlatform");
			}

			// Project Settings > Platforms > Windows
			if (moduleName == "Engine" && target.bBuildEditor)
			{
				rules.DynamicallyLoadedModuleNames.Add("WindowsPlatformEditor");
			}

			if (moduleName == ShaderFormatAnchorModuleName &&
				(target.bForceBuildShaderFormats || (!target.bBuildRequiresCookedData && target.bBuildWithEditorOnlyData && target.Type != TargetType.Program)))
			{
				rules.DynamicallyLoadedModuleNames.Add("ShaderFormatD3D");
			}
		}

		/// <summary>
		/// Gets the application icon for a given project
		/// </summary>
		/// <param name="projectFile">The project file</param>
		/// <returns>The icon to use for this project</returns>
		public static FileReference GetWindowsApplicationIcon(FileReference? projectFile)
		{
			// Check if there's a custom icon
			if (projectFile != null)
			{
				FileReference iconFile = FileReference.Combine(projectFile.Directory, "Build", "Windows", "Application.ico");
				if (FileReference.Exists(iconFile))
				{
					return iconFile;
				}
			}

			// Otherwise use the default
			return FileReference.Combine(Unreal.EngineDirectory, "Build", "Windows", "Resources", "Default.ico");
		}

		/// <summary>
		/// Gets the application icon for a given project
		/// </summary>
		/// <param name="projectFile">The project file</param>
		/// <returns>The icon to use for this project</returns>
		public virtual FileReference GetApplicationIcon(FileReference projectFile)
		{
			return GetWindowsApplicationIcon(projectFile);
		}

		/// <summary>
		/// Modify the rules for a newly created module, in a target that's being built for this platform.
		/// This is not required - but allows for hiding details of a particular platform.
		/// </summary>
		/// <param name="moduleName">The name of the module</param>
		/// <param name="rules">The module rules</param>
		/// <param name="target">The target being build</param>
		public override void ModifyModuleRulesForActivePlatform(string moduleName, ModuleRules rules, ReadOnlyTargetRules target)
		{
			bool buildShaderFormats = target.bForceBuildShaderFormats;

			if (!target.bBuildRequiresCookedData && target.Type != TargetType.Program)
			{
				if (moduleName == ShaderFormatAnchorModuleName)
				{
					buildShaderFormats = true;
				}
			}

			// If instrumentation is active, we need to inject the instrumentation module in every other module
			if (target.WindowsPlatform.bEnableInstrumentation && moduleName != "Instrumentation")
			{
				rules.PrivateDependencyModuleNames.Add("Instrumentation");
			}

			// allow standalone tools to use target platform modules, without needing Engine
			if (moduleName == "TargetPlatform")
			{
				if (target.bForceBuildTargetPlatforms)
				{
					rules.DynamicallyLoadedModuleNames.Add("WindowsTargetPlatform");
					rules.DynamicallyLoadedModuleNames.Add("WindowsTargetPlatformSettings");
					rules.DynamicallyLoadedModuleNames.Add("WindowsTargetPlatformControls");
				}
			}

			if (moduleName == ShaderFormatAnchorModuleName && buildShaderFormats)
			{
				rules.DynamicallyLoadedModuleNames.Add("ShaderFormatD3D");
				rules.DynamicallyLoadedModuleNames.Add("ShaderFormatOpenGL");
				rules.DynamicallyLoadedModuleNames.Add("ShaderFormatVectorVM");

				rules.DynamicallyLoadedModuleNames.Remove("VulkanRHI");
				rules.DynamicallyLoadedModuleNames.Add("VulkanShaderFormat");
			}

			// Delay-load D3D12 so we can use the latest features and still run on downlevel versions of the OS
			rules.PublicDelayLoadDLLs.Add("d3d12.dll");
		}

		/// <summary>
		/// Setup the target environment for building
		/// </summary>
		/// <param name="target">Settings for the target being compiled</param>
		/// <param name="compileEnvironment">The compile environment for this target</param>
		/// <param name="linkEnvironment">The link environment for this target</param>
		public override void SetUpEnvironment(ReadOnlyTargetRules target, CppCompileEnvironment compileEnvironment, LinkEnvironment linkEnvironment)
		{
			if (target.WindowsPlatform.bEnableInstrumentation) 
			{
				compileEnvironment.Definitions.Add("USING_INSTRUMENTATION=1");
			}

			// @todo Remove this hack to work around broken includes
			compileEnvironment.Definitions.Add("NDIS_MINIPORT_MAJOR_VERSION=0");

			compileEnvironment.Definitions.Add("WIN32=1");

			compileEnvironment.Definitions.Add(String.Format("_WIN32_WINNT=0x{0:X4}", target.WindowsPlatform.TargetWindowsVersion));
			compileEnvironment.Definitions.Add(String.Format("WINVER=0x{0:X4}", target.WindowsPlatform.TargetWindowsVersion));
			compileEnvironment.Definitions.Add(String.Format("NTDDI_VERSION=0x{0:X8}", target.WindowsPlatform.TargetWindowsMinorVersion));

			compileEnvironment.Definitions.Add("PLATFORM_WINDOWS=1");
			compileEnvironment.Definitions.Add("PLATFORM_MICROSOFT=1");
			compileEnvironment.Definitions.Add("UE_PLATFORM_WINDOWS=1");
			compileEnvironment.Definitions.Add("UE_PLATFORM_MICROSOFT=1");

			string? overridePlatformHeaderName = GetOverridePlatformHeaderName();
			if (!String.IsNullOrEmpty(overridePlatformHeaderName))
			{
				compileEnvironment.Definitions.Add(String.Format("OVERRIDE_PLATFORM_HEADER_NAME={0}", overridePlatformHeaderName));
			}

			if (target.IsInPlatformGroup(UnrealPlatformGroup.Windows) && target.WindowsPlatform.RayTracingMode != WindowsRayTracingRuntimeMode.Disabled && target.Type != TargetType.Server)
			{
				compileEnvironment.Definitions.Add("RHI_RAYTRACING=1");
			}

			// Explicitly exclude the MS C++ runtime libraries we're not using, to ensure other libraries we link with use the same
			// runtime library as the engine.
			bool useDebugCRT = target.Configuration == UnrealTargetConfiguration.Debug && target.bDebugBuildsActuallyUseDebugCRT;
			if (!target.bUseStaticCRT || useDebugCRT)
			{
				linkEnvironment.ExcludedLibraries.Add("LIBCMT");
				linkEnvironment.ExcludedLibraries.Add("LIBCPMT");
			}
			if (!target.bUseStaticCRT || !useDebugCRT)
			{
				linkEnvironment.ExcludedLibraries.Add("LIBCMTD");
				linkEnvironment.ExcludedLibraries.Add("LIBCPMTD");
			}
			if (target.bUseStaticCRT || useDebugCRT)
			{
				linkEnvironment.ExcludedLibraries.Add("MSVCRT");
				linkEnvironment.ExcludedLibraries.Add("MSVCPRT");
			}
			if (target.bUseStaticCRT || !useDebugCRT)
			{
				linkEnvironment.ExcludedLibraries.Add("MSVCRTD");
				linkEnvironment.ExcludedLibraries.Add("MSVCPRTD");
			}
			linkEnvironment.ExcludedLibraries.Add("LIBC");
			linkEnvironment.ExcludedLibraries.Add("LIBCP");
			linkEnvironment.ExcludedLibraries.Add("LIBCD");
			linkEnvironment.ExcludedLibraries.Add("LIBCPD");

			//@todo ATL: Currently, only VSAccessor requires ATL (which is only used in editor builds)
			// When compiling games, we do not want to include ATL - and we can't when compiling games
			// made with Launcher build due to VS 2012 Express not including ATL.
			// If more modules end up requiring ATL, this should be refactored into a BuildTarget flag (bNeedsATL)
			// that is set by the modules the target includes to allow for easier tracking.
			// Alternatively, if VSAccessor is modified to not require ATL than we should always exclude the libraries.
			if (target.LinkType == TargetLinkType.Monolithic &&
				(target.Type == TargetType.Game || target.Type == TargetType.Client || target.Type == TargetType.Server))
			{
				linkEnvironment.ExcludedLibraries.Add("atl");
				linkEnvironment.ExcludedLibraries.Add("atls");
				linkEnvironment.ExcludedLibraries.Add("atlsd");
				linkEnvironment.ExcludedLibraries.Add("atlsn");
				linkEnvironment.ExcludedLibraries.Add("atlsnd");
			}

			// Add the library used for the delayed loading of DLLs.
			linkEnvironment.SystemLibraries.Add("delayimp.lib");

			//@todo - remove once FB implementation uses Http module
			if (target.bCompileAgainstEngine)
			{
				// link against wininet (used by FBX and Facebook)
				linkEnvironment.SystemLibraries.Add("wininet.lib");
			}

			// Compile and link with Win32 API libraries.
			linkEnvironment.SystemLibraries.Add("rpcrt4.lib");
			//LinkEnvironment.AdditionalLibraries.Add("wsock32.lib");
			linkEnvironment.SystemLibraries.Add("ws2_32.lib");
			linkEnvironment.SystemLibraries.Add("dbghelp.lib");
			linkEnvironment.SystemLibraries.Add("comctl32.lib");
			linkEnvironment.SystemLibraries.Add("Winmm.lib");
			linkEnvironment.SystemLibraries.Add("kernel32.lib");
			linkEnvironment.SystemLibraries.Add("user32.lib");
			linkEnvironment.SystemLibraries.Add("gdi32.lib");
			linkEnvironment.SystemLibraries.Add("winspool.lib");
			linkEnvironment.SystemLibraries.Add("comdlg32.lib");
			linkEnvironment.SystemLibraries.Add("advapi32.lib");
			linkEnvironment.SystemLibraries.Add("shell32.lib");
			linkEnvironment.SystemLibraries.Add("ole32.lib");
			linkEnvironment.SystemLibraries.Add("oleaut32.lib");
			linkEnvironment.SystemLibraries.Add("uuid.lib");
			linkEnvironment.SystemLibraries.Add("odbc32.lib");
			linkEnvironment.SystemLibraries.Add("odbccp32.lib");
			linkEnvironment.SystemLibraries.Add("netapi32.lib");
			linkEnvironment.SystemLibraries.Add("iphlpapi.lib");
			linkEnvironment.SystemLibraries.Add("setupapi.lib"); //  Required for access monitor device enumeration
			linkEnvironment.SystemLibraries.Add("synchronization.lib"); // Required for WaitOnAddress and WakeByAddressSingle

			// Windows 7 Desktop Windows Manager API for Slate Windows Compliance
			linkEnvironment.SystemLibraries.Add("dwmapi.lib");

			// IME
			linkEnvironment.SystemLibraries.Add("imm32.lib");

			// For 64-bit builds, we'll forcibly ignore a linker warning with DirectInput.  This is
			// Microsoft's recommended solution as they don't have a fixed .lib for us.
			linkEnvironment.AdditionalArguments += " /ignore:4078";

			// Set up default stack size
			linkEnvironment.DefaultStackSize = target.WindowsPlatform.DefaultStackSize;
			linkEnvironment.DefaultStackSizeCommit = target.WindowsPlatform.DefaultStackSizeCommit;

			linkEnvironment.ModuleDefinitionFile = target.WindowsPlatform.ModuleDefinitionFile;

			int clampedMaxNumTLSSlots = Math.Max(0, target.WindowsPlatform.MaxNumTlsSlots);
			int clampedThreadsWithTlsSlotsMax = Math.Max(0, target.WindowsPlatform.ThreadsWithTlsSlotsMax);
			int clampedThreadsWithTlsSlotsInitial = Math.Max(0, target.WindowsPlatform.ThreadsWithTlsSlotsInitial);
			int clampedThreadsWithTlsSlotsBatchSize = Math.Max(0, target.WindowsPlatform.ThreadsWithTlsSlotsBatchSize);
			compileEnvironment.Definitions.Add("PLATFORM_MAX_NUM_TLS_SLOTS=" + clampedMaxNumTLSSlots.ToString());
			compileEnvironment.Definitions.Add("PLATFORM_THREADS_WITH_TLS_SLOTS_MAX=" + clampedThreadsWithTlsSlotsMax.ToString());
			compileEnvironment.Definitions.Add("PLATFORM_THREADS_WITH_TLS_SLOTS_INITIAL=" + clampedThreadsWithTlsSlotsInitial.ToString());
			compileEnvironment.Definitions.Add("PLATFORM_THREADS_WITH_TLS_SLOTS_BATCHSIZE=" + clampedThreadsWithTlsSlotsBatchSize.ToString());
		}

		/// <inheritdoc/>
		protected override string? GetStalePGOProfileDataReason(ReadOnlyTargetRules target)
		{
			if (base.GetStalePGOProfileDataReason(target) is string baseReason)
			{
				return baseReason;
			}

			// A non-merged MSVC .pgd is unusable without .pgc files
			if (target.WindowsPlatform.Compiler.IsMSVC() && String.IsNullOrEmpty(target.WindowsPlatform.PreMergedPgdFilename)
				&& target.PGOProfileDataFiles is { Count: > 0 } deps
				&& !DirectoryReference.EnumerateFiles(deps.First().Directory, $"{deps.First().GetFileNameWithoutExtension()}!*.pgc").Any())
			{
				return $"Profile Guided Optimization (PGO) was requested for \"{target.Name} {target.Platform} {target.Configuration}\" but the .pgd \"{deps.First()}\" has no matching .pgc count files; generate them or specify a pre-merged .pgd (-PGOMergedPGD).";
			}

			// -IgnoreStalePGOData opts into detecting stale data early instead of failing the link with LNK1268.
			if (!target.WindowsPlatform.bIgnoreStalePGOData || target.WindowsPlatform.Environment == null || target.PGOProfileDataFiles is not { Count: > 0 } profileData)
			{
				return null;
			}

			FileReference compilerVersionFile = WindowsPGOMetadata.GetCompilerInfoFileForRead(profileData.First());
			if (!FileReference.Exists(compilerVersionFile))
			{
				return null;
			}

			string[] lines = FileReference.ReadAllLines(compilerVersionFile);
			if (lines.Length < 2
				|| !Enum.TryParse(lines[0].Trim(), false, out WindowsCompiler profileCompiler)
				|| !VersionNumber.TryParse(lines[1].Trim(), out VersionNumber? profileVersion))
			{
				return $"Profile Guided Optimization (PGO) was requested for \"{target.Name} {target.Platform} {target.Configuration}\" but the profile toolchain record \"{compilerVersionFile}\" is malformed; regenerate the profile data.";
			}

			VersionNumber compilerVersion = target.WindowsPlatform.Compiler.IsIntel()
				? MicrosoftPlatformSDK.GetClangVersionForIntelCompiler(target.WindowsPlatform.Environment.CompilerPath)
				: target.WindowsPlatform.Environment.CompilerVersion;

			if (target.WindowsPlatform.Compiler.IsClang())
			{
				if (profileCompiler.IsClang() && profileVersion.Components[0] > compilerVersion.Components[0])
				{
					return $"PGO Profile major LLVM version ({profileCompiler} {profileVersion}) is newer than the PGO Optimize LLVM major version ({target.WindowsPlatform.Compiler} {compilerVersion}) for {target.Configuration}; new PGO Profile data must be generated.";
				}
			}
			else if (target.WindowsPlatform.Compiler.IsMSVC())
			{
				if (!profileCompiler.IsMSVC() || profileVersion != compilerVersion)
				{
					return $"PGO Profile was generated with {profileCompiler} {profileVersion} but the PGO Optimize toolchain is {target.WindowsPlatform.Compiler} {compilerVersion} for {target.Configuration}; new PGO Profile data must be generated.";
				}
			}

			return null;
		}

		/// <summary>
		/// Setup the configuration environment for building
		/// </summary>
		/// <param name="target"> The target being built</param>
		/// <param name="globalCompileEnvironment">The global compile environment</param>
		/// <param name="globalLinkEnvironment">The global link environment</param>
		public override void SetUpConfigurationEnvironment(ReadOnlyTargetRules target, CppCompileEnvironment globalCompileEnvironment, LinkEnvironment globalLinkEnvironment)
		{
			base.SetUpConfigurationEnvironment(target, globalCompileEnvironment, globalLinkEnvironment);

			// NOTE: Even when debug info is turned off, we currently force the linker to generate debug info
			//       anyway on Visual C++ platforms.  This will cause a PDB file to be generated with symbols
			//       for most of the classes and function/method names, so that crashes still yield somewhat
			//       useful call stacks, even though compiler-generate debug info may be disabled.  This gives
			//       us much of the build-time savings of fully-disabled debug info, without giving up call
			//       data completely.
			if (!target.WindowsPlatform.bNoLinkerDebugInfo)
			{
				globalLinkEnvironment.CreateDebugInfo = true;
			}
		}

		/// <summary>
		/// Whether this platform should create debug information or not
		/// </summary>
		/// <param name="target">The target being built</param>
		/// <returns>bool    true if debug info should be generated, false if not</returns>
		public override bool ShouldCreateDebugInfo(ReadOnlyTargetRules target)
		{
			switch (target.Configuration)
			{
				case UnrealTargetConfiguration.Development:
				case UnrealTargetConfiguration.Shipping:
				case UnrealTargetConfiguration.Test:
					return !target.bOmitPCDebugInfoInDevelopment;
				case UnrealTargetConfiguration.DebugGame:
				case UnrealTargetConfiguration.Debug:
				default:
					return true;
			}
		}

		/// <summary>
		/// Creates a toolchain instance for the given platform.
		/// </summary>
		/// <param name="target">The target being built</param>
		/// <returns>New toolchain instance.</returns>
		public override UEToolChain CreateToolChain(ReadOnlyTargetRules target)
		{
			VCToolChain toolchain = new(target, Logger);
			if (target.StaticAnalyzer == StaticAnalyzer.PVSStudio)
			{
				return new PVSToolChain(target, toolchain, Logger);
			}
			else if (target.bIWYU)
			{
				return new IWYUToolChain(target, toolchain, Logger);
			}
				
			return toolchain;
		}

		/// <summary>
		/// Allows the platform to return various build metadata that is not tracked by other means. If the returned string changes, the makefile will be invalidated.
		/// </summary>
		/// <param name="projectFile">The project file being built</param>
		/// <param name="metadata">String builder to contain build metadata</param>
		public override void GetExternalBuildMetadata(FileReference? projectFile, StringBuilder metadata)
		{
			base.GetExternalBuildMetadata(projectFile, metadata);

			if (projectFile != null)
			{
				metadata.AppendLine("ICON: {0}", GetApplicationIcon(projectFile));
			}
		}

		/// <summary>
		/// Deploys the given target
		/// </summary>
		/// <param name="receipt">Receipt for the target being deployed</param>
		public override void Deploy(TargetReceipt receipt)
		{
			if (MSGamingDeploy.IsAvailable(receipt.TargetType))
			{
				new MSGamingDeploy(Logger).PrepTargetForDeployment(receipt);
				return;
			}

			new UEDeployWindows(Logger).PrepTargetForDeployment(receipt);
		}

		/// <summary>
		/// Allows the platform header name to be overridden to differ from the platform name.
		/// </summary>
		protected virtual string? GetOverridePlatformHeaderName()
		{
			// Both Win32 and Win64 use Windows headers, so we enforce that here.
			return GetPlatformName();
		}

		/// <summary>
		/// SN-DBS tool templates for Windows
		/// </summary>
		private static readonly IReadOnlyDictionary<string, string> s_sndbsToolTemplates = new Dictionary<string, string>()
		{
			["cl.exe"] = @"
[tool]
family=msvc
vc_major_version=14
use_surrogate=true
force_synchronous_pdb_writes=true
error_report_mode=prompt

[group]
server={VC_TOOLCHAIN_DIR}\mspdbsrv.exe

[files]
main={VC_TOOLCHAIN_DIR}\cl.exe
file01={VC_TOOLCHAIN_DIR}\c1.dll
file02={VC_TOOLCHAIN_DIR}\c1xx.dll
file03={VC_TOOLCHAIN_DIR}\c2.dll
file04={VC_TOOLCHAIN_DIR}\mspdb140.dll
file05={VC_TOOLCHAIN_DIR}\mspdbcore.dll
file06={VC_TOOLCHAIN_DIR}\mspdbsrv.exe
file07={VC_TOOLCHAIN_DIR}\mspft140.dll
file08={VC_TOOLCHAIN_DIR}\vcmeta.dll
file09={VC_TOOLCHAIN_DIR}\*\clui.dll
file10={VC_TOOLCHAIN_DIR}\*\mspft140ui.dll
file11={VC_TOOLCHAIN_DIR}\localespc.dll
file12={VC_TOOLCHAIN_DIR}\cppcorecheck.dll
file13={VC_TOOLCHAIN_DIR}\experimentalcppcorecheck.dll
file14={VC_TOOLCHAIN_DIR}\espxengine.dll

[output-file-patterns]
outputfile01=\s*""([^ "",]+\.cpp\.txt\.json)\""

[output-file-rules]
rule01=*\sqmcpp*.log|discard=true
rule02=*\vctoolstelemetry*.dat|discard=true
rule03=*\Microsoft\Windows\Temporary Internet Files\*|discard=true
rule04=*\Microsoft\Windows\INetCache\*|discard=true

[input-file-rules]
rule01=*\sqmcpp*.log|ignore_transient_errors=true;ignore_unexpected_input=true
rule02=*\vctoolstelemetry*.dat|ignore_transient_errors=true;ignore_unexpected_input=true
rule03=*\Microsoft\Windows\Temporary Internet Files\*|ignore_transient_errors=true;ignore_unexpected_input=true
rule04=*\Microsoft\Windows\INetCache\*|ignore_transient_errors=true;ignore_unexpected_input=true

[system-file-filters]
filter01=msvcr*.dll
filter02=msvcp*.dll
filter03=vcruntime140*.dll
filter04=appcrt140*.dll
filter05=desktopcrt140*.dll
filter06=concrt140*.dll",
			["mspdbsrv.exe"] = @"
[tool]
use_cache=no

[files]
main={VC_TOOLCHAIN_DIR}\mspdbsrv.exe

[openmp]
omp=true
omp_min_threads=1",
		};
	}

	class UEDeployWindows : UEBuildDeploy
	{
		public UEDeployWindows(ILogger inLogger)
			: base(inLogger)
		{
		}

		public override bool PrepTargetForDeployment(TargetReceipt receipt)
		{
			return base.PrepTargetForDeployment(receipt);
		}
	}

	class WindowsPlatformFactory : UEBuildPlatformFactory
	{
		public override UnrealTargetPlatform TargetPlatform => UnrealTargetPlatform.Win64;

		/// <summary>
		/// Register the platform with the UEBuildPlatform class
		/// </summary>
		public override void RegisterBuildPlatforms(ILogger logger)
		{
			MicrosoftPlatformSDK sdk = new(logger);

			// Register this build platform for Win64 (no more Win32)
			UEBuildPlatform.RegisterBuildPlatform(new WindowsPlatform(UnrealTargetPlatform.Win64, sdk, logger), logger);
			UEBuildPlatform.RegisterPlatformWithGroup(UnrealTargetPlatform.Win64, UnrealPlatformGroup.Windows);
			UEBuildPlatform.RegisterPlatformWithGroup(UnrealTargetPlatform.Win64, UnrealPlatformGroup.Microsoft);
			UEBuildPlatform.RegisterPlatformWithGroup(UnrealTargetPlatform.Win64, UnrealPlatformGroup.Desktop);
		}
	}
}
