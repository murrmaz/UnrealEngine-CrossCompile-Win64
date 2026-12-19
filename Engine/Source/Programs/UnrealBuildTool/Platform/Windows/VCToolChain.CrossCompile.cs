// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.Xml.Linq;
using EpicGames.Core;
using UnrealBuildBase;

namespace UnrealBuildTool
{
	/// <summary>
	/// The actions which differ on a host that builds Windows targets with a cross compiler. Such a host has no rc.exe or mt.exe,
	/// so resources are compiled by llvm-rc and the application manifest is linked as a resource.
	/// </summary>
	partial class VCToolChain : ISPCToolChain
	{
		/// <inheritdoc/>
		public override string GetISPCHostCompilerPath(UnrealTargetPlatform hostPlatform)
		{
			if (!MicrosoftPlatformSDK.IsCrossCompiling)
			{
				return base.GetISPCHostCompilerPath(hostPlatform);
			}
			return LinuxHostISPC.Compiler?.FullName
				?? throw new BuildException("Unable to find the ISPC compiler for Windows targets in {0}. To set it up, run \"{1}\".", LinuxHostISPC.BaseDir, MicrosoftPlatformSDK.CrossCompileSetupScript);
		}

		/// <summary>
		/// Adds the argument which makes the compiler find Windows SDK and MSVC files whatever the case of their names, if the host needs it
		/// </summary>
		/// <param name="compileEnvironment">The compile environment</param>
		/// <param name="arguments">Arguments to add to</param>
		private void AddCaseInsensitiveOverlayArgument(CppCompileEnvironment compileEnvironment, List<string> arguments)
		{
			if (EnvVars.CaseInsensitiveOverlayFile != null)
			{
				arguments.Add($"-Xclang -ivfsoverlay -Xclang \"{NormalizeCommandLinePath(EnvVars.CaseInsensitiveOverlayFile, compileEnvironment.RootPaths)}\"");
			}
		}

		/// <summary>
		/// Gets the resource compiler arguments on a cross compiling host, where llvm-rc compiles a script which the C++ compiler preprocessed
		/// </summary>
		/// <param name="compileEnvironment">Environment the resource is compiled in</param>
		/// <param name="rcFile">The resource script</param>
		/// <param name="compiledResourceFile">The compiled resource</param>
		/// <param name="outputDir">Directory for intermediate files</param>
		/// <param name="resourceArguments">Arguments for rc.exe, which the include paths and definitions are taken from</param>
		/// <param name="compileAction">The resource compile action, which gets the preprocessed script as a prerequisite</param>
		/// <param name="graph">The graph to add the preprocessing action to</param>
		/// <returns>Arguments for llvm-rc</returns>
		private List<string> GetCrossCompileResourceArguments(CppCompileEnvironment compileEnvironment, FileItem rcFile, FileItem compiledResourceFile, DirectoryReference outputDir, List<string> resourceArguments, Action compileAction, IActionGraphBuilder graph)
		{
			CppRootPaths rootPaths = compileEnvironment.RootPaths;
			FileItem preprocessedFile = PreprocessRCFile(compileEnvironment, rcFile, outputDir, resourceArguments, compileAction.PrerequisiteItems, graph);
			compileAction.PrerequisiteItems.Add(preprocessedFile);

			// Files named by the script are found relative to it, and the preprocessed copy is in another directory
			return
			[
				"/no-preprocess",
				"/l 0x409",
				$"/I \"{NormalizeCommandLinePath(rcFile.Location.Directory, rootPaths)}\"",
				$"/fo \"{NormalizeCommandLinePath(compiledResourceFile, rootPaths)}\"",
				$"\"{NormalizeCommandLinePath(preprocessedFile, rootPaths)}\""
			];
		}

		/// <summary>
		/// Preprocesses a resource script with the C++ compiler. llvm-rc can only preprocess with an executable named clang, which EpicClang does not deploy.
		/// </summary>
		/// <param name="compileEnvironment">Environment the resource is compiled in</param>
		/// <param name="rcFile">The resource script</param>
		/// <param name="outputDir">Directory for the preprocessed script</param>
		/// <param name="resourceArguments">Arguments for the resource compiler, which the include paths and definitions are taken from</param>
		/// <param name="prerequisiteItems">Files the resource script depends on</param>
		/// <param name="graph">The graph to add the action to</param>
		/// <returns>The preprocessed script</returns>
		private FileItem PreprocessRCFile(CppCompileEnvironment compileEnvironment, FileItem rcFile, DirectoryReference outputDir, IEnumerable<string> resourceArguments, IEnumerable<FileItem> prerequisiteItems, IActionGraphBuilder graph)
		{
			CppRootPaths rootPaths = compileEnvironment.RootPaths;
			FileItem preprocessedFile = FileItem.GetItemByFileReference(FileReference.Combine(outputDir, $"{Path.GetFileName(rcFile.AbsolutePath)}.i"));

			List<string> arguments =
			[
				"/nologo",
				"/X",
				"/TC",
				"/P",
				"-Wno-nonportable-include-path",
				$"--target={(compileEnvironment.Architecture.bIsX64 ? "x86_64" : "arm64")}-pc-windows-msvc",
				"/DRC_INVOKED",
				.. resourceArguments.Where(x => x.StartsWith("/I", StringComparison.Ordinal) || x.StartsWith("/D", StringComparison.Ordinal)),
				$"/Fi\"{NormalizeCommandLinePath(preprocessedFile, rootPaths)}\"",
				$"\"{NormalizeCommandLinePath(rcFile, rootPaths)}\""
			];
			AddClangResourceDirArgument(compileEnvironment, arguments);
			AddCaseInsensitiveOverlayArgument(compileEnvironment, arguments);

			FileItem responseFile = FileItem.GetItemByFileReference(GetResponseFileName(preprocessedFile));
			graph.CreateIntermediateTextFile(responseFile, arguments);

			Action preprocessAction = graph.CreateAction(ActionType.Compile);
			preprocessAction.RootPaths = rootPaths;
			preprocessAction.CommandDescription = $"Preprocess Resource [{compileEnvironment.Architecture.WindowsName}]";
			preprocessAction.WorkingDirectory = Unreal.EngineSourceDirectory;
			preprocessAction.CommandPath = EnvVars.CompilerPath;
			preprocessAction.CommandArguments = $"--driver-mode=cl @\"{NormalizeCommandLinePath(responseFile, rootPaths)}\"";
			preprocessAction.StatusDescription = Path.GetFileName(rcFile.AbsolutePath);
			preprocessAction.PrerequisiteItems.UnionWith(prerequisiteItems);
			preprocessAction.PrerequisiteItems.Add(rcFile);
			preprocessAction.PrerequisiteItems.Add(responseFile);
			preprocessAction.ProducedItems.Add(preprocessedFile);
			preprocessAction.CacheBucket = GetCacheBucket(Target, compileEnvironment);

			return preprocessedFile;
		}

		/// <summary>
		/// Compiles an application manifest to a resource. lld-link runs mt.exe from the Windows SDK to embed a manifest, unless it was built with libxml2.
		/// </summary>
		/// <param name="linkEnvironment">Environment of the executable</param>
		/// <param name="manifestFile">The manifest to embed</param>
		/// <param name="outputFile">The executable</param>
		/// <param name="graph">The graph to add the action to</param>
		/// <returns>The compiled resource</returns>
		private FileItem CreateManifestResource(LinkEnvironment linkEnvironment, FileItem manifestFile, FileItem outputFile, IActionGraphBuilder graph)
		{
			CppRootPaths rootPaths = linkEnvironment.RootPaths;
			string baseName = $"{outputFile.Location.GetFileName()}.manifest";

			// Embed a dependency on the SxS assembly manifest. this is for dependent runtime DLLs
			if (!Target.Architecture.bIsX64)
			{
#pragma warning disable CA1308 // Normalize strings to uppercase - external argument should use the correct case
				string assemblyName = Target.Architecture.ToString().ToLowerInvariant();
#pragma warning restore CA1308
				XDocument document = XDocument.Load(manifestFile.AbsolutePath);
				XNamespace xmlNs = document.Root!.Name.Namespace;
				document.Root.Add(new XElement(xmlNs + "dependency", new XElement(xmlNs + "dependentAssembly", new XElement(xmlNs + "assemblyIdentity",
					new XAttribute("name", assemblyName), new XAttribute("processorArchitecture", "arm64"), new XAttribute("version", "1.0.0.0"), new XAttribute("type", "win32")))));

				manifestFile = FileItem.GetItemByFileReference(FileReference.Combine(linkEnvironment.IntermediateDirectory!, baseName));
				graph.CreateIntermediateTextFile(manifestFile, $"{document.Declaration}{Environment.NewLine}{document}");
			}

			// Resource 1 of type 24 (RT_MANIFEST) is the manifest for the process
			FileItem scriptFile = FileItem.GetItemByFileReference(FileReference.Combine(linkEnvironment.IntermediateDirectory!, $"{baseName}.rc"));
			graph.CreateIntermediateTextFile(scriptFile, $"1 24 \"{NormalizeCommandLinePath(manifestFile, rootPaths)}\"");

			FileItem resourceFile = FileItem.GetItemByFileReference(FileReference.Combine(linkEnvironment.IntermediateDirectory!, $"{baseName}.res"));

			Action compileAction = graph.CreateAction(ActionType.Compile);
			compileAction.RootPaths = rootPaths;
			compileAction.CommandDescription = $"Resource [{linkEnvironment.Architecture.WindowsName}]";
			compileAction.WorkingDirectory = Unreal.EngineSourceDirectory;
			compileAction.CommandPath = EnvVars.ResourceCompilerPath;
			compileAction.CommandArguments = $"/no-preprocess /l 0x409 /fo \"{NormalizeCommandLinePath(resourceFile, rootPaths)}\" \"{NormalizeCommandLinePath(scriptFile, rootPaths)}\"";
			compileAction.StatusDescription = baseName;
			compileAction.PrerequisiteItems.Add(manifestFile);
			compileAction.PrerequisiteItems.Add(scriptFile);
			compileAction.ProducedItems.Add(resourceFile);

			return resourceFile;
		}
	}
}
