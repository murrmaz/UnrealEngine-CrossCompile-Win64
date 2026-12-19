// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.Linq;
using EpicGames.Core;
using UnrealBuildBase;

namespace UnrealBuildTool
{
	/// <summary>
	/// The ISPC compiler for x64 Linux and Windows targets on an x64 Linux host. The one in ThirdParty/Intel/ISPC/bin/Linux is built without support for Windows
	/// targets. It is stored compressed, in a directory named after its version, and SetupWin64.sh unpacks it. BuildISPC.sh builds it.
	/// </summary>
	static class LinuxHostISPC
	{
		/// <summary>
		/// Directory which contains a directory for the version
		/// </summary>
		public static DirectoryReference BaseDir { get; } = DirectoryReference.Combine(Unreal.EngineDirectory, "Binaries", "Linux", "ISPC");

		/// <summary>
		/// The compressed compiler, or null if this host doesn't use it. A directory without one is left over from an earlier version.
		/// </summary>
		public static FileReference? Archive { get; } = BuildHostPlatform.Current.Platform == UnrealTargetPlatform.Linux && DirectoryReference.Exists(BaseDir)
			? DirectoryReference.EnumerateDirectories(BaseDir).Select(x => FileReference.Combine(x, "ispc.xz")).FirstOrDefault(FileReference.Exists)
			: null;

		/// <summary>
		/// The compiler, or null if it isn't unpacked
		/// </summary>
		public static FileReference? Compiler { get; } = Archive != null && FileReference.Exists(Archive.ChangeExtension(null)) ? Archive.ChangeExtension(null) : null;
	}
}
