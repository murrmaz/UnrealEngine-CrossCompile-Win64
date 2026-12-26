// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.Collections.Concurrent;
using System.Runtime.InteropServices;
using System.Runtime.Versioning;
using EpicGames.Core;
using Microsoft.Extensions.Logging;
using UnrealBuildBase;

namespace UnrealBuildTool
{
	/// <summary>
	/// Stores information about a Visual C++ installation and compile environment
	/// </summary>
	partial class VCEnvironment
	{
		/// <summary>
		/// The compiler version
		/// </summary>
		public readonly WindowsCompiler Compiler;

		/// <summary>
		/// The compiler directory
		/// </summary>
		public readonly DirectoryReference CompilerDir;

		/// <summary>
		/// The compiler version
		/// </summary>
		public readonly VersionNumber CompilerVersion;

		/// <summary>
		/// EpicClang build id that distinguishes builds sharing the same CompilerVersion, or null for other compilers.
		/// </summary>
		public readonly string? CompilerBuildId;

		/// <summary>
		/// The compiler version string used to key build caches.
		/// </summary>
		public string CompilerVersionString => CompilerBuildId != null ? $"{CompilerVersion} {CompilerBuildId}" : CompilerVersion.ToString();

		/// <summary>
		/// The compiler Architecture
		/// </summary>
		public readonly UnrealArch Architecture;

		/// <summary>
		/// The underlying toolchain to use. Using Clang/ICL will piggy-back on a Visual Studio toolchain for the CRT, linker, etc...
		/// </summary>
		public readonly WindowsCompiler ToolChain;

		/// <summary>
		/// Root directory containing the toolchain
		/// </summary>
		public readonly DirectoryReference ToolChainDir;

		/// <summary>
		/// The toolchain version number
		/// </summary>
		public readonly VersionNumber ToolChainVersion;

		/// <summary>
		/// Root directory containing the Windows Sdk
		/// </summary>
		public readonly DirectoryReference WindowsSdkDir;

		/// <summary>
		/// Version number of the Windows Sdk
		/// </summary>
		public readonly VersionNumber WindowsSdkVersion;

		/// <summary>
		/// Use the CPP/WinRT language projection
		/// </summary>
		public readonly bool UseCPPWinRT;

		/// <summary>
		/// Allow use of Rad linker
		/// </summary>
		public readonly bool AllowRadLinker;

		/// <summary>
		/// Allow use of Rad object files
		/// </summary>
		public readonly bool AllowRadObj;

		/// <summary>
		/// The path to the compiler for compiling code
		/// </summary>
		public readonly FileReference CompilerPath;

		/// <summary>
		/// The path to the linker for linking executables
		/// </summary>
		public readonly FileReference LinkerPath;

		/// <summary>
		/// The path to the linker for linking libraries
		/// </summary>
		public readonly FileReference LibraryManagerPath;

		/// <summary>
		/// Path to the resource compiler from the Windows SDK
		/// </summary>
		public readonly FileReference ResourceCompilerPath;

		/// <summary>
		/// Path to the resource to object converter from the toolchain
		/// </summary>
		public readonly FileReference ResourceToObjectConverterPath;

		/// <summary>
		/// The path to the toolchain compiler for compiling code
		/// </summary>
		public readonly FileReference ToolchainCompilerPath;

		/// <summary>
		/// Optional directory containing redistributable items (DLLs etc)
		/// </summary>
		public readonly DirectoryReference? RedistDir = null;

		/// <summary>
		/// The default system include paths
		/// </summary>
		public readonly List<DirectoryReference> IncludePaths = [];

		/// <summary>
		/// The default system library paths
		/// </summary>
		public readonly List<DirectoryReference> LibraryPaths = [];

		/// <summary>
		/// Overlay which makes looking up Windows SDK and Visual C++ files ignore case, or null if the host file system already does.
		/// Code written for Windows, including the SDK headers themselves, doesn't consistently match the case of the file names.
		/// </summary>
		public readonly FileReference? CaseInsensitiveOverlayFile = null;

		/// <summary>
		/// Constructor
		/// </summary>
		/// <param name="parameters">Main constructor parameters</param>
		/// <param name="logger">Logger for output</param>
		public VCEnvironment(VCEnvironmentParameters parameters, ILogger logger)
		{
			Compiler = parameters.Compiler;
			CompilerDir = parameters.CompilerDir;
			CompilerVersion = parameters.CompilerVersion;
			CompilerBuildId = parameters.CompilerBuildId;
			Architecture = parameters.Architecture;
			ToolChain = parameters.ToolChain;
			ToolChainDir = parameters.ToolChainDir;
			ToolChainVersion = parameters.ToolChainVersion;
			WindowsSdkDir = parameters.WindowsSdkDir;
			WindowsSdkVersion = parameters.WindowsSdkVersion;
			RedistDir = parameters.RedistDir;
			UseCPPWinRT = parameters.UseCPPWinRT;
			AllowRadLinker = parameters.AllowRadLinker;
			AllowRadObj = parameters.AllowRadObj;

			// Get the compiler and linker paths from the Toolchain directory
			CompilerPath = GetCompilerToolPath(Compiler, Architecture, CompilerDir);
			LinkerPath = GetLinkerToolPath(Compiler, Architecture, CompilerDir, ToolChainDir);
			LibraryManagerPath = GetLibraryLinkerToolPath(Compiler, Architecture, ToolChainDir, AllowRadObj);
			if (MicrosoftPlatformSDK.IsCrossCompiling)
			{
				// There are no MSVC or Windows SDK tools on this host. lld-link converts resources to objects itself.
				ToolchainCompilerPath = CompilerPath;
				ResourceToObjectConverterPath = LinkerPath;
				ResourceCompilerPath = GetLLVMResourceCompilerToolPath(CompilerPath.Directory);
			}
			else
			{
				ToolchainCompilerPath = GetCompilerToolPath(ToolChain, Architecture, ToolChainDir);
				ResourceToObjectConverterPath = GetResourceToObjectConverterToolPath(Architecture, ToolChainDir);

				// Get the resource compiler path from the Windows SDK
				ResourceCompilerPath = GetResourceCompilerToolPath(WindowsSdkDir, WindowsSdkVersion);

				// Register any executables for cross-architecture support with UBA
				RegisterCrossArchitectureToolPaths(WindowsSdkDir, WindowsSdkVersion);
			}

			// Get all the system include paths
			SetupEnvironment(logger);

			if (MicrosoftPlatformSDK.IsCrossCompiling)
			{
				CaseInsensitiveOverlayFile = GetCaseInsensitiveOverlayFile([.. IncludePaths, .. LibraryPaths]);
			}
		}

		/// <summary>
		/// Updates environment variables needed for running with this toolchain
		/// </summary>
		public void SetEnvironmentVariables()
		{
			// Add the compiler path and directory as environment variables for the process so they may be used elsewhere.
			Environment.SetEnvironmentVariable("VC_COMPILER_PATH", CompilerPath.FullName, EnvironmentVariableTarget.Process);
			Environment.SetEnvironmentVariable("VC_COMPILER_DIR", CompilerPath.Directory.FullName, EnvironmentVariableTarget.Process);
			Environment.SetEnvironmentVariable("VC_TOOLCHAIN_DIR", ToolchainCompilerPath.Directory.FullName, EnvironmentVariableTarget.Process);

			if (MicrosoftPlatformSDK.IsCrossCompiling)
			{
				return;
			}

			DirectoryReference.AddDirectoryToPath(GetVCToolPath(ToolChainDir, Architecture));
			if (Architecture == UnrealArch.Arm64)
			{
				// Add both toolchain paths to the PATH environment variable. There are some support DLLs which are only added to one of the paths, but which the toolchain in the other directory
				// needs to run (eg. mspdbcore.dll).
				DirectoryReference.AddDirectoryToPath(GetVCToolPath(ToolChainDir, UnrealArch.X64));
			}

			// Add the Windows SDK directory to the path too, for mt.exe.
			if (WindowsSdkVersion >= new VersionNumber(10))
			{
				string buildHostArch = RuntimeInformation.ProcessArchitecture == System.Runtime.InteropServices.Architecture.Arm64 ? "arm64" : "x64";
				DirectoryReference.AddDirectoryToPath(DirectoryReference.Combine(WindowsSdkDir, "bin", WindowsSdkVersion.ToString(), buildHostArch));

			}
		}

		/// <summary>
		/// Gets the path to the VC tool binaries.
		/// </summary>
		/// <param name="vcToolChainDir">Base directory for the VC toolchain</param>
		/// <param name="architecture">Target Architecture</param>
		/// <returns>Directory containing the 64-bit toolchain binaries</returns>
		public static DirectoryReference GetVCToolPath(DirectoryReference vcToolChainDir, UnrealArch architecture)
		{
			FileReference compilerPath = FileReference.Combine(vcToolChainDir, "bin", MicrosoftPlatformSDK.MSVCHostDirectoryName, architecture.WindowsToolChain, "cl.exe");
			FileItem fileItem = FileItem.GetItemByFileReference(compilerPath); // FileItem is cached
			if (fileItem.Exists)
			{
				return compilerPath.Directory;
			}

			throw new BuildException("No required {0} compiler toolchain found in {1}", architecture, vcToolChainDir);
		}

		/// <summary>
		/// Gets the path to the Clang tool binaries.
		/// </summary>
		/// <param name="compiler">The Clang compiler whose deployment layout determines where the binaries live</param>
		/// <param name="clangToolChainDir">Base directory for the Clang toolchain</param>
		/// <returns>Directory containing the 64-bit toolchain binaries</returns>
		public static DirectoryReference GetClangToolPath(WindowsCompiler compiler, DirectoryReference clangToolChainDir)
		{
			if (compiler == WindowsCompiler.EpicClang)
			{
				// EpicClang lays its host binaries out under <version>/bin/<hostArch>.
				// Prefer the running host's architecture, falling back to x64 (which
				// every Windows host can execute) when the arm64 binaries are absent.
				if (!MicrosoftPlatformSDK.MSVCHostUnrealArch.bIsX64 && DirectoryReference.Exists(DirectoryReference.Combine(clangToolChainDir, "bin", "arm64")))
				{
					return DirectoryReference.Combine(clangToolChainDir, "bin", "arm64");
				}
				return DirectoryReference.Combine(clangToolChainDir, "bin", "x64");
			}

			// If on an arm64 host, use arm64 binaries if available, otherwise use x64
			if (!MicrosoftPlatformSDK.MSVCHostUnrealArch.bIsX64 && DirectoryReference.Exists(DirectoryReference.Combine(clangToolChainDir, "bin-woa64")))
			{
				return DirectoryReference.Combine(clangToolChainDir, "bin-woa64");
			}
			return DirectoryReference.Combine(clangToolChainDir, "bin");
		}

		/// <summary>
		/// Gets the path to the compiler.
		/// </summary>
		static FileReference GetCompilerToolPath(WindowsCompiler compiler, UnrealArch architecture, DirectoryReference compilerDir)
		{
			if (compiler == WindowsCompiler.Clang)
			{
				return FileReference.Combine(GetClangToolPath(compiler, compilerDir), GetClangCompilerFileName(compiler));
			}
			else if (compiler == WindowsCompiler.EpicClang)
			{
				return FileReference.Combine(GetClangToolPath(compiler, compilerDir), GetClangCompilerFileName(compiler));
			}
			else if (compiler == WindowsCompiler.ClangCustom)
			{
				return FileReference.Combine(compilerDir, "bin", GetClangCompilerFileName(compiler));
			}
			else if (compiler == WindowsCompiler.Intel)
			{
				return FileReference.Combine(compilerDir, "bin", "icx.exe");
			}
			return FileReference.Combine(GetVCToolPath(compilerDir, architecture), "cl.exe");
		}

		/// <summary>
		/// Gets the path to the linker.
		/// </summary>
		FileReference GetLinkerToolPath(WindowsCompiler compiler, UnrealArch architecture, DirectoryReference compilerDir, DirectoryReference toochainDir)
		{
			if (AllowRadLinker)
			{
				return FileReference.Combine(Unreal.EngineDirectory, "Extras", "rad", "Binaries", "Win64", "radlink.exe");
			}
			else if (compiler == WindowsCompiler.Clang || compiler == WindowsCompiler.EpicClang || compiler == WindowsCompiler.ClangCustom)
			{
				return FileReference.Combine(GetClangToolPath(compiler, compilerDir), $"lld-link{BuildHostPlatform.Current.BinarySuffix}");
			}
			else if (compiler == WindowsCompiler.Intel)
			{
				return FileReference.Combine(compilerDir, "bin", "compiler", "lld-link.exe");
			}
			return FileReference.Combine(GetVCToolPath(toochainDir, architecture), "link.exe");
		}

		/// <summary>
		/// Gets the path to the library linker.
		/// </summary>
		static FileReference GetLibraryLinkerToolPath(WindowsCompiler compiler, UnrealArch architecture, DirectoryReference toochainDir, bool allowRadObj)
		{
			if (MicrosoftPlatformSDK.IsCrossCompiling)
			{
				return GetCrossCompileLibraryLinkerToolPath();
			}
			if (compiler.IsClang() || allowRadObj)
			{
				// Since obj files could be LLVM IR Stream or RAD object format, we can't use link.exe. UbaObjTool supports all formats and produces identical lib files as link.exe when running non-ltcg.
#pragma warning disable CA1308 // Normalize strings to uppercase - the directory names are lowercased in VCS
				DirectoryReference dir = DirectoryReference.Combine(Unreal.EngineDirectory, "Binaries", "Win64", "UnrealBuildAccelerator", RuntimeInformation.ProcessArchitecture.ToString().ToLowerInvariant());
#pragma warning restore CA1308
				return FileReference.Combine(dir, "UbaObjTool.exe");
			}
			return FileReference.Combine(GetVCToolPath(toochainDir, architecture), "link.exe"); // We add /LIB to cmd line so we can use link.exe directly instead of going via lib.exe
		}

		/// <summary>
		/// Gets the path to the resource to object converter.
		/// </summary>
		private static FileReference GetResourceToObjectConverterToolPath(UnrealArch architecture, DirectoryReference toochainDir)
		{
			return FileReference.Combine(GetVCToolPath(toochainDir, architecture), "cvtres.exe");
		}

		/// <summary>
		/// Gets the file name of the Clang driver that accepts cl.exe arguments on this host.
		/// </summary>
		/// <param name="compiler">The Clang compiler</param>
		/// <returns>File name of the compiler, without a directory</returns>
		public static string GetClangCompilerFileName(WindowsCompiler compiler)
		{
			if (compiler == WindowsCompiler.EpicClang)
			{
				// EpicClang is only deployed with the GNU driver name on Linux, so VCCompileAction selects the cl.exe driver with an argument
				return MicrosoftPlatformSDK.IsCrossCompiling ? "EpicClang++" : "EpicClang-cl.exe";
			}
			return $"clang-cl{BuildHostPlatform.Current.BinarySuffix}";
		}

		/// <summary>
		/// Gets the path to the resource compiler.
		/// </summary>
		private static FileReference GetResourceCompilerToolPath(DirectoryReference windowsSdkDir, VersionNumber windowsSdkVersion)
		{
			string buildHostArch = RuntimeInformation.ProcessArchitecture == System.Runtime.InteropServices.Architecture.Arm64 ? "arm64" : "x64";
			FileReference resourceCompilerPath = FileReference.Combine(windowsSdkDir, "bin", windowsSdkVersion.ToString(), buildHostArch, "rc.exe");
			FileItem fileItem = FileItem.GetItemByFileReference(resourceCompilerPath);
			if (fileItem.Exists)
			{
				return resourceCompilerPath;
			}

			throw new BuildException("Unable to find path to the Windows resource compiler under {0} (version {1})", windowsSdkDir, windowsSdkVersion);
		}

		/// <summary>
		/// Registration of each Windows SDK bin directory's tool paths with UBA. The Lazy makes concurrent callers wait until registration has finished.
		/// </summary>
		static readonly ConcurrentDictionary<DirectoryReference, Lazy<bool>> s_registeredSdkBinDirs = new();

		/// <summary>
		/// Registers all SDK binaries with UBA for cross-architecture support. Runs once per SDK bin directory, since a VCEnvironment is created for every target.
		/// </summary>
		/// <param name="windowsSdkDir">Windows SDK root directory</param>
		/// <param name="windowsSdkVersion">Windows SDK version</param>
		static void RegisterCrossArchitectureToolPaths(DirectoryReference windowsSdkDir, VersionNumber windowsSdkVersion)
		{
			DirectoryReference sdkBinDir = DirectoryReference.Combine(windowsSdkDir, "bin", windowsSdkVersion.ToString());
			_ = s_registeredSdkBinDirs.GetOrAdd(sdkBinDir, dir => new Lazy<bool>(() => RegisterCrossArchitectureToolPathsForSdkBinDir(dir))).Value;
		}

		/// <summary>
		/// Registers the tool paths under a Windows SDK bin directory, and the UBA binaries, with UBA for cross-architecture support
		/// </summary>
		/// <param name="sdkBinDir">Windows SDK bin directory for one SDK version</param>
		/// <returns>Always true; the value only marks the registration as done</returns>
		static bool RegisterCrossArchitectureToolPathsForSdkBinDir(DirectoryReference sdkBinDir)
		{
			IEnumerable<DirectoryReference> toolPaths = [
				 sdkBinDir,
				 DirectoryReference.Combine(Unreal.EngineDirectory, "Binaries", "Win64", "UnrealBuildAccelerator")
			];

			bool hostIsX64 = MicrosoftPlatformSDK.MSVCHostUnrealArch.bIsX64;
			System.Runtime.InteropServices.Architecture crossArch = hostIsX64
				? System.Runtime.InteropServices.Architecture.Arm64
				: System.Runtime.InteropServices.Architecture.X64;

			foreach (DirectoryReference toolPath in toolPaths)
			{
				DirectoryReference hostBinDir = DirectoryReference.Combine(toolPath, hostIsX64 ? "x64" : "arm64");
				DirectoryReference crossBinDir = DirectoryReference.Combine(toolPath, !hostIsX64 ? "x64" : "arm64");
				if (DirectoryReference.Exists(hostBinDir) && DirectoryReference.Exists(crossBinDir))
				{
					EpicGames.UBA.Utils.RegisterCrossArchitecturePath(hostBinDir, crossBinDir, OSPlatform.Windows, crossArch);
					Log.Logger.LogDebug("[UBA] Cross-architecture tool path: {Path} -> {CrossPath} (Windows {Arch})", hostBinDir, crossBinDir, crossArch);
				}
			}
			return true;
		}

		/// <summary>
		/// The Clang version reported by the selected compiler (special-cased for Intel).
		/// </summary>
		public VersionNumber ClangVersion => Compiler.IsIntel() ? MicrosoftPlatformSDK.GetClangVersionForIntelCompiler(CompilerPath) : CompilerVersion;

		/// <summary>
		/// The Clang resource directory (containing include/ and lib/&lt;os&gt;), passed to
		/// -resource-dir. EpicClang flattens this to the toolchain version directory
		/// (Engine/Binaries/&lt;Host&gt;/EpicClang/&lt;ver&gt;); upstream Clang and Intel keep the
		/// standard lib/clang/&lt;major&gt; layout.
		/// </summary>
		public DirectoryReference ClangResourceDir => Compiler == WindowsCompiler.EpicClang
			? CompilerDir
			: DirectoryReference.Combine(CompilerDir, "lib", "clang", ClangVersion.GetComponent(0).ToString());

		/// <summary>
		/// The directory holding the Clang Windows-target compiler-rt runtimes for
		/// the current target architecture. EpicClang separates its runtimes only by
		/// architecture (lib/x64, lib/arm64) since the target OS is implied by the
		/// deploy root; upstream Clang/Intel keep clang's per-OS lib/windows layout.
		/// When cross compiling, they are in the Win64 deployment of the same EpicClang version.
		/// </summary>
		public DirectoryReference ClangWindowsRuntimeDir => Compiler == WindowsCompiler.EpicClang
			? DirectoryReference.Combine(MicrosoftPlatformSDK.IsCrossCompiling ? DirectoryReference.Combine(Unreal.EngineDirectory, "Binaries", "Win64", "EpicClang", CompilerDir.GetDirectoryName()) : ClangResourceDir, "lib", Architecture.bIsX64 ? "x64" : "arm64")
			: DirectoryReference.Combine(ClangResourceDir, "lib", "windows");

		/// <summary>
		/// Return the standard Clang C++ library path.
		/// </summary>
		private DirectoryReference GetClangLibsDir() => ClangWindowsRuntimeDir;

#pragma warning disable CA2214 // Do not call overridable methods in constructors - happens to be safe as of 2025-10-24, impractical to restructure code to avoid
		/// <summary>
		/// Return the standard Visual C++ library path.
		/// </summary>
		protected virtual DirectoryReference GetToolChainLibsDir() => DirectoryReference.Combine(ToolChainDir, "lib", Architecture.WindowsSystemLibDir);
#pragma warning restore CA2214

		/// <summary>
		/// Sets up the standard compile environment for the toolchain
		/// </summary>
		private void SetupEnvironment(ILogger logger)
		{
			string archFolder = Architecture.WindowsSystemLibDir;

			// Add the standard Visual C++ include paths
			IncludePaths.Add(CombineIgnoringCase(ToolChainDir, "INCLUDE"));

			if (Compiler.IsClang())
			{
				// Add the standard Clang C++ library path before the Visual C++ path. This includes compiler libraries required for PGO, ASAN, etc.
				LibraryPaths.Add(GetClangLibsDir());
			}

			// Add the standard Visual C++ library path
			LibraryPaths.Add(GetToolChainLibsDir());

			// If we're on >= Visual Studio 2015 and using pre-Windows 10 SDK, we need to find a Windows 10 SDK and add the UCRT include paths
			if (ToolChain.IsMSVC() && WindowsSdkVersion < new VersionNumber(10))
			{
				KeyValuePair<VersionNumber, DirectoryReference> pair = MicrosoftPlatformSDK.FindUniversalCrtDirs(logger).OrderByDescending(x => x.Key).FirstOrDefault();
				if (pair.Key == null || pair.Key < new VersionNumber(10))
				{
					throw new BuildException("{0} requires the Universal CRT to be installed.", WindowsPlatform.GetCompilerName(ToolChain));
				}

				DirectoryReference includeRootDir = DirectoryReference.Combine(pair.Value, "include", pair.Key.ToString());
				IncludePaths.Add(DirectoryReference.Combine(includeRootDir, "ucrt"));

				DirectoryReference libraryRootDir = DirectoryReference.Combine(pair.Value, "lib", pair.Key.ToString());
				LibraryPaths.Add(DirectoryReference.Combine(libraryRootDir, "ucrt", archFolder));
			}

			// Add the Windows SDK paths
			if (WindowsSdkVersion >= new VersionNumber(10))
			{
				DirectoryReference includeRootDir = CombineIgnoringCase(WindowsSdkDir, "include", WindowsSdkVersion.ToString());
				IncludePaths.Add(DirectoryReference.Combine(includeRootDir, "ucrt"));
				IncludePaths.Add(DirectoryReference.Combine(includeRootDir, "shared"));
				IncludePaths.Add(DirectoryReference.Combine(includeRootDir, "um"));
				IncludePaths.Add(DirectoryReference.Combine(includeRootDir, "winrt"));
				if (UseCPPWinRT)
				{
					IncludePaths.Add(DirectoryReference.Combine(includeRootDir, "cppwinrt"));
				}

				DirectoryReference libraryRootDir = CombineIgnoringCase(WindowsSdkDir, "lib", WindowsSdkVersion.ToString());
				LibraryPaths.Add(DirectoryReference.Combine(libraryRootDir, "ucrt", archFolder));
				LibraryPaths.Add(DirectoryReference.Combine(libraryRootDir, "um", archFolder));
			}
			else
			{
				DirectoryReference includeRootDir = DirectoryReference.Combine(WindowsSdkDir, "include");
				IncludePaths.Add(DirectoryReference.Combine(includeRootDir, "shared"));
				IncludePaths.Add(DirectoryReference.Combine(includeRootDir, "um"));
				IncludePaths.Add(DirectoryReference.Combine(includeRootDir, "winrt"));

				DirectoryReference libraryRootDir = DirectoryReference.Combine(WindowsSdkDir, "lib", "winv6.3");
				LibraryPaths.Add(DirectoryReference.Combine(libraryRootDir, "um", archFolder));
			}

			// Add path to Intel math libraries when using Intel oneAPI
			if (Compiler == WindowsCompiler.Intel)
			{
				VersionNumber clangVersion = MicrosoftPlatformSDK.GetClangVersionForIntelCompiler(CompilerPath);
				IncludePaths.Add(DirectoryReference.Combine(CompilerDir, "compiler", "include"));
				IncludePaths.Add(DirectoryReference.Combine(CompilerDir, "lib", "clang", clangVersion.GetComponent(0).ToString(), "include"));
				LibraryPaths.Add(DirectoryReference.Combine(CompilerDir, "lib"));
			}
		}

		/// <summary>
		/// Creates an environment with the given settings
		/// </summary>
		/// <param name="compiler">The compiler version to use</param>
		/// <param name="toolChain">The toolchain version to use, when a non-msvc compiler is used</param>
		/// <param name="platform">The platform to target</param>
		/// <param name="architecture">The Architecture to target</param>
		/// <param name="compilerVersion">The specific compiler version to use</param>
		/// <param name="toolchainVersion">The specific toolchain version to use (if the compiler isn't msvc)</param>
		/// <param name="windowsSdkVersion">Version of the Windows SDK to use</param>
		/// <param name="suppliedSdkDirectoryForVersion">If specified, this is the SDK directory to use, otherwise, attempt to look up via registry. If specified, the WindowsSdkVersion is used directly</param>
		/// <param name="useCPPWinRT">Include the CPP/WinRT language projection</param>
		/// <param name="allowRadLinker">Allow use of Rad linker</param>
		/// <param name="allowRadObj">Allow use of Rad object files</param>
		/// <param name="logger">Logger for output</param>
		/// <returns>New environment object with paths for the given settings</returns>
		public static VCEnvironment Create(WindowsCompiler compiler, WindowsCompiler toolChain, UnrealTargetPlatform platform, UnrealArch architecture, string? compilerVersion, string? toolchainVersion, string? windowsSdkVersion, string? suppliedSdkDirectoryForVersion, bool useCPPWinRT, bool allowRadLinker, bool allowRadObj, ILogger logger)
		{
			return Create(new VCEnvironmentParameters(compiler, toolChain, platform, architecture, compilerVersion, toolchainVersion, windowsSdkVersion, suppliedSdkDirectoryForVersion, useCPPWinRT, allowRadLinker, allowRadObj, logger), logger);
		}

		/// <summary>
		/// Creates an environment with the given parameters
		/// </summary>
		public static VCEnvironment Create(VCEnvironmentParameters parameters, ILogger logger)
		{
			return new VCEnvironment(parameters, logger);
		}
	}

	/// <summary>
	/// Parameter structure for constructing VCEnvironment
	/// </summary>
	struct VCEnvironmentParameters
	{
		/// <summary>The platform to find the compiler for</summary>
		public UnrealTargetPlatform Platform;

		/// <summary>The compiler to use</summary>
		public WindowsCompiler Compiler;

		/// <summary>The compiler directory</summary>
		public DirectoryReference CompilerDir;

		/// <summary>The compiler version number</summary>
		public VersionNumber CompilerVersion;

		/// <summary>EpicClang build id read from the build version file, or null for other compilers</summary>
		public string? CompilerBuildId;

		/// <summary>The compiler Architecture</summary>
		public UnrealArch Architecture;

		/// <summary>The base toolchain version</summary>
		public WindowsCompiler ToolChain;

		/// <summary>Directory containing the toolchain</summary>
		public DirectoryReference ToolChainDir;

		/// <summary>Version of the toolchain</summary>
		public VersionNumber ToolChainVersion;

		/// <summary>Root directory containing the Windows Sdk</summary>
		public DirectoryReference WindowsSdkDir;

		/// <summary>Version of the Windows Sdk</summary>
		public VersionNumber WindowsSdkVersion;

		/// <summary>Optional directory for redistributable items (DLLs etc)</summary>
		public DirectoryReference? RedistDir;

		/// <summary>Include the CPP/WinRT language projection</summary>
		public bool UseCPPWinRT;

		/// <summary>Allow use of Rad linker</summary>
		public bool AllowRadLinker;

		/// <summary>Allow use of Rad object files</summary>
		public bool AllowRadObj;

		/// <summary>
		/// Creates VC environment construction parameters with the given settings
		/// </summary>
		/// <param name="compiler">The compiler version to use</param>
		/// <param name="toolChain">The toolchain version to use, when a non-msvc compiler is used</param>
		/// <param name="platform">The platform to target</param>
		/// <param name="architecture">The Architecture to target</param>
		/// <param name="compilerVersion">The specific compiler version to use</param>
		/// <param name="toolchainVersion">The specific toolchain version to use (if the compiler isn't msvc)</param>
		/// <param name="windowsSdkVersion">Version of the Windows SDK to use</param>
		/// <param name="suppliedSdkDirectoryForVersion">If specified, this is the SDK directory to use, otherwise, attempt to look up via registry. If specified, the WindowsSdkVersion is used directly</param>
		/// <param name="useCPPWinRT">Include the CPP/WinRT language projection</param>
		/// <param name="allowRadLinker">Allow use of Rad linker</param>
		/// <param name="allowRadObj">Allow use of Rad object files</param>
		/// <param name="logger">Logger for output</param>
		/// <returns>Creation parameters for VC environment</returns>
		public VCEnvironmentParameters(WindowsCompiler compiler, WindowsCompiler toolChain, UnrealTargetPlatform platform, UnrealArch architecture, string? compilerVersion, string? toolchainVersion, string? windowsSdkVersion, string? suppliedSdkDirectoryForVersion, bool useCPPWinRT, bool allowRadLinker, bool allowRadObj, ILogger logger)
		{
			// Get the compiler version info
			if (!WindowsPlatform.TryGetToolChainDir(compiler, compilerVersion, architecture, logger, out VersionNumber? selectedCompilerVersion, out DirectoryReference? selectedCompilerDir, out DirectoryReference? selectedRedistDir))
			{
				throw new BuildException("{0}{1} {2} must be installed in order to build this target.", WindowsPlatform.GetCompilerName(compiler), String.IsNullOrEmpty(compilerVersion) ? "" : String.Format(" ({0})", compilerVersion), architecture.ToString());
			}

			// Get the toolchain info
			VersionNumber? selectedToolChainVersion;
			DirectoryReference? selectedToolChainDir;
			if (compiler.IsClang())
			{
				if (toolChain.IsClang() || toolChain == WindowsCompiler.Default)
				{
					throw new BuildException("{0} is not a valid ToolChain for Compiler {1}", WindowsPlatform.GetCompilerName(toolChain), WindowsPlatform.GetCompilerName(compiler));
				}

				if (!WindowsPlatform.TryGetToolChainDir(toolChain, toolchainVersion, architecture, logger, out selectedToolChainVersion, out selectedToolChainDir, out selectedRedistDir))
				{
					if (MicrosoftPlatformSDK.IsCrossCompiling)
					{
						throw new BuildException("No usable MSVC headers and libraries were found for {0}.{1}{2}", architecture, Environment.NewLine, MicrosoftPlatformSDK.GetCrossCompileSdkHelp(architecture));
					}
					VersionNumber? minimumMsvcVersion = UEBuildPlatform.GetSDK(UnrealTargetPlatform.Win64)?.GetVersionNumberFromConfig("MinimumVisualCppVersion");
					string minimumVersionClause = minimumMsvcVersion != null ? $" (MSVC {minimumMsvcVersion} or later)" : String.Empty;
					throw new BuildLogEventException("{Compiler} needs the MSVC headers and libraries. Install the \"{Component}\" component{MinimumVersion} with the Visual Studio Installer.", WindowsPlatform.GetCompilerName(compiler), WindowsPlatform.GetMsvcComponentName(architecture), minimumVersionClause);
				}

				VersionNumber? preferredSelectedToolChainVersion = selectedToolChainVersion;
				DirectoryReference? preferredSelectedToolChainDir = selectedToolChainDir;
				DirectoryReference? preferredSelectedRedistDir = selectedRedistDir;

				try
				{
					// If the preferred MSVC toolchain is not supported for the Clang compiler version, search for an older version that is supported
					VersionNumber selectedClangVersion = !compiler.IsIntel() ? selectedCompilerVersion : MicrosoftPlatformSDK.GetClangVersionForIntelCompiler(FileReference.Combine(selectedCompilerDir, "bin", "icx.exe"));
					while (MicrosoftPlatformSDK.GetMinimumClangVersionForVcVersion(selectedToolChainVersion) > selectedClangVersion)
					{
						if (!WindowsPlatform.TryGetToolChainDir(toolChain, $"<{selectedToolChainVersion.GetComponent(0)}.{selectedToolChainVersion.GetComponent(1)}", architecture, logger, out selectedToolChainVersion, out selectedToolChainDir, out selectedRedistDir))
						{
							throw new BuildException("{0} compiler or newer that supports Clang {1} must be installed in order to build this target.", WindowsPlatform.GetCompilerName(WindowsCompiler.VisualStudio2022));
						}
					}
				}
				catch (BuildException)
				{
					// In the event a valid toolchain is not found that is supported with the requested clang version, use the original preferred choice and the error will be handed later
					selectedToolChainVersion = preferredSelectedToolChainVersion;
					selectedToolChainDir = preferredSelectedToolChainDir;
					selectedRedistDir = preferredSelectedRedistDir;
				}
			}
			else
			{
				toolChain = compiler;
				selectedToolChainVersion = selectedCompilerVersion;
				selectedToolChainDir = selectedCompilerDir;
			}

			// Get the actual Windows SDK directory
			VersionNumber? selectedWindowsSdkVersion;
			DirectoryReference? selectedWindowsSdkDir;
			if (suppliedSdkDirectoryForVersion != null)
			{
				selectedWindowsSdkDir = new DirectoryReference(suppliedSdkDirectoryForVersion);
				selectedWindowsSdkVersion = VersionNumber.Parse(windowsSdkVersion!);

				if (!DirectoryReference.Exists(selectedWindowsSdkDir))
				{
					throw new BuildException("Windows SDK{0} must be installed at {1}.", String.IsNullOrEmpty(windowsSdkVersion) ? "" : String.Format(" ({0})", windowsSdkVersion), suppliedSdkDirectoryForVersion);
				}
			}
			else
			{
				if (!WindowsPlatform.TryGetWindowsSdkDir(windowsSdkVersion, logger, out selectedWindowsSdkVersion, out selectedWindowsSdkDir))
				{
					MicrosoftPlatformSDK.DumpWindowsSdkDirs(logger);
					throw new BuildException("Windows SDK{0} must be installed in order to build this target.", String.IsNullOrEmpty(windowsSdkVersion) ? "" : String.Format(" ({0})", windowsSdkVersion));
				}
			}

			// Store the final parameters
			Platform = platform;
			Compiler = compiler;
			CompilerDir = selectedCompilerDir;
			CompilerVersion = selectedCompilerVersion;
			// Only EpicClang deploys a build version file; reading it yields a build id and throws on a version mismatch.
			CompilerBuildId = compiler == WindowsCompiler.EpicClang ? EpicClangVersion.TryReadBuildId(selectedCompilerDir, selectedCompilerVersion.ToString(), WindowsPlatform.GetCompilerName(compiler), logger) : null;
			Architecture = architecture;
			ToolChain = toolChain;
			ToolChainDir = selectedToolChainDir;
			ToolChainVersion = selectedToolChainVersion;
			WindowsSdkDir = selectedWindowsSdkDir;
			WindowsSdkVersion = selectedWindowsSdkVersion;
			RedistDir = selectedRedistDir;
			UseCPPWinRT = useCPPWinRT;
			AllowRadLinker = allowRadLinker;
			AllowRadObj = allowRadObj;
		}
	}
}
