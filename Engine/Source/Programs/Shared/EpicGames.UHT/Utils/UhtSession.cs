// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using System.Buffers;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Data;
using System.IO;
using System.IO.Enumeration;
using System.Linq;
using System.Reflection;
using System.Text;
using System.Text.Json;
using System.Text.RegularExpressions;
using System.Threading;
using System.Threading.Channels;
using System.Threading.Tasks;
using EpicGames.Core;
using EpicGames.Core.Pools;
using EpicGames.UHT.Parsers;
using EpicGames.UHT.Tables;
using EpicGames.UHT.Tokenizer;
using EpicGames.UHT.Types;
using EpicGames.UHT.Verse.Types;
using Microsoft.Extensions.Logging;
using OpenTelemetry.Trace;
using UnrealBuildBase;
using static UnrealBuildBase.UnrealBuildToolTelemetry;

namespace EpicGames.UHT.Utils
{

	/// <summary>
	/// A structure that represents an engine version.
	/// </summary>
	public struct EngineVersion
	{
		/// <summary>
		/// The major engine version.
		/// </summary>
		public int MajorVersion { get; set; } = 0;
		/// <summary>
		/// The minor engine version.
		/// </summary>
		public int MinorVersion { get; set; } = 0;
		/// <summary>
		/// The patch engine version.
		/// </summary>
		public int PatchVersion { get; set; } = 0;

		/// <summary>
		/// Build a default engine version (0.0.0).
		/// </summary>
		public EngineVersion() { }

		/// <summary>
		/// Build a new engine version with the given numbers.
		/// </summary>
		public EngineVersion(int major, int minor, int patch)
		{
			MajorVersion = major;
			MinorVersion = minor;
			PatchVersion = patch;
		}

		/// <summary>
		/// Compares this engine version to another one.
		/// </summary>
		/// <param name="other">The other engine version</param>
		/// <returns>Returns -1 if this version is less than the other, 1 if it is greater than the other, and 0 if they're equal</returns>
		public readonly int CompareTo(EngineVersion other)
		{
			if (MajorVersion != other.MajorVersion)
			{
				return MajorVersion.CompareTo(other.MajorVersion);
			}
			if (MinorVersion != other.MinorVersion)
			{
				return MinorVersion.CompareTo(other.MinorVersion);
			}
			if (PatchVersion != other.PatchVersion)
			{
				return PatchVersion.CompareTo(other.PatchVersion);
			}
			return 0;
		}

		/// <summary>
		/// Generates a string representation of the engine version.
		/// </summary>
		/// <returns></returns>
		public override readonly string ToString()
		{
			return String.Format("{0}.{1}.{2}", MajorVersion, MinorVersion, PatchVersion);
		}
	}

	/// <summary>
	/// Implementation of the export factory
	/// </summary>
	sealed class UhtExportFactory : IUhtExportFactory
	{
		public struct Output
		{
			public string FilePath { get; set; }
			public string TempFilePath { get; set; }
			public bool Saved { get; set; }
			public bool Written { get; set; }
		}

		/// <summary>
		/// UHT session
		/// </summary>
		private readonly UhtSession _session;

		/// <summary>
		/// Module associated with the plugin
		/// </summary>
		private readonly UHTManifest.Module? _pluginModule;

		/// <summary>
		/// Limiter for the number of files being saved to the reference directory.
		/// The OS can get swamped on high core systems
		/// </summary>
		private static readonly Semaphore s_writeRefSemaphore = new(32, 32);

		/// <summary>
		/// Requesting exporter
		/// </summary>
		public readonly UhtExporter Exporter;

		/// <summary>
		/// UHT Session
		/// </summary>
		public UhtSession Session => _session;

		/// <summary>
		/// Plugin module
		/// </summary>
		public UHTManifest.Module? PluginModule => _pluginModule;

		/// <summary>
		/// Collection of error from mismatches with the reference files
		/// </summary>
		public Dictionary<string, bool> ReferenceErrorMessages { get; } = [];

		/// <summary>
		/// List of export outputs
		/// </summary>
		public List<Output> Outputs { get; } = [];

		/// <summary>
		/// Guards Outputs during parallel exports
		/// </summary>
		private readonly Lock _outputsLock = new();

		/// <summary>
		/// Directory for the reference output
		/// </summary>
		public string ReferenceDirectory { get; set; } = String.Empty;

		/// <summary>
		/// Directory for the verify output
		/// </summary>
		public string VerifyDirectory { get; set; } = String.Empty;

		/// <summary>
		/// Collection of external dependencies
		/// </summary>
		public HashSet<string> ExternalDependencies { get; } = [];

		/// <summary>
		/// Create a new instance of the export factory
		/// </summary>
		/// <param name="session">UHT session</param>
		/// <param name="pluginModule">Plugin module</param>
		/// <param name="exporter">Exporter being run</param>
		public UhtExportFactory(UhtSession session, UHTManifest.Module? pluginModule, UhtExporter exporter)
		{
			_session = session;
			_pluginModule = pluginModule;
			Exporter = exporter;
			if (Session.ReferenceMode != UhtReferenceMode.None)
			{
				ReferenceDirectory = Path.Combine(Session.ReferenceDirectory, Exporter.Name);
				VerifyDirectory = Path.Combine(Session.VerifyDirectory, Exporter.Name);
				Directory.CreateDirectory(Session.ReferenceMode == UhtReferenceMode.Reference ? ReferenceDirectory : VerifyDirectory);
			}
		}

		/// <summary>
		/// Commit the contents of the string builder as the output.
		/// If you have a string builder, use this method so that a 
		/// temporary buffer can be used.
		/// </summary>
		/// <param name="filePath">Destination file path</param>
		/// <param name="builder">Source for the content</param>
		public void CommitOutput(string filePath, StringBuilder builder)
		{
			using UhtRentedPoolBuffer<char> borrowBuffer = builder.RentPoolBuffer();
			string tempFilePath = filePath + ".tmp";
			SaveIfChanged(filePath, tempFilePath, new StringView(borrowBuffer.Buffer.Memory));
		}

		/// <summary>
		/// Commit the value of the string as the output
		/// </summary>
		/// <param name="filePath">Destination file path</param>
		/// <param name="output">Output to commit</param>
		public void CommitOutput(string filePath, StringView output)
		{
			string tempFilePath = filePath + ".tmp";
			SaveIfChanged(filePath, tempFilePath, output);
		}

		/// <summary>
		/// Create a task to export two files
		/// </summary>
		/// <param name="prereqs">Tasks that must be completed prior to this task running</param>
		/// <param name="action">Action to be invoked to generate the output</param>
		/// <returns>Task object or Task.CompletedTask if the task was immediately executed.</returns>
		public Task CreateTask(List<Task?>? prereqs, UhtExportTaskDelegate action)
		{
			if (Session.GoWide)
			{
				Task[]? prereqTasks = prereqs?.Where(x => x != null).Cast<Task>().ToArray();
				if (prereqTasks != null && prereqTasks.Length > 0)
				{
					return Task.Factory.ContinueWhenAll(prereqTasks, tasks => { Session.TryNoErrorCheck(null, () => action(this)); });
				}
				else
				{
					return Task.Factory.StartNew(() => { Session.TryNoErrorCheck(null, () => action(this)); }, CancellationToken.None, TaskCreationOptions.None, TaskScheduler.Default);
				}
			}
			else
			{
				Session.TryNoErrorCheck(null, () => action(this));
				return Task.CompletedTask;
			}
		}

		/// <summary>
		/// Create a task to export two files
		/// </summary>
		/// <param name="action">Action to be invoked to generate the output</param>
		/// <returns>Task object or Task.CompletedTask if the task was immediately executed.</returns>
		public Task CreateTask(UhtExportTaskDelegate action)
		{
			return CreateTask(null, action);
		}

		/// <summary>
		/// Given a header file, generate the output file name.
		/// </summary>
		/// <param name="headerFile">Header file</param>
		/// <param name="suffix">Suffix/extension to be added to the file name.</param>
		/// <returns>Resulting file name</returns>
		public string MakePath(UhtHeaderFile headerFile, string suffix)
		{
			return MakePath(headerFile.Module.Module, headerFile.FileNameWithoutExtension, suffix);
		}

		/// <summary>
		/// Given a package file, generate the output file name
		/// </summary>
		/// <param name="module">Module</param>
		/// <param name="suffix">Suffix/extension to be added to the file name.</param>
		/// <returns>Resulting file name</returns>
		public string MakePath(UhtModule module, string suffix)
		{
			return MakePath(module.Module, module.ShortName, suffix);
		}

		/// <summary>
		/// Make a path for an output based on the package output directory.
		/// </summary>
		/// <param name="fileName">Name of the file</param>
		/// <param name="extension">Extension to add to the file</param>
		/// <returns>Output file path</returns>
		public string MakePath(string fileName, string extension)
		{
			if (PluginModule == null)
			{
				throw new UhtIceException("MakePath with just a filename and extension can not be called from non-plugin exporters");
			}
			return MakePath(PluginModule, fileName, extension);
		}

		/// <summary>
		/// Add an external dependency to the given file path
		/// </summary>
		/// <param name="filePath">External dependency to add</param>
		public void AddExternalDependency(string filePath)
		{
			ExternalDependencies.Add(filePath);
		}

		/// <inheritdoc/>
		public string GetModuleShortestIncludePath(UhtModule moduleObj, string filePath)
		{
			return GetShortestIncludePath(moduleObj.Module, filePath);
		}

		/// <inheritdoc/>
		public string GetPluginShortestIncludePath(string filePath)
		{
			if (PluginModule == null)
			{
				throw new UhtIceException("Made a request for the plugin's shortest include path but there is no plugin");
			}
			return GetShortestIncludePath(PluginModule, filePath);
		}

		public string GetShortestIncludePath(UHTManifest.Module moduleObj, string filePath)
		{
			string? relativePath = null;
			FileReference fileRef = new(filePath);
			foreach (string includePath in moduleObj.IncludePaths)
			{
				DirectoryReference includePathRef = new(includePath);
				if (fileRef.IsUnderDirectory(new(includePath)))
				{
					if (relativePath == null || (filePath.Length - includePath.Length - 1) < relativePath.Length)
					{
						relativePath = fileRef.MakeRelativeTo(includePathRef);
					}
				}
			}

			// This will create a "../" path which is not great
			if (relativePath == null)
			{
				string? includePath = moduleObj.IncludePaths.Find(includePath => includePath.StartsWith(moduleObj.BaseDirectory, StringComparison.Ordinal));
				if (includePath == null)
				{
					Session.Logger.LogWarning("There are no include paths in module {ModuleName} for {FileName}. It will be included by a \"../\" path external to the module.", moduleObj.Name, filePath);
					includePath = moduleObj.IncludePaths.FirstOrDefault(".");
				}
				relativePath = Path.GetRelativePath(includePath!, filePath);
			}
			return relativePath!.Replace("\\", "/", StringComparison.Ordinal);
		}

		private string MakePath(UHTManifest.Module module, string fileName, string suffix)
		{
			if (PluginModule != null)
			{
				module = PluginModule;
			}
			return Path.Combine(module.OutputDirectory, fileName) + suffix;
		}

		/// <summary>
		/// Helper method to test to see if the output has changed.
		/// </summary>
		/// <param name="filePath">Name of the output file</param>
		/// <param name="tempFilePath">Name of the temporary file</param>
		/// <param name="exported">Exported contents of the file</param>
		internal void SaveIfChanged(string filePath, string tempFilePath, StringView exported)
		{

			ReadOnlySpan<char> exportedSpan = exported.Span;

			if (Session.ReferenceMode != UhtReferenceMode.None)
			{
				string fileName = Path.GetFileName(filePath);

				// Writing billions of files to the same directory causes issues.  Use ourselves to throttle reference writes
				try
				{
					s_writeRefSemaphore.WaitOne();
					{
						string outPath = Path.Combine(Session.ReferenceMode == UhtReferenceMode.Reference ? ReferenceDirectory : VerifyDirectory, fileName);
						if (!Session.WriteSource(outPath, exported.Span))
						{
							new UhtSimpleFileMessageSite(Session, outPath).LogWarning($"Unable to write reference file {outPath}");
						}
					}
				}
				finally
				{
					s_writeRefSemaphore.Release();
				}

				// If we are verifying, read the existing file and check the contents
				if (Session.ReferenceMode == UhtReferenceMode.Verify)
				{
					string message = String.Empty;
					string refPath = Path.Combine(ReferenceDirectory, fileName);
					if (Session.ReadSource(refPath, out UhtPoolBuffer<char> existingRef))
					{
						ReadOnlySpan<char> existingSpan = existingRef.Memory.Span;
						if (existingSpan.CompareTo(exportedSpan, StringComparison.Ordinal) != 0)
						{
							message = $"********************************* {fileName} has changed.";
						}
						UhtPoolBuffers.Return<char>(existingRef);
					}
					else
					{
						message = $"********************************* {fileName} appears to be a new generated file.";
					}

					if (!String.IsNullOrEmpty(message))
					{
						Session.Logger.LogInformation("{Message}", message);
						Session.SignalError();
						lock (ReferenceErrorMessages)
						{
							ReferenceErrorMessages.Add(message, true);
						}
					}
				}
			}

			// Check to see if the contents have changed.  We only do this is output is enabled or we are checking for changes
			bool save = false;
			bool written = false;
			if (Session.EnableOutputCache && !Session.NoOutput && !Session.FailIfGeneratedCodeChanges)
			{
				// Common path.  The file manager compares against cached hashes of the existing outputs so
				// unchanged files are skipped without being read back, and changed files are written directly.
				if (!Session.WriteSourceIfChanged(filePath, exported, out written))
				{
					new UhtSimpleFileMessageSite(Session, filePath).LogWarning($"Failed to save export file: '{filePath}'");
				}
			}
			else if (!Session.NoOutput || Session.FailIfGeneratedCodeChanges)
			{
				if (Session.ReadSource(filePath, out UhtPoolBuffer<char> original))
				{
					ReadOnlySpan<char> originalSpan = original.Memory.Span;
					if (originalSpan.CompareTo(exportedSpan, StringComparison.Ordinal) != 0)
					{
						if (Session.FailIfGeneratedCodeChanges)
						{
							string conflictPath = filePath + ".conflict";
							if (!Session.WriteSource(conflictPath, exported.Span))
							{
								new UhtSimpleFileMessageSite(Session, filePath).LogError($"Changes to generated code are not allowed - conflicts written to '{conflictPath}'");
							}
						}
						save = true;
					}
					UhtPoolBuffers.Return<char>(original);
				}
				else
				{
					save = true;
				}

				// If we aren't saving output, then clear out the save flag
				save &= !Session.NoOutput;

				// If changed of the original didn't exist, then save the new version
				if (save)
				{
					if (!Session.WriteSource(tempFilePath, exported.Span))
					{
						new UhtSimpleFileMessageSite(Session, filePath).LogWarning($"Failed to save export file: '{tempFilePath}'");
					}
				}
			}

			// Add this to the list of outputs
			lock (_outputsLock)
			{
				Outputs.Add(new Output { FilePath = filePath, TempFilePath = tempFilePath, Saved = save, Written = written || save });
			}
		}

		/// <summary>
		/// Run the output exporter
		/// </summary>
		public void Run()
		{

			// Invoke the exported via the delegate
			Exporter.Delegate(this);

			// These outputs are used to cull old outputs from the directories
			Dictionary<string, HashSet<string>> outputsByDirectory = new(
				Session.Modules.Where(x => x.Module.SaveExportedHeaders).Select(x => new KeyValuePair<string, HashSet<string>>(x.Module.OutputDirectory, new HashSet<string>(StringComparer.OrdinalIgnoreCase))),
				StringComparer.OrdinalIgnoreCase
			);

			// If outputs were exported
			if (Outputs.Count > 0)
			{
				List<UhtExportFactory.Output> saves = [];

				// Collect information about the outputs
				foreach (UhtExportFactory.Output output in Outputs)
				{

					// Add this output to the list of expected outputs by directory
					string? fileDirectory = Path.GetDirectoryName(output.FilePath);
					if (fileDirectory != null)
					{
						if (!outputsByDirectory.TryGetValue(fileDirectory, out HashSet<string>? files))
						{
							files = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
							outputsByDirectory.Add(fileDirectory, files);
						}
						files.Add(Path.GetFileName(output.FilePath));
					}

					// Add the save task
					if (output.Saved)
					{
						saves.Add(output);
					}
				}

				// Perform the renames
				if (Session.GoWide)
				{
					Parallel2.ForEach(saves, output =>
					{
						RenameSource(output);
					});
				}
				else
				{
					foreach (UhtExportFactory.Output output in saves)
					{
						RenameSource(output);
					}
				}
			}

			// Perform the culling of the output directories
			if (Session.CullOutput && !Session.NoOutput &&
				(Exporter.CppFilters != null || Exporter.HeaderFilters != null || Exporter.OtherFilters != null))
			{
				if (Session.GoWide)
				{
					Parallel2.ForEach(outputsByDirectory, kvp =>
					{
						CullOutputDirectory(kvp.Key, kvp.Value);
					});
				}
				else
				{
					foreach (KeyValuePair<string, HashSet<string>> kvp in outputsByDirectory)
					{
						CullOutputDirectory(kvp.Key, kvp.Value);
					}
				}
			}
		}

		/// <summary>
		/// Given an output, rename the output file from the temporary file name to the final file name.
		/// If there exists a current final file, it will be replaced.
		/// </summary>
		/// <param name="output">The output file to rename</param>
		private void RenameSource(UhtExportFactory.Output output)
		{
			Session.RenameSource(output.TempFilePath, output.FilePath);
		}

		/// <summary>
		/// Given a directory and a list of known files, delete any unknown file that matches of the supplied filters
		/// </summary>
		/// <param name="outputDirectory">Output directory to scan</param>
		/// <param name="knownOutputs">Collection of known output files not to be deleted</param>
		private void CullOutputDirectory(string outputDirectory, HashSet<string> knownOutputs)
		{
			// Prefer the file manager's cached enumeration of the directory over enumerating it again
			IEnumerable<string> fileNames;
			IReadOnlyCollection<string>? knownFiles = Session.FileManager!.GetKnownOutputFiles(outputDirectory);
			if (knownFiles != null)
			{
				fileNames = knownFiles;
			}
			else if (DirectoryEnumerator.Enumerate(outputDirectory) is { } entries)
			{
				fileNames = entries.Where(k => (k.Attributes & FileAttributes.Directory) == 0).Select(k => k.Name);
			}
			else
			{
				return;
			}

			foreach (string fileName in fileNames)
			{
				if (knownOutputs.Contains(fileName))
				{
					continue;
				}

				if (IsFilterMatch(fileName, Exporter.CppFilters) ||
					IsFilterMatch(fileName, Exporter.HeaderFilters) ||
					IsFilterMatch(fileName, Exporter.OtherFilters))
				{
					try
					{
						File.Delete(Path.Combine(outputDirectory, fileName));
					}
					catch (Exception)
					{
					}
				}
			}
		}

		/// <summary>
		/// Test to see if the given filename (without directory), matches one of the given filters
		/// </summary>
		/// <param name="fileName">File name to test</param>
		/// <param name="filters">List of wildcard filters</param>
		/// <returns>True if there is a match</returns>
		private static bool IsFilterMatch(string fileName, IEnumerable<string> filters)
		{
			foreach (string filter in filters)
			{
				if (FileSystemName.MatchesSimpleExpression(filter, fileName, true))
				{
					return true;
				}
			}
			return false;
		}
	}

	/// <summary>
	/// UHT supports the exporting of two reference output directories for testing.  The reference version can be used to test
	/// modification to UHT and verify there are no output changes or just expected changes.
	/// </summary>
	public enum UhtReferenceMode
	{
		/// <summary>
		/// Do not export any reference output files
		/// </summary>
		None,

		/// <summary>
		/// Export the reference copy
		/// </summary>
		Reference,

		/// <summary>
		/// Export the verify copy and compare to the reference copy
		/// </summary>
		Verify,
	};

	/// <summary>
	/// Helper class that implements a simple counter
	/// </summary>
	public class UhtCounter
	{
		private int _counter = 0;

		/// <summary>
		/// Return the current count
		/// </summary>
		public int Count => Interlocked.CompareExchange(ref _counter, 0, 0);

		/// <summary>
		/// Increment the current count
		/// </summary>
		public void Increment()
		{
			Interlocked.Increment(ref _counter);
		}
	}

	/// <summary>
	/// Session object that represents a UHT run
	/// </summary>
	public partial class UhtSession : IUhtMessageSite
	{

		#region Configurable settings
		/// <summary>
		/// Logger interface.
		/// </summary>
		public ILogger Logger { get; }

		/// <summary>
		/// Interface used to read/write files
		/// </summary>
		public IUhtFileManager? FileManager { get; set; }

		/// <summary>
		/// Location of the engine code
		/// </summary>
		public string? EngineDirectory { get; set; }

		/// <summary>
		/// If set, the name of the project file.
		/// </summary>
		public string? ProjectFile { get; set; }

		/// <summary>
		/// Optional location of the project
		/// </summary>
		public string? ProjectDirectory { get; set; }

		/// <summary>
		/// Root directory for the engine.  This is usually just EngineDirectory without the Engine directory.
		/// </summary>
		public string? RootDirectory { get; set; }

		/// <summary>
		/// Directory to store the reference output
		/// </summary>
		public string ReferenceDirectory { get; set; } = String.Empty;

		/// <summary>
		/// Directory to store the verification output
		/// </summary>
		public string VerifyDirectory { get; set; } = String.Empty;

		/// <summary>
		/// Mode for generating and/or testing reference output
		/// </summary>
		public UhtReferenceMode ReferenceMode { get; set; } = UhtReferenceMode.None;

		/// <summary>
		/// If true, warnings are considered to be errors
		/// </summary>
		public bool WarningsAsErrors { get; set; } = false;

		/// <summary>
		/// If true, use concurrent tasks to run UHT
		/// </summary>
		public bool GoWide { get; set; } = true;

		/// <summary>
		/// If any output file mismatches existing outputs, an error will be generated
		/// </summary>
		public bool FailIfGeneratedCodeChanges { get; set; } = false;

		/// <summary>
		/// If true, no output files will be saved
		/// </summary>
		public bool NoOutput { get; set; } = false;

		/// <summary>
		/// If true, cull the output for any extra files
		/// </summary>
		public bool CullOutput { get; set; } = true;

		/// <summary>
		/// If true, include extra output in code generation
		/// </summary>
		public bool IncludeDebugOutput { get; set; } = false;

		/// <summary>
		/// If true, disable all exporters which would normally be run by default
		/// </summary>
		public bool NoDefaultExporters { get; set; } = false;

		/// <summary>
		/// Report on any header that didn't contain any types
		/// </summary>
		public bool ReportEmptyHeaders { get; set; } = false;
		#endregion

		#region Target settings reflection and overrides
		/// <summary>
		/// Access to target-wide settings for code generation etc.
		/// </summary>
		public UHTTargetSettings? TargetSettings => Manifest?.TargetSettings;

		/// <summary>
		/// Test if the target compiles what is declared in the given scope. Generated code is inside the preprocessor conditions of
		/// its scope, so a property, function or partial in any other scope isn't part of the target: it isn't added to its outer,
		/// and the types it uses may be in modules the target doesn't have.
		/// </summary>
		/// <param name="defineScope">Scope of the declaration</param>
		/// <returns>False if the target compiles without the editor or the editor-only data the scope needs. True if the target settings are unknown.</returns>
		public bool IsScopeCompiled(UhtDefineScope defineScope) =>
			!defineScope.HasAnyFlags(UhtDefineScope.Editor | UhtDefineScope.EditorOnlyData) ||
			TargetSettings is not UHTTargetSettings targetSettings ||
			((targetSettings.WithEditor || !defineScope.HasAnyFlags(UhtDefineScope.Editor)) &&
			(targetSettings.WithEditorOnlyData || !defineScope.HasAnyFlags(UhtDefineScope.EditorOnlyData)));

		/// <summary>
		/// What format of code to generate for compiled-in UObject instances such as UClass instances
		/// </summary>
		public UhtCompiledInObjectFormat CompiledInObjectFormat
		{
			get => _compiledInObjectFormat ?? Manifest?.TargetSettings.CompiledInObjectFormat ?? UhtCompiledInObjectFormat.Default;
			set => _compiledInObjectFormat = value;
		}
		private UhtCompiledInObjectFormat? _compiledInObjectFormat = null;

		/// <summary>
		/// If true, the output hash cache will be used to skip reading unchanged generated files back
		/// from disk for comparison.  Use Manifest.TargetSettings to query this setting.
		/// </summary>
		public bool EnableOutputCache
		{
			get => _enableOutputCache ?? Manifest?.TargetSettings.EnableOutputCache ?? true;
			set => _enableOutputCache = value;
		}
		private bool? _enableOutputCache = null;

		/// <summary>
		/// If true, input cache read will be enabled from the UHT command line.  Use Manifest.TargetSettings to
		/// query this setting.
		/// </summary>
		public bool EnableInputCacheRead
		{
			get => _enableInputCacheRead ?? Manifest?.TargetSettings.EnableInputCacheRead ?? false;
			set => _enableInputCacheRead = value;
		}
		private bool? _enableInputCacheRead = null;

		/// <summary>
		/// If true, input cache write will be enabled from the UHT command line.  Use Manifest.TargetSettings to 
		/// query this setting.
		/// </summary>
		public bool EnableInputCacheWrite
		{
			get => _enableInputCacheWrite ?? Manifest?.TargetSettings.EnableInputCacheWrite ?? false;
			set => _enableInputCacheWrite = value;
		}
		private bool? _enableInputCacheWrite = null;

		/// <summary>
		/// Returns whether UHT should generate a certain type of code for compiled-in object instances
		/// </summary>
		/// <param name="format">Format to test for</param>
		/// <returns>Whether the given format is active - multiple formats may be active in certain development modes</returns>
		public bool IsUsingCompiledInObjectFormat(UhtCompiledInObjectFormat format) => (CompiledInObjectFormat & format) != UhtCompiledInObjectFormat.None;

		/// <summary>
		/// Returns whether UHT is emitting code for multiple compiled-in object formats, and therefore such
		/// code should be surrounded by preprocessor checks
		/// </summary>
		public bool IsUsingMultipleCompiledInObjectFormats => Int32.PopCount((int)CompiledInObjectFormat) > 1;
		#endregion

		/// <summary>
		/// Collection of UHT tables
		/// </summary>
		public UhtTables? Tables { get; set; }

		/// <summary>
		/// Configuration for the session
		/// </summary>
		public IUhtConfig? Config { get; set; }

		/// <summary>
		/// Manifest file
		/// </summary>
		public UhtManifestFile? ManifestFile { get; set; } = null;

		/// <summary>
		/// Manifest data from the manifest file
		/// </summary>
		public UHTManifest? Manifest => ManifestFile?.Manifest;

		/// <summary>
		/// Block of configuration data from the config and manifest.  Used by the input cache.
		/// </summary>
		public ReadOnlyMemory<byte> ConfigData { get; set; } = new();

		/// <summary>
		/// Collection of modules from the manifest
		/// </summary>
		public IReadOnlyList<UhtModule> Modules => _modules;
		private readonly List<UhtModule> _modules = [];
		private readonly Dictionary<string, UhtPackage> _scriptPackagesByName = new(StringComparer.Ordinal);

		/// <summary>
		/// Collection of sources files from the manifest.
		/// of the packages
		/// </summary>
		public IReadOnlyList<UhtSourceFile> SourceFiles => _sourceFiles;
		private readonly List<UhtSourceFile> _sourceFiles = [];

		/// <summary>
		/// Collection of header files from the manifest.  The header files will also appear as the children 
		/// of the packages
		/// </summary>
		public IReadOnlyList<UhtHeaderFile> HeaderFiles => _headerFiles;
		private readonly List<UhtHeaderFile> _headerFiles = [];

		/// <summary>
		/// Collection of verse files from the manifest.
		/// of the packages
		/// </summary>
		public IReadOnlyList<UhtVerseSourceFile> VerseFiles => _verseFiles;
		private readonly List<UhtVerseSourceFile> _verseFiles = [];

		/// <summary>
		/// Collection of header files topologically sorted.  This will not be populated until after header files
		/// are parsed and resolved.
		/// </summary>
		public IReadOnlyList<UhtHeaderFile> SortedHeaderFiles => _sortedHeaderFiles;
		private readonly List<UhtHeaderFile> _sortedHeaderFiles = [];

		/// <summary>
		/// Dictionary of stripped file name to the header file
		/// </summary>
		public IReadOnlyDictionary<string, UhtHeaderFile> HeaderFileDictionary => _headerFileDictionary;
		private readonly Dictionary<string, UhtHeaderFile> _headerFileDictionary = new(StringComparer.OrdinalIgnoreCase);

		/// <summary>
		/// Gets the version of the engine this session belongs to.
		/// </summary>
		public EngineVersion EngineVersion => _engineVersion.Value;
		private readonly Lazy<EngineVersion> _engineVersion;

		/// <summary>
		/// Latest date/time for the main UHT assembly and the plugins
		/// </summary>
		public DateTime AssemblyDateTime { get; private set; } = DateTime.MaxValue;

		/// <summary>
		/// A hash of UBT/UHT and plugin assembly manifest guids.
		/// </summary>
		public string AssemblyHash { get; private set; } = Guid.NewGuid().ToString(); // just a GUID as an initial seed

		#region Well known types (only available after symbol table is built)
		/// <summary>
		/// After headers are parsed, returns the UObject class.
		/// </summary>
		public UhtClass UObject => CheckNull(_uobject, "UObject");
		private UhtClass? _uobject = null;

		/// <summary>
		/// After headers are parsed, returns the UPackage class.
		/// </summary>
		public UhtClass UPackage => CheckNull(_upackage, "UPackage");
		private UhtClass? _upackage = null;

		/// <summary>
		/// After headers are parsed, returns the UClass class.
		/// </summary>
		public UhtClass UClass => CheckNull(_uclass, "UClass");
		private UhtClass? _uclass = null;

		/// <summary>
		/// After headers are parsed, returns the UClass class.
		/// </summary>
		public UhtClass UVerseClass => CheckNull(_uverseclass, "UVerseClass");
		private UhtClass? _uverseclass = null;

		/// <summary>
		/// After headers are parsed, returns the UScriptStruct class.
		/// </summary>
		public UhtClass UScriptStruct => CheckNull(_uscriptstruct, "UScriptStruct");
		private UhtClass? _uscriptstruct = null;

		/// <summary>
		/// After headers are parsed, returns the UScriptStruct class.
		/// </summary>
		public UhtClass UVerseStruct => CheckNull(_uversestruct, "UVerseStruct");
		private UhtClass? _uversestruct = null;

		/// <summary>
		/// After headers are parsed, returns the UFunction class.
		/// </summary>
		public UhtClass UFunction => CheckNull(_ufunction, "UFunction");
		private UhtClass? _ufunction = null;

		/// <summary>
		/// After headers are parsed, returns the UDelegateFunction class.
		/// </summary>
		public UhtClass UDelegateFunction => CheckNull(_udelegatefunction, "UDelegateFunction");
		private UhtClass? _udelegatefunction = null;

		/// <summary>
		/// After headers are parsed, returns the USparseDelegateFunction class.
		/// </summary>
		public UhtClass USparseDelegateFunction => CheckNull(_usparsedelegatefunction, "USparseDelegateFunction");
		private UhtClass? _usparsedelegatefunction = null;

		/// <summary>
		/// After headers are parsed, returns the UFunction class.
		/// </summary>
		public UhtClass UVerseFunction => CheckNull(_uversefunction, "UVerseFunction");
		private UhtClass? _uversefunction = null;

		/// <summary>
		/// After headers are parsed, returns the UEnum class.
		/// </summary>
		public UhtClass UEnum => CheckNull(_uenum, "UEnum");
		private UhtClass? _uenum = null;

		/// <summary>
		/// After headers are parsed, returns the UEnum class.
		/// </summary>
		public UhtClass UVerseEnum => CheckNull(_uverseenum, "UVerseEnum");
		private UhtClass? _uverseenum = null;

		/// <summary>
		/// After headers are parsed, returns the UInterface class.
		/// </summary>
		public UhtClass UInterface => CheckNull(_uinterface, "UInterface");
		private UhtClass? _uinterface = null;

		/// <summary>
		/// After headers are parsed, returns the IInterface class.
		/// </summary>
		public UhtClass IInterface => CheckNull(_iinterface, "IInterface");
		private UhtClass? _iinterface = null;

		/// <summary>
		/// After headers are parsed, returns the AActor class.  Unlike such properties as "UObject", there
		/// is no requirement for AActor to be defined.  May be null.
		/// </summary>
		public UhtClass? AActor { get; internal set; } = null;

		/// <summary>
		/// Structs that wish to use fast array serialization must derive from this types
		/// </summary>
		public UhtScriptStruct? FFastArraySerializer { get; internal set; } = null;

		/// <summary>
		/// After headers are parsed, return the INotifyFieldValueChanged interface.  There is no requirement 
		/// that this interface be defined.
		/// </summary>
		public UhtClass? INotifyFieldValueChanged { get; set; } = null;

		/// <summary>
		/// After headers are parsed, returns the FInstancedStruct script struct.  Unlike such properties as 
		/// "UObject", there is no requirement for FInstancedStruct to be defined.  May be null.
		/// </summary>
		public UhtScriptStruct? FInstancedStruct { get; set; } = null;

		/// <summary>
		/// After headers are parsed, returns the FSubScriptStructOf script struct.  Unlike such properties as 
		/// "UObject", there is no requirement for FSubScriptStructOf to be defined.  May be null.
		/// </summary>
		public UhtScriptStruct? FSubScriptStructOf { get; set; } = null;

		/// <summary>
		/// After headers are parsed, returns the FStateTreePropertyRef script struct.
		/// There is no requirement for FStateTreePropertyRef to be defined. May be null.
		/// </summary>
		public UhtScriptStruct? FStateTreePropertyRef { get; set; } = null;

		/// <summary>
		/// After headers are parsed, returns the EVerseNativeCallResult enumeration.
		/// There is no requirement for EVerseNativeCallResult to be defined. May be null.
		/// </summary>
		public UhtEnum? EVerseNativeCallResult { get; set; } = null;

		/// <summary>
		/// After headers are parsed, returns the EVerseFalse enumeration that represents the Verse "false" type.
		/// May be null.
		/// </summary>
		public UhtEnum? EVerseFalse { get; set; } = null;

		/// <summary>
		/// After headers are parsed, returns the EVerseTrue enumeration that represents the Verse "true" type.
		/// May be null.
		/// </summary>
		public UhtEnum? EVerseTrue { get; set; } = null;

		/// <summary>
		/// After headers are parsed, returns the FVerseRational structure.
		/// There is no requirement for FVerseRational to be defined. May be null.
		/// </summary>
		public UhtScriptStruct? FVerseRational { get; set; } = null;

		/// <summary>
		/// NoExportTypes.h header in CoreUObject module.
		/// </summary>
		public UhtHeaderFile? NoExportTypesHeader { get; private set; } = null;

		/// <summary>
		/// Given a nullable type, throw an exception if not set.
		/// </summary>
		/// <typeparam name="T">Type of the object</typeparam>
		/// <param name="type">Type to return</param>
		/// <param name="typeName">Name of the type</param>
		/// <returns>The type</returns>
		private static T CheckNull<T>(T? type, string typeName) where T : class
		{
			if (type == null)
			{
				throw new UhtIceException($"{typeName} was not defined.");
			}
			return type;
		}

		/// <summary>
		/// Look up all the commonly needed types from the symbol table
		/// </summary>
		private void ResolveWellKnownTypes()
		{
			UhtType? FindSourceType(UhtFindOptions options, string name)
			{
				UhtTokenList tokens = UhtTokenList.FromName(name);
				tokens.IsAbsolute = true;
				return SourceSymbolTable.FindType(null, null, options, tokens);
			}

			_uobject = (UhtClass?)FindSourceType(UhtFindOptions.Class, "UObject");
			_upackage = (UhtClass?)FindSourceType(UhtFindOptions.Class, "UPackage");
			_uclass = (UhtClass?)FindSourceType(UhtFindOptions.Class, "UClass");
			_uverseclass = (UhtClass?)FindSourceType(UhtFindOptions.Class, "UVerseClass");
			_uscriptstruct = (UhtClass?)FindSourceType(UhtFindOptions.Class, "UScriptStruct");
			_uversestruct = (UhtClass?)FindSourceType(UhtFindOptions.Class, "UVerseStruct");
			_ufunction = (UhtClass?)FindSourceType(UhtFindOptions.Class, "UFunction");
			_uversefunction = (UhtClass?)FindSourceType(UhtFindOptions.Class, "UVerseFunction");
			_udelegatefunction = (UhtClass?)FindSourceType(UhtFindOptions.Class, "UDelegateFunction");
			_usparsedelegatefunction = (UhtClass?)FindSourceType(UhtFindOptions.Class, "USparseDelegateFunction");
			_uenum = (UhtClass?)FindSourceType(UhtFindOptions.Class, "UEnum");
			_uverseenum = (UhtClass?)FindSourceType(UhtFindOptions.Class, "UVerseEnum");
			_uinterface = (UhtClass?)FindSourceType(UhtFindOptions.Class, "UInterface");
			_iinterface = (UhtClass?)FindSourceType(UhtFindOptions.Class, "IInterface");
			EVerseNativeCallResult = (UhtEnum?)FindSourceType(UhtFindOptions.Enum, "EVerseNativeCallResult");
			EVerseFalse = (UhtEnum?)FindSourceType(UhtFindOptions.Enum, "EVerseFalse");
			EVerseTrue = (UhtEnum?)FindSourceType(UhtFindOptions.Enum, "EVerseTrue");
			AActor = (UhtClass?)FindSourceType(UhtFindOptions.Class, "AActor");
			INotifyFieldValueChanged = (UhtClass?)FindSourceType(UhtFindOptions.Class, "INotifyFieldValueChanged");
			FInstancedStruct = (UhtScriptStruct?)FindSourceType(UhtFindOptions.ScriptStruct, "FInstancedStruct");
			FSubScriptStructOf = (UhtScriptStruct?)FindSourceType(UhtFindOptions.ScriptStruct, "FSubScriptStructOf");
			FStateTreePropertyRef = (UhtScriptStruct?)FindSourceType(UhtFindOptions.ScriptStruct, "FStateTreePropertyRef");
			FFastArraySerializer = (UhtScriptStruct?)FindSourceType(UhtFindOptions.ScriptStruct, "FFastArraySerializer");
			FVerseRational = (UhtScriptStruct?)FindSourceType(UhtFindOptions.ScriptStruct, "FVerseRational");
		}
		#endregion

		#region Statistics
		/// <summary>
		/// The number of errors
		/// </summary>
		public UhtCounter ErrorCount { get; } = new();

		/// <summary>
		/// The number of warnings
		/// </summary>
		public UhtCounter WarningCount { get; } = new();

		/// <summary>
		/// True if any errors have occurred or warnings if warnings are to be treated as errors 
		/// </summary>
		public bool HasErrors => ErrorCount.Count > 0 || (WarningsAsErrors && WarningCount.Count > 0);

		/// <summary>
		/// Number of new/modified files written to disk
		/// </summary>
		public UhtCounter FilesWritten { get; } = new();

		/// <summary>
		/// Number of source files read directly from disk
		/// </summary>
		public UhtCounter FilesRead { get; } = new();

		/// <summary>
		/// Number of source files read from cache
		/// </summary>
		public UhtCounter FilesCacheRead { get; } = new();

		/// <summary>
		/// Number of source files failed to deserialize
		/// </summary>
		public UhtCounter FilesCacheReadErrors { get; } = new();

		/// <summary>
		/// Number of source files failed to serialize
		/// </summary>
		public UhtCounter FilesCacheWriteErrors { get; } = new();

		/// <summary>
		/// Number of cache files read
		/// </summary>
		public UhtCounter CacheFilesRead { get; } = new();

		/// <summary>
		/// Number of cache files written
		/// </summary>
		public UhtCounter CacheFilesWritten { get; } = new();

		/// <summary>
		/// Number of skipped caches files because they were not found
		/// </summary>
		public UhtCounter CacheFilesSkippedFNF { get; } = new();

		/// <summary>
		/// Number of skipped caches files because the assembly time did not match
		/// </summary>
		public UhtCounter CacheFilesSkippedAssemblyDateTime { get; } = new();

		/// <summary>
		/// Number of skipped caches files because version number mismatch
		/// </summary>
		public UhtCounter CacheFilesSkippedVersion { get; } = new();

		/// <summary>
		/// Number of skipped caches files because configuration changed
		/// </summary>
		public UhtCounter CacheFilesSkippedConfigChanged { get; } = new();

		/// <summary>
		/// Number of skipped caches files because file is corrupted
		/// </summary>
		public UhtCounter CacheFilesSkippedCorrupted { get; } = new();
		#endregion

		private Task? _referenceDeleteTask = null;
		private Task[]? _inputCacheWriteTasks = null;
		private readonly Dictionary<string, bool> _exporterStates = new(StringComparer.OrdinalIgnoreCase);
		private JsonDocument? _projectJson = null;

		#region IUhtMessageSite Implementation
		/// <inheritdoc/>
		public void AddMessage(UhtMessage message)
		{
			if (message.MessageType == UhtMessageType.Deprecation && !Config!.ShowDeprecations)
			{
				return;
			}

			lock (MessageLock)
			{
				_messages.Add(message);

				// If we aren't caching messages and this is the first message,
				// start a task to flush the messages.
				_messageTask ??= Task.Factory.StartNew(() => FlushMessages(), CancellationToken.None, TaskCreationOptions.None, TaskScheduler.Default);
			}

			switch (message.MessageType)
			{
				case UhtMessageType.Error:
				case UhtMessageType.Ice:
					SignalError();
					break;

				case UhtMessageType.Warning:
					WarningCount.Increment();
					break;

				case UhtMessageType.Info:
				case UhtMessageType.Trace:
				case UhtMessageType.Deprecation:
					break;
			}
		}

		/// <inheritdoc/>
		public string? MessageFilePath => null;

		/// <inheritdoc/>
		public int MessageLineNumber => -1;
		#endregion

		/// <summary>
		/// Constructor
		/// </summary>
		/// <param name="logger">Logger for the session</param>
		public UhtSession(ILogger logger)
		{
			Logger = logger;

			_engineVersion = new Lazy<EngineVersion>(() => LoadEngineVersion(), true);
			_namespaces.TryAdd(GlobalNamespace.SourceName, GlobalNamespace);
			VerseNamespace = GetNamespace("verse");

			_sourceSymbolTable = new(GlobalNamespace);
			_engineSymbolTable = new(Modules);
			_verseSymbolTable = new();
		}

		#region Type counters
		/// <summary>
		/// Helper class for returning a sequence of auto-incrementing indices
		/// </summary>
		private sealed class TypeCounter
		{

			/// <summary>
			/// Current number of types
			/// </summary>
			private int _count = 0;

			/// <summary>
			/// Get the next type index
			/// </summary>
			/// <returns>Index starting at zero</returns>
			public int GetNext()
			{
				return Interlocked.Increment(ref _count) - 1;
			}

			/// <summary>
			/// The number of times GetNext was called.
			/// </summary>
			public int Count => Interlocked.Add(ref _count, 0);
		}

		/// <summary>
		/// Return the index for a newly defined type
		/// </summary>
		/// <returns>New index</returns>
		public int GetNextTypeIndex()
		{
			return _typeCounter.GetNext();
		}

		/// <summary>
		/// Return the number of types that have been defined.  This includes all types.
		/// </summary>
		public int TypeCount => _typeCounter.Count;
		private readonly TypeCounter _typeCounter = new();

		/// <summary>
		/// Return the index for a newly defined packaging
		/// </summary>
		/// <returns>New index</returns>
		public int GetNextHeaderFileTypeIndex()
		{
			return _headerFileTypeCount.GetNext();
		}

		/// <summary>
		/// Return the number of headers that have been defined
		/// </summary>
		public int HeaderFileTypeCount => _headerFileTypeCount.Count;
		private readonly TypeCounter _headerFileTypeCount = new();

		/// <summary>
		/// Return the index for a newly defined package
		/// </summary>
		/// <returns>New index</returns>
		public int GetNextPackageTypeIndex()
		{
			return _packageTypeCount.GetNext();
		}

		/// <summary>
		/// Return the number of UPackage types that have been defined
		/// </summary>
		public int PackageTypeCount => _packageTypeCount.Count;
		private readonly TypeCounter _packageTypeCount = new();

		/// <summary>
		/// Return the index for a newly defined object
		/// </summary>
		/// <returns>New index</returns>
		public int GetNextObjectTypeIndex()
		{
			return _objectTypeCount.GetNext();
		}

		/// <summary>
		/// Return the total number of UObject types that have been defined
		/// </summary>
		public int ObjectTypeCount => _objectTypeCount.Count;
		private readonly TypeCounter _objectTypeCount = new();

		/// <summary>
		/// Return the index for a newly defined verse class
		/// </summary>
		/// <returns>New index</returns>
		public int GetNextVerseClassIndex()
		{
			return _verseClassCount.GetNext();
		}

		/// <summary>
		/// Return the total number of UVerseClass types that have been defined
		/// </summary>
		public int VerseClassCount => _verseClassCount.Count;
		private readonly TypeCounter _verseClassCount = new();
		#endregion

		/// <summary>
		/// Return the collection of exporters
		/// </summary>
		public UhtExporterTable ExporterTable => Tables!.ExporterTable;

		/// <summary>
		/// Return the keyword table for the given table name
		/// </summary>
		/// <param name="tableName">Name of the table</param>
		/// <returns>The requested table</returns>
		public UhtKeywordTable GetKeywordTable(string tableName)
		{
			return Tables!.KeywordTables.Get(tableName);
		}

		/// <summary>
		/// Return the specifier table for the given table name
		/// </summary>
		/// <param name="tableName">Name of the table</param>
		/// <returns>The requested table</returns>
		public UhtSpecifierTable GetSpecifierTable(string tableName)
		{
			return Tables!.SpecifierTables.Get(tableName);
		}

		/// <summary>
		/// Return the specifier validator table for the given table name
		/// </summary>
		/// <param name="tableName">Name of the table</param>
		/// <returns>The requested table</returns>
		public UhtSpecifierValidatorTable GetSpecifierValidatorTable(string tableName)
		{
			return Tables!.SpecifierValidatorTables.Get(tableName);
		}

		/// <summary>
		/// Generate an error for the given unhandled keyword
		/// </summary>
		/// <param name="tokenReader">Token reader</param>
		/// <param name="token">Unhandled token</param>
		public void LogUnhandledKeywordError(IUhtTokenReader tokenReader, UhtToken token)
		{
			Tables!.KeywordTables.LogUnhandledError(tokenReader, token);
		}

		/// <summary>
		/// Test to see if the given class name is a property
		/// </summary>
		/// <param name="name">Name of the class without the prefix</param>
		/// <returns>True if the class name is a property.  False if the class name isn't a property or isn't an engine class.</returns>
		public bool IsValidPropertyTypeName(StringView name)
		{
			return Tables!.EngineClassTable.IsValidPropertyTypeName(name);
		}

		/// <summary>
		/// Return the loc text default value associated with the given name
		/// </summary>
		/// <param name="name"></param>
		/// <param name="locTextDefaultValue">Loc text default value handler</param>
		/// <returns></returns>
		public bool TryGetLocTextDefaultValue(StringView name, out UhtLocTextDefaultValue locTextDefaultValue)
		{
			return Tables!.LocTextDefaultValueTable.TryGet(name, out locTextDefaultValue);
		}

		/// <summary>
		/// Return the default processor
		/// </summary>
		public UhtPropertyType DefaultPropertyType => Tables!.PropertyTypeTable.Default;

		/// <summary>
		/// Return the property type associated with the given name
		/// </summary>
		/// <param name="name"></param>
		/// <param name="propertyType">Property type if matched</param>
		/// <returns></returns>
		public bool TryGetPropertyType(StringView name, out UhtPropertyType propertyType)
		{
			return Tables!.PropertyTypeTable.TryGet(name, out propertyType);
		}

		/// <summary>
		/// Fetch the default sanitizer
		/// </summary>
		public UhtStructDefaultValue DefaultStructDefaultValue => Tables!.StructDefaultValueTable.Default;

		/// <summary>
		/// Return the structure default value associated with the given name
		/// </summary>
		/// <param name="name"></param>
		/// <param name="structDefaultValue">Structure default value handler</param>
		/// <returns></returns>
		public bool TryGetStructDefaultValue(StringView name, out UhtStructDefaultValue structDefaultValue)
		{
			return Tables!.StructDefaultValueTable.TryGet(name, out structDefaultValue);
		}

		/// <summary>
		/// Return the script package with the given name, i.e. the package /Script/ModularTestVerse of the module
		/// ModularTestVerse for the name ModularTestVerse
		/// </summary>
		/// <param name="packageName">Name of the package without the /Script/ prefix</param>
		/// <returns>The package or null if no module processed by UHT has a package with the name</returns>
		public UhtPackage? FindScriptPackage(string packageName)
		{
			return _scriptPackagesByName.GetValueOrDefault($"/Script/{packageName}");
		}

		/// <summary>
		/// Run UHT on the given manifest.  Use the bHasError property to see if process was successful.
		/// </summary>
		/// <param name="manifestFilePath">Path to the manifest file</param>
		/// <param name="arguments">Any command line arguments</param>
		/// <param name="manifest">Contents of the manifest file if the caller already has them, so the file isn't read again</param>
		public void Run(string manifestFilePath, CommandLineArguments? arguments = null, UHTManifest? manifest = null)
		{
			if (FileManager == null)
			{
				SignalError();
				Logger.LogError("No file manager supplied, aborting.");
				return;
			}

			if (Config == null)
			{
				SignalError();
				Logger.LogError("No configuration supplied, aborting.");
				return;
			}

			if (Tables == null)
			{
				SignalError();
				Logger.LogError("No parsing tables supplied, aborting.");
				return;
			}

			switch (ReferenceMode)
			{
				case UhtReferenceMode.None:
					break;

				case UhtReferenceMode.Reference:
					if (String.IsNullOrEmpty(ReferenceDirectory))
					{
						Logger.LogError("WRITEREF requested but directory not set, ignoring");
						ReferenceMode = UhtReferenceMode.None;
					}
					break;

				case UhtReferenceMode.Verify:
					if (String.IsNullOrEmpty(ReferenceDirectory) || String.IsNullOrEmpty(VerifyDirectory))
					{
						Logger.LogError("VERIFYREF requested but directories not set, ignoring");
						ReferenceMode = UhtReferenceMode.None;
					}
					break;
			}

			{
				string defaultPolicyName = Config.DefaultDocumentationPolicy;
				if (!String.IsNullOrEmpty(defaultPolicyName))
				{
					if (!Config.DocumentationPolicies.TryGetValue(defaultPolicyName, out UhtDocumentationPolicy? policy))
					{
						Logger.LogError("The default documentation policy '{DefaultPolicyName}' isn't known", defaultPolicyName);
						return;
					}
				}
			}

			if (ReferenceMode != UhtReferenceMode.None)
			{
				string directoryToDelete = ReferenceMode == UhtReferenceMode.Reference ? ReferenceDirectory : VerifyDirectory;
				_referenceDeleteTask = Task.Factory.StartNew(() =>
				{
					try
					{
						Directory.Delete(directoryToDelete, true);
					}
					catch (Exception)
					{ }
				}, CancellationToken.None, TaskCreationOptions.None, TaskScheduler.Default);
			}

			// Speculatively load the output hash cache in the background while the manifest is
			// parsed.  EnableOutputCache can't be evaluated until the manifest has been read, but
			// the load is cheap and side-effect free — it just goes unused if the cache turns out
			// to be disabled for this run.
			Task? loadCacheTask = null;
			string speculativeOutputCacheFile = Path.ChangeExtension(manifestFilePath, ".uhtcache");
			if (FileManager is UhtStdFileManager speculativeFileManager && !NoOutput && !FailIfGeneratedCodeChanges)
			{
				loadCacheTask = Task.Run(() => speculativeFileManager.LoadCache(speculativeOutputCacheFile));
			}

			StepReadManifestFile(manifestFilePath, manifest);

			// Create a binary buffer that describes the configuration used for parsing
			{
				using ChunkedMemoryWriter writer = new();
				Config!.Write(writer);
				Manifest!.TargetSettings.Write(writer);
				ConfigData = writer.ToByteArray();
			}

			if (arguments != null)
			{
				foreach (UhtExporter exporter in ExporterTable)
				{
					if (arguments.HasOption($"-{exporter.Name}"))
					{
						SetExporterStatus(exporter.Name, true);
					}
					else if (arguments.HasOption($"-no{exporter.Name}"))
					{
						SetExporterStatus(exporter.Name, false);
					}
				}
			}

			// Register the source files and output directories with the file manager.  This starts
			// background tasks that pre-read the source files and hash the existing output files against
			// the output cache, letting the exporters skip reading unchanged generated files back from disk.
			string? outputCacheFile = null;
			if (EnableOutputCache && FileManager is UhtStdFileManager stdFileManager && !NoOutput && !FailIfGeneratedCodeChanges)
			{
				outputCacheFile = speculativeOutputCacheFile;
				loadCacheTask?.Wait();

				// When the input cache is active most headers are never read, so don't pre-read them
				IEnumerable<string> sourceFiles = EnableInputCacheRead ? [] : Manifest!.Modules.SelectMany(m => m.PublicHeaders.Concat(m.PrivateHeaders).Concat(m.ClassesHeaders).Concat(m.InternalHeaders));

				stdFileManager.RegisterSourceAndOutputs(sourceFiles, Manifest!.Modules.Select(m => m.OutputDirectory));
			}

			StepPrepareModules();
			StepPrepareSources();
			StepParseSources();
			StepWriteInputCache();
			StepResolveWellKnownTypes();
			StepBindVerseSuperAndBases();
			RecursiveVerseStructCheck();
			StepResolveVerseBases();
			StepResolveVerseProperties();
			StepResolveVerseFinal();
			StepBindSuperAndBases();
			RecursiveStructCheck();
			StepResolveBases();
			StepResolveProperties();
			StepResolveFinal();
			StepResolveValidate();
			StepPresortTypes();
			StepCollectReferences();
			TopologicalSortHeaderFiles();

			// If we are deleting the reference directory, then wait for that task to complete
			if (_referenceDeleteTask != null)
			{
				using TelemetrySpan _ = UbtTracer.StartActiveSpan("UHT - Waiting for reference output to be cleared");
				Logger.LogTrace("Step - Waiting for reference output to be cleared.");
				_referenceDeleteTask.Wait();
			}

			Logger.LogTrace("Step - Starting exporters.");
			StepExport();

			// Save the output hashes so the next run can skip reading unchanged generated files.
			// Runs in the background so it overlaps the input cache write wait below.
			Task? saveCacheTask = null;
			if (outputCacheFile != null && !HasErrors)
			{
				saveCacheTask = Task.Run(() => (FileManager as UhtStdFileManager)!.SaveCache(outputCacheFile));
			}

			// If we are writing input cache files, wait for completion
			if (_inputCacheWriteTasks != null)
			{
				using TelemetrySpan _ = UbtTracer.StartActiveSpan("UHT - Waiting input cache files to be written");
				Logger.LogTrace("Step - Waiting input cache files to be written.");
				Task.WaitAll(_inputCacheWriteTasks);
			}

			saveCacheTask?.Wait();
		}

		/// <summary>
		/// Try the given action.  If an exception occurs that doesn't have the required
		/// context, use the supplied context to generate the message.  If a previous error
		/// has occurred, the action will not be executed
		/// </summary>
		/// <param name="messageSite">Message context for when the exception doesn't contain a context.</param>
		/// <param name="action">The lambda to be invoked</param>
		public void Try(IUhtMessageSite? messageSite, Action action)
		{
			if (!HasErrors)
			{
				TryNoErrorCheck(messageSite, action);
			}
		}

		/// <summary>
		/// Try the given action.  If an exception occurs that doesn't have the required
		/// context, use the supplied context to generate the message.
		/// </summary>
		/// <param name="messageSite">Message context for when the exception doesn't contain a context.</param>
		/// <param name="action">The lambda to be invoked</param>
		public void TryNoErrorCheck(IUhtMessageSite? messageSite, Action action)
		{
			try
			{
				action();
			}
			catch (Exception e)
			{
				HandleException(messageSite, e);
			}
		}

		/// <summary>
		/// Try the given action.  If an exception occurs that doesn't have the required
		/// context, use the supplied context to generate the message.
		/// </summary>
		/// <param name="instance">Instance for the action</param>
		/// <param name="action">The lambda to be invoked</param>
		public void TryNoErrorCheck<T>(T instance, Action<T> action) where T : IUhtMessageSite
		{
			try
			{
				action(instance);
			}
			catch (Exception e)
			{
				HandleException(instance, e);
			}
		}

		/// <summary>
		/// Execute the given action on all the instances
		/// </summary>
		/// <typeparam name="T">Type of the instances</typeparam>
		/// <param name="action">Action to be executed</param>
		/// <param name="instances">Instances to have action invoked on</param>
		/// <param name="allowGoWide">If true, go wide if enabled.  Otherwise single threaded</param>
		public void ForEach<T>(IEnumerable<T> instances, Action<T> action, bool allowGoWide = true) where T : IUhtMessageSite
		{
			if (HasErrors)
			{
				return;
			}

			if (GoWide && allowGoWide)
			{
				Parallel2.ForEach(instances, instance =>
				{
					TryNoErrorCheck(instance, action);
				});
			}
			else
			{
				foreach (T instance in instances)
				{
					TryNoErrorCheck(instance, action);
				}
			}
		}

		#region File manager forwarding methods
		/// <summary>
		/// Read the given source file
		/// </summary>
		/// <param name="filePath">Full or relative file path</param>
		/// <returns>Information about the read source</returns>
		public StringView ReadSource(string filePath)
		{
			if (FileManager!.ReadSource(filePath, out StringView output))
			{
				return output;
			}
			throw new UhtException($"File not found '{filePath}'");
		}

		/// <summary>
		/// Read the given source file
		/// </summary>
		/// <param name="filePath">Full or relative file path</param>
		/// <param name="output">Read source file</param>
		/// <returns>True if the file was read</returns>
		public bool ReadSource(string filePath, out UhtPoolBuffer<char> output)
		{
			return FileManager!.ReadOutput(filePath, out output);
		}

		/// <summary>
		/// Write the given contents to the file
		/// </summary>
		/// <param name="filePath">Path to write to</param>
		/// <param name="contents">Contents to write</param>
		/// <returns>True if the source was written</returns>
		internal bool WriteSource(string filePath, ReadOnlySpan<char> contents)
		{
			return FileManager!.WriteOutput(filePath, contents);
		}

		/// <summary>
		/// Write the given contents to the file if it differs from what is already on disk
		/// </summary>
		/// <param name="filePath">Path to write to</param>
		/// <param name="contents">Contents to write</param>
		/// <param name="written">Set to true if the file was written to disk</param>
		/// <returns>True if the file on disk is up to date (unchanged or successfully written)</returns>
		internal bool WriteSourceIfChanged(string filePath, StringView contents, out bool written)
		{
			return FileManager!.WriteIfChanged(filePath, contents, out written);
		}

		/// <summary>
		/// Rename the given file
		/// </summary>
		/// <param name="oldFilePath">Old file path name</param>
		/// <param name="newFilePath">New file path name</param>
		public void RenameSource(string oldFilePath, string newFilePath)
		{
			if (!FileManager!.RenameOutput(oldFilePath, newFilePath))
			{
				new UhtSimpleFileMessageSite(this, newFilePath).LogError($"Failed to rename exported file: '{oldFilePath}'");
			}
		}
		#endregion

		/// <summary>
		/// Search for the given header file by just the file name
		/// </summary>
		/// <param name="name">Name to be found</param>
		/// <returns></returns>
		public UhtHeaderFile? FindHeaderFile(string name)
		{
			if (_headerFileDictionary.TryGetValue(name, out UhtHeaderFile? headerFile))
			{
				return headerFile;
			}
			return null;
		}

		#region Namespace support
		/// <summary>
		/// Collection of all defined namespaces
		/// </summary>
		private readonly ConcurrentDictionary<string, UhtNamespace> _namespaces = [];

		/// <summary>
		/// Global namespace
		/// </summary>
		public UhtNamespace GlobalNamespace { get; } = new(null, "", "", true);

		/// <summary>
		/// The "verse" namespace
		/// </summary>
		public UhtNamespace VerseNamespace { get; init; }

		/// <summary>
		/// Given a collection of namespace names, convert them to a namespace
		/// </summary>
		/// <param name="namespaceElements"></param>
		/// <returns>The requested namespace</returns>
		public static UhtNamespace GetNamespace(List<UhtNamespaceElement> namespaceElements)
		{
			if (namespaceElements[^1].Namespace == null)
			{
				UhtNamespace currentNamespace = namespaceElements[0].Namespace!;
				for (int index = 1; index < namespaceElements.Count; index++)
				{
					if (namespaceElements[index].Namespace == null)
					{
						namespaceElements[index] = new(namespaceElements[index].Name, currentNamespace.AddChild(namespaceElements[index].Name.ToString()));
					}
					currentNamespace = namespaceElements[index].Namespace!;
				}
			}
			return namespaceElements[^1].Namespace!;
		}

		/// <summary>
		/// Given a complete string (no leading ::), return the namespace
		/// </summary>
		/// <param name="fullName">Namespace name</param>
		/// <returns>Namespace</returns>
		public UhtNamespace GetNamespace(string fullName)
		{
			if (String.IsNullOrEmpty(fullName))
			{
				return GlobalNamespace;
			}

			List<UhtNamespaceElement> elements = [];
			elements.Add(new("", GlobalNamespace));

			StringView parts = new(fullName);
			while (parts.Length > 0)
			{
				int sep = parts.Span.IndexOf("::", StringComparison.Ordinal);
				if (sep == -1)
				{
					sep = parts.Length;
				}
				elements.Add(new(new(parts.Memory[..sep]), null));
				if (sep == parts.Length)
				{
					break;
				}
				parts = new(parts.Memory[(sep + 2)..]);
			}
			return GetNamespace(elements);
		}
		#endregion

		#region IUHTMessageSource implementation
		/// <summary>
		/// Locks the addition of messages into the message queue.  Aquire this lock to force messages generated while
		/// the lock is aquired to be kept together.
		/// </summary>
		public Lock MessageLock { get; } = new();

		private readonly List<UhtMessage> _messages = [];
		private Task? _messageTask = null;
		#endregion

		#region Message and error support
		/// <summary>
		/// Register than an error has happened
		/// </summary>
		public void SignalError()
		{
			ErrorCount.Increment();
		}

		/// <summary>
		/// Log all the remaining messages to the log/console.  This just waits for any pending flushes to happen.
		/// </summary>
		public void LogMessages()
		{
			Task? messageTask;
			lock (MessageLock)
			{
				messageTask = _messageTask;
			}
			messageTask?.Wait();
		}

		/// <summary>
		/// Flush all pending messages to the logger
		/// </summary>
		private void FlushMessages()
		{
			while (true)
			{
				UhtMessage[]? messageArray;
				lock (MessageLock)
				{
					messageArray = [.. _messages];
					_messages.Clear();
					if (messageArray.Length == 0)
					{
						_messageTask = null;
						return;
					}
				}

				foreach (UhtMessage message in messageArray)
				{
					LogMessage(message);
				}
			}
		}

		/// <summary>
		/// Log the given message
		/// </summary>
		/// <param name="msg">The message to be logged</param>
		private void LogMessage(UhtMessage msg)
		{
			LogLevel logLevel;
			switch (msg.MessageType)
			{
				default:
				case UhtMessageType.Error:
				case UhtMessageType.Ice:
					logLevel = LogLevel.Error;
					break;

				case UhtMessageType.Warning:
					logLevel = LogLevel.Warning;
					break;

				case UhtMessageType.Deprecation:
					logLevel = LogLevel.Information;
					break;

				case UhtMessageType.Info:
					logLevel = LogLevel.Information;
					break;

				case UhtMessageType.Trace:
					logLevel = LogLevel.Trace;
					break;
			}

			GetMessageParts(msg, out string filePath, out int lineNumber, out string severity, out string message);
			Logger.Log(logLevel, KnownLogEvents.UHT, "{File}({Line}): {Severity}: {Message}",
				new FileReference(filePath),
				new LogValue(LogValueType.LineNumber, lineNumber.ToString()),
				new LogValue(LogValueType.Severity, severity),
				new LogValue(LogValueType.Message, message));
		}

		/// <summary>
		/// Extract the part of a message
		/// </summary>
		/// <param name="msg">Message being consider</param>
		/// <param name="filePath">Full path of file where error happened</param>
		/// <param name="lineNumber">Line number where error happened</param>
		/// <param name="severity">Severity of the error</param>
		/// <param name="message">Text of the message</param>
		private static void GetMessageParts(UhtMessage msg, out string filePath, out int lineNumber, out string severity, out string message)
		{
			filePath = "";
			lineNumber = msg.LineNumber;
			if (msg.FilePath != null)
			{
				filePath = msg.FilePath;
			}

			if (String.IsNullOrEmpty(filePath))
			{
				filePath = "UnknownSource";
			}

			switch (msg.MessageType)
			{
				case UhtMessageType.Error:
					severity = "Error";
					break;
				case UhtMessageType.Warning:
					severity = "Warning";
					break;
				case UhtMessageType.Info:
					severity = "Info";
					break;
				case UhtMessageType.Trace:
					severity = "Trace";
					break;
				case UhtMessageType.Deprecation:
					severity = "Deprecation";
					break;
				default:
				case UhtMessageType.Ice:
					severity = "Internal Compiler Error";
					break;
			}

			message = msg.Message;
		}

		/// <summary>
		/// Handle the given exception with the provided message context
		/// </summary>
		/// <param name="messageSite">Context for the exception.  Required to handled all exceptions other than UHTException</param>
		/// <param name="e">Exception being handled</param>
		private void HandleException(IUhtMessageSite? messageSite, Exception e)
		{
			switch (e)
			{
				case UhtException uhtException:
					UhtMessage message = uhtException.UhtMessage;
					message.FilePath ??= messageSite?.MessageFilePath;
					AddMessage(message);
					break;

				case JsonException jsonException:
					AddMessage(UhtMessage.MakeMessage(UhtMessageType.Error, messageSite?.MessageFilePath, (int)(jsonException.LineNumber + 1 ?? 1), jsonException.Message));
					break;

				default:
					AddMessage(UhtMessage.MakeMessage(UhtMessageType.Ice, messageSite?.MessageFilePath, 1, ExceptionUtils.FormatExceptionDetails(e)));
					break;
			}
		}
		#endregion

		[GeneratedRegex(@"^\#define\s+ENGINE_(?<Name>[A-Z]+)_VERSION\s+(?<Number>\d+)\s*$")]
		private static partial Regex GetEngineVersionFragmentRegex();

		private EngineVersion LoadEngineVersion()
		{
			if (EngineDirectory == null)
			{
				throw new UhtException("Can't parse engine version without an engine directory");
			}

			string versionHeader = Path.Combine(EngineDirectory, "Source", "Runtime", "Launch", "Resources", "Version.h");
			Logger.LogDebug("Reading engine version from file: {VersionHeader}", versionHeader);
			string[] lines;
			try
			{
				lines = File.ReadAllLines(versionHeader);
			}
			catch (Exception ex)
			{
				throw new UhtException(String.Format("Error reading engine version header '{0}': {1}", versionHeader, ex));
			}

			EngineVersion loadedVersion = new();
			bool gotMajor = false, gotMinor = false, gotPatch = false;
			Regex versionRegex = GetEngineVersionFragmentRegex();
			foreach (string line in lines)
			{
				Match match = versionRegex.Match(line);
				if (match.Success)
				{
					int matchNumber = Int32.Parse(match.Groups["Number"].Value);
					switch (match.Groups["Name"].Value)
					{
						case "MAJOR":
							loadedVersion.MajorVersion = matchNumber;
							gotMajor = true;
							break;
						case "MINOR":
							loadedVersion.MinorVersion = matchNumber;
							gotMinor = true;
							break;
						case "PATCH":
							loadedVersion.PatchVersion = matchNumber;
							gotPatch = true;
							break;
					}

					if (gotMajor && gotMinor && gotPatch)
					{
						break;
					}
				}
			}

			if (!gotMajor || !gotMinor || !gotPatch)
			{
				throw new UhtException(String.Format("Got incomplete engine version {0}", loadedVersion));
			}

			Logger.LogDebug("Got engine version {EngineVersion}", loadedVersion);
			return loadedVersion;
		}

		#region Run steps
		private void StepReadManifestFile(string manifestFilePath, UHTManifest? manifest)
		{
			ManifestFile = new UhtManifestFile(this, manifestFilePath);

			Try(ManifestFile, () =>
			{
				using TelemetrySpan _ = UbtTracer.StartActiveSpan("UHT - Read Manifest File");
				Logger.LogTrace("Step - Read Manifest File");

				if (manifest is null)
				{
					ManifestFile.Read();
				}
				else
				{
					ManifestFile.Manifest = manifest;
				}

				List<Assembly> loaded = [];
				if (Tables != null)
				{
					if (Manifest != null)
					{
						loaded = Tables.AddPlugins(Manifest.UhtPlugins);
					}
					if (EnableInputCacheRead || EnableInputCacheWrite)
					{
						Tables.ValidateCacheableTypes(Logger);
					}
				}

				if (Manifest != null)
				{
					AssemblyDateTime = UhtUtilities.GetLatestAssemblyDateTime(Manifest.UhtPlugins);
					AssemblyHash = UhtUtilities.GetAssemblyHash(loaded);
				}
				Logger.LogInformation("UHT compiled-in object format {CompiledInObjectFormat}", CompiledInObjectFormat);
			});
		}

		private void StepPrepareModules()
		{
			if (ManifestFile == null || ManifestFile.Manifest == null)
			{
				return;
			}

			Try(ManifestFile, () =>
			{
				using TelemetrySpan _ = UbtTracer.StartActiveSpan("UHT - Prepare Modules");
				Logger.LogTrace("Step - Prepare Modules");

				Dictionary<string, UhtModule> moduleLookup = [];
				Dictionary<string, UhtModule> verseModuleLookup = [];
				foreach ((int index, UHTManifest.Module manifestModule) in ManifestFile.Manifest.Modules.Index())
				{
					UhtModule module = new(this, manifestModule, index);
					_modules.Add(module);
					moduleLookup.Add(module.Module.Name, module);
					if (module.Module.VersePackageName.Length > 0)
					{
						verseModuleLookup.Add(module.Module.VersePackageName, module);
					}
					_scriptPackagesByName.TryAdd(module.ScriptPackage.SourceName, module.ScriptPackage);
				}

				foreach (UhtModule module in _modules)
				{
					foreach (string name in module.Module.ModuleDependencies)
					{
						if (moduleLookup.TryGetValue(name, out UhtModule? dep))
						{
							module.ModuleDependencies.Add(dep);
						}
					}
					foreach (string name in module.Module.VerseDependencies)
					{
						if (verseModuleLookup.TryGetValue(name, out UhtModule? dep))
						{
							module.VerseDependencies.Add(dep);
						}
					}
				}

				// Create the built-ins
				UhtModule verseBuiltIns = UhtModule.CreateVerseBuiltInsModule(this, ManifestFile.Manifest.Modules.Count);
				UhtVerseSourceFile verseBuiltInsSourceFile = verseBuiltIns.CreateVerseBuiltInsSourceFile();
				UhtModule.CreateVerseAttributeClass(verseBuiltInsSourceFile);
				verseBuiltIns.PopulateSymbolTable(_sourceSymbolTable, _verseSymbolTable);
				_modules.Add(verseBuiltIns);
			});
		}

		private void StepPrepareSources()
		{
			if (ManifestFile == null)
			{
				return;
			}

			Try(ManifestFile, () =>
			{
				using TelemetrySpan _ = UbtTracer.StartActiveSpan("UHT - Prepare Sources");
				Logger.LogTrace("Step - Prepare Sources");

				ForEach(Modules, module => module.PrepareSources());

				// Check for duplicates
				foreach (UhtModule module in Modules)
				{
					if (module.IsBuiltInModule)
					{
						continue;
					}

					_headerFiles.AddRange(module.Headers);
					foreach (UhtHeaderFile headerFile in module.Headers)
					{
						// Don't perform duplicate checks on autogenerated headers
						if (headerFile.IsAutoGenerated)
						{
							continue;
						}
						string fileName = Path.GetFileName(headerFile.FilePath);
						if (_headerFileDictionary.TryGetValue(fileName, out UhtHeaderFile? existingHeaderFile))
						{
							string normalizedFullFilePath = module.GetNormalizedFullFilePath(headerFile.FilePath);
							string normalizedExistingFullFilePath = module.GetNormalizedFullFilePath(existingHeaderFile.FilePath);
							if (!String.Equals(normalizedFullFilePath, normalizedExistingFullFilePath, StringComparison.OrdinalIgnoreCase))
							{
								IUhtMessageSite site = (IUhtMessageSite?)ManifestFile ?? this;
								site.LogError($"Two headers with the same name is not allowed. '{headerFile.FilePath}' conflicts with '{existingHeaderFile.FilePath}'");
							}
						}
						else
						{
							_headerFileDictionary.Add(fileName, headerFile);
						}
					}

					_sourceFiles.AddRange(module.Headers);
					_sourceFiles.AddRange(module.VerseFiles);
					_verseFiles.AddRange(module.VerseFiles);
				}

				// Locate the NoExportTypes.h file
				if (_headerFileDictionary.TryGetValue("NoExportTypes.h", out UhtHeaderFile? noExportTypes))
				{
					NoExportTypesHeader = noExportTypes;
				}
			});
		}

		private void StepParseSources()
		{
			if (HasErrors)
			{
				return;
			}

			using TelemetrySpan _ = UbtTracer.StartActiveSpan("UHT - Parse Sources");
			Logger.LogDebug("Step - Parse Sources");

			// The following code creates a reader task for both symbol tables that will complete once all
			// the queued reads have been completed.
			Task sourcePopulationTask = Task.Run(async () =>
			{
				await foreach (UhtModule module in _sourceSymbolPopulationChannel.Reader.ReadAllAsync())
				{
					module.PopulateSymbolTable(_sourceSymbolTable, _verseSymbolTable);
				}
			});

			Task enginePopulationTask = Task.Run(async () =>
			{
				await foreach (UhtModule module in _engineSymbolPopulationChannel.Reader.ReadAllAsync())
				{
					module.PopulateSymbolTable(_engineSymbolTable);
				}
			});

			// Populate the symbol tables on background consumers while parsing continues.
			// Modules are enqueued by OnSourceParsed as their last source finishes, so population
			// overlaps the parse phase instead of costing serial time afterwards.  The work splits
			// into two consumers over fully disjoint state — source-name tables vs engine-name
			// tables (see UhtTypeTableType) — so neither needs a lock.  Nothing may read the
			// tables until StepResolveWellKnownTypes (FindType throws before then).
			ForEach(SourceFiles, sourceFile =>
			{
				if (sourceFile is UhtHeaderFile headerFile)
				{
					if (!headerFile.IsAutoGenerated)
					{
						headerFile.ReadFromCache();
						if (!headerFile.WasCached)
						{
							headerFile.Read();
							UhtHeaderFileParser.Parse(headerFile);

							if (EnableInputCacheWrite && !headerFile.WasCached)
							{
								try
								{
									using UhtInputCacheWriter writer = new(headerFile);
									headerFile.InputCacheEntry = writer.WriteHeader(headerFile.InputCacheEntry.LastWriteTimeUtc);
								}
								catch (Exception ex)
								{
									Logger.LogInformation(ex, "File {Filename} failed to serialize to input cache: {Message}", headerFile.FilePath, ex.Message);
									FilesCacheWriteErrors.Increment();
								}
							}

							if (ReportEmptyHeaders)
							{
								Logger.LogWarning("Header '{Filename}' was parsed but contains no definitions.", headerFile.FilePath);
							}
						}
					}

					// Resolve the interfaces on the header
					headerFile.ResolveInterfaces();

					// Notify the module we are done
					headerFile.Module.OnSourceParsed();
				}
				else if (sourceFile is UhtVerseSourceFile verseSourceFile)
				{
					// Read the contents
					verseSourceFile.Read();

					// Parse the source
					verseSourceFile.Parse(null);

					// Notify the module we are done
					verseSourceFile.Module.OnSourceParsed();
				}
				else
				{
					throw new UhtIceException("Unexpected source file type");
				}
			}, true);

			// Mark the source symbol writer population as complete and wait for the reader to finish
			_sourceSymbolPopulationChannel.Writer.Complete();
			sourcePopulationTask.Wait();

			// Mark the engine symbol writer population as complete and wait for the writer to finish
			_engineSymbolPopulationChannel.Writer.Complete();
			enginePopulationTask.Wait();
			_symbolTablesPopulated = true;
		}

		/// <summary>
		/// Queue a module whose headers have all been parsed for global symbol table population.
		/// </summary>
		/// <param name="module">Module to populate</param>
		/// <param name="typeTable">Type of table to populate</param>
		internal void QueueModuleSymbolPopulation(UhtModule module, UhtTypeTableType typeTable)
		{
			Channel<UhtModule> channel = typeTable switch
			{
				UhtTypeTableType.Source => _sourceSymbolPopulationChannel,
				UhtTypeTableType.Engine => _engineSymbolPopulationChannel,
				_ => throw new NotImplementedException("Unexpected symbol table type")
			};
			channel.Writer.TryWrite(module);
		}

		private void StepWriteInputCache()
		{
			if (HasErrors)
			{
				return;
			}

			if (EnableInputCacheWrite)
			{
				using TelemetrySpan _ = UbtTracer.StartActiveSpan("UHT - Write Input Caches");
				Logger.LogDebug("Step - Write Input Caches");
				List<Task> tasks = [];
				foreach (UhtModule module in Modules)
				{
					bool isDirty = false;
					foreach (UhtHeaderFile header in module.Headers)
					{
						if (!header.WasCached && !header.IsAutoGenerated)
						{
							isDirty = true;
							break;
						}
					}
					if (isDirty)
					{
						tasks.Add(Task.Factory.StartNew(() => { UhtInputCache.Write(module, ConfigData.Span); }, CancellationToken.None, TaskCreationOptions.None, TaskScheduler.Default));
					}
				}
				_inputCacheWriteTasks = [.. tasks];
			}
		}

		private void StepResolveWellKnownTypes()
		{
			Try(null, () =>
			{
				using TelemetrySpan _ = UbtTracer.StartActiveSpan("UHT - Resolve well known types");
				Logger.LogDebug("Step - Resolve well known types");

				ResolveWellKnownTypes();
			});
		}

		private void StepPresortTypes()
		{
			using TelemetrySpan _ = UbtTracer.StartActiveSpan("UHT - Presort types");
			Logger.LogTrace("Step - Presort types");
			PresortTypes();
		}

		private void StepBindVerseSuperAndBases()
		{
			using TelemetrySpan _ = UbtTracer.StartActiveSpan("UHT - Bind verse super and bases");
			Logger.LogTrace("Step - Bind verse super and bases");
			ForEach(VerseFiles, sourceFile => sourceFile.Resolve(UhtResolvePhase.Bind), true);
			ForEach(Modules, module => module.VerseRootModule?.Resolve(UhtResolvePhase.Bind), true);
		}

		private void StepResolveVerseBases()
		{
			using TelemetrySpan _ = UbtTracer.StartActiveSpan("UHT - Resolve verse bases");
			Logger.LogTrace("Step - Resolve verse bases");
			ForEach(VerseFiles, sourceFile => sourceFile.Resolve(UhtResolvePhase.Bases), true);
			ForEach(Modules, module => module.VerseRootModule?.Resolve(UhtResolvePhase.Bases), true);
		}

		private void StepResolveVerseProperties()
		{
			using TelemetrySpan _ = UbtTracer.StartActiveSpan("UHT - Resolve verse properties");
			Logger.LogTrace("Step - Resolve properties");
			ForEach(VerseFiles, sourceFile => sourceFile.Resolve(UhtResolvePhase.Properties), true);
			ForEach(Modules, module => module.VerseRootModule?.Resolve(UhtResolvePhase.Properties), true);
		}

		private void StepResolveVerseFinal()
		{
			using TelemetrySpan _ = UbtTracer.StartActiveSpan("UHT - Resolve vesre final");
			Logger.LogTrace("Step - Resolve final");
			ForEach(VerseFiles, sourceFile => sourceFile.Resolve(UhtResolvePhase.Final), true);
			ForEach(Modules, module => module.VerseRootModule?.Resolve(UhtResolvePhase.Final), true);
		}

		private void StepBindSuperAndBases()
		{
			using TelemetrySpan _ = UbtTracer.StartActiveSpan("UHT - Bind super and bases");
			Logger.LogTrace("Step - Bind super and bases");
			ForEach(HeaderFiles, sourceFile => sourceFile.Resolve(UhtResolvePhase.Bind), true);
			ForEach(Modules, module => module.AutoGeneratedHeader.ResolveAutoGenerated(UhtResolvePhase.Bind), true);
		}

		private void StepResolveBases()
		{
			using TelemetrySpan _ = UbtTracer.StartActiveSpan("UHT - Resolve bases");
			Logger.LogTrace("Step - Resolve bases");
			ForEach(HeaderFiles, sourceFile => sourceFile.Resolve(UhtResolvePhase.Bases), true);
			ForEach(Modules, module => module.AutoGeneratedHeader.ResolveAutoGenerated(UhtResolvePhase.Bases), true);
		}

		private void StepResolveProperties()
		{
			using TelemetrySpan _ = UbtTracer.StartActiveSpan("UHT - Resolve properties");
			Logger.LogTrace("Step - Resolve properties");
			ForEach(HeaderFiles, sourceFile => sourceFile.Resolve(UhtResolvePhase.Properties), true);
			ForEach(Modules, module => module.AutoGeneratedHeader.ResolveAutoGenerated(UhtResolvePhase.Properties), true);
		}

		private void StepResolveFinal()
		{
			using TelemetrySpan _ = UbtTracer.StartActiveSpan("UHT - Resolve final");
			Logger.LogTrace("Step - Resolve final");
			ForEach(HeaderFiles, sourceFile => sourceFile.Resolve(UhtResolvePhase.Final), true);
			ForEach(Modules, module => module.AutoGeneratedHeader.ResolveAutoGenerated(UhtResolvePhase.Final), true);
		}

		private void StepResolveValidate()
		{
			using TelemetrySpan _ = UbtTracer.StartActiveSpan("UHT - Resolve validate");
			Logger.LogTrace("Step - Resolve validate");
			ForEach(HeaderFiles, headerFile => headerFile.Validate(UhtValidationOptions.None), true);
		}

		private void StepCollectReferences()
		{
			using TelemetrySpan _ = UbtTracer.StartActiveSpan("UHT - Collect references");
			Logger.LogTrace("Step - Collect references");
			ForEach(HeaderFiles, headerFile => headerFile.CollectReferences());
			ForEach(Modules, module => module.CollectReferences());

			// If needed, verify that all referenced modules are direct dependencies
			if (!HasErrors && TargetSettings?.ValidateModuleDependencies is true && IsUsingCompiledInObjectFormat(UhtCompiledInObjectFormat.ConstInit))
			{
				foreach (UhtModule module in Modules)
				{
					HashSet<string> moduleDependencies = [..module.Module.ModuleDependencies];
					foreach (UhtModule otherModule in module.SortedReferencedModules)
					{
						if (!moduleDependencies.Contains(otherModule.ShortName))
						{
							this.LogError($"Module {module.ShortName} needs a link dependency on module {otherModule.ShortName} to link UObjects, but it does not have one.");
						}
					}
				}
			}
		}
		#endregion

		#region Symbol table support
		private readonly UhtSourceSymbolTable _sourceSymbolTable;
		private readonly UhtEngineSymbolTable _engineSymbolTable;
		private readonly UhtVerseSymbolTable _verseSymbolTable;

		/// <summary>
		/// Symbol table for the UE type's source name
		/// </summary>
		public IUhtReadOnlySourceSymbolTable SourceSymbolTable
		{
			get
			{
				CheckReadOnlyAccess();
				return _sourceSymbolTable;
			}
		}

		/// <summary>
		/// Symbol table for the UE type's engine name
		/// </summary>
		public IUhtReadOnlyEngineSymbolTable EngineSymbolTable
		{
			get
			{
				CheckReadOnlyAccess();
				return _engineSymbolTable;
			}
		}

		/// <summary>
		/// Symbol table for the verse types
		/// </summary>
		public IUhtReadOnlyVerseSymbolTable VerseSymbolTable
		{
			get
			{
				CheckReadOnlyAccess();
				return _verseSymbolTable;
			}
		}

		/// <summary>
		/// Channel feeding the source name symbol table
		/// </summary>
		private readonly Channel<UhtModule> _sourceSymbolPopulationChannel = Channel.CreateUnbounded<UhtModule>(new UnboundedChannelOptions { SingleReader = true, SingleWriter = false });

		/// <summary>
		/// Channel feeding the ending name symbol table
		/// </summary>
		private readonly Channel<UhtModule> _engineSymbolPopulationChannel = Channel.CreateUnbounded<UhtModule>(new UnboundedChannelOptions { SingleReader = true, SingleWriter = false });

		/// <summary>
		/// If true, the symbol tables have been populated
		/// </summary>
		private bool _symbolTablesPopulated = false;

		/// <summary>
		/// Make sure that a symbol table has been populated before the read only interface is returned
		/// </summary>
		/// <exception cref="UhtIceException"></exception>
		private void CheckReadOnlyAccess()
		{
			if (!_symbolTablesPopulated)
			{
				throw new UhtIceException("Access to the read only interface is prohibited until the symbol table is populated.");
			}
		}
		#endregion

		#region Topological testing of headers and structs
		private enum TopologicalState
		{
			Unmarked,
			Temporary,
			Permanent,
		}

		private void TopologicalHeaderVisit(List<TopologicalState> states, UhtHeaderFile visit, List<UhtHeaderFile> headerStack)
		{
			headerStack.Add(visit);
			switch (states[visit.HeaderFileTypeIndex])
			{
				case TopologicalState.Unmarked:
					states[visit.HeaderFileTypeIndex] = TopologicalState.Temporary;
					foreach (UhtHeaderFile referenced in visit.ReferencedHeadersNoLock)
					{
						TopologicalHeaderVisit(states, referenced, headerStack);
					}
					states[visit.HeaderFileTypeIndex] = TopologicalState.Permanent;
					_sortedHeaderFiles.Add(visit);
					break;

				case TopologicalState.Temporary:
					{
						int index = headerStack.IndexOf(visit);
						if (index == -1 || index == headerStack.Count - 1)
						{
							throw new UhtIceException("Error locating include file loop");
						}
						index++;
						visit.LogError("Circular dependency detected:");
						UhtHeaderFile previous = visit;
						for (int loopIndex = index; loopIndex < headerStack.Count; loopIndex++)
						{
							UhtHeaderFile next = headerStack[loopIndex];
							previous.LogError($"includes/requires '{next.FilePath}'");
							previous = next;
						}
					}
					break;

				case TopologicalState.Permanent:
					break;

				default:
					throw new UhtIceException("Unknown topological state");
			}
			headerStack.RemoveAt(headerStack.Count - 1);
		}

		private void TopologicalSortHeaderFiles()
		{
			Try(null, () =>
			{
				using TelemetrySpan _ = UbtTracer.StartActiveSpan("UHT - Topological Sort Header Files");
				Logger.LogTrace("Step - Topological Sort Header Files");

				// Initialize a scratch table for topological states
				_sortedHeaderFiles.Capacity = HeaderFileTypeCount;
				List<TopologicalState> states = new(HeaderFileTypeCount);
				for (int index = 0; index < HeaderFileTypeCount; ++index)
				{
					states.Add(TopologicalState.Unmarked);
				}

				List<UhtHeaderFile> headerStack = new(32); // arbitrary capacity
				foreach (UhtHeaderFile headerFile in HeaderFiles)
				{
					if (states[headerFile.HeaderFileTypeIndex] == TopologicalState.Unmarked)
					{
						TopologicalHeaderVisit(states, headerFile, headerStack);
					}
				}
			});
		}

		private void TopologicalStructVisitChildren(int[] verified, UhtHeaderFile visit, List<UhtStruct> structStack)
		{
			foreach (UhtType child in visit.Children)
			{
				if (child is UhtStruct childStruct)
				{
					TopologicalStructVisit(verified, childStruct, structStack);
				}
			}
		}

		private void TopologicalStructVisitChildren(int[] verified, UhtType visit, List<UhtStruct> structStack)
		{
			foreach (UhtType child in visit.Children)
			{
				if (child is UhtStruct childStruct)
				{
					TopologicalStructVisit(verified, childStruct, structStack);
				}
			}
		}

		private void TopologicalStructVisit(int[] verified, UhtStruct visit, List<UhtStruct> structStack)
		{
			// The verified table is shared between the parallel workers but only ever transitions
			// 0 -> 1 (subtree proven acyclic).  Racing workers can at worst traverse the same
			// subtree twice; they can never see a false cycle because the on-path state lives in
			// each worker's own stack rather than the shared table.
			if (Volatile.Read(ref verified[visit.ObjectTypeIndex]) != 0)
			{
				return;
			}

			int pathIndex = structStack.IndexOf(visit);
			structStack.Add(visit);
			if (pathIndex != -1)
			{
				visit.LogError("Recursive class/struct definition:");
				UhtStruct previous = visit;
				for (int loopIndex = pathIndex + 1; loopIndex < structStack.Count; loopIndex++)
				{
					UhtStruct next = structStack[loopIndex];
					previous.LogError($"'{previous.SourceName}' inherits '{next.SourceName}'");
					previous = next;
				}
			}
			else
			{
				if (visit.Super != null)
				{
					TopologicalStructVisit(verified, visit.Super, structStack);
				}
				foreach (UhtStruct baseStruct in visit.Bases)
				{
					TopologicalStructVisit(verified, baseStruct, structStack);
				}
				if (visit is UhtClass classObj)
				{
					foreach (UhtStruct verseInterface in classObj.VerseInterfaces)
					{
						TopologicalStructVisit(verified, verseInterface, structStack);
					}
				}
				TopologicalStructVisitChildren(verified, visit, structStack);
				Volatile.Write(ref verified[visit.ObjectTypeIndex], 1);
			}
			structStack.RemoveAt(structStack.Count - 1);
		}

		private void TopologicalStructVisitChildren(int[] verified, UhtVerseType visit, List<UhtVerseClass> classStack)
		{
			foreach (UhtVerseType child in visit.Children)
			{
				if (child is UhtVerseClass childClass)
				{
					TopologicalStructVisit(verified, childClass, classStack);
				}
				else
				{
					TopologicalStructVisitChildren(verified, child, classStack);
				}
			}
		}

		private void TopologicalStructVisit(int[] verified, UhtVerseClass visit, List<UhtVerseClass> classStack)
		{
			// The verified table is shared between the parallel workers but only ever transitions
			// 0 -> 1 (subtree proven acyclic).  Racing workers can at worst traverse the same
			// subtree twice; they can never see a false cycle because the on-path state lives in
			// each worker's own stack rather than the shared table.
			if (Volatile.Read(ref verified[visit.VerseClassIndex]) != 0)
			{
				return;
			}

			int pathIndex = classStack.IndexOf(visit);
			classStack.Add(visit);
			if (pathIndex != -1)
			{
				visit.LogError("Recursive class/struct definition:");
				UhtVerseClass previous = visit;
				for (int loopIndex = pathIndex + 1; loopIndex < classStack.Count; loopIndex++)
				{
					UhtVerseClass next = classStack[loopIndex];
					previous.LogError($"'{previous.Name}' inherits '{next.Name}'");
					previous = next;
				}
			}
			else
			{
				foreach (UhtVerseClass baseClass in visit.ResolvedBases)
				{
					TopologicalStructVisit(verified, baseClass, classStack);
				}
				TopologicalStructVisitChildren(verified, visit, classStack);
				Volatile.Write(ref verified[visit.VerseClassIndex], 1);
			}
			classStack.RemoveAt(classStack.Count - 1);
		}

		private void RecursiveVerseStructCheck()
		{
			Try(null, () =>
			{
				{
					using TelemetrySpan _ = UbtTracer.StartActiveSpan("UHT - Check for recursive verse classes");
					Logger.LogTrace("Step - Check for recursive verse classes");

					int[] verseClassVerified = new int[VerseClassCount];
					ForEach(VerseFiles, verseSourceFile =>
					{
						if (verseSourceFile.PackageModulePart != null)
						{
							List<UhtVerseClass> classStack = new(32); // arbitrary capacity
							TopologicalStructVisitChildren(verseClassVerified, verseSourceFile.PackageModulePart, classStack);
						}
					}, true);
				}
			});
		}

		private void RecursiveStructCheck()
		{
			Try(null, () =>
			{
				{
					using TelemetrySpan _ = UbtTracer.StartActiveSpan("UHT - Check for recursive structs");
					Logger.LogTrace("Step - Check for recursive structs");

					int[] objectTypeVerified = new int[ObjectTypeCount];
					ForEach(HeaderFiles, headerFile =>
					{
						List<UhtStruct> structStack = new(32); // arbitrary capacity
						TopologicalStructVisitChildren(objectTypeVerified, headerFile, structStack);
					}, true);
				}
			});
		}
		#endregion

		#region Presorting types
		record struct UhtPackageAndObjects(UhtPackage Package, UhtObject[]? Objects);

		private void PresortTypes()
		{
			UhtPackageAndObjects[] packages = new UhtPackageAndObjects[PackageTypeCount];
			foreach (UhtModule module in Modules)
			{
				foreach (UhtPackage package in module.Packages)
				{
					packages[package.PackageTypeIndex].Package = package;
				}
			}

			Parallel2.ForEach(packages, x =>
			{
				using ArrayPooled<UhtObject> scratchObjects = ArrayPool<UhtObject>.Shared.UsingRented(1024);
				List<UhtObject> sortedObjects = [];
				PresortTypes(x.Package, sortedObjects, scratchObjects.Value.AsSpan());
				packages[x.Package.PackageTypeIndex].Objects = [.. sortedObjects];
			});

			Array.Sort(packages, (x, y) =>
			{
				int compare = StringComparer.Ordinal.Compare(x.Package.SourceName, y.Package.SourceName);
				if (compare != 0)
				{
					return compare;
				}

				// Modules sharing a /Script/ package each have a package of that name, created in parse order, which varies between runs
				return StringComparer.Ordinal.Compare(x.Package.Module.Module.Name, y.Package.Module.Module.Name);
			});

			int packageIndex = 0;
			int objectIndex = 0;
			foreach (UhtPackageAndObjects objects in packages)
			{
				objects.Package.PackageSortIndex = packageIndex++;
				foreach (UhtObject obj in objects.Objects!)
				{
					obj.ObjectSortIndex = objectIndex++;
				}
			}
		}

		private static void PresortTypes(UhtObject type, List<UhtObject> sortedObjects, Span<UhtObject> scratchObjects)
		{
			sortedObjects.Add(type);
			int childCount = type.Children.Count;
			if (childCount != 0)
			{
				Span<UhtObject> childObjects;
				Span<UhtObject> subScratchObjects;
				UhtObject[]? localArray = null;

				if (scratchObjects.Length >= childCount)
				{
					childObjects = scratchObjects[..childCount];
					subScratchObjects = scratchObjects[childCount..];
				}
				else
				{
					localArray = new UhtObject[childCount];
					childObjects = localArray.AsSpan();
					subScratchObjects = scratchObjects;
				}

				int count = 0;
				foreach (UhtType child in type.Children)
				{
					if (child is UhtObject obj)
					{
						childObjects[count++] = obj;
					}
				}
				childObjects = childObjects[..count];
				childObjects.Sort((x, y) =>
				{
					int result = Comparer<int>.Default.Compare((int)x.EngineType, (int)y.EngineType);
					if (result != 0)
					{
						return result;
					}
					string lhs = x is UhtFunction ? x.EngineName : x.SourceName;
					string rhs = y is UhtFunction ? y.EngineName : y.SourceName;
					return StringComparer.Ordinal.Compare(lhs, rhs);
				});
				foreach (UhtObject obj in childObjects)
				{
					PresortTypes(obj, sortedObjects, subScratchObjects);
				}
			}
		}
		#endregion

		#region Validation helpers
		private readonly HashSet<UhtScriptStruct> _scriptStructsValidForNet = [];

		/// <summary>
		/// Guards _scriptStructsValidForNet
		/// </summary>
		private readonly Lock _scriptStructsValidForNetLock = new();

		/// <summary>
		/// Validate that the given referenced script structure is valid for network operations.  If the structure
		/// is valid, then the result will be cached.  It not valid, errors will be generated each time the structure
		/// is referenced.
		/// </summary>
		/// <param name="referencingProperty">The property referencing a structure</param>
		/// <param name="referencedScriptStruct">The script structure being referenced</param>
		/// <returns></returns>
		public bool ValidateScriptStructOkForNet(UhtProperty referencingProperty, UhtScriptStruct referencedScriptStruct)
		{

			// Check for existing value
			lock (_scriptStructsValidForNetLock)
			{
				if (_scriptStructsValidForNet.Contains(referencedScriptStruct))
				{
					return true;
				}
			}

			bool isStructValid = true;

			// Check the super chain structure
			UhtScriptStruct? superScriptStruct = referencedScriptStruct.SuperScriptStruct;
			if (superScriptStruct != null)
			{
				if (!ValidateScriptStructOkForNet(referencingProperty, superScriptStruct))
				{
					isStructValid = false;
				}
			}

			// Check the structure properties
			foreach (UhtProperty property in referencedScriptStruct.Properties)
			{
				if (!property.ValidateStructPropertyOkForNet(referencingProperty))
				{
					isStructValid = false;
					break;
				}
			}

			// Save the results
			if (isStructValid)
			{
				lock (_scriptStructsValidForNetLock)
				{
					_scriptStructsValidForNet.Add(referencedScriptStruct);
				}
			}
			return isStructValid;
		}
		#endregion

		#region Exporting

		/// <summary>
		/// Enable/Disable an exporter.  This overrides the default state of the exporter.
		/// </summary>
		/// <param name="name">Name of the exporter</param>
		/// <param name="enabled">If true, the exporter is to be enabled</param>
		public void SetExporterStatus(string name, bool enabled)
		{
			_exporterStates[name] = enabled;
		}

		/// <summary>
		/// Test to see if the given exporter plugin is enabled.
		/// </summary>
		/// <param name="pluginName">Name of the plugin</param>
		/// <param name="includeTargetCheck">If true, include a target check</param>
		/// <returns>True if enabled</returns>
		public bool IsPluginEnabled(string pluginName, bool includeTargetCheck)
		{
			if (_projectJson == null && ProjectDirectory != null && ProjectFile != null)
			{
				if (ReadSource(ProjectFile, out UhtPoolBuffer<char> contents))
				{
					_projectJson = JsonDocument.Parse(contents.Memory);
					UhtPoolBuffers.Return<char>(contents);
				}
			}

			if (_projectJson == null)
			{
				return false;
			}

			JsonObject rootObject = new(_projectJson.RootElement);
			if (rootObject.TryGetObjectArrayField("Plugins", out JsonObject[]? plugins))
			{
				foreach (JsonObject plugin in plugins)
				{
					if (!plugin.TryGetStringField("Name", out string? testPluginName) || !String.Equals(pluginName, testPluginName, StringComparison.OrdinalIgnoreCase))
					{
						continue;
					}
					if (!plugin.TryGetBoolField("Enabled", out bool enabled) || !enabled)
					{
						return false;
					}
					if (includeTargetCheck && Manifest != null)
					{
						if (plugin.TryGetStringArrayField("TargetAllowList", out string[]? allowList))
						{
							if (allowList.Contains(Manifest.TargetName, StringComparer.OrdinalIgnoreCase))
							{
								return true;
							}
						}
						if (plugin.TryGetStringArrayField("TargetDenyList", out string[]? denyList))
						{
							if (denyList.Contains(Manifest.TargetName, StringComparer.OrdinalIgnoreCase))
							{
								return false;
							}
						}
					}
					return true;
				}
			}
			return false;
		}

		private void StepExport()
		{
			HashSet<string> externalDependencies = [];
			Try(null, () =>
			{
				Logger.LogDebug("Step - Exports");

				foreach (UhtExporter exporter in ExporterTable)
				{
					if (!_exporterStates.TryGetValue(exporter.Name, out bool run))
					{
						run = Config!.IsExporterEnabled(exporter.Name) ||
							(exporter.Options.HasAnyFlags(UhtExporterOptions.Default) && !NoDefaultExporters);
					}

					UHTManifest.Module? pluginModule = null;
					if (!String.IsNullOrEmpty(exporter.ModuleName))
					{
						foreach (UHTManifest.Module module in Manifest!.Modules)
						{
							if (String.Equals(module.Name, exporter.ModuleName, StringComparison.OrdinalIgnoreCase))
							{
								pluginModule = module;
								break;
							}
						}
						if (pluginModule == null)
						{
							// Downgraded from a warning, due to the inability to override
							// the exporter via .ini per build configuration, and due to FN Cook 
							// Process this has been downgraded from warn to info.
							Logger.LogInformation("Exporter \"{ExporterName}\" skipped because module \"{ModuleName}\" was not found in manifest", exporter.Name, exporter.ModuleName);
							continue;
						}
					}

					if (run)
					{
						using TelemetrySpan _ = UbtTracer.StartActiveSpan($"UHT - Export {exporter.Name}");
						Logger.LogDebug("       Running exporter {ExporterName}", exporter.Name);
						UhtExportFactory factory = new(this, pluginModule, exporter);
						factory.Run();
						foreach (UhtExportFactory.Output output in factory.Outputs)
						{
							if (output.Written)
							{
								FilesWritten.Increment();
							}
						}
						foreach (string dep in factory.ExternalDependencies)
						{
							externalDependencies.Add(dep);
						}
					}
					else
					{
						Logger.LogDebug("       Exporter {ExporterName} skipped", exporter.Name);
					}
				}

				// Save the collected external dependencies
				if (!String.IsNullOrEmpty(Manifest!.ExternalDependenciesFile))
				{
					using StreamWriter output = new(Manifest!.ExternalDependenciesFile);
					foreach (string dep in externalDependencies)
					{
						output.WriteLine(dep);
					}
				}
			});
		}
		#endregion

		#region Other helper methods
		/// <summary>
		/// Test to see if the given property is an incomplete return type
		/// </summary>
		/// <param name="property"></param>
		/// <returns></returns>
		public bool IsIncompleteReturn(UhtProperty? property)
		{
			return property is UhtEnumProperty enumProperty && enumProperty.Enum == EVerseNativeCallResult;
		}
		#endregion
	}
}
