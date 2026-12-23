// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using System.IO;
using System.Linq;
using EpicGames.Core;
using Microsoft.VisualStudio.TestTools.UnitTesting;
using UnrealBuildBase;

namespace UnrealBuildTool.Tests;

[TestClass]
public class CppRootPathsTests
{
	private static readonly string s_vfsRoot = OperatingSystem.IsWindows() ? "Z:/UEVFS" : "/UEVFS";

	private static readonly DirectoryReference s_projectDirectory = DirectoryReference.Combine(Unreal.RootDirectory, "TestGame");

	private static readonly DirectoryReference s_engineIntermediateRoot = DirectoryReference.Combine(Unreal.EngineDirectory, "Intermediate", "Build", "Linux", "x64", "UnrealGame");

	private static readonly DirectoryReference s_engineIntermediateRootNoArch = DirectoryReference.Combine(Unreal.EngineDirectory, "Intermediate", "Build", "Linux", "UnrealGame");

	private static readonly DirectoryReference s_engineGeneratedRoot = DirectoryReference.Combine(Unreal.EngineDirectory, "Intermediate", "Build", "Linux", "UnrealGame", "Inc");

	private static DirectoryReference GetIntermediateRoot(DirectoryReference projectDirectory, string targetFolderName) => DirectoryReference.Combine(projectDirectory, "Intermediate", "Build", "Linux", "x64", targetFolderName);

	private static DirectoryReference GetIntermediateRoot(string targetFolderName) => GetIntermediateRoot(s_projectDirectory, targetFolderName);

	private static DirectoryReference GetExternalIntermediateRoot(string targetFolderName) => DirectoryReference.Combine(s_projectDirectory, "Intermediate", "External", "Build", "Linux", "x64", targetFolderName);

	private static DirectoryReference GetGeneratedRoot(string targetName) => DirectoryReference.Combine(s_projectDirectory, "Intermediate", "Build", "Linux", targetName, "Inc");

	private static DirectoryReference GetExternalGeneratedRoot(string targetName) => DirectoryReference.Combine(s_projectDirectory, "Intermediate", "External", "Build", "Linux", targetName, "Inc");

	private static CppRootPaths MakeTargetRootPaths(string targetName, bool useVfs) => MakeTargetRootPaths(targetName, useVfs, "");

	private static CppRootPaths MakeTargetRootPaths(string targetName, bool useVfs, string intermediateEnvironmentSuffix)
	{
		CppRootPaths rootPaths = new() { UseVfs = useVfs };
		rootPaths[CppRootPathFolder.Root] = Unreal.RootDirectory;
		rootPaths[CppRootPathFolder.EngineGenerated] = s_engineGeneratedRoot;
		rootPaths[CppRootPathFolder.EngineIntermediateNoArch] = s_engineIntermediateRootNoArch;
		rootPaths[CppRootPathFolder.EngineIntermediate] = s_engineIntermediateRoot;
		rootPaths[CppRootPathFolder.Project] = s_projectDirectory;
		rootPaths[CppRootPathFolder.ProjectGenerated] = GetGeneratedRoot(targetName);
		rootPaths[CppRootPathFolder.ProjectExternalGenerated] = GetExternalGeneratedRoot(targetName);
		rootPaths[CppRootPathFolder.ProjectIntermediate] = GetIntermediateRoot(targetName + intermediateEnvironmentSuffix);
		rootPaths[CppRootPathFolder.ProjectExternalIntermediate] = GetExternalIntermediateRoot(targetName + intermediateEnvironmentSuffix);
		return rootPaths;
	}

	private static string? GetVfsPath(CppRootPaths rootPaths, FileReference file) => rootPaths.GetVfsOverlayPath(file, out string? vfsPath) ? vfsPath : null;

	[TestMethod]
	public void TestRenamedTargetUnityFileHasSameVirtualPath()
	{
		FileReference instrumentedFile = FileReference.Combine(GetIntermediateRoot("TestServerPGI"), "Shipping", "TestGame", "Module.TestGame.1.cpp");
		FileReference optimizedFile = FileReference.Combine(GetIntermediateRoot("TestServer"), "Shipping", "TestGame", "Module.TestGame.1.cpp");

		Assert.AreEqual($"{s_vfsRoot}/TestGameIntermediate/Shipping/TestGame/Module.TestGame.1.cpp", GetVfsPath(MakeTargetRootPaths("TestServerPGI", true), instrumentedFile));
		Assert.AreEqual($"{s_vfsRoot}/TestGameIntermediate/Shipping/TestGame/Module.TestGame.1.cpp", GetVfsPath(MakeTargetRootPaths("TestServer", true), optimizedFile));
	}

	[TestMethod]
	public void TestBinariesSubFolderModuleIsSpelledThroughProjectIntermediate()
	{
		FileReference file = FileReference.Combine(GetIntermediateRoot("TestServer"), "Shipping", "NotForLicensees", "TestModule", "Module.TestModule.cpp");
		Assert.AreEqual($"{s_vfsRoot}/TestGameIntermediate/Shipping/NotForLicensees/TestModule/Module.TestModule.cpp", GetVfsPath(MakeTargetRootPaths("TestServer", true), file));
	}

	[TestMethod]
	public void TestOtherConfigurationIsSpelledThroughProjectIntermediate()
	{
		FileReference file = FileReference.Combine(GetIntermediateRoot("TestServer"), "Development", "Engine", "SharedPCH.Engine.h");
		Assert.AreEqual($"{s_vfsRoot}/TestGameIntermediate/Development/Engine/SharedPCH.Engine.h", GetVfsPath(MakeTargetRootPaths("TestServer", true), file));
	}

	[TestMethod]
	public void TestRenamedTargetGeneratedFileHasSameVirtualPath()
	{
		FileReference instrumentedFile = FileReference.Combine(GetGeneratedRoot("TestServerPGI"), "TestGame", "UHT", "TestGame.gen.cpp");
		FileReference optimizedFile = FileReference.Combine(GetGeneratedRoot("TestServer"), "TestGame", "UHT", "TestGame.gen.cpp");

		Assert.AreEqual($"{s_vfsRoot}/TestGameGenerated/TestGame/UHT/TestGame.gen.cpp", GetVfsPath(MakeTargetRootPaths("TestServerPGI", true), instrumentedFile));
		Assert.AreEqual($"{s_vfsRoot}/TestGameGenerated/TestGame/UHT/TestGame.gen.cpp", GetVfsPath(MakeTargetRootPaths("TestServer", true), optimizedFile));
	}

	[TestMethod]
	public void TestGeneratedFileIsSpelledThroughProjectGeneratedInNonUnityEnvironment()
	{
		FileReference file = FileReference.Combine(GetGeneratedRoot("TestServer"), "TestGame", "UHT", "TestGame.gen.cpp");
		Assert.AreEqual($"{s_vfsRoot}/TestGameGenerated/TestGame/UHT/TestGame.gen.cpp", GetVfsPath(MakeTargetRootPaths("TestServer", true, "NU"), file));
	}

	[TestMethod]
	public void TestExternalPluginFilesAreSpelledThroughProjectExternalRoots()
	{
		CppRootPaths rootPaths = MakeTargetRootPaths("TestServer", true);
		Assert.AreEqual($"{s_vfsRoot}/TestGameExternalIntermediate/Shipping/ExtPluginRuntime/Module.ExtPluginRuntime.cpp", GetVfsPath(rootPaths, FileReference.Combine(GetExternalIntermediateRoot("TestServer"), "Shipping", "ExtPluginRuntime", "Module.ExtPluginRuntime.cpp")));
		Assert.AreEqual($"{s_vfsRoot}/TestGameExternalGenerated/ExtPluginRuntime/UHT/ExtObject.gen.cpp", GetVfsPath(rootPaths, FileReference.Combine(GetExternalGeneratedRoot("TestServer"), "ExtPluginRuntime", "UHT", "ExtObject.gen.cpp")));
	}

	[TestMethod]
	public void TestProjectRootsKeepDefaultNamesForClangProject()
	{
		DirectoryReference projectDirectory = DirectoryReference.Combine(Unreal.RootDirectory, "ClangGame");
		CppRootPaths rootPaths = new() { UseVfs = true };
		rootPaths[CppRootPathFolder.Project] = projectDirectory;
		rootPaths[CppRootPathFolder.ProjectIntermediate] = GetIntermediateRoot(projectDirectory, "ClangGame");
		Assert.AreEqual($"{s_vfsRoot}/ProjectIntermediate/Shipping/ClangGame/Module.ClangGame.1.cpp", GetVfsPath(rootPaths, FileReference.Combine(GetIntermediateRoot(projectDirectory, "ClangGame"), "Shipping", "ClangGame", "Module.ClangGame.1.cpp")));
	}

	/// <summary>
	/// Asserts that UBA, which takes the first root whose virtual path is a prefix of the path, maps a virtual path of the writable engine root back to the writable engine folder
	/// </summary>
	/// <param name="projectName">Name of the project folder</param>
	private static void AssertWritableEngineRootMatchesFirst(string projectName)
	{
		DirectoryReference projectDirectory = DirectoryReference.Combine(Unreal.RootDirectory, projectName);
		DirectoryReference writableEngineDirectory = DirectoryReference.Combine(Unreal.RootDirectory, "UserSettings", "UnrealEngine");
		CppRootPaths rootPaths = new() { UseVfs = true };
		rootPaths[CppRootPathFolder.Project] = projectDirectory;
		rootPaths[CppRootPathFolder.ProjectIntermediate] = GetIntermediateRoot(projectDirectory, projectName);
		rootPaths.AddExtraPath((CppRootPaths.WritableEngineRootId, writableEngineDirectory.FullName));

		FileReference vfsFile = new($"{s_vfsRoot}/{CppRootPaths.WritableEngineRootId}/Intermediate/intrin.h");
		Assert.AreEqual(writableEngineDirectory, rootPaths.First(x => vfsFile.FullName.StartsWith(x.vfs.FullName, StringComparison.OrdinalIgnoreCase)).local);
	}

	[TestMethod]
	public void TestWritableEngineRootMatchesFirstForWritableEngineProject() => AssertWritableEngineRootMatchesFirst(CppRootPaths.WritableEngineRootId);

	[TestMethod]
	public void TestWritableEngineRootMatchesFirstForWritableEnginePrefixProject() => AssertWritableEngineRootMatchesFirst(CppRootPaths.WritableEngineRootId[..8]);

	[TestMethod]
	public void TestEngineFilesAreSpelledThroughEngineRoots()
	{
		CppRootPaths rootPaths = MakeTargetRootPaths("TestServer", true);
		Assert.AreEqual($"{s_vfsRoot}/EngineIntermediate/Development/Core/SharedPCH.Core.Cpp23.h", GetVfsPath(rootPaths, FileReference.Combine(s_engineIntermediateRoot, "Development", "Core", "SharedPCH.Core.Cpp23.h")));
		Assert.AreEqual($"{s_vfsRoot}/EngineGenerated/CoreUObject/UHT/CoreUObject.init.gen.cpp", GetVfsPath(rootPaths, FileReference.Combine(s_engineGeneratedRoot, "CoreUObject", "UHT", "CoreUObject.init.gen.cpp")));
		Assert.AreEqual($"{s_vfsRoot}/EngineIntermediateNoArch/Development/Core/Core.precompiled.json", GetVfsPath(rootPaths, FileReference.Combine(s_engineIntermediateRootNoArch, "Development", "Core", "Core.precompiled.json")));
	}

	[TestMethod]
	public void TestEngineSourceIsSpelledThroughRoot()
	{
		FileReference file = FileReference.Combine(Unreal.EngineDirectory, "Source", "Runtime", "Core", "Private", "Misc", "Paths.cpp");
		Assert.AreEqual($"{s_vfsRoot}/Root/Engine/Source/Runtime/Core/Private/Misc/Paths.cpp", GetVfsPath(MakeTargetRootPaths("TestServer", true), file));
	}

	[TestMethod]
	public void TestProjectSourceIsSpelledThroughProject()
	{
		FileReference file = FileReference.Combine(s_projectDirectory, "Source", "TestGame", "TestGame.cpp");
		Assert.AreEqual($"{s_vfsRoot}/TestGame/Source/TestGame/TestGame.cpp", GetVfsPath(MakeTargetRootPaths("TestServer", true), file));
	}

	[TestMethod]
	public void TestVirtualPathMapsBackToTargetFolder()
	{
		FileReference vfsFile = new($"{s_vfsRoot}/TestGameIntermediate/Development/Slate/SharedPCH.Slate.Cpp23.cpp");
		Assert.AreEqual(FileReference.Combine(GetIntermediateRoot("TestServerPGI"), "Development", "Slate", "SharedPCH.Slate.Cpp23.cpp"), MakeTargetRootPaths("TestServerPGI", true).GetLocalPath(vfsFile));
		Assert.AreEqual(FileReference.Combine(GetIntermediateRoot("TestServer"), "Development", "Slate", "SharedPCH.Slate.Cpp23.cpp"), MakeTargetRootPaths("TestServer", true).GetLocalPath(vfsFile));
	}

	[TestMethod]
	public void TestRootsAreEnumeratedInMatchOrder()
	{
		// UBA matches local and virtual paths by prefix against the roots in enumeration order: the project names are prefixes of each other,
		// ProjectGenerated can be inside ProjectIntermediate when the platform has no architecture folder, and EngineGenerated is inside EngineIntermediateNoArch
		Assert.IsTrue(MakeTargetRootPaths("TestServer", true).Select(x => x.vfs.GetDirectoryName()).SequenceEqual(["TestGameGenerated", "TestGameExternalGenerated", "TestGameIntermediate", "TestGameExternalIntermediate", "TestGame", "EngineGenerated", "EngineIntermediateNoArch", "EngineIntermediate", "Root"]));
	}

	[TestMethod]
	public void TestJsonRoundTripKeepsRoots()
	{
		CppRootPaths rootPaths = MakeTargetRootPaths("TestServer", true);
		rootPaths.AddExtraPath((CppRootPaths.WritableEngineRootId, DirectoryReference.Combine(Unreal.RootDirectory, "UserSettings", "UnrealEngine").FullName));
		using StringWriter text = new();
		using (JsonWriter writer = new(text, leaveOpen: true))
		{
			writer.WriteObjectStart();
			rootPaths.Write(writer);
			writer.WriteObjectEnd();
		}

		CppRootPaths readRootPaths = new();
		readRootPaths.Read(JsonObject.Parse(text.ToString()));
		Assert.IsTrue(readRootPaths.SequenceEqual(rootPaths));
	}

	[TestMethod]
	public void TestIntermediatePathIsNotVirtualWithoutVfs()
	{
		FileReference file = FileReference.Combine(GetIntermediateRoot("TestServer"), "Shipping", "TestGame", "Module.TestGame.1.cpp");
		Assert.IsNull(GetVfsPath(MakeTargetRootPaths("TestServer", false), file));
	}
}
