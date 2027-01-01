// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using EpicGames.Core;
using UnrealBuildBase;

#pragma warning disable IDE1006, SA1305 // Rules classes are used by Build.cs and Target.cs files, so their names can't change

namespace UnrealBuildTool
{
	/// <summary>
	/// Read-only wrapper around an existing TargetRules instance. This exposes target settings to modules without letting them to modify the global environment.
	/// </summary>
	public partial class ReadOnlyTargetRules
	{
		/// <summary>
		/// Hand-written members not reproduced by the generator (computed, methods, renamed, internal, casts, and read-only-narrowed).
		/// </summary>
		#region Read-only accessor properties
#pragma warning disable CS1591

		internal FileReference File => Inner.File!;

		internal FileReference TargetSourceFile => Inner.TargetSourceFile!;

		internal IReadOnlySet<FileReference> TargetFiles => Inner.TargetFiles!;

		internal ConfigValueTracker ConfigValueTracker => Inner._configValueTracker;

		// Reaches into the nested CppCompileWarningSettings rather than a TargetRules property.
		public WarningLevel DisablePluginsConflictWarningLevel => Inner.CppCompileWarningSettings.DisablePluginsConflictWarningLevel;

		// Computed from GlobalDefinitions.
		public bool bUseVerseVM => !bUseVerseBPVM || Inner.GlobalDefinitions.Contains("WITH_VERSE_VM=1") || Inner.GlobalDefinitions.Contains("WITH_VERSE_VM=WITH_COREUOBJECT");

		internal List<FileReference>? PGOProfileDataFiles => Inner._pgoProfileDataFiles;

		internal IReadOnlyList<TargetMakefilePGOProfiles> PGOProfiles => Inner._pgoProfiles;

		internal bool NoManifestChanges => Inner.NoManifestChanges;

		// Renamed: drops the 'b' prefix of the wrapped field.
		public bool MergeOnlyGameFeatures => Inner.bMergeOnlyGameFeatures;

		// Kept hand-written to expose the read-only base type; the wrapped property is the mutable subclass.
		public ReadOnlyAdditionalProperties AdditionalProperties => Inner.AdditionalProperties;

		public TestTargetRules? InnerTestTargetRules => Inner as TestTargetRules;

		// The target test mode analyzes when it is given a module name instead of a target name.
		internal bool IsModuleUnderTest => Inner is ModuleTestsTargetRules;

		// Kept hand-written: the element type TargetInfo is mutable and not itself a [ReadOnlyWrapper],
		// so letting the generator emit this would raise an interior-mutability diagnostic. Behaviourally
		// identical to the generated form.
		public IReadOnlyList<TargetInfo> PreBuildTargets => Inner.PreBuildTargets;

#pragma warning restore CS1591
		#endregion

		/// <summary>
		/// Provide access to the RelativeEnginePath property for code referencing ModuleRules.BuildConfiguration.
		/// </summary>
#pragma warning disable CA1822 // Mark members as static - used in module build files, leave as-is
		public string RelativeEnginePath => Unreal.EngineDirectory.MakeRelativeTo(DirectoryReference.GetCurrentDirectory()) + Path.DirectorySeparatorChar;
#pragma warning restore CA1822

		/// <summary>
		/// Provide access to the UEThirdPartySourceDirectory property for code referencing ModuleRules.UEBuildConfiguration.
		/// </summary>
#pragma warning disable CA1822 // Mark members as static - used in module build files, leave as-is
		public string UEThirdPartySourceDirectory => "ThirdParty/";
#pragma warning restore CA1822

		/// <summary>
		/// Provide access to the UEThirdPartyBinariesDirectory property for code referencing ModuleRules.UEBuildConfiguration.
		/// </summary>
#pragma warning disable CA1822 // Mark members as static - used in module build files, leave as-is
		public string UEThirdPartyBinariesDirectory => "../Binaries/ThirdParty/";
#pragma warning restore CA1822

		/// <summary>
		/// Get the platforms this target supports
		/// </summary>
		public IEnumerable<UnrealTargetPlatform> SupportedPlatforms => Inner.GetSupportedPlatforms();

		/// <summary>
		/// Get the configurations this target supports
		/// </summary>
		public IEnumerable<UnrealTargetConfiguration> SupportedConfigurations => Inner.GetSupportedConfigurations();

		/// <summary>
		/// Checks if current platform is part of a given platform group
		/// </summary>
		/// <param name="group">The platform group to check</param>
		/// <returns>True if current platform is part of a platform group</returns>
		public bool IsInPlatformGroup(UnrealPlatformGroup group) => UEBuildPlatform.IsPlatformInGroup(Platform, group);

		/// <summary>
		/// Gets diagnostic messages about default settings which have changed in newer versions of the engine
		/// </summary>
		/// <param name="diagnostics">List of messages to be appended to</param>
		internal void GetBuildSettingsInfo(List<string> diagnostics) => Inner.GetBuildSettingsInfo(diagnostics);

		/// <summary>
		/// Whether the given platform is opted in to module compilation for this target.
		/// </summary>
		public bool IsPlatformOptedIn(UnrealTargetPlatform platform) => Inner.OptedInModulePlatforms == null || Inner.OptedInModulePlatforms.Contains(platform);

		/// <summary>
		/// Checks if a plugin should be programmatically allowed in the build
		/// </summary>
		/// <returns>true if the plugin is allowed</returns>
		public bool ShouldIgnorePluginDependency(PluginInfo parentInfo, PluginReferenceDescriptor childDescriptor) => Inner.ShouldIgnorePluginDependency(parentInfo, childDescriptor);

		/// <summary>
		/// Report merged modules structure to the target so that the game may use this information.
		/// </summary>
		public virtual void ReportMergedModules(Dictionary<string, IEnumerable<ModuleRules>> ModuleGroups, Dictionary<string, Dictionary<string, List<string>>> RootPluginUsage)
			=> Inner.ReportMergedModules(ModuleGroups, RootPluginUsage);

		/// <summary>
		/// Determines if the automation tests should be compiled based on the current configuration and optional forced settings.
		/// If either the development tests or performance tests are compiled (unless explicitly disabled), this property returns true.
		/// </summary>
		private bool? _withAutomationTestsPrivate = null;

		/// <summary>
		/// Whether automation tests should be compiled, based on configuration and the force flags.
		/// </summary>
		public bool WithAutomationTests
		{
			get
			{
				if (!_withAutomationTestsPrivate.HasValue)
				{
					bool compileDevTests = (Configuration != UnrealTargetConfiguration.Test && Configuration != UnrealTargetConfiguration.Shipping);
					bool compilePerfTests = compileDevTests;

					if (bForceCompileDevelopmentAutomationTests)
					{
						compileDevTests = true;
					}
					if (bForceCompilePerformanceAutomationTests)
					{
						compilePerfTests = true;
					}
					if (bForceDisableAutomationTests)
					{
						compileDevTests = compilePerfTests = false;
					}

					_withAutomationTestsPrivate = compileDevTests || compilePerfTests;
				}

				return _withAutomationTestsPrivate.Value;
			}
		}
	}
}
