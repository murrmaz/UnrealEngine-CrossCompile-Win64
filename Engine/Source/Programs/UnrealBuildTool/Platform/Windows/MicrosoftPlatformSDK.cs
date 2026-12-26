// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.Buffers.Binary;
using System.Collections.Concurrent;
using System.Diagnostics;
using System.Diagnostics.CodeAnalysis;
using System.Runtime.InteropServices;
using System.Runtime.Versioning;
using System.Text.RegularExpressions;
using EpicGames.Core;
using Microsoft.Extensions.Logging;
using Microsoft.VisualStudio.Setup.Configuration;
using Microsoft.Win32;
using UnrealBuildBase;

namespace UnrealBuildTool
{
	internal partial class MicrosoftPlatformSDK : UEBuildPlatformSDK
	{
		public MicrosoftPlatformSDK(ILogger logger)
			: base(logger)
		{
		}

		protected override string? GetInstalledSDKVersion()
		{
			if (!OperatingSystem.IsWindows() && !IsCrossCompiling)
			{
				return null;
			}

			// use the PreferredWindowsSdkVersions array to find the SDK version that UBT will use to build with - 
			VersionNumber? windowsVersion;
			if (TryGetWindowsSdkDir(null, Logger, out windowsVersion, out _))
			{
				return windowsVersion.ToString();
			}

			// if that failed, we aren't able to build, so give up
			return null;
		}

		public override bool TryConvertVersionToInt(string? stringValue, out ulong outValue, string? hint)
		{
			outValue = 0;

			if (stringValue == null)
			{
				return false;
			}

			Match result = Regex.Match(stringValue, @"^(\d+).(\d+).(\d+)");
			if (result.Success)
			{
				// 8 bits for major, 8 for minor, 16 for build - we ignore patch (ie the 1234 in 10.0.14031.1234)
				outValue |= UInt64.Parse(result.Groups[1].Value) << 24;
				outValue |= UInt64.Parse(result.Groups[2].Value) << 16;
				outValue |= UInt64.Parse(result.Groups[3].Value) << 0;

				return true;
			}

			result = Regex.Match(stringValue, @"^(\d+).(\d+)");
			if (result.Success)
			{
				// 8 bits for major, 8 for minor - ignore build and patch
				outValue |= UInt64.Parse(result.Groups[1].Value) << 24;
				outValue |= UInt64.Parse(result.Groups[2].Value) << 16;

				return true;
			}

			return false;
		}

		#region Windows Specific SDK discovery

		#region Cached Locations

		/// <summary>
		/// Cache of Visual C++ installation directories
		/// </summary>
		private static readonly ConcurrentDictionary<WindowsCompiler, List<ToolChainInstallation>> s_cachedToolChainInstallations = new();

		/// <summary>
		/// Cache of Windows SDK installation directories
		/// </summary>
		private static IReadOnlyDictionary<VersionNumber, DirectoryReference>? s_cachedWindowsSdkDirs;

		/// <summary>
		/// Cache of Universal CRT installation directories
		/// </summary>
		private static IReadOnlyDictionary<VersionNumber, DirectoryReference>? s_cachedUniversalCrtDirs;

		/// <summary>
		/// Cache of Visual Studio installation directories
		/// </summary>
		private static IReadOnlyList<VisualStudioInstallation>? s_cachedVisualStudioInstallations;

		private static readonly Lock s_cachedVisualStudioInstallationsLock = new();

		/// <summary>
		/// Cache of DIA SDK installation directories
		/// </summary>
		private static readonly ConcurrentDictionary<WindowsCompiler, List<DirectoryReference>> s_cachedDiaSdkDirs = new();

		#endregion

		#region WindowsSdk 

		#region Public Interface

		/// <summary>
		/// Finds all the installed Windows SDK versions
		/// </summary>
		/// <param name="logger">Logger for output</param>
		/// <returns>Map of version number to Windows SDK directories</returns>
		public static IReadOnlyDictionary<VersionNumber, DirectoryReference> FindWindowsSdkDirs(ILogger logger)
		{
			// Update the cache of install directories, if it's not set
			if (s_cachedWindowsSdkDirs == null)
			{
				UpdateCachedWindowsSdks(logger);
			}
			return s_cachedWindowsSdkDirs!;
		}

		/// <summary>
		/// List all the installed Windows SDK versions
		/// </summary>
		/// <param name="logger">Logger for output</param>
		public static void DumpWindowsSdkDirs(ILogger logger)
		{
			IOrderedEnumerable<KeyValuePair<VersionNumber, DirectoryReference>> sortedSdkDirs = FindWindowsSdkDirs(logger).OrderByDescending(x => x.Key);

			if (sortedSdkDirs.Any())
			{
				logger.LogInformation("Available Windows SDKs ({Count}):", sortedSdkDirs.Count());
				foreach (KeyValuePair<VersionNumber, DirectoryReference> item in sortedSdkDirs)
				{
					logger.LogInformation(" * {SdkDir}\n    (Version={Version})", item.Value, item.Key);
				}
			}
			else
			{
				logger.LogInformation("No available Windows SDKs found");
			}
		}

		/// <summary>
		/// Finds all the installed Universal CRT versions
		/// </summary>
		/// <param name="logger">Logger for output</param>
		/// <returns>Map of version number to universal CRT directories</returns>
		public static IReadOnlyDictionary<VersionNumber, DirectoryReference> FindUniversalCrtDirs(ILogger logger)
		{
			if (s_cachedUniversalCrtDirs == null)
			{
				UpdateCachedWindowsSdks(logger);
			}
			return s_cachedUniversalCrtDirs!;
		}

		/// <summary>
		/// Determines the directory containing the Windows SDK toolchain
		/// </summary>
		/// <param name="desiredVersion">The desired Windows SDK version. This may be "Latest", a specific version number, or null. If null, the function will look for DefaultWindowsSdkVersion. Failing that, it will return the latest version.</param>
		/// <param name="logger">Logger for output</param>
		/// <param name="outSdkVersion">Receives the version number of the selected Windows SDK</param>
		/// <param name="outSdkDir">Receives the root directory for the selected SDK</param>
		/// <param name="minVersion">Optional minimum required version. Ignored if DesiredVesrion is specified</param>
		/// <param name="maxVersion">Optional maximum required version. Ignored if DesiredVesrion is specified</param>
		/// <returns>True if the toolchain directory was found correctly</returns>
		public static bool TryGetWindowsSdkDir(string? desiredVersion, ILogger logger, [NotNullWhen(true)] out VersionNumber? outSdkVersion, [NotNullWhen(true)] out DirectoryReference? outSdkDir, VersionNumber? minVersion = null, VersionNumber? maxVersion = null)
		{
			// Get a map of Windows SDK versions to their root directories
			/*IReadOnlyDictionary<VersionNumber, DirectoryReference> WindowsSdkDirs =*/
			FindWindowsSdkDirs(logger);

			// Figure out which version number to look for
			VersionNumber? windowsSdkVersion = null;
			if (!String.IsNullOrEmpty(desiredVersion))
			{
				if (String.Equals(desiredVersion, "Latest", StringComparison.OrdinalIgnoreCase) && s_cachedWindowsSdkDirs!.Count > 0)
				{
					windowsSdkVersion = s_cachedWindowsSdkDirs.OrderBy(x => x.Key).Last().Key;
				}
				else if (!VersionNumber.TryParse(desiredVersion, out windowsSdkVersion))
				{
					throw new BuildException("Unable to find requested Windows SDK; '{0}' is an invalid version", desiredVersion);
				}
			}
			else if (s_cachedWindowsSdkDirs!.Count > 0)
			{
				IEnumerable<KeyValuePair<VersionNumber, DirectoryReference>> allowedSdkDirs = s_cachedWindowsSdkDirs.OrderBy(x => x.Key).Where(
					x =>
					(minVersion == null || x.Key >= minVersion) &&
					(maxVersion == null || x.Key <= maxVersion));

				// convert the desired version into a VersionNumber
				VersionNumber mainVersion = VersionNumber.Parse(GetSDKForPlatform("Win64")!.GetMainVersion());
				if (allowedSdkDirs.Any(x => x.Key == mainVersion))
				{
					windowsSdkVersion = mainVersion;
				}
				// if it's not an installed version, use the highest installed version
				else if (allowedSdkDirs.Any())
				{
					windowsSdkVersion = allowedSdkDirs.Last().Key;
				}
			}

			// Get the actual directory for this version
			DirectoryReference? sdkDir;
			if (windowsSdkVersion != null && s_cachedWindowsSdkDirs!.TryGetValue(windowsSdkVersion, out sdkDir))
			{
				outSdkDir = sdkDir;
				outSdkVersion = windowsSdkVersion;
				return true;
			}
			else
			{
				outSdkDir = null;
				outSdkVersion = null;
				return false;
			}
		}

		#endregion

		#region Private implementation

		/// <summary>
		/// Updates the CachedWindowsSdkDirs and CachedUniversalCrtDirs variables
		/// </summary>
		private static void UpdateCachedWindowsSdks(ILogger logger)
		{
			Dictionary<VersionNumber, DirectoryReference> windowsSdkDirs = [];
			Dictionary<VersionNumber, DirectoryReference> universalCrtDirs = [];

			// Enumerate the Windows 8.1 SDK, if present
			DirectoryReference? installDir_8_1;
			if (OperatingSystem.IsWindows() && TryReadInstallDirRegistryKey32("Microsoft\\Microsoft SDKs\\Windows\\v8.1", "InstallationFolder", out installDir_8_1))
			{
				if (FileReference.Exists(FileReference.Combine(installDir_8_1, "Include", "um", "windows.h")))
				{
					logger.LogDebug("Found Windows 8.1 SDK at {InstallDir_8_1}", installDir_8_1);
					VersionNumber version_8_1 = new(8, 1);
					windowsSdkDirs[version_8_1] = installDir_8_1;
				}
			}

			// Find all the root directories for Windows 10 SDKs
			List<DirectoryReference> installDirs_10 = [];
			EnumerateSdkRootDirs(installDirs_10, logger);

			// Enumerate all the Windows 10 SDKs
			foreach (DirectoryReference installDir_10 in installDirs_10.Distinct())
			{
				DirectoryReference includeRootDir = DirectoryReference.Combine(installDir_10, "Include");
				if (DirectoryReference.Exists(includeRootDir))
				{
					foreach (DirectoryReference includeDir in DirectoryReference.EnumerateDirectories(includeRootDir))
					{
						VersionNumber? includeVersion;
						if (VersionNumber.TryParse(includeDir.GetDirectoryName(), out includeVersion))
						{
							if (FileReference.Exists(FileReference.Combine(includeDir, "um", "windows.h")) || FileReference.Exists(FileReference.Combine(includeDir, "um", "Windows.h")))
							{
								logger.LogDebug("Found Windows 10 SDK version {IncludeVersion} at {InstallDir_10}", includeVersion, installDir_10);
								windowsSdkDirs[includeVersion] = installDir_10;
							}
							if (FileReference.Exists(FileReference.Combine(includeDir, "ucrt", "corecrt.h")))
							{
								logger.LogDebug("Found Universal CRT version {IncludeVersion} at {InstallDir_10}", includeVersion, installDir_10);
								universalCrtDirs[includeVersion] = installDir_10;
							}
						}
					}
				}
			}

			s_cachedWindowsSdkDirs = windowsSdkDirs;
			s_cachedUniversalCrtDirs = universalCrtDirs;
		}

		/// <summary>
		/// Enumerates all the Windows 10 SDK root directories
		/// </summary>
		/// <param name="rootDirs">Receives all the Windows 10 sdk root directories</param>
		/// <param name="logger">Logger for output</param>
		public static void EnumerateSdkRootDirs(List<DirectoryReference> rootDirs, ILogger logger)
		{
			DirectoryReference? rootDir;
			if (OperatingSystem.IsWindows() && TryReadInstallDirRegistryKey32("Microsoft\\Windows Kits\\Installed Roots", "KitsRoot10", out rootDir))
			{
				logger.LogDebug("Found Windows 10 SDK root at {RootDir} (1)", rootDir);
				rootDirs.Add(rootDir);
			}
			if (OperatingSystem.IsWindows() && TryReadInstallDirRegistryKey32("Microsoft\\Microsoft SDKs\\Windows\\v10.0", "InstallationFolder", out rootDir))
			{
				logger.LogDebug("Found Windows 10 SDK root at {RootDir} (2)", rootDir);
				rootDirs.Add(rootDir);
			}

			DirectoryReference? hostAutoSdkDir;
			if (TryGetHostSdkDir(out hostAutoSdkDir))
			{
				DirectoryReference windowsKitsDirAutoSdk = DirectoryReference.Combine(hostAutoSdkDir, "Win64", "Windows Kits");
				if (DirectoryReference.Exists(windowsKitsDirAutoSdk))
				{
					foreach (DirectoryReference rootDirAutoSdk in DirectoryReference.EnumerateDirectories(windowsKitsDirAutoSdk))
					{
						DirectoryReference includeRootDir = DirectoryReference.Combine(rootDirAutoSdk, "Include");
						if (DirectoryReference.Exists(includeRootDir))
						{
							logger.LogDebug("Found Windows 10 AutoSDK root at {RootDirAutoSdk}", rootDirAutoSdk);
							rootDirs.Add(rootDirAutoSdk);
						}
					}
				}
			}
		}
		#endregion

		#endregion

		#region NetFx

		/// <summary>
		/// Gets the installation directory for the NETFXSDK
		/// </summary>
		/// <param name="outInstallDir">Receives the installation directory on success</param>
		/// <returns>True if the directory was found, false otherwise</returns>
		[SupportedOSPlatform("windows")]
		public static bool TryGetNetFxSdkInstallDir([NotNullWhen(true)] out DirectoryReference? outInstallDir)
		{
			DirectoryReference? hostAutoSdkDir;
			string[] preferredVersions = ["4.6.2", "4.6.1", "4.6"];
			if (UEBuildPlatformSDK.TryGetHostPlatformAutoSDKDir(out hostAutoSdkDir))
			{
				foreach (string preferredVersion in preferredVersions)
				{
					DirectoryReference netFxDir = DirectoryReference.Combine(hostAutoSdkDir, "Win64", "Windows Kits", "NETFXSDK", preferredVersion);
					if (FileReference.Exists(FileReference.Combine(netFxDir, "Include", "um", "mscoree.h")))
					{
						outInstallDir = netFxDir;
						return true;
					}
				}
			}

			string netFxSDKKeyName = "Microsoft\\Microsoft SDKs\\NETFXSDK";
			foreach (string preferredVersion in preferredVersions)
			{
				if (TryReadInstallDirRegistryKey32(netFxSDKKeyName + "\\" + preferredVersion, "KitsInstallationFolder", out outInstallDir))
				{
					return true;
				}
			}

			// If we didn't find one of our preferred versions for NetFXSDK, use the max version present on the system
			Version? maxVersion = null;
			string? maxVersionString = null;
			foreach (string existingVersionString in ReadInstallDirSubKeys32(netFxSDKKeyName))
			{
				Version? existingVersion;
				if (!Version.TryParse(existingVersionString, out existingVersion))
				{
					continue;
				}
				if (maxVersion == null || existingVersion.CompareTo(maxVersion) > 0)
				{
					maxVersion = existingVersion;
					maxVersionString = existingVersionString;
				}
			}

			if (maxVersionString != null)
			{
				return TryReadInstallDirRegistryKey32(netFxSDKKeyName + "\\" + maxVersionString, "KitsInstallationFolder", out outInstallDir);
			}

			outInstallDir = null;
			return false;
		}

		#region Private implementation

		[SupportedOSPlatform("windows")]
		static readonly Lazy<KeyValuePair<RegistryKey, string>[]> s_installDirRoots = new(() =>
			[
				new KeyValuePair<RegistryKey, string>(Registry.CurrentUser, "SOFTWARE\\"),
				new KeyValuePair<RegistryKey, string>(Registry.LocalMachine, "SOFTWARE\\"),
				new KeyValuePair<RegistryKey, string>(Registry.CurrentUser, "SOFTWARE\\Wow6432Node\\"),
				new KeyValuePair<RegistryKey, string>(Registry.LocalMachine, "SOFTWARE\\Wow6432Node\\")
			]);

		/// <summary>
		/// Reads an install directory for a 32-bit program from a registry key. This checks for per-user and machine wide settings, and under the Wow64 virtual keys (HKCU\SOFTWARE, HKLM\SOFTWARE, HKCU\SOFTWARE\Wow6432Node, HKLM\SOFTWARE\Wow6432Node).
		/// </summary>
		/// <param name="keySuffix">Path to the key to read, under one of the roots listed above.</param>
		/// <param name="valueName">Value to be read.</param>
		/// <param name="installDir">On success, the directory corresponding to the value read.</param>
		/// <returns>True if the key was read, false otherwise.</returns>
		[SupportedOSPlatform("windows")]
		public static bool TryReadInstallDirRegistryKey32(string keySuffix, string valueName, [NotNullWhen(true)] out DirectoryReference? installDir)
		{
			foreach (KeyValuePair<RegistryKey, string> installRoot in s_installDirRoots.Value)
			{
				using (RegistryKey? key = installRoot.Key.OpenSubKey(installRoot.Value + keySuffix))
				{
					if (key != null && TryReadDirRegistryKey(key.Name, valueName, out installDir))
					{
						return true;
					}
				}
			}
			installDir = null;
			return false;
		}

		/// <summary>
		/// For each root location relevant to install dirs, look for the given key and add its subkeys to the set of subkeys to return.
		/// This checks for per-user and machine wide settings, and under the Wow64 virtual keys (HKCU\SOFTWARE, HKLM\SOFTWARE, HKCU\SOFTWARE\Wow6432Node, HKLM\SOFTWARE\Wow6432Node).
		/// </summary>
		/// <param name="keyName">The subkey to look for under each root location</param>
		/// <returns>A list of unique subkeys found under any of the existing subkeys</returns>
		[SupportedOSPlatform("windows")]
		static string[] ReadInstallDirSubKeys32(string keyName)
		{
			HashSet<string> allSubKeys = new(StringComparer.Ordinal);
			foreach (KeyValuePair<RegistryKey, string> root in s_installDirRoots.Value)
			{
				using (RegistryKey? key = root.Key.OpenSubKey(root.Value + keyName))
				{
					if (key == null)
					{
						continue;
					}

					foreach (string subKey in key.GetSubKeyNames())
					{
						allSubKeys.Add(subKey);
					}
				}
			}
			return [.. allSubKeys];
		}

		/// <summary>
		/// Attempts to reads a directory name stored in a registry key
		/// </summary>
		/// <param name="keyName">Key to read from</param>
		/// <param name="valueName">Value within the key to read</param>
		/// <param name="value">The directory read from the registry key</param>
		/// <returns>True if the key was read, false if it was missing or empty</returns>
		[SupportedOSPlatform("windows")]
		static bool TryReadDirRegistryKey(string keyName, string valueName, [NotNullWhen(true)] out DirectoryReference? value)
		{
			string? stringValue = Registry.GetValue(keyName, valueName, null) as string;
			if (String.IsNullOrEmpty(stringValue))
			{
				value = null;
				return false;
			}
			else
			{
				value = new DirectoryReference(stringValue);
				return true;
			}
		}

		#endregion

		#endregion

		#region Toolchain

		#region Public Interface

		/// <summary>
		/// Gets the MSBuild path, and throws an exception on failure.
		/// </summary>
		/// <returns>Path to MSBuild</returns>
		[SupportedOSPlatform("windows")]
		public static FileReference GetMsBuildToolPath(ILogger logger)
		{
			FileReference? location;
			if (!TryGetMsBuildPath(logger, out location))
			{
				throw new BuildException("Unable to find installation of MSBuild.");
			}
			return location;
		}

		/// <summary>
		/// Determines if a given compiler is installed
		/// </summary>
		/// <param name="compiler">Compiler to check for</param>
		/// <param name="architecture">Architecture the compiler must support</param>
		/// <param name="logger">Logger for output</param>
		/// <returns>True if the given compiler is installed</returns>
		public static bool HasCompiler(WindowsCompiler compiler, UnrealArch architecture, ILogger logger)
		{
			return FindToolChainInstallations(compiler, logger).Any(x => (x.Architecture == architecture));
		}

		/// <summary>
		/// Determines if a given compiler is installed and valid
		/// </summary>
		/// <param name="compiler">Compiler to check for</param>
		/// <param name="architecture">Architecture the compiler must support</param>
		/// <param name="logger">Logger for output</param>
		/// <returns>True if the given compiler is installed and valid</returns>
		public static bool HasValidCompiler(WindowsCompiler compiler, UnrealArch architecture, ILogger logger)
		{
			// since this is static, we get the instance for it
			MicrosoftPlatformSDK sdk = (MicrosoftPlatformSDK)GetSDKForPlatform("Win64")!;
			return FindToolChainInstallations(compiler, logger).Any(x => (x.Error == null && x.Architecture == architecture));
		}

		/// <summary>
		/// Determines if a given version of a compiler is installed and valid, with the same host architecture rules as TryGetToolChainDir
		/// </summary>
		/// <param name="compiler">Compiler to check for</param>
		/// <param name="version">Version of the compiler</param>
		/// <param name="architecture">Architecture the compiler must support</param>
		/// <param name="logger">Logger for output</param>
		/// <returns>True if TryGetToolChainDir selects a valid installation of the given version of the compiler; false otherwise</returns>
		internal static bool HasValidCompilerVersion(WindowsCompiler compiler, VersionNumber version, UnrealArch architecture, ILogger logger) =>
			SelectToolChain(FindToolChainInstallations(compiler, logger), order => order.ThenByDescending(toolChain => toolChain.Version == version), architecture) is { Error: null } selected && selected.Version == version;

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
			// Find all the installed toolchains
			List<ToolChainInstallation> toolChains = FindToolChainInstallations(compiler, logger);

			// Figure out the actual version number that we want
			ToolChainInstallation? toolChain = null;
			if (String.IsNullOrEmpty(compilerVersion))
			{
				toolChain = SelectToolChain(toolChains, x => x, architecture);
				if (toolChain == null)
				{
					outToolChainVersion = null;
					outToolChainDir = null;
					outRedistDir = null;
					return false;
				}
			}
			else if (compilerVersion.StartsWith('<') && VersionNumber.TryParse(compilerVersion[1..], out VersionNumber? lessThanToolChainVersion))
			{
				toolChain = SelectToolChain(toolChains.Where(x => x.Version < lessThanToolChainVersion && x.Family < lessThanToolChainVersion), x => x, architecture);
				if (toolChain == null || !(toolChain.Version < lessThanToolChainVersion || toolChain.Family < lessThanToolChainVersion))
				{
					DumpToolChains(toolChains, x => x.ThenByDescending(x => x.Version < lessThanToolChainVersion).ThenByDescending(x => x.Family < lessThanToolChainVersion), architecture, logger);
					throw new BuildException("Unable to find valid <{0} C++ toolchain for {1} {2}", lessThanToolChainVersion, compiler, architecture.ToString());
				}
			}
			else if (VersionNumber.TryParse(compilerVersion, out VersionNumber? toolChainVersion))
			{
				toolChain = SelectToolChain(toolChains, x => x.ThenByDescending(x => x.Version == toolChainVersion).ThenByDescending(x => x.Family == toolChainVersion), architecture);
				if (toolChain == null || !(toolChain.Version == toolChainVersion || toolChain.Family == toolChainVersion))
				{
					DumpToolChains(toolChains, x => x.ThenByDescending(x => x.Version == toolChainVersion).ThenByDescending(x => x.Family == toolChainVersion), architecture, logger);
					throw new BuildException("Unable to find valid {0} C++ toolchain for {1} {2}", toolChainVersion, compiler, architecture.ToString());
				}
			}

			foreach (WindowsCompilerChannel channel in Enum.GetValues(typeof(WindowsCompilerChannel)))
			{
				if (String.Equals(compilerVersion, channel.ToString(), StringComparison.OrdinalIgnoreCase))
				{
					toolChain = SelectToolChain(toolChains.Where(x => x.ReleaseChannel.HasFlag(channel)), x => x.ThenBy(x => x.ReleaseChannel).ThenByDescending(x => x.Version), architecture);
					if (toolChain == null)
					{
						DumpToolChains(toolChains, x => x.ThenBy(x => x.ReleaseChannel).ThenByDescending(x => x.Version), architecture, logger);
						throw new BuildException("Unable to find valid {0} C++ toolchain for {1} {2}", channel, GetCompilerName(compiler), architecture);
					}
					break;
				}
			}

			if (toolChain == null)
			{
				DumpToolChains(toolChains, x => x.ThenBy(x => x.ReleaseChannel).ThenByDescending(x => x.Version), architecture, logger);
				throw new BuildException("Unable to find {0} {1} C++ toolchain; '{2}' is an invalid version", GetCompilerName(compiler), architecture, compilerVersion);
			}

			// Get the actual directory for this version
			outToolChainVersion = toolChain.Version;
			outToolChainDir = toolChain.BaseDir;
			outRedistDir = toolChain.RedistDir;
			return true;
		}

		/// <summary>
		/// Returns the human-readable name of the given compiler
		/// </summary>
		/// <param name="compiler">The compiler value</param>
		/// <returns>Name of the compiler</returns>
		public static string GetCompilerName(WindowsCompiler compiler)
		{
			switch (compiler)
			{
				case WindowsCompiler.VisualStudio2022:
					return "Visual Studio 2022";
				case WindowsCompiler.VisualStudio2026:
					return "Visual Studio";
				default:
					return compiler.ToString();
			}
		}

		#endregion

		#region Private implementation

		/// <summary>
		/// Select which toolchain to use, combining a custom preference with a default sort order
		/// </summary>
		/// <param name="toolChains"></param>
		/// <param name="preference">Ordering function</param>
		/// <param name="architecture">Architecture that must be supported</param>
		/// <returns></returns>
		static ToolChainInstallation? SelectToolChain(IEnumerable<ToolChainInstallation> toolChains, Func<IOrderedEnumerable<ToolChainInstallation>, IOrderedEnumerable<ToolChainInstallation>> preference, UnrealArch architecture)
		{
			ToolChainInstallation? toolChain = preference(toolChains.Where(x => x.Architecture == architecture && x.HostArchitecture == MicrosoftPlatformSDK.MSVCHostUnrealArch)
				.OrderByDescending(x => x.Error == null))
				.ThenBy(x => x.ReleaseChannel)
				.ThenBy(x => x.FamilyRank)
				.ThenByDescending(x => x.IsAutoSdk)
				.ThenByDescending(x => x.Version)
				.FirstOrDefault();

			// Allow x64 host toolchains on arm64 if no native arm64 toolchains are available, and not running via wine
			if (!RuntimePlatform.IsRunningOnWine() && MicrosoftPlatformSDK.MSVCHostUnrealArch == UnrealArch.Arm64 && (toolChain == null || toolChain.Error != null))
			{
				toolChain = preference(toolChains.Where(x => x.Architecture == architecture && x.HostArchitecture != MicrosoftPlatformSDK.MSVCHostUnrealArch)
					.OrderByDescending(x => x.Error == null))
					.ThenBy(x => x.ReleaseChannel)
					.ThenBy(x => x.FamilyRank)
					.ThenByDescending(x => x.IsAutoSdk)
					.ThenByDescending(x => x.Version)
					.FirstOrDefault();
			}

			if (toolChain?.Error != null)
			{
				if (!IgnoreToolchainErrors)
				{
					throw new BuildException(toolChain.Error);
				}
				// If errors are ignored, log the warning instead
				Log.TraceWarningOnce(toolChain.Error);
			}

			return toolChain;
		}

		/// <summary>
		/// Dump all available toolchain info, combining a custom preference with a default sort order
		/// </summary>
		/// <param name="toolChains"></param>
		/// <param name="preference">Ordering function</param>
		/// <param name="architecture">Architecture that must be supported</param>
		/// <param name="logger">The ILogger interface to write to</param>
		static void DumpToolChains(IEnumerable<ToolChainInstallation> toolChains, Func<IOrderedEnumerable<ToolChainInstallation>, IOrderedEnumerable<ToolChainInstallation>> preference, UnrealArch architecture, ILogger logger)
		{
			IOrderedEnumerable<ToolChainInstallation> sortedToolChains = preference(toolChains.Where(x => x.Architecture == architecture)
				.OrderByDescending(x => x.Error == null))
				.ThenBy(x => x.ReleaseChannel)
				.ThenBy(x => x.FamilyRank)
				.ThenByDescending(x => x.IsAutoSdk)
				.ThenByDescending(x => x.Version)
				.ThenBy(x => x.HostArchitecture.ToString());

			if (sortedToolChains.Any())
			{
				IEnumerable<ToolChainInstallation> availableToolChains = sortedToolChains.Where(x => x.Error == null);
				IEnumerable<ToolChainInstallation> unavailableToolChains = sortedToolChains.Where(x => x.Error != null);

				if (availableToolChains.Any())
				{
					logger.LogInformation("Available {Architecture} toolchains ({Count}):", architecture, availableToolChains.Count());
					foreach (ToolChainInstallation toolChain in availableToolChains)
					{
						logger.LogInformation(" * {ToolChainDir}\n    (Family={Family}, FamilyRank={FamilyRank}, Version={Version}, HostArchitecture={HostArchitecture}, ReleaseChannel={ReleaseChannel}, Architecture={Arch})", toolChain.BaseDir, toolChain.Family, toolChain.FamilyRank, toolChain.Version, toolChain.HostArchitecture, toolChain.ReleaseChannel, toolChain.Architecture);
					}
				}

				if (unavailableToolChains.Any())
				{
					logger.LogWarning("Unavailable {Architecture} toolchains ({Count}):", architecture, unavailableToolChains.Count());
					foreach (ToolChainInstallation toolChain in unavailableToolChains.Where(x => x.Error != null))
					{
						logger.LogWarning(" * {ToolChainDir}\n    (Family={Family}, FamilyRank={FamilyRank}, Version={Version}, HostArchitecture={HostArchitecture}, ReleaseChannel={ReleaseChannel}, Architecture={Arch}, Error=\"{Error}\")", toolChain.BaseDir, toolChain.Family, toolChain.FamilyRank, toolChain.Version, toolChain.HostArchitecture, toolChain.ReleaseChannel, toolChain.Architecture, toolChain.Error);
					}
				}
			}
			else
			{
				logger.LogInformation("No available {Architecture} toolchains found", architecture);
			}
		}

		/// <summary>
		/// Dump all available toolchain info for a compiler
		/// </summary>
		/// <param name="compiler">The compiler to filter by</param>
		/// <param name="architecture">Architecture that must be supported</param>
		/// <param name="logger">The ILogger interface to write to</param>
		public static void DumpAllToolChainInstallations(WindowsCompiler compiler, UnrealArch architecture, ILogger logger)
		{
			List<ToolChainInstallation>? toolChains = s_cachedToolChainInstallations.GetValueOrDefault(compiler);
			if (toolChains != null)
			{
				DumpToolChains(toolChains, x => x.ThenBy(x => x.ReleaseChannel).ThenByDescending(x => x.Version), architecture, logger);
			}
		}

		static List<ToolChainInstallation> FindToolChainInstallations(WindowsCompiler compiler, ILogger logger)
		{
			return s_cachedToolChainInstallations.GetOrAdd(compiler, _ =>
			{
				List<ToolChainInstallation>? toolChains = [];
				if (IsCrossCompiling && compiler.IsIntel())
				{
					// The Intel compiler is only found through a Windows installation
					return toolChains;
				}
				if (BuildHostPlatform.Current.Platform == UnrealTargetPlatform.Win64 || IsCrossCompiling)
				{
					if (compiler == WindowsCompiler.Clang)
					{
						// Check for a manual installation to the default directory
						if (OperatingSystem.IsWindows())
						{
							DirectoryReference manualInstallDir = DirectoryReference.Combine(DirectoryReference.GetSpecialFolder(Environment.SpecialFolder.ProgramFiles)!, "LLVM");
							AddClangToolChain(compiler, manualInstallDir, toolChains, isAutoSdk: false, logger);
						}

						// Check for a manual installation to a custom directory
						string? llvmPath = Environment.GetEnvironmentVariable("LLVM_PATH");
						if (!String.IsNullOrEmpty(llvmPath))
						{
							AddClangToolChain(compiler, new DirectoryReference(llvmPath), toolChains, isAutoSdk: false, logger);
						}

						// Check for installations bundled with Visual Studio
						foreach (VisualStudioInstallation installation in FindVisualStudioInstallations(WindowsCompiler.VisualStudio2022, logger)
							.Concat(FindVisualStudioInstallations(WindowsCompiler.VisualStudio2026, logger)))
						{
							AddClangToolChain(compiler, DirectoryReference.Combine(installation.BaseDir, "VC", "Tools", "Llvm"), toolChains, isAutoSdk: false, logger);
							AddClangToolChain(compiler, DirectoryReference.Combine(installation.BaseDir, "VC", "Tools", "Llvm", "x64"), toolChains, isAutoSdk: false, logger);
							AddClangToolChain(compiler, DirectoryReference.Combine(installation.BaseDir, "VC", "Tools", "Llvm", "ARM64"), toolChains, isAutoSdk: false, logger);
						}

						// Check for AutoSDK paths
						DirectoryReference? autoSdkDir;
						if (UEBuildPlatformSDK.TryGetHostPlatformAutoSDKDir(out autoSdkDir))
						{
							DirectoryReference clangBaseDir = DirectoryReference.Combine(autoSdkDir, "Win64", "LLVM");
							if (DirectoryReference.Exists(clangBaseDir))
							{
								foreach (DirectoryReference toolChainDir in DirectoryReference.EnumerateDirectories(clangBaseDir))
								{
									AddClangToolChain(compiler, toolChainDir, toolChains, isAutoSdk: true, logger);
								}
							}
						}
					}
					else if (compiler == WindowsCompiler.EpicClang)
					{
						// the EpicClang compiler (which hosts AutoRTFM) is in-tree
						DirectoryReference epicClangBaseDir = DirectoryReference.Combine(Unreal.EngineDirectory, "Binaries", BuildHostPlatform.Current.Platform.ToString(), "EpicClang");
						if (DirectoryReference.Exists(epicClangBaseDir))
						{
							foreach (DirectoryReference epicClangDir in DirectoryReference.EnumerateDirectories(epicClangBaseDir))
							{
								AddClangToolChain(compiler, epicClangDir, toolChains, isAutoSdk: false, logger);
							}
						}

						// Check for AutoSDK paths
						DirectoryReference? autoSdkDir;
						if (UEBuildPlatformSDK.TryGetHostPlatformAutoSDKDir(out autoSdkDir))
						{
							DirectoryReference clangBaseDir = DirectoryReference.Combine(autoSdkDir, "Win64", "EpicClang");
							if (DirectoryReference.Exists(clangBaseDir))
							{
								foreach (DirectoryReference toolChainDir in DirectoryReference.EnumerateDirectories(clangBaseDir))
								{
									AddClangToolChain(compiler, toolChainDir, toolChains, isAutoSdk: true, logger);
								}
							}
						}
					}
					else if (compiler == WindowsCompiler.ClangCustom)
					{
						// Check for a manual installation to a custom directory
						string? llvmPath = Environment.GetEnvironmentVariable("LLVM_CUSTOM_PATH");
						if (!String.IsNullOrEmpty(llvmPath))
						{
							AddClangToolChain(compiler, new DirectoryReference(llvmPath), toolChains, isAutoSdk: false, logger);
						}
						else
						{
							throw new BuildException("ClangCustom needs LLVM_CUSTOM_PATH environment variable to be defined");
						}
					}
					else if (compiler == WindowsCompiler.Intel)
					{
						DirectoryReference installDir = DirectoryReference.Combine(DirectoryReference.GetSpecialFolder(Environment.SpecialFolder.ProgramFiles)!, "Intel", "oneAPI", "compiler");
						FindIntelOneApiToolChains(installDir, toolChains, isAutoSdk: false, logger);

						installDir = DirectoryReference.Combine(DirectoryReference.GetSpecialFolder(Environment.SpecialFolder.ProgramFilesX86)!, "Intel", "oneAPI", "compiler");
						FindIntelOneApiToolChains(installDir, toolChains, isAutoSdk: false, logger);

						// Check for AutoSDK paths
						DirectoryReference? autoSdkDir;
						if (UEBuildPlatformSDK.TryGetHostPlatformAutoSDKDir(out autoSdkDir))
						{
							DirectoryReference intelBaseDir = DirectoryReference.Combine(autoSdkDir, "Win64", "Intel");
							if (DirectoryReference.Exists(intelBaseDir))
							{
								FindIntelOneApiToolChains(intelBaseDir, toolChains, isAutoSdk: true, logger);
							}
						}
					}
					else if (compiler.IsMSVC())
					{
						// Enumerate all the manually installed toolchains
						List<VisualStudioInstallation> installations = FindVisualStudioInstallations(compiler, logger);
						foreach (VisualStudioInstallation installation in installations)
						{
							DirectoryReference toolChainBaseDir = DirectoryReference.Combine(installation.BaseDir, "VC", "Tools", "MSVC");
							DirectoryReference redistBaseDir = DirectoryReference.Combine(installation.BaseDir, "VC", "Redist", "MSVC");
							FindVisualStudioToolChains(toolChainBaseDir, redistBaseDir, installation.ReleaseChannel, toolChains, isAutoSdk: false, logger);
						}

						// Enumerate all the AutoSDK toolchains
						DirectoryReference? platformDir;
						if (TryGetHostSdkDir(out platformDir))
						{
							string vsDir = String.Empty;
							switch (compiler)
							{
								case WindowsCompiler.VisualStudio2022: vsDir = "VS2022"; break;
								case WindowsCompiler.VisualStudio2026: vsDir = "VS2026"; break;
							}

							if (!String.IsNullOrEmpty(vsDir))
							{
								DirectoryReference releaseBaseDir = DirectoryReference.Combine(platformDir, "Win64", vsDir);
								FindVisualStudioToolChains(releaseBaseDir, null, WindowsCompilerChannel.Latest, toolChains, isAutoSdk: true, logger);

								DirectoryReference previewBaseDir = DirectoryReference.Combine(platformDir, "Win64", $"{vsDir}-Preview");
								FindVisualStudioToolChains(previewBaseDir, null, WindowsCompilerChannel.Preview, toolChains, isAutoSdk: true, logger);

								DirectoryReference experimentalBaseDir = DirectoryReference.Combine(platformDir, "Win64", $"{vsDir}-Experimental");
								FindVisualStudioToolChains(experimentalBaseDir, null, WindowsCompilerChannel.Experimental, toolChains, isAutoSdk: true, logger);

								if (IsCrossCompiling && compiler == WindowsCompiler.VisualStudio2026)
								{
									// The layout of a Visual Studio installation, which xwin also writes
									FindVisualStudioToolChains(DirectoryReference.Combine(platformDir, "Win64", "VC", "Tools", "MSVC"), null, WindowsCompilerChannel.Latest, toolChains, isAutoSdk: true, logger);
								}
							}
						}

						// Additionally allow msvc toolchains from older versions of Visual Studio
						if (compiler == WindowsCompiler.VisualStudio2026)
						{
							toolChains.AddRange(FindToolChainInstallations(WindowsCompiler.VisualStudio2022, logger));
						}
					}
					else
					{
						throw new BuildException("Unsupported compiler version ({0})", compiler);
					}

					foreach (ToolChainInstallation? toolChain in toolChains.Where(x => x.Error == null && x.HostArchitecture == MSVCHostUnrealArch))
					{
						ToolChainInstallation? crossToolChain;
						if (compiler.IsMSVC())
						{
							// MSVC has the same base dir. Version may not match between Hostx64 and Hostarm64.
							crossToolChain = toolChains.FirstOrDefault(x =>
								x.Error == null &&
								x.Architecture == toolChain.Architecture &&
								x.ReleaseChannel == toolChain.ReleaseChannel &&
								x.BaseDir == toolChain.BaseDir &&
								x.HostArchitecture != MSVCHostUnrealArch);
						}
						else
						{
							// Clang the version should match.
							crossToolChain = toolChains.FirstOrDefault(x =>
								x.Error == null &&
								x.Architecture == toolChain.Architecture &&
								x.ReleaseChannel == toolChain.ReleaseChannel &&
								x.Version == toolChain.Version &&
								x.HostArchitecture != MSVCHostUnrealArch);
						}

						if (crossToolChain != null)
						{
							DirectoryReference hostBinDir = GetToolChainHostBinDir(compiler, toolChain);
							DirectoryReference crossBinDir = GetToolChainHostBinDir(compiler, crossToolChain);

							if (DirectoryReference.Exists(hostBinDir) && DirectoryReference.Exists(crossBinDir))
							{
								Architecture crossArch = MSVCHostUnrealArch.bIsX64 ? Architecture.Arm64 : Architecture.X64;
								EpicGames.UBA.Utils.RegisterCrossArchitecturePath(hostBinDir, crossBinDir, OSPlatform.Windows, crossArch);
								logger.LogDebug("[UBA] Cross-architecture toolchain: {Path} -> {CrossPath} (Windows {Arch})", hostBinDir, crossBinDir, crossArch);
							}
						}
					}
				}
				return toolChains;
			});
		}

		/// <summary>
		/// Read the Visual Studio install directory for the given compiler version. Note that it is possible for the compiler toolchain to be installed without
		/// Visual Studio, and vice versa.
		/// </summary>
		/// <returns>List of directories containing Visual Studio installations</returns>
		public static IReadOnlyList<VisualStudioInstallation> FindVisualStudioInstallations(ILogger logger)
		{
			lock (s_cachedVisualStudioInstallationsLock)
			{
				if (s_cachedVisualStudioInstallations != null)
				{
					return s_cachedVisualStudioInstallations;
				}

				List<VisualStudioInstallation> installations = [];
				if (BuildHostPlatform.Current.Platform == UnrealTargetPlatform.Win64)
				{
					try
					{
						SetupConfiguration setup = new();
						IEnumSetupInstances enumerator = setup.EnumAllInstances();

						ISetupInstance[] instances = new ISetupInstance[1];
						for (; ; )
						{
							int numFetched;
							enumerator.Next(1, instances, out numFetched);

							if (numFetched == 0)
							{
								break;
							}

							ISetupInstance2 instance = (ISetupInstance2)instances[0];
							if ((instance.GetState() & InstanceState.Local) != InstanceState.Local)
							{
								continue;
							}

							VersionNumber? installationVersion;
							if (!VersionNumber.TryParse(instance.GetInstallationVersion(), out installationVersion))
							{
								continue;
							}

							int majorVersion = installationVersion.GetComponent(0);

							WindowsCompiler compiler;
							if (installationVersion >= MicrosoftPlatformSDK.MinimumVisualStudio2026Version) // Treat any newer versions as 2026, until we have an explicit enum for them
							{
								compiler = WindowsCompiler.VisualStudio2026;
							}
							else if (installationVersion >= MicrosoftPlatformSDK.MinimumVisualStudio2022Version)
							{
								compiler = WindowsCompiler.VisualStudio2022;
							}
							else // Unsupported older versions still detected for legacy MSBuild projects, but will not be used to compile
							{
#pragma warning disable CS0618 // Type or member is obsolete
								compiler = WindowsCompiler.VisualStudioUnsupported; // Unsupported but still detected for legacy MSBuild projects
#pragma warning restore CS0618 // Type or member is obsolete
							}

							ISetupInstanceCatalog? catalog = instance as ISetupInstanceCatalog;
							WindowsCompilerChannel releaseChannel = catalog?.IsPrerelease() == true ? WindowsCompilerChannel.Preview : WindowsCompilerChannel.Latest;

							string productId = instance.GetProduct().GetId();
							bool community = productId.Equals("Microsoft.VisualStudio.Product.Community", StringComparison.Ordinal);
							bool buildTools = productId.Equals("Microsoft.VisualStudio.Product.BuildTools", StringComparison.Ordinal);

							Dictionary<string, VisualStudioPackage> packages = [];
							foreach (ISetupPackageReference package in instance.GetPackages())
							{
								if (System.Version.TryParse(package.GetVersion(), out Version? version))
								{
									packages[package.GetId()] = new(package.GetId(), version, package.GetIsExtension());
								}
							}

							DirectoryReference baseDir = new(instance.GetInstallationPath());
							installations.Add(new VisualStudioInstallation(compiler, installationVersion, baseDir, community, buildTools, releaseChannel, packages));

							logger.LogDebug("Found {VisualStudio} installation: {BaseDir} (Product={ProductId}, Version={Version})", compiler, baseDir, productId, installationVersion);
						}

						installations = [.. installations.OrderByDescending(x => x.Compiler)
							.ThenBy(x => x.Community)
							.ThenBy(x => x.ReleaseChannel)
							.ThenByDescending(x => x.Version)
						];
					}
					catch (Exception ex)
					{
						logger.LogDebug(ex, "Unable to enumerate Visual Studio installations");
					}
				}
				s_cachedVisualStudioInstallations = installations;

				return installations;
			}
		}

		/// <summary>
		/// Read the Visual Studio install directory for the given compiler version. Note that it is possible for the compiler toolchain to be installed without
		/// Visual Studio, and vice versa.
		/// </summary>
		/// <returns>List of directories containing Visual Studio installations</returns>
		public static List<VisualStudioInstallation> FindVisualStudioInstallations(WindowsCompiler compiler, ILogger logger)
		{
			return [.. FindVisualStudioInstallations(logger).Where(x => x.Compiler == compiler)];
		}

		/// <summary>
		/// Finds all the valid Visual Studio toolchains under the given base directory
		/// </summary>
		/// <param name="baseDir">Base directory to search</param>
		/// <param name="optionalRedistDir">Optional directory for redistributable components (DLLs etc)</param>
		/// <param name="releaseChannel">The release channel of this installation</param>
		/// <param name="toolChains">Map of tool chain version to installation info</param>
		/// <param name="isAutoSdk">Whether this folder contains AutoSDK entries</param>
		/// <param name="logger">Logger for output</param>
		static void FindVisualStudioToolChains(DirectoryReference baseDir, DirectoryReference? optionalRedistDir, WindowsCompilerChannel releaseChannel, List<ToolChainInstallation> toolChains, bool isAutoSdk, ILogger logger)
		{
			if (DirectoryReference.Exists(baseDir))
			{
				foreach (DirectoryReference toolChainDir in DirectoryReference.EnumerateDirectories(baseDir))
				{
					VersionNumber? version;
					if (IsValidToolChainDirMSVC(toolChainDir, UnrealArch.X64, out version))
					{
						DirectoryReference? redistDir = FindVisualStudioRedistForToolChain(toolChainDir, optionalRedistDir);
						AddVisualCppToolChain(version, UnrealArch.X64, releaseChannel, toolChainDir, redistDir, toolChains, isAutoSdk, logger);
					}

					if (IsValidToolChainDirMSVC(toolChainDir, UnrealArch.Arm64, out version))
					{
						DirectoryReference? redistDir = FindVisualStudioRedistForToolChain(toolChainDir, optionalRedistDir);
						AddVisualCppToolChain(version, UnrealArch.Arm64, releaseChannel, toolChainDir, redistDir, toolChains, isAutoSdk, logger);
					}
				}
			}
		}

		/// <summary>
		/// Finds the most appropriate redist directory for the given toolchain version
		/// </summary>
		/// <param name="toolChainDir"></param>
		/// <param name="optionalRedistDir"></param>
		/// <returns></returns>
		static DirectoryReference? FindVisualStudioRedistForToolChain(DirectoryReference toolChainDir, DirectoryReference? optionalRedistDir)
		{
			DirectoryReference? redistDir;
			if (optionalRedistDir == null)
			{
				redistDir = DirectoryReference.Combine(toolChainDir, "redist"); // AutoSDK keeps redist under the toolchain
			}
			else
			{
				redistDir = DirectoryReference.Combine(optionalRedistDir, toolChainDir.GetDirectoryName());

				// Exact redist not found (or it holds no CRT) - find highest version (they are backwards compatible).
				// The redist version often differs from the toolchain version (e.g. tools 14.50.35717 ship with redist 14.50.35710), and the
				// VS installer can leave version folders that only hold metadata (e.g. Auxiliary\Microsoft.VC.ServicingVersion.Redist.props),
				// so prefer the highest folder that actually contains a CRT, and only fall back to the highest folder if none does.
				if (!ContainsVisualCppRedist(redistDir) && DirectoryReference.Exists(optionalRedistDir))
				{
					List<DirectoryReference> candidates = [.. DirectoryReference.EnumerateDirectories(optionalRedistDir)
						.Where(x => VersionNumber.TryParse(x.GetDirectoryName(), out VersionNumber? dirVersion))
						.OrderByDescending(x => VersionNumber.Parse(x.GetDirectoryName()))];

					redistDir = candidates.FirstOrDefault(x => ContainsVisualCppRedist(x)) ?? candidates.FirstOrDefault();
				}
			}

			if (redistDir != null && DirectoryReference.Exists(redistDir))
			{
				return redistDir;
			}

			return null;
		}

		/// <summary>
		/// Checks whether a VC redist version folder contains at least one CRT (e.g. x64\Microsoft.VC145.CRT or onecore\x64\Microsoft.VC145.CRT)
		/// </summary>
		/// <param name="redistDir">The redist version folder, e.g. VC\Redist\MSVC\14.50.35710</param>
		/// <returns>True if the folder holds a CRT for any architecture</returns>
		static bool ContainsVisualCppRedist(DirectoryReference redistDir)
		{
			if (!DirectoryReference.Exists(redistDir))
			{
				return false;
			}

			foreach (string archSubDir in new[] { "x64", "arm64", "x86", @"onecore\x64", @"onecore\arm64", @"onecore\x86" })
			{
				DirectoryReference archDir = DirectoryReference.Combine(redistDir, archSubDir);
				if (DirectoryReference.Exists(archDir) && DirectoryReference.EnumerateDirectories(archDir, "Microsoft.VC*.CRT").Any())
				{
					return true;
				}
			}

			return false;
		}

		/// <summary>
		/// Adds a Visual C++ toolchain to a list of installations
		/// </summary>
		/// <param name="version"></param>
		/// <param name="hostArchitecture"></param>
		/// <param name="releaseChannel"></param>
		/// <param name="toolChainDir"></param>
		/// <param name="redistDir"></param>
		/// <param name="toolChains"></param>
		/// <param name="isAutoSdk"></param>
		/// <param name="logger"></param>
		static void AddVisualCppToolChain(VersionNumber version, UnrealArch hostArchitecture, WindowsCompilerChannel releaseChannel, DirectoryReference toolChainDir, DirectoryReference? redistDir, List<ToolChainInstallation> toolChains, bool isAutoSdk, ILogger logger)
		{
			VersionNumber? family;
			if (IsCrossCompiling || !VersionNumber.TryParse(toolChainDir.GetDirectoryName(), out family))
			{
				family = version;
			}

			int familyRank = PreferredVisualCppVersions.TakeWhile(x => !x.Contains(family)).Count();

			string? error = null;

			VersionNumberRange? banned = BannedVisualCppVersions.FirstOrDefault(x => x.Contains(version));
			if (banned != null)
			{
				error = $"UnrealBuildTool has banned the MSVC {banned} toolchains due to compiler issues. Please install a different toolchain such as {SuggestedVisualCppVersion} by opening the generated solution and installing recommended components or from the Visual Studio installer.";
			}
			else if (version < MinimumVisualCppVersion)
			{
				error = $"UnrealBuildTool requires at minimum the MSVC {MinimumVisualCppVersion} toolchain. Please install a later toolchain such as {SuggestedVisualCppVersion} from the Visual Studio installer.";
			}

			if (HasX64ToolChain(toolChainDir, hostArchitecture))
			{
				logger.LogDebug("Found Visual Studio toolchain: {ToolChainDir} (Family={Family}, FamilyRank={FamilyRank}, Version={Version}, HostArchitecture={HostArchitecture}, ReleaseChannel={ReleaseChannel}, Architecture={Arch}, Error={Error}, Redist={RedistDir})", toolChainDir, family, familyRank, version, hostArchitecture, releaseChannel, UnrealArch.X64.ToString(), error != null, redistDir);
				toolChains.Add(new ToolChainInstallation(family, familyRank, version, hostArchitecture, releaseChannel, UnrealArch.X64, error, toolChainDir, redistDir, isAutoSdk));
			}

			if (HasArm64ToolChain(toolChainDir, hostArchitecture))
			{
				logger.LogDebug("Found Visual Studio toolchain: {ToolChainDir} (Family={Family}, FamilyRank={FamilyRank}, Version={Version}, HostArchitecture={HostArchitecture}, ReleaseChannel={ReleaseChannel}, Architecture={Arch}, Error={Error}, Redist={RedistDir})", toolChainDir, family, familyRank, version, hostArchitecture, releaseChannel, UnrealArch.Arm64.ToString(), error != null, redistDir);
				toolChains.Add(new ToolChainInstallation(family, familyRank, version, hostArchitecture, releaseChannel, UnrealArch.Arm64, error, toolChainDir, redistDir, isAutoSdk));

				logger.LogDebug("Found Visual Studio toolchain: {ToolChainDir} (Family={Family}, FamilyRank={FamilyRank}, Version={Version}, HostArchitecture={HostArchitecture}, ReleaseChannel={ReleaseChannel}, Architecture={Arch}, Error={Error}, Redist={RedistDir})", toolChainDir, family, familyRank, version, hostArchitecture, releaseChannel, UnrealArch.Arm64ec.ToString(), error != null, redistDir);
				toolChains.Add(new ToolChainInstallation(family, familyRank, version, hostArchitecture, releaseChannel, UnrealArch.Arm64ec, error, toolChainDir, redistDir, isAutoSdk));
			}
		}

		/// <summary>
		/// Gets the version of a Clang compiler
		/// </summary>
		/// <param name="compilerFile">The compiler executable</param>
		/// <returns>Version of the compiler, or 0.0.0 if it could not be determined</returns>
		static VersionNumber GetClangVersion(FileReference compilerFile)
		{
			if (IsCrossCompiling)
			{
				// Only Windows executables have a version resource
				return GetCrossCompileClangVersion(compilerFile);
			}

			FileVersionInfo versionInfo = FileVersionInfo.GetVersionInfo(compilerFile.FullName);
			return new(versionInfo.FileMajorPart, versionInfo.FileMinorPart, versionInfo.FileBuildPart);
		}

		/// <summary>
		/// Add a Clang toolchain
		/// </summary>
		/// <param name="toolChainDir"></param>
		/// <param name="compilerFile"></param>
		/// <param name="toolChains"></param>
		/// <param name="isAutoSdk"></param>
		/// <param name="logger"></param>
		static void AddClangToolChain(DirectoryReference toolChainDir, FileReference compilerFile, List<ToolChainInstallation> toolChains, bool isAutoSdk, ILogger logger)
		{
			if (FileReference.Exists(compilerFile))
			{
				VersionNumber version = GetClangVersion(compilerFile);
				VersionNumber family = new(version.GetComponent(0));

				int rank = s_preferredClangVersions.TakeWhile(x => !x.Contains(version)).Count();

				string? error = null;
				VersionNumberRange? banned = BannedClangVersions.FirstOrDefault(x => x.Contains(version));
				if (banned != null)
				{
					error = $"UnrealBuildTool has banned the Clang {banned} toolchains due to compiler issues. Please install a different toolchain such as {SuggestedClangVersion} from LLVM.";
				}
				else if (version < MinimumClangVersion)
				{
					error = $"UnrealBuildTool requires at minimum the Clang {MinimumClangVersion} toolchain. Please install a later toolchain such as {SuggestedClangVersion} from LLVM.";
				}

				UnrealArch hostArchitecture;
				if (IsX64Executable(compilerFile))
				{
					hostArchitecture = UnrealArch.X64;
				}
				else if (IsArm64Executable(compilerFile))
				{
					hostArchitecture = UnrealArch.Arm64;
				}
				else
				{
					// Unknown binary architecture
					hostArchitecture = UnrealArch.Deprecated;
					error = $"Clang binary is not x64 or arm64.";
				}

				logger.LogDebug("Found Clang toolchain: {ToolChainDir} (Version={Version}, HostArchitecture={HostArchitecture}, Rank={Rank}, Error={Error})", toolChainDir, version, hostArchitecture, rank, error != null);
				toolChains.Add(new ToolChainInstallation(family, rank, version, hostArchitecture, WindowsCompilerChannel.Any, UnrealArch.X64, error, toolChainDir, null, isAutoSdk));
				toolChains.Add(new ToolChainInstallation(family, rank, version, hostArchitecture, WindowsCompilerChannel.Any, UnrealArch.Arm64, error, toolChainDir, null, isAutoSdk));
				toolChains.Add(new ToolChainInstallation(family, rank, version, hostArchitecture, WindowsCompilerChannel.Any, UnrealArch.Arm64ec, error, toolChainDir, null, isAutoSdk));
			}
		}

		/// <summary>
		/// Add a Clang toolchain
		/// </summary>
		/// <param name="compiler"></param>
		/// <param name="toolChainDir"></param>
		/// <param name="toolChains"></param>
		/// <param name="isAutoSdk"></param>
		/// <param name="logger"></param>
		static void AddClangToolChain(WindowsCompiler compiler, DirectoryReference toolChainDir, List<ToolChainInstallation> toolChains, bool isAutoSdk, ILogger logger)
		{
			if (compiler == WindowsCompiler.EpicClang)
			{
				// EpicClang lays its host binaries out under <version>/bin/<hostArch>.
				string compilerName = VCEnvironment.GetClangCompilerFileName(compiler);
				if (IsCrossCompiling)
				{
					// The version comes from running the compiler, so only add the one this host can run
					AddClangToolChain(toolChainDir, FileReference.Combine(toolChainDir, "bin", MSVCHostUnrealArch.bIsX64 ? "x64" : "arm64", compilerName), toolChains, isAutoSdk, logger);
					return;
				}
				AddClangToolChain(toolChainDir, FileReference.Combine(toolChainDir, "bin", "x64", compilerName), toolChains, isAutoSdk, logger);
				AddClangToolChain(toolChainDir, FileReference.Combine(toolChainDir, "bin", "arm64", compilerName), toolChains, isAutoSdk, logger);
				return;
			}

			if (IsCrossCompiling)
			{
				AddClangToolChain(toolChainDir, FileReference.Combine(toolChainDir, "bin", VCEnvironment.GetClangCompilerFileName(compiler)), toolChains, isAutoSdk, logger);
				return;
			}

			// Upstream Clang (LLVM AutoSDK) uses the bin / bin-woa64 layout.
			AddClangToolChain(toolChainDir, FileReference.Combine(toolChainDir, "bin", "clang-cl.exe"), toolChains, isAutoSdk, logger);
			AddClangToolChain(toolChainDir, FileReference.Combine(toolChainDir, "bin-woa64", "clang-cl.exe"), toolChains, isAutoSdk, logger);
		}

		/// <summary>
		/// Add an Intel OneAPI toolchain
		/// </summary>
		/// <param name="toolChainDir"></param>
		/// <param name="toolChains"></param>
		/// <param name="isAutoSdk"></param>
		/// <param name="logger"></param>
		static void AddIntelOneApiToolChain(DirectoryReference toolChainDir, List<ToolChainInstallation> toolChains, bool isAutoSdk, ILogger logger)
		{
			FileReference compilerFile = FileReference.Combine(toolChainDir, "bin", "icx.exe");
			if (FileReference.Exists(compilerFile))
			{
				FileVersionInfo versionInfo = FileVersionInfo.GetVersionInfo(compilerFile.FullName);
				VersionNumber version = new(versionInfo.FileMajorPart, versionInfo.FileMinorPart, versionInfo.FileBuildPart, versionInfo.FilePrivatePart);
				VersionNumber family = new(versionInfo.FileMajorPart);

				// The icx.exe version may be lower than the toolchain folder version, so use that instead if available
				if (VersionNumber.TryParse(toolChainDir.GetDirectoryName(), out VersionNumber? folderVersion) && folderVersion > version)
				{
					version = folderVersion;
				}

				int rank = PreferredIntelOneApiVersions.TakeWhile(x => !x.Contains(version)).Count();
				bool is64Bit = IsX64Executable(compilerFile);

				string? error = null;
				if (version < MinimumIntelOneApiVersion)
				{
					error = $"UnrealBuildTool requires at minimum the Intel OneAPI {MinimumIntelOneApiVersion} toolchain. Please install a later toolchain such as {PreferredIntelOneApiVersions.Max(x => x.Min)} from Intel.";
				}

				UnrealArch hostArchitecture;
				if (IsX64Executable(compilerFile))
				{
					hostArchitecture = UnrealArch.X64;
				}
				else if (IsArm64Executable(compilerFile))
				{
					hostArchitecture = UnrealArch.Arm64;
				}
				else
				{
					// Unknown binary architecture
					hostArchitecture = UnrealArch.Deprecated;
					error = $"Clang binary is not x64 or arm64.";
				}

				logger.LogDebug("Found Intel OneAPI toolchain: {ToolChainDir} (Version={Version}, HostArchitecture={HostArchitecture}, Rank={Rank}, Error={Error})", toolChainDir, version, is64Bit, rank, error != null);
				toolChains.Add(new ToolChainInstallation(family, rank, version, hostArchitecture, WindowsCompilerChannel.Any, UnrealArch.X64, error, toolChainDir, null, isAutoSdk));
			}
		}

		/// <summary>
		/// Finds all the valid Intel oneAPI toolchains under the given base directory
		/// </summary>
		/// <param name="baseDir">Base directory to search</param>
		/// <param name="toolChains">Map of tool chain version to installation info</param>
		/// <param name="isAutoSdk"></param>
		/// <param name="logger">Logger for output</param>
		static void FindIntelOneApiToolChains(DirectoryReference baseDir, List<ToolChainInstallation> toolChains, bool isAutoSdk, ILogger logger)
		{
			if (DirectoryReference.Exists(baseDir))
			{
				foreach (DirectoryReference toolChainDir in DirectoryReference.EnumerateDirectories(baseDir))
				{
					AddIntelOneApiToolChain(toolChainDir, toolChains, isAutoSdk, logger);
				}
			}
		}

		/// <summary>
		/// Directory holding the binaries of a toolchain that run on its own host architecture.
		/// </summary>
		static DirectoryReference GetToolChainHostBinDir(WindowsCompiler compiler, ToolChainInstallation toolChain)
		{
			if (compiler.IsMSVC())
			{
				return DirectoryReference.Combine(toolChain.BaseDir, "bin", UnrealArchToMSVCHostDirectoryName(toolChain.HostArchitecture));
			}
			if (compiler == WindowsCompiler.EpicClang)
			{
				return DirectoryReference.Combine(toolChain.BaseDir, "bin", toolChain.HostArchitecture.bIsX64 ? "x64" : "arm64");
			}

			// A native arm64 LLVM install keeps its arm64 binaries in bin, so bin-woa64 only applies when it is present
			DirectoryReference woa64BinDir = DirectoryReference.Combine(toolChain.BaseDir, "bin-woa64");
			if (!toolChain.HostArchitecture.bIsX64 && DirectoryReference.Exists(woa64BinDir))
			{
				return woa64BinDir;
			}
			return DirectoryReference.Combine(toolChain.BaseDir, "bin");
		}

		/// <summary>
		/// The compiler host directory name for the running process architecture.
		/// </summary>
		public static UnrealArch MSVCHostUnrealArch => RuntimeInformation.ProcessArchitecture == Architecture.Arm64 ? UnrealArch.Arm64 : UnrealArch.X64;

		/// <summary>
		/// The compiler host directory name for an UnrealArch.
		/// </summary>
		/// <param name="hostArchitecture">The binary architecture for the toolchain</param>
		public static string UnrealArchToMSVCHostDirectoryName(UnrealArch hostArchitecture) => hostArchitecture.bIsX64 ? "Hostx64" : "Hostarm64";

		/// <summary>
		/// The compiler host directory name for the running process architecture.
		/// </summary>
		public static string MSVCHostDirectoryName => UnrealArchToMSVCHostDirectoryName(MSVCHostUnrealArch);

		/// <summary>
		/// Test whether an executable is a specific machine type
		/// </summary>
		/// <param name="file">Executable to test</param>
		/// <param name="machineType">The machine type to check</param>
		/// <returns></returns>
		static bool IsExecutableMachineType(FileReference file, ushort machineType)
		{
			if (IsCrossCompiling)
			{
				return IsElfExecutableMachineType(file, machineType);
			}

			using (FileStream stream = new(file.FullName, FileMode.Open, FileAccess.Read, FileShare.Read | FileShare.Delete))
			{
				byte[] header = new byte[64];
				if (stream.Read(header, 0, header.Length) != header.Length)
				{
					return false;
				}
				if (header[0] != (byte)'M' || header[1] != (byte)'Z')
				{
					return false;
				}

				int offset = BinaryPrimitives.ReadInt32LittleEndian(header.AsSpan(0x3c));
				if (stream.Seek(offset, SeekOrigin.Begin) != offset)
				{
					return false;
				}

				byte[] peHeader = new byte[6];
				if (stream.Read(peHeader, 0, peHeader.Length) != peHeader.Length)
				{
					return false;
				}
				if (BinaryPrimitives.ReadUInt32BigEndian(peHeader.AsSpan()) != 0x50450000)
				{
					return false;
				}

				return machineType == BinaryPrimitives.ReadUInt16LittleEndian(peHeader.AsSpan(4));
			}
		}

		/// <summary>
		/// Test whether an executable is x64
		/// </summary>
		/// <param name="file">Executable to test</param>
		/// <returns></returns>
		internal static bool IsX64Executable(FileReference file)
		{
			const ushort IMAGE_FILE_MACHINE_AMD64 = 0x8664;
			return IsExecutableMachineType(file, IMAGE_FILE_MACHINE_AMD64);
		}

		/// <summary>
		/// Test whether an executable is arm64
		/// </summary>
		/// <param name="file">Executable to test</param>
		/// <returns></returns>
		static bool IsArm64Executable(FileReference file)
		{
			const ushort IMAGE_FILE_MACHINE_ARM64 = 0xaa64;
			return IsExecutableMachineType(file, IMAGE_FILE_MACHINE_ARM64);
		}

		/// <summary>
		/// Determines if the given path is a valid Visual C++ version number
		/// </summary>
		/// <param name="toolChainDir">The toolchain directory</param>
		/// <param name="hostArchitecture">The binary architecture for the toolchain</param>
		/// <param name="version">The version number for the toolchain</param>
		/// <returns>True if the path is a valid version</returns>
		static bool IsValidToolChainDirMSVC(DirectoryReference toolChainDir, UnrealArch hostArchitecture, [NotNullWhen(true)] out VersionNumber? version)
		{
			if (IsCrossCompiling)
			{
				return IsValidCrossCompileToolChainDirMSVC(toolChainDir, hostArchitecture, out version);
			}

			FileReference compilerExe = FileReference.Combine(toolChainDir, "bin", UnrealArchToMSVCHostDirectoryName(hostArchitecture), "x64", "cl.exe");
			if (!FileReference.Exists(compilerExe))
			{
				compilerExe = FileReference.Combine(toolChainDir, "bin", UnrealArchToMSVCHostDirectoryName(hostArchitecture), "arm64", "cl.exe");
			}

			if (!FileReference.Exists(compilerExe))
			{
				version = null;
				return false;
			}

			FileVersionInfo versionInfo = FileVersionInfo.GetVersionInfo(compilerExe.FullName);
			if (versionInfo.ProductMajorPart != 0)
			{
				version = new VersionNumber(versionInfo.ProductMajorPart, versionInfo.ProductMinorPart, versionInfo.ProductBuildPart);
				return true;
			}

			return VersionNumber.TryParse(toolChainDir.GetDirectoryName(), out version);
		}

		/// <summary>
		/// Checks if the given directory contains a x64 toolchain. 
		/// </summary>
		/// <param name="toolChainDir">Directory to check</param>
		/// <param name="hostArchitecture">The host binary architecture to check</param>
		/// <returns>True if the given directory contains a 64-bit toolchain</returns>
		static bool HasX64ToolChain(DirectoryReference toolChainDir, UnrealArch hostArchitecture)
		{
			if (IsCrossCompiling)
			{
				return HasCrossCompileToolChainLibraries(toolChainDir, UnrealArch.X64);
			}
			return FileReference.Exists(FileReference.Combine(toolChainDir, "bin", UnrealArchToMSVCHostDirectoryName(hostArchitecture), "x64", "cl.exe"));
		}

		/// <summary>
		/// Checks if the given directory contains an arm64 toolchain.
		/// </summary>
		/// <param name="toolChainDir">Directory to check</param>
		/// <param name="hostArchitecture">The host binary architecture to check</param>
		/// <returns>True if the given directory contains the arm64 toolchain</returns>
		static bool HasArm64ToolChain(DirectoryReference toolChainDir, UnrealArch hostArchitecture)
		{
			if (IsCrossCompiling)
			{
				return HasCrossCompileToolChainLibraries(toolChainDir, UnrealArch.Arm64);
			}
			return FileReference.Exists(FileReference.Combine(toolChainDir, "bin", UnrealArchToMSVCHostDirectoryName(hostArchitecture), "arm64", "cl.exe"));
		}

		/// <summary>
		/// Determines if an IDE for the given compiler is installed.
		/// </summary>
		/// <param name="compiler">Compiler to check for</param>
		/// <param name="logger">Logger for output</param>
		/// <returns>True if the given compiler is installed</returns>
		public static bool HasIDE(WindowsCompiler compiler, ILogger logger)
		{
			return FindVisualStudioInstallations(compiler, logger).Count > 0;
		}

		/// <summary>
		/// Gets the path to MSBuild. This mirrors the logic in GetMSBuildPath.bat.
		/// </summary>
		/// <param name="logger">Logger for output</param>
		/// <param name="outLocation">On success, receives the path to the MSBuild executable.</param>
		/// <returns>True on success.</returns>
		[SupportedOSPlatform("windows")]
		public static bool TryGetMsBuildPath(ILogger logger, [NotNullWhen(true)] out FileReference? outLocation)
		{
			// Get the Visual Studio install directory
#pragma warning disable CS0618 // Type or member is obsolete
			IEnumerable<DirectoryReference> installDirs = FindVisualStudioInstallations(WindowsCompiler.VisualStudio2022, logger)
				.Concat(FindVisualStudioInstallations(WindowsCompiler.VisualStudio2026, logger))
				.Concat(FindVisualStudioInstallations(WindowsCompiler.VisualStudioUnsupported, logger))
				.Select(x => x.BaseDir);
#pragma warning restore CS0618 // Type or member is obsolete

			foreach (DirectoryReference installDir in installDirs)
			{
				FileReference msBuildLocation = FileReference.Combine(installDir, "MSBuild", "Current", "Bin", "MSBuild.exe");
				if (FileReference.Exists(msBuildLocation))
				{
					outLocation = msBuildLocation;
					return true;
				}
			}

			outLocation = null;
			return false;
		}

		/// <summary>
		/// Function to query the registry under HKCU/HKLM Win32/Wow64 software registry keys for a certain install directory.
		/// This mirrors the logic in GetMSBuildPath.bat.
		/// </summary>
		/// <returns></returns>
		[SupportedOSPlatform("windows")]
		static bool TryReadMsBuildInstallPath(string keyRelativePath, string keyName, string msBuildRelativePath, [NotNullWhen(true)] out FileReference? outMsBuildPath)
		{
			string[] keyBasePaths =
			[
				@"HKEY_CURRENT_USER\SOFTWARE\",
				@"HKEY_LOCAL_MACHINE\SOFTWARE\",
				@"HKEY_CURRENT_USER\SOFTWARE\Wow6432Node\",
				@"HKEY_LOCAL_MACHINE\SOFTWARE\Wow6432Node\"
			];

			foreach (string keyBasePath in keyBasePaths)
			{
				string? value = Registry.GetValue(keyBasePath + keyRelativePath, keyName, null) as string;
				if (value != null)
				{
					FileReference msBuildPath = FileReference.Combine(new DirectoryReference(value), msBuildRelativePath);
					if (FileReference.Exists(msBuildPath))
					{
						outMsBuildPath = msBuildPath;
						return true;
					}
				}
			}

			outMsBuildPath = null;
			return false;
		}

		#endregion // Toolchain Private

		private static MicrosoftPlatformSDK SDK => GetSDKForPlatformOrMakeTemp<MicrosoftPlatformSDK>("Win64")!;

		/// <summary>
		/// The default compiler version to be used, if installed. 
		/// </summary>
		static readonly VersionNumberRange[] s_preferredClangVersions = SDK.GetVersionNumberRangeArrayFromConfig("PreferredClangVersions");

		/// <summary>
		/// Tested compiler toolchains that should not be allowed.
		/// </summary>
		static VersionNumberRange[] BannedClangVersions => SDK.GetVersionNumberRangeArrayFromConfig("BannedClangVersions");

		/// <summary>
		/// The minimum supported Clang compiler
		/// </summary>
		static VersionNumber MinimumClangVersion => SDK.GetRequiredVersionNumberFromConfig("MinimumClangVersion");

		/// <summary>
		/// Ranges of tested compiler toolchains to be used, in order of preference. If multiple toolchains in a range are present, the latest version will be preferred.
		/// Note that the numbers here correspond to the installation *folders* rather than precise executable versions.
		/// </summary>
		/// <seealso href="https://learn.microsoft.com/en-us/lifecycle/products/visual-studio-2022"/>
		static VersionNumberRange[] PreferredVisualCppVersions => SDK.GetVersionNumberRangeArrayFromConfig("PreferredVisualCppVersions");

		/// <summary>
		/// Minimum Clang version required for MSVC toolchain versions
		/// </summary>
		static Tuple<VersionNumber, VersionNumber>[] MinimumRequiredClangVersion => [.. SDK.GetVersionNumberRangeArrayFromConfig("MinimumRequiredClangVersion").
			Select(x => new Tuple<VersionNumber, VersionNumber>(x.Min, x.Max))];

		/// <summary>
		/// Tested compiler toolchains that should not be allowed.
		/// </summary>
		static VersionNumberRange[] BannedVisualCppVersions => SDK.GetVersionNumberRangeArrayFromConfig("BannedVisualCppVersions");

		/// <summary>
		/// The minimum supported MSVC compiler
		/// </summary>
		static VersionNumber MinimumVisualCppVersion => SDK.GetRequiredVersionNumberFromConfig("MinimumVisualCppVersion");

		/// <summary>
		/// The default compiler version to be used, if installed. 
		/// https://www.intel.com/content/www/us/en/developer/articles/tool/oneapi-standalone-components.html#dpcpp-cpp
		/// </summary>
		static VersionNumberRange[] PreferredIntelOneApiVersions => SDK.GetVersionNumberRangeArrayFromConfig("PreferredIntelOneApiVersions");

		/// <summary>
		/// The minimum supported Intel compiler
		/// </summary>
		static VersionNumber MinimumIntelOneApiVersion => SDK.GetRequiredVersionNumberFromConfig("MinimumIntelOneApiVersion");

		/// <summary>
		/// The MSVC version to suggest installing when a toolchain is rejected
		/// </summary>
		static VersionNumber SuggestedVisualCppVersion => GetSuggestedVersion(PreferredVisualCppVersions, BannedVisualCppVersions) ?? PreferredVisualCppVersions.Max(x => x.Min)!;

		/// <summary>
		/// The Clang version to suggest installing when a toolchain is rejected
		/// </summary>
		static VersionNumber SuggestedClangVersion => GetSuggestedVersion(s_preferredClangVersions, BannedClangVersions) ?? s_preferredClangVersions.Max(x => x.Min)!;

		/// <summary>
		/// Finds the lowest version in the newest preferred range that is not banned
		/// </summary>
		/// <param name="preferredVersions">Preferred version ranges</param>
		/// <param name="bannedVersions">Banned version ranges</param>
		/// <returns>The version to suggest, or null if every preferred range is entirely banned</returns>
		static VersionNumber? GetSuggestedVersion(VersionNumberRange[] preferredVersions, VersionNumberRange[] bannedVersions)
		{
			foreach (VersionNumberRange preferredRange in preferredVersions.OrderByDescending(x => x.Min))
			{
				VersionNumber version = preferredRange.Min;
				VersionNumberRange? bannedRange;
				while ((bannedRange = bannedVersions.FirstOrDefault(x => x.Contains(version))) != null)
				{
					int[] components = [.. bannedRange.Max.Components];
					components[^1]++;
					version = new VersionNumber(components);
				}

				if (preferredRange.Contains(version))
				{
					return version;
				}
			}
			return null;
		}

		/// <summary>
		/// If a toolchain version is a preferred version
		/// </summary>
		/// <param name="toolchain">The toolchain type</param>
		/// <param name="version">The version number</param>
		/// <returns>If the version is preferred</returns>
		public static bool IsPreferredVersion(WindowsCompiler toolchain, VersionNumber version)
		{
			if (toolchain.IsMSVC())
			{
				return PreferredVisualCppVersions.Any(x => x.Contains(version));
			}
			else if (toolchain.IsIntel())
			{
				return PreferredIntelOneApiVersions.Any(x => x.Contains(version));
			}
			else if (toolchain.IsClang())
			{
				return s_preferredClangVersions.Any(x => x.Contains(version));
			}
			return false;
		}

		/// <summary>
		/// Get the latest preferred toolchain version that is not banned
		/// </summary>
		/// <param name="toolchain">The toolchain type</param>
		/// <returns>The version number</returns>
		public static VersionNumber GetLatestPreferredVersion(WindowsCompiler toolchain)
		{
			if (toolchain.IsMSVC())
			{
				return SuggestedVisualCppVersion;
			}
			else if (toolchain.IsIntel())
			{
				return PreferredIntelOneApiVersions.Max(x => x.Min)!;
			}
			else if (toolchain.IsClang())
			{
				return SuggestedClangVersion;
			}
			return new VersionNumber(0);
		}

		/// <summary>
		/// The minimum supported Clang version for a given MSVC toolchain
		/// </summary>
		/// <param name="vcVersion"></param>
		/// <returns></returns>
		public static VersionNumber GetMinimumClangVersionForVcVersion(VersionNumber vcVersion)
		{
			return MinimumRequiredClangVersion.FirstOrDefault(x => vcVersion >= x.Item1)?.Item2 ?? MinimumClangVersion;
		}

		/// <summary>
		/// The base Clang version for a given Intel toolchain
		/// </summary>
		/// <param name="intelCompilerPath"></param>
		/// <returns></returns>
		public static VersionNumber GetClangVersionForIntelCompiler(FileReference intelCompilerPath)
		{
			FileReference lldPath = FileReference.Combine(intelCompilerPath.Directory, "compiler", "ld.lld.exe");
			if (FileReference.Exists(lldPath))
			{
				FileVersionInfo versionInfo = FileVersionInfo.GetVersionInfo(lldPath.FullName);
				VersionNumber version = new(versionInfo.FileMajorPart, versionInfo.FileMinorPart, versionInfo.FileBuildPart);
				return version;
			}

			return MinimumClangVersion;
		}

		/// <summary>
		/// Whether toolchain errors should be ignored. Enable to ignore banned toolchains when generating projects,
		/// as components such as the recommended toolchain can be installed by opening the generated solution via the .vsconfig file.
		/// If enabled the error will be downgraded to a warning.
		/// </summary>
		public static bool IgnoreToolchainErrors { get; set; } = false;

		#endregion // Toolchain

		#region Dia Sdk

		/// <summary>
		/// Determines the directory containing the MSVC toolchain
		/// </summary>
		/// <param name="compiler">Major version of the compiler to use</param>
		/// <returns>Map of version number to directories</returns>
		public static List<DirectoryReference> FindDiaSdkDirs(WindowsCompiler compiler)
		{
			return s_cachedDiaSdkDirs.GetOrAdd(compiler, _ =>
			{
				List<DirectoryReference> diaSdkDirs = [];

				// VisualStudio and VisualStudio2026 are synonymous, so try both VS2026 and VS2022 if that's specified.
				List<WindowsCompiler> compilersToCheck = compiler == WindowsCompiler.VisualStudio ?
					[WindowsCompiler.VisualStudio2026, WindowsCompiler.VisualStudio2022] :
					[compiler];

				foreach (WindowsCompiler compilerToCheck in compilersToCheck)
				{
					DirectoryReference? platformDir;
					if (TryGetHostPlatformAutoSDKDir(out platformDir))
					{
						string vsDir = "";
						switch (compilerToCheck)
						{
							case WindowsCompiler.VisualStudio2026: vsDir = "VS2026"; break;
							case WindowsCompiler.VisualStudio2022: vsDir = "VS2022"; break;
						}

						if (vsDir.Length != 0)
						{
							DirectoryReference diaSdkDir = DirectoryReference.Combine(platformDir, "Win64", "DIA SDK", vsDir);
							if (IsValidDiaSdkDir(diaSdkDir))
							{
								diaSdkDirs.Add(diaSdkDir);
							}
						}
					}

					List<DirectoryReference> visualStudioDirs = FindVisualStudioInstallations(compilerToCheck, Log.Logger).ConvertAll(x => x.BaseDir);
					foreach (DirectoryReference visualStudioDir in visualStudioDirs)
					{
						DirectoryReference diaSdkDir = DirectoryReference.Combine(visualStudioDir, "DIA SDK");
						if (IsValidDiaSdkDir(diaSdkDir))
						{
							diaSdkDirs.Add(diaSdkDir);
						}
					}
				}
				return diaSdkDirs;
			});
		}

		/// <summary>
		/// Determines if a directory contains a valid DIA SDK
		/// </summary>
		/// <param name="diaSdkDir">The directory to check</param>
		/// <returns>True if it contains a valid DIA SDK</returns>
		static bool IsValidDiaSdkDir(DirectoryReference diaSdkDir)
		{
			return FileReference.Exists(FileReference.Combine(diaSdkDir, "bin", "amd64", "msdia140.dll"));
		}

		#endregion // Dia

		#endregion // Windows Specific SDK 
	}

	/// <summary>
	/// Information about a particular toolchain installation
	/// </summary>
	[DebuggerDisplay("{BaseDir}")]
	internal class ToolChainInstallation
	{
		/// <summary>
		/// The version "family" (ie. the nominal version number of the directory this toolchain is installed to)
		/// </summary>
		public VersionNumber Family { get; }

		/// <summary>
		/// Index into the preferred version range
		/// </summary>
		public int FamilyRank { get; }

		/// <summary>
		/// The actual version number of this toolchain
		/// </summary>
		public VersionNumber Version { get; }

		/// <summary>
		/// The host architecture of this ToolChainInstallation (multiple ToolChainInstallation instances may be created, one per host architecture).
		/// </summary>
		public UnrealArch HostArchitecture { get; }

		/// <summary>
		/// The release channel of this toolchain
		/// </summary>
		public WindowsCompilerChannel ReleaseChannel { get; }

		/// <summary>
		/// The architecture of this ToolChainInstallation (multiple ToolChainInstallation instances may be created, one per architecture).
		/// </summary>
		public UnrealArch Architecture { get; }

		/// <summary>
		/// Reason for this toolchain not being compatible
		/// </summary>
		public string? Error { get; }

		/// <summary>
		/// Base directory for the toolchain
		/// </summary>
		public DirectoryReference BaseDir { get; }

		/// <summary>
		/// Base directory for the redistributable components
		/// </summary>
		public DirectoryReference? RedistDir { get; }

		/// <summary>
		/// Whether this toolchain comes from AutoSDK.
		/// </summary>
		public bool IsAutoSdk { get; }

		/// <summary>
		/// Constructor
		/// </summary>
		/// <param name="family"></param>
		/// <param name="familyRank"></param>
		/// <param name="version"></param>
		/// <param name="hostArchitecture">The architecture of the binaries in this toolchain</param>
		/// <param name="releaseChannel">The release channel of this toolchain</param>
		/// <param name="architecture">The target architecture this toolchain can compile</param>
		/// <param name="error"></param>
		/// <param name="baseDir">Base directory for the toolchain</param>
		/// <param name="redistDir">Optional directory for redistributable components (DLLs etc)</param>
		/// <param name="isAutoSdk">Whether this toolchain comes from AutoSDK</param>
		public ToolChainInstallation(VersionNumber family, int familyRank, VersionNumber version, UnrealArch hostArchitecture, WindowsCompilerChannel releaseChannel, UnrealArch architecture, string? error, DirectoryReference baseDir, DirectoryReference? redistDir, bool isAutoSdk)
		{
			Family = family;
			FamilyRank = familyRank;
			Version = version;
			HostArchitecture = hostArchitecture;
			ReleaseChannel = releaseChannel;
			Architecture = architecture;
			Error = error;
			BaseDir = baseDir;
			RedistDir = redistDir;
			IsAutoSdk = isAutoSdk;
		}
	}
}
