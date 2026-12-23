// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.Diagnostics.CodeAnalysis;
using EpicGames.Core;
using UnrealBuildBase;

namespace UnrealBuildTool
{
	/// <summary>
	/// Named cpp root folders
	/// </summary>
	public enum CppRootPathFolder
	{
		/// <summary>
		/// Target's generated code folder in the project. Can be inside ProjectIntermediate, Project or Root, and its virtual name starts with that of Project, so this must come before them
		/// </summary>
		ProjectGenerated,

		/// <summary>
		/// Target's generated code folder for external plugins in the project. Can be inside ProjectExternalIntermediate, Project or Root, and its virtual name starts with that of Project, so this must come before them
		/// </summary>
		ProjectExternalGenerated,

		/// <summary>
		/// Target's intermediate folder for every configuration in the project. Inside Project or Root, and its virtual name starts with that of Project, so this must come before them
		/// </summary>
		ProjectIntermediate,

		/// <summary>
		/// Target's intermediate folder for every configuration of external plugins in the project. Inside Project or Root, and its virtual name starts with that of Project, so this must come before them
		/// </summary>
		ProjectExternalIntermediate,

		/// <summary>
		/// Project folder. Can be both inside and outside Root so this must come before Root
		/// </summary>
		Project,

		/// <summary>
		/// Generated code folder of the target's app in the engine. Can be inside EngineIntermediateNoArch or Root so this must come before them
		/// </summary>
		EngineGenerated,

		/// <summary>
		/// Intermediate folder without the architecture of the target's app in the engine. UBA matches virtual paths by prefix, so this must come before EngineIntermediate
		/// </summary>
		EngineIntermediateNoArch,

		/// <summary>
		/// Intermediate folder for every configuration of the target's app in the engine. Inside Root so this must come before it
		/// </summary>
		EngineIntermediate,

		/// <summary>
		/// Compiler folder
		/// </summary>
		Compiler,

		/// <summary>
		/// Toolchain folder (if needed)
		/// </summary>
		Toolchain,

		/// <summary>
		/// WindowsSDK folder (if needed)
		/// </summary>
		WinSDK,

		/// <summary>
		/// Additional platform SDK folder (if needed)
		/// </summary>
		PlatformSDK,

		/// <summary>
		/// UE Root folder. Every other folder can be inside it, so this must come last
		/// </summary>
		Root,

		/// <summary>
		/// Number of entries in enum
		/// </summary>
		Count,
	}

	/// <summary>
	/// Encapsulates the roots used for cache and vfs
	/// </summary>
	class CppRootPaths : IEnumerable<(uint id, DirectoryReference vfs, DirectoryReference local)>
	{
		private static readonly DirectoryReference s_vfsRootPath = new(OperatingSystem.IsWindows() ? "Z:/UEVFS" : "/UEVFS");

		/// <summary>
		/// Id of the extra root for the writable engine folder, when it is not the engine folder
		/// </summary>
		public const string WritableEngineRootId = "WritableEngine";

		/// <summary>
		/// The virtual path of the UE root folder
		/// </summary>
		public static DirectoryReference VfsRootDirectory { get; } = AsVfsPath(nameof(CppRootPathFolder.Root));

		/// <summary>
		/// Default constructor
		/// </summary>
		public CppRootPaths()
		{
			Lookup = [];
			Extras = [];
			FolderNames = [];
		}

		/// <summary>
		/// Archive reader constructor
		/// </summary>
		public CppRootPaths(BinaryArchiveReader reader)
		{
			{
				int count = reader.ReadInt();
				FolderNames = [];
				for (int idx = 0; idx < count; idx++)
				{
					CppRootPathFolder folder = (CppRootPathFolder)reader.ReadInt();
					string name = reader.ReadString()!;
					FolderNames[folder] = name;
				}
			}
			{
				int count = reader.ReadInt();
				Lookup = [];
				for (int idx = 0; idx < count; idx++)
				{
					CppRootPathFolder folder = (CppRootPathFolder)reader.ReadInt();
					DirectoryReference local = reader.ReadCompactDirectoryReference();
					Lookup.Add((folder, (AsVfsPath(folder), local)));
				}
				Lookup.Sort(static (a, b) => a.root.CompareTo(b.root));
			}
			{
				int count = reader.ReadInt();
				Extras = [];
				for (int idx = 0; idx < count; idx++)
				{
					string id = reader.ReadString()!;
					DirectoryReference vfs = DirectoryReference.Combine(s_vfsRootPath, id);
					DirectoryReference local = reader.ReadCompactDirectoryReference();
					Extras.Add(id, (vfs, local));
				}
			}

			UseVfs = reader.ReadBool();
			TargetUsesVfs = reader.ReadBool();
		}

		/// <summary>
		/// Copy constructor
		/// </summary>
		public CppRootPaths(CppRootPaths other)
		{
			Lookup = [.. other.Lookup];
			Extras = new(other.Extras);
			FolderNames = new(other.FolderNames);
			UseVfs = other.UseVfs;
			TargetUsesVfs = other.TargetUsesVfs;
		}

		/// <summary>
		/// Write root paths to archive
		/// </summary>
		public void Write(BinaryArchiveWriter writer)
		{
			writer.WriteDictionary(FolderNames, key => writer.WriteInt((int)key), value => writer.WriteString(value));
			writer.WriteList(Lookup, item =>
			{
				writer.WriteInt((int)item.root);
				writer.WriteCompactDirectoryReference(item.Item2.local);
			});
			writer.WriteDictionary(Extras, key => writer.WriteString(key), value => writer.WriteCompactDirectoryReference(value.local));
			writer.WriteBool(UseVfs);
			writer.WriteBool(TargetUsesVfs);
		}

		/// <summary>
		/// Set path for named roots
		/// </summary>
		public DirectoryReference this[CppRootPathFolder key]
		{
			set
			{
				if (key == CppRootPathFolder.Project)
				{
					string projectName = value.GetDirectoryName();
					// UBA matches virtual roots by prefix and the project roots come before the extra roots
					if (!projectName.StartsWith("Clang", StringComparison.Ordinal) // Lol, there is a project called clang.. which collides with the compiler clang causing two roots to have the same path
						&& !WritableEngineRootId.StartsWith(projectName, StringComparison.OrdinalIgnoreCase))
					{
						AddFolderName(CppRootPathFolder.Project, projectName);
						AddFolderName(CppRootPathFolder.ProjectGenerated, $"{projectName}Generated");
						AddFolderName(CppRootPathFolder.ProjectExternalGenerated, $"{projectName}ExternalGenerated");
						AddFolderName(CppRootPathFolder.ProjectIntermediate, $"{projectName}Intermediate");
						AddFolderName(CppRootPathFolder.ProjectExternalIntermediate, $"{projectName}ExternalIntermediate");
					}
				}
				for (int i = 0; i != Lookup.Count; ++i)
				{
					if (Lookup[i].root == key)
					{
						Lookup[i] = (key, (AsVfsPath(key), value));
						return;
					}
				}
				Lookup.Add((key, (AsVfsPath(key), value)));
				Lookup.Sort(static (a, b) => a.root.CompareTo(b.root));
			}
		}

		/// <summary>
		/// Enumerator for all roots
		/// </summary>
		public IEnumerator<(uint id, DirectoryReference vfs, DirectoryReference local)> GetEnumerator()
		{
			foreach ((CppRootPathFolder root, (DirectoryReference vfs, DirectoryReference local)) in Lookup)
			{
				yield return ((uint)root, vfs, local);
			}

			uint index = (uint)CppRootPathFolder.Count; // Max of CppRootPathFolder
			foreach (KeyValuePair<string, (DirectoryReference vfs, DirectoryReference local)> kv in Extras)
			{
				yield return (index++, kv.Value.vfs, kv.Value.local);
			}
			yield break;
		}

		/// <summary>
		/// Enumerator for all roots
		/// </summary>
		System.Collections.IEnumerator System.Collections.IEnumerable.GetEnumerator()
		{
			return Lookup.GetEnumerator();
		}

		/// <summary>
		/// Adds extra root path to the RootPaths table
		/// </summary>
		public void AddExtraPath((string id, string path)? extra)
		{
			if (extra == null)
			{
				return;
			}

			DirectoryReference? path = DirectoryReference.FromString(extra.Value.path);
			if (path == null)
			{
				return;
			}

			string id = extra.Value.id;

			if (Extras.TryGetValue(id, out (DirectoryReference vfs, DirectoryReference local) root))
			{
				if (root.local != path)
				{
					throw new Exception($"Extra root path with id {id} already set. Current: {root.local.FullName} New: {path.FullName}");
				}
			}
			else
			{
				DirectoryReference vfs = DirectoryReference.Combine(s_vfsRootPath, id);
				Extras[id] = (vfs, path);
			}
		}

		/// <summary>
		/// Merge in entries from another root paths object, discarding duplicates
		/// </summary>
		/// <param name="other">The paths to merge from</param>
		public void Merge(CppRootPaths other)
		{
			foreach ((CppRootPathFolder root, (DirectoryReference vfs, DirectoryReference local)) otherEntry in other.Lookup)
			{
				bool found = false;
				foreach ((CppRootPathFolder root, (DirectoryReference vfs, DirectoryReference local)) in Lookup)
				{
					found |= root == otherEntry.root;
				}
				if (!found)
				{
					Lookup.Add(otherEntry);
				}
			}
			Lookup.Sort(static (a, b) => a.root.CompareTo(b.root));

			foreach (KeyValuePair<string, (DirectoryReference vfs, DirectoryReference local)> extra in other.Extras.Where(x => !Extras.ContainsKey(x.Key)))
			{
				AddExtraPath((extra.Key, extra.Value.local.FullName));
			}
			foreach (KeyValuePair<CppRootPathFolder, string> name in other.FolderNames.Where(x => !FolderNames.ContainsKey(x.Key)))
			{
				AddFolderName(name.Key, name.Value);
			}
		}

		/// <summary>
		/// A drive root local keeps its trailing separator ("D:\") while a vfs path never has one, so drop it before swapping prefixes
		/// </summary>
		public static ReadOnlySpan<char> LocalPrefix(DirectoryReference local)
		{
			ReadOnlySpan<char> name = local.FullName;
			return OperatingSystem.IsWindows() && name.Length > 0 && name[^1] == '\\' ? name[..^1] : name;
		}

		/// <summary>
		/// Get a virtual filesystem overlay path if in use for a local path
		/// </summary>
		/// <param name="reference">The path to convert</param>
		/// <param name="vfsPath">Out param, the converted path</param>
		/// <returns>True if the local path can be mapped to a virtual path when enabled, false otherwise</returns>
		public bool GetVfsOverlayPath(FileSystemReference reference, [NotNullWhen(true)] out string? vfsPath)
		{
			vfsPath = null;
			if (!UseVfs)
			{
				return false;
			}

			bool InternalGet(DirectoryReference vfs, DirectoryReference local, [NotNullWhen(true)]out string? vfsPath)
			{
				if (reference.IsUnderDirectory(local))
				{
					Span<char> initial = stackalloc char[512];
					using StackStringBuilder sb = new(initial);
					sb.Append(vfs.FullName);
					sb.Append(reference.FullName.AsSpan(LocalPrefix(local).Length));
					if (OperatingSystem.IsWindows())
					{
						sb.Replace('\\', '/');
					}
					vfsPath = sb.ToString();
					return true;
				}
				vfsPath = null;
				return false;
			}

			foreach ((CppRootPathFolder root, (DirectoryReference vfs, DirectoryReference local)) in Lookup)
			{
				if (InternalGet(vfs, local, out vfsPath))
				{
					return true;
				}
			}

			foreach ((DirectoryReference vfs, DirectoryReference local) in Extras.Values)
			{
				if (InternalGet(vfs, local, out vfsPath))
				{
					return true;
				}
			}

			return false;
		}

		/// <summary>
		/// Always return a local file reference (convert from vfs if needed)
		/// </summary>
		public FileReference GetLocalPath(FileReference reference)
		{
			if (!UseVfs)
			{
				return reference;
			}

			foreach ((_, (DirectoryReference vfs, DirectoryReference local)) in Lookup)
			{
				if (reference.IsUnderDirectory(vfs))
				{
					return new(String.Concat(LocalPrefix(local), reference.FullName.AsSpan(vfs.FullName.Length)));
				}
			}

			foreach ((DirectoryReference vfs, DirectoryReference local) in Extras.Values)
			{
				if (reference.IsUnderDirectory(vfs))
				{
					return new(String.Concat(LocalPrefix(local), reference.FullName.AsSpan(vfs.FullName.Length)));
				}
			}

			return reference;
		}

		/// <summary>
		/// Populate from json objects
		/// </summary>
		public void Read(JsonObject jsonObject)
		{
			if (jsonObject.TryGetObjectArrayField("Names", out JsonObject[]? nameItems))
			{
				foreach (JsonObject item in nameItems)
				{
					if (item.TryGetEnumField("Root", out CppRootPathFolder folder) && item.TryGetStringField("Name", out string? folderName))
					{
						FolderNames.Add(folder, folderName);
					}
				}
			}

			if (jsonObject.TryGetObjectArrayField("Lookup", out JsonObject[]? lookupItems))
			{
				foreach (JsonObject item in lookupItems)
				{
					DirectoryReference local = new(item.GetStringField("Path"));
					if (item.TryGetEnumField("Root", out CppRootPathFolder folder))
					{
						Lookup.Add((folder, (AsVfsPath(folder), local)));
					}
				}
				Lookup.Sort(static (a, b) => a.root.CompareTo(b.root));
			}

			if (jsonObject.TryGetObjectArrayField("Extras", out JsonObject[]? extraItems))
			{
				foreach (JsonObject item in extraItems)
				{
					string id = item.GetStringField("Id");
					DirectoryReference local = new(item.GetStringField("Path"));
					Extras.Add(id, (AsVfsPath(id), local));
				}
			}

			if (jsonObject.TryGetBoolField("bUseVfs", out bool useVfs))
			{
				UseVfs = useVfs;
			}

			if (jsonObject.TryGetBoolField("bTargetUsesVfs", out bool targetUsesVfs))
			{
				TargetUsesVfs = targetUsesVfs;
			}
		}

		/// <summary>
		/// Writing json objects to json writer
		/// </summary>
		public void Write(JsonWriter writer)
		{
			if (Lookup.Count > 0)
			{
				writer.WriteArrayStart("Lookup");
				foreach ((CppRootPathFolder root, (_, DirectoryReference local)) in Lookup)
				{
					writer.WriteObjectStart();
					writer.WriteEnumValue("Root", root);
					writer.WriteValue("Path", local.FullName);
					writer.WriteObjectEnd();
				}
				writer.WriteArrayEnd();
			}

			if (Extras.Count != 0)
			{
				writer.WriteArrayStart("Extras");
				foreach (KeyValuePair<string, (DirectoryReference vfs, DirectoryReference local)> item in Extras)
				{
					writer.WriteObjectStart();
					writer.WriteValue("Id", item.Key);
					writer.WriteValue("Path", item.Value.local.FullName);
					writer.WriteObjectEnd();
				}
				writer.WriteArrayEnd();
			}

			if (FolderNames.Count != 0)
			{
				writer.WriteArrayStart("Names");
				foreach (KeyValuePair<CppRootPathFolder, string> item in FolderNames)
				{
					writer.WriteObjectStart();
					writer.WriteEnumValue("Root", item.Key);
					writer.WriteValue("Name", item.Value);
					writer.WriteObjectEnd();
				}
				writer.WriteArrayEnd();
			}

			writer.WriteValue("bUseVfs", UseVfs);
			writer.WriteValue("bTargetUsesVfs", TargetUsesVfs);
		}

		/// <summary>
		/// Add an optional folder name to use in VFS paths rather than the enum name
		/// </summary>
		/// <param name="folder">The folder enum to update</param>
		/// <param name="name">The new string name</param>
		public void AddFolderName(CppRootPathFolder folder, string name)
		{
			FolderNames[folder] = name;
		}

		private DirectoryReference AsVfsPath(CppRootPathFolder folder)
		{
			string? folderName;
			if (!FolderNames.TryGetValue(folder, out folderName))
			{
				folderName = folder.ToString();
			}
			return DirectoryReference.Combine(s_vfsRootPath, folderName);
		}
		private static DirectoryReference AsVfsPath(string id) => DirectoryReference.Combine(s_vfsRootPath, id);

		private Dictionary<CppRootPathFolder, string> FolderNames { get; }
		private List<(CppRootPathFolder root, (DirectoryReference vfs, DirectoryReference local))> Lookup { get; } // We want this to be a list for perf reasons
		private SortedDictionary<string, (DirectoryReference vfs, DirectoryReference local)> Extras { get; }

		/// <summary>
		/// Set to true to make sure all created paths are using virtual path
		/// </summary>
		public bool UseVfs { get; set; }

		/// <summary>
		/// Whether the target uses the VFS, even where an action turns off UseVfs
		/// </summary>
		public bool TargetUsesVfs { get; set; }
	}
}