// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.Diagnostics.CodeAnalysis;
using System.Reflection;
using System.Text;
using EpicGames.Core;
using Microsoft.Extensions.Logging;
using UnrealBuildBase;
using static UnrealBuildTool.DataDrivenPlatformInfo;

namespace UnrealBuildTool
{
	/// <summary>
	/// Enum for the different ways a platform can support multiple architectures within UnrealBuildTool
	/// </summary>
	public enum UnrealArchitectureMode
	{
		/// <summary>
		/// This platform only supports a single architecture (consoles, etc)
		/// </summary>
		SingleArchitecture,

		/// <summary>
		/// This platform needs separate targets per architecture (compiling for multiple will compile two entirely separate set of source/exectuable/intermediates)
		/// </summary>
		OneTargetPerArchitecture,

		/// <summary>
		/// This will create a single target, but compile each source file separately
		/// </summary>
		SingleTargetCompileSeparately,

		/// <summary>
		/// This will create a single target, but compile each source file and link the executable separately - but then packaged together into one final output
		/// </summary>
		SingleTargetLinkSeparately,
	}

	/// <summary>
	/// Full architecture configuation information for a platform. Can be found by platform with UnrealArchitectureConfig.ForPlatform(), or UEBuildPlatform.ArchitectureConfig
	/// </summary>
	public class UnrealArchitectureConfig
	{
		/// <summary>
		/// Get the architecture configuration object for a given platform
		/// </summary>
		/// <param name="platform"></param>
		/// <returns></returns>
		public static UnrealArchitectureConfig ForPlatform(UnrealTargetPlatform platform)
		{
			return UEBuildPlatform.GetBuildPlatform(platform).ArchitectureConfig;
		}

		/// <summary>
		/// Get all known ArchitectureConfig objects
		/// </summary>
		/// <returns></returns>
		public static IEnumerable<UnrealArchitectureConfig> AllConfigs()
		{
			// return ArchConfigs for platforms that have a BuildPlatform (which is where the Configs are stored)
			return UnrealTargetPlatform.GetValidPlatforms().Where(x => UEBuildPlatform.TryGetBuildPlatform(x, out _)).Select(x => UEBuildPlatform.GetBuildPlatform(x).ArchitectureConfig);
		}

		/// <summary>
		/// The multi-architecture mode for this platform (potentially single-architecture)
		/// </summary>
		public UnrealArchitectureMode Mode { get; }

		/// <summary>
		/// The set of all architecture this platform supports. Any platform specified on the UBT commandline not in this list will be an error
		/// </summary>
		public UnrealArchitectures AllSupportedArchitectures { get; }

		/// <summary>
		/// This determines what architecture(s) to compile/package when no architeecture is specified on the commandline
		/// </summary>
		/// <param name="projectFile"></param>
		/// <param name="targetName"></param>
		/// <returns></returns>
		public virtual UnrealArchitectures ActiveArchitectures(FileReference? projectFile, string? targetName)
		{
			if (Mode != UnrealArchitectureMode.SingleArchitecture || AllSupportedArchitectures.bIsMultiArch)
			{
				throw new BuildException("Platforms that support multiple platforms are expected to override ActiveArchitectures in a platform-specifiec UnraelArchitectureConfig subclass");
			}
			return AllSupportedArchitectures;
		}

		/// <summary>
		/// Like ProjectSupportedArchitectures, except when building in distribution mode. Defaults to ActiveArchitectures
		/// </summary>
		/// <param name="projectFile"></param>
		/// <param name="targetName"></param>
		/// <returns></returns>
		public virtual UnrealArchitectures DistributionArchitectures(FileReference? projectFile, string? targetName)
		{
			return ActiveArchitectures(projectFile, targetName);
		}

		/// <summary>
		/// Returns the set all architectures potentially supported by this project. Can be used by project file gnenerators to restrict IDE architecture options
		/// Defaults to AllSupportedArchitectures
		/// </summary>
		/// <param name="projectFile"></param>
		/// <param name="targetName"></param>
		/// <returns></returns>
		public virtual UnrealArchitectures ProjectSupportedArchitectures(FileReference? projectFile, string? targetName)
		{
			return AllSupportedArchitectures;
		}

		/// <summary>
		/// Returns if architecture name should be used when making intermediate directories, per-architecture filenames, etc
		/// It is virtual, so a platform can choose to skip architecture name for one platform, but not another 
		/// </summary>
		/// <returns></returns>
		public virtual bool RequiresArchitectureFilenames(UnrealArchitectures architectures)
		{
			// @todo: this needs to also have directory vs file (we may need directory names but not filenames in the case of Single-target multi-arch)
			return Mode == UnrealArchitectureMode.OneTargetPerArchitecture;
		}

		/// <summary>
		/// Convert user specified architecture strings to what the platform wants
		/// </summary>
		/// <param name="architecture"></param>
		/// <returns></returns>
		public virtual string ConvertToReadableArchitecture(UnrealArch architecture)
		{
			return architecture.ToString();
		}

		/// <summary>
		/// Get name for architecture-specific directories (can be shorter than architecture name itself)
		/// </summary>
		public virtual string GetFolderNameForArchitecture(UnrealArch architecture)
		{
			// by default, use the architecture name
			return architecture.ToString();
		}

		/// <summary>
		/// Get name for architecture-specific directories (can be shorter than architecture name itself)
		/// </summary>
		public virtual string GetFolderNameForArchitectures(UnrealArchitectures architectures)
		{
			// by default, use the architecture names combined with +
			return architectures.GetFolderNameForPlatform(this);
		}

		/// <summary>
		/// Returns the architecture of the currently running OS (only used for desktop platforms, so will throw an exception in the general case)
		/// </summary>
		/// <returns></returns>
		public virtual UnrealArch GetHostArchitecture()
		{
			if (AllSupportedArchitectures.bIsMultiArch)
			{
				throw new BuildException($"Asking for Host architecture from {GetType()} which supports multiple architectures, but did not override GetHostArchitecture()");
			}

			return AllSupportedArchitectures.SingleArchitecture;
		}

		/// <summary>
		/// Simple constructor for platforms with a single architecture
		/// </summary>
		/// <param name="singleArchitecture"></param>
		public UnrealArchitectureConfig(UnrealArch singleArchitecture)
		{
			Mode = UnrealArchitectureMode.SingleArchitecture;
			AllSupportedArchitectures = new UnrealArchitectures(singleArchitecture);
		}

		/// <summary>
		/// Full constructor for platforms that support multiple architectures
		/// </summary>
		/// <param name="mode"></param>
		/// <param name="supportedArchitectures"></param>
		protected UnrealArchitectureConfig(UnrealArchitectureMode mode, IEnumerable<UnrealArch> supportedArchitectures)
		{
			Mode = mode;
			AllSupportedArchitectures = new UnrealArchitectures([.. supportedArchitectures]);
		}
	}

	abstract class UEBuildPlatform
	{
		private static readonly Dictionary<UnrealTargetPlatform, UEBuildPlatform> s_buildPlatformDictionary = [];

		// a mapping of a group to the platforms in the group (ie, Microsoft contains Win32 and Win64)
		static readonly Dictionary<UnrealPlatformGroup, List<UnrealTargetPlatform>> s_platformGroupDictionary = [];

		/// <summary>
		/// The corresponding target platform enum
		/// </summary>
		public readonly UnrealTargetPlatform Platform;

		/// <summary>
		/// The configuration about the architecture(s) this platform supports
		/// </summary>
		public readonly UnrealArchitectureConfig ArchitectureConfig;

		/// <summary>
		/// Logger for this platform
		/// </summary>
		protected readonly ILogger Logger;

		/// <summary>
		/// All the platform folder names
		/// </summary>
		private static string[]? s_cachedPlatformFolderNames;

		/// <summary>
		/// Cached copy of the list of folders to include for this platform
		/// </summary>
		private IReadOnlySet<string>? _cachedIncludedFolderNames;

		/// <summary>
		/// Cached copy of the list of folders to exclude for this platform
		/// </summary>
		private IReadOnlySet<string>? _cachedExcludedFolderNames;

		/// <summary>
		/// Constructor.
		/// </summary>
		/// <param name="inPlatform">The enum value for this platform</param>
		/// <param name="sdk">The SDK management object for this platform</param>
		/// <param name="architectureConfig">THe architecture configuraton for this platform. This is returned by UnrealArchitectureConfig.ForPlatform()</param>
		/// <param name="inLogger">Logger for output</param>
		public UEBuildPlatform(UnrealTargetPlatform inPlatform, UEBuildPlatformSDK sdk, UnrealArchitectureConfig architectureConfig, ILogger inLogger)
		{
			Platform = inPlatform;
			Logger = inLogger;
			ArchitectureConfig = architectureConfig;

			// check DDPI to see if the platform is enabled on this host platform
			string iniPlatformName = ConfigHierarchy.GetIniPlatformName(Platform);
			bool isEnabled = false;
			ConfigDataDrivenPlatformInfo? ddpi = DataDrivenPlatformInfo.GetDataDrivenInfoForPlatform(iniPlatformName);
			if (ddpi != null)
			{
				isEnabled = ddpi.IsEnabled;
			}

			UnrealPlatformGroup confidentialGroup = ddpi?.IsConfidential == true ? UnrealPlatformGroup.Confidential : UnrealPlatformGroup.NonConfidential;
			if (!Platform.IsInGroup(confidentialGroup))
			{
				RegisterPlatformWithGroup(Platform, confidentialGroup);
			}

			// set up the SDK if the platform is enabled
			UEBuildPlatformSDK.RegisterSDKForPlatform(sdk, Platform.ToString(), isEnabled);
			if (isEnabled)
			{
				sdk.ManageAndValidateSDK();
			}
		}

		private static readonly string[] s_uatProjectParams = ["-project=", "-scriptsforproject="];
		private static void InitializePerPlatformSDKs(string[] args, bool argumentsAreForUBT, ILogger logger)
		{
			// Before we setup AutoSDK, we check to see if any projects need to override the Main version so that AutoSDK
			// will set up an alternate SDK
		
			Dictionary<string, string> platformToVersionMap = [];

			IEnumerable<FileReference?> projectFiles;

			if (argumentsAreForUBT == false)
			{
				projectFiles = args
						// find arguments that start with one of the hard-coded parameters
						.Where(x => s_uatProjectParams.Any(y => x.StartsWith(y, StringComparison.OrdinalIgnoreCase)))
						// treat the part after the = as a path to a uproject, and ask the NativeProjects class to find a .uproject
						.Select(x => NativeProjectsBase.FindProjectFile(x.Substring(x.IndexOf('=', StringComparison.Ordinal) + 1), logger))
						// only use existant projects
						.Where(x => x != null && FileReference.Exists(x));
			}
			else
			{
				CommandLineArguments commandLine = new(args);
				BuildConfiguration buildConfiguration = new();
				XmlConfig.ApplyTo(buildConfiguration);
				commandLine.ApplyTo(buildConfiguration);

				// get the project files for all targets - we allow null uproject files which means to use the defaults
				// (same as a uproject that has no override SDK versions set)
				projectFiles = TargetDescriptor.ParseCommandLineForProjects(commandLine, logger);
			}

			UEBuildPlatformSDK.InitializePerProjectSDKVersions(projectFiles.OfType<FileReference>());

			// clear the cache used for auto-switching to the best manually-installed SDK
			UEBuildPlatformSDK.ClearManualSDKEnvVarCache();
		}

		/// <summary>
		/// Finds all the UEBuildPlatformFactory types in this assembly and uses them to register all the available platforms, and uses a UBT commandline to check for per-project SDKs
		/// </summary>
		/// <param name="includeNonInstalledPlatforms">Whether to register platforms that are not installed</param>
		/// <param name="hostPlatformOnly">Only register the host platform</param>
		/// <param name="argumentsForPerPlatform">Commandline args to look through for finding uprojects, to look up per-project SDK versions</param>
		/// <param name="ubtModeType">The UBT mode (usually Build, but </param>
		/// <param name="logger">Logger for output</param>
		internal static void RegisterPlatforms(bool includeNonInstalledPlatforms, bool hostPlatformOnly, Type ubtModeType, string[] argumentsForPerPlatform, ILogger logger)
		{
			bool useTargetTripleParams = false;
			// @todo : add a ToolModeOptions.UseTargetTripleCommandLine or something
			if (ubtModeType.Name == "BuildMode")
			{
				useTargetTripleParams = true;
			}
			RegisterPlatforms(includeNonInstalledPlatforms, hostPlatformOnly, argumentsForPerPlatform, argumentsAreForUBT: useTargetTripleParams, logger);
		}

		/// <summary>
		/// Finds all the UEBuildPlatformFactory types in this assembly and uses them to register all the available platforms, and uses a UAT commandline to check for per-project SDKs
		/// </summary>
		/// <param name="includeNonInstalledPlatforms">Whether to register platforms that are not installed</param>
		/// <param name="hostPlatformOnly">Only register the host platform</param>
		/// <param name="argumentsForPerPlatform">Commandline args to look through for finding uprojects, to look up per-project SDK versions</param>
		/// <param name="logger">Logger for output</param>
		internal static void RegisterPlatforms(bool includeNonInstalledPlatforms, bool hostPlatformOnly, string[] argumentsForPerPlatform, ILogger logger)
		{
			RegisterPlatforms(includeNonInstalledPlatforms, hostPlatformOnly, argumentsForPerPlatform, argumentsAreForUBT: false, logger);
		}

		private static void RegisterPlatforms(bool includeNonInstalledPlatforms, bool hostPlatformOnly, string[] argumentsForPerPlatform, bool argumentsAreForUBT, ILogger logger)
		{
			// Initialize the installed platform info
			using (UbtTracer.StartActiveSpan("Initializing InstalledPlatformInfo"))
			{
				InstalledPlatformInfo.Initialize();
			}

			using (UbtTracer.StartActiveSpan("Initializing PerPlatformSDKs"))
			{
				InitializePerPlatformSDKs(argumentsForPerPlatform, argumentsAreForUBT, logger);
			}

			// Find and register all tool chains and build platforms that are present
			Type[] allTypes;
			using (UbtTracer.StartActiveSpan("Querying types"))
			{
				allTypes = Assembly.GetExecutingAssembly().GetTypes();
			}

			// register all build platforms first, since they implement SDK-switching logic that can set environment variables
			foreach (Type checkType in allTypes)
			{
				if (checkType.IsClass && !checkType.IsAbstract)
				{
					if (checkType.IsSubclassOf(typeof(UEBuildPlatformFactory)))
					{
						logger.LogDebug("    Registering build platform: {Platform}", checkType.ToString());
						using (UbtTracer.StartActiveSpan(checkType.Name))
						{
							UEBuildPlatformFactory tempInst = (UEBuildPlatformFactory)Activator.CreateInstance(checkType)!;

							if (hostPlatformOnly && tempInst.TargetPlatform != BuildHostPlatform.Current.Platform)
							{
								continue;
							}

							// We need all platforms to be registered when we run -validateplatform command to check SDK status of each
							if (includeNonInstalledPlatforms || InstalledPlatformInfo.IsValidPlatform(tempInst.TargetPlatform))
							{
								tempInst.RegisterBuildPlatforms(logger);
							}
						}
					}
				}
			}
		}

		/// <summary>
		/// Gets an array of all platform folder names
		/// </summary>
		/// <returns>Array of platform folders</returns>
		public static string[] GetPlatformFolderNames()
		{
			if (s_cachedPlatformFolderNames == null)
			{
				List<string> platformFolderNames =
				[
					// Find all the platform folders to exclude from the list of precompiled modules
					.. UnrealTargetPlatform.GetValidPlatformNames(),

					// Also exclude all the platform groups that this platform is not a part of
					.. UnrealPlatformGroup.GetValidGroupNames(),
				];

				// Save off the list as an array
				s_cachedPlatformFolderNames = [.. platformFolderNames];
			}
			return s_cachedPlatformFolderNames;
		}

		/// <summary>
		/// Finds a list of folder names to include when building for this platform
		/// </summary>
		public IReadOnlySet<string> GetIncludedFolderNames()
		{
			if (_cachedIncludedFolderNames == null)
			{
				HashSet<string> names = new(DirectoryReference.Comparer);

				names.Add(Platform.ToString());
				foreach (UnrealPlatformGroup group in UEBuildPlatform.GetPlatformGroups(Platform))
				{
					names.Add(group.ToString());
				}

				_cachedIncludedFolderNames = names;
			}
			return _cachedIncludedFolderNames;
		}

		/// <summary>
		/// Finds a list of folder names to exclude when building for this platform
		/// </summary>
		public IReadOnlySet<string> GetExcludedFolderNames()
		{
			_cachedExcludedFolderNames ??= new HashSet<string>(GetPlatformFolderNames().Except(GetIncludedFolderNames()), DirectoryReference.Comparer);
			return _cachedExcludedFolderNames;
		}

		/// <summary>
		/// Whether the required external SDKs are installed for this platform. Could be either a manual install or an AutoSDK.
		/// </summary>
		public SDKStatus HasRequiredSDKsInstalled()
		{
			UEBuildPlatformSDK? sdk = UEBuildPlatform.GetSDK(Platform);
			if (sdk == null || !sdk.IsSdkAllowedOnHost)
			{
				return SDKStatus.Invalid;
			}
			return sdk.HasRequiredSDKsInstalled();
		}

		/// <summary>
		/// Whether this platform requires specific Visual Studio version.
		/// </summary>
		public virtual VCProjectFileFormat GetRequiredVisualStudioVersion()
		{
			return VCProjectFileFormat.Default;
		}

		/// <summary>
		/// The version required to support Visual Studio
		/// </summary>
		public virtual Version GetVersionRequiredForVisualStudio(VCProjectFileFormat format)
		{
			return new Version();
		}

		/// <summary>
		/// Toolchain directories this platform can offer to a UBA helper that cannot run the host's own binaries.
		/// </summary>
		public virtual IEnumerable<EpicGames.UBA.CrossArchitecturePath> GetCrossArchitectureToolchainPaths()
		{
			return [];
		}

		/// <summary>
		/// Gets all the registered platforms
		/// </summary>
		/// <returns>Sequence of registered platforms</returns>
		public static IEnumerable<UnrealTargetPlatform> GetRegisteredPlatforms()
		{
			return s_buildPlatformDictionary.Keys;
		}

		/// <summary>
		/// Searches a directory tree for build products to be cleaned.
		/// </summary>
		/// <param name="baseDir">The directory to search</param>
		/// <param name="namePrefixes">Target or application names that may appear at the start of the build product name (eg. "UnrealEditor", "ShooterGameEditor")</param>
		/// <param name="nameSuffixes">Suffixes which may appear at the end of the build product name</param>
		/// <param name="filesToClean">List to receive a list of files to be cleaned</param>
		/// <param name="directoriesToClean">List to receive a list of directories to be cleaned</param>
		public void FindBuildProductsToClean(DirectoryReference baseDir, string[] namePrefixes, string[] nameSuffixes, List<FileReference> filesToClean, List<DirectoryReference> directoriesToClean)
		{
			foreach (FileReference file in DirectoryReference.EnumerateFiles(baseDir))
			{
				string fileName = file.GetFileName();
				if (IsDefaultBuildProduct(fileName, namePrefixes, nameSuffixes) || IsBuildProduct(fileName, namePrefixes, nameSuffixes))
				{
					filesToClean.Add(file);
				}
			}
			foreach (DirectoryReference subDir in DirectoryReference.EnumerateDirectories(baseDir))
			{
				string subDirName = subDir.GetDirectoryName();
				if (IsBuildProduct(subDirName, namePrefixes, nameSuffixes))
				{
					directoriesToClean.Add(subDir);
				}
				else
				{
					FindBuildProductsToClean(subDir, namePrefixes, nameSuffixes, filesToClean, directoriesToClean);
				}
			}
		}

		/// <summary>
		/// Enumerates any additional directories needed to clean this target
		/// </summary>
		/// <param name="target">The target to clean</param>
		/// <param name="filesToDelete">Receives a list of files to be removed</param>
		/// <param name="directoriesToDelete">Receives a list of directories to be removed</param>
		public virtual void FindAdditionalBuildProductsToClean(ReadOnlyTargetRules target, List<FileReference> filesToDelete, List<DirectoryReference> directoriesToDelete)
		{
		}

		/// <summary>
		/// Determines if a filename is a default UBT build product
		/// </summary>
		/// <param name="fileName">The name to check</param>
		/// <param name="namePrefixes">Target or application names that may appear at the start of the build product name (eg. "UnrealEditor", "ShooterGameEditor")</param>
		/// <param name="nameSuffixes">Suffixes which may appear at the end of the build product name</param>
		/// <returns>True if the substring matches the name of a build product, false otherwise</returns>
		public static bool IsDefaultBuildProduct(string fileName, string[] namePrefixes, string[] nameSuffixes)
		{
			return UEBuildPlatform.IsBuildProductName(fileName, namePrefixes, nameSuffixes, ".target")
				|| UEBuildPlatform.IsBuildProductName(fileName, namePrefixes, nameSuffixes, ".modules")
				|| UEBuildPlatform.IsBuildProductName(fileName, namePrefixes, nameSuffixes, ".uclasses")
				|| UEBuildPlatform.IsBuildProductName(fileName, namePrefixes, nameSuffixes, ".version");
		}

		/// <summary>
		/// Determines if the given name is a build product for a target.
		/// </summary>
		/// <param name="fileName">The name to check</param>
		/// <param name="namePrefixes">Target or application names that may appear at the start of the build product name (eg. "UnrealEditor", "ShooterGameEditor")</param>
		/// <param name="nameSuffixes">Suffixes which may appear at the end of the build product name</param>
		/// <returns>True if the string matches the name of a build product, false otherwise</returns>
		public abstract bool IsBuildProduct(string fileName, string[] namePrefixes, string[] nameSuffixes);

		/// <summary>
		/// Determines if a string is in the canonical name of a UE build product, with a specific extension (eg. "UnrealEditor-Win64-Debug.exe" or "UnrealEditor-ModuleName-Win64-Debug.dll"). 
		/// </summary>
		/// <param name="fileName">The file name to check</param>
		/// <param name="namePrefixes">Target or application names that may appear at the start of the build product name (eg. "UnrealEditor", "ShooterGameEditor")</param>
		/// <param name="nameSuffixes">Suffixes which may appear at the end of the build product name</param>
		/// <param name="extension">The extension to check for</param>
		/// <returns>True if the string matches the name of a build product, false otherwise</returns>
		public static bool IsBuildProductName(string fileName, string[] namePrefixes, string[] nameSuffixes, string extension)
		{
			return IsBuildProductName(fileName, 0, fileName.Length, namePrefixes, nameSuffixes, extension);
		}

		/// <summary>
		/// Determines if a substring is in the canonical name of a UE build product, with a specific extension (eg. "UnrealEditor-Win64-Debug.exe" or "UnrealEditor-ModuleName-Win64-Debug.dll"). 
		/// </summary>
		/// <param name="fileName">The name to check</param>
		/// <param name="index">Index of the first character to be checked</param>
		/// <param name="count">Number of characters of the substring to check</param>
		/// <param name="namePrefixes">Target or application names that may appear at the start of the build product name (eg. "UnrealEditor", "ShooterGameEditor")</param>
		/// <param name="nameSuffixes">Suffixes which may appear at the end of the build product name</param>
		/// <param name="extension">The extension to check for</param>
		/// <returns>True if the substring matches the name of a build product, false otherwise</returns>
		public static bool IsBuildProductName(string fileName, int index, int count, string[] namePrefixes, string[] nameSuffixes, string extension)
		{
			// Check if the extension matches, and forward on to the next IsBuildProductName() overload without it if it does.
			if (count > extension.Length && String.Compare(fileName, index + count - extension.Length, extension, 0, extension.Length, StringComparison.OrdinalIgnoreCase) == 0)
			{
				return IsBuildProductName(fileName, index, count - extension.Length, namePrefixes, nameSuffixes);
			}
			return false;
		}

		/// <summary>
		/// Determines if a substring is in the canonical name of a UE build product, excluding extension or other decoration (eg. "UnrealEditor-Win64-Debug" or "UnrealEditor-ModuleName-Win64-Debug"). 
		/// </summary>
		/// <param name="fileName">The name to check</param>
		/// <param name="index">Index of the first character to be checked</param>
		/// <param name="count">Number of characters of the substring to check</param>
		/// <param name="namePrefixes">Target or application names that may appear at the start of the build product name (eg. "UnrealEditor", "ShooterGameEditor")</param>
		/// <param name="nameSuffixes">Suffixes which may appear at the end of the build product name</param>
		/// <returns>True if the substring matches the name of a build product, false otherwise</returns>
		public static bool IsBuildProductName(string fileName, int index, int count, string[] namePrefixes, string[] nameSuffixes)
		{
			foreach (string namePrefix in namePrefixes)
			{
				if (count >= namePrefix.Length && String.Compare(fileName, index, namePrefix, 0, namePrefix.Length, StringComparison.OrdinalIgnoreCase) == 0)
				{
					int minIdx = index + namePrefix.Length;
					foreach (string nameSuffix in nameSuffixes)
					{
						int maxIdx = index + count - nameSuffix.Length;
						if (maxIdx >= minIdx && String.Compare(fileName, maxIdx, nameSuffix, 0, nameSuffix.Length, StringComparison.OrdinalIgnoreCase) == 0)
						{
							if (minIdx < maxIdx && fileName[minIdx] == '-')
							{
								minIdx++;
								while (minIdx < maxIdx && fileName[minIdx] != '-' && fileName[minIdx] != '.')
								{
									minIdx++;
								}
							}
							if (minIdx == maxIdx)
							{
								return true;
							}
						}
					}
				}
			}
			return false;
		}

		public virtual void PostBuildSync(UEBuildTarget target)
		{
		}

		/// <summary>
		/// Get the bundle directory for the shared link environment
		/// </summary>
		/// <param name="rules">The target rules</param>
		/// <param name="outputFiles">List of executable output files</param>
		/// <returns>Path to the bundle directory</returns>
		public virtual DirectoryReference? GetBundleDirectory(ReadOnlyTargetRules rules, List<FileReference> outputFiles)
		{
			return null;
		}

		/// <summary>
		/// Determines whether a given platform is available
		/// </summary>
		/// <param name="platform">The platform to check for</param>
		/// <param name="ignoreSDKCheck">Ignore the sdks presence when checking for platform availablity (many platforms can be cooked as a target platform without requiring sdk)</param>
		/// <returns>True if it's available, false otherwise</returns>
		public static bool IsPlatformAvailable(UnrealTargetPlatform platform, bool ignoreSDKCheck = false)
		{
			return s_buildPlatformDictionary.ContainsKey(platform) && (ignoreSDKCheck || s_buildPlatformDictionary[platform].HasRequiredSDKsInstalled() == SDKStatus.Valid);
		}

		/// <summary>
		/// Determines whether a given platform is available in the context of a particular Taget
		/// </summary>
		/// <param name="platform">The platform to check for</param>
		/// <param name="target">A Target object that may further restrict available platforms</param>
		/// <param name="ignoreSDKCheck">Ignore the sdks presence when checking for platform availablity (many platforms can be cooked as a target platform without requiring sdk)</param>
		/// <returns>True if it's available, false otherwise</returns>
		public static bool IsPlatformAvailableForTarget(UnrealTargetPlatform platform, ReadOnlyTargetRules target, bool ignoreSDKCheck = false)
		{
			return IsPlatformAvailable(platform, ignoreSDKCheck) && target.IsPlatformOptedIn(platform);
		}

		/// <summary>
		/// Returns a detailed reason string explaining why a platform is not available to build.
		/// </summary>
		public static string GetPlatformUnavailableReason(UnrealTargetPlatform platform)
		{
			if (!s_buildPlatformDictionary.ContainsKey(platform))
			{
				return $"Platform {platform} is not registered. Check that the necessary platform support files exist (DataDrivenPlatformInfo.ini, SDK.json, etc).";
			}

			UEBuildPlatformSDK? sdk = UEBuildPlatformSDK.GetSDKForPlatform(platform.ToString());
			if (sdk == null)
			{
				return $"Platform {platform} is not a valid platform to build. No SDK is registered for this platform.";
			}

			StringBuilder message = new();
			message.AppendLine($"Platform {platform} is not a valid platform to build. SDK validation failed:");

			SDKCollection sdkInfo = sdk.GetAllSDKInfo();
			foreach (SDKDescriptor desc in sdkInfo.Sdks)
			{
				if (desc.Validity == SDKStatus.Valid)
				{
					continue;
				}

				string displayName = desc.Name;
				string locationHint = "";

				if (String.Equals(desc.Name, "AutoSdk", StringComparison.OrdinalIgnoreCase))
				{
					displayName = "AutoSDK";
					if (UEBuildPlatformSDK.TryGetHostPlatformAutoSDKDir(out DirectoryReference? hostAutoSdkDir))
					{
						locationHint = $" at {DirectoryReference.Combine(hostAutoSdkDir, sdk.GetAutoSDKPlatformName())}";
					}
					else if (ReadOnlyBuildVersion.Current.IsLicenseeVersion
						|| !DirectoryReference.Exists(DirectoryReference.Combine(UnrealBuildBase.Unreal.EngineDirectory, "Restricted", "NotForLicensees")))
					{
						// Licensees don't use AutoSDK -- skip to avoid confusion about UE_SDKS_ROOT.
						continue;
					}
					else
					{
						locationHint = " (UE_SDKS_ROOT is not set)";
					}
				}

				if (desc.Current != null)
				{
					message.AppendLine($"  {displayName}: found version {desc.Current}{locationHint}, required version {desc.Min}.");
				}
				else
				{
					string required = desc.Min != null ? $" Required version {desc.Min}." : "";
					message.AppendLine($"  {displayName}: not found{locationHint}.{required}");
				}
			}

			string? help = sdk.GetMissingSDKHelp();
			if (help != null)
			{
				message.AppendLine(help);
			}

			return message.ToString().TrimEnd();
		}

		/// <summary>
		/// Register the given platforms UEBuildPlatform instance
		/// </summary>
		/// <param name="inBuildPlatform"> The UEBuildPlatform instance to use for the InPlatform</param>
		/// <param name="logger">Logger for output</param>
		public static void RegisterBuildPlatform(UEBuildPlatform inBuildPlatform, ILogger logger)
		{
			logger.LogDebug("        Registering build platform: {Platform} - buildable: {Buildable}", inBuildPlatform.Platform, inBuildPlatform.HasRequiredSDKsInstalled() == SDKStatus.Valid);

			if (s_buildPlatformDictionary.ContainsKey(inBuildPlatform.Platform) == true)
			{
				logger.LogWarning("RegisterBuildPlatform Warning: Registering build platform {Platform} for {ForPlatform} when it is already set to {CurPlatform}",
					inBuildPlatform.ToString(), inBuildPlatform.Platform.ToString(), s_buildPlatformDictionary[inBuildPlatform.Platform].ToString());
				s_buildPlatformDictionary[inBuildPlatform.Platform] = inBuildPlatform;
			}
			else
			{
				s_buildPlatformDictionary.Add(inBuildPlatform.Platform, inBuildPlatform);
			}
		}

		/// <summary>
		/// Assign a platform as a member of the given group
		/// </summary>
		public static void RegisterPlatformWithGroup(UnrealTargetPlatform inPlatform, UnrealPlatformGroup inGroup)
		{
			// find or add the list of groups for this platform
			List<UnrealTargetPlatform>? platforms;
			if (!s_platformGroupDictionary.TryGetValue(inGroup, out platforms))
			{
				platforms = [];
				s_platformGroupDictionary.Add(inGroup, platforms);
			}
			platforms.Add(inPlatform);
		}

		/// <summary>
		/// Retrieve the list of platforms in this group (if any)
		/// </summary>
		public static List<UnrealTargetPlatform> GetPlatformsInGroup(UnrealPlatformGroup inGroup)
		{
			List<UnrealTargetPlatform>? platformList;
			if (!s_platformGroupDictionary.TryGetValue(inGroup, out platformList))
			{
				platformList = [];
			}
			return platformList;
		}

		/// <summary>
		/// Enumerates all the platform groups for a given platform
		/// </summary>
		/// <param name="platform">The platform to look for</param>
		/// <returns>List of platform groups that this platform is a member of</returns>
		public static IEnumerable<UnrealPlatformGroup> GetPlatformGroups(UnrealTargetPlatform platform)
		{
			// Avoid allocations by using yield (one allocation for enumerable still created)
			foreach (KeyValuePair<UnrealPlatformGroup, List<UnrealTargetPlatform>> kvp in s_platformGroupDictionary)
			{
				if (kvp.Value.Contains(platform))
				{
					yield return kvp.Key;
				}
			}
		}

		/// <summary>
		/// Retrieve the IUEBuildPlatform instance for the given TargetPlatform
		/// </summary>
		/// <param name="inPlatform">  The UnrealTargetPlatform being built</param>
		/// <returns>UEBuildPlatform  The instance of the build platform</returns>
		public static UEBuildPlatform GetBuildPlatform(UnrealTargetPlatform inPlatform)
		{
			UEBuildPlatform? platform;
			if (!TryGetBuildPlatform(inPlatform, out platform))
			{
				throw new BuildException("GetBuildPlatform: No BuildPlatform found for {0}", inPlatform.ToString());
			}
			return platform;
		}

		/// <summary>
		/// Retrieve the IUEBuildPlatform instance for the given TargetPlatform
		/// </summary>
		/// <param name="inPlatform">  The UnrealTargetPlatform being built</param>
		/// <param name="platform"></param>
		/// <returns>UEBuildPlatform  The instance of the build platform</returns>
		public static bool TryGetBuildPlatform(UnrealTargetPlatform inPlatform, [NotNullWhen(true)] out UEBuildPlatform? platform)
		{
			return s_buildPlatformDictionary.TryGetValue(inPlatform, out platform);
		}

		/// <summary>
		/// Allow all registered build platforms to modify the newly created module
		/// passed in for the given platform.
		/// This is not required - but allows for hiding details of a particular platform.
		/// </summary>
		/// <param name="moduleName">The name of the module</param>
		/// <param name="rules">The module rules</param>
		/// <param name="target">The target being build</param>
		public static void PlatformModifyHostModuleRules(string moduleName, ModuleRules rules, ReadOnlyTargetRules target)
		{
			foreach (KeyValuePair<UnrealTargetPlatform, UEBuildPlatform> platformEntry in s_buildPlatformDictionary)
			{
				platformEntry.Value.ModifyModuleRulesForOtherPlatform(moduleName, rules, target);
			}
		}

		/// <summary>
		/// Returns the delimiter used to separate paths in the PATH environment variable for the platform we are executing on.
		/// </summary>
		[Obsolete("Deprecated in UE5.8. Replace with System.IO.Path.PathSeparator")]
		public static string GetPathVarDelimiter()
		{
			return Path.PathSeparator.ToString();
		}

		/// <summary>
		/// Gets the platform name that should be used.
		/// </summary>
		public virtual string GetPlatformName()
		{
			return Platform.ToString();
		}

		/// <summary>
		/// If this platform can be compiled with XGE
		/// </summary>
		public virtual bool CanUseXGE()
		{
			return true;
		}

		/// <summary>
		/// Whether import libraries/stubs should be created separately ahead of time for all binaries,
		/// to avoid link bottlenecks. When false, only binaries containing modules with circular references
		/// get separate import libraries.
		/// </summary>
		public virtual bool ShouldCreateImportLibrariesSeparately()
		{
			return false;
		}

		/// <summary>
		/// If this platform can be compiled with FASTBuild
		/// </summary>
		public virtual bool CanUseFASTBuild()
		{
			return false;
		}

		/// <summary>
		/// If this platform can be compiled with SN-DBS
		/// </summary>
		public virtual bool CanUseSNDBS()
		{
			return false;
		}

		/// <summary>
		/// Whether this platform supports context-sensitive PGO training and optimization.
		/// </summary>
		public virtual bool SupportsContextSensitivePGO()
		{
			return false;
		}

		/// <summary>
		/// Provides a set of SN-DBS tool templates for builds on this platform. The dictionary key is the name of the tool, such as "clang.exe", and the value is the template contents.
		/// </summary>
		/// <returns>Dictionary of tool templates or null if there are none.</returns>
		public virtual IReadOnlyDictionary<string, string>? GetSNDBSToolTemplates()
		{
			return null;
		}

		#region Profile Guided Optimization (PGO)

		/// <summary>
		/// Whether enabling PGO on this platform also implies LTO/LTCG. False where PGO does not force enable LTO/LTCG.
		/// </summary>
		protected virtual bool PGOImpliesLTCG => true;

		/// <summary>
		/// True when this target uses MSVC-native PGO (.pgd/.pgc) rather than Clang .profdata.
		/// </summary>
		private static bool IsMsvcPGO(ReadOnlyTargetRules target)
			=> target.Platform.IsInGroup(UnrealPlatformGroup.Microsoft) && target.WindowsPlatform.Compiler.IsMSVC();

		/// <summary>
		/// The PGO directory for a platform: (project|engine)/Platforms/(Platform)/Build/PGO, or the override of the target.
		/// Win64 data lives under the "Windows" folder.
		/// </summary>
		private static DirectoryReference GetPGODirectory(ReadOnlyTargetRules target, UnrealTargetPlatform platform)
			=> target.PGODirectoryOverride ?? DirectoryReference.Combine(target.ProjectFile?.Directory ?? Unreal.WritableEngineDirectory, "Platforms",
				platform == UnrealTargetPlatform.Win64 ? "Windows" : platform.ToString(), "Build", "PGO");

		/// <summary>
		/// The architecture suffix this target's binary filenames carry, or "" where the platform omits it.
		/// </summary>
		private static string GetPGOArchitectureSuffix(ReadOnlyTargetRules target)
			=> UnrealArchitectureConfig.ForPlatform(target.Platform).RequiresArchitectureFilenames(target.Architectures)
				? target.Architectures.ToString()
				: "";

		/// <summary>
		/// The most specific PGO profile-data basename: {Name}-{Platform}-{Config}, carrying the architecture suffix
		/// where the platform uses per-architecture filenames.
		/// </summary>
		private static string GetPGOFilenamePrefix(ReadOnlyTargetRules target, UnrealTargetPlatform platform)
			=> $"{GetPGOProfileName(target)}-{platform}-{target.Configuration}{GetPGOArchitectureSuffix(target)}";

		/// <summary>
		/// The name that the PGO profile data of the target carries: PGOProfileName, or the target name.
		/// </summary>
		private static string GetPGOProfileName(ReadOnlyTargetRules target)
			=> target.PGOProfileName ?? target.Name;

		/// <summary>
		/// The PGO profile-data files in this folder whose names end with the given architecture suffix, or - for an
		/// empty suffix - whose names end with no supported architecture's suffix.
		/// </summary>
		private static List<FileReference> GetPGOProfilesWithSuffix(DirectoryReference directory, string extension, string suffix, ReadOnlyTargetRules target)
		{
			if (!DirectoryReference.Exists(directory))
			{
				return [];
			}

			UnrealArchitectureConfig config = UnrealArchitectureConfig.ForPlatform(target.Platform);
			List<string> otherSuffixes = [.. config.AllSupportedArchitectures.Architectures
				.Select(architecture => new UnrealArchitectures(architecture))
				.Where(architectures => config.RequiresArchitectureFilenames(architectures))
				.Select(architectures => architectures.ToString())
				.Where(other => !other.Equals(suffix, StringComparison.Ordinal))];

			return [.. DirectoryReference.EnumerateFiles(directory, $"*{extension}")
				.Where(profile => suffix.Length > 0
					? profile.GetFileNameWithoutExtension().EndsWith(suffix, StringComparison.Ordinal)
					: !otherSuffixes.Any(other => profile.GetFileNameWithoutExtension().EndsWith(other, StringComparison.Ordinal)))];
		}

		/// <summary>
		/// Returns architecture-matching profiles, or unsuffixed profiles if none match.
		/// </summary>
		private static List<FileReference> GetReusablePGOProfiles(DirectoryReference directory, string extension, ReadOnlyTargetRules target)
		{
			string suffix = GetPGOArchitectureSuffix(target);
			List<FileReference> profiles = GetPGOProfilesWithSuffix(directory, extension, suffix, target);
			return profiles.Count == 0 && suffix.Length > 0
				? GetPGOProfilesWithSuffix(directory, extension, "", target)
				: profiles;
		}

		/// <summary>
		/// The platforms whose PGO directories are searched for the profile data of the target, in order.
		/// </summary>
		/// <param name="target">The target being built</param>
		/// <returns>The platforms to search</returns>
		private static IEnumerable<UnrealTargetPlatform> GetPGOSearchPlatforms(ReadOnlyTargetRules target)
		{
			yield return target.Platform;
			// Platforms in the IOS group also need to check the IOS directory
			if (target.Platform != UnrealTargetPlatform.IOS && target.Platform.IsInGroup(UnrealPlatformGroup.IOS))
			{
				yield return UnrealTargetPlatform.IOS;
			}
		}

		/// <summary>
		/// The configured pre-merged MSVC profile of the target.
		/// </summary>
		/// <param name="target">The target being built</param>
		/// <returns>The profile, which may not exist, or null if none is configured</returns>
		private static FileReference? GetPreMergedPgdFile(ReadOnlyTargetRules target)
		{
			if (!IsMsvcPGO(target) || String.IsNullOrEmpty(target.WindowsPlatform.PreMergedPgdFilename))
			{
				return null;
			}
			string merged = Path.HasExtension(target.WindowsPlatform.PreMergedPgdFilename) ? target.WindowsPlatform.PreMergedPgdFilename : $"{target.WindowsPlatform.PreMergedPgdFilename}.pgd";
			return FileReference.Combine(GetPGODirectory(target, target.Platform), merged);
		}

		/// <summary>
		/// The directories that are searched for the profile data of the target.
		/// </summary>
		/// <param name="target">The target being built</param>
		/// <returns>The directories, which may not exist</returns>
		private static IEnumerable<DirectoryReference> GetPGOSearchDirectories(ReadOnlyTargetRules target)
			=> GetPreMergedPgdFile(target) is FileReference merged ? [merged.Directory] : GetPGOSearchPlatforms(target).Select(x => GetPGODirectory(target, x));

		/// <summary>
		/// The single usable PGO profile-data file for this target, or null if none resolves. Searches the platform's
		/// own PGO folder (and the IOS folder for IOS-group platforms), trying the architecture-suffixed
		/// {Name}-{Platform}-{Config} and {Name}, then {Name}-{Platform}-{Config}, {Name}-{Config}, {Name}-{Platform},
		/// {Name}, "profile", then a lone unmatched profile this target may reuse.
		/// </summary>
		private static FileReference? FindPGOProfileData(ReadOnlyTargetRules target, ILogger logger)
		{
			static FileReference? ExistingFile(FileReference file)
			{
				FileItem item = FileItem.GetItemByFileReference(file);
				return item.Exists ? file : null;
			}

			string ext = IsMsvcPGO(target) ? ".pgd" : ".profdata";

			// A pre-merged MSVC .pgd needs no .pgc and resolves unambiguously.
			if (GetPreMergedPgdFile(target) is FileReference merged)
			{
				return ExistingFile(merged);
			}

			foreach (UnrealTargetPlatform platform in GetPGOSearchPlatforms(target))
			{
				DirectoryReference dir = GetPGODirectory(target, platform);
				// The undecorated configuration drops the platform and configuration from its binary names.
				string suffix = GetPGOArchitectureSuffix(target);
				string profileName = GetPGOProfileName(target);
				List<string> filenames = suffix.Length > 0
					? [GetPGOFilenamePrefix(target, platform), $"{profileName}{suffix}"]
					: [];
				filenames.AddRange([
					$"{profileName}-{platform}-{target.Configuration}",
					$"{profileName}-{target.Configuration}",
					$"{profileName}-{platform}",
					profileName,
					"profile"
				]);
				if (filenames.Select(name => FileReference.Combine(dir, $"{name}{ext}")).FirstOrDefault(file => ExistingFile(file) != null) is FileReference found)
				{
					return found;
				}

				// Allow reuse of a single unmatched profile across configurations.
				List<FileReference> loose = GetReusablePGOProfiles(dir, ext, target);
				if (loose.Count == 1)
				{
					logger.LogInformation("Using unmatched PGO profile data {ProfileFile} for {TargetName} {Platform} {Configuration}.", loose.First(), target.Name, target.Platform, target.Configuration);
					return loose.First();
				}
			}

			return null;
		}

		/// <summary>
		/// The resolved PGO input files for the given primary (the resolved profile, or null when unresolved): [0] is
		/// the primary file (clang .profdata / MSVC .pgd, or the expected path when unresolved); MSVC adds its scoped
		/// {pgdbase}!n.pgc count files unless the .pgd is pre-merged.
		/// </summary>
		private static List<FileReference> GetPGOProfileDataFiles(ReadOnlyTargetRules target, FileReference? resolvedFile)
		{
			FileReference primary = resolvedFile
				?? FileReference.Combine(GetPGODirectory(target, target.Platform), $"{GetPGOFilenamePrefix(target, target.Platform)}{(IsMsvcPGO(target) ? ".pgd" : ".profdata")}");
			if (!IsMsvcPGO(target) || !String.IsNullOrEmpty(target.WindowsPlatform.PreMergedPgdFilename) || !DirectoryReference.Exists(primary.Directory))
			{
				return [primary];
			}
			return [primary, .. DirectoryReference.EnumerateFiles(primary.Directory, $"{primary.GetFileNameWithoutExtension()}!*.pgc")];
		}

		/// <summary>
		/// A reason string when the resolved profile data (PGOProfileDataFiles[0]) is stale/incompatible, or
		/// null. Only called once the data is present. Default: no staleness detection.
		/// </summary>
		protected virtual string? GetStalePGOProfileDataReason(ReadOnlyTargetRules target)
		{
			if (target.PGOProfileDataFiles is { Count: > 0 } profileData)
			{
				FileItem primary = FileItem.GetItemByFileReference(profileData.First());
				if (!primary.Exists)
				{
					return $"Profile Guided Optimization (PGO) was requested for \"{target.Name} {target.Platform} {target.Configuration}\" but profile data {profileData.First()} does not exist.";
				}
				if (primary.Length == 0)
				{
					return $"Profile Guided Optimization (PGO) was requested for \"{target.Name} {target.Platform} {target.Configuration}\" but profile data {profileData.First()} is a zero byte file.";
				}
			}
			return null;
		}

		/// <summary>
		/// Resolves and records the PGO inputs as makefile dependencies, and downgrades PGO (per
		/// <see cref="CppCompileWarnings.UnusablePGODataWarningLevel"/>) when an optimize build's profile data is
		/// missing, ambiguous, or stale. Runs before module defines are created so PLATFORM_COMPILER_OPTIMIZATION_PG /
		/// _LTCG reflect it.
		/// </summary>
		public void ValidatePGOProfileData(TargetRules target)
		{
			if (!target.bPGOOptimize && !target.bPGOProfile)
			{
				return;
			}

			ReadOnlyTargetRules readOnlyTarget = new(target);
			FileReference? resolvedFile = FindPGOProfileData(readOnlyTarget, Logger);
			target._pgoProfileDataFiles = GetPGOProfileDataFiles(readOnlyTarget, resolvedFile);

			// Profile (generate) builds produce the data; there is no presence policy to apply.
			if (!target.bPGOOptimize)
			{
				return;
			}

			target._pgoProfiles = [.. GetPGOSearchDirectories(readOnlyTarget).Select(x => new TargetMakefilePGOProfiles(DirectoryItem.GetItemByDirectoryReference(x)))];

			if (resolvedFile == null)
			{
				string ext = IsMsvcPGO(readOnlyTarget) ? ".pgd" : ".profdata";
				DirectoryReference dir = GetPGODirectory(readOnlyTarget, readOnlyTarget.Platform);
				int count = DirectoryReference.Exists(dir) ? DirectoryReference.EnumerateFiles(dir, $"*{ext}").Count() : 0;
				string downgradeReason = count == 0
					? $"Profile Guided Optimization (PGO) was requested for \"{target.Name} {target.Platform} {target.Configuration}\" but no profile data was found in \"{dir}\"."
					: $"Profile Guided Optimization (PGO) was requested for \"{target.Name} {target.Platform} {target.Configuration}\", but no usable profile was found. Found {count} {ext} files in \"{dir}\". Provide a profile compatible with the target architecture, named \"{GetPGOFilenamePrefix(readOnlyTarget, target.Platform)}{ext}\", or ensure exactly one compatible profile is available for reuse.";

				DowngradePGOToLTCG(target, downgradeReason);
				return;
			}

			string? staleReason = GetStalePGOProfileDataReason(readOnlyTarget);
			if (staleReason != null)
			{
				DowngradePGOToLTCG(target, staleReason);
			}
		}

		/// <summary>
		/// Disables PGO per <see cref="CppCompileWarnings.UnusablePGODataWarningLevel"/> (Error throws; Warning
		/// warns; Off is quiet), enabling LTO/LTCG only where <see cref="PGOImpliesLTCG"/> or already requested.
		/// </summary>
		private void DowngradePGOToLTCG(TargetRules target, string reason)
		{
			bool useLTCG = target.bAllowLTCG || PGOImpliesLTCG;
			string fallback = useLTCG ? "Downgrading to LTCG." : "Disabling Profile Guided Optimization.";

			WarningLevel level = target.CppCompileWarningSettings.UnusablePGODataWarningLevel == WarningLevel.Default ? WarningLevel.Warning : target.CppCompileWarningSettings.UnusablePGODataWarningLevel;
			switch (level)
			{
				case WarningLevel.Error:
					throw new BuildException(reason);
				case WarningLevel.Off:
					// Off: downgrade silently (verbose log only).
					Logger.LogDebug("{Reason} {Fallback}", reason, fallback);
					break;
				default:
					Logger.LogWarning("{Reason} {Fallback}", reason, fallback);
					break;
			}

			target.bPGOOptimize = false;
			target.bAllowLTCG = useLTCG;
		}

		#endregion

		/// <summary>
		/// Set all the platform-specific defaults for a new target
		/// </summary>
		public virtual void ResetTarget(TargetRules target)
		{
		}

		/// <summary>
		/// Validate a target's settings
		/// </summary>
		public virtual void ValidateTarget(TargetRules target)
		{
		}

		/// <summary>
		/// Validate a target's settings for merged modules
		/// </summary>
		public virtual void ValidateMergedTarget(TargetRules target)
		{
		}

		/// <summary>
		/// Validate a plugin's settings
		/// </summary>
		public virtual void ValidatePlugin(UEBuildPlugin plugin, ReadOnlyTargetRules target)
		{
		}

		/// <summary>
		/// Validate a UEBuildModule before it's processed
		/// <param name="module">The UEBuildModule that needs to be validated</param>
		/// <param name="target">Options for the target being built</param>
		/// <param name="logger">The logger for output</param>
		/// </summary>
		public virtual void ValidateModule(UEBuildModule module, ReadOnlyTargetRules target, ILogger logger)
		{
		}

		/// <summary>
		/// Validate a UEBuildModule's include paths before it's processed
		/// </summary>
		/// <param name="module">The UEBuildModule that needs to be validated</param>
		/// <param name="target">Options for the target being built</param>
		/// <param name="allModules">Other modules to validate against, if needed</param>
		/// <param name="logger">The logger for output</param>
		public virtual bool ValidateModuleIncludePaths(UEBuildModule module, ReadOnlyTargetRules target, IEnumerable<UEBuildModule> allModules, ILogger logger)
		{
			CppCompileWarnings moduleWarningSettings = module.Rules.CppCompileWarningSettings;
			WarningLevel moduleIncludePathWarningLevel = CppCompileWarnings.GetRulesValidationLevel(moduleWarningSettings.ModuleIncludePathWarningLevel, target, module.Rules);
			WarningLevel moduleIncludePrivateWarningLevel = CppCompileWarnings.GetRulesValidationLevel(moduleWarningSettings.ModuleIncludePrivateWarningLevel, target, module.Rules);
			WarningLevel moduleIncludeSubdirectoryWarningLevel = CppCompileWarnings.GetRulesValidationLevel(moduleWarningSettings.ModuleIncludeSubdirectoryWarningLevel, target, module.Rules);
			if (moduleIncludePathWarningLevel <= WarningLevel.Off
				&& moduleIncludePrivateWarningLevel <= WarningLevel.Off
				&& moduleIncludeSubdirectoryWarningLevel <= WarningLevel.Off)
			{
				return false;
			}

#pragma warning disable CA2254 // Template should be a static expression - message is the static template here
			bool anyErrors = false;
			void LoggerFunc(string? message, params object?[] args)
			{
				if (moduleIncludePathWarningLevel == WarningLevel.Warning)
				{
					logger.LogWarning($"Warning: {message}", args);
				}
				else if (moduleIncludePathWarningLevel == WarningLevel.Error)
				{
					logger.LogError($"Error: {message}", args);
					anyErrors = true;
				}
			}

			void LoggerFuncPrivate(string? message, params object?[] args)
			{
				if (moduleIncludePrivateWarningLevel == WarningLevel.Warning)
				{
					logger.LogWarning($"Warning: {message}", args);
				}
				else if (moduleIncludePrivateWarningLevel == WarningLevel.Error)
				{
					logger.LogError($"Error: {message}", args);
					anyErrors = true;
				}
			}

			void LoggerFuncSubDir(string? message, params object?[] args)
			{
				if (moduleIncludeSubdirectoryWarningLevel == WarningLevel.Warning)
				{
					logger.LogWarning($"Warning: {message}", args);
				}
				else if (moduleIncludeSubdirectoryWarningLevel == WarningLevel.Error)
				{
					logger.LogError($"Error: {message}", args);
					anyErrors = true;
				}
			}
#pragma warning restore CA2254

			IOrderedEnumerable<DirectoryReference> publicIncludePaths = module.Rules.PublicIncludePaths.Select(x => DirectoryReference.FromString(x)!).OrderBy(x => x.FullName);
			IOrderedEnumerable<DirectoryReference> privateIncludePaths = module.Rules.PrivateIncludePaths.Select(x => DirectoryReference.FromString(x)!).OrderBy(x => x.FullName);
			IOrderedEnumerable<DirectoryReference> internalIncludePaths = module.Rules.InternalIncludePaths.Select(x => DirectoryReference.FromString(x)!).OrderBy(x => x.FullName);
			IOrderedEnumerable<DirectoryReference> publicSystemIncludePaths = module.Rules.PublicSystemIncludePaths.Select(x => DirectoryReference.FromString(x)!).OrderBy(x => x.FullName);
			IOrderedEnumerable<UEBuildModule> otherModules = allModules.Where(x => x != module).OrderBy(x => x.Name);

			if (module is UEBuildModuleExternal)
			{
				foreach (DirectoryReference path in publicIncludePaths)
				{
					LoggerFunc("External module '{Name}' is adding '{Path}' to PublicIncludePaths. This path should be added to PublicSystemIncludePaths.", module.Name, path.MakeRelativeTo(module.ModuleDirectory));
				}

				foreach (DirectoryReference path in publicSystemIncludePaths.Where(x => !x.IsUnderDirectory(module.ModuleDirectory)))
				{
					UEBuildModule? otherModule = otherModules.FirstOrDefault(x => path.IsUnderDirectory(x.ModuleDirectory));
					if (otherModule is UEBuildModuleExternal)
					{
						LoggerFunc("External module '{Name}' is adding '{Path}' from external module '{OtherModule}' to PublicSystemIncludePaths. Did you intend to add a public reference?", module.Name, path, otherModule.Name);
					}
					else if (otherModule is UEBuildModuleCPP)
					{
						LoggerFunc("External module '{Name}' is adding '{Path}' from module '{OtherModule}' to PublicSystemIncludePaths. This is not allowed.", module.Name, path, otherModule.Name);
					}
				}

				foreach (DirectoryReference path in privateIncludePaths)
				{
					LoggerFunc("External module '{Name}' is adding '{Path}' to PrivateIncludePaths. This path is unused.", module.Name, path);
				}

				foreach (DirectoryReference path in internalIncludePaths)
				{
					LoggerFunc("External module '{Name}' is adding '{Path}' to InternalIncludePaths. This path is unused.", module.Name, path);
				}
			}
			else if (module is UEBuildModuleCPP)
			{
				foreach (DirectoryReference path in publicIncludePaths)
				{
					if (path.IsUnderDirectory(module.ModuleDirectory))
					{
						// Warn on the root module directory being added, except for plugins as there are some plugins with a single module directly in the Source directory
						if (path == module.ModuleDirectory && (module.Rules._plugin == null || module.ModuleDirectory.ParentDirectory != module.Rules._plugin.Directory))
						{
							LoggerFunc("Module '{Name}' is adding root directory to PublicIncludePaths. This is not allowed.", module.Name);
						}
						else if (path.IsUnderDirectory(DirectoryReference.Combine(module.ModuleDirectory, "Private"))
							|| path.IsUnderDirectory(DirectoryReference.Combine(module.ModuleDirectory, "Internal")))
						{
							LoggerFuncPrivate("Module '{Name}' is adding subdirectory '{Path}' to PublicIncludePaths. This is not allowed.", module.Name, path.MakeRelativeTo(module.ModuleDirectory));
						}
						else if (path.IsUnderDirectory(DirectoryReference.Combine(module.ModuleDirectory, "Public"))
							|| path.IsUnderDirectory(DirectoryReference.Combine(module.ModuleDirectory, "Classes")))
						{
							LoggerFuncSubDir("Module '{Name}' is adding subdirectory '{Path}' to PublicIncludePaths. This is not necessary.", module.Name, path.MakeRelativeTo(module.ModuleDirectory));
						}
					}

					UEBuildModule? otherModule = otherModules.FirstOrDefault(x => path.IsUnderDirectory(x.ModuleDirectory));
					if (otherModule is UEBuildModuleExternal)
					{
						LoggerFunc("Module '{Name}' is adding '{Path}' from external module '{OtherModule}' to PublicIncludePaths. Did you intend to add a public reference?", module.Name, path, otherModule.Name);
					}
					else if (otherModule is UEBuildModuleCPP)
					{
						if (path == otherModule.ModuleDirectory)
						{
							LoggerFuncPrivate("Module '{Name}' is adding root directory from '{OtherModule}' to PublicIncludePaths. This is not allowed.", module.Name, otherModule.Name);
						}
						else if (path.IsUnderDirectory(DirectoryReference.Combine(otherModule.ModuleDirectory, "Private"))
							| path.IsUnderDirectory(DirectoryReference.Combine(otherModule.ModuleDirectory, "Internal")))
						{
							LoggerFuncPrivate("Module '{Name}' is adding '{Path}' from module '{OtherModule}' to PublicIncludePaths. This is not allowed.", module.Name, path, otherModule.Name);
						}
						else if (path.IsUnderDirectory(DirectoryReference.Combine(otherModule.ModuleDirectory, "Public"))
							|| path.IsUnderDirectory(DirectoryReference.Combine(otherModule.ModuleDirectory, "Classes")))
						{
							LoggerFunc("Module '{Name}' is adding '{Path}' from module '{OtherModule}' to PublicIncludePaths. Did you intend to add a public reference?", module.Name, path, otherModule.Name);
						}
					}
				}

				foreach (DirectoryReference path in privateIncludePaths)
				{
					if (path.IsUnderDirectory(module.ModuleDirectory))
					{
						if (path == module.ModuleDirectory)
						{
							LoggerFunc("Module '{Name}' is adding root directory to PrivateIncludePaths. This is not recommended.", module.Name);
						}
						else if (path.IsUnderDirectory(DirectoryReference.Combine(module.ModuleDirectory, "Private"))
							|| path.IsUnderDirectory(DirectoryReference.Combine(module.ModuleDirectory, "Internal"))
							|| path.IsUnderDirectory(DirectoryReference.Combine(module.ModuleDirectory, "Public"))
							|| path.IsUnderDirectory(DirectoryReference.Combine(module.ModuleDirectory, "Classes")))
						{
							LoggerFuncSubDir("Module '{Name}' is adding subdirectory '{Path}' to PrivateIncludePaths. This is not necessary.", module.Name, path.MakeRelativeTo(module.ModuleDirectory));
						}
					}

					UEBuildModule? otherModule = otherModules.FirstOrDefault(x => path.IsUnderDirectory(x.ModuleDirectory));
					if (otherModule is UEBuildModuleExternal)
					{
						LoggerFunc("Module '{Name}' is adding '{Path}' from external module '{OtherModule}' to PrivateIncludePaths. Did you intend to add a private reference?", module.Name, path, otherModule.Name);
					}
					else if (otherModule is UEBuildModuleCPP)
					{
						if (path == otherModule.ModuleDirectory)
						{
							LoggerFuncPrivate("Module '{Name}' is adding root directory from '{OtherModule}' to PrivateIncludePaths. This is not allowed.", module.Name, otherModule.Name);
						}
						else if (path.IsUnderDirectory(DirectoryReference.Combine(otherModule.ModuleDirectory, "Private"))
							| path.IsUnderDirectory(DirectoryReference.Combine(otherModule.ModuleDirectory, "Internal")))
						{
							LoggerFuncPrivate("Module '{Name}' is adding '{Path}' from module '{OtherModule}' to PrivateIncludePaths. This is not allowed.", module.Name, path, otherModule.Name);
						}
						else if (path.IsUnderDirectory(DirectoryReference.Combine(otherModule.ModuleDirectory, "Public"))
							|| path.IsUnderDirectory(DirectoryReference.Combine(otherModule.ModuleDirectory, "Classes")))
						{
							LoggerFunc("Module '{Name}' is adding '{Path}' from module '{OtherModule}' to PrivateIncludePaths. Did you intend to add a private reference?", module.Name, path, otherModule.Name);
						}
					}
				}

				foreach (DirectoryReference path in internalIncludePaths)
				{
					if (path.IsUnderDirectory(module.ModuleDirectory))
					{
						if (path == module.ModuleDirectory)
						{
							LoggerFunc("Module '{Name}' is adding root directory to InternalIncludePaths. This is not allowed.", module.Name);
						}
						else if (path.IsUnderDirectory(DirectoryReference.Combine(module.ModuleDirectory, "Private"))
						|| path.IsUnderDirectory(DirectoryReference.Combine(module.ModuleDirectory, "Internal")))
						{
							LoggerFunc("Module '{Name}' is adding subdirectory '{Path}' to InternalIncludePaths. This is not allowed.", module.Name, path.MakeRelativeTo(module.ModuleDirectory));
						}
						else if (path.IsUnderDirectory(DirectoryReference.Combine(module.ModuleDirectory, "Public"))
							|| path.IsUnderDirectory(DirectoryReference.Combine(module.ModuleDirectory, "Classes")))
						{
							LoggerFuncSubDir("Module '{Name}' is adding subdirectory '{Path}' to InternalIncludePaths. This is not necessary.", module.Name, path.MakeRelativeTo(module.ModuleDirectory));
						}
					}

					UEBuildModule? otherModule = otherModules.FirstOrDefault(x => path.IsUnderDirectory(x.ModuleDirectory));
					if (otherModule is UEBuildModuleExternal)
					{
						LoggerFunc("Module '{Name}' is adding '{Path}' from external module '{OtherModule}' to InternalIncludePaths. Did you intend to add a public reference?", module.Name, path, otherModule.Name);
					}
					else if (otherModule is UEBuildModuleCPP)
					{
						if (path == otherModule.ModuleDirectory)
						{
							LoggerFunc("Module '{Name}' is adding root directory from '{OtherModule}' to InternalIncludePaths. This is not allowed.", module.Name, otherModule.Name);
						}
						else if (path.IsUnderDirectory(DirectoryReference.Combine(otherModule.ModuleDirectory, "Private"))
							| path.IsUnderDirectory(DirectoryReference.Combine(otherModule.ModuleDirectory, "Internal")))
						{
							LoggerFunc("Module '{Name}' is adding '{Path}' from module '{OtherModule}' to InternalIncludePaths. This is not allowed.", module.Name, path, otherModule.Name);
						}
						else if (path.IsUnderDirectory(DirectoryReference.Combine(otherModule.ModuleDirectory, "Public"))
							|| path.IsUnderDirectory(DirectoryReference.Combine(otherModule.ModuleDirectory, "Classes")))
						{
							LoggerFunc("Module '{Name}' is adding '{Path}' from module '{OtherModule}' to InternalIncludePaths. Did you intend to add a public reference?", module.Name, path, otherModule.Name);
						}
					}
				}
			}

			return anyErrors;
		}

		/// <summary>
		/// Return whether the given platform requires a monolithic build
		/// </summary>
		/// <param name="inPlatform">The platform of interest</param>
		/// <returns></returns>
		public static bool PlatformRequiresMonolithicBuilds(UnrealTargetPlatform inPlatform)
		{
			// Some platforms require monolithic builds...
			UEBuildPlatform? buildPlatform;
			if (TryGetBuildPlatform(inPlatform, out buildPlatform))
			{
				return buildPlatform.ShouldCompileMonolithicBinary(inPlatform);
			}

			// We assume it does not
			return false;
		}

		/// <summary>
		/// Get the extension to use for the given binary type
		/// </summary>
		/// <param name="inBinaryType"> The binary type being built</param>
		/// <returns>string    The binary extension (i.e. 'exe' or 'dll')</returns>
		public virtual string GetBinaryExtension(UEBuildBinaryType inBinaryType)
		{
			throw new BuildException("GetBinaryExtensiton for {0} not handled in {1}", inBinaryType.ToString(), ToString());
		}

		/// <summary>
		/// Get the extensions to use for debug info for the given binary type
		/// </summary>
		/// <param name="inTarget">Options for the target being built</param>
		/// <param name="inBinaryType"> The binary type being built</param>
		/// <returns>string[]    The debug info extensions (i.e. 'pdb')</returns>
		public virtual string[] GetDebugInfoExtensions(ReadOnlyTargetRules inTarget, UEBuildBinaryType inBinaryType)
		{
			throw new BuildException("GetDebugInfoExtensions for {0} not handled in {1}", inBinaryType.ToString(), ToString());
		}

		/// <summary>
		/// Whether this platform should build a monolithic binary
		/// </summary>
		public virtual bool ShouldCompileMonolithicBinary(UnrealTargetPlatform inPlatform)
		{
			return false;
		}

		/// <summary>
		/// Modify the rules for a newly created module, where the target is a different host platform.
		/// This is not required - but allows for hiding details of a particular platform.
		/// </summary>
		/// <param name="moduleName">The name of the module</param>
		/// <param name="rules">The module rules</param>
		/// <param name="target">The target being build</param>
		public virtual void ModifyModuleRulesForOtherPlatform(string moduleName, ModuleRules rules, ReadOnlyTargetRules target)
		{
		}

		/// <summary>
		/// For platforms that need to output multiple files per binary (ie Android "fat" binaries)
		/// this will emit multiple paths. By default, it simply makes an array from the input
		/// </summary>
		public virtual List<FileReference> FinalizeBinaryPaths(FileReference binaryName, FileReference? projectFile, ReadOnlyTargetRules target)
		{
			List<FileReference> tempList = [binaryName];
			return tempList;
		}

		/// <summary>
		/// Return all valid configurations for this platform
		/// Typically, this is always Debug, Development, and Shipping - but Test is a likely future addition for some platforms
		/// </summary>
		public virtual List<UnrealTargetConfiguration> GetConfigurations(UnrealTargetPlatform inUnrealTargetPlatform, bool includeDebug)
		{
			List<UnrealTargetConfiguration> configurations =
			[
				UnrealTargetConfiguration.Development,
			];

			if (includeDebug)
			{
				configurations.Insert(0, UnrealTargetConfiguration.Debug);
			}

			return configurations;
		}

		protected static bool DoProjectSettingsMatchDefault(UnrealTargetPlatform platform, DirectoryReference projectDirectoryName, string section, string[]? boolKeys, string[]? intKeys, string[]? stringKeys)
		{
			ConfigHierarchy projIni = ConfigCache.ReadHierarchy(ConfigHierarchyType.Engine, projectDirectoryName, platform);
			ConfigHierarchy defaultIni = ConfigCache.ReadHierarchy(ConfigHierarchyType.Engine, (DirectoryReference?)null, platform);

			// look at all bool values
			if (boolKeys != null)
			{
				foreach (string key in boolKeys)
				{
					defaultIni.GetBool(section, key, out bool defaultValue);
					projIni.GetBool(section, key, out bool project);
					if (defaultValue != project)
					{
						Log.TraceInformationOnce("{0} is not set to default. (Base: {1} vs. {2}: {3})", key, defaultValue, Path.GetFileName(projectDirectoryName.FullName), project);
						return false;
					}
				}
			}

			// look at all int values
			if (intKeys != null)
			{
				foreach (string key in intKeys)
				{
					defaultIni.GetInt32(section, key, out int defaultValue);
					projIni.GetInt32(section, key, out int project);
					if (defaultValue != project)
					{
						Log.TraceInformationOnce("{0} is not set to default. (Base: {1} vs. {2}: {3})", key, defaultValue, Path.GetFileName(projectDirectoryName.FullName), project);
						return false;
					}
				}
			}

			// look for all string values
			if (stringKeys != null)
			{
				foreach (string key in stringKeys)
				{
					defaultIni.GetString(section, key, out string? defaultValue);
					projIni.GetString(section, key, out string? project);
					if (defaultValue != project)
					{
						Log.TraceInformationOnce("{0} is not set to default. (Base: {1} vs. {2}: {3})", key, defaultValue, Path.GetFileName(projectDirectoryName.FullName), project);
						return false;
					}
				}
			}

			// if we get here, we match all important settings
			return true;
		}

		/// <summary>
		/// Check for the default configuration
		/// return true if the project uses the default build config
		/// </summary>
		public virtual bool HasDefaultBuildConfig(UnrealTargetPlatform platform, DirectoryReference projectDirectoryName)
		{
			string[] boolKeys = [
				"bCompileApex", "bCompileICU",
				"bCompileRecast", "bCompileSpeedTree",
				"bCompileWithPluginSupport", "bCompilePhysXVehicle", "bCompileFreeType",
				"bCompileForSize", "bCompileCEF3", "bCompileCustomSQLitePlatform"
			];

			return DoProjectSettingsMatchDefault(platform, projectDirectoryName, "/Script/BuildSettings.BuildSettings",
				boolKeys, null, null);
		}

		/// <summary>
		/// Check for whether we require a build for platform reasons
		/// return true if the project requires a build
		/// </summary>
		public virtual bool RequiresBuild(UnrealTargetPlatform platform, DirectoryReference projectDirectoryName)
		{
			return false;
		}

		/// <summary>
		/// Get a list of extra modules the platform requires.
		/// This is to allow undisclosed platforms to add modules they need without exposing information about the platform.
		/// </summary>
		/// <param name="target">The target being build</param>
		/// <param name="extraModuleNames">List of extra modules the platform needs to add to the target</param>
		public virtual void AddExtraModules(ReadOnlyTargetRules target, List<string> extraModuleNames)
		{
		}

		/// <summary>
		/// Modify the rules for a newly created module, in a target that's being built for this platform.
		/// This is not required - but allows for hiding details of a particular platform.
		/// </summary>
		/// <param name="moduleName">The name of the module</param>
		/// <param name="rules">The module rules</param>
		/// <param name="target">The target being build</param>
		public virtual void ModifyModuleRulesForActivePlatform(string moduleName, ModuleRules rules, ReadOnlyTargetRules target)
		{
		}

		/// <summary>
		/// Setup the target environment for building
		/// </summary>
		/// <param name="target">Settings for the target being compiled</param>
		/// <param name="compileEnvironment">The compile environment for this target</param>
		/// <param name="linkEnvironment">The link environment for this target</param>
		public abstract void SetUpEnvironment(ReadOnlyTargetRules target, CppCompileEnvironment compileEnvironment, LinkEnvironment linkEnvironment);

		/// <summary>
		/// Setup the configuration environment for building
		/// </summary>
		/// <param name="target">The target being built</param>
		/// <param name="globalCompileEnvironment">The global compile environment</param>
		/// <param name="globalLinkEnvironment">The global link environment</param>
		public virtual void SetUpConfigurationEnvironment(ReadOnlyTargetRules target, CppCompileEnvironment globalCompileEnvironment, LinkEnvironment globalLinkEnvironment)
		{
			if (globalCompileEnvironment.UseDebugCRT)
			{
				globalCompileEnvironment.Definitions.Add("_DEBUG=1"); // the engine doesn't use this, but lots of 3rd party stuff does
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("NDEBUG=1"); // the engine doesn't use this, but lots of 3rd party stuff does
			}

			switch (target.Configuration)
			{
				default:
				case UnrealTargetConfiguration.Debug:
					globalCompileEnvironment.Definitions.Add("UE_BUILD_DEBUG=1");
					break;
				case UnrealTargetConfiguration.DebugGame:
				// Individual game modules can be switched to be compiled in debug as necessary. By default, everything is compiled in development.
				case UnrealTargetConfiguration.Development:
					globalCompileEnvironment.Definitions.Add("UE_BUILD_DEVELOPMENT=1");
					break;
				case UnrealTargetConfiguration.Shipping:
					globalCompileEnvironment.Definitions.Add("UE_BUILD_SHIPPING=1");
					break;
				case UnrealTargetConfiguration.Test:
					globalCompileEnvironment.Definitions.Add("UE_BUILD_TEST=1");
					break;
			}

			// Create debug info based on the heuristics specified by the user.
			globalCompileEnvironment.CreateDebugInfo =
				target.DebugInfo != DebugInfoMode.None && ShouldCreateDebugInfo(target);
			globalLinkEnvironment.CreateDebugInfo = globalCompileEnvironment.CreateDebugInfo;
		}

		/// <summary>
		/// Allows the platform to return various build metadata that is not tracked by other means. If the returned string changes, the makefile will be invalidated.
		/// </summary>
		/// <param name="projectFile">The project file being built</param>
		/// <returns>String describing the current build metadata</returns>
		public string GetExternalBuildMetadata(FileReference? projectFile)
		{
			StringBuilder result = new();
			GetExternalBuildMetadata(projectFile, result);
			return result.ToString();
		}

		/// <summary>
		/// Allows the platform to return various build metadata that is not tracked by other means. If the returned string changes, the makefile will be invalidated.
		/// </summary>
		/// <param name="projectFile">The project file being built</param>
		/// <param name="metadata">String builder to contain build metadata</param>
		public virtual void GetExternalBuildMetadata(FileReference? projectFile, StringBuilder metadata)
		{
		}

		/// <summary>
		/// Allows the platform to modify the binary link environment before the binary is built
		/// </summary>
		/// <param name="binaryLinkEnvironment">The binary link environment being created</param>
		/// <param name="binaryCompileEnvironment">The binary compile environment being used</param>
		/// <param name="target">The target rules in use</param>
		/// <param name="toolChain">The toolchain being used</param>
		/// <param name="graph">Action graph that is used to build the binary</param>
		public virtual void ModifyBinaryLinkEnvironment(LinkEnvironment binaryLinkEnvironment, CppCompileEnvironment binaryCompileEnvironment, ReadOnlyTargetRules target, UEToolChain toolChain, IActionGraphBuilder graph)
		{
		}

		/// <summary>
		/// Indicates whether this platform requires a .loadorder file to be generated for the build.
		/// .loadorder files contain a list of dynamic modules and the exact order in which they should be loaded
		/// to ensure that all dependencies are satisfied i.e. we don't attempt to load a module without loading
		/// all its dependencies first.
		/// As such, this file is only needed in modular builds on some platforms (depending on the way they implement dynamic modules such as DLLs).
		/// </summary>
		/// <param name="target">The target rules in use</param>
		/// <returns>True if .loadorder file should be generated</returns>
		public virtual bool RequiresLoadOrderManifest(ReadOnlyTargetRules target)
		{
			return false;
		}

		/// <summary>
		/// Checks if platform is part of a given platform group
		/// </summary>
		/// <param name="platform">The platform to check</param>
		/// <param name="platformGroup">The platform group to check</param>
		/// <returns>True if platform is part of a platform group</returns>
		internal static bool IsPlatformInGroup(UnrealTargetPlatform platform, UnrealPlatformGroup platformGroup)
		{
			List<UnrealTargetPlatform>? platforms = UEBuildPlatform.GetPlatformsInGroup(platformGroup);
			if (platforms != null)
			{
				return platforms.Contains(platform);
			}
			else
			{
				return false;
			}
		}

		/// <summary>
		/// Gets the SDK object that was passed in to the constructor
		/// </summary>
		/// <returns>The SDK object</returns>
		public UEBuildPlatformSDK? GetSDK()
		{
			return UEBuildPlatformSDK.GetSDKForPlatform(Platform.ToString());
		}
		/// <summary>
		/// Gets the SDK object that was passed in to the constructor to the UEBuildPlatform constructor for this platform
		/// </summary>
		/// <returns>The SDK object</returns>
		public static UEBuildPlatformSDK? GetSDK(UnrealTargetPlatform platform)
		{
			return UEBuildPlatformSDK.GetSDKForPlatform(platform.ToString());
		}

		/// <summary>
		/// Whether this platform should create debug information or not
		/// </summary>
		/// <param name="target">The target being built</param>
		/// <returns>bool    true if debug info should be generated, false if not</returns>
		public abstract bool ShouldCreateDebugInfo(ReadOnlyTargetRules target);

		/// <summary>
		/// Creates a toolchain instance for this platform. There should be a single toolchain instance per-target, as their may be
		/// state data and configuration cached between calls.
		/// </summary>
		/// <param name="target">The target being built</param>
		/// <returns>New toolchain instance.</returns>
		public abstract UEToolChain CreateToolChain(ReadOnlyTargetRules target);

		/// <summary>
		/// Deploys the given target
		/// </summary>
		/// <param name="receipt">Receipt for the target being deployed</param>
		public abstract void Deploy(TargetReceipt receipt);

		/// <summary>
		/// Name of the module that platforms add their shader format modules to as dynamically loaded modules.
		/// Every shader format module depends on it, and TargetPlatform loads it, so targets that need shader formats
		/// get them without depending on TargetPlatform.
		/// </summary>
		protected const string ShaderFormatAnchorModuleName = "ShaderBuild";

		/// <summary>
		/// Name of the launch module of a cooker built without Engine. Platforms add their target platform, shader format
		/// and texture format modules to it, and the cooker cooks for every platform whose modules it links.
		/// </summary>
		protected const string CookerLaunchModuleName = "CookerLaunch";

		/// <summary>
		/// Struct used to add platform static shaders
		/// </summary>
		public struct StaticShader
		{
			/// <summary>
			/// Name of shader
			/// </summary>
			public string Name { set; get; }

			/// <summary>
			/// Index of shader
			/// </summary>
			public int Index { set; get; }
		}

		/// <summary>
		/// Called by platforms to add platform specific static shaders
		/// </summary>
		/// <param name="target">Target rules</param>
		/// <param name="rules">Module rules</param>
		/// <param name="staticShaders">Static shaders supported by current platform</param>
		public void AddPlatformStaticShaders(ReadOnlyTargetRules target, ModuleRules rules, IEnumerable<StaticShader> staticShaders)
		{
			if (target.bNeedsExtraShaderFormats || target.Platform == Platform)
			{
				if (rules.Name == "RHI")
				{
					List<string> namesContent = [.. rules.FilesToGenerate["RHIStaticShaderPlatformNames.gen.cpp"]];
					namesContent.InsertRange(namesContent.Count - 2, staticShaders.Select(shader =>
						$"	{{ TEXT(\"{shader.Name}\"), TEXT(\"{Platform}\"), {shader.Index} }},"));
					rules.FilesToGenerate["RHIStaticShaderPlatformNames.gen.cpp"] = [.. namesContent];

					// One file per platform with EShaderPlatform entries
					IEnumerable<string> content = [
						"#pragma once", "#include \"HAL/Platform.h\"", "enum EShaderPlatform : uint16;",
						.. staticShaders.Select(shader => $"inline constexpr EShaderPlatform SP_{shader.Name} = EShaderPlatform({shader.Index});")
					];
					rules.FilesToGenerate.Add($"{Platform}RHIShaderPlatform.h", content);
				}
			}
		}
	}
}
