// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.Diagnostics.CodeAnalysis;
using System.Runtime.Versioning;
using EpicGames.Core;
using Microsoft.Extensions.Logging;

namespace UnrealBuildTool
{
	/// <summary>
	/// Public Linux functions exposed to UAT
	/// </summary>
	public static class WindowsExports
	{
		/// <summary>
		/// Tries to get the directory for an installed Visual Studio version
		/// </summary>
		/// <param name="compiler">The compiler version</param>
		/// <returns>True if successful</returns>
		public static IEnumerable<DirectoryReference>? TryGetVSInstallDirs(WindowsCompiler compiler)
		{
			return WindowsPlatform.TryGetVSInstallDirs(compiler, Log.Logger);
		}

		/// <summary>
		/// Gets the path to MSBuild.exe
		/// </summary>
		/// <returns>Path to MSBuild.exe</returns>
		[SupportedOSPlatform("windows")]
		public static string GetMSBuildToolPath()
		{
			return MicrosoftPlatformSDK.GetMsBuildToolPath(Log.Logger).FullName;
		}

		/// <summary>
		/// Returns the architecture name of the current architecture.
		/// </summary>
		/// <param name="arch">The architecture enum</param>
		/// <returns>String with the name</returns>
		public static string GetArchitectureName(UnrealArch arch)
		{
			return WindowsPlatform.GetArchitectureName(arch);
		}

		/// <summary>
		/// Tries to get the directory for an installed Windows SDK
		/// </summary>
		/// <param name="desiredVersion">Receives the desired version on success</param>
		/// <param name="outSdkVersion">Version of SDK</param>
		/// <param name="outSdkDir">Path to SDK root folder</param>
		/// <returns>String with the name</returns>
		[SupportedOSPlatform("windows")]
		public static bool TryGetWindowsSdkDir(string desiredVersion, [NotNullWhen(true)] out Version? outSdkVersion, [NotNullWhen(true)] out DirectoryReference? outSdkDir)
		{
			VersionNumber? vn;
			if (WindowsPlatform.TryGetWindowsSdkDir(desiredVersion, Log.Logger, out vn, out outSdkDir))
			{
				outSdkVersion = new Version(vn.ToString());
				return true;
			}
			outSdkVersion = new Version();
			return false;
		}

		/// <summary>
		/// Gets a list of Windows Sdk installation directories, ordered by preference
		/// </summary>
		/// <returns>String with the name</returns>
		[SupportedOSPlatform("windows")]
		public static List<KeyValuePair<string, DirectoryReference>> GetWindowsSdkDirs()
		{
			List<KeyValuePair<string, DirectoryReference>> windowsSdkDirs = [];

			// Add the default directory first
			VersionNumber? version;
			DirectoryReference? defaultWindowsSdkDir;
			if (WindowsPlatform.TryGetWindowsSdkDir(null, Log.Logger, out version, out defaultWindowsSdkDir))
			{
				windowsSdkDirs.Add(new KeyValuePair<string, DirectoryReference>(version.ToString(), defaultWindowsSdkDir));
			}

			// Add all the other directories sorted in reverse order
			IReadOnlyDictionary<VersionNumber, DirectoryReference> windowsSdkDirPairs = MicrosoftPlatformSDK.FindWindowsSdkDirs(Log.Logger);
			foreach (KeyValuePair<VersionNumber, DirectoryReference> pair in windowsSdkDirPairs.OrderByDescending(x => x.Key))
			{
				if (!windowsSdkDirs.Any(x => x.Value == pair.Value))
				{
					windowsSdkDirs.Add(new KeyValuePair<string, DirectoryReference>(pair.Key.ToString(), pair.Value));
				}
			}

			return windowsSdkDirs;
		}

		/// <summary>
		/// Tries to get the location of pdbcopy.exe from AutoSDK or an installed Windows SDK
		/// </summary>
		/// <param name="outLocation">Receives the location of pdbcopy.exe on success</param>
		/// <returns>True if pdbcopy.exe was found</returns>
		[SupportedOSPlatform("windows")]
		public static bool TryGetPdbCopyLocation([NotNullWhen(true)] out FileReference? outLocation)
		{
			DirectoryReference? hostAutoSdkDir;
			UEBuildPlatformSDK.TryGetHostPlatformAutoSDKDir(out hostAutoSdkDir);
			return TryGetPdbCopyLocation(hostAutoSdkDir, GetWindowsSdkDirs().Select(x => x.Value), out outLocation);
		}

		/// <summary>
		/// Tries to get the location of pdbcopy.exe under the AutoSDK directory of the host platform, then under each Windows SDK directory
		/// </summary>
		/// <param name="hostAutoSdkDir">AutoSDK directory of the host platform, or null for none</param>
		/// <param name="windowsSdkDirs">Windows SDK directories, ordered by preference</param>
		/// <param name="outLocation">Receives the location of pdbcopy.exe on success</param>
		/// <returns>True if pdbcopy.exe was found</returns>
		internal static bool TryGetPdbCopyLocation(DirectoryReference? hostAutoSdkDir, IEnumerable<DirectoryReference> windowsSdkDirs, [NotNullWhen(true)] out FileReference? outLocation)
		{
			List<FileReference> candidates = [];
			if (hostAutoSdkDir != null)
			{
				candidates.Add(FileReference.Combine(hostAutoSdkDir, "Win64", "Windows Kits", "Debuggers", "x64", "pdbcopy.exe"));
			}
			candidates.AddRange(windowsSdkDirs.Select(x => FileReference.Combine(x, "Debuggers", "x64", "pdbcopy.exe")));

			outLocation = candidates.FirstOrDefault(FileReference.Exists);
			return outLocation != null;
		}

		/// <summary>
		/// Enumerates all the Windows 10 SDK root directories
		/// </summary>
		/// <param name="rootDirs">Receives all the Windows 10 sdk root directories</param>
		/// <param name="logger">Logger for output</param>
		[SupportedOSPlatform("windows")]
		public static void EnumerateSdkRootDirs(List<DirectoryReference> rootDirs, ILogger logger)
		{
			MicrosoftPlatformSDK.EnumerateSdkRootDirs(rootDirs, logger);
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
		[SupportedOSPlatform("windows")]
		public static bool TryGetToolChainDir(WindowsCompiler compiler, string? compilerVersion, UnrealArch architecture, ILogger logger, [NotNullWhen(true)] out VersionNumber? outToolChainVersion, [NotNullWhen(true)] out DirectoryReference? outToolChainDir, out DirectoryReference? outRedistDir)
		{
			return MicrosoftPlatformSDK.TryGetToolChainDir(compiler, compilerVersion, architecture, logger, out outToolChainVersion, out outToolChainDir, out outRedistDir);
		}

		/// <summary>
		/// Gets the directory containing the tool binaries (llvm-profdata etc.) for a Clang toolchain directory returned by TryGetToolChainDir
		/// </summary>
		/// <param name="compiler">The compiler the toolchain directory belongs to</param>
		/// <param name="clangToolChainDir">Base directory for the Clang toolchain</param>
		/// <returns>Directory containing the toolchain binaries for the current host architecture</returns>
		[SupportedOSPlatform("windows")]
		public static DirectoryReference GetClangToolPath(WindowsCompiler compiler, DirectoryReference clangToolChainDir)
		{
			return VCEnvironment.GetClangToolPath(compiler, clangToolChainDir);
		}
	}
}
