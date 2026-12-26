// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.Collections.Concurrent;
using System.Diagnostics.CodeAnalysis;
using System.Reflection;
using System.Runtime.CompilerServices;
using EpicGames.Core;
using Microsoft.Extensions.Logging;
using Microsoft.Extensions.Logging.Abstractions;
using UnrealBuildBase;
using UnrealBuildTool.DependencyGraphs;

namespace UnrealBuildTool
{
	/// <summary>
	/// Controls how the target and SDK are validated in CreateTargetRulesInstance
	/// </summary>
	public enum TargetRulesValidationOptions
	{
		/// <summary>
		///  This will perform full target validation (allows the platform to update the target to make sure it's valid), and
		///  SDK validation (makes sure SDK overrides are not conflicting).
		///  This is the standard, default mode.
		/// </summary>
		ValidateTargetAndSDK,

		/// <summary>
		/// This will validate the target only (see ValidateTargetAndSDK)
		/// </summary>
		ValidateTargetOnly,

		/// <summary>
		/// This will validate the SDK only (see ValidateTargetAndSDK)
		/// </summary>
		ValidateSDKOnly,

		/// <summary>
		/// This will perform neither of the validations
		/// </summary>
		ValidateNothing
	}

	/// <summary>
	/// Stores information about a compiled rules assembly and the types it contains
	/// </summary>
	public class RulesAssembly
	{
		/// <summary>
		/// Outers scope for items created by this assembly. Used for chaining assemblies together.
		/// </summary>
		internal readonly RulesScope _scope;

		/// <summary>
		/// The compiled assembly
		/// </summary>
		private readonly Assembly? _compiledAssembly;

		/// <summary>
		/// Returns the simple name of the assembly e.g. "UE5ProgramRules"
		/// </summary>
		/// <returns></returns>
		public string? GetSimpleAssemblyName()
		{
			if (_compiledAssembly != null)
			{
				return _compiledAssembly.GetName().Name;
			}
			else
			{
				return null;
			}
		}

		/// <summary>
		/// Returns all the types contained in the compiled rules assembly
		/// </summary>
		/// <returns></returns>
		public IEnumerable<Type> GetTypes()
		{
			if (_compiledAssembly != null)
			{
				return _compiledAssembly.GetTypes();
			}
			return [];
		}

		/// <summary>
		/// The base directories for this assembly
		/// </summary>
		private readonly IReadOnlyList<DirectoryReference> _baseDirs;

		/// <summary>
		/// All the plugins included in this assembly
		/// </summary>
		private readonly IReadOnlyList<PluginInfo> _plugins;

		/// <summary>
		/// Maps module names to their actual xxx.Module.cs file on disk
		/// </summary>
		private readonly IReadOnlyDictionary<string, FileReference> _moduleNameToModuleFile;

		/// <summary>
		/// Maps target names to their actual xxx.Target.cs file on disk
		/// </summary>
		private readonly IReadOnlyDictionary<string, FileReference> _targetNameToTargetFile;

		/// <summary>
		/// Mapping from module file to its context.
		/// </summary>
		private readonly IReadOnlyDictionary<FileReference, ModuleRulesContext> _moduleFileToContext;

		/// <summary>
		/// Whether this assembly contains engine modules. Used to set default values for bTreatAsEngineModule.
		/// </summary>
		private readonly bool _containsEngineModules;

		/// <summary>
		/// Whether to use backwards compatible default settings for module and target rules. This is enabled by default for game projects to support a simpler migration path, but
		/// is disabled for engine modules.
		/// </summary>
		private readonly BuildSettingsVersion? _defaultBuildSettings;

		/// <summary>
		/// Whether the modules and targets in this assembly are read-only
		/// </summary>
		private readonly bool _readOnly;

		/// <summary>
		/// The parent rules assembly that this assembly inherits. Game assemblies inherit the engine assembly, and the engine assembly inherits nothing.
		/// </summary>
		public RulesAssembly? Parent { get; }

		/// <summary>
		/// Whether the modules and targets of the engine assembly, at the root of the parent chain, are read-only
		/// </summary>
		internal bool IsEngineReadOnly => Parent?.IsEngineReadOnly ?? _readOnly;

		/// <summary>
		/// The set of files that were compiled to create this assembly
		/// </summary>
		public IEnumerable<FileReference>? AssemblySourceFiles { get; }

		/// <summary>
		/// Any preprocessor defines that were set when this assembly was created
		/// </summary>
		public IEnumerable<string>? PreprocessorDefines { get; }

		/// <summary>
		/// Constructor. Compiles a rules assembly from the given source files.
		/// </summary>
		/// <param name="scope">The scope of items created by this assembly</param>
		/// <param name="baseDirs">The base directories for this assembly</param>
		/// <param name="plugins">All the plugins included in this assembly</param>
		/// <param name="moduleFileToContext">List of module files to compile</param>
		/// <param name="targetFiles">List of target files to compile</param>
		/// <param name="assemblyFileName">The output path for the compiled assembly</param>
		/// <param name="containsEngineModules">Whether this assembly contains engine modules. Used to initialize the default value for ModuleRules.bTreatAsEngineModule.</param>
		/// <param name="defaultBuildSettings">Optional override for the default build settings version for modules created from this assembly.</param>
		/// <param name="readOnly">Whether the modules and targets in this assembly are installed, and should be created with the bUsePrecompiled flag set</param> 
		/// <param name="skipCompile">Whether to skip compiling this assembly</param>
		/// <param name="forceCompile">Whether to always compile this assembly</param>
		/// <param name="parent">The parent rules assembly</param>
		/// <param name="logger"></param>
		internal RulesAssembly(RulesScope scope, IReadOnlyList<DirectoryReference> baseDirs, IReadOnlyList<PluginInfo> plugins, IReadOnlyDictionary<FileReference, ModuleRulesContext> moduleFileToContext, IReadOnlyList<FileReference> targetFiles, FileReference assemblyFileName, bool containsEngineModules, BuildSettingsVersion? defaultBuildSettings, bool readOnly, bool skipCompile, bool forceCompile, RulesAssembly? parent, ILogger logger)
		{
			_scope = scope;
			_baseDirs = baseDirs;
			_plugins = plugins;
			_moduleFileToContext = moduleFileToContext;
			_containsEngineModules = containsEngineModules;
			_defaultBuildSettings = defaultBuildSettings;
			_readOnly = readOnly;
			Parent = parent;

			// Find all the source files
			HashSet<FileReference> assemblySourceFilesHashSet = [];
			assemblySourceFilesHashSet.UnionWith(moduleFileToContext.Keys);
			assemblySourceFilesHashSet.UnionWith(targetFiles);
			AssemblySourceFiles = assemblySourceFilesHashSet;

			// Compile the assembly
			if (AssemblySourceFiles.Any())
			{
				// Add the parent assemblies as references so they can be used
				List<string>? referencedAssembies = null;
				RulesAssembly? currentParent = parent;
				while (currentParent != null)
				{
					if (currentParent._compiledAssembly != null)
					{
						referencedAssembies ??= [];

						referencedAssembies.Add(currentParent._compiledAssembly.Location);
					}
					currentParent = currentParent.Parent;
				}

				PreprocessorDefines = GetPreprocessorDefinitions();
				_compiledAssembly = DynamicCompilation.CompileAndLoadAssembly(assemblyFileName, AssemblySourceFiles, logger, referencedAssembies: referencedAssembies, preprocessorDefines: PreprocessorDefines, doNotCompile: skipCompile, forceCompile: forceCompile);
			}

			// Setup the module map
			Dictionary<string, FileReference> moduleNameToModuleFileDict = new(StringComparer.InvariantCultureIgnoreCase);
			_moduleNameToModuleFile = moduleNameToModuleFileDict;
			foreach (FileReference moduleFile in moduleFileToContext.Keys)
			{
				string moduleName = moduleFile.GetFileNameWithoutAnyExtensions();
				if (!_moduleNameToModuleFile.ContainsKey(moduleName))
				{
					moduleNameToModuleFileDict.Add(moduleName, moduleFile);
				}
			}

			// Setup the target map
			Dictionary<string, FileReference> targetNameToTargetFileDict = new(StringComparer.InvariantCultureIgnoreCase);
			_targetNameToTargetFile = targetNameToTargetFileDict;
			foreach (FileReference targetFile in targetFiles)
			{
				string targetName = targetFile.GetFileNameWithoutAnyExtensions();
				if (!_targetNameToTargetFile.ContainsKey(targetName))
				{
					targetNameToTargetFileDict.Add(targetName, targetFile);
				}
			}

			// Write any deprecation warnings for methods overridden from a base with the [ObsoleteOverride] attribute. Unlike the [Obsolete] attribute, this ensures the message
			// is given because the method is implemented, not because it's called.
			if (_compiledAssembly != null)
			{
				Task.Run(() =>
				{
					//using ITimelineEvent timelineScope = Timeline.ScopeEvent("PrejitRules");
					ParallelQueue queue = new();
					foreach (Type compiledType in _compiledAssembly.GetTypes())
					{
						if (compiledType.BaseType == typeof(ModuleRules))
						{
							foreach (ConstructorInfo constructor in compiledType.GetConstructors())
							{
								ParameterInfo[] parameters = constructor.GetParameters();
								if (parameters.Length > 0)
								{
									if (parameters[0].ParameterType == typeof(ReadOnlyTargetRules))
									{
										queue.Enqueue(() => RuntimeHelpers.PrepareMethod(constructor.MethodHandle));
									}
								}
							}
						}
					}
					queue.Drain();
					//timelineScope.Finish();

					// Write out warnings as well
					foreach (Type compiledType in _compiledAssembly.GetTypes())
					{
						foreach (MethodInfo method in compiledType.GetMethods(BindingFlags.Instance | BindingFlags.Public | BindingFlags.DeclaredOnly))
						{
							ObsoleteOverrideAttribute? attribute = method.GetCustomAttribute<ObsoleteOverrideAttribute>(true);
							if (attribute != null)
							{
								FileReference? location;
								if (!TryGetFileNameFromType(compiledType, out location))
								{
									location = new FileReference(_compiledAssembly.Location);
								}
								logger.LogWarning("{Location}: warning: {AttributeMessage}", location, attribute.Message);
							}
						}
						if (compiledType.BaseType == typeof(ModuleRules))
						{
							ConstructorInfo? constructor = compiledType.GetConstructor([typeof(TargetInfo)]);
							if (constructor != null)
							{
								FileReference? location;
								if (!TryGetFileNameFromType(compiledType, out location))
								{
									location = new FileReference(_compiledAssembly.Location);
								}
								logger.LogWarning("{Location}: warning: Module constructors should take a ReadOnlyTargetRules argument (rather than a TargetInfo argument) and pass it to the base class constructor from 4.15 onwards. Please update the method signature.", location);
							}
						}
					}
				});
			}
		}

		/// <summary>
		/// Determines if the given path is read-only
		/// </summary>
		/// <param name="location">The location to check</param>
		/// <returns>True if the path is read-only, false otherwise</returns>
		public bool IsReadOnly(FileSystemReference location)
		{
			if (_baseDirs.Any(x => location.IsUnderDirectory(x)))
			{
				return _readOnly;
			}
			else if (Parent != null)
			{
				return Parent.IsReadOnly(location);
			}
			else
			{
				return false;
			}
		}

		/// <summary>
		/// Finds all the preprocessor definitions that need to be set for the current engine.
		/// </summary>
		/// <returns>List of preprocessor definitions that should be set</returns>
		public static List<string> GetPreprocessorDefinitions()
		{
			List<string> preprocessorDefines = ["WITH_FORWARDED_MODULE_RULES_CTOR", "WITH_FORWARDED_TARGET_RULES_CTOR"];

			// Define macros for the Unreal engine version, starting with 4.17
			// Assumes the current MajorVersion is 6
			BuildVersion? version;
			if (BuildVersion.TryRead(BuildVersion.GetDefaultFileName(), out version))
			{
				for (int minorVersion = 17; minorVersion <= 27; minorVersion++)
				{
					preprocessorDefines.Add(String.Format("UE_4_{0}_OR_LATER", minorVersion));
				}
				for (int minorVersion = 0; minorVersion <= 10; minorVersion++)
				{
					preprocessorDefines.Add(String.Format("UE_5_{0}_OR_LATER", minorVersion));
				}
				for (int minorVersion = 0; minorVersion <= version.MinorVersion; minorVersion++)
				{
					preprocessorDefines.Add(String.Format("UE_6_{0}_OR_LATER", minorVersion));
				}
			}
			return preprocessorDefines;
		}

		/// <summary>
		/// Fills a list with all the module names in this assembly (or its parent)
		/// </summary>
		/// <param name="moduleNames">List to receive the module names</param>
		public void GetAllModuleNames(List<string> moduleNames)
		{
			Parent?.GetAllModuleNames(moduleNames);
			if (_compiledAssembly != null)
			{
				moduleNames.AddRange(_compiledAssembly.GetTypes().Where(x => x.IsClass && x.IsSubclassOf(typeof(ModuleRules)) && _moduleNameToModuleFile.ContainsKey(x.Name)).Select(x => x.Name));
			}
		}

		/// <summary>
		/// Fills a list with all the target names in this assembly
		/// </summary>
		/// <param name="targetNames">List to receive the target names</param>
		/// <param name="includeParentAssembly">Whether to include targets in the parent assembly</param>
		public void GetAllTargetNames(List<string> targetNames, bool includeParentAssembly)
		{
			if (Parent != null && includeParentAssembly)
			{
				Parent.GetAllTargetNames(targetNames, true);
			}
			targetNames.AddRange(_targetNameToTargetFile.Keys);
		}

		/// <summary>
		/// Tries to get the filename that declared the given type
		/// </summary>
		/// <param name="existingType"></param>
		/// <param name="file"></param>
		/// <returns>True if the type was found, false otherwise</returns>
		public bool TryGetFileNameFromType(Type existingType, [NotNullWhen(true)] out FileReference? file)
		{
			if (existingType.Assembly == _compiledAssembly)
			{
				string name = existingType.Name;
				if (_moduleNameToModuleFile.TryGetValue(name, out file))
				{
					return true;
				}

				string nameWithoutTarget = name;
				if (nameWithoutTarget.EndsWith("Target", StringComparison.Ordinal))
				{
					nameWithoutTarget = nameWithoutTarget.Substring(0, nameWithoutTarget.Length - 6);
				}
				if (_targetNameToTargetFile.TryGetValue(nameWithoutTarget, out file))
				{
					return true;
				}
			}
			else
			{
				if (Parent != null && Parent.TryGetFileNameFromType(existingType, out file))
				{
					return true;
				}
			}

			file = null;
			return false;
		}

		/// <summary>
		/// Gets the source file containing rules for the given module
		/// </summary>
		/// <param name="moduleName">The name of the module</param>
		/// <returns>The filename containing rules for this module, or an empty string if not found</returns>
		public FileReference? GetModuleFileName(string moduleName)
		{
			FileReference? moduleFile;
			if (_moduleNameToModuleFile.TryGetValue(moduleName, out moduleFile))
			{
				return moduleFile;
			}
			else
			{
				return Parent?.GetModuleFileName(moduleName);
			}
		}

		/// <summary>
		/// Gets the type defining rules for the given module
		/// </summary>
		/// <param name="moduleName">The name of the module</param>
		/// <returns>The rules type for this module, or null if not found</returns>
		public Type? GetModuleRulesType(string moduleName)
		{
			if (_moduleNameToModuleFile.ContainsKey(moduleName))
			{
				return GetModuleRulesTypeInternal(moduleName);
			}
			else
			{
				return Parent?.GetModuleRulesType(moduleName);
			}
		}

		private readonly ConcurrentDictionary<string, Type?> _moduleNameToType = [];

		/// <summary>
		/// Gets the type defining rules for the given module within this assembly
		/// </summary>
		/// <param name="moduleName">The name of the module</param>
		/// <returns>The rules type for this module, or null if not found</returns>
		private Type? GetModuleRulesTypeInternal(string moduleName)
		{
			return _moduleNameToType.GetOrAdd(moduleName, moduleName =>
			{
				// The build module must define a type named 'Rules' that derives from our 'ModuleRules' type.  
				Type? rulesObjectType = _compiledAssembly?.GetType(moduleName);
				if (rulesObjectType == null)
				{
					// Temporary hack to avoid System namespace collisions
					// @todo projectfiles: Make rules assemblies require namespaces.
					rulesObjectType = _compiledAssembly?.GetType("UnrealBuildTool.Rules." + moduleName);
				}
				return rulesObjectType;
			});
		}

		/// <summary>
		/// Gets the source file containing rules for the given target
		/// </summary>
		/// <param name="targetName">The name of the target</param>
		/// <returns>The filename containing rules for this target, or an empty string if not found</returns>
		public FileReference? GetTargetFileName(string targetName)
		{
			FileReference? targetFile;
			if (_targetNameToTargetFile.TryGetValue(targetName, out targetFile))
			{
				return targetFile;
			}
			else
			{
				return Parent?.GetTargetFileName(targetName);
			}
		}

		/// <summary>
		/// Creates an instance of a module rules descriptor object for the specified module name
		/// </summary>
		/// <param name="moduleName">Name of the module</param>
		/// <param name="target">Information about the target associated with this module</param>
		/// <param name="referenceChain">Chain of references leading to this module</param>
		/// <param name="logger">Logger for output</param>
		/// <returns>Compiled module rule info</returns>
		public ModuleRules CreateModuleRules(string moduleName, ReadOnlyTargetRules target, ReferenceChain referenceChain, ILogger logger)
		{
			// A module tests target builds the tested module as itself, next to the launch module that wraps its tests
			string requestedName = moduleName;
			bool isPlainModule = target.InnerTestTargetRules?.ModuleTestsTarget == true && moduleName != target.LaunchModuleName;
			if (target.IsTestTarget && !target.ExplicitTestsTarget && !isPlainModule)
			{
				moduleName = TargetDescriptor.GetTestedName(moduleName);
			}

			// Currently, we expect the user's rules object type name to be the same as the module name
			string moduleTypeName = moduleName;

			// Make sure the base module file is known to us
			FileReference? moduleFileName;
			if (!_moduleNameToModuleFile.TryGetValue(moduleTypeName, out moduleFileName))
			{
				if (Parent == null)
				{
					throw new CompilationResultException(CompilationResult.RulesError, KnownLogEvents.RulesAssembly, "Could not find definition for module '{ModuleTypeName}', (referenced via {ReferenceChain})", moduleTypeName, referenceChain.Format());
				}
				else
				{
					return Parent.CreateModuleRules(requestedName, target, referenceChain, logger);
				}
			}

			// get the standard Rules object class from the assembly
			Type baseRulesObjectType = GetModuleRulesTypeInternal(moduleTypeName)!;

			// look around for platform/group modules that we will use instead of the basic module
			Type? platformRulesObjectType = GetModuleRulesTypeInternal(moduleTypeName + "_" + target.Platform.ToString());
			if (platformRulesObjectType == null)
			{
				foreach (UnrealPlatformGroup group in UEBuildPlatform.GetPlatformGroups(target.Platform))
				{
					// look to see if the group has an override
					Type? groupRulesObjectType = GetModuleRulesTypeInternal(moduleName + "_" + group.ToString());

					// we expect only one platform group to be found in the extensions
					if (groupRulesObjectType != null && platformRulesObjectType != null)
					{
						throw new CompilationResultException(CompilationResult.RulesError, KnownLogEvents.RulesAssembly, "Found multiple platform group overrides ({GroupRulesName} and {PlatformRulesName}) for module {ModuleName} without a platform specific override. Create a platform override with the class hierarchy as needed.",
							groupRulesObjectType.Name, platformRulesObjectType.Name, moduleName);
					}
					// remember the platform group if we found it, but keep searching to verify there isn't more than one
					if (groupRulesObjectType != null)
					{
						platformRulesObjectType = groupRulesObjectType;
					}
				}
			}

			// verify that we aren't creating a platform module when we definitely don't want it
			if (target.OptedInModulePlatforms != null)
			{
				// figure out what platforms/groups aren't allowed with this opted in list
				List<string> disallowedPlatformsAndGroups = Utils.MakeListOfUnsupportedPlatforms([.. target.OptedInModulePlatforms], false, logger);

				// check if the module file is disallowed
				if (moduleFileName.ContainsAnyNames(disallowedPlatformsAndGroups, Unreal.EngineDirectory) ||
					(target.ProjectFile != null && moduleFileName.ContainsAnyNames(disallowedPlatformsAndGroups, target.ProjectFile.Directory)))
				{
					throw new CompilationResultException(CompilationResult.RulesError, KnownLogEvents.RulesAssembly, "Platform module file {ModuleFileName} is not allowed (only platforms '{Platforms}', and their groups, are allowed. This indicates a module reference not being checked with something like IsPlatformAvailableForTarget()).",
						moduleFileName, String.Join(",", target.OptedInModulePlatforms));
				}
			}

			// Figure out the best rules object to use
			Type? rulesObjectType = platformRulesObjectType ?? baseRulesObjectType;
			if (rulesObjectType == null)
			{
				throw new CompilationResultException(CompilationResult.RulesError, KnownLogEvents.RulesAssembly, "Expecting to find a type to be declared in a module rules named '{ModuleTypeName}' in '{AssemblyName}'.  This type must derive from the 'ModuleRules' type defined by UnrealBuildTool.",
					moduleTypeName, _compiledAssembly?.FullName ?? "Unknown Assembly");
			}

			// Create an instance of the module's rules object
			try
			{
				// Create an uninitialized ModuleRules object and set some defaults.
				ModuleRules rulesObject = (ModuleRules)RuntimeHelpers.GetUninitializedObject(rulesObjectType);

				// even if we created a platform-extension version of the module rules, we are pretending to be
				// the base type, so that no one else needs to manage this
				rulesObject.Name = moduleName;
				rulesObject.File = moduleFileName;
				rulesObject.Directory = moduleFileName.Directory;
				rulesObject.Context = _moduleFileToContext[rulesObject.File];
				rulesObject._plugin = rulesObject.Context.Plugin;
				rulesObject.bTreatAsEngineModule = _containsEngineModules;
				if (_defaultBuildSettings.HasValue)
				{
					rulesObject.DefaultBuildSettings = _defaultBuildSettings.Value;
				}
				rulesObject.bPrecompile = (rulesObject.bTreatAsEngineModule || moduleName.Equals("UnrealGame", StringComparison.OrdinalIgnoreCase)) && target.bPrecompile;
				rulesObject.bUsePrecompiled = _readOnly;
				rulesObject._rulesAssembly = this;
				rulesObject._directoriesForModuleSubClasses = [];
				rulesObject._directoriesForModuleSubClasses.Add(baseRulesObjectType, rulesObject.Directory);

				// go up the type hierarchy (if there is a hierarchy), looking for any extra directories for the module
				if (rulesObjectType != baseRulesObjectType && rulesObjectType != typeof(ModuleRules))
				{
					Type subType = rulesObjectType;

					rulesObject.SubclassRules = [];
					while (subType != baseRulesObjectType)
					{
						FileReference? subTypeFileName;
						if (TryGetFileNameFromType(subType, out subTypeFileName))
						{
							rulesObject._directoriesForModuleSubClasses.Add(subType, subTypeFileName.Directory);
							rulesObject.SubclassRules.Add(subTypeFileName.FullName);
						}
						if (subType.BaseType == null)
						{
							throw new CompilationResultException(CompilationResult.RulesError, KnownLogEvents.RulesAssembly, "{TypeName} is not derived from {BaseTypeName}", rulesObjectType.Name, baseRulesObjectType.Name);
						}
						subType = subType.BaseType;
					}
				}

				// Call the constructor
				ConstructorInfo? constructor = rulesObjectType.GetConstructor([typeof(ReadOnlyTargetRules)]);
				if (constructor == null)
				{
					throw new CompilationResultException(CompilationResult.RulesError, KnownLogEvents.RulesAssembly, "No valid constructor found for {ModuleName}.", moduleName);
				}

				// Add the parent assemblies to the assembly cache so the types in them can be used when the constructor is called
				RulesAssembly? currentParent = Parent;
				while (currentParent != null)
				{
					if (currentParent._compiledAssembly != null)
					{
						EpicGames.Core.AssemblyUtils.AddFileToAssemblyCache(currentParent._compiledAssembly.Location);
					}
					currentParent = currentParent.Parent;
				}

				constructor.Invoke(rulesObject, [target]);

				// The precompiled library has the engine target's settings, so compile from source when there is a project and the source is installed
				rulesObject.bUsePrecompiled = rulesObject.bUsePrecompiled && !(rulesObject.bCompileAsProjectModuleForSharedMonolithic && target.LinkType == TargetLinkType.Monolithic && target.ProjectFile != null && DirectoryReference.EnumerateFiles(rulesObject.Directory, "*.cpp", SearchOption.AllDirectories).Any());

				if (target.IsTestTarget && !rulesObject.IsTestModule && !isPlainModule)
				{
					if (!target.ExplicitTestsTarget)
					{
						if (target.LaunchModuleName != null && moduleName == TargetDescriptor.GetTestedName(target.LaunchModuleName))
						{
							if (target.SelectedTestModuleNames.Count > 0)
							{
								rulesObject = new TestModuleRules(rulesObject, [.. target.SelectedTestModuleNames]);
							}
							else
							{
								rulesObject = new TestModuleRules(rulesObject);
							}
						}
					}
					rulesObject.PrepareModuleForTests();
				}

				return rulesObject;
			}
			catch (Exception ex)
			{
				Exception messageEx = (ex is TargetInvocationException && ex.InnerException != null) ? ex.InnerException : ex;
				throw new CompilationResultException(CompilationResult.RulesError, ex, KnownLogEvents.RulesAssembly, "Unable to instantiate module '{ModuleName}': {ExceptionMessage}\n(referenced via {ReferenceChain})", moduleName, messageEx.ToString(), referenceChain.Format());
			}
		}

		/// <summary>
		/// Construct an instance of the given target rules
		/// Will return null if the requested type name does not exist in the assembly 
		/// </summary>
		/// <param name="typeName">Type name of the target rules</param>
		/// <param name="targetInfo">Target configuration information to pass to the constructor</param>
		/// <param name="logger">Logger for output</param>
		/// <param name="isTestTarget">If building a low level tests target</param>
		/// <param name="validationOptions">Controls validation of target and SDK</param>
		/// <returns>Instance of the corresponding TargetRules or null if requested type name does not exist</returns>
		protected TargetRules? CreateTargetRulesInstance(string typeName, TargetInfo targetInfo, ILogger logger, bool isTestTarget = false, TargetRulesValidationOptions validationOptions = TargetRulesValidationOptions.ValidateTargetAndSDK)
		{
			// The build module must define a type named '<TargetName>Target' that derives from our 'TargetRules' type.  
			// A module without a target of its name gets the target that builds its tests.
			bool isModuleTests = !_targetNameToTargetFile.ContainsKey(targetInfo.Name);
			Type? baseRulesType = isModuleTests ? typeof(ModuleTestsTargetRules) : _compiledAssembly?.GetType(typeName);
			if (baseRulesType == null)
			{
				return null;
			}

			// Look for platform/group rules that we will use instead of the base rules
			string platformRulesName = targetInfo.Name + "_" + targetInfo.Platform.ToString();
			Type? platformRulesType = _compiledAssembly?.GetType(typeName + "_" + targetInfo.Platform.ToString());
			if (platformRulesType == null)
			{
				foreach (UnrealPlatformGroup group in UEBuildPlatform.GetPlatformGroups(targetInfo.Platform))
				{
					// look to see if the group has an override
					string groupRulesName = targetInfo.Name + "_" + group.ToString();
					Type? groupRulesObjectType = _compiledAssembly?.GetType(typeName + "_" + group.ToString());

					// we expect only one platform group to be found in the extensions
					if (groupRulesObjectType != null && platformRulesType != null)
					{
						throw new CompilationResultException(CompilationResult.RulesError, KnownLogEvents.RulesAssembly, "Found multiple platform group overrides ({GroupRulesName} and {PlatformRulesName}) for rules {TypeName} without a platform specific override. Create a platform override with the class hierarchy as needed.",
							groupRulesObjectType.Name, platformRulesType.Name, typeName);
					}
					// remember the platform group if we found it, but keep searching to verify there isn't more than one
					if (groupRulesObjectType != null)
					{
						platformRulesName = groupRulesName;
						platformRulesType = groupRulesObjectType;
					}
				}
			}
			if (platformRulesType != null && !platformRulesType.IsSubclassOf(baseRulesType))
			{
				throw new CompilationResultException(CompilationResult.RulesError, KnownLogEvents.RulesAssembly, "Expecting {PlatformRulesType} to be a specialization of {BaseRulesType}", platformRulesType, baseRulesType);
			}

			// Create an instance of the module's rules object, and set some defaults before calling the constructor.
			Type rulesType = platformRulesType ?? baseRulesType;
			FileReference baseFile = isModuleTests ? _moduleNameToModuleFile[targetInfo.Name] : _targetNameToTargetFile[targetInfo.Name];
			FileReference platformFile = _targetNameToTargetFile.TryGetValue(platformRulesName, out FileReference? platformTargetFile) ? platformTargetFile : baseFile;
			TargetRules rules = TargetRules.Create(rulesType, targetInfo, baseFile, platformFile, _targetNameToTargetFile.Values, _defaultBuildSettings, logger);
			bool validateTarget = validationOptions == TargetRulesValidationOptions.ValidateTargetAndSDK || validationOptions == TargetRulesValidationOptions.ValidateTargetOnly;
			bool validateSDK = validationOptions == TargetRulesValidationOptions.ValidateTargetAndSDK || validationOptions == TargetRulesValidationOptions.ValidateSDKOnly;

			// Set the default overriddes for the configured target type
			rules.SetOverridesForTargetType();

			// Set the final value for the link type in the target rules
			if (rules.LinkType == TargetLinkType.Default)
			{
				throw new CompilationResultException(CompilationResult.RulesError, KnownLogEvents.RulesAssembly, "TargetRules.LinkType should be inferred from TargetType");
			}

			// Setup utrace for Shader Compiler Worker
			if (rules.bShaderCompilerWorkerTrace)
			{
				rules.GlobalDefinitions.Add("USE_SHADER_COMPILER_WORKER_TRACE=1");
			}
			else
			{
				rules.GlobalDefinitions.Add("USE_SHADER_COMPILER_WORKER_TRACE=0");
			}

			// Set a macro if we allow using generated inis
			if (!rules.bAllowGeneratedIniWhenCooked)
			{
				rules.GlobalDefinitions.Add("DISABLE_GENERATED_INI_WHEN_COOKED=1");
			}

			if (!rules.bAllowNonUFSIniWhenCooked)
			{
				rules.GlobalDefinitions.Add("DISABLE_NONUFS_INI_WHEN_COOKED=1");
			}

			if (rules.bDisableUnverifiedCertificates)
			{
				rules.GlobalDefinitions.Add("DISABLE_UNVERIFIED_CERTIFICATE_LOADING=1");
			}

			if (rules.bRequireObjectPtrForAddReferencedObjects)
			{
				rules.GlobalDefinitions.Add("UE_REFERENCE_COLLECTOR_REQUIRE_OBJECTPTR=1");
			}

			// Until VNI fully supports the new VM, we need the ability to have both the old and new
			// available in some rare cases.  If we are using the old VM and the target hasn't overridden
			// the new VM define, then set the define based on the old VM flag.
			if (!rules.GlobalDefinitions.Any(x => x.StartsWith("WITH_VERSE_VM=", StringComparison.Ordinal)))
			{
				rules.GlobalDefinitions.Add($"WITH_VERSE_VM={(rules.bUseVerseBPVM ? 0 : 1)}");
			}

			if (validateTarget)
			{
				// Delayed-fixup of TargetBuildEnvironment.UniqueIfNeeded
				rules.UpdateBuildEnvironmentIfNeeded(this, targetInfo.Arguments, logger);

				// Set the default value for whether to use the shared build environment
				if (rules.BuildEnvironment == TargetBuildEnvironment.Unique && Unreal.IsEngineInstalled())
				{
					throw new CompilationResultException(CompilationResult.RulesError, KnownLogEvents.RulesAssembly, "Targets with a unique build environment cannot be built with an installed engine.");
				}

				// Ensure SharedEnvironmentBaseTargetName exists
				if (rules.SharedEnvironmentBaseTargetName != null && GetTargetFileName(rules.SharedEnvironmentBaseTargetName) == null)
				{
					throw new CompilationResultException(CompilationResult.RulesError, KnownLogEvents.RulesAssembly, "Target '{TargetName}' declares SharedEnvironmentBaseTargetName '{BaseTargetName}', but no target rules file of that name was found in rules assembly '{RulesAssembly}' or its parents.Return null to use the default baseline for the target's TargetType.", targetInfo.Name, rules.SharedEnvironmentBaseTargetName, _compiledAssembly?.FullName ?? "Unknown Assembly");
				}
			}

			// Automatically include CoreUObject
			if (rules.bCompileAgainstEngine)
			{
				rules.bCompileAgainstCoreUObject = true;
			}

			if (rules.Type == TargetType.Editor)
			{
				rules.bBuildWithEditorOnlyData = true; // Must have editor only data if building the editor.
				rules.bCompileAgainstEditor = true;
			}

			// Apply the override to force debug info to be enabled
			if (rules.bForceDebugInfo)
			{
				rules.DebugInfo = DebugInfoMode.Full;
				rules.bOmitPCDebugInfoInDevelopment = false;
			}

			// A PE image names its internal-linkage AutoRTFM coverage flags only through the debug information of the translation
			// unit that defines them, so a coverage build keeps debug information for every module and for generated code. A target
			// with no debug information at all is refused when it is built.
			if (rules.bAutoRTFMCoverage && rules.bUseAutoRTFMCompiler && rules.Platform.IsInGroup(UnrealPlatformGroup.Microsoft) && rules.DebugInfo != DebugInfoMode.None)
			{
				rules.DebugInfo = DebugInfoMode.Full;
				rules.DisableDebugInfoModules.Clear();
				rules.DisableDebugInfoPlugins.Clear();
				rules.bDisableDebugInfoForGeneratedCode = false;
			}

			// Static analysis produces no object files and links nothing, so the merged modules export/link actions have no inputs
			if (rules.bMergeModules && rules.StaticAnalyzer != StaticAnalyzer.None)
			{
				logger.LogDebug("Disabling bMergeModules for {Target} since static analysis is enabled", rules.Name);
				rules.bMergeModules = false;
			}

			// If merging modules, force modular and strip exports
			if (rules.bMergeModules)
			{
				rules.BuildEnvironment = TargetBuildEnvironment.Unique;
				rules.LinkType = TargetLinkType.Modular;
				rules.bStripExports = true;
				UEBuildPlatform.GetBuildPlatform(rules.Platform).ValidateMergedTarget(rules);
			}

			// if the Target has opted in only some platforms, disable any plugins of other platforms (there may be editor, etc, modules that
			// will just add themselves, with no other reference to be able to remove them, other than disabling them here)
			if (rules.OptedInModulePlatforms != null)
			{
				// figure out what platforms/groups aren't allowed with this opted in list
				List<string> disallowedPlatformsAndGroups = Utils.MakeListOfUnsupportedPlatforms([.. rules.OptedInModulePlatforms], false, logger);

				// This is really slow (disallow list can contain 20 items and there can be 1000 plugins with long paths.. so search space is huuuuge)
				// Use a bloom filter to minimize the expensive testing
				BloomFilter bloomFilter = new();
				bloomFilter.AddRange(disallowedPlatformsAndGroups);

				DirectoryReference? projectDir = rules.ProjectFile?.Directory;

				// look in all plugins' paths to see if any disallowed
				List<PluginInfo> disallowedPluginsList = [];

				foreach (PluginSet set in EnumeratePlugins())
				{
					if (set.ChoiceVersion == null)
					{
						continue;
					}

					PluginInfo info = set.ChoiceVersion;

					bool mightContain = false;
					if (info.File.IsUnderDirectory(Unreal.EngineDirectory))
					{
						ReadOnlySpan<char> span = info.File.FullName.AsSpan(Unreal.EngineDirectory.FullName.Length + 1);
						if (bloomFilter.MightContainSubString(span, Path.DirectorySeparatorChar))
						{
							mightContain = true;
						}
					}

					if (!mightContain && projectDir != null && info.File.IsUnderDirectory(projectDir))
					{
						ReadOnlySpan<char> span = info.File.FullName.AsSpan(projectDir.FullName.Length + 1);
						if (bloomFilter.MightContainSubString(span, Path.DirectorySeparatorChar))
						{
							mightContain = true;
						}
					}

					if (mightContain)
					{
						if (info.File.ContainsAnyNames(disallowedPlatformsAndGroups, Unreal.EngineDirectory) ||
						(projectDir != null && info.File.ContainsAnyNames(disallowedPlatformsAndGroups, projectDir)))
						{
							disallowedPluginsList.Add(info);
						}
					}
				}

				disallowedPluginsList.ForEach(x => logger.LogDebug("Disallowing non-opted-in platform plugin {PluginFile}", x.File));
				// and, disable these plugins
				rules.DisablePlugins.AddRange(disallowedPluginsList.Select(x => x.Name));
			}

			// Allow the platform to finalize the settings
			if (validateTarget)
			{
				UEBuildPlatform platform = UEBuildPlatform.GetBuildPlatform(rules.Platform);

				if (rules.bCSPGOProfile)
				{
					if (!platform.SupportsContextSensitivePGO())
					{
						throw new BuildException("Context-sensitive PGO (-CSPGOProfile) is not supported on {0}.", rules.Platform);
					}
					if (!rules.bPGOOptimize)
					{
						throw new BuildException("-CSPGOProfile requires -PGOOptimize.");
					}
				}

				platform.ValidateTarget(rules);

				// Resolve PGO availability after ValidateTarget (so the compiler is finalized)
				platform.ValidatePGOProfileData(rules);
			}

			// make sure any SDK overrides are valid
			if (validateSDK)
			{
				ValidateSDKs(rules);
			}

			// Some platforms may *require* monolithic compilation...
			if (rules.LinkType != TargetLinkType.Monolithic && UEBuildPlatform.PlatformRequiresMonolithicBuilds(rules.Platform))
			{
				throw new CompilationResultException(CompilationResult.RulesError, KnownLogEvents.RulesAssembly, "{RulesName}: {RulesPlatform} does not support modular builds", rules.Name, rules.Platform);
			}

			if (isTestTarget)
			{
				rules = TestTargetRules.Create(rules, targetInfo);

				// Create returns a new rules object that the platform has not validated
				if (validateTarget)
				{
					UEBuildPlatform.GetBuildPlatform(rules.Platform).ValidateTarget(rules);
				}
			}

			return rules;
		}

		private static void ValidateSDKs(TargetRules rules)
		{
			// ask if each plaform SDK matters to this target

			foreach (UnrealTargetPlatform platform in UnrealTargetPlatform.GetValidPlatforms())
			{
				if (!rules.IsSDKVersionRelevant(platform))
				{
					continue;
				}

				UEBuildPlatformSDK? sdk = UEBuildPlatformSDK.GetSDKForPlatform(platform.ToString());
				if (sdk == null)
				{
					continue;
				}

				if (sdk.HasSDKOverride)
				{
					// if the target doesn't allow for an override at all, error
					if (!rules.AllowsPerProjectSDKVersion())
					{
						throw new CompilationResultException(CompilationResult.RulesError, KnownLogEvents.RulesAssembly, "Target {RulesName} is being built with a overridden {Platform} SDK version to '{SdkVersion}', but this target is not allowed - likely due to a modular build using a Shared BuildEnvironment. If this target doesn't care about SDK versions, set 'bAreTargetSDKVersionsRelevantOverride = false' in your Target.cs file. Be aware this could cause confusion with multiple targets fighting over shared modules.",
							rules.Name, platform, sdk.GetMainVersion());
					}

					// check to see if the project _doesn't_ override the SDK version (if it did, this was already handled during early processing)
					if (rules.ProjectFile == null || !sdk.ProjectsThatOverrodeSDK.Contains(rules.ProjectFile))
					{
						string overrideProject = sdk.ProjectsThatOverrodeSDK[0].GetFileNameWithoutAnyExtensions();
						throw new CompilationResultException(CompilationResult.RulesError, KnownLogEvents.RulesAssembly, "Target {RulesName} is using default {Platform} SDK version, but another target (probably {OverrideProject}) has overridden the SDK version to '{SdkVersion}'. If this target doesn't care about SDK versions, set 'bAreTargetSDKVersionsRelevantOverride = false' in your Target.cs file",
							rules.Name, platform, overrideProject, sdk.GetMainVersion());
					}
				}
			}
		}

		/// <summary>
		/// Creates a target rules object for the specified target name.
		/// </summary>
		/// <param name="targetName">Name of the target</param>
		/// <param name="platform">Platform being compiled</param>
		/// <param name="configuration">Configuration being compiled</param>
		/// <param name="architectures">Architectures being built</param>
		/// <param name="projectFile">Path to the project file for this target</param>
		/// <param name="arguments">Command line arguments for this target</param>
		/// <param name="inLogger"></param>
		/// <param name="isTestTarget">If building a low level test target</param>
		/// <param name="validationOptions">Controls validation of target and SDK</param>
		/// <param name="intermediateEnvironment">Intermediate environment to use</param>
		/// <returns>The build target rules for the specified target</returns>
		public TargetRules CreateTargetRules(string targetName, UnrealTargetPlatform platform, UnrealTargetConfiguration configuration, UnrealArchitectures? architectures, FileReference? projectFile, CommandLineArguments? arguments, ILogger inLogger, bool isTestTarget = false, TargetRulesValidationOptions validationOptions = TargetRulesValidationOptions.ValidateTargetAndSDK, UnrealIntermediateEnvironment intermediateEnvironment = UnrealIntermediateEnvironment.Default)
		{
			return CreateTargetRules(targetName, platform, configuration, architectures, projectFile, arguments, inLogger, isTestTarget, validationOptions, intermediateEnvironment, null);
		}

		/// <summary>
		/// Creates a target rules object for the specified target name, with the given project generation context.
		/// </summary>
		/// <param name="targetName">Name of the target</param>
		/// <param name="platform">Platform being compiled</param>
		/// <param name="configuration">Configuration being compiled</param>
		/// <param name="architectures">Architectures being built</param>
		/// <param name="projectFile">Path to the project file for this target</param>
		/// <param name="arguments">Command line arguments for this target</param>
		/// <param name="inLogger">Logger for output, unused when generating project files</param>
		/// <param name="isTestTarget">If building a low level test target</param>
		/// <param name="validationOptions">Controls validation of target and SDK</param>
		/// <param name="intermediateEnvironment">Intermediate environment to use</param>
		/// <param name="generationContext">Project generation context of the target, or null for the values that the project generation statics give now</param>
		/// <returns>The build target rules for the specified target</returns>
		internal TargetRules CreateTargetRules(string targetName, UnrealTargetPlatform platform, UnrealTargetConfiguration configuration, UnrealArchitectures? architectures, FileReference? projectFile, CommandLineArguments? arguments, ILogger inLogger, bool isTestTarget, TargetRulesValidationOptions validationOptions, UnrealIntermediateEnvironment intermediateEnvironment, ProjectGenerationContext? generationContext)
		{
			if (isTestTarget)
			{
				targetName = TargetDescriptor.GetTestedName(targetName);
			}

			generationContext ??= ProjectGenerationContext.FromStatics();

			// Suppress TargetRules logging during project gen
			ILogger logger = generationContext.GenerateProjectFiles ? NullLogger.Instance : inLogger;

			architectures ??= UnrealArchitectureConfig.ForPlatform(platform).ActiveArchitectures(projectFile, targetName);

			// Test mode also takes the name of a module, as long as no target has that name
			bool foundTargetName = _targetNameToTargetFile.ContainsKey(targetName)
				|| (TestModuleRules.InTestMode && _moduleNameToModuleFile.ContainsKey(targetName) && GetTargetFileName(targetName) == null);
			if (foundTargetName == false)
			{
				if (Parent == null)
				{
					string exceptionMessage = "Couldn't find target rules file for target '{TargetName}' in rules assembly '{RulesAssembly}'" + Environment.NewLine;
					exceptionMessage += "Location: {AssemblyLocation}" + Environment.NewLine;
					if (_targetNameToTargetFile.Any())
					{
						exceptionMessage += "Target rules found:" + Environment.NewLine;
						foreach (KeyValuePair<string, FileReference> entry in _targetNameToTargetFile)
						{
							exceptionMessage += "\t" + entry.Key + " - " + entry.Value + Environment.NewLine;
						}
					}

					throw new CompilationResultException(CompilationResult.RulesError, KnownLogEvents.RulesAssembly, exceptionMessage,
						targetName, _compiledAssembly?.FullName ?? "Unknown Assembly", _compiledAssembly?.Location ?? "Unknown Location");
				}
				else
				{
					return Parent.CreateTargetRules(targetName, platform, configuration, architectures, projectFile, arguments, logger, isTestTarget, validationOptions, intermediateEnvironment, generationContext);
				}
			}

			// Currently, we expect the user's rules object type name to be the same as the module name + 'Target'
			string targetTypeName = targetName + "Target";

			// The build module must define a type named '<TargetName>Target' that derives from our 'TargetRules' type.  
			TargetRules? targetRules = CreateTargetRulesInstance(targetTypeName, new TargetInfo(targetName, platform, configuration, architectures, projectFile, arguments, intermediateEnvironment) { GenerationContext = generationContext }, logger, isTestTarget, validationOptions);

			if (targetRules == null)
			{
				throw new CompilationResultException(CompilationResult.RulesError, KnownLogEvents.RulesAssembly, "Expecting to find a type to be declared in a target rules named '{TargetTypeName}'.  This type must derive from the 'TargetRules' type defined by UnrealBuildTool.", targetTypeName);
			}

			return targetRules;
		}

		/// <summary>
		/// Determines a target name based on the type of target we're trying to build
		/// </summary>
		/// <param name="type">The type of target to look for</param>
		/// <param name="platform">The platform being built</param>
		/// <param name="configuration">The configuration being built</param>
		/// <param name="projectFile">Project file for the target being built</param>
		/// <param name="logger">Logger for output</param>
		/// <returns>Name of the target for the given type</returns>
		public string GetTargetNameByType(TargetType type, UnrealTargetPlatform platform, UnrealTargetConfiguration configuration, FileReference? projectFile, ILogger logger)
		{
			// Create all the targets in this assembly 
			List<string> matches = [];
			foreach (KeyValuePair<string, FileReference> targetPair in _targetNameToTargetFile)
			{
				TargetRules? rules = CreateTargetRulesInstance(targetPair.Key + "Target", new TargetInfo(targetPair.Key, platform, configuration, null, projectFile, null), logger);
				if (rules != null && rules.Type == type && !rules.bExplicitTargetForType)
				{
					matches.Add(targetPair.Key);
				}
			}

			// If we got a result, return it. If there were multiple results, fail.
			if (matches.Count == 0)
			{
				if (Parent == null)
				{
					throw new CompilationResultException(CompilationResult.RulesError, KnownLogEvents.RulesAssembly, "Unable to find target of type '{Type}' for project '{1}'", type, projectFile?.FullName ?? "NoProject");
				}
				else
				{
					return Parent.GetTargetNameByType(type, platform, configuration, projectFile, logger);
				}
			}
			else
			{
				if (matches.Count == 1)
				{
					return matches[0];
				}

				// attempt to get a default target (like DefaultEditorTarget) from the Engine.ini
				string keyName = $"Default{type}Target";
				string? defaultTargetName;
				// read in the engine config hierarchy and get the value
				ConfigHierarchy engineConfig = ConfigCache.ReadHierarchy(ConfigHierarchyType.Engine, projectFile?.Directory, platform);
				if (engineConfig.GetString("/Script/BuildSettings.BuildSettings", keyName, out defaultTargetName))
				{
					// if a value was found, make sure that this is one of the found targets
					if (matches.Contains(defaultTargetName))
					{
						return defaultTargetName;
					}
				}

				throw new CompilationResultException(CompilationResult.RulesError, KnownLogEvents.RulesAssembly, "Found multiple targets with TargetType={Type}: {Matches}.\nSpecify a default with a {KeyName} entry in [/Script/BuildSettings.BuildSettings] section of your DefaultEngine.ini", type, String.Join(", ", matches), keyName);
			}
		}

		/// <summary>
		/// Enumerates all the plugins that are available
		/// </summary>
		/// <returns></returns>
		public IEnumerable<PluginSet> EnumeratePlugins()
		{
			return global::UnrealBuildTool.Plugins.FilterPlugins(EnumeratePluginsInternal());
		}

		/// <summary>
		/// Enumerates all the plugins that are available
		/// </summary>
		/// <returns></returns>
		protected IEnumerable<PluginInfo> EnumeratePluginsInternal()
		{
			if (Parent == null)
			{
				return _plugins;
			}
			else
			{
				return _plugins.Concat(Parent.EnumeratePluginsInternal());
			}
		}

		/// <summary>
		/// Tries to find the ModuleRulesContext associated with a given module file
		/// </summary>
		internal ModuleRulesContext? TryGetContextForModule(FileReference moduleFile)
		{
			for (RulesAssembly? assembly = this; assembly != null; assembly = assembly.Parent)
			{
				if (assembly._moduleFileToContext.TryGetValue(moduleFile, out ModuleRulesContext? context))
				{
					return context;
				}
			}

			return null;
		}
	}
}
