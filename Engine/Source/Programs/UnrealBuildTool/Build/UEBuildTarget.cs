// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.Collections.Concurrent;
using System.ComponentModel;
using System.Diagnostics.CodeAnalysis;
using System.Globalization;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Runtime.Serialization;
using System.Text;
using System.Text.Json;
using System.Text.Json.Serialization;
using EpicGames.Core;
using EpicGames.Core.Pools;
using EpicGames.UHT.Serialization;
using EpicGames.UHT.Tables;
using EpicGames.UHT.Utils;
using Microsoft.Extensions.Logging;
using OpenTelemetry.Trace;
using UnrealBuildBase;
using UnrealBuildTool.DependencyGraphs;
using UnrealBuildTool.Manifests;

namespace UnrealBuildTool
{
	/// <summary>
	/// The platform we're building for
	/// </summary>
	[Serializable, TypeConverter(typeof(UnrealTargetPlatformTypeConverter))]
	[JsonConverter(typeof(UnrealTargetPlatformJsonConverter))]
	public partial struct UnrealTargetPlatform : ISerializable, IEquatable<UnrealTargetPlatform>
	{
		#region Private/boilerplate

		// internal concrete name of the group
		private int _id;

		// shared string instance registry - pass in a delegate to create a new one with a name that wasn't made yet
		private static UniqueStringRegistry? s_stringRegistry;

		// #jira UE-88908 if parts of a partial struct have each static member variables, their initialization order does not appear guaranteed
		// here this means initializing "s_stringRegistry" directly to "new UniqueStringRegistry()" may not be executed before FindOrAddByName() has been called as part of initializing a static member variable of another part of the partial struct
		private static UniqueStringRegistry GetUniqueStringRegistry()
		{
			s_stringRegistry ??= new UniqueStringRegistry();
			return s_stringRegistry;
		}

		private UnrealTargetPlatform(string name)
		{
			_id = GetUniqueStringRegistry().FindOrAddByName(name);
		}

		private UnrealTargetPlatform(int inId)
		{
			_id = inId;
		}

		/// <summary>
		/// 
		/// </summary>
		/// <param name="info"></param>
		/// <param name="context"></param>
		public void GetObjectData(SerializationInfo info, StreamingContext context)
		{
			info.AddValue("Name", ToString());
		}

		/// <summary>
		/// 
		/// </summary>
		/// <param name="info"></param>
		/// <param name="context"></param>
		public UnrealTargetPlatform(SerializationInfo info, StreamingContext context)
		{
			_id = GetUniqueStringRegistry().FindOrAddByName((string)info.GetValue("Name", typeof(string))!);
		}

		/// <summary>
		/// Return the single instance of the Group with this name
		/// </summary>
		/// <param name="name"></param>
		/// <returns></returns>
		private static UnrealTargetPlatform FindOrAddByName(string name)
		{
			return new UnrealTargetPlatform(GetUniqueStringRegistry().FindOrAddByName(name));
		}

		/// <summary>
		/// Return the single instance of the Group with this name
		/// </summary>
		/// <param name="alias"></param>
		/// /// <param name="original"></param>
		/// <returns></returns>
#pragma warning disable IDE0051 // "unused private member" - used by platform-specific partial struct extensions
		private static UnrealTargetPlatform AddAliasByName(string alias, UnrealTargetPlatform original)
		{
			GetUniqueStringRegistry().FindOrAddAlias(alias, original.ToString());
			return original;
		}
#pragma warning restore IDE0051

		/// <summary>
		///
		/// </summary>
		/// <param name="a"></param>
		/// <param name="b"></param>
		/// <returns></returns>
		public static bool operator ==(UnrealTargetPlatform a, UnrealTargetPlatform b)
		{
			return a._id == b._id;
		}
		/// <summary>
		/// 
		/// </summary>
		/// <param name="a"></param>
		/// <param name="b"></param>
		/// <returns></returns>
		public static bool operator !=(UnrealTargetPlatform a, UnrealTargetPlatform b)
		{
			return a._id != b._id;
		}
		/// <summary>
		/// 
		/// </summary>
		/// <param name="obj"></param>
		/// <returns></returns>
		public override bool Equals(object? obj)
		{
			if (obj is null)
			{
				return false;
			}

			return _id == ((UnrealTargetPlatform)obj)._id;
		}

		/// <inheritdoc/>
		public readonly bool Equals(UnrealTargetPlatform other) => this == other;

		/// <summary>
		/// 
		/// </summary>
		/// <returns></returns>
		public override int GetHashCode()
		{
			return _id;
		}

		#endregion

		/// <summary>
		/// Return the string representation
		/// </summary>
		/// <returns></returns>
		public override string ToString()
		{
			return GetUniqueStringRegistry().GetStringForId(_id);
		}

		/// <summary>
		/// 
		/// </summary>
		/// <param name="name"></param>
		/// <param name="platform"></param>
		/// <returns></returns>
		public static bool TryParse(string name, out UnrealTargetPlatform platform)
		{
			if (GetUniqueStringRegistry().HasString(name))
			{
				platform._id = GetUniqueStringRegistry().FindOrAddByName(name);
				return true;
			}

			if (GetUniqueStringRegistry().HasAlias(name))
			{
				platform._id = GetUniqueStringRegistry().FindExistingAlias(name);
				return true;
			}

			platform._id = -1;
			return false;
		}

		/// <summary>
		/// 
		/// </summary>
		/// <param name="name"></param>
		/// <returns></returns>
		public static UnrealTargetPlatform Parse(string name)
		{
			if (GetUniqueStringRegistry().HasString(name))
			{
				return new UnrealTargetPlatform(name);
			}

			if (GetUniqueStringRegistry().HasAlias(name))
			{
				int id = GetUniqueStringRegistry().FindExistingAlias(name);
				return new UnrealTargetPlatform(id);
			}

			throw new BuildException(String.Format("The platform name {0} is not a valid platform name. Valid names are ({1})", name,
				String.Join(",", GetUniqueStringRegistry().GetStringNames())));
		}

		/// <summary>
		/// 
		/// </summary>
		/// <returns></returns>
		public static UnrealTargetPlatform[] GetValidPlatforms()
		{
			return Array.ConvertAll(GetUniqueStringRegistry().GetStringIds(), x => new UnrealTargetPlatform(x));
		}

		/// <summary>
		/// 
		/// </summary>
		/// <returns></returns>
		public static string[] GetValidPlatformNames()
		{
			return GetUniqueStringRegistry().GetStringNames();
		}

		/// <summary>
		/// 
		/// </summary>
		/// <param name="name"></param>
		/// <returns></returns>
		public static bool IsValidName(string name)
		{
			return GetUniqueStringRegistry().HasString(name);
		}

		/// <summary>
		/// Helper that just calls UEBuildPlatform.IsPlatformInGroup
		/// </summary>
		/// <param name="group"></param>
		/// <returns></returns>
		public bool IsInGroup(UnrealPlatformGroup group)
		{
			return UEBuildPlatform.IsPlatformInGroup(this, group);
		}

		/// <summary>
		/// Helper that just calls UEBuildPlatform.IsPlatformInGroup
		/// </summary>
		/// <param name="group"></param>
		/// <returns></returns>
		public bool IsInGroup(string group)
		{
			return UnrealPlatformGroup.TryParse(group, out UnrealPlatformGroup actualGroup) && UEBuildPlatform.IsPlatformInGroup(this, actualGroup);
		}

		/// <summary>
		/// 64-bit Windows
		/// </summary>
		public static UnrealTargetPlatform Win64 { get; } = FindOrAddByName("Win64");

		/// <summary>
		/// Mac
		/// </summary>
		public static UnrealTargetPlatform Mac { get; } = FindOrAddByName("Mac");

		/// <summary>
		/// iOS
		/// </summary>
		public static UnrealTargetPlatform IOS { get; } = FindOrAddByName("IOS");

		/// <summary>
		/// Android
		/// </summary>
		public static UnrealTargetPlatform Android { get; } = FindOrAddByName("Android");

		/// <summary>
		/// Linux
		/// </summary>
		public static UnrealTargetPlatform Linux { get; } = FindOrAddByName("Linux");

		/// <summary>
		/// LinuxArm64
		/// </summary>
		public static UnrealTargetPlatform LinuxArm64 { get; } = FindOrAddByName("LinuxArm64");

		/// <summary>
		/// TVOS
		/// </summary>
		public static UnrealTargetPlatform TVOS { get; } = FindOrAddByName("TVOS");

		/// <summary>
		/// VisionOS
		/// </summary>
		public static UnrealTargetPlatform VisionOS { get; } = FindOrAddByName("VisionOS");
	}

	internal class UnrealTargetPlatformTypeConverter : TypeConverter
	{
		public override bool CanConvertFrom(ITypeDescriptorContext? context, Type sourceType)
		{
			if (sourceType == typeof(string))
			{
				return true;
			}

			return base.CanConvertFrom(context, sourceType);
		}

		public override bool CanConvertTo(ITypeDescriptorContext? context, Type? destinationType)
		{
			if (destinationType == typeof(string))
			{
				return true;
			}

			return base.CanConvertTo(context, destinationType);
		}

		public override object? ConvertFrom(ITypeDescriptorContext? context, CultureInfo? culture, object value)
		{
			if (value.GetType() == typeof(string))
			{
				return UnrealTargetPlatform.Parse((string)value);
			}
			return base.ConvertFrom(context, culture, value);
		}

		public override object? ConvertTo(ITypeDescriptorContext? context, CultureInfo? culture, object? value, Type destinationType)
		{
			if (destinationType == typeof(string) && value != null)
			{
				UnrealTargetPlatform platform = (UnrealTargetPlatform)value;
				return platform.ToString();
			}
			return base.ConvertTo(context, culture, value, destinationType);
		}
	}

	internal class UnrealTargetPlatformJsonConverter : JsonConverter<UnrealTargetPlatform>
	{
		public override UnrealTargetPlatform Read(ref Utf8JsonReader reader, Type typeToConvert, JsonSerializerOptions options)
		{
			if (reader.TokenType != JsonTokenType.String)
			{
				throw new JsonException("UnrealTargetPlatform values must be represented as JSON strings");
			}
			return UnrealTargetPlatform.Parse(reader.GetString()!);
		}

		public override UnrealTargetPlatform ReadAsPropertyName(ref Utf8JsonReader reader, Type typeToConvert, JsonSerializerOptions options)
		{
			if (reader.TokenType != JsonTokenType.PropertyName)
			{
				throw new JsonException("UnrealTargetPlatform keys must be represented as JSON strings");
			}
			return UnrealTargetPlatform.Parse(reader.GetString()!);
		}

		public override void Write(Utf8JsonWriter writer, UnrealTargetPlatform value, JsonSerializerOptions options)
		{
			writer.WriteStringValue(value.ToString());
		}

		public override void WriteAsPropertyName(Utf8JsonWriter writer, UnrealTargetPlatform value, JsonSerializerOptions options)
		{
			writer.WritePropertyName(value.ToString());
		}
	}

	/// <summary>
	/// Extension methods used for serializing UnrealTargetPlatform instances
	/// </summary>
	static class UnrealTargetPlatformExtensionMethods
	{
		/// <summary>
		/// Read an UnrealTargetPlatform instance from a binary archive
		/// </summary>
		/// <param name="reader">Archive to read from</param>
		/// <returns>New UnrealTargetPlatform instance</returns>
		public static UnrealTargetPlatform ReadUnrealTargetPlatform(this BinaryArchiveReader reader)
		{
			return UnrealTargetPlatform.Parse(reader.ReadString()!);
		}

		/// <summary>
		/// Write an UnrealTargetPlatform instance to a binary archive
		/// </summary>
		/// <param name="writer">The archive to write to</param>
		/// <param name="platform">The platform to write</param>
		public static void WriteUnrealTargetPlatform(this BinaryArchiveWriter writer, UnrealTargetPlatform platform)
		{
			writer.WriteString(platform.ToString());
		}
	}

	/// <summary>
	/// Platform groups
	/// </summary>
	public partial struct UnrealPlatformGroup : IEquatable<UnrealPlatformGroup>
	{
		#region Private/boilerplate
		// internal concrete name of the group
		private int _id;

		// shared string instance registry - pass in a delegate to create a new one with a name that wasn't made yet
		private static UniqueStringRegistry? s_stringRegistry;

		// #jira UE-88908 (see above)
		private static UniqueStringRegistry GetUniqueStringRegistry()
		{
			s_stringRegistry ??= new UniqueStringRegistry();
			return s_stringRegistry;
		}

		private UnrealPlatformGroup(int inId)
		{
			_id = inId;
		}

		/// <summary>
		/// 
		/// </summary>
		/// <param name="info"></param>
		/// <param name="context"></param>
		public void GetObjectData(SerializationInfo info, StreamingContext context)
		{
			info.AddValue("Name", ToString());
		}

		/// <summary>
		/// 
		/// </summary>
		/// <param name="info"></param>
		/// <param name="context"></param>
		public UnrealPlatformGroup(SerializationInfo info, StreamingContext context)
		{
			_id = GetUniqueStringRegistry().FindOrAddByName((string)info.GetValue("Name", typeof(string))!);
		}

		/// <summary>
		/// Return the single instance of the Group with this name
		/// </summary>
		/// <param name="name"></param>
		/// <returns></returns>
		private static UnrealPlatformGroup FindOrAddByName(string name)
		{
			return new UnrealPlatformGroup(GetUniqueStringRegistry().FindOrAddByName(name));
		}

		/// <summary>
		/// 
		/// </summary>
		/// <param name="a"></param>
		/// <param name="b"></param>
		/// <returns></returns>
		public static bool operator ==(UnrealPlatformGroup a, UnrealPlatformGroup b)
		{
			return a._id == b._id;
		}
		/// <summary>
		/// 
		/// </summary>
		/// <param name="a"></param>
		/// <param name="b"></param>
		/// <returns></returns>
		public static bool operator !=(UnrealPlatformGroup a, UnrealPlatformGroup b)
		{
			return a._id != b._id;
		}
		/// <summary>
		/// 
		/// </summary>
		/// <param name="obj"></param>
		/// <returns></returns>
		public override bool Equals(object? obj)
		{
			if (obj is null)
			{
				return false;
			}

			return _id == ((UnrealPlatformGroup)obj)._id;
		}

		/// <inheritdoc/>
		public readonly bool Equals(UnrealPlatformGroup other) => this == other;

		/// <summary>
		/// 
		/// </summary>
		/// <returns></returns>
		public override int GetHashCode()
		{
			return _id;
		}

		#endregion

		/// <summary>
		/// Return the string representation
		/// </summary>
		/// <returns></returns>
		public override string ToString()
		{
			return GetUniqueStringRegistry().GetStringForId(_id);
		}

		/// <summary>
		/// 
		/// </summary>
		/// <param name="name"></param>
		/// <param name="group"></param>
		/// <returns></returns>
		public static bool TryParse(string name, out UnrealPlatformGroup group)
		{
			if (GetUniqueStringRegistry().HasString(name))
			{
				group._id = GetUniqueStringRegistry().FindOrAddByName(name);
				return true;
			}

			group._id = -1;
			return false;
		}

		/// <summary>
		/// 
		/// </summary>
		/// <returns></returns>
		public static UnrealPlatformGroup[] GetValidGroups()
		{
			return Array.ConvertAll(GetUniqueStringRegistry().GetStringIds(), x => new UnrealPlatformGroup(x));
		}

		/// <summary>
		/// 
		/// </summary>
		/// <returns></returns>
		public static string[] GetValidGroupNames()
		{
			return GetUniqueStringRegistry().GetStringNames();
		}

		/// <summary>
		/// 
		/// </summary>
		/// <param name="name"></param>
		/// <returns></returns>
		public static bool IsValidName(string name)
		{
			return GetUniqueStringRegistry().HasString(name);
		}

		/// <summary>
		/// this group is just to lump Win32 and Win64 into Windows directories, removing the special Windows logic in MakeListOfUnsupportedPlatforms
		/// </summary>
		public static UnrealPlatformGroup Windows { get; } = FindOrAddByName("Windows");

		/// <summary>
		/// Microsoft platforms
		/// </summary>
		public static UnrealPlatformGroup Microsoft { get; } = FindOrAddByName("Microsoft");

		/// <summary>
		/// Apple platforms
		/// </summary>
		public static UnrealPlatformGroup Apple { get; } = FindOrAddByName("Apple");

		/// <summary>
		/// making IOS a group allows TVOS to compile IOS code
		/// </summary>
		public static UnrealPlatformGroup IOS { get; } = FindOrAddByName("IOS");

		/// <summary>
		/// Unix platforms
		/// </summary>
		public static UnrealPlatformGroup Unix { get; } = FindOrAddByName("Unix");

		/// <summary>
		/// Linux platforms
		/// </summary>
		public static UnrealPlatformGroup Linux { get; } = FindOrAddByName("Linux");

		/// <summary>
		/// Android platforms
		/// </summary>
		public static UnrealPlatformGroup Android { get; } = FindOrAddByName("Android");

		/// <summary>
		/// Desktop group - used by UnrealPlatformClass.Desktop
		/// </summary>
		public static UnrealPlatformGroup Desktop { get; } = FindOrAddByName("Desktop");

		/// <summary>
		/// SDLPlatform is for platforms that use SDL for windows, cursors, etc
		/// </summary>
		public static UnrealPlatformGroup SDLPlatform { get; } = FindOrAddByName("SDLPlatform");

		/// <summary>
		/// 30Hz is for platforms that typically run at 30Hz (Android, Switch) vs. the baseline 60Hz 
		/// </summary>
		public static UnrealPlatformGroup ThirtyHz { get; } = FindOrAddByName("30Hz");

		/// <summary>
		/// POSIX-compliant platforms
		/// </summary>
		public static UnrealPlatformGroup PosixOS { get; } = FindOrAddByName("PosixOS");

		/// <summary>
		/// Platforms whose DataDrivenPlatformInfo sets bIsConfidential=true
		/// </summary>
		public static UnrealPlatformGroup Confidential { get; } = FindOrAddByName("Confidential");

		/// <summary>
		/// Platforms that are not confidential
		/// </summary>
		public static UnrealPlatformGroup NonConfidential { get; } = FindOrAddByName("NonConfidential");
	}

	/// <summary>
	/// The architecture we're building for
	/// </summary>
	[Serializable, TypeConverter(typeof(UnrealArchPlatformTypeConverter))]
	[JsonConverter(typeof(UnrealArchPlatformJsonConverter))]
	public partial struct UnrealArch : ISerializable, IEquatable<UnrealArch>
	{
		#region Private/boilerplate

		// internal concrete name of the group
		private int _id;

		// shared string instance registry - pass in a delegate to create a new one with a name that wasn't made yet
		private static UniqueStringRegistry? s_stringRegistry;

		// tracks if non-default architectures are an x64 arch
		private static readonly Dictionary<int, bool> s_isX64Map = [];

		// #jira UE-88908 if parts of a partial struct have each static member variables, their initialization order does not appear guaranteed
		// here this means initializing "s_stringRegistry" directly to "new UniqueStringRegistry()" may not be executed before FindOrAddByName() has been called as part of initializing a static member variable of another part of the partial struct
		private static UniqueStringRegistry GetUniqueStringRegistry()
		{
			s_stringRegistry ??= new UniqueStringRegistry();
			return s_stringRegistry;
		}

		private UnrealArch(string name)
		{
			_id = GetUniqueStringRegistry().FindOrAddByName(name);
		}

		private UnrealArch(int inId)
		{
			_id = inId;
		}

		/// <summary>
		/// 
		/// </summary>
		/// <param name="info"></param>
		/// <param name="context"></param>
		public void GetObjectData(SerializationInfo info, StreamingContext context)
		{
			info.AddValue("Name", ToString());
		}

		/// <summary>
		/// 
		/// </summary>
		/// <param name="info"></param>
		/// <param name="context"></param>
		public UnrealArch(SerializationInfo info, StreamingContext context)
		{
			_id = GetUniqueStringRegistry().FindOrAddByName((string)info.GetValue("Name", typeof(string))!);
		}

		/// <summary>
		/// Return the single instance of the Group with this name
		/// </summary>
		/// <param name="name"></param>
		/// <param name="isX64">True if X64, false if not, or null if it's Default and will ask the platform later</param>
		/// <returns></returns>
		private static UnrealArch FindOrAddByName(string name, bool? isX64)
		{
			int id = GetUniqueStringRegistry().FindOrAddByName(name);
			if (isX64 != null)
			{
				s_isX64Map[id] = isX64.Value;
			}
			return new UnrealArch(id);
		}

		/// <summary>
		/// 
		/// </summary>
		/// <param name="a"></param>
		/// <param name="b"></param>
		/// <returns></returns>
		public static bool operator ==(UnrealArch a, UnrealArch b)
		{
			return a._id == b._id;
		}
		/// <summary>
		/// 
		/// </summary>
		/// <param name="a"></param>
		/// <param name="b"></param>
		/// <returns></returns>
		public static bool operator !=(UnrealArch a, UnrealArch b)
		{
			return a._id != b._id;
		}
		/// <summary>
		/// 
		/// </summary>
		/// <param name="obj"></param>
		/// <returns></returns>
		public override bool Equals(object? obj)
		{
			if (obj is null)
			{
				return false;
			}

			return _id == ((UnrealArch)obj)._id;
		}

		/// <inheritdoc/>
		public readonly bool Equals(UnrealArch other) => this == other;

		/// <summary>
		/// 
		/// </summary>
		/// <returns></returns>
		public override int GetHashCode()
		{
			return _id;
		}

		#endregion

		/// <summary>
		/// Returns true if the architecure is X64 based
		/// </summary>
#pragma warning disable IDE1006, SA1305 // Build.cs and Target.cs files read this through Target.Architecture, so its name can't change
		public bool bIsX64 => s_isX64Map[_id];
#pragma warning restore IDE1006, SA1305

		//public static string operator +(string A, UnrealArch B)
		//{
		//	throw new BuildException("string + UnrealArch is not allowed");
		//}

		//static void Test(UnrealArch A)
		//{
		//	string Foo = "A" + A;
		//}

		/// <summary>
		/// Return the string representation
		/// </summary>
		/// <returns></returns>
		public override string ToString()
		{
			return GetUniqueStringRegistry().GetStringForId(_id);
		}

		private static string FixName(string name)
		{
			// allow for some alternate names
			switch (name.ToUpperInvariant())
			{
				case "A8":
				case "A":
				case "-ARM64":
					name = "arm64";
					break;

				case "X86_64":
				case "X6":
				case "X":
				case "-X64":
				case "INTEL":
					name = "x64";
					break;
			}

			return name;
		}

		/// <summary>
		/// 
		/// </summary>
		/// <param name="name"></param>
		/// <param name="arch"></param>
		/// <returns></returns>
		public static bool TryParse(string name, out UnrealArch arch)
		{
			// handle the Host string
			if (name.Equals("Host", StringComparison.OrdinalIgnoreCase))
			{
				arch._id = UnrealArch.Host.Value._id;
				return true;
			}

			name = FixName(name);

			if (GetUniqueStringRegistry().HasString(name))
			{
				arch._id = GetUniqueStringRegistry().FindOrAddByName(name);
				return true;
			}

			if (GetUniqueStringRegistry().HasAlias(name))
			{
				arch._id = GetUniqueStringRegistry().FindExistingAlias(name);
				return true;
			}

			arch._id = -1;
			return false;
		}

		/// <summary>
		/// 
		/// </summary>
		/// <param name="name"></param>
		/// <returns></returns>
		public static UnrealArch Parse(string name)
		{
			// handle the Host string
			if (name.Equals("Host", StringComparison.OrdinalIgnoreCase))
			{
				return UnrealArch.Host.Value;
			}

			name = FixName(name);

			if (GetUniqueStringRegistry().HasString(name))
			{
				return new UnrealArch(name);
			}

			if (GetUniqueStringRegistry().HasAlias(name))
			{
				int id = GetUniqueStringRegistry().FindExistingAlias(name);
				return new UnrealArch(id);
			}

			throw new BuildException(String.Format("The Architecture name {0} is not a valid Architecture name. Valid names are ({1})", name,
				String.Join(",", GetUniqueStringRegistry().GetStringNames())));
		}

		/// <summary>
		/// 
		/// </summary>
		/// <returns></returns>
		public static UnrealArch[] GetValidPlatforms()
		{
			return Array.ConvertAll(GetUniqueStringRegistry().GetStringIds(), x => new UnrealArch(x));
		}

		/// <summary>
		/// 
		/// </summary>
		/// <returns></returns>
		public static string[] GetValidPlatformNames()
		{
			return GetUniqueStringRegistry().GetStringNames();
		}

		/// <summary>
		/// 
		/// </summary>
		/// <param name="name"></param>
		/// <returns></returns>
		public static bool IsValidName(string name)
		{
			return GetUniqueStringRegistry().HasString(name);
		}

		/// <summary>
		/// 64-bit x86/intel
		/// </summary>
		public static UnrealArch X64 { get; } = FindOrAddByName("x64", isX64: true);

		/// <summary>
		/// 64-bit arm
		/// </summary>
		public static UnrealArch Arm64 { get; } = FindOrAddByName("arm64", isX64: false);

		/// <summary>
		/// Used in place when needing to handle deprecated architectures that a licensee may still have. Do not use in normal logic
		/// </summary>
		public static UnrealArch Deprecated { get; } = FindOrAddByName("deprecated", isX64: false);

		/// <summary>
		/// Maps to the currently running architecture on the host platform (lazy because this needs other classes to be intialized)
		/// </summary>
		public static Lazy<UnrealArch> Host { get; } = new(() => UnrealArchitectureConfig.ForPlatform(BuildHostPlatform.Current.Platform).GetHostArchitecture());
	}

	internal class UnrealArchPlatformTypeConverter : TypeConverter
	{
		public override bool CanConvertFrom(ITypeDescriptorContext? context, Type sourceType)
		{
			if (sourceType == typeof(string))
			{
				return true;
			}

			return base.CanConvertFrom(context, sourceType);
		}

		public override bool CanConvertTo(ITypeDescriptorContext? context, Type? destinationType)
		{
			if (destinationType == typeof(string))
			{
				return true;
			}

			return base.CanConvertTo(context, destinationType);
		}

		public override object? ConvertFrom(ITypeDescriptorContext? context, CultureInfo? culture, object value)
		{
			if (value.GetType() == typeof(string))
			{
				return UnrealArch.Parse((string)value);
			}
			return base.ConvertFrom(context, culture, value);
		}

		public override object? ConvertTo(ITypeDescriptorContext? context, CultureInfo? culture, object? value, Type destinationType)
		{
			if (destinationType == typeof(string) && value != null)
			{
				UnrealArch platform = (UnrealArch)value;
				return platform.ToString();
			}
			return base.ConvertTo(context, culture, value, destinationType);
		}
	}

	internal class UnrealArchPlatformJsonConverter : JsonConverter<UnrealArch>
	{
		public override UnrealArch Read(ref Utf8JsonReader reader, Type typeToConvert, JsonSerializerOptions options)
		{
			if (reader.TokenType != JsonTokenType.String)
			{
				throw new JsonException("UnrealArch values must be represented as JSON strings");
			}
			return UnrealArch.Parse(reader.GetString()!);
		}

		public override UnrealArch ReadAsPropertyName(ref Utf8JsonReader reader, Type typeToConvert, JsonSerializerOptions options)
		{
			if (reader.TokenType != JsonTokenType.PropertyName)
			{
				throw new JsonException("UnrealArch values must be represented as JSON strings");
			}
			return UnrealArch.Parse(reader.GetString()!);
		}

		public override void Write(Utf8JsonWriter writer, UnrealArch value, JsonSerializerOptions options)
		{
			writer.WriteStringValue(value.ToString());
		}

		public override void WriteAsPropertyName(Utf8JsonWriter writer, [DisallowNull] UnrealArch value, JsonSerializerOptions options)
		{
			writer.WritePropertyName(value.ToString());
		}
	}

	/// <summary>
	/// A collection of one or more architecetures
	/// </summary>
	[Serializable]
	public class UnrealArchitectures
	{
		/// <summary>
		/// Construct a UnrealArchitectures object from a list of Architectures
		/// </summary>
		/// <param name="architectures"></param>
		public UnrealArchitectures(IEnumerable<UnrealArch> architectures)
		{
			Architectures = [.. architectures.Distinct()];
		}

		/// <summary>
		/// Construct a UnrealArchitectures object from a list of string Architectures
		/// </summary>
		/// <param name="architectures"></param>
		/// <param name="validationPlatform"></param>
		public UnrealArchitectures(IEnumerable<string> architectures, UnrealTargetPlatform? validationPlatform = null)
		{
			// validate before conversion (make sure all given architectures can be converted to an UnrealArch that is supported by the platform)
			if (validationPlatform != null)
			{
				UnrealArchitectureConfig archConfig = UnrealArchitectureConfig.ForPlatform(validationPlatform.Value);
				foreach (string archString in architectures)
				{
					UnrealArch arch;
					if (!UnrealArch.TryParse(archString, out arch) || !archConfig.AllSupportedArchitectures.Contains(arch))
					{
						string validArches = String.Join("\n  ", archConfig.AllSupportedArchitectures.Architectures);
						throw new BuildException($"Platform {validationPlatform} does not support architecture {archString}. Valid options are:\n  {validArches}");
					}
				}
			}

			// now we know we can convert to final form
			Architectures = [.. architectures.Select(x => UnrealArch.Parse(x)).Distinct()];

			// standardize order so that passing in { X64, Arm64 } will always result in "arm64+x64" filenames, etc
			Architectures.SortBy(x => x.ToString());
		}

		/// <summary>
		/// Construct a UnrealArchitectures object from a single Architecture
		/// </summary>
		/// <param name="architecture"></param>
		public UnrealArchitectures(UnrealArch architecture)
			: this(new UnrealArch[] { architecture })
		{
		}

		/// <summary>
		/// Construct a UnrealArchitectures object from a single string Architecture
		/// </summary>
		/// <param name="architectureString"></param>
		/// <param name="validationPlatform"></param>
		public UnrealArchitectures(string architectureString, UnrealTargetPlatform? validationPlatform)
			: this(architectureString.Split('+', StringSplitOptions.TrimEntries | StringSplitOptions.RemoveEmptyEntries), validationPlatform)
		{
		}

		/// <summary>
		/// Construct a UnrealArchitectures object from another one
		/// </summary>
		/// <param name="other"></param>
		public UnrealArchitectures(UnrealArchitectures other)
			: this(other.Architectures)
		{
		}

		[JsonConstructor]
		private UnrealArchitectures(List<UnrealArch> architectures)
		{
			Architectures = [.. architectures.Distinct()];
		}

		/// <summary>
		/// Creates an UnrealArchitectures from a string (created via ToString() or similar)
		/// </summary>
		/// <param name="archString"></param>
		/// <param name="validationPlatform"></param>
		/// <returns></returns>
		public static UnrealArchitectures? FromString(string? archString, UnrealTargetPlatform? validationPlatform)
		{
			if (String.IsNullOrEmpty(archString))
			{
				return null;
			}

			// if this validation platform was passed in, but was too early for the build platform to be registered, we can return
			// null here. we don't want to catch all exceptions and return null, because if ValidationPlatform is good, but the 
			// architecture is invalid, we want to keep the exception 
			if (validationPlatform != null && !UEBuildPlatform.TryGetBuildPlatform(validationPlatform.Value, out _))
			{
				return null;
			}

			return new UnrealArchitectures(archString, validationPlatform);
		}

		/// <summary>
		/// The list of architecture names in this set, sorted by architecture name
		/// </summary>
		public List<UnrealArch> Architectures { get; }

		/// <summary>
		/// Gets the Architecture in the normal case where there is a single Architecture in Architectures, or throw an Exception if not single
		/// </summary>
		[JsonIgnore]
		public UnrealArch SingleArchitecture
		{
			get
			{
				if (Architectures.Count > 1)
				{
					throw new Exception($"Asking CppCompileEnvironment for a single Architecture, but it has multiple Architectures ({String.Join(", ", Architectures)}). This indicates logic needs to be updated");
				}
				return Architectures[0];
			}
		}

		/// <summary>
		/// True if there is is more than one architecture specified
		/// </summary>
		[JsonIgnore]
#pragma warning disable IDE1006, SA1305 // Build.cs and Target.cs files read this through Target.Architectures, so its name can't change
		public bool bIsMultiArch => Architectures.Count > 1;
#pragma warning restore IDE1006, SA1305

		/// <summary>
		/// Gets the Architectures list as a + delimited string
		/// </summary>
		public override string ToString()
		{
			return String.Join('+', Architectures);
		}

		internal string GetFolderNameForPlatform(UnrealArchitectureConfig config)
		{
			return String.Join('+', Architectures.Select(x => config.GetFolderNameForArchitecture(x)));
		}

		/// <summary>
		/// Convenience function to check if the given architecture is in this set
		/// </summary>
		/// <param name="arch"></param>
		/// <returns></returns>
		public bool Contains(UnrealArch arch)
		{
			return Architectures.Contains(arch);
		}
	}

	/// <summary>
	/// The class of platform. See Utils.GetPlatformsInClass().
	/// </summary>
	public enum UnrealPlatformClass
	{
		/// <summary>
		/// All platforms
		/// </summary>
		All,

		/// <summary>
		/// All desktop platforms (Win32, Win64, Mac, Linux)
		/// </summary>
		Desktop,

		/// <summary>
		/// All platforms which support the editor (Win64, Mac, Linux)
		/// </summary>
		Editor,

		/// <summary>
		/// Platforms which support running servers (Win32, Win64, Mac, Linux)
		/// </summary>
		Server,
	}

	/// <summary>
	/// The type of configuration a target can be built for.  Roughly order by optimization level. 
	/// </summary>
	[JsonConverter(typeof(JsonStringEnumConverter))]
	public enum UnrealTargetConfiguration
	{
		/// <summary>
		/// Unknown
		/// </summary>
		Unknown,

		/// <summary>
		/// Debug configuration
		/// </summary>
		Debug,

		/// <summary>
		/// DebugGame configuration; equivalent to development, but with optimization disabled for game modules
		/// </summary>
		DebugGame,

		/// <summary>
		/// Development configuration
		/// </summary>
		Development,

		/// <summary>
		/// Test configuration
		/// </summary>
		Test,

		/// <summary>
		/// Shipping configuration
		/// </summary>
		Shipping,
	}

	/// <summary>
	/// Intermediate environment. Determines if the intermediates end up in a different folder than normal.
	/// </summary>
	public enum UnrealIntermediateEnvironment
	{
		/// <summary>
		/// Default environment
		/// </summary>
		Default,
		/// <summary>
		/// Generate clang database environment is non unity and needs it own environment
		/// </summary>
		GenerateClangDatabase,
		/// <summary>
		/// Include what you use
		/// </summary>
		IWYU,
		/// <summary>
		/// Nonunity
		/// </summary>
		NonUnity,
		/// <summary>
		/// Static code analysis
		/// </summary>
		Analyze,
		/// <summary>
		/// Query
		/// </summary>
		Query,
		/// <summary>
		/// Generate project files
		/// </summary>
		GenerateProjectFiles,

		/// <summary>
		/// Profiling compilation can modify a number of compilation settings.
		/// </summary>
		ProfilingCompile,
	}

	/// <summary>
	/// Extension methods for UnrealIntermediateEnvironment enum
	/// </summary>
	public static class UEBuildTargetExtensions
	{
		/// <summary>
		/// Returns if this environment should default to a unity build
		/// </summary>
		/// <param name="environment">The environment to check</param>
		/// <returns>true if shold build unity by default</returns>
		public static bool IsUnity(this UnrealIntermediateEnvironment environment)
		{
			switch (environment)
			{
				case UnrealIntermediateEnvironment.IWYU:
				case UnrealIntermediateEnvironment.GenerateClangDatabase:
				case UnrealIntermediateEnvironment.NonUnity:
					return false;
			}
			return true;
		}

		/// <summary>
		/// Expose UEBuildTarget.MakeBinaryFileName to external code, broadening who can use the single point of truth for
		/// naming an output binary, like Foo.exe or Foo-Win64-Debug.exe.
		/// </summary>
		public static string MakeExecutableFileName(string binaryName, string separator, UnrealTargetPlatform platform, UnrealTargetConfiguration configuration, UnrealArchitectures architectures, UnrealTargetConfiguration undecoratedConfiguration)
		{
			return UEBuildTarget.MakeBinaryFileName(binaryName, separator, platform, configuration, architectures, undecoratedConfiguration, UEBuildBinaryType.Executable);
		}
	}

	/// <summary>
	/// A container for a binary files (dll, exe) with its associated debug info.
	/// </summary>
	public class BuildManifest
	{
		/// <summary>
		/// 
		/// </summary>
		public List<string> BuildProducts { get; } = [];

		/// <summary>
		/// 
		/// </summary>
		public List<string> DeployTargetFiles { get; } = [];

		/// <summary>
		/// 
		/// </summary>
		public BuildManifest()
		{
		}

		/// <summary>
		/// 
		/// </summary>
		/// <param name="fileName"></param>
		public void AddBuildProduct(string fileName)
		{
			string fullFileName = Path.GetFullPath(fileName);
			if (!BuildProducts.Contains(fullFileName))
			{
				BuildProducts.Add(fullFileName);
			}
		}

		/// <summary>
		/// 
		/// </summary>
		/// <param name="fileName"></param>
		/// <param name="debugInfoExtension"></param>
		public void AddBuildProduct(string fileName, string debugInfoExtension)
		{
			AddBuildProduct(fileName);
			if (!String.IsNullOrEmpty(debugInfoExtension))
			{
				AddBuildProduct(Path.ChangeExtension(fileName, debugInfoExtension));
			}
		}
	}

	/// <summary>
	/// A target that can be built
	/// </summary>
	class UEBuildTarget
	{
		/// <summary>
		/// Creates a target object for the specified target name.
		/// </summary>
		/// <param name="descriptor">Information about the target</param>
		/// <param name="buildConfiguration">Build configuration</param>
		/// <param name="logger">Logger for output</param>
		/// <returns></returns>
		public static UEBuildTarget Create(TargetDescriptor descriptor, BuildConfiguration buildConfiguration, ILogger logger)
		{
			return Create(descriptor, buildConfiguration.SkipRulesCompile, buildConfiguration.ForceRulesCompile, buildConfiguration.UsePrecompiled, descriptor.IntermediateEnvironment, logger);
		}

		/// <summary>
		/// Creates a target object for the specified target name.
		/// </summary>
		/// <param name="descriptor">Information about the target</param>
		/// <param name="logger">Logger for output</param>
		/// <returns></returns>
		public static UEBuildTarget Create(TargetDescriptor descriptor, ILogger logger)
		{
			return Create(descriptor, false, false, false, UnrealIntermediateEnvironment.Default, logger);
		}

		/// <summary>
		/// Creates a target object for the specified target name.
		/// </summary>
		/// <param name="descriptor">Information about the target</param>
		/// <param name="skipRulesCompile"></param>
		/// <param name="forceRulesCompile"></param>
		/// <param name="usePrecompiled"></param>
		/// <param name="logger">Logger for output</param>
		/// <returns></returns>
		public static UEBuildTarget Create(TargetDescriptor descriptor, bool skipRulesCompile, bool forceRulesCompile, bool usePrecompiled, ILogger logger)
		{
			return Create(descriptor, skipRulesCompile, forceRulesCompile, usePrecompiled, UnrealIntermediateEnvironment.Default, logger);
		}

		/// <summary>
		/// Creates a target object for the specified target name.
		/// </summary>
		/// <param name="descriptor">Information about the target</param>
		/// <param name="skipRulesCompile">Whether to skip compiling any rules assemblies</param>
		/// <param name="forceRulesCompile">Whether to always compile all rules assemblies</param>
		/// <param name="usePrecompiled">Whether to use a precompiled engine build</param>
		/// <param name="intermediateEnvironment">Intermediate environment to use</param>
		/// <param name="logger">Logger for output</param>
		/// <returns>The build target object for the specified build rules source file</returns>
		public static UEBuildTarget Create(TargetDescriptor descriptor, bool skipRulesCompile, bool forceRulesCompile, bool usePrecompiled, UnrealIntermediateEnvironment intermediateEnvironment, ILogger logger)
		{
			(TargetRules rulesObject, RulesAssembly rulesAssembly) = CreateRulesObject(descriptor, skipRulesCompile, forceRulesCompile, usePrecompiled, intermediateEnvironment, logger);

			// Generate a build target from this rules module
			UEBuildTarget target;
			using (UbtTracer.StartActiveSpan("UEBuildTarget constructor"))
			{
				target = new UEBuildTarget(descriptor, new ReadOnlyTargetRules(rulesObject), rulesAssembly);
			}
			using (UbtTracer.StartActiveSpan("UEBuildTarget.PreBuildSetup()"))
			{
				target.PreBuildSetup(logger);
			}

			return target;
		}

		internal static (TargetRules, RulesAssembly) CreateRulesObject(TargetDescriptor descriptor, bool skipRulesCompile, bool forceRulesCompile, bool usePrecompiled, UnrealIntermediateEnvironment intermediateEnvironment, ILogger logger)
		{
			// make sure we are allowed to build this platform
			if (!UEBuildPlatform.IsPlatformAvailable(descriptor.Platform))
			{
				throw new BuildException("{0}", UEBuildPlatform.GetPlatformUnavailableReason(descriptor.Platform));
			}

			RulesAssembly rulesAssembly;
			using (UbtTracer.StartActiveSpan("RulesCompiler.CreateTargetRulesAssembly()"))
			{
				rulesAssembly = RulesCompiler.CreateTargetRulesAssembly(descriptor.ProjectFile, descriptor.Name, skipRulesCompile, forceRulesCompile, usePrecompiled, descriptor.ForeignPlugin, descriptor.BuildPluginAsLocal, logger);
			}

			TargetRules rulesObject;
			using (UbtTracer.StartActiveSpan("RulesAssembly.CreateTargetRules()"))
			{
				rulesObject = rulesAssembly.CreateTargetRules(descriptor.Name, descriptor.Platform, descriptor.Configuration, descriptor.Architectures, descriptor.ProjectFile, descriptor.AdditionalArguments, logger, descriptor.IsTestsTarget, TargetRulesValidationOptions.ValidateTargetAndSDK, intermediateEnvironment, descriptor.GenerationContext);
			}
			if ((rulesObject.bGenerateProjectFiles == false) && !TestModuleRules.InTestMode && !rulesObject.GetSupportedPlatforms().Contains(descriptor.Platform))
			{
				throw new BuildException("{0} does not support the {1} platform.", descriptor.Name, descriptor.Platform.ToString());
			}

			// Make sure this configuration is supports
			if (!rulesObject.GetSupportedConfigurations().Contains(descriptor.Configuration))
			{
				throw new BuildException("{0} does not support the {1} configuration", descriptor.Name, descriptor.Configuration);
			}

			// Make sure this target type is supported. Allow UHT in installed builds as a special case for now.
			if (!InstalledPlatformInfo.IsValid(rulesObject.Type, descriptor.Platform, descriptor.Configuration, EProjectType.Code, InstalledPlatformState.Downloaded) && descriptor.Name != "UnrealHeaderTool")
			{
				if (InstalledPlatformInfo.IsValid(rulesObject.Type, descriptor.Platform, descriptor.Configuration, EProjectType.Code, InstalledPlatformState.Supported))
				{
					throw new BuildException("Download support for building {0} {1} targets from the launcher.", descriptor.Platform, rulesObject.Type);
				}
				else if (!InstalledPlatformInfo.IsValid(rulesObject.Type, null, null, EProjectType.Code, InstalledPlatformState.Supported))
				{
					throw new BuildException("{0} targets are not currently supported from this engine distribution.", rulesObject.Type);
				}
				else if (!InstalledPlatformInfo.IsValid(null, rulesObject.Platform, null, EProjectType.Code, InstalledPlatformState.Supported))
				{
					throw new BuildException("The {0} platform is not currently supported from this engine distribution.", rulesObject.Platform);
				}
				else if (!InstalledPlatformInfo.IsValid(rulesObject.Type, rulesObject.Platform, null, EProjectType.Code, InstalledPlatformState.Supported))
				{
					throw new BuildException("{0} targets for the {1} platform are not currently supported from this engine distribution.", rulesObject.Type, rulesObject.Platform);
				}
				else
				{
					throw new BuildException("Targets cannot be built in the {0} configuration with this engine distribution.", rulesObject.Configuration);
				}
			}

			if (rulesObject.bEnableConstInitUObject && rulesObject.bWithLiveCoding)
			{
				throw new BuildException("bEnableConstInitUObject and bWithLiveCoding cannot currently be set simultaneously");
			}

			// If we're using the shared build environment, make sure all the settings are valid
			if (rulesObject.BuildEnvironment == TargetBuildEnvironment.Shared)
			{
				// Precompiled engine modules keep the settings they were built with, so the baseline is created without the command line
				bool usePrecompiledEngine = usePrecompiled || Unreal.IsEngineInstalled();
				CommandLineArguments? baselineArguments = usePrecompiledEngine ? null : descriptor.AdditionalArguments;
				// A baseline without the command line would differ from any compiler that the command line selects
				bool compareCompilerSelection = !usePrecompiledEngine;

				try
				{
					ValidateSharedEnvironment(rulesAssembly, descriptor.Name, baselineArguments, compareCompilerSelection, rulesObject);
				}
				catch (Exception)
				{
					rulesObject.PrintBuildSettingsInfoWarnings();

					// Prepare and write a partial receipt for downstream systems to use in related messaging about shared environment invalidations.
					PrepareAndWritePartialReceipt(descriptor, rulesObject, rulesAssembly, logger);

					throw;
				}
			}

			// If we're precompiling, generate a list of all the files that we depend on
			if (rulesObject.bPrecompile)
			{
				DirectoryReference dependencyListDir;
				if (rulesObject.ProjectFile == null)
				{
					dependencyListDir = DirectoryReference.Combine(Unreal.EngineDirectory, "Intermediate", "DependencyLists", rulesObject.Name, rulesObject.Configuration.ToString(), rulesObject.Platform.ToString());
				}
				else
				{
					dependencyListDir = DirectoryReference.Combine(rulesObject.ProjectFile.Directory, "Intermediate", "DependencyLists", rulesObject.Name, rulesObject.Configuration.ToString(), rulesObject.Platform.ToString());
				}

				if (!UnrealArchitectureConfig.ForPlatform(descriptor.Platform).RequiresArchitectureFilenames(descriptor.Architectures))
				{
					dependencyListDir = new DirectoryReference(dependencyListDir.FullName + descriptor.Architectures.ToString());
				}

				FileReference dependencyListFile;
				if (rulesObject.bBuildAllModules)
				{
					dependencyListFile = FileReference.Combine(dependencyListDir, "DependencyList-AllModules.txt");
				}
				else
				{
					dependencyListFile = FileReference.Combine(dependencyListDir, "DependencyList.txt");
				}

				rulesObject.DependencyListFileNames.Add(dependencyListFile);
			}

			// If we're compiling a plugin, and this target is monolithic, just create the object files
			if (descriptor.ForeignPlugin != null && rulesObject.LinkType == TargetLinkType.Monolithic)
			{
				// Don't actually want an executable
				rulesObject.bDisableLinking = true;

				// Don't allow using shared PCHs; they won't be distributed with the plugin
				rulesObject.bUseSharedPCHs = false;
			}

			// Force shared PCHs off with delegate lifetime, as this is tricky to find out otherwise
			if (rulesObject.bCheckDelegateLifetime)
			{
				rulesObject.bUseSharedPCHs = false;
			}

			// Don't link if we're just preprocessing
			if (rulesObject.bPreprocessOnly)
			{
				rulesObject.bDisableLinking = true;
			}

			// Ignore build outputs when compiling specific files, as most actions are skipped.
			// Do not disable linking! Those actions will be skipped and compiling specific files doesn't invalidate the makefile
			// so it will be saved with no binary outputs. That would be bad!
			if (descriptor.SpecificFilesToCompile.Count != 0)
			{
				rulesObject.bIgnoreBuildOutputs = true;
			}
			return (rulesObject, rulesAssembly);
		}

		/// <summary>
		/// Validates that the build environment matches the shared build environment, by comparing the TargetRules instance to the vanilla target rules for the current target type.
		/// </summary>
		/// <param name="rulesAssembly">Assembly containing the target</param>
		/// <param name="thisTargetName">Name of the target</param>
		/// <param name="arguments">Command line arguments of the base target rules</param>
		/// <param name="compareCompilerSelection">Whether to compare the WindowsTargetRules members that select the compiler</param>
		/// <param name="thisRules">Rules of the target</param>
		internal static void ValidateSharedEnvironment(RulesAssembly rulesAssembly, string thisTargetName, CommandLineArguments? arguments, bool compareCompilerSelection, TargetRules thisRules)
		{
			Dictionary<string, UniqueBuildEnvironmentValue> propNamesThatRequiredUnique = [];
			Dictionary<string, UniqueBuildEnvironmentValue> warningOnlyProps = [];
			string? baseTargetName;
			if (thisRules.RequiresUniqueEnvironment(rulesAssembly, arguments, TargetRulesValidationOptions.ValidateTargetOnly, compareCompilerSelection, propNamesThatRequiredUnique, warningOnlyProps, out baseTargetName))
			{
				throw new BuildException("{0} modifies the values of properties:\n{1}\nThis is not allowed, as {0} has build products in common with {2}.\nRemove the modified setting, change {0} to use a unique build environment by setting 'BuildEnvironment = TargetBuildEnvironment.Unique;' in the {3} constructor, or set bOverrideBuildEnvironment = true to force this setting on.",
					thisTargetName, TargetRules.FormatUniqueEnvironmentProperties(propNamesThatRequiredUnique), baseTargetName, thisRules.GetType().Name);
			}

			if (warningOnlyProps.Count > 0)
			{
				thisRules.Logger.LogWarning("{Target} changes the compiler selection away from {BaseTarget} while it shares build products with it:\n{Props}\nThis is an error from DefaultBuildSettings = BuildSettingsVersion.V9. Remove the setting, set 'BuildEnvironment = TargetBuildEnvironment.Unique;', or set bOverrideBuildEnvironment = true.", thisTargetName, baseTargetName, TargetRules.FormatUniqueEnvironmentProperties(warningOnlyProps));
			}

			// Make sure that we don't explicitly enable or disable any plugins through the target rules. We can't do this with the shared build environment because it requires recompiling the "Projects" engine module.
			bool usesTargetReceiptToEnablePlugins = (thisRules.Type == TargetType.Editor && thisRules.LinkType != TargetLinkType.Monolithic);
			// Make sure that we don't explicitly enable or disable any plugins through the target rules. We can't do this with non-monolithic shared build environment because it requires recompiling the "Projects" engine module
			bool canModifyProjectsForProject = (thisRules.LinkType == TargetLinkType.Monolithic);
			// programs can enable/disable plugins even when modular
			bool isProgramTarget = thisRules.Type == TargetType.Program;

			if (!usesTargetReceiptToEnablePlugins && !canModifyProjectsForProject && !isProgramTarget && (thisRules.EnablePlugins.Count > 0 || thisRules.DisablePlugins.Count > 0))
			{
				throw new BuildException(String.Format("Explicitly enabling and disabling plugins for a target is only supported when using a unique build environment (eg. for monolithic game targets). EnabledPlugins={0}, DisabledPlugins={1}",
					String.Join(", ", thisRules.EnablePlugins),
					String.Join(", ", thisRules.DisablePlugins)
				));
			}
		}

		/// <summary>
		/// Validate all plugins
		/// </summary>
		/// <param name="logger"></param>
		/// <returns>true if there are any fatal errors</returns>
		bool ValidatePlugins(ILogger logger)
		{
			// Warn for plugin names listed in both Disable and Enable debug-info sets.
			// Done here (not in per-plugin ValidatePlugin) because monolithic targets
			// can have empty BuildPlugins — plugins are linked as static modules — yet
			// still carry overlapping names in the rules sets that the user intended.
			foreach (string pluginName in Rules.DisableDebugInfoPlugins)
			{
				if (Rules.EnableDebugInfoPlugins.Contains(pluginName))
				{
					logger.LogWarning("Plugin '{PluginName}' is listed in both DisableDebugInfoPlugins and EnableDebugInfoPlugins. Enable takes precedence, but you should remove it from one of them.", pluginName);
				}
			}

			if (BuildPlugins == null)
			{
				return false;
			}

			foreach (UEBuildPlugin plugin in BuildPlugins)
			{
				UEBuildPlatform.GetBuildPlatform(Platform).ValidatePlugin(plugin, Rules);
			}

			// Intentionally not ordered by name to maintain the reference include order
			return BuildPlugins.Select(plugin => ValidatePlugin(plugin, logger)).Any(x => x);
		}

		/// <summary>
		/// Validates a plugin
		/// </summary>
		/// <param name="plugin"></param>
		/// <param name="logger"></param>
		/// <returns>true if there are any fatal errors</returns>
		bool ValidatePlugin(UEBuildPlugin plugin, ILogger logger)
		{
			bool anyErrors = plugin.ValidatePlugin(logger, Rules);

			// Check that each plugin declares its dependencies explicitly
			foreach (UEBuildModule module in plugin.Modules)
			{
				HashSet<UEBuildModule> dependencyModules = module.GetDependencies(withIncludePathModules: true, withDynamicallyLoadedModules: true);
				// Only warn on modules that can be compiled
				foreach (UEBuildModuleCPP dependencyModule in dependencyModules.OfType<UEBuildModuleCPP>())
				{
					PluginInfo? dependencyPluginInfo = dependencyModule.Rules._plugin;
					bool isOptional = plugin.Descriptor.Plugins?.Where(x => dependencyPluginInfo?.Name == x.Name).Any(x => x.Optional) ?? false;
					if (dependencyPluginInfo != null
						&& dependencyPluginInfo != plugin.Info
						&& !Rules.InternalPluginDependencies.Contains(dependencyPluginInfo.Name)
						&& !(plugin.Dependencies!.Any(x => dependencyPluginInfo == x.Info) || isOptional))
					{
						logger.LogWarning("Warning: Plugin '{PluginName}' does not list plugin '{DependencyPluginName}' as a dependency, but module '{ModuleName}' depends on module '{DependencyModuleName}'.", plugin.Name, dependencyPluginInfo.Name, module.Name, dependencyModule.Name);
					}
				}
			}

			return anyErrors;
		}

		/// <summary>
		/// Validates all modules
		/// </summary>
		/// <param name="logger"></param>
		/// <returns>true if there are any fatal errors</returns>
		bool ValidateModules(ILogger logger)
		{
			// Warn for module names listed in both Disable and Enable debug-info sets.
			// Done here (not in per-module ValidateModule) so the check also catches names
			// the user listed that don't correspond to any compiled module in this target.
			foreach (string moduleName in Rules.DisableDebugInfoModules)
			{
				if (Rules.EnableDebugInfoModules.Contains(moduleName))
				{
					logger.LogWarning("Module '{ModuleName}' is listed in both DisableDebugInfoModules and EnableDebugInfoModules. Enable takes precedence, but you should remove it from one of them.", moduleName);
				}
			}

			int errorCount = 0;
			CaptureLogger[] captureLoggers = new CaptureLogger[_modules.Count];
			Parallel.ForEach(_modules.Values.OrderBy(x => x.Name), (module, _, index) =>
			{
				captureLoggers[index] = new();
				UEBuildPlatform.GetBuildPlatform(Platform).ValidateModule(module, Rules, captureLoggers[index]);
				bool anyErrors = UEBuildPlatform.GetBuildPlatform(Platform).ValidateModuleIncludePaths(module, Rules, _modules.Values, captureLoggers[index]);
				anyErrors = ValidateModule(module, captureLoggers[index]) || anyErrors;
				if (anyErrors)
				{
					Interlocked.Increment(ref errorCount);
				}
			});

			foreach (CaptureLogger captureLogger in captureLoggers)
			{
				captureLogger.RenderTo(logger);
			}

			return errorCount > 0;
		}

		/// <summary>
		/// Modules permitted to set ModuleRules.bCompileAsProjectModuleForSharedMonolithic
		/// </summary>
		static readonly HashSet<string> s_compileAsProjectModuleAllowList = [
			"BuildSettings",
			"Projects",
		];

		/// <summary>
		/// Validates a module
		/// </summary>
		/// <param name="module"></param>
		/// <param name="logger"></param>
		/// <returns>true if there are any fatal errors</returns>
		bool ValidateModule(UEBuildModule module, ILogger logger)
		{
			bool anyErrors = module.ValidateModule(logger);

			Lazy<HashSet<UEBuildModule>> referencedModules = new(() => module.GetDependencies(withIncludePathModules: true, withDynamicallyLoadedModules: true));

			// Check there aren't any engine binaries with dependencies on game modules. This can happen when game-specific plugins override engine plugins.
			if (module.Binary != null)
			{
				foreach (UEBuildModule referencedModule in referencedModules.Value)
				{
					if (!module.Rules.Context.Scope.Contains(referencedModule.Rules.Context.Scope) && !IsEngineToPluginReferenceAllowed(module.Name, referencedModule.Name))
					{
						logger.LogError(KnownLogEvents.Validation, "Module '{ModuleName}' ({ScopeName}) should not reference module '{DependencyModuleName}' ({DependencyScopeName}). Hierarchy is {Hierarchy}.", module.Name, module.Rules.Context.Scope.Name, referencedModule.Name, referencedModule.Rules.Context.Scope.Name, referencedModule.Rules.Context.Scope.FormatHierarchy());
						anyErrors = true;
					}
				}
			}

			// Check that each project module with a dependency on a plugin module, that the plugin is either enabled by default or it's enabled by the uproject file.
			ModuleDescriptor? moduleDescriptor = ProjectDescriptor?.Modules?.FirstOrDefault(x => x.Name == module.Name);
			if (moduleDescriptor != null)
			{
				string projectName = ProjectFile?.FullName ?? TargetRulesFile.GetFileName();

				// EffectiveAllow = TargetRulesAllow && ProjectAllow;
				bool allowEnginePluginsEnabledByDefault = Rules.bAllowEnginePluginsEnabledByDefault;
				if (ProjectDescriptor?.DisableEnginePluginsByDefault ?? false)
				{
					allowEnginePluginsEnabledByDefault = false;
				}

				// Only warn on modules that can be compiled
				foreach (UEBuildModuleCPP dependencyModule in referencedModules.Value.OfType<UEBuildModuleCPP>())
				{
					PluginInfo? dependencyPluginInfo = dependencyModule.Rules._plugin;
					// Is the modules plugin enabled by default?
					if (dependencyPluginInfo != null && dependencyPluginInfo.IsEnabledByDefault(allowEnginePluginsEnabledByDefault) == false)
					{
						ModuleDescriptor? dependencyModuleInfo = dependencyPluginInfo.Descriptor.Modules?.FirstOrDefault(x => x.Name == dependencyModule.Name);
						// Try and find the project plugin reference in the plugins list.
						PluginReferenceDescriptor? projectPluginReference = ProjectDescriptor?.Plugins?.FirstOrDefault(x => x.Name == dependencyPluginInfo.Name);
						if (projectPluginReference != null)
						{
							if (!projectPluginReference.Enabled)
							{
								logger.LogWarning(KnownLogEvents.Validation, "{ProjectName} plugin dependency '{DependencyPluginName}' is not enabled, but module '{ModuleName}' depends on '{DependencyModuleName}'.", projectName, dependencyPluginInfo.Name, module.Name, dependencyModule.Name);
							}
							else if (!projectPluginReference.IsEnabledForTarget(TargetType))
							{
								logger.LogWarning(KnownLogEvents.Validation, "{ProjectName} plugin dependency '{DependencyPluginName}' is not enabled for target '{TargetType}', but module '{ModuleName}' depends on '{DependencyModuleName}'.", projectName, dependencyPluginInfo.Name, TargetType.ToString(), module.Name, dependencyModule.Name);
							}
							else if (!projectPluginReference.IsEnabledForPlatform(Platform))
							{
								logger.LogWarning(KnownLogEvents.Validation, "{ProjectName} plugin dependency '{DependencyPluginName}' is not enabled for platform '{Platform}', but module '{ModuleName}' depends on '{DependencyModuleName}'.", projectName, dependencyPluginInfo.Name, Platform.ToString(), module.Name, dependencyModule.Name);
							}
							else if (!projectPluginReference.IsEnabledForTargetConfiguration(Configuration))
							{
								logger.LogWarning(KnownLogEvents.Validation, "{ProjectName} plugin dependency '{DependencyPluginName}' is not enabled for target configuration '{Configuration}', but module '{ModuleName}' depends on '{DependencyModuleName}'.", projectName, dependencyPluginInfo.Name, Configuration.ToString(), module.Name, dependencyModule.Name);
							}
						}
						else
						{
							// No project plugin reference exists. Check inclusion of a plugin was not made as part of a Target.cs file or Build.cs file
							if (!Rules.EnablePlugins.Contains(dependencyPluginInfo.Name) && !Rules.InternalPluginDependencies.Contains(dependencyPluginInfo.Name))
							{
								logger.LogWarning(KnownLogEvents.Validation, "{ProjectName} does not list plugin '{DependencyPluginName}' as a dependency, but module '{ModuleName}' depends on '{DependencyModuleName}'.", projectName, dependencyPluginInfo.Name, module.Name, dependencyModule.Name);
							}
						}
					}
				}
			}

			if (module.Rules.bCompileAsProjectModuleForSharedMonolithic && !s_compileAsProjectModuleAllowList.Contains(module.Name))
			{
				logger.LogError(KnownLogEvents.Validation, "Module '{ModuleName}' sets bCompileAsProjectModuleForSharedMonolithic, which is currently only supported for: {AllowList}.", module.Name, String.Join(", ", s_compileAsProjectModuleAllowList.Order()));
				anyErrors = true;
			}

			return anyErrors;
		}

		/// <summary>
		/// The target rules
		/// </summary>
		public ReadOnlyTargetRules Rules;

		/// <summary>
		/// True if the target compiles with WITH_EDITOR=1
		/// </summary>
		private bool WithEditor => Rules.bCompileAgainstEditor && (Rules.Type == TargetType.Editor || Rules.Type == TargetType.Program);

		/// <summary>
		/// The rules assembly to use when searching for modules
		/// </summary>
		public RulesAssembly RulesAssembly;

		/// <summary>
		/// The project file for this target
		/// </summary>
		public FileReference? ProjectFile;

		/// <summary>
		/// The project descriptor for this target
		/// </summary>
		public ProjectDescriptor? ProjectDescriptor;

		/// <summary>
		/// Type of target
		/// </summary>
		public TargetType TargetType;

		/// <summary>
		/// The name of the application the target is part of. For targets with bUseSharedBuildEnvironment = true, this is typically the name of the base application, eg. UnrealEditor for any game editor.
		/// </summary>
		public string AppName;

		/// <summary>
		/// The name of the target
		/// </summary>
		public string TargetName;

		/// <summary>
		/// Whether the target uses the shared build environment. If false, AppName==TargetName and all binaries should be written to the project directory.
		/// </summary>
		public bool UseSharedBuildEnvironment;

		/// <summary>
		/// Platform as defined by the VCProject and passed via the command line. Not the same as internal config names.
		/// </summary>
		public UnrealTargetPlatform Platform;

		/// <summary>
		/// Target as defined by the VCProject and passed via the command line. Not necessarily the same as internal name.
		/// </summary>
		public UnrealTargetConfiguration Configuration;

		/// <summary>
		/// The architecture this target is being built for
		/// </summary>
		public UnrealArchitectures Architectures;

		/// <summary>
		/// Intermediate environment. Determines if the intermediates end up in a different folder than normal.
		/// </summary>
		public UnrealIntermediateEnvironment IntermediateEnvironment;

		/// <summary>
		/// Relative path for platform-specific intermediates (eg. Intermediate/Build/Win64/x64)
		/// </summary>
		public string PlatformIntermediateFolder;

		/// <summary>
		/// Relative path for platform-specific intermediates that explicitly do not need an architeecture (eg. Intermediate/Build/Win64)
		/// </summary>
		public string PlatformIntermediateFolderNoArch;

		/// <summary>
		/// Root directory for the active project. Typically contains the .uproject file, or the engine root.
		/// </summary>
		public DirectoryReference ProjectDirectory;

		/// <summary>
		/// Default directory for intermediate files. Typically underneath ProjectDirectory.
		/// </summary>
		public DirectoryReference ProjectIntermediateDirectory;

		/// <summary>
		/// Default directory for intermediate files. Typically underneath ProjectDirectory.
		/// </summary>
		public DirectoryReference ProjectIntermediateDirectoryNoArch;

		/// <summary>
		/// Directory for engine intermediates. For an agnostic editor/game executable, this will be under the engine directory. For monolithic executables this will be the same as the project intermediate directory.
		/// </summary>
		public DirectoryReference EngineIntermediateDirectory;

		/// <summary>
		/// All plugins which are built for this target
		/// </summary>
		public List<UEBuildPlugin>? BuildPlugins;

		/// <summary>
		/// All plugin dependencies for this target. This differs from the list of plugins that is built for Launcher, where we build everything, but link in only the enabled plugins.
		/// </summary>
		public List<UEBuildPlugin>? EnabledPlugins;

		/// <summary>
		/// Specifies the path to a specific plugin to compile.
		/// </summary>
		public FileReference? ForeignPlugin;

		/// <summary>
		/// When building a foreign plugin, whether to build plugins it depends on as well.
		/// </summary>
		public bool BuildDependantPlugins = false;

		/// <summary>
		/// Collection of all UBT plugins (project files)
		/// </summary>
		public List<FileReference>? UbtPlugins;

		/// <summary>
		/// Collection of all enabled UBT plugins (project files)
		/// </summary>
		public List<FileReference>? EnabledUbtPlugins;

		/// <summary>
		/// Collection of all enabled UHT plugin assemblies
		/// </summary>
		public List<FileReference>? EnabledUhtPlugins;

		/// <summary>
		/// All application binaries; may include binaries not built by this target.
		/// </summary>
		public List<UEBuildBinary> Binaries = [];

		/// <summary>
		/// Kept to determine the correct module parsing order when filtering modules.
		/// </summary>
		protected List<UEBuildBinary> NonFilteredModules = [];

		/// <summary>
		/// true if target should be compiled in monolithic mode, false if not
		/// </summary>
		protected bool CompileMonolithic = false;

		/// <summary>
		/// Used to keep track of all modules by name.
		/// </summary>
		private readonly Dictionary<string, UEBuildModule> _modules = new(StringComparer.InvariantCultureIgnoreCase);

		private readonly Dictionary<string, UEBuildModule> _usedShortNames = new(StringComparer.InvariantCultureIgnoreCase);

		/// <summary>
		/// Filename for the receipt for this target.
		/// </summary>
		public FileReference ReceiptFileName
		{
			get;
			private set;
		}

		/// <summary>
		/// The name of the .Target.cs file, if the target was created with one
		/// </summary>
		public readonly FileReference TargetRulesFile;

		/// <summary>
		/// Whether to deploy this target after compilation
		/// </summary>
		public bool DeployAfterCompile;

		/// <summary>
		/// Whether this target should be compiled in monolithic mode
		/// </summary>
		/// <returns>true if it should, false if it shouldn't</returns>
		public bool ShouldCompileMonolithic()
		{
			return CompileMonolithic;  // @todo ubtmake: We need to make sure this function and similar things aren't called in assembler mode
		}

		/// <summary>
		/// Whether this target was compiled with an overridden sdk (usually from a platform .ini specifying an alternate SDK version)
		/// </summary>
		/// <returns></returns>
		public static bool BuiltWithOverriddenSDKs()
		{
			return UEBuildPlatformSDK.HasAnySDKOverride;
		}

		/// <summary>
		/// Constructor.
		/// </summary>
		/// <param name="inDescriptor">Target descriptor</param>
		/// <param name="inRules">The target rules, as created by RulesCompiler.</param>
		/// <param name="inRulesAssembly">The chain of rules assemblies that this target was created with</param>
		internal UEBuildTarget(TargetDescriptor inDescriptor, ReadOnlyTargetRules inRules, RulesAssembly inRulesAssembly)
		{
			ProjectFile = inDescriptor.ProjectFile;
			TargetName = inRules.Name;
			Platform = inDescriptor.Platform;
			Configuration = inDescriptor.Configuration;
			Architectures = inDescriptor.Architectures;
			IntermediateEnvironment = Unreal.IsEngineInstalled() ? UnrealIntermediateEnvironment.Default : inDescriptor.IntermediateEnvironment != UnrealIntermediateEnvironment.Default ? inDescriptor.IntermediateEnvironment : inRules.IntermediateEnvironment;
			Rules = inRules;
			RulesAssembly = inRulesAssembly;
			TargetType = Rules.Type;
			ForeignPlugin = inDescriptor.ForeignPlugin;
			BuildDependantPlugins = inDescriptor.BuildDependantPlugins;
			DeployAfterCompile = inRules.bDeployAfterCompile && !inRules.bDisableLinking && inDescriptor.OnlyModuleNames.Count == 0;

			// now that we have the platform, we can set the intermediate path to include the platform/architecture name
			PlatformIntermediateFolder = GetPlatformIntermediateFolder(Platform, Architectures, false);
			PlatformIntermediateFolderNoArch = GetPlatformIntermediateFolder(Platform, null, false);

			TargetRulesFile = inRules.File;

			CompileMonolithic = (Rules.LinkType == TargetLinkType.Monolithic);

			// Set the build environment
			UseSharedBuildEnvironment = (Rules.BuildEnvironment == TargetBuildEnvironment.Shared);
			AppName = GetAppName(Rules);
			if (UseSharedBuildEnvironment && Rules.Type != TargetType.Program && Rules.bReplaceModuleManifests)
			{
				throw new BuildException("{0} cannot use -ReplaceModuleManifests: it shares the {1} build environment, whose module manifests also list the modules of other targets.", TargetName, AppName);
			}

			// track where intermediates and receipt files will be saved under (Programs with .uproject files still want to put the receipt
			// under Engine/Binaries, not Engine/Programs/Foo/Binaries
			DirectoryReference outputRootDirectory = GetOutputDirectoryForExecutable(Unreal.EngineDirectory, Rules.File);

			if (ProjectFile != null)
			{
				ProjectDirectory = ProjectFile.Directory;

				// engine programs are special - they output to Engine, even if they have a .uproject, unless that project file is NOT the
				// program's .uproject file, in which case we write to that profect file's location
				bool isEngineProgram = Rules.Type == TargetType.Program && Rules.File.IsUnderDirectory(Unreal.EngineDirectory);
				if (!isEngineProgram || !String.Equals(ProjectFile.GetFileNameWithoutAnyExtensions(), Rules.Name, StringComparison.OrdinalIgnoreCase))
				{
					outputRootDirectory = ProjectDirectory;
				}
			}
			else
			{
				ProjectDirectory = Unreal.EngineDirectory;
			}

			// Build the project intermediate directory
			ProjectIntermediateDirectory = DirectoryReference.Combine(outputRootDirectory, PlatformIntermediateFolder, GetTargetIntermediateFolderName(TargetName, IntermediateEnvironment), Configuration.ToString());
			ProjectIntermediateDirectoryNoArch = DirectoryReference.Combine(outputRootDirectory, PlatformIntermediateFolderNoArch, GetTargetIntermediateFolderName(TargetName, IntermediateEnvironment), Configuration.ToString());

			// Build the engine intermediate directory. If we're building agnostic engine binaries, we can use the engine intermediates folder. Otherwise we need to use the project intermediates directory.
			if (!UseSharedBuildEnvironment)
			{
				if (Configuration == UnrealTargetConfiguration.DebugGame)
				{
					EngineIntermediateDirectory = DirectoryReference.Combine(outputRootDirectory, PlatformIntermediateFolder, GetTargetIntermediateFolderName(TargetName, IntermediateEnvironment), UnrealTargetConfiguration.Development.ToString());
				}
				else
				{
					EngineIntermediateDirectory = ProjectIntermediateDirectory;
				}
			}
			else if (Configuration == UnrealTargetConfiguration.DebugGame)
			{
				EngineIntermediateDirectory = DirectoryReference.Combine(Unreal.EngineDirectory, PlatformIntermediateFolder, GetTargetIntermediateFolderName(AppName, IntermediateEnvironment), UnrealTargetConfiguration.Development.ToString());
			}
			else
			{
				EngineIntermediateDirectory = DirectoryReference.Combine(Unreal.EngineDirectory, PlatformIntermediateFolder, GetTargetIntermediateFolderName(AppName, IntermediateEnvironment), Configuration.ToString());
			}

			// Get the receipt path for this target. The plugin manager only looks for a shared editor's receipt in the engine and project binaries
			// directories, so a target writing its executable to the engine binaries directory writes its receipt there too.
			DirectoryReference receiptRootDirectory = (ProjectFile == null && ShouldOutputExecutableToEngineBinaries(Rules, CompileMonolithic))
				? Unreal.EngineDirectory
				: outputRootDirectory;
			ReceiptFileName = TargetReceipt.GetDefaultPath(receiptRootDirectory, TargetName, Platform, Configuration, Architectures);

			// Read the project descriptor
			if (ProjectFile != null)
			{
				ProjectDescriptor = ProjectDescriptor.FromFile(ProjectFile);
			}
		}

		/// <summary>
		/// Gets the intermediate directory for a given platform
		/// </summary>
		/// <param name="platform">Platform to get the folder for</param>
		/// <param name="architectures">Architectures to get the folder for</param>
		/// <param name="external">Insert External after Intermediate - for out-of-tree plugins</param>
		/// <returns>The output directory for intermediates</returns>
		public static string GetPlatformIntermediateFolder(UnrealTargetPlatform platform, UnrealArchitectures? architectures, bool external)
		{
			// now that we have the platform, we can set the intermediate path to include the platform/architecture name
			string folderPath = Path.Combine("Intermediate", external ? "External" : String.Empty, "Build", platform.ToString());
			if (architectures != null)
			{
				folderPath = Path.Combine(folderPath, UnrealArchitectureConfig.ForPlatform(platform).GetFolderNameForArchitectures(architectures));
			}
			return folderPath;
		}

		/// <summary>
		/// Adjusts a target name to be a usable intermediate folder name.
		/// </summary>
		/// <param name="targetName">Base target name</param>
		/// <param name="intermediateEnvironment">Intermediate environment to use</param>
		/// <returns></returns>
		public static string GetTargetIntermediateFolderName(string targetName, UnrealIntermediateEnvironment intermediateEnvironment)
		{
			string targetFolderName = targetName;
			switch (intermediateEnvironment)
			{
				case UnrealIntermediateEnvironment.IWYU:
					targetFolderName += "IWYU";
					break;
				case UnrealIntermediateEnvironment.NonUnity:
					targetFolderName += "NU";
					break;
				case UnrealIntermediateEnvironment.Analyze:
					targetFolderName += "SA";
					break;
				case UnrealIntermediateEnvironment.Query:
					targetFolderName += "QRY";
					break;
				case UnrealIntermediateEnvironment.GenerateClangDatabase:
					targetFolderName += "GCD";
					break;
				case UnrealIntermediateEnvironment.GenerateProjectFiles:
					targetFolderName += "GPF";
					break;
				case UnrealIntermediateEnvironment.ProfilingCompile:
					targetFolderName += "Prof";
					break;
			}
			return targetFolderName;
		}

		/// <summary>
		/// Gets the app name of a target: its own name in a unique build environment, or the name of the shared build environment
		/// </summary>
		/// <param name="rules">The rules of the target</param>
		/// <returns>The app name of the target</returns>
		internal static string GetAppName(ReadOnlyTargetRules rules)
		{
			if (rules.InnerTestTargetRules?.ModuleTestsFamily is string family)
			{
				return family;
			}
			if (rules.BuildEnvironment != TargetBuildEnvironment.Shared)
			{
				return rules.Name;
			}
			return rules.SharedEnvironmentBaseTargetName ?? (rules.Type == TargetType.Program ? rules.Name : GetAppNameForTargetType(rules.Type));
		}

		/// <summary>
		/// Gets the app name for a given target type
		/// </summary>
		/// <param name="type">The target type</param>
		/// <returns>The app name for this target type</returns>
		public static string GetAppNameForTargetType(TargetType type)
		{
			switch (type)
			{
				case TargetType.Game:
					return "UnrealGame";
				case TargetType.Client:
					return "UnrealClient";
				case TargetType.Server:
					return "UnrealServer";
				case TargetType.Editor:
					return "UnrealEditor";
				default:
					throw new BuildException("Invalid target type ({0})", (int)type);
			}
		}

		public static string GetAppName(TargetRules rules)
		{
			if (rules is TestTargetRules { ModuleTestsFamily: string family })
			{
				return family;
			}
			if (rules.BuildEnvironment != TargetBuildEnvironment.Shared)
			{
				return rules.Name;
			}
			return rules.SharedEnvironmentBaseTargetName ?? (rules.Type == TargetType.Program ? rules.Name : GetAppNameForTargetType(rules.Type));
		}

		/// <summary>
		/// Writes a list of all the externally referenced files required to use the precompiled data for this target
		/// </summary>
		/// <param name="location">Path to the dependency list</param>
		/// <param name="runtimeDependencies">List of all the runtime dependencies for this target</param>
		/// <param name="runtimeDependencyTargetFileToSourceFile">Map of runtime dependencies to their location in the source tree, before they are staged</param>
		/// <param name="logger">Logger for output</param>
		void WriteDependencyList(FileReference location, List<RuntimeDependency> runtimeDependencies, Dictionary<FileReference, FileReference> runtimeDependencyTargetFileToSourceFile, ILogger logger)
		{
			HashSet<FileReference> files = [];

			// Find all the runtime dependency files in their original location
			foreach (RuntimeDependency runtimeDependency in runtimeDependencies)
			{
				FileReference? sourceFile;
				if (!runtimeDependencyTargetFileToSourceFile.TryGetValue(runtimeDependency.Path, out sourceFile))
				{
					sourceFile = runtimeDependency.Path;
				}
				if (runtimeDependency.Type != StagedFileType.DebugNonUFS || FileReference.Exists(sourceFile))
				{
					files.Add(sourceFile);
				}
			}

			// Figure out all the modules referenced by this target. This includes all the modules that are referenced, not just the ones compiled into binaries.
			HashSet<UEBuildModule> modules = [];
			foreach (UEBuildBinary binary in Binaries)
			{
				foreach (UEBuildModule module in binary.Modules)
				{
					modules.Add(module);
					modules.UnionWith(module.GetDependencies(true, true));
				}
			}

			// Get the platform we're building for
			UEBuildPlatform buildPlatform = UEBuildPlatform.GetBuildPlatform(Platform);
			foreach (UEBuildModule module in modules)
			{
				// Skip artificial modules
				if (module.RulesFile == null)
				{
					continue;
				}

				// Create the module rules
				ModuleRules rules = CreateModuleRulesAndSetDefaults(module.Name, ReferenceChain.From("external file list option"), logger);

				// Add Additional Bundle Resources for all modules
				foreach (ModuleRules.BundleResource resource in rules.AdditionalBundleResources)
				{
					if (Directory.Exists(resource.ResourcePath))
					{
						files.UnionWith(DirectoryReference.EnumerateFiles(new DirectoryReference(resource.ResourcePath!), "*", SearchOption.AllDirectories));
					}
					else
					{
						files.Add(new FileReference(resource.ResourcePath!));
					}
				}

				// Add any zip files from Additional Frameworks
				foreach (ModuleRules.Framework framework in rules.PublicAdditionalFrameworks)
				{
					if (framework.IsZipFile())
					{
						files.Add(FileReference.Combine(module.ModuleDirectory, framework.Path));
					}
				}

				// Add the rules file itself
				files.Add(rules.File);

				// Add the subclass rules
				if (rules.SubclassRules != null)
				{
					foreach (string subclassRule in rules.SubclassRules)
					{
						files.Add(new FileReference(subclassRule));
					}
				}

				// Get a list of all the library paths
				List<string> libraryPaths = [Directory.GetCurrentDirectory()];

				List<string> systemLibraryPaths =
				[
					Directory.GetCurrentDirectory(),
					.. rules.PublicSystemLibraryPaths.Where(x => !x.StartsWith("$(", StringComparison.Ordinal)).Select(x => Path.GetFullPath(x.Replace('/', Path.DirectorySeparatorChar))),
				];

				// Get all the extensions to look for
				List<string> libraryExtensions =
				[
					buildPlatform.GetBinaryExtension(UEBuildBinaryType.StaticLibrary),
					buildPlatform.GetBinaryExtension(UEBuildBinaryType.DynamicLinkLibrary),
				];

				// Add all the libraries
				foreach (string libraryExtension in libraryExtensions)
				{
					foreach (string libraryName in rules.PublicAdditionalLibraries)
					{
						foreach (string libraryPath in libraryPaths)
						{
							ResolveLibraryName(libraryPath, libraryName, libraryExtension, files);
						}
					}

					foreach (string libraryName in rules.PublicSystemLibraryPaths)
					{
						foreach (string libraryPath in systemLibraryPaths)
						{
							ResolveLibraryName(libraryPath, libraryName, libraryExtension, files);
						}
					}
				}

				// Find all the include paths
				List<string> allIncludePaths = [.. rules.PublicIncludePaths, .. rules.PublicSystemIncludePaths];

				// Add all the include paths
				foreach (string includePath in allIncludePaths.Where(x => !x.StartsWith("$(", StringComparison.Ordinal)))
				{
					if (Directory.Exists(includePath))
					{
						foreach (string includeFileName in Directory.EnumerateFiles(includePath, "*", SearchOption.AllDirectories))
						{
							string extension = Path.GetExtension(includeFileName).ToUpperInvariant();
							if (extension == ".H" || extension == ".INL" || extension == ".HPP" || extension == ".IPP" || String.IsNullOrEmpty(extension))
							{
								files.Add(new FileReference(includeFileName));
							}
						}
					}
				}
			}

			// Write the file
			logger.LogInformation("Writing dependency list to {Location}", location);
			DirectoryReference.CreateDirectory(location.Directory);
			FileReference.WriteAllLines(location, files.Where(x => x.IsUnderDirectory(Unreal.RootDirectory)).Select(x => x.MakeRelativeTo(Unreal.RootDirectory).Replace(Path.DirectorySeparatorChar, '/')).OrderBy(x => x));
		}

		private static void ResolveLibraryName(string libraryPath, string libraryName, string libraryExtension, HashSet<FileReference> files)
		{
			string libraryFileName = Path.Combine(libraryPath, libraryName);
			if (File.Exists(libraryFileName))
			{
				files.Add(new FileReference(libraryFileName));
			}

			if (libraryName.IndexOfAny([Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar]) == -1)
			{
				string unixLibraryFileName = Path.Combine(libraryPath, "lib" + libraryName + libraryExtension);
				if (File.Exists(unixLibraryFileName))
				{
					files.Add(new FileReference(unixLibraryFileName));
				}
			}
		}
		/// <summary>
		/// Generates a public manifest file for writing out
		/// </summary>
		public void GenerateManifest(FileReference manifestPath, List<KeyValuePair<FileReference, BuildProductType>> buildProducts, ILogger logger)
		{
			BuildManifest manifest = new();

			// Add the regular build products
			foreach (KeyValuePair<FileReference, BuildProductType> buildProductPair in buildProducts)
			{
				manifest.BuildProducts.Add(buildProductPair.Key.FullName);
			}

			// Add all the dependency lists
			foreach (FileReference dependencyListFileName in Rules.DependencyListFileNames)
			{
				manifest.BuildProducts.Add(dependencyListFileName.FullName);
			}

			if (!Rules.bDisableLinking)
			{
				manifest.AddBuildProduct(ReceiptFileName.FullName);

				if (DeployAfterCompile)
				{
					manifest.DeployTargetFiles.Add(ReceiptFileName.FullName);
				}
			}

			// Remove anything that's not part of the plugin
			if (ForeignPlugin != null)
			{
				DirectoryReference foreignPluginDir = ForeignPlugin.Directory;
				manifest.BuildProducts.RemoveAll(x => !new FileReference(x).IsUnderDirectory(foreignPluginDir));
			}

			// Completely ignore build outputs if requested
			if (Rules.bIgnoreBuildOutputs)
			{
				manifest.BuildProducts.Clear();
				manifest.DeployTargetFiles.Clear();
			}

			manifest.BuildProducts.Sort();
			manifest.DeployTargetFiles.Sort();

			logger.LogInformation("Writing manifest to {ManifestPath}", manifestPath);
			Utils.WriteClass<BuildManifest>(manifest, manifestPath.FullName, "", logger);
		}

		/// <summary>
		/// Combines multiple manifests into one. Target manifest can be included in the merge sources
		/// </summary>
		internal static void CombineManifests(FileReference targetManifestPath, IEnumerable<FileReference> sourceManifestPaths, ILogger logger)
		{
			HashSet<string> buildProducts = [];
			HashSet<string> deployTargetFiles = [];

			foreach (FileReference sourceManifestPath in sourceManifestPaths)
			{
				BuildManifest sourceManifest = Utils.ReadClass<BuildManifest>(sourceManifestPath.FullName, logger);
				if (sourceManifest != null)
				{
					buildProducts.AddRange(sourceManifest.BuildProducts);
					deployTargetFiles.AddRange(sourceManifest.DeployTargetFiles);
				}
			}

			BuildManifest manifest = new();
			manifest.BuildProducts.AddRange(buildProducts);
			manifest.DeployTargetFiles.AddRange(deployTargetFiles);

			logger.LogInformation("Writing merged manifest to {ManifestPath}", targetManifestPath);
			Utils.WriteClass<BuildManifest>(manifest, targetManifestPath.FullName, "", logger);
		}

		/// <summary>
		/// The .classes.json file the UHT ClassManifest exporter writes for a module, or null when the module has no
		/// reflected types.
		/// </summary>
		static FileReference? GetClassesJson(UEBuildModuleCPP module)
		{
			return module.HasUObjects && module.GeneratedCodeDirectoryUHT != null
				? FileReference.Combine(module.GeneratedCodeDirectoryUHT, $"{module.Name}{UhtModuleClasses.FileExtension}")
				: null;
		}

		/// <summary>
		/// Per .uclasses manifest, map each of its modules to the .classes.json file the UHT
		/// ClassManifest exporter writes for it, or to null when the module has no reflected
		/// types. The WriteMetadata action aggregates these AFTER the build, since the per-module
		/// files do not exist at makefile time.
		/// </summary>
		/// <remarks>
		/// Derived from the module manifests so the two cannot disagree about which directories 
		/// exist or which modules each one holds.
		///
		/// A module mapped to null is authoritative-empty. A module left out of the map entirely
		/// stays unknown to consumers. Precompiled modules are always left out: their output
		/// directories belong to the installed build, so the exporter writes nothing for them and
		/// this build has no answer for them, and HasUObjects cannot tell a module that declares
		/// nothing from one whose headers were never shipped.
		///
		/// The manifest beside a monolithic executable comes from <see cref="PrepareMonolithicClassManifestInputs"/>.
		/// </remarks>
		Dictionary<FileReference, Dictionary<string, FileReference?>> PrepareClassManifestInputs(Dictionary<FileReference, ModuleManifest> fileNameToModuleManifest)
		{
			Dictionary<FileReference, Dictionary<string, FileReference?>> fileNameToClassManifestInputs = [];

			Dictionary<string, UEBuildModuleCPP> nameToModule = [];
			foreach (UEBuildBinary binary in Binaries)
			{
				foreach (UEBuildModuleCPP module in binary.Modules.OfType<UEBuildModuleCPP>())
				{
					nameToModule[module.Name] = module;
				}
			}

			foreach ((FileReference modulesFile, ModuleManifest manifest) in fileNameToModuleManifest)
			{
				FileReference classManifestFile = modulesFile.ChangeExtension(NativeClassManifest.FileExtension);

				// WriteMetadataMode never writes an installed manifest, so listing one as a build
				// product would put a file in the receipt that is never created.
				if (Unreal.IsFileInstalled(classManifestFile))
				{
					continue;
				}

				Dictionary<string, FileReference?> moduleToClassesJson = [];
				foreach (string moduleName in manifest.ModuleNameToFileName.Keys)
				{
					if (!nameToModule.TryGetValue(moduleName, out UEBuildModuleCPP? module) || module.Rules.bUsePrecompiled)
					{
						continue;
					}
					moduleToClassesJson[moduleName] = GetClassesJson(module);
				}

				if (moduleToClassesJson.Count > 0)
				{
					fileNameToClassManifestInputs.Add(classManifestFile, moduleToClassesJson);
				}
			}
			return fileNameToClassManifestInputs;
		}

		/// <summary>
		/// For a monolithic target that opts in with <see cref="TargetRules.bSupportDelayedCompiledInTypes"/>, the inputs of
		/// the native-class manifest (.uclasses) beside each executable.
		/// </summary>
		/// <remarks>
		/// Lists every module linked into the executable except precompiled ones, whose output directories belong to the
		/// installed build. As for a directory's .uclasses, a module whose .classes.json can't be read is left out of the
		/// manifest, which then has no answer for it.
		/// </remarks>
		Dictionary<FileReference, Dictionary<string, FileReference?>> PrepareMonolithicClassManifestInputs()
		{
			Dictionary<FileReference, Dictionary<string, FileReference?>> fileNameToClassManifestInputs = [];
			if (!CompileMonolithic || !Rules.bSupportDelayedCompiledInTypes)
			{
				return fileNameToClassManifestInputs;
			}

			foreach (UEBuildBinary binary in Binaries.Where(x => x.Type == UEBuildBinaryType.Executable))
			{
				// An executable with an output per architecture has no single path to sit beside, and the program reads
				// the manifest from beside the executable that is running
				if (binary.OutputFilePaths.Count != 1)
				{
					continue;
				}

				// Named after the executable that is linked: with bBuildConsoleAppOnly that is only the console app
				FileReference executableFile = binary.BuildConsoleAppOnly ? UEBuildBinary.GetAdditionalConsoleAppPath(binary.OutputFilePath) : binary.OutputFilePath;

				// An installed output would leave the whole WriteMetadata action out (CreateWriteMetadataAction), receipt
				// included, so an installed manifest isn't listed
				FileReference classManifestFile = executableFile.ChangeExtension(NativeClassManifest.FileExtension);
				if (Unreal.IsFileInstalled(classManifestFile))
				{
					continue;
				}

				Dictionary<string, FileReference?> moduleToClassesJson = [];
				foreach (UEBuildModuleCPP module in binary.Modules.OfType<UEBuildModuleCPP>().Where(x => !x.Rules.bUsePrecompiled))
				{
					moduleToClassesJson[module.Name] = GetClassesJson(module);
				}
				if (moduleToClassesJson.Count > 0)
				{
					fileNameToClassManifestInputs.Add(classManifestFile, moduleToClassesJson);
				}
			}
			return fileNameToClassManifestInputs;
		}

		/// <summary>
		/// For a monolithic target that opts in with <see cref="TargetRules.bSupportDelayedCompiledInTypes"/>, compiles the
		/// direct link dependencies of every module linked into a binary into that binary's Projects module, for
		/// FCompiledInModuleDependencies (Core's Modules/CompiledInModuleDependencies.h). Projects is built per target
		/// (ModuleRules.bCompileAsProjectModuleForSharedMonolithic), so the shared engine modules are unaffected.
		/// </summary>
		/// <remarks>
		/// Lists public and private dependencies only: a module that is only on an include path can't call into the other's
		/// types, and a dynamically loaded module is loaded by name like any other. A binary without Projects, or with a
		/// precompiled one, gets no table, and the program then registers every type at startup.
		/// </remarks>
		void AddCompiledInModuleDependencies()
		{
			if (!CompileMonolithic || !Rules.bSupportDelayedCompiledInTypes)
			{
				return;
			}

			foreach (UEBuildBinary binary in Binaries)
			{
				UEBuildModuleCPP? projectsModule = binary.Modules.OfType<UEBuildModuleCPP>().FirstOrDefault(x => x.Name == "Projects");
				if (projectsModule == null || projectsModule.Rules.bUsePrecompiled)
				{
					continue;
				}

				List<string> content =
				[
					"// Generated by UnrealBuildTool (UEBuildTarget.cs) for a target that sets bSupportDelayedCompiledInTypes",
					"#include \"Modules/CompiledInModuleDependencies.h\"",
					"",
					"namespace UE::Projects::Private",
					"{",
				];
				List<string> entries = [];
				foreach (UEBuildModuleCPP module in binary.Modules.OfType<UEBuildModuleCPP>().OrderBy(x => x.Name, StringComparer.Ordinal))
				{
					List<string> dependencyNames = [.. module.GetDependencies(withIncludePathModules: false, withDynamicallyLoadedModules: false)
						.OfType<UEBuildModuleCPP>()
						.Select(x => x.Name)
						.Order(StringComparer.Ordinal)];
					if (dependencyNames.Count > 0)
					{
						content.Add($"\tstatic constexpr const TCHAR* GDependenciesOf{module.Name}[] = {{ {String.Join(", ", dependencyNames.Select(x => $"TEXT(\"{x}\")"))} }};");
						entries.Add($"\t\t{{ TEXT(\"{module.Name}\"), GDependenciesOf{module.Name} }},");
					}
					else
					{
						entries.Add($"\t\t{{ TEXT(\"{module.Name}\"), {{}} }},");
					}
				}
				content.Add("");
				content.Add("\tstatic constexpr FCompiledInModuleDependencies GCompiledInModuleDependencies[] =");
				content.Add("\t{");
				content.AddRange(entries);
				content.Add("\t};");
				content.Add("");
				content.Add("\tstatic const FCompiledInModuleDependencies::FRegistrar GCompiledInModuleDependenciesRegistrar(GCompiledInModuleDependencies);");
				content.Add("}");

				projectsModule.Rules.FilesToGenerate["CompiledInModuleDependencies.gen.cpp"] = content;
			}
		}

		/// <summary>
		/// Rules files of the targets in ModuleSourceHashTargets and their modules, added to the makefile so a change to those targets' module graphs is picked up
		/// </summary>
		readonly HashSet<FileReference> _moduleSourceHashRulesFiles = [];

		/// <summary>
		/// Marks the modules that register a source hash, for <see cref="TargetRules.bWriteModuleSourceHashes"/> and <see cref="TargetRules.ModuleSourceHashTargets"/>
		/// </summary>
		/// <remarks>
		/// The targets in ModuleSourceHashTargets are set up from their rules, so the selection is independent of their build state. A module
		/// they contain is hashed with their bForceIncludeTestsFolder for it, so both sides hash the files that target compiles; if they disagree,
		/// the first target listed wins and a warning is logged.
		/// </remarks>
		/// <param name="logger">Logger for output</param>
		void SelectModuleSourceHashModules(ILogger logger)
		{
			Dictionary<string, (bool IncludesTests, string TargetName)> otherTargetModuleIncludesTests = [];
			foreach (string targetName in Rules.ModuleSourceHashTargets)
			{
				// An installed engine ships without most programs' sources, and the modules they share with this target are precompiled, which
				// get no hash anyway
				if (Unreal.IsEngineInstalled() && RulesAssembly.GetTargetFileName(targetName) == null)
				{
					logger.LogDebug("Not hashing modules for {Target}, which this installed engine has no rules for", targetName);
					continue;
				}

				UEBuildTarget otherTarget = Create(new TargetDescriptor(ProjectFile, targetName, Platform, UnrealTargetConfiguration.Development, Architectures, null), logger);
				// The same rules files this target's own makefile tracks for itself, platform extensions included
				_moduleSourceHashRulesFiles.Add(otherTarget.TargetRulesFile);
				_moduleSourceHashRulesFiles.Add(otherTarget.Rules.TargetSourceFile);
				Rules.ConfigValueTracker.Merge(otherTarget.Rules.ConfigValueTracker);
				foreach (UEBuildModuleCPP module in otherTarget.Binaries.SelectMany(x => x.Modules).OfType<UEBuildModuleCPP>())
				{
					bool includesTests = module.Rules.bForceIncludeTestsFolder;
					if (!otherTargetModuleIncludesTests.TryAdd(module.Name, (includesTests, targetName)) && otherTargetModuleIncludesTests[module.Name].IncludesTests != includesTests)
					{
						logger.LogWarning("Module {Module} sets bForceIncludeTestsFolder differently in {FirstTarget} and {SecondTarget}; its source hash uses the first one's setting, so it can't match the second",
							module.Name, otherTargetModuleIncludesTests[module.Name].TargetName, targetName);
					}
				}
				// Every module it created, like this target's own makefile tracks: external and include-only modules' rules can add modules too
				foreach (UEBuildModule module in otherTarget._modules.Values)
				{
					_moduleSourceHashRulesFiles.Add(module.RulesFile);
					foreach (string externalDependency in module.Rules.ExternalDependencies)
					{
						_moduleSourceHashRulesFiles.Add(Path.IsPathRooted(externalDependency) ? new(externalDependency) : FileReference.Combine(module.RulesFile.Directory, externalDependency));
					}
					if (module.Rules.SubclassRules != null)
					{
						foreach (string subclassRule in module.Rules.SubclassRules)
						{
							_moduleSourceHashRulesFiles.Add(new(subclassRule));
						}
					}
				}
			}

			// Only modules in a binary are compiled, which is what finds their files; a module only referenced for its include paths isn't
			foreach (UEBuildModuleCPP module in Binaries.SelectMany(x => x.Modules).OfType<UEBuildModuleCPP>().Where(x => !x.Rules.bUsePrecompiled))
			{
				bool otherTargetHasModule = otherTargetModuleIncludesTests.TryGetValue(module.Name, out (bool IncludesTests, string) otherTarget);
				module.WriteSourceHash = Rules.bWriteModuleSourceHashes || otherTargetHasModule;
				module.SourceHashIncludesTestFiles = otherTargetHasModule ? otherTarget.IncludesTests : module.Rules.bForceIncludeTestsFolder;
			}
		}

		/// <summary>
		/// The files each module's source hash covers, for a WriteMetadata action that writes the hashes, and the prerequisites for that action
		/// </summary>
		/// <param name="makefileBuilder">Builder for the makefile, which records the list of files</param>
		/// <param name="fileToManifest">The module manifests the action writes; only the modules they list are covered</param>
		/// <param name="writesReceiptHashes">Whether the action writes the hashes to the receipt, which covers every module</param>
		/// <param name="listFile">For an action that doesn't depend on its info file, a list of the files, written even when it's empty: it changes
		/// when a file is removed or hashing is turned off, which none of the action's other prerequisites reflect. An action that depends on a
		/// stamp of its info file gets the same from the files in the info. The list starts with the hashing version, like the info, so a change to the
		/// hashing reruns the action.</param>
		/// <param name="outPrerequisites">Receives the files, plus the list</param>
		Dictionary<string, List<FileReference>> GetModuleSourceHashFiles(TargetMakefileBuilder makefileBuilder, Dictionary<FileReference, ModuleManifest> fileToManifest, bool writesReceiptHashes, FileReference? listFile, out List<FileItem> outPrerequisites)
		{
			HashSet<string> manifestModuleNames = [.. fileToManifest.Values.SelectMany(x => x.ModuleNameToFileName.Keys)];
			List<UEBuildModuleCPP> modules = [.. _modules.Values.OfType<UEBuildModuleCPP>().Where(x => x.WriteSourceHash && (writesReceiptHashes || manifestModuleNames.Contains(x.Name)))];
			outPrerequisites = [.. modules.SelectMany(x => x.SourceHashFiles)];
			if (listFile != null)
			{
				IEnumerable<string> lines = modules.OrderBy(x => x.Name, StringComparer.Ordinal).SelectMany(x => x.SourceHashFiles.Select(y => $"{x.Name}|{y.FullName}"));
				if (modules.Count > 0)
				{
					lines = lines.Prepend($"Version|{WriteMetadataMode.SourceFileHashVersion}");
				}
				outPrerequisites.Add(makefileBuilder.CreateIntermediateTextFile(listFile, lines, false));
			}
			return modules.ToDictionary(x => x.Name, x => x.SourceHashFiles.ConvertAll(y => y.Location));
		}

		/// <summary>
		/// Prepare all the module manifests for this target
		/// </summary>
		/// <returns>Dictionary mapping from filename to module manifest</returns>
		Dictionary<FileReference, ModuleManifest> PrepareModuleManifests()
		{
			Dictionary<FileReference, ModuleManifest> fileNameToModuleManifest = [];
			if (!CompileMonolithic)
			{
				// Create the receipts for each folder
				foreach (UEBuildBinary binary in Binaries)
				{
					if (binary.Type == UEBuildBinaryType.DynamicLinkLibrary)
					{
						DirectoryReference directoryName = binary.OutputFilePath.Directory;
						bool isGameBinary = binary.PrimaryModule.Rules.Context.CanBuildDebugGame;
						FileReference manifestFileName = FileReference.Combine(directoryName, ModuleManifest.GetStandardFileName(AppName, Platform, Configuration, Architectures, isGameBinary));

						ModuleManifest? manifest;
						if (!fileNameToModuleManifest.TryGetValue(manifestFileName, out manifest))
						{
							manifest = new ModuleManifest("");
							if (Platform.IsInGroup(UnrealPlatformGroup.Microsoft))
							{
								manifest.Compiler = Rules.WindowsPlatform.Compiler;
								manifest.CompilerVersion = Rules.WindowsPlatform.Environment?.CompilerVersion;
							}
							fileNameToModuleManifest.Add(manifestFileName, manifest);
						}

						foreach (UEBuildModuleCPP module in binary.Modules.OfType<UEBuildModuleCPP>())
						{
							manifest.ModuleNameToFileName[module.Name] = binary.OutputFilePath.GetFileName();
						}

						// In order to correctly lookup shared merged library dependencies at runtime, use decorated filenames
						string? GetFilenameFromLibraryName(string libraryName)
						{
							// Name the library the same way CreateDynamicLibraryForModules does, and only accept that exact file
							string libraryFilename = MakeBinaryPaths(GetOutputDirectoryForExecutable(ProjectDirectory, Rules.File), AppName + Rules.DecoratedSeparator + libraryName, Platform, Configuration,
								UEBuildBinaryType.DynamicLinkLibrary, Rules.Architectures, Rules.UndecoratedConfiguration, Rules.ExeBinariesSubFolder, ProjectFile, Rules).First().GetFileName();
							return Binaries.Any(x => x.Type == UEBuildBinaryType.DynamicLinkLibrary && x.OutputFilePath.GetFileName() == libraryFilename) ? libraryFilename : null;
						}

						foreach (string root in Rules.MergePlugins)
						{
							string? rootFilename = GetFilenameFromLibraryName(root);
							if (rootFilename != null && !manifest.LibraryDependencies.ContainsKey(rootFilename))
							{
								manifest.LibraryDependencies.Add(rootFilename, []);
							}
						}

						foreach (KeyValuePair<string, IEnumerable<string>> sharedGroupRule in Rules.MergePluginsShared)
						{
							string? sharedFilename = GetFilenameFromLibraryName(sharedGroupRule.Key);
							foreach (string root in sharedGroupRule.Value)
							{
								string? rootFilename = GetFilenameFromLibraryName(root);
								if (sharedFilename != null && rootFilename != null && manifest.LibraryDependencies.TryGetValue(rootFilename, out HashSet<string>? value))
								{
									value.Add(sharedFilename);
								}
							}
						}
					}
				}
			}
			return fileNameToModuleManifest;
		}

		Dictionary<FileReference, LoadOrderManifest> PrepareLoadOrderManifests(ILogger logger)
		{
			Dictionary<FileReference, LoadOrderManifest> fileNameToManifest = [];

			UEBuildPlatform buildPlatform = UEBuildPlatform.GetBuildPlatform(Platform);

			if (!CompileMonolithic && buildPlatform.RequiresLoadOrderManifest(Rules))
			{
				string manifestFileName = LoadOrderManifest.GetStandardFileName(AppName, Platform, Configuration, Architectures);

				// Create a map module->binary for all primary modules.
				Dictionary<UEBuildModule, UEBuildBinary> primaryModules =
					Binaries
						.Where(x => x.Type == UEBuildBinaryType.DynamicLinkLibrary)
						.ToDictionary(x => x.PrimaryModule as UEBuildModule, x => x);

				List<Tuple<UEBuildModule, UEBuildModule>> dependencies = [];

				// Gather information about all dependencies between primary modules (binaries). Where several modules share a binary,
				// every one of them contributes its dependencies to the binary's primary module.
				foreach (UEBuildBinary binary in Binaries.Where(x => x.Type == UEBuildBinaryType.DynamicLinkLibrary))
				{
					UEBuildModule primaryModule = binary.PrimaryModule;
					foreach (UEBuildModule module in binary.Modules.OfType<UEBuildModuleCPP>())
					{
						// Combine Private and Public dependencies and add a graph edge for each that resolves to a primary module of
						// another binary i.e. we care only about dependencies between binaries.
						// We remove Circular dependencies because we need to have a directed acyclic graph to be able to sort it.
						// The convention seems to be that if we have
						//     A -> B and B -> A (Circular: B)
						// B -> A is considered secondary i.e. less important and we choose to remove this one.
						// The circular list names the declared dependency, so it has to be tested before mapping to the owning binary.
						(module.PrivateDependencyModules ?? [])
							.Union(module.PublicDependencyModules ?? [])
							.Where(x => !module.Rules.CircularlyReferencedDependentModules.Contains(x.Name))
							.Select(x => (x.Binary != null && x.Binary.Type == UEBuildBinaryType.DynamicLinkLibrary) ? (UEBuildModule)x.Binary.PrimaryModule : x)
							.Where(x => x != primaryModule && primaryModules.ContainsKey(x))
							.ToList()
							.ForEach(x => dependencies.Add(new Tuple<UEBuildModule, UEBuildModule>(x, primaryModule)));
					}
				}

				// Sort the dependencies to generate a sequence of libraries to load respecting all the given dependencies.
				TopologicalSorter<UEBuildModule> sorter = new([.. dependencies.Distinct()]);
				sorter.CycleHandling = TopologicalSorter<UEBuildModule>.CycleMode.BreakWithInfo;
				sorter.Logger = logger;
				sorter.NodeToString = module => module.Name;

				if (!sorter.Sort())
				{
					logger.LogError("Failed to generate {ManifestFileName}: Couldn't sort dynamic modules in a way that would respect all dependencies (probably circular dependencies)", manifestFileName);

					return fileNameToManifest;
				}

				// Create the load order manifest and fill the list of all binaries.
				LoadOrderManifest manifest = new();

				foreach (UEBuildModule module in sorter.GetResult())
				{
					UEBuildBinary? binary;

					primaryModules.TryGetValue(module, out binary);

					manifest.Libraries.Add(
						Path.GetRelativePath(GetExecutableDir().ToString(), binary!.OutputFilePath.ToString()).Replace(Path.DirectorySeparatorChar, '/')
						);
				}

				FileReference manifestPath = FileReference.Combine(GetExecutableDir(), manifestFileName);

				fileNameToManifest.Add(manifestPath, manifest);
			}
			return fileNameToManifest;
		}

		/// <summary>
		/// Prepare all the receipts this target (all the .target and .modules files). See the VersionManifest class for an explanation of what these files are.
		/// </summary>
		/// <param name="toolChain">The toolchain used to build the target</param>
		/// <param name="buildProducts">Artifacts from the build</param>
		/// <param name="runtimeDependencies">Output runtime dependencies</param>
		TargetReceipt PrepareReceipt(UEToolChain toolChain, List<KeyValuePair<FileReference, BuildProductType>> buildProducts, List<RuntimeDependency> runtimeDependencies)
		{
			// Read the version file
			BuildVersion? version;
			if (!BuildVersion.TryRead(BuildVersion.GetDefaultFileName(), out version))
			{
				version = new BuildVersion();
			}

			// Create a unique identifier for this build which can be used to identify modules which are compatible. It's fine to share this between runs with the same makefile.
			// By default we leave it blank when compiling a subset of modules (for hot reload, etc...), otherwise it won't match anything else. When writing to a directory
			// that already contains a manifest, we'll reuse the build id that's already in there (see below).
			if (String.IsNullOrEmpty(version.BuildId))
			{
				if (Rules.bFormalBuild)
				{
					// If this is a formal build, we can just the compatible changelist as the unique id.
					version.BuildId = String.Format("{0}", version.EffectiveCompatibleChangelist);
				}
				else if (Rules.bReplaceModuleManifests)
				{
					// The engine only reads manifests whose build id matches the main manifest's, so a new id hides any manifest of
					// this target that the build no longer writes.
					version.BuildId = Guid.NewGuid().ToString();
				}
			}

			// If this is an installed engine build, clear the promoted flag on the output binaries. This will ensure we will rebuild them.
			if (version.IsPromotedBuild && Unreal.IsEngineInstalled())
			{
				version.IsPromotedBuild = false;
			}

			// Create the receipt
			TargetReceipt receipt = new(ProjectFile, TargetName, TargetType, Platform, Configuration, version, Architectures, Rules.IsTestTarget, Rules.DefaultBuildSettings, Rules.BuildEnvironment);

			if (Platform.IsInGroup(UnrealPlatformGroup.Microsoft))
			{
				receipt.Compiler = Rules.WindowsPlatform.Compiler;
				receipt.CompilerVersion = Rules.WindowsPlatform.Environment?.CompilerVersion;
			}

			if (buildProducts.Count == 0 && runtimeDependencies.Count == 0)
			{
				return receipt;
			}

			if (!Rules.bShouldCompileAsDLL)
			{
				// Set the launch executable if there is one
				foreach (KeyValuePair<FileReference, BuildProductType> pair in buildProducts)
				{
					if (pair.Value == BuildProductType.Executable)
					{
						if (System.IO.Path.GetFileNameWithoutExtension(pair.Key.FullName).EndsWith("-Cmd", System.StringComparison.Ordinal) && receipt.LaunchCmd == null)
						{
							receipt.LaunchCmd = pair.Key;
						}
						else if (receipt.Launch == null)
						{
							receipt.Launch = pair.Key;
						}

						if (receipt.Launch != null && receipt.LaunchCmd != null)
						{
							break;
						}
					}
				}
			}
			else
			{
				receipt.AdditionalProperties.Add(new ReceiptProperty("CompileAsDll", "true"));
			}

			// Find all the build products and modules from this binary
			foreach (KeyValuePair<FileReference, BuildProductType> buildProductPair in buildProducts)
			{
				if (buildProductPair.Value != BuildProductType.BuildResource)
				{
					receipt.AddBuildProduct(buildProductPair.Key, buildProductPair.Value);
				}
			}

			// Add the project file
			if (ProjectFile != null)
			{
				receipt.RuntimeDependencies.Add(ProjectFile, StagedFileType.UFS);
			}

			// Add the descriptors for all enabled plugins
			List<UEBuildPlugin>? runtimeDependencyPluginsList = Rules.bRuntimeDependenciesComeFromBuildPlugins ? BuildPlugins : EnabledPlugins;
			foreach (UEBuildPlugin enabledPlugin in runtimeDependencyPluginsList!)
			{
				if (enabledPlugin.DescriptorNeededAtRuntime || enabledPlugin.DescriptorReferencedExplicitly)
				{
					receipt.RuntimeDependencies.Add(enabledPlugin.File, StagedFileType.UFS);

					// Only add child plugins that are named for the current Platform or Groups that it's part of
					if (enabledPlugin.ChildFiles.Count > 0)
					{
						List<string> validFileNames = [enabledPlugin.Name + "_" + Platform.ToString()];

						foreach (UnrealPlatformGroup group in UnrealPlatformGroup.GetValidGroups())
						{
							if (UEBuildPlatform.IsPlatformInGroup(Platform, group))
							{
								validFileNames.Add(enabledPlugin.Name + "_" + group.ToString());
							}
						}

						foreach (FileReference childFile in enabledPlugin.ChildFiles)
						{
							if (validFileNames.Contains(childFile.GetFileNameWithoutExtension(), StringComparer.InvariantCultureIgnoreCase))
							{
								receipt.RuntimeDependencies.Add(childFile, StagedFileType.UFS);
							}
						}
					}
				}
			}

			// Add all the other runtime dependencies
			HashSet<FileReference> uniqueRuntimeDependencyFiles = [];
			foreach (RuntimeDependency runtimeDependency in runtimeDependencies)
			{
				if (uniqueRuntimeDependencyFiles.Add(runtimeDependency.Path))
				{
					receipt.RuntimeDependencies.Add(runtimeDependency);
				}
			}

			// Add Rules-enabled and disabled plugins
			foreach (string enabledPluginName in Rules.EnablePlugins)
			{
				receipt.PluginNameToEnabledState[enabledPluginName] = true;
			}
			foreach (string disabledPluginName in Rules.DisablePlugins)
			{
				receipt.PluginNameToEnabledState[disabledPluginName] = false;
			}

			// Add all the build plugin names
			foreach (UEBuildPlugin plugin in BuildPlugins!)
			{
				receipt.BuildPlugins.Add(plugin.Name);
			}

			if (!Rules.bAllowEnginePluginsEnabledByDefault)
			{
				receipt.AdditionalProperties.Add(new ReceiptProperty("bAllowEnginePluginsEnabledByDefault", "false"));
			}

			// Find all the modules which are part of this target
			HashSet<UEBuildModule> uniqueLinkedModules = [];
			foreach (UEBuildBinary binary in Binaries)
			{
				foreach (UEBuildModule module in binary.Modules)
				{
					if (uniqueLinkedModules.Add(module))
					{
						receipt.AdditionalProperties.AddRange(module.Rules.AdditionalPropertiesForReceipt.Inner);
					}
				}
			}

			// add the SDK used by the tool chain
			receipt.AdditionalProperties.Add(new ReceiptProperty("SDK", toolChain.GetSDKVersion()));

			if (!String.IsNullOrEmpty(Rules.CustomConfig))
			{
				// Pass through the custom config string
				receipt.AdditionalProperties.Add(new ReceiptProperty("CustomConfig", Rules.CustomConfig));
			}

			toolChain.ModifyTargetReceipt(Rules, receipt);

			return receipt;
		}

		/// <summary>
		/// Writes out a partial <see cref="TargetReceipt"/>. This contains a minimal set of properties.
		/// </summary>
		/// <param name="descriptor">The target descriptor to use in target receipt construction.</param>
		/// <param name="rulesObject">The target rules to use in target receipt construction.</param>
		/// <param name="rulesAssembly">The rules assembly to use in target receipt construction.</param>
		/// <param name="logger">Logger for error and info emission.</param>
		/// <remarks>This should be used to emit minimal target data in failure circumstances.</remarks>
		static TargetReceipt? PrepareAndWritePartialReceipt(TargetDescriptor descriptor, TargetRules rulesObject, RulesAssembly rulesAssembly, ILogger logger)
		{
			try
			{
				UEBuildTarget incompleteTarget = new(descriptor, new ReadOnlyTargetRules(rulesObject), rulesAssembly);
				UEToolChain targetToolChain = incompleteTarget.CreateToolchain(incompleteTarget.Platform, logger);
				TargetReceipt incompleteTargetReceipt = incompleteTarget.PrepareReceipt(targetToolChain, [], []);

				if (incompleteTargetReceipt != null)
				{
					FileReference receipt = incompleteTarget.ReceiptFileName;
					DirectoryReference.CreateDirectory(receipt.Directory);
					incompleteTargetReceipt.Write(receipt);

					logger.LogInformation("Wrote partial receipt to {ReceiptPath}", receipt);
				}

				return incompleteTargetReceipt;
			}
			catch (Exception innerEx)
			{
				logger.LogWarning("Failed to write partial receipt for target {Descriptor}: {Message}", descriptor.Name, innerEx.Message);
				logger.LogDebug("{InnerException}", innerEx);

				return null;
			}
		}

		/// <summary>
		/// Gathers dependency modules for given binaries list.
		/// </summary>
		/// <param name="binaries">Binaries list.</param>
		/// <returns>Dependency modules set.</returns>
		static HashSet<UEBuildModuleCPP> GatherDependencyModules(List<UEBuildBinary> binaries)
		{
			ConcurrentBag<UEBuildModuleCPP> bag = [];
			Parallel2.ForEach(binaries, binary =>
			{
				IEnumerable<UEBuildModule> dependencyModules = binary.GetAllDependencyModules(includeDynamicallyLoaded: false, forceCircular: false);
				foreach (UEBuildModuleCPP module in dependencyModules.OfType<UEBuildModuleCPP>())
				{
					if (module.Binary != null)
					{
						bag.Add(module);
					}
				}
			});
			return [.. bag];
		}

		/// <summary>
		/// Creates a global compile environment suitable for generating project files.
		/// </summary>
		/// <returns>New compile environment</returns>
		public CppCompileEnvironment CreateCompileEnvironmentForProjectFiles(ILogger logger, NullActionGraphBuilder? builder = null)
		{
			return TargetCompileEnvironments.CreateGlobalEnvironment(this, builder, TargetGlobalEnvironmentOptions.ForProjectFiles(this), logger).CompileEnvironment;
		}

		/// <summary>
		/// Builds the target, appending list of output files and returns building result.
		/// </summary>
		public async Task<TargetMakefile> BuildAsync(BuildConfiguration buildConfiguration, ISourceFileWorkingSet workingSet, TargetDescriptor targetDescriptor, ILogger logger, bool initOnly = false)
		{
			await Task.CompletedTask;
			(TargetMakefile makefile, Task? uhtTimestampTask) = BuildMakefile(buildConfiguration, workingSet, targetDescriptor, logger, initOnly);
			if (uhtTimestampTask is not null)
			{
				await uhtTimestampTask;
			}
			return makefile;

		}

		public (TargetMakefile, Task?) BuildMakefile(BuildConfiguration buildConfiguration, ISourceFileWorkingSet workingSet, TargetDescriptor targetDescriptor, ILogger logger, bool initOnly = false)
		{
			SourceFileMetadataCache cache = SourceFileMetadataCache.CreateHierarchy(ProjectFile, logger);
			BuildContext context = BuildMakefile1(buildConfiguration, targetDescriptor, logger, cache);

			// UHT mode uses this to create the makefile at least to the point where UHT would have valid manifest information
			if (initOnly)
			{
				return (context._makefile, null);
			}

			CodeGenContext codeGenContext = new()
			{
				_descriptor = targetDescriptor,
				_makefile = context._makefile,
				_targetName = TargetName,
				_generateHeaderFuncs = context._generateHeaderFuncs,
				_precompile = false,
			};

			RunCodeGen(buildConfiguration, [codeGenContext], logger);

			BuildMakefile2(workingSet, logger, context, new(false, true));

			codeGenContext._uhtRun?.Wait();
			codeGenContext._vniRun?.Wait();

			return (context._makefile, codeGenContext._uhtTimestamp);
		}

		internal struct GenerateHeaderFunc
		{
			internal DirectoryReference _dir;
			internal Action<ILogger, DirectoryReference> _func;
		}

		internal class BuildContext
		{
			internal required SourceFileMetadataCache _metadataCache;
			internal required TargetDescriptor _descriptor;
			internal required TargetMakefile _makefile;
			internal required List<UEBuildBinary> _originalBinaries;
			internal required HashSet<UEBuildModuleCPP> _modulesToGenerateHeadersFor;
			internal required CppCompileEnvironment _globalCompileEnvironment;
			internal required UEToolChain _targetToolChain;
			internal required LinkEnvironment _globalLinkEnvironment;
			internal required List<GenerateHeaderFunc> _generateHeaderFuncs;
		}

		internal BuildContext BuildMakefile1(BuildConfiguration buildConfiguration, TargetDescriptor targetDescriptor, ILogger logger, SourceFileMetadataCache metadataCache)
		{
			CppConfiguration cppConfiguration = GetCppConfiguration(Configuration);
			CppCompileEnvironment globalCompileEnvironment = new(Platform, cppConfiguration, Architectures, metadataCache);
			LinkEnvironment globalLinkEnvironment = new(globalCompileEnvironment.Platform, globalCompileEnvironment.Configuration, globalCompileEnvironment.Architectures);

			UEToolChain targetToolChain = CreateToolchain(Platform, logger);
			targetToolChain.SetEnvironmentVariables();
			SetupGlobalEnvironment(targetToolChain, globalCompileEnvironment, globalLinkEnvironment);

			// Save off the original list of binaries. We'll use this to figure out which PCHs to create later, to avoid switching PCHs when compiling single modules.
			List<UEBuildBinary> originalBinaries = Binaries;

			// For installed builds, filter out all the binaries that aren't in mods
			if (Unreal.IsProjectInstalled())
			{
				List<DirectoryReference> modDirectories = [.. EnabledPlugins!.Where(x => x.Type == PluginType.Mod).Select(x => x.Directory)];

				List<UEBuildBinary> filteredBinaries = [];
				foreach (UEBuildBinary dllBinary in Binaries)
				{
					if (modDirectories.Any(x => dllBinary.OutputFilePath.IsUnderDirectory(x)))
					{
						filteredBinaries.Add(dllBinary);
					}
				}
				Binaries = filteredBinaries;

				if (Binaries.Count == 0)
				{
					throw new BuildException("No modules found to build. All requested binaries were already part of the installed data.");
				}
			}

			// Targets created in project-generation mode skip the UBT plugins, but UHT needs the specifiers they define
			if (Rules.bGenerateProjectFiles)
			{
				BuildUbtPlugins(logger);
			}

			// Create the makefile
			string externalMetadata = UEBuildPlatform.GetBuildPlatform(Platform).GetExternalBuildMetadata(ProjectFile);
			TargetMakefile makefile = new(externalMetadata, Binaries[0].OutputFilePaths[0], ReceiptFileName,
				ProjectIntermediateDirectory, ProjectIntermediateDirectoryNoArch, TargetType,
				Rules.ConfigValueTracker, DeployAfterCompile, UbtPlugins?.ToArray(), EnabledUbtPlugins?.ToArray(),
				EnabledUhtPlugins?.ToArray());
			makefile.IsTestTarget = Rules.IsTestTarget;
			makefile.GenerateProjectFiles = Rules.bGenerateProjectFiles;
			makefile.ProjectFile = ProjectFile;

			// Get diagnostic info to be printed before each build
			targetToolChain.GetVersionInfo(makefile.Diagnostics);
			Rules.GetBuildSettingsInfo(makefile.Diagnostics);

			// Mark dependencies to other target rules files, as they can be referenced by this makefile
			makefile.InternalDependencies.UnionWith(Rules.TargetFiles.Select(x => FileItem.GetItemByFileReference(x)));

			// Get any pre-build targets.
			makefile.PreBuildTargets = [.. Rules.PreBuildTargets];

			// Setup the hot reload module list
			makefile.HotReloadModuleNames = GetHotReloadModuleNames(targetDescriptor);

			// If we're compiling monolithic, make sure the executable knows about all referenced modules
			if (ShouldCompileMonolithic())
			{
				UEBuildBinary executableBinary = Binaries[0];

				// Add all the modules that the executable depends on. Plugins will be already included in this list.
				IEnumerable<UEBuildModule> allReferencedModules = executableBinary.GetAllDependencyModules(includeDynamicallyLoaded: true, forceCircular: true);
				foreach (UEBuildModule curModule in allReferencedModules)
				{
					if (curModule.Binary == null || curModule.Binary == executableBinary || curModule.Binary.Type == UEBuildBinaryType.StaticLibrary)
					{
						executableBinary.AddModule(curModule);
					}
				}
			}

			// On Mac and Linux we have actions that should be executed after all the binaries are created
			targetToolChain.SetupBundleDependencies(Rules, Binaries, TargetName);

			// Gather modules we might want to generate headers for
			HashSet<UEBuildModuleCPP> modulesToGenerateHeadersFor = GatherDependencyModules([.. originalBinaries]);

			// Cache module dependencies for StableTopologicalSort
			UEBuildModule.CacheDependenciesForStableTopologicalSort(modulesToGenerateHeadersFor);

			// Prepare cached data for UHT header generation
			using (UbtTracer.StartActiveSpan("UHTExecution.SetupUObjectModules()"))
			{
				UHTExecution.SetupUObjectModules(
					modulesToGenerateHeadersFor,
					Rules.Platform,
					ProjectDescriptor,
					makefile.UObjectModules,
					makefile.UObjectModuleHeaders,
					makefile.ExecutableFile.Directory,
					Rules.GeneratedCodeVersion,
					metadataCache);
			}

			if (Rules.NativePointerMemberBehaviorOverride != null)
			{
				makefile.UHTAdditionalArguments =
				[
					$"-ini:Engine:[UnrealHeaderTool]:EngineNativePointerMemberBehavior={Rules.NativePointerMemberBehaviorOverride}",
					$"-ini:Engine:[UnrealHeaderTool]:EnginePluginNativePointerMemberBehavior={Rules.NativePointerMemberBehaviorOverride}",
					$"-ini:Engine:[UnrealHeaderTool]:NonEngineNativePointerMemberBehavior={Rules.NativePointerMemberBehaviorOverride}",
				];
			}

			if (Rules.bEnableConstInitUObject)
			{
				makefile.UHTTargetSettings.CompiledInObjectFormat = UhtCompiledInObjectFormat.ConstInit;
				// Generate max name/value pairs for UENUMs in the compiled-in data
				makefile.UHTTargetSettings.GenerateEnumMaxValues = true;
			}

			makefile.UHTTargetSettings.WithEditor = WithEditor;
			// The configurations of a target share their generated code. Some programs without the engine only have editor-only data in some
			// configurations, so the generated code of such programs always has it, inside #if WITH_EDITORONLY_DATA.
			makefile.UHTTargetSettings.WithEditorOnlyData = Rules.bBuildWithEditorOnlyData || (Rules.Type == TargetType.Program && !Rules.bCompileAgainstEngine);

			bool enabledUHTInputCache = buildConfiguration.EnableUHTInputCache || Unreal.IsBuildMachine();
			makefile.UHTTargetSettings.EnableInputCacheRead = enabledUHTInputCache && !buildConfiguration.ForceHeaderGeneration;
			makefile.UHTTargetSettings.EnableInputCacheWrite = enabledUHTInputCache;
			makefile.UHTTargetSettings.EnableOutputCache = buildConfiguration.EnableUHTOutputCache || Unreal.IsBuildMachine();

			using (UbtTracer.StartActiveSpan("VNIModules"))
			{
				VNIExecution.SetupVNIModules(modulesToGenerateHeadersFor, out makefile.VNIModules);

				// Copy Verse BPVM usage flag
				makefile.UseVerseBPVM = Rules.bUseVerseBPVM;
			}

			// Collect generate header funcs
			List<GenerateHeaderFunc> generateHeaderFuncs = [];
			foreach (UEBuildModuleCPP module in _modules.Values.OfType<UEBuildModuleCPP>())
			{
				foreach ((string subdirectory, Action<ILogger, DirectoryReference> func) in module.Rules.GenerateHeaderFuncs)
				{
					DirectoryReference genDirectory = DirectoryReference.Combine(module.GeneratedCodeDirectory!, subdirectory);
					generateHeaderFuncs.Add(new() { _dir = genDirectory, _func = func });
				}
			}

			return new BuildContext()
			{
				_metadataCache = metadataCache,
				_descriptor = targetDescriptor,
				_makefile = makefile,
				_originalBinaries = originalBinaries,
				_modulesToGenerateHeadersFor = modulesToGenerateHeadersFor,
				_globalCompileEnvironment = globalCompileEnvironment,
				_targetToolChain = targetToolChain,
				_globalLinkEnvironment = globalLinkEnvironment,
				_generateHeaderFuncs = generateHeaderFuncs,
			};
		}

		internal class CodeGenContext
		{
			internal required TargetDescriptor _descriptor;
			internal required TargetMakefile _makefile;
			internal required string _targetName;
			internal required List<GenerateHeaderFunc> _generateHeaderFuncs;
			internal required bool _precompile;

			/// <summary>
			/// Span covering all the work for this target. Code gen runs on a thread that has no relation to
			/// the target, so the span it should be traced under has to be passed in rather than picked up
			/// from the current span.
			/// </summary>
			internal TelemetrySpan? _codeGenSpan;

			internal Task? _uhtRun;
			internal Task? _uhtTimestamp;
			internal Task? _vniRun;
		}

		/// <summary>
		/// Releases of the code gen mutexes that this process has scheduled, by mutex name
		/// </summary>
		private static readonly ConcurrentDictionary<string, Task> s_codeGenMutexReleases = [];

		/// <summary>
		/// Gets the platform and app name that the generated code folders of a makefile are named after, which name the mutex held while generating that code
		/// </summary>
		/// <param name="makefile">The makefile</param>
		/// <returns>The platform folder and app name, or null if the makefile has no UObject or VNI modules</returns>
		internal static (string Platform, string AppName)? GetCodeGenMutexKey(TargetMakefile makefile)
		{
			// The platform and app name of any module cover all generated code folders of the makefile
			DirectoryReference? moduleDirectory = makefile.UObjectModules.FirstOrDefault()?.GeneratedCodeDirectory.Location ?? makefile.VNIModules.FirstOrDefault()?.GeneratedCodeDirectory.Location;
			return moduleDirectory is null ? null : GetCodeGenMutexKey(moduleDirectory);
		}

		/// <summary>
		/// Gets the platform and app name that the generated code folders of a UHT manifest are named after, which name the mutex held while generating that code
		/// </summary>
		/// <param name="manifest">The manifest</param>
		/// <returns>The platform folder and app name, or null if the manifest has no modules or its first module writes outside every app's generated code folders</returns>
		internal static (string Platform, string AppName)? GetCodeGenMutexKey(UHTManifest manifest)
			=> manifest.Modules.FirstOrDefault()?.OutputDirectory is { Length: > 0 } outputDirectory ? GetCodeGenMutexKey(new DirectoryReference(outputDirectory)) : null;

		/// <summary>
		/// Gets the platform and app name that a module's generated code folder is named after, which name the mutex held while generating that code
		/// </summary>
		/// <param name="moduleDirectory">Generated code folder of a module, such as Intermediate/Build/Win64/UnrealEditor/Inc/Engine/UHT</param>
		/// <returns>The platform folder and app name, or null if the folder isn't inside an app's generated code folders</returns>
		private static (string Platform, string AppName)? GetCodeGenMutexKey(DirectoryReference moduleDirectory)
		{
			// Every module generates code in <base>/Intermediate/[External/]Build/<Platform>/<AppName>/Inc/[<BinariesSubFolder>/]<Module>/<UHT or VNI>
			for (DirectoryReference? directory = moduleDirectory.ParentDirectory?.ParentDirectory; directory != null; directory = directory.ParentDirectory)
			{
				if (directory.GetDirectoryName().Equals("Inc", StringComparison.OrdinalIgnoreCase) && directory.ParentDirectory is { ParentDirectory: { } platformDirectory } appDirectory)
				{
					return (platformDirectory.GetDirectoryName(), appDirectory.GetDirectoryName());
				}
			}
			return null;
		}

		/// <summary>
		/// Gets the name of the mutex held while generating code for an app
		/// </summary>
		/// <param name="codeGenKey">Platform folder and app name that the code is generated for</param>
		/// <returns>The mutex name</returns>
		private static string GetCodeGenMutexName((string Platform, string AppName) codeGenKey)
			=> GlobalSingleInstanceMutex.GetUniqueMutexForPath($"UnrealBuildTool_CodeGen_{codeGenKey.Platform}_{codeGenKey.AppName}", Unreal.RootDirectory);

		/// <summary>
		/// Acquires the mutex held while generating code for an app, waiting for any other process that holds it
		/// </summary>
		/// <param name="codeGenKey">Platform folder and app name that the code is generated for</param>
		/// <param name="logger">Logger for output</param>
		/// <returns>The acquired mutex</returns>
		internal static IDisposable AcquireCodeGenMutex((string Platform, string AppName) codeGenKey, ILogger logger)
			=> AcquireCodeGenMutex(GetCodeGenMutexName(codeGenKey), codeGenKey, logger);

		/// <summary>
		/// Acquires the mutex held while generating code for an app, after this process has released it
		/// </summary>
		/// <param name="mutexName">Name of the mutex</param>
		/// <param name="codeGenKey">Platform folder and app name that the code is generated for</param>
		/// <param name="logger">Logger for output</param>
		/// <returns>The acquired mutex</returns>
		private static IDisposable AcquireCodeGenMutex(string mutexName, (string Platform, string AppName) codeGenKey, ILogger logger)
		{
			if (s_codeGenMutexReleases.TryRemove(mutexName, out Task? release))
			{
				release.Wait();
			}
			if (!SingleInstanceMutex.TryAcquire(mutexName, out IDisposable? mutex))
			{
				logger.LogInformation("Waiting for another UnrealBuildTool process to generate code for {AppName} {Platform}", codeGenKey.AppName, codeGenKey.Platform);
				mutex = SingleInstanceMutex.Acquire(mutexName);
			}
			return mutex;
		}

		/// <summary>
		/// Runs the code generation of the given targets, holding a mutex for each app until its code generation has finished
		/// </summary>
		/// <param name="buildConfiguration">The build configuration</param>
		/// <param name="contexts">Code gen contexts of the targets</param>
		/// <param name="logger">Logger for output</param>
		internal static void RunCodeGen(BuildConfiguration buildConfiguration, List<CodeGenContext> contexts, ILogger logger)
		{
			Dictionary<string, (IDisposable Mutex, List<Task> Work)> codeGenMutexes = [];
			try
			{
				RunCodeGenContexts(buildConfiguration, contexts, codeGenMutexes, logger);
			}
			finally
			{
				foreach ((string mutexName, (IDisposable mutex, List<Task> work)) in codeGenMutexes)
				{
					s_codeGenMutexReleases[mutexName] = Task.WhenAll(work).ContinueWith(_ => mutex.Dispose(), TaskScheduler.Default);
				}
			}
		}

		/// <summary>
		/// Runs the code generation of the given targets
		/// </summary>
		/// <param name="buildConfiguration">The build configuration</param>
		/// <param name="contexts">Code gen contexts of the targets</param>
		/// <param name="codeGenMutexes">Code gen mutexes acquired by this run, by name, with the code gen tasks to finish before each is released</param>
		/// <param name="logger">Logger for output</param>
		private static void RunCodeGenContexts(BuildConfiguration buildConfiguration, List<CodeGenContext> contexts, Dictionary<string, (IDisposable Mutex, List<Task> Work)> codeGenMutexes, ILogger logger)
		{
			if (contexts.Count == 0)
			{
				return;
			}

			CodeGenContext? lastRunContext = null;
			Dictionary<string, UHTModuleInfo>? lastRunUObjectModules = null;

			string GetTargetName(TargetDescriptor desc) => $"{desc.Name}-{desc.Platform}-{desc.Configuration}";

			Dictionary<CodeGenContext, string> contextMutexNames = [];
			SortedDictionary<string, (string Platform, string AppName)> codeGenKeys = new(StringComparer.Ordinal);
			foreach (CodeGenContext context in contexts)
			{
				if (GetCodeGenMutexKey(context._makefile) is { } codeGenKey)
				{
					string mutexName = GetCodeGenMutexName(codeGenKey);
					contextMutexNames.Add(context, mutexName);
					codeGenKeys.TryAdd(mutexName, codeGenKey);
				}
			}

			// Processes that need more than one of these mutexes take them in the same order, so they cannot deadlock
			foreach ((string mutexName, (string Platform, string AppName) codeGenKey) in codeGenKeys)
			{
				codeGenMutexes.Add(mutexName, (AcquireCodeGenMutex(mutexName, codeGenKey, logger), []));
			}

			foreach (CodeGenContext context in contexts)
			{
				// Trace this target's code gen under the target it belongs to. The tasks started below capture
				// the current span when they are created, so this also parents the spans they produce while
				// running asynchronously.
				using CurrentSpanScope spanScope = CurrentSpanScope.MakeCurrent(context._codeGenSpan);

				TargetMakefile makefile = context._makefile;

				contextMutexNames.TryGetValue(context, out string? mutexName);

				foreach (GenerateHeaderFunc entry in context._generateHeaderFuncs)
				{
					DirectoryReference.CreateDirectory(entry._dir);
					entry._func(logger, entry._dir);
				}

				if (lastRunContext != null)
				{
					bool rerunCodeGen = false;

					if (context._targetName != lastRunContext._targetName)
					{
						logger.LogDebug("Different targetname!.. will rerun code gen!");
						rerunCodeGen = true;
					}

					if (!rerunCodeGen)
					{
						lastRunUObjectModules ??= lastRunContext._makefile.UObjectModules.ToDictionary(k => k.ModuleName, k => k);

						foreach (UHTModuleInfo module in makefile.UObjectModules)
						{
							if (lastRunUObjectModules.TryGetValue(module.ModuleName, out UHTModuleInfo? lastModule))
							{
								int CountHeaders(UHTModuleInfo info) => info.PublicUObjectClassesHeaders.Count + info.PublicUObjectHeaders.Count + info.InternalUObjectHeaders.Count + info.PrivateUObjectHeaders.Count + info.VerseFiles.Count;
								if (CountHeaders(module) != CountHeaders(lastModule))
								{
									logger.LogDebug(
										"Target {CurrentTarget} module {Module} has a different number of headers than previous target {PreviousTarget}, will rerun code gen",
										GetTargetName(context._descriptor),
										module.ModuleName,
										GetTargetName(lastRunContext._descriptor));
									rerunCodeGen = true;
									break;
								}
							}
							else
							{
								logger.LogDebug(
									"Target {CurrentTarget} has uht module {Module} that previous target {PreviousTarget} did not have, will rerun code gen",
									GetTargetName(context._descriptor),
									module.ModuleName,
									GetTargetName(lastRunContext._descriptor));
								rerunCodeGen = true;
								break;
							}
						}
					}

					if (!rerunCodeGen)
					{
						HashSet<string>? lastRunVNIModules = [.. lastRunContext._makefile.VNIModules.Select(m => m.ModuleName)];

						foreach (VNIModuleInfo module in makefile.VNIModules)
						{
							if (!lastRunVNIModules.Contains(module.ModuleName))
							{
								logger.LogDebug(
									"Target {CurrentTarget} has vni modules that previous target {PreviousTarget} did not have, will rerun code gen",
									GetTargetName(context._descriptor),
									GetTargetName(lastRunContext._descriptor));
								rerunCodeGen = true;
								break;
							}
						}
					}

					if (!rerunCodeGen)
					{
						continue;
					}
				}

				// This should be very rare to rerun code gen.. can be reproed with having for example both these being built in one go:
				// -Target="UnrealGame Win64 Development"
				// -Target="UnrealGame Win64 DebugGame -allmodules"

				if (lastRunContext != null)
				{
					lastRunContext._uhtRun?.Wait();
					lastRunContext._uhtTimestamp?.Wait();
					lastRunContext._vniRun?.Wait();
				}

				TargetDescriptor descriptor = context._descriptor;

				try
				{
					if (makefile.UObjectModules.Count > 0)
					{
						// Because UHT execution runs alongside building the rest of the makefile, I suspect we need to pre-populate the cache
						// for the makefile generation to correctly pick up source files.
						UHTExecution.PrepopulateDirectoryCache(makefile.UObjectModules);
						(Task? uhtRun, Task? uhtTimestamp) = UHTExecution.ExecuteHeaderToolIfNecessary(buildConfiguration, descriptor.ProjectFile, makefile, context._targetName!, logger);
						context._uhtRun = uhtRun;
						context._uhtTimestamp = uhtTimestamp;
					}

					if (makefile.VNIModules.Count > 0)
					{
						VNIExecution.PrepopulateDirectoryCache(makefile);
						context._vniRun = Task.Run(() => VNIExecution.ExecuteVNITool(makefile, descriptor, logger));
					}
				}
				finally
				{
					if (mutexName != null)
					{
						Task?[] work = [context._uhtRun, context._uhtTimestamp, context._vniRun];
						codeGenMutexes[mutexName].Work.AddRange(work.OfType<Task>());
					}
				}

				lastRunContext = context;
			}
		}

		internal static void WaitCodeGen(List<CodeGenContext> contexts, bool prefetchAfterReset)
		{
			foreach (CodeGenContext context in contexts)
			{
				if (context._uhtRun != null)
				{
					UHTExecution.WaitForExecution(context._uhtRun, context._makefile);

					if (prefetchAfterReset)
					{
						Task task = FileMetadataPrefetch.QueueDirectoryTrees(context._makefile.UObjectModules.Select(m => m.GeneratedCodeDirectory));
					}
				}

				if (context._vniRun != null)
				{
					VNIExecution.WaitForExecution(context._vniRun, context._makefile);
				}
			}
		}

		internal static List<Task> GetTimestampTasks(List<CodeGenContext> contexts)
		{
			List<Task> timestampTasks = [];
			foreach (CodeGenContext codeGenContext in contexts)
			{
				if (codeGenContext._uhtTimestamp != null)
				{
					timestampTasks.Add(codeGenContext._uhtTimestamp);
				}
			}
			return timestampTasks;
		}

		[SuppressMessage("Maintainability", "CA1505:Avoid unmaintainable code", Justification = "@TODO Refactor into smaller methods")]
		internal void BuildMakefile2(ISourceFileWorkingSet workingSet, ILogger logger, BuildContext context, FileHashCache fileHashCache, IEnumerable<FileReference>? customManifestFileNames = null)
		{
			SourceFileMetadataCache metadataCache = context._metadataCache;
			TargetDescriptor targetDescriptor = context._descriptor;
			TargetMakefile makefile = context._makefile;
			List<UEBuildBinary> originalBinaries = context._originalBinaries;
			HashSet<UEBuildModuleCPP> modulesToGenerateHeadersFor = context._modulesToGenerateHeadersFor;
			CppCompileEnvironment globalCompileEnvironment = context._globalCompileEnvironment;
			UEToolChain targetToolChain = context._targetToolChain;
			LinkEnvironment globalLinkEnvironment = context._globalLinkEnvironment;

			TargetMakefileBuilder makefileBuilder = new(makefile, fileHashCache, logger);

			GatherExtraGeneratedCPPFileTypes(makefile, globalCompileEnvironment);

			if (Rules.bUseAutoRTFMCompiler && Rules.AutoRTFM.EnableModuleDefaults)
			{
				using TelemetrySpan _ = UbtTracer.StartActiveSpan("BuildMakefile2.WriteAutoRTFMModuleDefaultsFiles()");
				WriteAutoRTFMModuleDefaultsFiles(targetToolChain, globalCompileEnvironment, makefileBuilder);
			}

			if (Rules.bUseSharedPCHs)
			{
				// Find all the shared PCHs.
				FindSharedPCHs(originalBinaries, globalCompileEnvironment, logger);

				// Create all the shared PCH instances before processing the modules
				CreateSharedPCHInstances(Rules, targetToolChain, originalBinaries, globalCompileEnvironment, makefileBuilder, logger);
			}

			// Compile the resource files common to all DLLs on Windows
			if (Platform.IsInGroup(UnrealPlatformGroup.Windows) && Rules.WindowsPlatform.bSharedResourceFiles)
			{
				FileReference defaultResourceLocation = FileReference.Combine(Unreal.EngineDirectory, "Build", "Windows", "Resources", "Default.rc2");
				if (!Unreal.IsFileInstalled(defaultResourceLocation))
				{
					CppCompileEnvironment defaultResourceCompileEnvironment = new(globalCompileEnvironment);
					LinkEnvironment defaultResourceLinkEnvironment = new(globalLinkEnvironment);
					defaultResourceCompileEnvironment.IsBuildingDLL = true;
					defaultResourceLinkEnvironment.IsBuildingDLL = true;

					FileItem defaultResourceFile = FileItem.GetItemByFileReference(defaultResourceLocation);

					CPPOutput defaultResourceOutput = targetToolChain.CompileRCFiles(defaultResourceCompileEnvironment, [defaultResourceFile], EngineIntermediateDirectory, makefileBuilder);
					globalLinkEnvironment.DefaultResourceFiles.AddRange(defaultResourceOutput.ObjectFiles);
					defaultResourceOutput = targetToolChain.ConvertRCFiles(defaultResourceLinkEnvironment, defaultResourceOutput.ObjectFiles, EngineIntermediateDirectory, makefileBuilder);
					globalLinkEnvironment.DefaultConvertedResourceFiles.AddRange(defaultResourceOutput.ObjectFiles);
				}
			}

			// Copy debugger visualizer files for each module to their intermediate directory 
			foreach (UEBuildModule module in _modules.Values)
			{
				IEnumerable<FileItem> items = module.CopyDebuggerVisualizers(targetToolChain, makefileBuilder);
				makefileBuilder.AddOutputFiles(items);
			}

			// Cache module dependencies for StableTopologicalSort
			UEBuildModule.CacheDependenciesForStableTopologicalSort(_modules.Values);

			AddCompiledInModuleDependencies();
			SelectModuleSourceHashModules(logger);

			// Build the target's binaries.
			DirectoryReference exeDir = GetExecutableDir();
			using (UbtTracer.StartActiveSpan("UEBuildBinary.Build()"))
			{
				Parallel2.ForEach(Binaries, binary =>
				{
					binary.PrepareRuntimeDependencies(exeDir);
					List<FileItem> binaryOutputItems = binary.Build(Rules, targetToolChain, globalCompileEnvironment, globalLinkEnvironment, workingSet, exeDir, makefileBuilder, logger);
					makefileBuilder.AddOutputFiles(binaryOutputItems);
				});
			}

			if (Rules.bStripExports)
			{
				CreateStripExportsActions(targetToolChain, makefileBuilder, globalCompileEnvironment);
			}

			// Cache inline gen cpp data
			using (UbtTracer.StartActiveSpan("CacheInlineGenCppData"))
			{
				// We don't want to run this in parallel since the tasks most likely is choked on writing response files
				foreach (TargetMakefileSourceFileInfo[] values in makefile.DirectoryToSourceFiles.Values)
				{
					foreach (TargetMakefileSourceFileInfo sourceFileInfo in values)
					{
						sourceFileInfo.InlineGenCppHash = TargetMakefileSourceFileInfo.CalculateInlineGenCppHash(metadataCache.GetListOfInlinedGeneratedCppFiles(sourceFileInfo.SourceFileItem!));
						sourceFileInfo.FirstIncludeHash = TargetMakefileSourceFileInfo.CalculateFirstIncludeHash(metadataCache.GetFirstInclude(sourceFileInfo.SourceFileItem!));
					}
				}
			}

			// Prepare all the runtime dependencies, copying them from their source folders if necessary
			List<RuntimeDependency> runtimeDependencies = [];
			Dictionary<FileReference, FileReference> runtimeDependencyTargetFileToSourceFile = [];
			foreach (UEBuildBinary binary in Binaries)
			{
				binary.CollectRuntimeDependencies(runtimeDependencies, runtimeDependencyTargetFileToSourceFile);
			}
			targetToolChain.PrepareRuntimeDependencies(runtimeDependencies, runtimeDependencyTargetFileToSourceFile, exeDir);

			foreach (KeyValuePair<FileReference, FileReference> pair in runtimeDependencyTargetFileToSourceFile)
			{
				if (!Unreal.IsFileInstalled(pair.Key))
				{
					makefile.OutputItems.Add(makefileBuilder.CreateCopyAction(pair.Value, pair.Key));
				}
			}

			// If we're just precompiling a plugin, only include output items which are part of it
			if (ForeignPlugin != null)
			{
				HashSet<FileItem> retainOutputItems = [];

				UEBuildPlugin? foreignBuildPlugin = BuildPlugins!.Find(x => x.File == ForeignPlugin);

				foreach (UEBuildPlugin plugin in BuildPlugins)
				{
					// Retain foreign plugin dependencies if it was specified.
					bool? isForeignPluginDependency = foreignBuildPlugin?.Dependencies?.Contains(plugin);
					if (plugin.File == ForeignPlugin || (BuildDependantPlugins && isForeignPluginDependency == true))
					{
						foreach (UEBuildModule module in plugin.Modules)
						{
							FileItem[]? moduleOutputItems;
							if (makefile.ModuleNameToOutputItems.TryGetValue(module.Name, out moduleOutputItems))
							{
								retainOutputItems.UnionWith(moduleOutputItems);
							}
						}
					}
				}
				makefile.OutputItems.RemoveAll(x => !retainOutputItems.Contains(x));
			}

			// Allow the toolchain to modify the final output items
			targetToolChain.FinalizeOutput(Rules, makefileBuilder, exeDir);

			// Get all the regular build products
			List<KeyValuePair<FileReference, BuildProductType>> buildProducts = [];
			foreach (UEBuildBinary binary in Binaries)
			{
				Dictionary<FileReference, BuildProductType> binaryBuildProducts = [];
				binary.GetBuildProducts(Rules, targetToolChain, binaryBuildProducts, globalLinkEnvironment.CreateDebugInfo);
				buildProducts.AddRange(binaryBuildProducts);
			}

			if (AutoRTFMCoverageIndex.IsEnabled(Rules))
			{
				if (!globalCompileEnvironment.CreateDebugInfo)
				{
					throw new BuildLogEventException(
						"{0} is built with bAutoRTFMCoverage, which requires debug information. Pass -ForceDebugInfo, or set bForceDebugInfo = true in {0}.Target.cs.",
						TargetName);
				}

				// A sample-based PGO profile build links DWARF debug information into the image rather than writing a PDB,
				// so the image has no PDB 7.0 record to give it a linker build id, and there is no PDB to index.
				if (Platform.IsInGroup(UnrealPlatformGroup.Microsoft) && Rules.WindowsPlatform.bSampleBasedPGO && Rules.bPGOProfile)
				{
					throw new BuildLogEventException(
						"{0} is built with bAutoRTFMCoverage, which cannot be combined with a sample-based PGO profile build. Turn off WindowsPlatform.bSampleBasedPGO or bAutoRTFMCoverage in {0}.Target.cs.",
						TargetName);
				}

				// A plugin precompiled on its own keeps only the plugin's outputs, which are filtered above, and the coverage
				// archive would pull every binary of the target back into the build.
				if (!Rules.bDisableLinking && ForeignPlugin == null)
				{
					FileReference? coverageArchive = AutoRTFMCoverageIndex.AddActions(Rules, targetToolChain, makefileBuilder, Binaries,
						ProjectIntermediateDirectory, globalLinkEnvironment.CreateDebugInfo);
					if (coverageArchive != null)
					{
						buildProducts.Add(new KeyValuePair<FileReference, BuildProductType>(coverageArchive, BuildProductType.SymbolFile));
					}
				}
			}

			{
				UEBuildPlatform buildPlatform = UEBuildPlatform.GetBuildPlatform(Platform);
				string dynamicLinkLibraryExt = buildPlatform.GetBinaryExtension(UEBuildBinaryType.DynamicLinkLibrary);
				string executableExt = buildPlatform.GetBinaryExtension(UEBuildBinaryType.Executable);
				HashSet<string> debugInfoExtensions = [.. buildPlatform.GetDebugInfoExtensions(Rules, UEBuildBinaryType.DynamicLinkLibrary)
					.Concat(buildPlatform.GetDebugInfoExtensions(Rules, UEBuildBinaryType.Executable))];
				HashSet<string> mapInfoExtensions = Platform.IsInGroup(UnrealPlatformGroup.Microsoft) ? [".map", ".objpaths"] : [];
				buildProducts.AddRange(runtimeDependencyTargetFileToSourceFile.Select(x =>
				{
					string ext = x.Key.GetExtension();
					BuildProductType productType = BuildProductType.RequiredResource;
					if (dynamicLinkLibraryExt.Equals(ext, StringComparison.OrdinalIgnoreCase))
					{
						productType = BuildProductType.DynamicLibrary;
					}
					else if (executableExt.Equals(ext, StringComparison.OrdinalIgnoreCase))
					{
						// Should not be marked as Executable as that enum value is used for the primary target
						productType = BuildProductType.RequiredResource;
					}
					else if (debugInfoExtensions.Contains(ext, StringComparer.OrdinalIgnoreCase))
					{
						productType = BuildProductType.SymbolFile;
					}
					else if (mapInfoExtensions.Contains(ext, StringComparer.OrdinalIgnoreCase))
					{
						productType = BuildProductType.MapFile;
					}
					return new KeyValuePair<FileReference, BuildProductType>(x.Key, productType);
				}));
			}

			// Remove any installed build products that don't exist. They may be part of an optional install.
			if (Unreal.IsEngineInstalled())
			{
				buildProducts.RemoveAll(x => Unreal.IsFileInstalled(x.Key) && !FileReference.Exists(x.Key));
			}

			// Report the source file problems found while compiling modules. The messages are kept in the makefile so that builds which reuse it
			// report them again, and BuildMode fails the build while any are errors. Other modes that create makefiles (queries, exports, project
			// files) only log them. IWYU mode is how include order gets fixed, so BuildMode lets it build and its messages are warnings, but the
			// files are still recorded because an installed engine can reuse an IWYU makefile for a normal build.
			bool reportErrorsAsWarnings = targetDescriptor.IntermediateEnvironment == UnrealIntermediateEnvironment.IWYU;
			CaptureLogger sourceValidationLogger = new();
			foreach (UEBuildModuleCPP module in _modules.Values.OfType<UEBuildModuleCPP>())
			{
				if (module.InvalidIncludeDirectives != null)
				{
					WarningLevel firstIncludeWarningLevel = CppCompileWarnings.GetRulesValidationLevel(module.Rules.CppCompileWarningSettings.FirstIncludeWarningLevel, Rules, module.Rules);
					if (firstIncludeWarningLevel != WarningLevel.Off)
					{
						// Default resolves to Error, so anything but Warning is an error
						bool isError = firstIncludeWarningLevel != WarningLevel.Warning;
						foreach (UEBuildModuleCPP.InvalidIncludeDirective invalidIncludeDirective in module.InvalidIncludeDirectives)
						{
							// Editing the source file, or deleting or renaming its header, recreates the makefile and checks it again
							makefile.ExternalDependencies.Add(FileItem.GetItemByFileReference(invalidIncludeDirective.CppFile));
							makefile.ExternalDependencies.Add(FileItem.GetItemByFileReference(invalidIncludeDirective.HeaderFile));
							if (isError && !reportErrorsAsWarnings)
							{
								sourceValidationLogger.LogError("{CppFile}(1): error: Expected {HeaderFile} to be first header included.", invalidIncludeDirective.CppFile, invalidIncludeDirective.HeaderFile.GetFileName());
							}
							else
							{
								sourceValidationLogger.LogWarning("{CppFile}(1): warning: Expected {HeaderFile} to be first header included.", invalidIncludeDirective.CppFile, invalidIncludeDirective.HeaderFile.GetFileName());
							}
							if (isError)
							{
								makefile.SourceValidationErrorFiles.Add(FileItem.GetItemByFileReference(invalidIncludeDirective.CppFile));
							}
						}
					}
				}

				if (module.NonInlinedGenCppFiles != null)
				{
					foreach ((FileItem sourceFile, string generatedName, WarningLevel level) in module.NonInlinedGenCppFiles)
					{
						if (level == WarningLevel.Error)
						{
							makefile.SourceValidationErrorFiles.Add(sourceFile);
						}
						if (level == WarningLevel.Error && !reportErrorsAsWarnings)
						{
							sourceValidationLogger.LogError("{CPPFileItem}(1): error: .gen.cpp not inlined. Add '#include UE_INLINE_GENERATED_CPP_BY_NAME({CPPFileName})' after header includes.", sourceFile.AbsolutePath, generatedName);
						}
						else
						{
							sourceValidationLogger.LogWarning("{CPPFileItem}(1): warning: .gen.cpp not inlined. Add '#include UE_INLINE_GENERATED_CPP_BY_NAME({CPPFileName})' after header includes.", sourceFile.AbsolutePath, generatedName);
						}
					}
				}
			}
			sourceValidationLogger.RenderTo(logger);
			makefile.LogEvents = [.. makefile.LogEvents, .. sourceValidationLogger.Events];

			List<Task> writeMetadataTasks = [];

			// Finalize and generate metadata for this target
			if (!Rules.bDisableLinking)
			{
				// Also add any explicitly specified build products
				if (Rules.AdditionalBuildProducts.Count > 0)
				{
					Dictionary<string, string> variables = GetTargetVariables(null);
					foreach (string additionalBuildProduct in Rules.AdditionalBuildProducts)
					{
						FileReference buildProductFile = new(Utils.ExpandVariables(additionalBuildProduct, variables));
						buildProducts.Add(new KeyValuePair<FileReference, BuildProductType>(buildProductFile, BuildProductType.RequiredResource));
					}
				}

				// Get the path to the version file unless this is a formal build (where it will be compiled in)
				FileReference? versionFile = null;
				if (Rules.LinkType != TargetLinkType.Monolithic && Binaries[0].Type == UEBuildBinaryType.Executable)
				{
					UnrealTargetConfiguration versionConfig = Configuration;
					if (versionConfig == UnrealTargetConfiguration.DebugGame && !CompileMonolithic && TargetType != TargetType.Program && UseSharedBuildEnvironment)
					{
						versionConfig = UnrealTargetConfiguration.Development;
					}
					versionFile = BuildVersion.GetFileNameForTarget(exeDir, CompileMonolithic ? TargetName : AppName, Platform, versionConfig, Architectures);
				}

				// Also add the version file as a build product
				if (versionFile != null)
				{
					buildProducts.Add(new KeyValuePair<FileReference, BuildProductType>(versionFile, BuildProductType.RequiredResource));
				}

				// Prepare the module manifests, and add them to the list of build products
				Dictionary<FileReference, ModuleManifest> fileNameToModuleManifest = PrepareModuleManifests();
				buildProducts.AddRange(fileNameToModuleManifest.Select(x => new KeyValuePair<FileReference, BuildProductType>(x.Key, BuildProductType.RequiredResource)));

				// Prepare the native-class manifest inputs (aggregated by the WriteMetadata action)
				Dictionary<FileReference, Dictionary<string, FileReference?>> fileNameToClassManifestInputs = PrepareClassManifestInputs(fileNameToModuleManifest);
				buildProducts.AddRange(fileNameToClassManifestInputs.Select(x => new KeyValuePair<FileReference, BuildProductType>(x.Key, BuildProductType.RequiredResource)));

				Dictionary<FileReference, Dictionary<string, FileReference?>> fileNameToExecutableClassManifestInputs = PrepareMonolithicClassManifestInputs();
				buildProducts.AddRange(fileNameToExecutableClassManifestInputs.Select(x => new KeyValuePair<FileReference, BuildProductType>(x.Key, BuildProductType.RequiredResource)));

				// Prepare load order manifests (if needed), and add them to the list of build products.
				Dictionary<FileReference, LoadOrderManifest> fileNameToLoadOrderManifest = PrepareLoadOrderManifests(logger);
				buildProducts.AddRange(fileNameToLoadOrderManifest.Select(x => new KeyValuePair<FileReference, BuildProductType>(x.Key, BuildProductType.RequiredResource)));

				// Prepare the receipt
				TargetReceipt receipt = PrepareReceipt(targetToolChain, buildProducts, runtimeDependencies);

				// Create an action which to generate the module receipts
				if (versionFile == null)
				{
					Dictionary<string, List<FileReference>> moduleToSourceHashFiles = GetModuleSourceHashFiles(makefileBuilder, fileNameToModuleManifest, CompileMonolithic, null, out List<FileItem> sourceHashPrereqItems);
					WriteMetadataTargetInfo targetInfo = new(ProjectFile, null, null, ReceiptFileName, receipt, fileNameToModuleManifest, fileNameToLoadOrderManifest, Rules.bMergeModules, fileNameToClassManifestInputs, Rules.bReplaceModuleManifests, fileNameToExecutableClassManifestInputs, moduleToSourceHashFiles, CompileMonolithic);
					FileReference targetInfoFile = FileReference.Combine(ProjectIntermediateDirectory, "TargetMetadata.json");

					// Make a copy of this since OutputItems might be added byh post build actions
					List<FileItem> targetPrereqItems = [.. makefile.OutputItems, .. sourceHashPrereqItems];

					writeMetadataTasks.Add(Task.Run(() =>
					{
						CreateWriteMetadataAction(makefileBuilder, ReceiptFileName.GetFileName(), targetInfoFile, targetInfo, targetPrereqItems);
					}));
				}
				else
				{
					Dictionary<FileReference, ModuleManifest> engineFileToManifest = [];
					Dictionary<FileReference, ModuleManifest> targetFileToManifest = [];

					foreach ((FileReference file, ModuleManifest manifest) in fileNameToModuleManifest)
					{
						if (file.IsUnderDirectory(Unreal.EngineDirectory))
						{
							engineFileToManifest.Add(file, manifest);
						}
						else
						{
							targetFileToManifest.Add(file, manifest);
						}
					}

					Dictionary<FileReference, Dictionary<string, FileReference?>> engineFileToClassManifestInputs = [];
					Dictionary<FileReference, Dictionary<string, FileReference?>> targetFileToClassManifestInputs = [];

					foreach ((FileReference file, Dictionary<string, FileReference?> inputs) in fileNameToClassManifestInputs)
					{
						if (file.IsUnderDirectory(Unreal.EngineDirectory))
						{
							engineFileToClassManifestInputs.Add(file, inputs);
						}
						else
						{
							targetFileToClassManifestInputs.Add(file, inputs);
						}
					}

					// The engine action's list goes with the engine intermediates, like the response files of the engine binaries it describes, so a
					// new project intermediate folder doesn't rerun it, and a project file added or removed doesn't either; -NoEngineChanges rejects both
					// An installed engine gets no engine action, so it needs no list
					FileReference engineListFile = FileReference.Combine(EngineIntermediateDirectory, "ModuleSourceHashFiles.txt");
					Dictionary<string, List<FileReference>> engineModuleToSourceHashFiles = GetModuleSourceHashFiles(makefileBuilder, engineFileToManifest, false, Unreal.IsFileInstalled(engineListFile) ? null : engineListFile, out List<FileItem> enginePrereqItems);
					Dictionary<string, List<FileReference>> targetModuleToSourceHashFiles = GetModuleSourceHashFiles(makefileBuilder, targetFileToManifest, CompileMonolithic, null, out List<FileItem> targetPrereqItems);

					foreach (FileItem outputItem in makefile.OutputItems)
					{
						if (outputItem.Location.IsUnderDirectory(Unreal.EngineDirectory))
						{
							enginePrereqItems.Add(outputItem);
						}
						else
						{
							targetPrereqItems.Add(outputItem);
						}
					}

					writeMetadataTasks.Add(Task.Run(() =>
					{
					WriteMetadataTargetInfo engineInfo = new(null, versionFile, receipt.Version, null, null, engineFileToManifest, null, Rules.bMergeModules, engineFileToClassManifestInputs, Rules.bReplaceModuleManifests, [], engineModuleToSourceHashFiles);
						FileReference engineInfoFile = FileReference.Combine(ProjectIntermediateDirectory, "EngineMetadata.json");
						string engineInfoName = TargetName.Equals(versionFile.GetFileNameWithoutExtension(), StringComparison.Ordinal) ? versionFile.GetFileName() : $"{versionFile.GetFileName()} ({TargetName})";
						CreateWriteMetadataAction(makefileBuilder, engineInfoName, engineInfoFile, engineInfo, enginePrereqItems);
					}));
					writeMetadataTasks.Add(Task.Run(() =>
					{
					WriteMetadataTargetInfo targetInfo = new(ProjectFile, versionFile, null, ReceiptFileName, receipt, targetFileToManifest, fileNameToLoadOrderManifest, Rules.bMergeModules, targetFileToClassManifestInputs, Rules.bReplaceModuleManifests, [], targetModuleToSourceHashFiles, CompileMonolithic);
						FileReference targetInfoFile = FileReference.Combine(ProjectIntermediateDirectory, "TargetMetadata.json");
						CreateWriteMetadataAction(makefileBuilder, ReceiptFileName.GetFileName(), targetInfoFile, targetInfo, targetPrereqItems);
					}));
				}

				// Create actions to run the post build steps
				FileReference[] postBuildScripts = CreatePostBuildScripts();
				foreach (FileReference postBuildScript in postBuildScripts)
				{
					FileReference outputFile = new(postBuildScript.FullName + ".ran");

					Action postBuildStepAction = makefileBuilder.CreateAction(ActionType.PostBuildStep);
					postBuildStepAction.CommandPath = BuildHostPlatform.Current.Shell;
					if (BuildHostPlatform.Current.ShellType == ShellType.Cmd)
					{
						postBuildStepAction.CommandArguments = String.Format("/C \"call \"{0}\" && type NUL >\"{1}\"\"", postBuildScript, outputFile);
					}
					else
					{
						postBuildStepAction.CommandArguments = String.Format("\"{0}\" && touch \"{1}\"", postBuildScript, outputFile);
					}
					postBuildStepAction.WorkingDirectory = Unreal.EngineSourceDirectory;
					postBuildStepAction.StatusDescription = String.Format("Executing post build script ({0})", postBuildScript.GetFileName());
					postBuildStepAction.CanExecuteRemotely = false;
					postBuildStepAction.PrerequisiteItems.Add(FileItem.GetItemByFileReference(ReceiptFileName));
					postBuildStepAction.ProducedItems.Add(FileItem.GetItemByFileReference(outputFile));
					postBuildStepAction.CanExecuteInUBA = false;

					makefile.OutputItems.AddRange(postBuildStepAction.ProducedItems);
				}
			}

			// Build a list of all the files required to build
			foreach (FileReference dependencyListFileName in Rules.DependencyListFileNames)
			{
				WriteDependencyList(dependencyListFileName, runtimeDependencies, runtimeDependencyTargetFileToSourceFile, logger);
			}

			// If we're only generating the manifest, return now
			foreach (FileReference manifestFileName in customManifestFileNames ?? Rules.ManifestFileNames)
			{
				GenerateManifest(manifestFileName, buildProducts, logger);
			}

			// Check there are no EULA or restricted folder violations
			if (!Rules.bDisableLinking && !Rules.bLegalToDistributeBinary)
			{
				// Check the distribution level of all binaries based on the dependencies they have
				if (ProjectFile == null)
				{
					List<DirectoryReference> rootDirectories = [Unreal.EngineDirectory];
					DirectoryReference? projectDir = DirectoryReference.FromFile(ProjectFile);
					if (projectDir != null)
					{
						rootDirectories.Add(projectDir);
						ProjectDescriptor?.AddAdditionalPaths(rootDirectories, projectDir);
					}

					Dictionary<UEBuildModule, Dictionary<RestrictedFolder, DirectoryReference>> moduleRestrictedFolderCache = [];

					bool result = true;
					foreach (UEBuildBinary binary in Binaries)
					{
						result &= binary.CheckRestrictedFolders(rootDirectories, moduleRestrictedFolderCache, logger);
					}
					foreach (KeyValuePair<FileReference, FileReference> pair in runtimeDependencyTargetFileToSourceFile)
					{
						result &= CheckRestrictedFolders(pair.Key, pair.Value, logger);
					}

					if (!result)
					{
						throw new BuildException("Unable to create binaries in less restricted locations than their input files.");
					}
				}
				// Project builds skip the full check, but this executable is output to the engine binaries directory, where restricted code must not go
				else if (ShouldOutputExecutableToEngineBinaries(Rules, CompileMonolithic)
					&& !Binaries[0].CheckRestrictedFolders([Unreal.EngineDirectory], [], logger))
				{
					throw new BuildException("Unable to create binaries in less restricted locations than their input files.");
				}
			}

			// Check for referencing modules prohibited by the EULA
			CheckForEULAViolation(logger);

			// Add all the plugins to be tracked
			foreach (FileReference pluginFile in PluginsBase.EnumeratePlugins(ProjectFile))
			{
				FileItem pluginFileItem = FileItem.GetItemByFileReference(pluginFile);
				makefile.PluginFiles.Add(pluginFileItem);
			}

			// Add all the input files to the predicate store
			makefile.ExternalDependencies.Add(FileItem.GetItemByFileReference(TargetRulesFile));
			makefile.ExternalDependencies.Add(FileItem.GetItemByFileReference(Rules.TargetSourceFile));
			foreach (UEBuildModule module in _modules.Values)
			{
				makefile.ExternalDependencies.Add(FileItem.GetItemByFileReference(module.RulesFile));
				foreach (string externalDependency in module.Rules.ExternalDependencies)
				{
					FileReference location = Path.IsPathRooted(externalDependency) ? new(externalDependency) : FileReference.Combine(module.RulesFile.Directory, externalDependency);
					makefile.ExternalDependencies.Add(FileItem.GetItemByFileReference(location));
				}
				if (module.Rules.SubclassRules != null)
				{
					foreach (string subclassRule in module.Rules.SubclassRules)
					{
						FileItem subclassRuleFileItem = FileItem.GetItemByFileReference(new FileReference(subclassRule));
						makefile.ExternalDependencies.Add(subclassRuleFileItem);
					}
				}
			}
			makefile.ExternalDependencies.UnionWith(makefile.PluginFiles);
			makefile.ExternalDependencies.UnionWith(_moduleSourceHashRulesFiles.Select(FileItem.GetItemByFileReference));

			// Track config files
			makefile.ExternalDependencies.UnionWith(ConfigCache.ReadHierarchy(ConfigHierarchyType.Engine, Rules.ProjectFile?.Directory, Rules.Platform).FileReferences.Select(FileItem.GetItemByFileReference));
			makefile.ExternalDependencies.UnionWith(ConfigCache.ReadHierarchy(ConfigHierarchyType.Game, Rules.ProjectFile?.Directory, Rules.Platform).FileReferences.Select(FileItem.GetItemByFileReference));
			makefile.ExternalDependencies.UnionWith(ConfigCache.ReadHierarchy(ConfigHierarchyType.Encryption, Rules.ProjectFile?.Directory, Rules.Platform).FileReferences.Select(FileItem.GetItemByFileReference));
			makefile.ExternalDependencies.UnionWith(ConfigCache.ReadHierarchy(ConfigHierarchyType.Crypto, Rules.ProjectFile?.Directory, Rules.Platform).FileReferences.Select(FileItem.GetItemByFileReference));
			if (Rules.Type == TargetType.Editor)
			{
				makefile.ExternalDependencies.UnionWith(ConfigCache.ReadHierarchy(ConfigHierarchyType.Editor, Rules.ProjectFile?.Directory, Rules.Platform).FileReferences.Select(FileItem.GetItemByFileReference));
			}

			// Also track the version file
			makefile.ExternalDependencies.Add(FileItem.GetItemByFileReference(BuildVersion.GetDefaultFileName()));

			// Add any toolchain dependencies
			targetToolChain.GetExternalDependencies(makefile.ExternalDependencies);

			// Add any relevent platform sdk info
			IEnumerable<UnrealTargetPlatform> sdkPlatforms = Rules.Type == TargetType.Editor || Rules.Type == TargetType.Program ? UnrealTargetPlatform.GetValidPlatforms() : [BuildHostPlatform.Current.Platform, Rules.Platform];
			foreach (UnrealTargetPlatform platform in sdkPlatforms.Distinct())
			{
				makefile.PlatformSDKInfo.Add(platform.ToString(), UEBuildPlatformSDK.GetSDKForPlatform(platform.ToString())?.GetAllSDKInfo().ToString() ?? String.Empty);
			}

			// Write a header containing public definitions for this target
			if (Rules.ExportPublicHeader != null)
			{
				UEBuildBinary binary = Binaries[0];
				FileReference header = FileReference.Combine(binary.OutputDir, Rules.ExportPublicHeader);
				WritePublicHeader(binary, header, globalCompileEnvironment, logger);
			}

			Task.WaitAll([.. writeMetadataTasks]);

			// Wait for makefile tasks to finish (tasks writing files to disk etc)
			using (UbtTracer.StartActiveSpan("WaitOnWrites"))
			{
				makefileBuilder.WaitOnWriteTasks();
			}

			// Clean any stale modules which exist in multiple output directories. This can lead to the wrong DLL being loaded on Windows.
			CleanStaleModules(logger);
		}

		/// <summary>
		/// Returns the mode string as used in an .adm file.
		/// </summary>
		static string GetAutoRTFMPublishedModeName(AutoRTFMMode mode)
		{
			switch (mode)
			{
				case AutoRTFMMode.Enabled:
					return "enable";
				case AutoRTFMMode.Disabled:
					return "disable";
				case AutoRTFMMode.Uninstrumented:
					// An uninstrumented module appears enabled to other modules.
					// AutoRTFM-enabled code that calls module functions will complies without error, but
					// will cause runtime failures. Temporary.
					return "enable";
				default:
					throw new BuildLogEventException("Unhandled AutoRTFMMode");
			}
		}

		/// <summary>
		/// Writes one .adm file per module, listing the AutoRTFM default mode of every module that module
		/// can include, keyed by the directories each of them owns.
		///
		/// Paths go through the toolchain normalizer that also writes the include-path arguments, so an entry
		/// is spelled the way the compiler will name files under it. That is what lets the match be a
		/// directory prefix compare, and what makes it work under Unreal Build Accelerator's virtual
		/// filesystem.
		/// </summary>
		void WriteAutoRTFMModuleDefaultsFiles(UEToolChain targetToolChain, CppCompileEnvironment globalCompileEnvironment, TargetMakefileBuilder makefileBuilder)
		{
			AutoRTFMRootPathTables rootPathTables = new(globalCompileEnvironment.RootPaths, globalCompileEnvironment.ProjectRootPaths, _modules.Values.Select(x => x.Rules.ExtraRootPath));

			// One line per (module, owned directory, spelling), built once and shared. Sorted later so the
			// contents are byte-stable, which the Unreal Build Accelerator cache keys off.
			Dictionary<UEBuildModule, List<string>> moduleToLines = [];
			Dictionary<string, UEBuildModule> directoryToOwner = new(StringComparer.OrdinalIgnoreCase);
			foreach (UEBuildModule module in _modules.Values)
			{
				string mode = GetAutoRTFMPublishedModeName(module.Rules.AutoRTFM.DefaultMode);
				List<string> lines = [];
				foreach (DirectoryReference directory in module.GetModuleOwnedDirectories())
				{
					// A declaration's mode would otherwise depend on which claimant the compiler matched first.
					if (directoryToOwner.TryGetValue(directory.FullName, out UEBuildModule? owner))
					{
						if (owner.Rules.AutoRTFM.DefaultMode != module.Rules.AutoRTFM.DefaultMode)
						{
							throw new BuildLogEventException("Modules '{0}' and '{1}' both own '{2}' but declare different AutoRTFM.DefaultMode values ({3} and {4}). Give them the same mode, or stop sharing the directory.",
								owner.Name, module.Name, directory, owner.Rules.AutoRTFM.DefaultMode, module.Rules.AutoRTFM.DefaultMode);
						}
						continue;
					}
					directoryToOwner.Add(directory.FullName, module);

					// Listed even when absent, since UHT, VNI and FilesToGenerate write their directories after the
					// makefile is built and the declarations there must still be covered.
					lines.AddRange(GetAutoRTFMModuleDefaultsLines(targetToolChain, rootPathTables, mode, module.Name, directory));
				}
				moduleToLines.Add(module, lines);
			}

			// Third-party libraries without a .Build.cs have no module, so no module can depend on them. Any module
			// can still include their headers through the Engine/Source include path, so these lines go in every file.
			HashSet<DirectoryReference> unownedThirdPartyDirectories = GetUnownedThirdPartyDirectories();
			string unownedThirdPartyMode = GetAutoRTFMPublishedModeName(AutoRTFMModuleSettings.GlobalDefaultMode);
			List<string> unownedThirdPartyLines = new(unownedThirdPartyDirectories.Count);
			foreach (DirectoryReference directory in unownedThirdPartyDirectories)
			{
				unownedThirdPartyLines.AddRange(GetAutoRTFMModuleDefaultsLines(targetToolChain, rootPathTables, unownedThirdPartyMode, directory.GetDirectoryName(), directory));
			}

			AddAutoRTFMIncludePathLines(targetToolChain, rootPathTables, moduleToLines, directoryToOwner, unownedThirdPartyDirectories);

			// A language server may compile a header under another module's command line, so a compile database
			// gives every module one file covering the whole target.
			if (Rules.IntermediateEnvironment == UnrealIntermediateEnvironment.GenerateClangDatabase)
			{
				HashSet<string> targetLines = new(unownedThirdPartyLines, StringComparer.Ordinal);
				foreach (List<string> moduleLines in moduleToLines.Values)
				{
					targetLines.UnionWith(moduleLines);
				}

				FileItem targetFile = makefileBuilder.CreateIntermediateTextFile(FileReference.Combine(ProjectIntermediateDirectory, $"{TargetName}.adm"), GetAutoRTFMModuleDefaultsContents(targetLines));
				foreach (UEBuildModuleCPP module in _modules.Values.OfType<UEBuildModuleCPP>())
				{
					module.AutoRTFMModuleDefaultsFile = targetFile;
				}
				// No command names a per-module file now, so skip writing them.
				return;
			}

			// Some modules have their directories added to every module's include path, so any module can include
			// their headers without depending on them. Their lines go in every file.
			List<UEBuildModule> modulesIncludedByEveryModule = [.. UEBuildModuleCPP.GetModulesIncludedByEveryModule(Rules)
				.Select(name => _modules.GetValueOrDefault(name))
				.OfType<UEBuildModule>()];

			Parallel.ForEach(_modules.Values.OfType<UEBuildModuleCPP>(), module =>
			{
				IReadOnlyCollection<UEBuildModule> visibleModules = module.GetModulesInPrivateCompileEnvironment();
				if (visibleModules.Count == 0)
				{
					// Referenced only for its include paths, so it has no translation units that would ask.
					return;
				}

				HashSet<string> lines = new(unownedThirdPartyLines, StringComparer.Ordinal);
				foreach (UEBuildModule visible in visibleModules.Concat(modulesIncludedByEveryModule))
				{
					if (moduleToLines.TryGetValue(visible, out List<string>? visibleLines))
					{
						lines.UnionWith(visibleLines);
					}
				}

				FileReference location = FileReference.Combine(module.IntermediateDirectory, $"{module.Name}.adm");
				module.AutoRTFMModuleDefaultsFile = makefileBuilder.CreateIntermediateTextFile(location, GetAutoRTFMModuleDefaultsContents(lines));
			});
		}

		/// <summary>
		/// The contents of a module defaults file: the header, then the lines in ordinal order.
		/// </summary>
		static List<string> GetAutoRTFMModuleDefaultsContents(HashSet<string> lines)
		{
			List<string> contents = ["# AutoRTFM module default modes. Generated by UnrealBuildTool; do not edit.", .. lines];
			contents.Sort(1, lines.Count, StringComparer.Ordinal);
			return contents;
		}

		/// <summary>
		/// The include paths a .Build.cs declares, which is where a module can reach headers that live
		/// outside the directories it owns.
		/// </summary>
		static IEnumerable<DirectoryReference> GetAutoRTFMDeclaredIncludePaths(UEBuildModule module)
		{
			return module.PublicIncludePaths
				.Concat(module.InternalIncludePaths)
				.Concat(module.PrivateIncludePaths);
		}

		/// <summary>
		/// Adds the .adm lines covering the directories a .Build.cs puts on the include path.
		/// PublicIncludePaths, InternalIncludePaths and PrivateIncludePaths are treated alike, and each
		/// directory takes one of three routes:
		/// 1. a path with a module beneath it gets no line
		/// 2. a path inside some module's tree gets that module's own line
		/// 3. a path that neither contains nor sits inside a module goes to the module that declared it
		///
		/// See Engine/Source/Runtime/AutoRTFM/Documentation/ModuleDefaults.md.
		/// </summary>
		void AddAutoRTFMIncludePathLines(UEToolChain targetToolChain, AutoRTFMRootPathTables rootPathTables,
			Dictionary<UEBuildModule, List<string>> moduleToLines, Dictionary<string, UEBuildModule> directoryToOwner,
			HashSet<DirectoryReference> unownedThirdPartyDirectories)
		{
			// Every directory with a module directory somewhere beneath it, so that testing for one is a single
			// lookup rather than a walk over every module. Walking each chain to the filesystem root and
			// stopping at the first directory already recorded visits each one once.
			HashSet<string> ancestorsOfModuleDirectories = new(StringComparer.OrdinalIgnoreCase);
			foreach (UEBuildModule module in _modules.Values)
			{
				foreach (DirectoryReference directory in module.GetModuleOwnedDirectories())
				{
					for (DirectoryReference? ancestor = directory.ParentDirectory; ancestor != null; ancestor = ancestor.ParentDirectory)
					{
						if (!ancestorsOfModuleDirectories.Add(ancestor.FullName))
						{
							break;
						}
					}
				}
			}

			// What each claimed directory was claimed as, so two modules asking for different modes is reported
			// rather than settled by whichever was walked first. Modes are compared as the file spells them,
			// because that is what a reader of the file sees and what the compiler acts on, so two modules that
			// differ only between Enabled and Uninstrumented agree here as they do there.
			Dictionary<string, (UEBuildModule Module, string Mode)> claimedDirectories = new(StringComparer.OrdinalIgnoreCase);
			List<(DirectoryReference Directory, UEBuildModule Module, string Mode)> claims = [];
			foreach (UEBuildModule module in _modules.Values)
			{
				string mode = GetAutoRTFMPublishedModeName(module.Rules.AutoRTFM.DefaultMode);
				foreach (DirectoryReference directory in GetAutoRTFMDeclaredIncludePaths(module))
				{
					// Spans one or more modules, so it cannot speak for what is under it.
					if (ancestorsOfModuleDirectories.Contains(directory.FullName))
					{
						continue;
					}

					// Inside some module's own tree, so that module's mode is the answer and this one has none to
					// offer. The line written is the one the owner's own file carries, character for character, so
					// the two cannot disagree about the mode however the header is reached.
					if (FindOwningDirectory(directory, directoryToOwner) is DirectoryReference ownedDirectory)
					{
						UEBuildModule owner = directoryToOwner[ownedDirectory.FullName];
						moduleToLines[module].AddRange(GetAutoRTFMModuleDefaultsLines(targetToolChain, rootPathTables, GetAutoRTFMPublishedModeName(owner.Rules.AutoRTFM.DefaultMode), owner.Name, ownedDirectory));
						continue;
					}

					if (claimedDirectories.TryGetValue(directory.FullName, out (UEBuildModule Module, string Mode) claimant))
					{
						if (claimant.Mode != mode)
						{
							throw new BuildLogEventException("Modules '{0}' and '{1}' both put '{2}' on the include path but publish different AutoRTFM default modes for it ({3} and {4}). The directory belongs to no module, so there is no third answer to fall back on. Give the two modules the same AutoRTFM.DefaultMode, or give the directory a .Build.cs of its own so that it publishes a mode rather than inheriting one.",
								claimant.Module.Name, module.Name, directory, claimant.Mode, mode);
						}
					}
					else
					{
						claimedDirectories.Add(directory.FullName, (module, mode));
					}

					// Recorded for every claimant rather than only the first, so a consumer that can see any one
					// of them gets the line. The compiler accepts a directory named twice at the same mode.
					claims.Add((directory, module, mode));
				}
			}

			// The compiler matches the longest directory prefix, so a claim nested inside a differently-moded
			// one moves the mode boundary to a directory no .Build.cs asked for. That is legible in neither
			// file nor rules, so it is reported here instead of being silently resolved.
			foreach ((DirectoryReference directory, UEBuildModule module, string mode) in claims)
			{
				for (DirectoryReference? ancestor = directory.ParentDirectory; ancestor != null; ancestor = ancestor.ParentDirectory)
				{
					if (claimedDirectories.TryGetValue(ancestor.FullName, out (UEBuildModule Module, string Mode) enclosing))
					{
						if (enclosing.Mode != mode)
						{
							throw new BuildLogEventException("Module '{0}' puts '{1}' on the include path at AutoRTFM default mode {2}, inside '{3}' which module '{4}' puts there at {5}. The mode would change partway down a tree that neither module owns. Give the two modules the same AutoRTFM.DefaultMode, or give the directory a .Build.cs of its own.",
								module.Name, directory, mode, ancestor, enclosing.Module.Name, enclosing.Mode);
						}
						break;
					}

					if (unownedThirdPartyDirectories.Contains(ancestor))
					{
						string thirdPartyMode = GetAutoRTFMPublishedModeName(AutoRTFMModuleSettings.GlobalDefaultMode);
						if (thirdPartyMode != mode)
						{
							throw new BuildLogEventException("Module '{0}' puts '{1}' on the include path at AutoRTFM default mode {2}, inside the third-party library '{3}', which has no .Build.cs and so publishes {4}. The mode would change partway down the library. Give the library a .Build.cs declaring the mode it wants, or set AutoRTFM.DefaultMode on '{0}' to match.",
								module.Name, directory, mode, ancestor, thirdPartyMode);
						}
						break;
					}
				}
			}

			foreach ((DirectoryReference directory, UEBuildModule module, string mode) in claims)
			{
				moduleToLines[module].AddRange(GetAutoRTFMModuleDefaultsLines(targetToolChain, rootPathTables, mode, module.Name, directory));
			}
		}

		/// <summary>
		/// The .adm lines that declare a directory at a mode, one for each of its spellings.
		/// </summary>
		static IEnumerable<string> GetAutoRTFMModuleDefaultsLines(UEToolChain toolChain, AutoRTFMRootPathTables rootPathTables, string mode, string moduleName, DirectoryReference directory)
		{
			return rootPathTables.GetSpellings(toolChain, directory).Select(spelling => $"{mode} {moduleName} \"{spelling}\"");
		}

		/// <summary>
		/// Spells each .adm directory to match the include-path arguments of the compile environments that
		/// reach it. A subdirectory of the project directory is written once through the project roots,
		/// which every compile environment reaching it maps, while a subdirectory of an ExtraRootPath is
		/// written both through that root and by its host path.
		/// See Engine/Source/Runtime/AutoRTFM/Documentation/ModuleDefaults.md.
		/// </summary>
		internal sealed class AutoRTFMRootPathTables
		{
			/// <summary>
			/// The global table, with the project roots when the target has a project.
			/// </summary>
			readonly CppRootPaths _primaryRootPaths;

			/// <summary>
			/// Each distinct extra root, with the primary table extended by it alone.
			/// </summary>
			readonly List<(DirectoryReference Root, CppRootPaths RootPaths)> _extraRootPaths = [];

			/// <summary>
			/// Constructor
			/// </summary>
			/// <param name="globalRootPaths">The global compile environment's root paths</param>
			/// <param name="projectRootPaths">The project root paths that modules merge, empty for a target with no project</param>
			/// <param name="moduleExtraRootPaths">The ExtraRootPath of every module in the target</param>
			public AutoRTFMRootPathTables(CppRootPaths globalRootPaths, CppRootPaths projectRootPaths, IEnumerable<(string id, string path)?> moduleExtraRootPaths)
			{
				_primaryRootPaths = new(globalRootPaths);
				_primaryRootPaths.Merge(projectRootPaths);

				foreach ((string id, string path) extraRootPath in moduleExtraRootPaths.OfType<(string id, string path)>().Distinct())
				{
					DirectoryReference? root = DirectoryReference.FromString(extraRootPath.path);
					if (root != null)
					{
						CppRootPaths withExtra = new(_primaryRootPaths);
						withExtra.AddExtraPath(extraRootPath);
						_extraRootPaths.Add((root, withExtra));
					}
				}
			}

			/// <summary>
			/// Every distinct spelling of a directory, the primary one first.
			/// </summary>
			/// <param name="toolChain">The toolchain whose normalizer writes the include-path arguments</param>
			/// <param name="directory">The directory to spell</param>
			/// <returns>The distinct spellings of the directory</returns>
			public List<string> GetSpellings(UEToolChain toolChain, DirectoryReference directory)
			{
				List<string> spellings = [toolChain.NormalizeCommandLinePath(directory, _primaryRootPaths)];
				foreach ((DirectoryReference root, CppRootPaths rootPaths) in _extraRootPaths)
				{
					if (directory.IsUnderDirectory(root))
					{
						string spelling = toolChain.NormalizeCommandLinePath(directory, rootPaths);
						if (!spellings.Contains(spelling, StringComparer.Ordinal))
						{
							spellings.Add(spelling);
						}
					}
				}
				return spellings;
			}
		}

		/// <summary>
		/// The innermost of `directories` that contains `directory` or is `directory` itself, or null when
		/// none of them does. Innermost is what matters, because the compiler matches the longest directory
		/// prefix, so that is the entry a file under `directory` would resolve to.
		/// </summary>
		static DirectoryReference? FindOwningDirectory(DirectoryReference directory, Dictionary<string, UEBuildModule> directories)
		{
			for (DirectoryReference? candidate = directory; candidate != null; candidate = candidate.ParentDirectory)
			{
				if (directories.ContainsKey(candidate.FullName))
				{
					return candidate;
				}
			}
			return null;
		}

		/// <summary>
		/// The third-party library directories that hold no .Build.cs, and so have no
		/// module to attribute their declarations to even though the Engine/Source include path reaches them
		/// from anywhere. Declaring them keeps them out of the undeclared-mode diagnostic, which is there to
		/// catch a missing module dependency and has nothing to say about a directory with no module.
		///
		/// A library holding a .Build.cs anywhere beneath it is left out, so this never shadows a mode a
		/// module publishes. The caller declares these at AutoRTFMModuleSettings.GlobalDefaultMode, so that an undeclared
		/// directory and an undeclared module answer alike.
		/// </summary>
		HashSet<DirectoryReference> GetUnownedThirdPartyDirectories()
		{
			HashSet<DirectoryReference> thirdPartyRoots = [.. Unreal.GetExtensionDirs(Unreal.EngineDirectory, "Source/ThirdParty")];
			thirdPartyRoots.UnionWith(Unreal.GetExtensionDirs(ProjectDirectory, "Source/ThirdParty"));

			// A no-op for a directory the rules assemblies already scanned, which is all of them in a normal
			// build, and what gives Rules.Get below something to answer with when one was missed.
			UnrealBuildBase.Rules.Populate(thirdPartyRoots);

			HashSet<DirectoryReference> libraries = [];
			foreach (DirectoryReference root in thirdPartyRoots)
			{
				foreach (DirectoryItem library in DirectoryItem.GetItemByDirectoryReference(root).EnumerateDirectories())
				{
					libraries.Add(library.Location);
				}
			}

			foreach (FileReference rulesFile in UnrealBuildBase.Rules.Get(thirdPartyRoots, UnrealBuildBase.Rules.RulesFileType.Module))
			{
				for (DirectoryReference? directory = rulesFile.Directory; directory != null; directory = directory.ParentDirectory)
				{
					if (libraries.Remove(directory))
					{
						break;
					}
				}
			}

			return libraries;
		}

		void CreateStripExportsActions(UEToolChain targetToolChain, TargetMakefileBuilder makefileBuilder, CppCompileEnvironment compileEnvironment)
		{
			FileReference commandPath;
			if (OperatingSystem.IsWindows())
			{
#pragma warning disable CA1308 // Normalize strings to uppercase
				commandPath = FileReference.Combine(Unreal.EngineDirectory, "Binaries", "Win64", "UnrealBuildAccelerator", RuntimeInformation.ProcessArchitecture.ToString().ToLowerInvariant(), "UbaObjTool.exe");
#pragma warning restore CA1308 // Normalize strings to uppercase
			}
			else if (OperatingSystem.IsLinux())
			{
				if (RuntimeInformation.ProcessArchitecture == Architecture.X64)
				{
					commandPath = FileReference.Combine(Unreal.EngineDirectory, "Binaries", "Linux", "UnrealBuildAccelerator", "UbaObjTool");
				}
				else if (RuntimeInformation.ProcessArchitecture == Architecture.Arm64)
				{
					commandPath = FileReference.Combine(Unreal.EngineDirectory, "Binaries", "LinuxArm64", "UnrealBuildAccelerator", "UbaObjTool");
				}
				else
				{
					throw new PlatformNotSupportedException();
				}
			}
			else if (OperatingSystem.IsMacOS())
			{
				commandPath = FileReference.Combine(Unreal.EngineDirectory, "Binaries", "Mac", "UnrealBuildAccelerator", "UbaObjTool");
			}
			else
			{
				throw new PlatformNotSupportedException();
			}

			HashSet<FileItem> allObjects = [.. Binaries.SelectMany(x => x.InputObjects)];
			SortedSet<FileItem> allExis = new(allObjects.Select(x => FileItem.GetItemByFileReference(x.Location.ChangeExtension(".exi"))), FileItem.SortByPath);

			void CreateGenerateExportsAction(FileReference output, UEBuildBinaryType binaryType, IEnumerable< FileItem> toStrip, DirectoryReference intermediateDirectory)
			{
				string name = output.GetFileNameWithoutExtension();

				SortedSet<FileItem> toStripExis = new(toStrip.Select(x => FileItem.GetItemByFileReference(x.Location.ChangeExtension(".exi"))), FileItem.SortByPath);
				SortedSet<FileItem> otherExis = new(allExis, FileItem.SortByPath);
				otherExis.ExceptWith(toStripExis);

				string Normalize(FileReference file) => targetToolChain.NormalizeCommandLinePath(file, compileEnvironment.RootPaths);

				FileItem exportsRsp = FileItem.GetItemByFileReference(FileReference.Combine(intermediateDirectory, $"{name}.exports.rsp"));
				string ext = targetToolChain.GetExtraLinkFileExtension();
				FileReference outputFile = FileReference.Combine(intermediateDirectory, $"{name}.exports.{ext}");

				FileReference? importLib = targetToolChain.GetMergedModulesImportLibPath(intermediateDirectory, output);

				List<string> arguments =
				[
					.. toStripExis.Select(path => $"/S:{Normalize(path.Location)}"),
					.. otherExis.Select(path => $"/D:{Normalize(path.Location)}"),
					$"/O:{Normalize(outputFile)}",
					$"/T:{Platform}",
					$"/M:{name}",
					..targetToolChain.GetExtraLinkFileAdditionalSymbols(binaryType).Select(symbol=> $"/E:{symbol}"),
				];
				bool writeRadObj = Rules.WindowsPlatform.bAllowRadObj && UEBuildPlatform.IsPlatformInGroup(Platform, UnrealPlatformGroup.Windows);

				string extension = output.GetExtension();
				if (!String.IsNullOrEmpty(extension))
				{
					arguments.Add($"/EXT:{extension}");
				}
				
				if (importLib != null)
				{
					DirectoryReference.CreateDirectory(importLib.Directory);
					arguments.Add($"/L:{Normalize(importLib)}");
				}
				
				arguments.AddRange(targetToolChain.GetMergedModulesAdditionalOptions());

				makefileBuilder.CreateIntermediateTextFile(exportsRsp, arguments);

				Action exportsAction = makefileBuilder.CreateAction(ActionType.Link);

				exportsAction.PrerequisiteItems.UnionWith(allExis);
				exportsAction.PrerequisiteItems.Add(exportsRsp);
				exportsAction.ProducedItems.Add(FileItem.GetItemByFileReference(outputFile));
				if (importLib != null)
				{
					exportsAction.ProducedItems.Add(FileItem.GetItemByFileReference(importLib));
				}
				exportsAction.CommandPath = commandPath;
				exportsAction.CommandArguments = $"@\"{Normalize(exportsRsp.Location)}\"{(writeRadObj ? $" {ISPCToolChain.RadObjAdditionalOptions}" : String.Empty)}";
				exportsAction.CommandDescription = "GenerateExports";
				exportsAction.WorkingDirectory = Unreal.EngineSourceDirectory;
				exportsAction.StatusDescription = name;
				exportsAction.CanExecuteRemotely = false; // Can run remotely but is so fast so it would be a waste
				exportsAction.ArtifactMode = ArtifactMode.Enabled;
				exportsAction.RootPaths = compileEnvironment.RootPaths;
				exportsAction.CacheBucket = ISPCToolChain.GetCacheBucket(Rules, compileEnvironment);
				exportsAction.UBACompressOutputs = Rules.bAllowUbaCompression;
				exportsAction.UBANoWriteOutputs = !Rules.bUbaWriteToDisk;

				makefileBuilder.AddOutputFiles(exportsAction.ProducedItems);
			}

			foreach (UEBuildBinary binary in Binaries.Where(x => x.StripUnusedExports))
			{
				CreateGenerateExportsAction(binary.OutputFilePaths.First(), binary.Type, binary.InputObjects, binary.IntermediateDirectory);
			}
		}

		void CreateWriteMetadataAction(TargetMakefileBuilder makefileBuilder, string statusDescription, FileReference infoFile, WriteMetadataTargetInfo info, IEnumerable<FileItem> prerequisiteItems)
		{
			List<FileReference> producedItems = [.. info.FileToManifest.Keys, .. info.FileToLoadOrderManifest.Keys, .. info.FileToClassManifestInputs.Keys, .. info.FileToExecutableClassManifestInputs.Keys];

			if (info.Version != null && info.VersionFile != null)
			{
				producedItems.Add(info.VersionFile);
			}
			if (info.ReceiptFile != null)
			{
				producedItems.Add(info.ReceiptFile);
			}

			if (!producedItems.Any(x => Unreal.IsFileInstalled(x)))
			{
				// Save the info file, but deliberately do not add a prerequisite from the action onto it unless we're updating the
				// target file. Since the outputs are not target specific, but the input file is always beneath the project intermediate
				// directory (even for the engine), it will cause -NoEngineChanges to block the build when updated. The behavior we want
				// is just to depend on the engine DLL timestamps. Instead, we add a makefile dependency on it, causing it to be
				// regenerated if missing, and only add it as a prereq if we're updating the .target file.
				FileItem infoFileItem = FileItem.GetItemByFileReference(infoFile);
				byte[] infoBytes = JsonSerializer.SerializeToUtf8Bytes(info, WriteMetadataMode.s_serializerOptions);
				DirectoryReference.CreateDirectory(infoFile.Directory);
				FileReference.WriteAllBytesIfDifferent(infoFile, infoBytes);

				infoFileItem.ResetCachedInfo();
				makefileBuilder.AddInternalDependency(infoFileItem);

				// Get the argument list
				StringBuilder writeMetadataArguments = new();
				writeMetadataArguments.AppendFormat("-Input={0}", Utils.MakePathSafeToUseWithCommandLine(infoFile));
				writeMetadataArguments.AppendFormat(" -Version={0}", WriteMetadataMode.CurrentVersionNumber);
				if (Rules.NoManifestChanges)
				{
					writeMetadataArguments.Append(" -NoManifestChanges");
				}

				// Create the action. No UBT dependency, since it writes engine files that -NoEngineChanges guards.
				Action writeMetadataAction = makefileBuilder.CreateRecursiveAction<WriteMetadataMode>(ActionType.WriteMetadata, writeMetadataArguments.ToString(), dependsOnUnrealBuildTool: false);
				writeMetadataAction.StatusDescription = statusDescription;
				writeMetadataAction.UseActionHistory = false; // Different files for each target; do not want to invalidate based on this.
				writeMetadataAction.ProducedItems.UnionWith(producedItems.Select(x => FileItem.GetItemByFileReference(x)));
				writeMetadataAction.PrerequisiteItems.UnionWith(prerequisiteItems);

				if (info.Version == null && info.VersionFile != null)
				{
					writeMetadataAction.PrerequisiteItems.Add(FileItem.GetItemByFileReference(info.VersionFile));
				}

				// The version file must carry the build id that a target replacing its module manifests gets with each makefile, since
				// UBT reuses the version file's id for a build that sets no other.
				if (info.ReceiptFile != null || info.ReplaceModuleManifests)
				{
					// The info file holds tree paths, so depend on a root-independent stamp of it
					bool receiptNamesRoot = info.Receipt != null && info.Receipt.NamesRoot();
					FileItem stampFileItem = PortableRoot.WriteStamp(new FileReference(infoFile.FullName + ".stamp"), infoBytes, keepRoot: receiptNamesRoot);
					makefileBuilder.AddInternalDependency(stampFileItem);
					writeMetadataAction.PrerequisiteItems.Add(stampFileItem);
				}

				// Add the produced items as leaf nodes to be built
				makefileBuilder.AddOutputFiles(writeMetadataAction.ProducedItems);
			}
		}

		/// <summary>
		/// Gets the output directory for the main executable
		/// </summary>
		/// <returns>The executable directory</returns>
		public DirectoryReference GetExecutableDir()
		{
			DirectoryReference exeDir = Binaries[0].OutputDir;
			if (Platform == UnrealTargetPlatform.Mac && exeDir.FullName.EndsWith(".app/Contents/MacOS", System.StringComparison.Ordinal))
			{
				exeDir = exeDir.ParentDirectory!.ParentDirectory!.ParentDirectory!;
			}
			return exeDir;
		}

		/// <summary>
		/// Check that copying a file from one location to another does not violate rules regarding restricted folders
		/// </summary>
		/// <param name="targetFile">The destination location for the file</param>
		/// <param name="sourceFile">The source location of the file</param>
		/// <param name="logger">Logger for output</param>
		/// <returns>True if the copy is permitted, false otherwise</returns>
		bool CheckRestrictedFolders(FileReference targetFile, FileReference sourceFile, ILogger logger)
		{
			List<RestrictedFolder> targetRestrictedFolders = GetRestrictedFolders(targetFile);
			List<RestrictedFolder> sourceRestrictedFolders = GetRestrictedFolders(sourceFile);
			foreach (RestrictedFolder sourceRestrictedFolder in sourceRestrictedFolders)
			{
				if (!targetRestrictedFolders.Contains(sourceRestrictedFolder))
				{
					logger.LogError("Runtime dependency '{SourceFile}' is copied to '{TargetFile}', which does not contain a '{SourceRestrictedFolder}' folder.", sourceFile, targetFile, sourceRestrictedFolder);
					return false;
				}
			}
			return true;
		}

		/// <summary>
		/// Gets the restricted folders that the given file is in
		/// </summary>
		/// <param name="file">The file to test</param>
		/// <returns>List of restricted folders for the file</returns>
		List<RestrictedFolder> GetRestrictedFolders(FileReference file)
		{
			// Find the base directory for this binary
			DirectoryReference baseDir;
			if (file.IsUnderDirectory(Unreal.RootDirectory))
			{
				baseDir = Unreal.RootDirectory;
			}
			else if (ProjectDirectory != null && file.IsUnderDirectory(ProjectDirectory))
			{
				baseDir = ProjectDirectory;
			}
			else
			{
				return [];
			}

			// Find the restricted folders under the base directory
			return RestrictedFolders.FindPermittedRestrictedFolderReferences(baseDir, file.Directory);
		}

		/// <summary>
		/// Creates a toolchain for the current target. May be overridden by the target rules.
		/// </summary>
		/// <returns>New toolchain instance</returns>
		public UEToolChain CreateToolchain(UnrealTargetPlatform platform, ILogger logger)
		{
			if (Rules.ToolChainName == null)
			{
				return UEBuildPlatform.GetBuildPlatform(platform).CreateToolChain(Rules);
			}
			else
			{
				Type? toolchainType = Assembly.GetExecutingAssembly().GetType(String.Format("UnrealBuildTool.{0}", Rules.ToolChainName), false, true);
				if (toolchainType == null)
				{
					throw new BuildException("Unable to create toolchain '{0}'. Check that the name is correct.", Rules.ToolChainName);
				}
				return (UEToolChain)Activator.CreateInstance(toolchainType, Rules, logger)!;
			}
		}

		/// <summary>
		/// Cleans any stale modules that have changed output folder.
		/// 
		/// On Windows, the loader reads imported DLLs from the first location it finds them. If modules are moved from one place to another, we have to be sure to clean up the old versions
		/// so that they're not loaded accidentally causing unintuitive import errors.
		/// </summary>
		void CleanStaleModules(ILogger logger)
		{
			// Find all the output files
			HashSet<FileReference> outputFiles = [.. Binaries.SelectMany(x => x.OutputFilePaths)];

			// Build a map of base filenames to their full path
			Dictionary<string, FileReference> outputNameToLocation = new(StringComparer.InvariantCultureIgnoreCase);
			foreach (FileReference outputFile in outputFiles)
			{
				outputNameToLocation[outputFile.GetFileName()] = outputFile;
			}

			// Search all the output directories for files with a name matching one of our output files
			Parallel2.ForEach(outputFiles.Select(x => x.Directory).Distinct().Where(DirectoryReference.Exists), outputDirectory =>
			{
				foreach (FileReference existingFile in DirectoryReference.EnumerateFiles(outputDirectory))
				{
					if (outputNameToLocation.TryGetValue(existingFile.GetFileName(), out FileReference? outputFile) && !outputFiles.Contains(existingFile))
					{
						logger.LogInformation("Deleting '{ExistingFile}' to avoid ambiguity with '{OutputFile}'", existingFile, outputFile);
						try
						{
							FileReference.Delete(existingFile);
						}
						catch (Exception ex)
						{
							logger.LogError("Unable to delete {File} ({Ex})", existingFile, ex.Message.TrimEnd());
						}
					}
				}
			});
		}

		/// <summary>
		/// Check whether a reference from an engine module to a plugin module is allowed. 'Temporary' hack until these can be fixed up properly.
		/// </summary>
		/// <param name="engineModuleName">Name of the engine module.</param>
		/// <param name="pluginModuleName">Name of the plugin module.</param>
		/// <returns>True if the reference is allowed.</returns>
		static bool IsEngineToPluginReferenceAllowed(string engineModuleName, string pluginModuleName)
		{
			if (engineModuleName == "AndroidDeviceDetection" && pluginModuleName == "TcpMessaging")
			{
				return true;
			}
			if (engineModuleName == "Voice" && pluginModuleName == "AndroidPermission")
			{
				return true;
			}
			return false;
		}

		/// <summary>
		/// Export the definition of this target to a JSON file
		/// </summary>
		/// <param name="outputFile">File to write to</param>
		/// <param name="actions">List of actions to export</param>
		public void ExportJson(FileReference outputFile, List<LinkedAction>? actions = null)
		{
			DirectoryReference.CreateDirectory(outputFile.Directory);
			using (JsonWriter writer = new(outputFile))
			{
				writer.WriteObjectStart();

				writer.WriteValue("Name", TargetName);
				writer.WriteValue("Configuration", Configuration.ToString());
				writer.WriteValue("Platform", Platform.ToString());
				if (ProjectFile != null)
				{
					writer.WriteValue("ProjectFile", ProjectFile.FullName);
				}

				writer.WriteArrayStart("Binaries");
				foreach (UEBuildBinary binary in Binaries)
				{
					writer.WriteObjectStart();
					binary.ExportJson(writer);
					writer.WriteObjectEnd();
				}
				writer.WriteArrayEnd();

				writer.WriteObjectStart("Modules");
				foreach (UEBuildModule module in _modules.Values)
				{
					writer.WriteObjectStart(module.Name);
					module.ExportJson(module.Binary?.OutputDir, GetExecutableDir(), writer);
					writer.WriteObjectEnd();
				}
				writer.WriteObjectEnd();

				if (actions != null)
				{
					writer.WriteArrayStart("Actions");
					Dictionary<LinkedAction, int> linkedActionToId = [];
					int counter = 0;
					foreach (LinkedAction action in actions)
					{
						linkedActionToId[action] = counter++;
					}
					foreach (LinkedAction action in actions)
					{
						if (action.StatusDescription != "...")
						{
							writer.WriteObjectStart();
							action.ExportJson(linkedActionToId, writer);
							writer.WriteObjectEnd();
						}
					}
					writer.WriteArrayEnd();
				}

				writer.WriteObjectEnd();
			}
		}

		/// <summary>
		/// Writes a header for the given binary that allows including headers from it in an external application
		/// </summary>
		/// <param name="binary">Binary to write a header for</param>
		/// <param name="headerFile">Path to the header to output</param>
		/// <param name="globalCompileEnvironment">The global compile environment for this target</param>
		/// <param name="logger"></param>
		static void WritePublicHeader(UEBuildBinary binary, FileReference headerFile, CppCompileEnvironment globalCompileEnvironment, ILogger logger)
		{
			DirectoryReference.CreateDirectory(headerFile.Directory);

			// Find all the public definitions from each module. We pass null as the source binary to AddModuleToCompileEnvironment, which forces all _API macros to 'export' mode
			List<string> definitions = [.. globalCompileEnvironment.Definitions];
			foreach (UEBuildModule module in binary.Modules)
			{
				module.AddModuleToCompileEnvironment(null, null, [], [], [], definitions, [], [], [], false, false);
			}

			// Write the header
			using (StreamWriter writer = new(headerFile.FullName))
			{
				writer.WriteLine($"// Definitions for {headerFile.GetFileNameWithoutAnyExtensions()}");
				writer.WriteLine();
				writer.WriteLine("#pragma once");
				writer.WriteLine();
				foreach (string definition in definitions)
				{
					int equalsIdx = definition.IndexOf('=', StringComparison.Ordinal);
					if (equalsIdx == -1)
					{
						writer.WriteLine(String.Format("#define {0} 1", definition));
					}
					else
					{
						writer.WriteLine(String.Format("#define {0} {1}", definition.Substring(0, equalsIdx), definition.Substring(equalsIdx + 1)));
					}
				}
			}
			logger.LogInformation("Written public header to {HeaderFile}", headerFile);
		}

		/// <summary>
		/// Check for EULA violation dependency issues.
		/// </summary>
		private void CheckForEULAViolation(ILogger logger)
		{
			if (TargetType != TargetType.Editor && TargetType != TargetType.Program && Configuration == UnrealTargetConfiguration.Shipping &&
				Rules.bCheckLicenseViolations)
			{
				bool licenseViolation = false;
				foreach (UEBuildBinary binary in Binaries)
				{
					IEnumerable<UEBuildModule> allDependencies = binary.GetAllDependencyModules(true, false);
					IEnumerable<UEBuildModule> nonRedistModules = allDependencies.Where((dependencyModule) =>
							!IsRedistributable(dependencyModule) && dependencyModule.Name != AppName
						);

					if (nonRedistModules.Any())
					{
						IEnumerable<UEBuildModule> nonRedistDeps = allDependencies.Where((dependantModule) =>
							dependantModule.GetDirectDependencyModules().Intersect(nonRedistModules).Any()
						);
						string message = String.Format("Non-editor build cannot depend on non-redistributable modules. {0} depends on '{1}'.", binary.ToString(), String.Join("', '", nonRedistModules));
						if (nonRedistDeps.Any())
						{
							message = String.Format("{0}\nDependant modules '{1}'", message, String.Join("', '", nonRedistDeps));
						}
						if (Rules.bBreakBuildOnLicenseViolation)
						{
							logger.LogError("ERROR: {Message}", message);
						}
						else
						{
							logger.LogWarning("WARNING: {Message}", message);
						}
						licenseViolation = true;
					}
				}
				if (Rules.bBreakBuildOnLicenseViolation && licenseViolation)
				{
					throw new BuildException("Non-editor build cannot depend on non-redistributable modules.");
				}
			}
		}

		/// <summary>
		/// Tells if this module can be redistributed.
		/// </summary>
		public static bool IsRedistributable(UEBuildModule module)
		{
			if (module.Rules != null && module.Rules.IsRedistributableOverride.HasValue)
			{
				return module.Rules.IsRedistributableOverride.Value;
			}

			if (module.RulesFile != null)
			{
				foreach (DirectoryReference extensionDir in Unreal.GetExtensionDirs(Unreal.EngineDirectory))
				{
					DirectoryReference sourceDeveloperDir = DirectoryReference.Combine(extensionDir, "Source/Developer");
					if (module.RulesFile.IsUnderDirectory(sourceDeveloperDir))
					{
						return false;
					}

					DirectoryReference sourceEditorDir = DirectoryReference.Combine(extensionDir, "Source/Editor");
					if (module.RulesFile.IsUnderDirectory(sourceEditorDir))
					{
						return false;
					}
				}
			}

			return true;
		}
		bool CanPluginBeMerged(UEBuildPlugin plugin)
		{
			if (Rules.MergePluginsExcluded.Contains(plugin.Name))
			{
				return false;
			}
			else if (Rules.MergeOnlyGameFeatures)
			{
				DirectoryReference gameFeaturesDir = DirectoryReference.Combine(ProjectDirectory, "Plugins", "GameFeatures");
				return plugin.File.IsUnderDirectory(gameFeaturesDir);
			}
			else
			{
				return true;
			}
		}

		/// <summary>
		/// Picks the single module in a binary that emits the PerModuleInline file, preferring one that supplies its own
		/// PER_MODULE_INLINE_FILE over Core's default.
		/// </summary>
		/// <param name="binary">The binary to pick a module for</param>
		private static void SetPerModuleInline(UEBuildBinary binary)
		{
			binary.PrimaryModule.CreatePerModuleFile = false;

			Queue<(UEBuildModule Module, UEBuildModule Source)> queue = new();
			HashSet<UEBuildModule> visited = [];

			// Queue up primary module and all direct dependencies
			queue.Enqueue((binary.PrimaryModule, binary.PrimaryModule));
			foreach (UEBuildModule m in binary.Modules)
			{
				if (visited.Add(m))
				{
					queue.Enqueue((m, m));
				}
			}

			// Search for non-engine PerModuleInlineFile..
			while (queue.Count > 0)
			{
				(UEBuildModule Module, UEBuildModule Source) current = queue.Dequeue();
				if (current.Module.RulesFile.IsUnderDirectory(Unreal.EngineDirectory))
				{
					continue;
				}
				if (current.Module.Rules.PublicDefinitions.Exists(x => x.StartsWith("PER_MODULE_INLINE_FILE", StringComparison.Ordinal)))
				{
					((UEBuildModuleCPP)current.Source).CreatePerModuleFile = true;
					return;
				}

				foreach (UEBuildModule? dep in current.Module.PublicDependencyModules!.Union(current.Module.PrivateDependencyModules!))
				{
					if (visited.Add(dep))
					{
						queue.Enqueue((dep, current.Source));
					}
				}
			}

			// No non-engine PerModuleInline files found, fall back to Core or primary module
			UEBuildModuleCPP module = binary.Modules.OfType<UEBuildModuleCPP>().FirstOrDefault(x => x.Name == "Core") ?? binary.PrimaryModule;
			module.CreatePerModuleFile = true;
		}

		/// <summary>
		/// Dynamically merge modules into libraries based on target settings
		/// </summary>
		/// <param name="logger"></param>
		[SuppressMessage("Maintainability", "CA1505:Avoid unmaintainable code", Justification = "@TODO Refactor into smaller methods")]
		protected void SetupMergeModules(ILogger logger)
		{
			void MergeModulesToDLL(string name, IEnumerable<UEBuildModuleCPP> modules)
			{
				if (!modules.Any())
				{
					return;
				}

				IEnumerable<UEBuildModuleCPP> modulesList = modules;
				UEBuildBinary mergedBinary = CreateDynamicLibraryForModules(name, modulesList);
				foreach (UEBuildModuleCPP module in modules)
				{
					module.Binary = mergedBinary;
					module.CreatePerModuleFile = false;
				}
				Binaries.Add(mergedBinary);
			}

			void MergeModulesToLaunch(IEnumerable<UEBuildModuleCPP> modules)
			{
				if (!modules.Any())
				{
					return;
				}
				foreach (UEBuildModuleCPP module in modules)
				{
					Binaries[0].AddModule(module);
					module.Binary = Binaries[0];
					module.CreatePerModuleFile = false;
				}
			}

			void ConsumeModules(string name, IEnumerable<UEBuildModuleCPP> modules)
			{
				if (Rules.MergePluginsLaunch.Contains(name))
				{
					MergeModulesToLaunch(modules);
				}
				else
				{
					MergeModulesToDLL(name, modules);
				}
			}

			void GetPluginDependencies(UEBuildPlugin plugin, ref HashSet<UEBuildPlugin> dependencies, bool shouldOnlyFollowCode = false, bool hasUsersWithSourceCode = false)
			{
				if (plugin.Modules.Count != 0)
				{
					hasUsersWithSourceCode = true;
				}

				foreach (PluginReferenceDescriptor dependency in plugin.Info.Descriptor.Plugins ?? [])
				{
					if (!Rules.ShouldIgnorePluginDependency(plugin.Info, dependency))
					{
						IEnumerable<UEBuildPlugin> dependentPluginCandidates = (plugin.Dependencies ?? []).Where(x => x.Name == dependency.Name);
						if (dependentPluginCandidates.Any())
						{
							UEBuildPlugin dependentPlugin = dependentPluginCandidates.First();

							bool shouldFollowPlugin = (CanPluginBeMerged(dependentPlugin) && !shouldOnlyFollowCode) || hasUsersWithSourceCode;

							if (!dependencies.Contains(dependentPlugin) && shouldFollowPlugin)
							{
								dependencies.Add(dependentPlugin);
								GetPluginDependencies(dependentPlugin, ref dependencies, shouldOnlyFollowCode, hasUsersWithSourceCode);
							}
						}
					}
				}
			}
		
			void GetModulesDependenciesRecursively(IEnumerable<UEBuildModuleCPP> modules, ref HashSet<UEBuildModuleCPP> needed)
			{
				IEnumerable<UEBuildModuleCPP> cppModules = modules.OfType<UEBuildModuleCPP>();

				foreach (UEBuildModuleCPP item in cppModules)
				{
					if (needed.Add(item))
					{
						if (item.PrivateDependencyModules != null && item.PrivateDependencyModules.Count > 0)
						{
							GetModulesDependenciesRecursively(item.PrivateDependencyModules.OfType<UEBuildModuleCPP>(), ref needed);
						}

						if (item.PublicDependencyModules != null && item.PublicDependencyModules.Count > 0)
						{
							GetModulesDependenciesRecursively(item.PublicDependencyModules.OfType<UEBuildModuleCPP>(), ref needed);
						}
					}
				}
			}

			UEBuildBinary executableBinary = Binaries[0];
			executableBinary.AllowExports = true; // Need to export symbols because other binaries might depend on this. (They will be stripped anyway if not used)

			UEBuildModuleCPP launchModule = executableBinary.PrimaryModule;
			HashSet<UEBuildModuleCPP> allModules = [.. Binaries.SelectMany(x => x.Modules.OfType<UEBuildModuleCPP>().Where(x => x != launchModule))];

			if ((Rules.MergePlugins.Any() || Rules.MergePluginsShared.Any()) && BuildPlugins != null)
			{
				// Dependency rules:
				// - Regular (non-shared) merged libraries cannot contain plugins that are dependencies of other merged libraries.
				// - Regular (non-shared) merged libraries can depend on any number of shared merged libraries.
				// - Shared merged libraries cannot have dependencies other than the base executable to avoid circularity.
				// - Plugins that are part of no merged library will be pulled into the executable *with their dependencies*, so they should be minimized.
				// - Some plugins are organizational in nature and should be ignored for dependencies.

				// Config setup:
				// - Rules.MergePlugin represents merged libraries: everything in that plugin, direct plugin dependencies and dependent modules.
				// - Rules.MergePluginsShared represents shared merged libraries: same as above, except it's a list of plugins, and plugins in a merged library are excluded.
				// - Rules.MergePluginsIgnored: plugins ignored during the merging process.
				// - Rules.MergePluginsExcluded: plugins explicitly removed from all merged libraries.

				Dictionary<string, HashSet<UEBuildPlugin>> pluginGroups = [];
				Dictionary<string, HashSet<UEBuildPlugin>> pluginGroupDependencies = [];
				HashSet<string> unbuiltRootGroups = [];

				// A root that is configured for merging still owns its library even when the root plugin itself is not built.
				PluginInfo? FindRootPluginInfo(string name) => RulesAssembly.EnumeratePlugins().FirstOrDefault(x => x.Name == name)?.ChoiceVersion;

				// We want the ability to add entire root GFPs to a shared library without a separate dedicated library.
				// If there's a sharing rule but no root library, we'll add a fake root here, and later on remap its contents to the shared one.
				List<string> rootPluginsToMerge = [];
				Dictionary<string, string> rootPluginRemappings = [];
				foreach (string name in Rules.MergePlugins)
				{
					rootPluginsToMerge.Add(name);
				}
				foreach (KeyValuePair<string, IEnumerable<string>> sharedGroupRule in Rules.MergePluginsShared)
				{
					foreach (string name in sharedGroupRule.Value)
					{
						if ((BuildPlugins.Any(x => x.Name == name) || FindRootPluginInfo(name) != null) && !Rules.MergePlugins.Contains(name))
						{
							rootPluginsToMerge.Add(name);
							rootPluginRemappings.Add(name, sharedGroupRule.Key);
						}
					}
				}

				// When processing root GFPs, we add the plugin and direct dependencies to a plugin group.
				// Groups will then be expanded with indirect dependencies.
				foreach (string name in rootPluginsToMerge)
				{
					UEBuildPlugin? plugin = BuildPlugins.FirstOrDefault(x => x.Name == name);
					if (plugin != null)
					{
						if (CanPluginBeMerged(plugin))
						{
							HashSet<UEBuildPlugin> self = [plugin];
							HashSet<UEBuildPlugin> dependencies = [];
							GetPluginDependencies(plugin, ref dependencies, false);

							pluginGroups.Add(name, self);
							pluginGroupDependencies.Add(name, dependencies);

							logger.LogInformation("{Name}: setup for merging with {NumDependencies} total dependencies", name, dependencies.Count);
						}
						continue;
					}

					PluginInfo? rootInfo = FindRootPluginInfo(name);
					if (rootInfo == null)
					{
						logger.LogInformation("{Name}: setup for merging but not found", name);
						continue;
					}

					// Same walk as GetPluginDependencies would do from the root plugin, started from the descriptor's direct references instead
					HashSet<UEBuildPlugin> unbuiltRootDependencies = [];
					foreach (PluginReferenceDescriptor dependency in rootInfo.Descriptor.Plugins ?? [])
					{
						if (dependency.Enabled && dependency.IsEnabledForPlatform(Platform) && dependency.IsEnabledForTargetConfiguration(Configuration) && dependency.IsEnabledForTarget(TargetType)
							&& !Rules.ShouldIgnorePluginDependency(rootInfo, dependency))
						{
							UEBuildPlugin? dependentPlugin = BuildPlugins.FirstOrDefault(x => x.Name == dependency.Name);
							if (dependentPlugin != null && CanPluginBeMerged(dependentPlugin) && unbuiltRootDependencies.Add(dependentPlugin))
							{
								GetPluginDependencies(dependentPlugin, ref unbuiltRootDependencies, false);
							}
						}
					}

					pluginGroups.Add(name, []);
					pluginGroupDependencies.Add(name, unbuiltRootDependencies);
					if (!rootPluginRemappings.ContainsKey(name))
					{
						unbuiltRootGroups.Add(name);
					}

					logger.LogInformation("{Name}: setup for merging with {NumDependencies} total dependencies (root plugin not built)", name, unbuiltRootDependencies.Count);
				}

				// Set up shared dynamic libraries with an empty group
				foreach (KeyValuePair<string, IEnumerable<string>> sharedGroupRule in Rules.MergePluginsShared)
				{
					pluginGroups.Add(sharedGroupRule.Key, []);
				}

				// Expand dependencies from the roots
				HashSet<UEBuildPlugin> seenPlugins = [];
				foreach (KeyValuePair<string, HashSet<UEBuildPlugin>> group in pluginGroups)
				{
					void AddPluginToGroup(UEBuildPlugin plugin, string groupName)
					{
						logger.LogDebug("{PluginName}: added to plugin group {GroupName}", plugin.Name, groupName);

						pluginGroups[groupName].Add(plugin);

						if (plugin.Dependencies != null)
						{
							ProcessPluginsRecursively(groupName, plugin.Dependencies);
						}
					}

					void ProcessPluginsRecursively(string groupName, HashSet<UEBuildPlugin> plugins)
					{
						foreach (UEBuildPlugin plugin in plugins)
						{
							if (!seenPlugins.Contains(plugin) && CanPluginBeMerged(plugin))
							{
								IEnumerable<string> groupsWithPlugin = pluginGroupDependencies.Where(x => x.Value.Contains(plugin)).Select(x => x.Key);

								// A root that isn't built has no library, so no plugin is attributed to it alone
								if (unbuiltRootGroups.Contains(groupName) && groupsWithPlugin.Count() == 1)
								{
									continue;
								}

								seenPlugins.Add(plugin);

								// Plugin is unique to this group
								if (groupsWithPlugin.Count() == 1)
								{
									AddPluginToGroup(plugin, groupName);
								}

								// Plugin is shared
								else
								{
									IEnumerable<KeyValuePair<string, IEnumerable<string>>> sharedGroupCandidates =
										Rules.MergePluginsShared.Where(x => x.Value.Intersect(groupsWithPlugin).Count() == groupsWithPlugin.Count());

									if (sharedGroupCandidates.Any())
									{
										sharedGroupCandidates = sharedGroupCandidates.OrderByDescending(x => x.Value.Count());
										KeyValuePair<string, IEnumerable<string>> sharedGroupRule = sharedGroupCandidates.First();

										AddPluginToGroup(plugin, sharedGroupRule.Key);
									}
									else
									{
										logger.LogDebug("{PluginName}: unmergeable", plugin.Name);
									}
								}
							}
						}
					}

					// There's only one entry here at this point, or none for a root that is not built, whose walked dependencies seed the group instead
					HashSet<UEBuildPlugin>? dependencies = group.Value.FirstOrDefault()?.Dependencies ?? pluginGroupDependencies.GetValueOrDefault(group.Key);
					if (dependencies != null)
					{
						ProcessPluginsRecursively(group.Key, dependencies);
					}
				}

				// Process the remapping rules for fully shared root GFPs.
				foreach (KeyValuePair<string, string> remapping in rootPluginRemappings)
				{
					string source = remapping.Key;
					string destination = remapping.Value;

					pluginGroups[destination].UnionWith(pluginGroups[source]);
					pluginGroups.Remove(source);
				}

				// At this point, we have to exclude any code that falls under remaining unmergeable plugins, dependencies included.
				// We need that because there is no way the executable can depend on a merged library, and this remaining chunk would always be loaded as its own library.
				IEnumerable<UEBuildPlugin> ignoredPlugins = BuildPlugins.Where(x => Rules.MergePluginsIgnored.Contains(x.Name));
				HashSet<UEBuildPlugin> unmergablePlugins = [.. BuildPlugins.Except(ignoredPlugins).Except(pluginGroups.SelectMany(x => x.Value))];
				unmergablePlugins.UnionWith(BuildPlugins.Where(x => Rules.MergePluginsExcluded.Contains(x.Name)));

				// Update unmergeable plugins by accounting for their dependencies
				Dictionary<UEBuildPlugin, HashSet<string>> unmergeablePluginDependencies = [];
				foreach (UEBuildPlugin plugin in unmergablePlugins)
				{
					HashSet<UEBuildPlugin> dependencies = [];
					bool shouldFollowEveryDependency = Rules.MergePluginsExcluded.Contains(plugin.Name);
					GetPluginDependencies(plugin, ref dependencies, !shouldFollowEveryDependency);

					foreach (UEBuildPlugin dependency in dependencies)
					{
						if (!unmergeablePluginDependencies.TryGetValue(dependency, out HashSet<string>? value))
						{
							HashSet<string> pluginNames = [plugin.Name];
							unmergeablePluginDependencies.Add(dependency, pluginNames);
						}
						else
						{
							value.Add(plugin.Name);
						}
					}
				}

				// Report unmergeable dependencies
				unmergablePlugins = [.. unmergablePlugins.Union(unmergeablePluginDependencies.Keys)];
				foreach (KeyValuePair<UEBuildPlugin, HashSet<string>> dependency in unmergeablePluginDependencies)
				{
					if (CanPluginBeMerged(dependency.Key))
					{
						if (dependency.Key.Modules.Count != 0)
						{
							logger.LogDebug("{PluginName}: unmergeable (dependency of: {DependantPluginNames})", dependency.Key, String.Join(",", dependency.Value));
						}
					}
				}

				logger.LogInformation("Found a total of {NumPlugins} plugins to merge", pluginGroups.SelectMany(x => x.Value).Count());

				// Remove unmergable plugin modules from plugin modules and create a set of all plugin modules
				HashSet<UEBuildModuleCPP> allPluginModules = [];
				foreach (KeyValuePair<string, HashSet<UEBuildPlugin>> item in pluginGroups)
				{
					// Find all modules for the unique plugins to be merged, except those that were unmergable due to being a dependency of an unmerged plugin
					item.Value.ExceptWith(unmergablePlugins);
					IEnumerable<UEBuildModuleCPP> pluginModules = item.Value.SelectMany(x => x.Modules).Distinct();

					allPluginModules.UnionWith(pluginModules);
				}

				// create a set of leftover modules from all modules after removing plugin modules
				HashSet<UEBuildModuleCPP> allLeftoverModules = [.. allModules];
				allLeftoverModules.ExceptWith(allPluginModules);

				// create a set of all dependencies of leftover modules
				HashSet<UEBuildModuleCPP> allLeftoverDependencies = [];
				GetModulesDependenciesRecursively(allLeftoverModules.OfType<UEBuildModuleCPP>(), ref allLeftoverDependencies);

				Dictionary<string, IEnumerable<ModuleRules>> moduleGroups = [];
				Dictionary<string, Dictionary<string, List<string>>> rootPluginUsageMap = [];
				if (Rules.bReportModuleMergingData)
				{
					// The merge walks above only record the edges they follow, so the report walks the direct plugin references instead.
					// References from a configured root are kept even when that root is not built or the target filtered the reference out,
					// with a label saying so, since they still explain what a plugin belongs to.
					Dictionary<string, UEBuildPlugin> buildPluginsByName = BuildPlugins.ToDictionary(x => x.Name, StringComparer.OrdinalIgnoreCase);
					HashSet<string> rootNames = [.. Rules.MergePlugins.Concat(Rules.MergePluginsShared.SelectMany(x => x.Value))];
					Dictionary<string, List<(string User, string Label)>> pluginUsers = [];

					foreach (PluginInfo user in RulesAssembly.EnumeratePlugins().Select(x => x.ChoiceVersion).OfType<PluginInfo>())
					{
						buildPluginsByName.TryGetValue(user.Name, out UEBuildPlugin? userPlugin);
						if (userPlugin == null && !rootNames.Contains(user.Name))
						{
							continue;
						}

						foreach (PluginReferenceDescriptor reference in user.Descriptor.Plugins ?? [])
						{
							if (!reference.Enabled || !buildPluginsByName.TryGetValue(reference.Name, out UEBuildPlugin? dependency))
							{
								continue;
							}

							string label;
							if (userPlugin == null)
							{
								label = "not built";
							}
							else if (Rules.ShouldIgnorePluginDependency(user, reference))
							{
								if (!rootNames.Contains(user.Name))
								{
									continue;
								}
								label = "reference ignored";
							}
							else if ((userPlugin.Dependencies?.Contains(dependency) ?? false) && reference.IsEnabledForPlatform(Platform) && reference.IsEnabledForTargetConfiguration(Configuration) && reference.IsEnabledForTarget(TargetType))
							{
								label = "";
							}
							else
							{
								continue;
							}

							if (!pluginUsers.TryGetValue(reference.Name, out List<(string User, string Label)>? value))
							{
								value = [];
								pluginUsers.Add(reference.Name, value);
							}

							value.Add((user.Name, label));
						}
					}

					// prepare the merged modules group data for validation by the game
					moduleGroups.Add("", allLeftoverDependencies.Select(x => x.Rules));
					foreach (UEBuildModuleCPP module in allLeftoverDependencies)
					{
						UEBuildPlugin? plugin = BuildPlugins.FirstOrDefault(x => x.Modules.Contains(module));
						if (plugin == null)
						{
							continue;
						}

						Dictionary<string, List<string>> roots = [];
						HashSet<string> seen = [];

						void AddRoot(string label, List<string> rootPath)
						{
							if (!roots.TryGetValue(label, out List<string>? existingPath) || rootPath.Count < existingPath.Count)
							{
								roots[label] = rootPath;
							}
						}

						// Walks up the references to the roots that own this plugin. Excluded plugins are terminal: they are always loaded, so they alone explain
						// why their dependencies are not merged. A configured root with code (a shared-library member) can also be a dependency, so the walk continues past it.
						void FindRootUsers(string name, List<string> path)
						{
							path = [.. path, name];
							seen.Add(name);

							if (Rules.MergePluginsExcluded.Contains(name))
							{
								AddRoot($"{name} [excluded]", path);
								return;
							}
							if (rootPluginsToMerge.Contains(name))
							{
								AddRoot(name, path);
							}

							List<(string User, string Label)>? users = pluginUsers.GetValueOrDefault(name);
							foreach ((string user, string label) in users ?? [])
							{
								if (label.Length > 0)
								{
									AddRoot($"{user} [{label}]", [.. path, user]);
								}
								else if (!seen.Contains(user))
								{
									FindRootUsers(user, path);
								}
							}
							if (users == null && !rootPluginsToMerge.Contains(name))
							{
								PluginDescriptor descriptor = buildPluginsByName[name].Descriptor;
								AddRoot(descriptor.NoCode && descriptor.NoGameFeatureContent ? $"{name} [root not configured for merging]" : $"{name} [no root]", path);
							}
						}

						FindRootUsers(plugin.Name, []);
						rootPluginUsageMap.Add(module.Name, roots);
					}
				}

				// Remove all leftover dependencies from plugin modules
				// then remove remaining plugin modules from all modules set
				// then merge the module into a binary and update plugin modules in all modules to that binary
				foreach (KeyValuePair<string, HashSet<UEBuildPlugin>> item in pluginGroups)
				{
					// Find all modules for the unique plugins to be merged, except those that were unmergable due to being a dependency of an unmerged plugin
					HashSet<UEBuildModuleCPP> pluginModules = [.. item.Value.SelectMany(x => x.Modules)];

					pluginModules.ExceptWith(allLeftoverDependencies);
					allModules.ExceptWith(pluginModules);
					moduleGroups.Add(item.Key, pluginModules.Select(x => x.Rules));

					ConsumeModules(item.Key, pluginModules);
				}

				if (Rules.bReportModuleMergingData)
				{
					Rules.ReportMergedModules(moduleGroups, rootPluginUsageMap);
				}
			}

			List<UEBuildModuleCPP> engineModules = [];
			HashSet<UEBuildModuleCPP> excludedModules = [];

			// Exclude the Instrumentation module from merging so it stays as its own small DLL.
			// Its symbols are dllimport'd by PerModuleInline.inl in every other DLL, so it needs
			// a standalone import library. Combined with ModuleSymbolVisibility = VisibileForDll
			// in Instrumentation.Build.cs to ensure DLLEXPORT even with bMergeModules.
			allModules.RemoveWhere(m => m.Name == "Instrumentation");

			HashSet<UEBuildModuleCPP> standaloneModules = [.. allModules.Where(m => !m.Rules.bAllowModuleMerging)];

			// A merged library loads everything it depends on at startup, so dependents at any depth stay out as well.
			int previousStandaloneCount;
			do
			{
				previousStandaloneCount = standaloneModules.Count;
				standaloneModules.UnionWith([.. allModules.Where(m => m.PublicDependencyModules!.Concat(m.PrivateDependencyModules!).Any(d => d is UEBuildModuleCPP cppModule && standaloneModules.Contains(cppModule)))]);
			}
			while (standaloneModules.Count != previousStandaloneCount);

			if (standaloneModules.Count > 0)
			{
				logger.LogDebug("Keeping {NumModules} modules out of the merged libraries (bAllowModuleMerging): {ModuleNames}", standaloneModules.Count, String.Join(", ", standaloneModules.Select(x => x.Name).Order()));
			}

			foreach (UEBuildModuleCPP standaloneModule in standaloneModules)
			{
				// Standalone modules import each other across library boundaries, and bMergeModules hides module symbols.
				if (standaloneModule.Rules.ModuleSymbolVisibility == ModuleRules.SymbolVisibility.Default)
				{
					standaloneModule.Rules.ModuleSymbolVisibility = ModuleRules.SymbolVisibility.VisibileForDll;
				}
			}

			allModules.ExceptWith(standaloneModules);

			// Collect engine modules and find the ones that are explicitly moved to common
			foreach (UEBuildModuleCPP m in allModules)
			{
				if (!m.RulesFile.IsUnderDirectory(Unreal.EngineDirectory))
				{
					continue;
				}
				if (Rules.MergeAdditionalCommonModules.Contains(m.Name))
				{
					excludedModules.Add(m);
				}
				else
				{
					engineModules.Add(m);
				}
			}

			// Find all the engine modules that depends on the ones that was moved to common and move them too
			if (excludedModules.Count != 0)
			{
				while (engineModules.RemoveAll((m) =>
				{
					foreach (UEBuildModule m2 in m.PublicDependencyModules!.Union(m.PrivateDependencyModules!))
					{
						if (!excludedModules.Contains(m2))
						{
							continue;
						}
						excludedModules.Add(m);
						return true;
					}
					return false;
				}) != 0)
				{
				}
			}

			// Merge remaining engine modules
			ConsumeModules("Engine", engineModules);

			// Merge remaining modules to common set
			IEnumerable<UEBuildModuleCPP> commonModules = allModules.Except(engineModules);
			ConsumeModules("Common", commonModules);

			// Remove any binaries that no longer have modules due to merging
			Binaries.ForEach(x => x.Modules.RemoveAll(y => y.Binary != x));
			Binaries.RemoveAll(x => x.Modules.Count == 0);

			// Set module that should pull in PerModuleInline file
			Binaries.ForEach(SetPerModuleInline);
		}

		/// <summary>
		/// Links each plugin that sets MergeModules in its descriptor into a single binary, instead of one binary per module.
		/// Unlike SetupMergeModules this never moves modules across plugin boundaries, so it needs no target configuration.
		/// </summary>
		/// <param name="logger"></param>
		private void SetupPluginModuleMerging(ILogger logger)
		{
			List<UEBuildBinary> mergedBinaries = [];

			foreach ((PluginInfo plugin, List<UEBuildModuleCPP> pluginModules) in FindPluginModulesToMerge())
			{
				// Modules bound to the executable can't be relinked into a merged library. Precompiled modules can: the descriptor
				// travels with the plugin, so prebuilt binaries were produced by this same merge and already match.
				List<UEBuildModuleCPP> unmergableModules = [.. pluginModules
					.Where(x => x.Binary == Binaries[0] || x.Binary?.Type != UEBuildBinaryType.DynamicLinkLibrary)];
				if (unmergableModules.Count > 0)
				{
					logger.LogWarning("Plugin '{PluginName}' sets MergeModules but module(s) {ModuleNames} cannot be merged, so the plugin is left unmerged.",
						plugin.Name, String.Join(", ", unmergableModules.Select(x => x.Name)));
					continue;
				}

				UEBuildModuleCPP primaryModule = SelectPluginPrimaryModule(plugin, pluginModules);

				IEnumerable<UEBuildModuleCPP> modulesInOtherSubFolders = pluginModules.Where(x => x.Rules.BinariesSubFolder != primaryModule.Rules.BinariesSubFolder);
				if (modulesInOtherSubFolders.Any())
				{
					logger.LogWarning("Plugin '{PluginName}' sets MergeModules but module(s) {ModuleNames} declare a different BinariesSubFolder to '{PrimaryModuleName}'. The merged binary uses '{BinariesSubFolder}'.",
						plugin.Name, String.Join(", ", modulesInOtherSubFolders.Select(x => x.Name)), primaryModule.Name, primaryModule.Rules.BinariesSubFolder);
				}

				UEBuildBinary mergedBinary = CreateDynamicLibraryForPlugin(plugin, pluginModules, primaryModule);
				foreach (UEBuildModuleCPP module in pluginModules)
				{
					module.Binary = mergedBinary;
					module.CreatePerModuleFile = false;
				}
				Binaries.Add(mergedBinary);
				mergedBinaries.Add(mergedBinary);

				logger.LogDebug("Plugin '{PluginName}': merged {NumModules} modules into {BinaryName} ({ModuleNames})",
					plugin.Name, pluginModules.Count, mergedBinary.OutputFilePath.GetFileName(), String.Join(", ", pluginModules.Select(x => x.Name)));
			}

			if (mergedBinaries.Count == 0)
			{
				return;
			}

			// Remove any binaries that no longer have modules due to merging
			Binaries.ForEach(x => x.Modules.RemoveAll(y => y.Binary != x));
			Binaries.RemoveAll(x => x.Modules.Count == 0);

			mergedBinaries.ForEach(SetPerModuleInline);

			// A plugin name that collides with an unrelated module name in this target produces two binaries with the same file name in
			// different directories. Grouping by file name rather than full path is what catches that, since the loader keys on file name.
			List<IGrouping<string, UEBuildBinary>> collisions = [.. Binaries
				.SelectMany(x => x.OutputFilePaths.Select(y => (Name: y.GetFileName(), Binary: x)))
				.GroupBy(x => x.Name, x => x.Binary, StringComparer.OrdinalIgnoreCase)
				.Where(x => x.Distinct().Count() > 1)];
			foreach (IGrouping<string, UEBuildBinary> collision in collisions)
			{
				logger.LogError("Merging plugin modules produced two binaries named '{OutputFileName}': {PrimaryModuleNames}. Rename the plugin or the conflicting module.",
					collision.Key, String.Join(", ", collision.Distinct().Select(x => x.PrimaryModule.Name)));
			}
			if (collisions.Count > 0)
			{
				throw new BuildException("Errors merging plugin modules.");
			}
		}

		/// <summary>
		/// Includes plugins outside <see cref="BuildPlugins"/>: bBuildAllModules builds unenabled plugins' modules too, and
		/// targets sharing a build environment must agree on the layout.
		/// </summary>
		/// <returns>Modules to merge for each plugin, in plugin name then descriptor order</returns>
		private List<(PluginInfo Plugin, List<UEBuildModuleCPP> Modules)> FindPluginModulesToMerge()
		{
			IEnumerable<PluginInfo> plugins = _modules.Values
				.OfType<UEBuildModuleCPP>()
				.Select(x => x.Rules._plugin)
				.OfType<PluginInfo>()
				.Where(x => x.Descriptor.MergeModules)
				.Distinct()
				.OrderBy(x => x.Name, StringComparer.Ordinal);

			List<(PluginInfo, List<UEBuildModuleCPP>)> pluginModules = [];
			foreach (PluginInfo plugin in plugins)
			{
				// Descriptor modules only, so referenced modules stay out of the plugin's binary
				List<UEBuildModuleCPP> modules = [.. (plugin.Descriptor.Modules ?? [])
					.Select(x => _modules.GetValueOrDefault(x.Name) as UEBuildModuleCPP)
					.OfType<UEBuildModuleCPP>()
					.Where(x => x.Rules._plugin == plugin && x.Binary != null)];

				if (modules.Count > 0)
				{
					pluginModules.Add((plugin, modules));
				}
			}
			return pluginModules;
		}

		/// <summary>
		/// Chooses which of a plugin's modules owns the merged binary. The primary module determines the intermediate and output
		/// directories, whether the binary counts as a game binary in the module manifest, and which module stays hot reloadable.
		/// </summary>
		/// <param name="plugin">The plugin being merged</param>
		/// <param name="pluginModules">Candidates for the primary module</param>
		/// <returns>The module to use as the primary module</returns>
		private static UEBuildModuleCPP SelectPluginPrimaryModule(PluginInfo plugin, List<UEBuildModuleCPP> pluginModules)
		{
			UEBuildModuleCPP? moduleNamedAfterPlugin = pluginModules.FirstOrDefault(x => x.Name.Equals(plugin.Name, StringComparison.Ordinal));
			if (moduleNamedAfterPlugin != null)
			{
				return moduleNamedAfterPlugin;
			}

			int CountDependentsWithinPlugin(UEBuildModuleCPP module) => pluginModules.Count(x =>
				(x.PublicDependencyModules ?? []).Contains(module) || (x.PrivateDependencyModules ?? []).Contains(module));

			return pluginModules.OrderByDescending(CountDependentsWithinPlugin).ThenBy(x => x.Name, StringComparer.Ordinal).First();
		}

		/// <summary>
		/// Creates a dynamic library holding every module of the given plugin, named after the plugin and output alongside the
		/// per-module libraries it replaces. Does not add the binary to the target.
		/// </summary>
		/// <param name="plugin">The plugin to create a binary for</param>
		/// <param name="pluginModules">Modules the binary will hold</param>
		/// <param name="primaryModule">The module that owns the binary</param>
		/// <returns>The new binary</returns>
		private UEBuildBinary CreateDynamicLibraryForPlugin(PluginInfo plugin, List<UEBuildModuleCPP> pluginModules, UEBuildModuleCPP primaryModule)
		{
			DirectoryReference outputDirectory = DirectoryReference.Combine(GetBaseOutputDirectory(primaryModule.Rules), "Binaries", Platform.ToString());
			if (!String.IsNullOrEmpty(primaryModule.Rules.BinariesSubFolder))
			{
				outputDirectory = DirectoryReference.Combine(outputDirectory, primaryModule.Rules.BinariesSubFolder);
			}

			// Only stay in DebugGame if every merged module can be built for it, since they now share one output path.
			UnrealTargetConfiguration moduleConfiguration = Configuration;
			if (Configuration == UnrealTargetConfiguration.DebugGame && !pluginModules.All(x => x.Rules.Context.CanBuildDebugGame))
			{
				moduleConfiguration = UnrealTargetConfiguration.Development;
			}

			FileReference baseBinaryPath = FileReference.Combine(outputDirectory, MakeBinaryFileName($"{AppName}{Rules.DecoratedSeparator}{plugin.Name}", Rules.DecoratedSeparator, Platform, moduleConfiguration, Architectures, Rules.UndecoratedConfiguration, UEBuildBinaryType.DynamicLinkLibrary));
			List<FileReference> outputFilePaths = UEBuildPlatform.GetBuildPlatform(Platform).FinalizeBinaryPaths(baseBinaryPath, ProjectFile, Rules);

			UEBuildBinary binary = new(
				type: UEBuildBinaryType.DynamicLinkLibrary,
				outputFilePaths: outputFilePaths,
				intermediateDirectory: primaryModule.IntermediateDirectory,
				allowExports: true,
				buildAdditionalConsoleApp: false,
				buildConsoleAppOnly: false,
				primaryModule: primaryModule,
				usePrecompiled: pluginModules.All(x => x.Rules.bUsePrecompiled)
			);

			binary.Modules.AddRange(pluginModules.Where(x => x != primaryModule));
			return binary;
		}

		/// <summary>
		/// Setup target before build. This method finds dependencies, sets up global environment etc.
		/// </summary>
		public void PreBuildSetup(ILogger logger)
		{
			// Describe what's being built.
			logger.LogDebug("Building {AppName} - {TargetName} - {Platform} - {Configuration}", AppName, TargetName, Platform, Configuration);

			// The embedded manifest is per-target data compiled into Projects, so it needs a per-target Projects module
			if (Rules.EmbedPluginDescriptors.Any() && (Rules.bBuildEditor || UseSharedBuildEnvironment || (Rules.Type == TargetType.Program && !Rules.bCompileWithPluginSupport)))
			{
				throw new BuildLogEventException("EmbedPluginDescriptors is set on target '{TargetName}', which builds the editor, uses a shared build environment, or is a program without plugin support. It requires a non-editor target with a unique build environment, and plugin support for programs.", TargetName);
			}

			// Setup the target's binaries.
			SetupBinaries(logger);

			// Setup the target's modules referenced in the .uproject
			SetupProjectModules(logger);

			// Setup the target's plugins
			SetupPlugins(logger);

			// Add the plugin binaries to the build
			foreach (UEBuildPlugin plugin in BuildPlugins!)
			{
				foreach (UEBuildModuleCPP module in plugin.Modules)
				{
					AddModuleToBinary(module);
				}
			}

			// Add all of the extra modules, including game modules, that need to be compiled along
			// with this app.  These modules are always statically linked in monolithic targets, but not necessarily linked to anything in modular targets,
			// and may still be required at runtime in order for the application to load and function properly!
			AddExtraModules(logger);

			// Create all the modules referenced by the existing binaries
			UEBuildModule CreateModuleDelegate(string name, ReferenceChain refChain) => FindOrCreateModuleByName(name, refChain, logger);
			ReferenceChain refChain = ReferenceChain.From(TargetName);
			foreach (UEBuildBinary binary in Binaries)
			{
				foreach (UEBuildModule module in binary.Modules)
				{
					module.RecursivelyCreateModules(CreateModuleDelegate, refChain, logger);
				}
			}

			// Cache dependencies since we can do this in parallel for all modules
			if (ShouldCompileMonolithic())
			{
				UEBuildModule.CacheDependenciesForStableTopologicalSort(Binaries.SelectMany(b => b.Modules.Take(1)));
			}
			else
			{
				UEBuildModule.CacheDependenciesForStableTopologicalSort(_modules.Values.OfType<UEBuildModuleCPP>());
			}

			// Bind every referenced C++ module to a binary
			for (int idx = 0; idx < Binaries.Count; idx++)
				{
					IEnumerable<UEBuildModule> dependencyModules = Binaries[idx].GetAllDependencyModules(true, true);
					foreach (UEBuildModule dependencyModule in dependencyModules)
					{
						if (dependencyModule.Binary == null && dependencyModule is UEBuildModuleCPP dependencyModuleCpp) // Do type check here, much faster than in enumerable
						{
							AddModuleToBinary(dependencyModuleCpp);
						}
					}
				}

			// Add all the modules to the target if necessary.
			if (Rules.bBuildAllModules)
			{
				AddAllValidModulesToTarget(logger);
			}

			// Merge modules into fewer libraries if requested.
			if (Rules.bMergeModules)
			{
				SetupMergeModules(logger);
			}
			else if (!CompileMonolithic)
			{
				SetupPluginModuleMerging(logger);
			}

			// Add the external and non-C++ referenced modules to the binaries that reference them.
			// Note, we want to add them sorted since we want binary modules to be sorted
			foreach (UEBuildBinary binary in Binaries)
			{
				for (int i=0, e= binary.Modules.Count; i!=e; ++i)
				{
					if (binary.Modules[i] is UEBuildModuleCPP module)
					{
						foreach (UEBuildModule referencedModule in module.GetUnboundReferences())
						{
							binary.AddModule(referencedModule);
						}
					}
				}
			}

			if (Rules.bCheckDelegateLifetime)
			{
				// Add library name information for code in dynamic libraries.
				if (Rules.bMergeModules)
				{
					foreach (UEBuildModuleCPP module in _modules.Values.OfType<UEBuildModuleCPP>())
					{
						if (module.Binary != null && module.Binary.Type == UEBuildBinaryType.DynamicLinkLibrary)
						{
							module.Rules.PrivateDefinitions.Add($"UE_DYNAMIC_LIBRARY_NAME=\"{module.Binary.OutputFilePaths[0].GetFileName()}\"");
						}
					}
				}
			}

			bool anyValidationErrors = false;

			// Allow each platform to run any needed validation on the plugins.
			using (UbtTracer.StartActiveSpan("UEBuildTarget.PreBuildSetup().ValidatePlugins"))
			{
				anyValidationErrors |= ValidatePlugins(logger);
			}

			// Allow each platform to run any needed validation on the module.
			// ie: iOS/macOS do a static library version build check for unsupported clang version builds.
			using (UbtTracer.StartActiveSpan("UEBuildTarget.PreBuildSetup().ValidateModules"))
			{
				anyValidationErrors |= ValidateModules(logger);
			}

			if (anyValidationErrors)
			{
				throw new BuildException("Errors validating plugins or modules.");
			}

			if (!CompileMonolithic)
			{
				if (UEBuildPlatform.GetBuildPlatform(Platform).ShouldCreateImportLibrariesSeparately())
				{
					// Create import libraries/stubs for all binaries ahead of time, since linking binaries often causes bottlenecks.
					foreach (UEBuildBinary binary in Binaries)
					{
						binary.SetCreateImportLibrarySeparately(true);
					}
				}
				else
				{
					// On other platforms markup all the binaries containing modules with circular references
					foreach (UEBuildModule module in _modules.Values.Where(x => x.Binary != null))
					{
						foreach (string circularlyReferencedModuleName in module.Rules.CircularlyReferencedDependentModules)
						{
							UEBuildModule? circularlyReferencedModule;
							if (_modules.TryGetValue(circularlyReferencedModuleName, out circularlyReferencedModule) && circularlyReferencedModule.Binary != null)
							{
								circularlyReferencedModule.Binary.SetCreateImportLibrarySeparately(true);
							}
						}
					}
				}
			}
		}

		/// <summary>
		/// Base name (without extension) of the script written next to the makefile for pre-clean steps
		/// </summary>
		public const string PreCleanScriptPrefix = "PreClean";

		/// <summary>
		/// Base name (without extension) of the script written next to the makefile for post-clean steps
		/// </summary>
		public const string PostCleanScriptPrefix = "PostClean";

		/// <summary>
		/// Writes a script for the pre-clean steps next to the target's makefile, so a clean can run it without loading the makefile.
		/// </summary>
		public void CreatePreCleanScript()
		{
			List<Tuple<string[], UEBuildPlugin?>> preCleanCommandBatches = [];
			if (ProjectDescriptor?.PreCleanSteps != null)
			{
				AddCustomBuildSteps(ProjectDescriptor.PreCleanSteps, null, preCleanCommandBatches);
			}
			if (Rules.PreCleanSteps.Count > 0)
			{
				preCleanCommandBatches.Add(new Tuple<string[], UEBuildPlugin?>([.. Rules.PreCleanSteps], null));
			}
			foreach (UEBuildPlugin buildPlugin in BuildPlugins!.Where(x => x.Descriptor.PreCleanSteps != null))
			{
				AddCustomBuildSteps(buildPlugin.Descriptor.PreCleanSteps!, buildPlugin, preCleanCommandBatches);
			}
			WriteCleanScript(PreCleanScriptPrefix, preCleanCommandBatches);
		}

		/// <summary>
		/// Writes a script for the post-clean steps next to the target's makefile, so a clean can run it without loading the makefile.
		/// </summary>
		public void CreatePostCleanScript()
		{
			List<Tuple<string[], UEBuildPlugin?>> postCleanCommandBatches = [];
			if (ProjectDescriptor?.PostCleanSteps != null)
			{
				AddCustomBuildSteps(ProjectDescriptor.PostCleanSteps, null, postCleanCommandBatches);
			}
			if (Rules.PostCleanSteps.Count > 0)
			{
				postCleanCommandBatches.Add(new Tuple<string[], UEBuildPlugin?>([.. Rules.PostCleanSteps], null));
			}
			foreach (UEBuildPlugin buildPlugin in BuildPlugins!.Where(x => x.Descriptor.PostCleanSteps != null))
			{
				AddCustomBuildSteps(buildPlugin.Descriptor.PostCleanSteps!, buildPlugin, postCleanCommandBatches);
			}
			WriteCleanScript(PostCleanScriptPrefix, postCleanCommandBatches);
		}

		/// <summary>
		/// Writes a single combined script next to the target's makefile from the given command batches, expanding all variables.
		/// Any existing script with this prefix is removed when there are no commands, so a clean never runs an out-of-date script.
		/// </summary>
		private void WriteCleanScript(string filePrefix, List<Tuple<string[], UEBuildPlugin?>> commandBatches)
		{
			DirectoryReference directory = TargetMakefile.GetLocation(ProjectFile, TargetName, Platform, Architectures, Configuration, IntermediateEnvironment).Directory;
			string scriptExtension = (BuildHostPlatform.Current.Platform == UnrealTargetPlatform.Win64) ? ".bat" : ".sh";
			FileReference scriptFile = FileReference.Combine(directory, $"{filePrefix}{scriptExtension}");

			List<string> commands = [];
			foreach (Tuple<string[], UEBuildPlugin?> commandBatch in commandBatches)
			{
				Dictionary<string, string> variables = GetTargetVariables(commandBatch.Item2);
				foreach (string command in commandBatch.Item1)
				{
					commands.Add(Utils.ExpandVariables(command, variables));
				}
			}

			if (commands.Count == 0)
			{
				if (FileReference.Exists(scriptFile))
				{
					FileReference.Delete(scriptFile);
				}
				return;
			}

			List<string> contents = [];
			if (BuildHostPlatform.Current.Platform == UnrealTargetPlatform.Win64)
			{
				contents.Add("@echo off");
			}
			contents.AddRange(commands);

			DirectoryReference.CreateDirectory(scriptFile.Directory);
			File.WriteAllLines(scriptFile.FullName, contents);
		}

		/// <summary>
		/// Creates scripts for executing the pre-build scripts
		/// </summary>
		public FileReference[] CreatePreBuildScripts()
		{
			// Find all the pre-build steps
			List<Tuple<string[], UEBuildPlugin?>> preBuildCommandBatches = [];
			if (ProjectDescriptor != null && ProjectDescriptor.PreBuildSteps != null)
			{
				AddCustomBuildSteps(ProjectDescriptor.PreBuildSteps, null, preBuildCommandBatches);
			}
			if (Rules.PreBuildSteps.Count > 0)
			{
				preBuildCommandBatches.Add(new Tuple<string[], UEBuildPlugin?>([.. Rules.PreBuildSteps], null));
			}
			foreach (UEBuildPlugin buildPlugin in BuildPlugins!.Where(x => x.Descriptor.PreBuildSteps != null))
			{
				AddCustomBuildSteps(buildPlugin.Descriptor.PreBuildSteps!, buildPlugin, preBuildCommandBatches);
			}
			return WriteCustomBuildStepScripts(BuildHostPlatform.Current.Platform, ProjectIntermediateDirectory, "PreBuild", preBuildCommandBatches);
		}

		/// <summary>
		/// Creates scripts for executing post-build steps
		/// </summary>
		/// <returns>Array of post-build scripts</returns>
		private FileReference[] CreatePostBuildScripts()
		{
			// Find all the post-build steps
			List<Tuple<string[], UEBuildPlugin?>> postBuildCommandBatches = [];
			if (!Rules.bDisableLinking)
			{
				if (ProjectDescriptor != null && ProjectDescriptor.PostBuildSteps != null)
				{
					AddCustomBuildSteps(ProjectDescriptor.PostBuildSteps, null, postBuildCommandBatches);
				}
				if (Rules.PostBuildSteps.Count > 0)
				{
					postBuildCommandBatches.Add(new Tuple<string[], UEBuildPlugin?>([.. Rules.PostBuildSteps], null));
				}
				foreach (UEBuildPlugin buildPlugin in BuildPlugins!.Where(x => x.Descriptor.PostBuildSteps != null))
				{
					AddCustomBuildSteps(buildPlugin.Descriptor.PostBuildSteps!, buildPlugin, postBuildCommandBatches);
				}
			}
			return WriteCustomBuildStepScripts(BuildHostPlatform.Current.Platform, ProjectIntermediateDirectory, "PostBuild", postBuildCommandBatches);
		}

		/// <summary>
		/// Adds custom build steps from the given JSON object to the list of command batches
		/// </summary>
		/// <param name="buildSteps">The custom build steps</param>
		/// <param name="plugin">The plugin to associate with these commands</param>
		/// <param name="commandBatches">List to receive the command batches</param>
		private static void AddCustomBuildSteps(CustomBuildSteps buildSteps, UEBuildPlugin? plugin, List<Tuple<string[], UEBuildPlugin?>> commandBatches)
		{
			string[]? commands;
			if (buildSteps.TryGetCommands(BuildHostPlatform.Current.Platform, out commands))
			{
				commandBatches.Add(Tuple.Create(commands, plugin));
			}
		}

		/// <summary>
		/// Gets a list of variables that can be expanded in paths referenced by this target
		/// </summary>
		/// <param name="plugin">The current plugin</param>
		/// <returns>Map of variable names to values</returns>
		internal Dictionary<string, string> GetTargetVariables(UEBuildPlugin? plugin)
		{
			Dictionary<string, string> variables = [];
			variables.Add("RootDir", Unreal.RootDirectory.FullName);
			variables.Add("EngineDir", Unreal.EngineDirectory.FullName);
			variables.Add("ProjectDir", ProjectDirectory.FullName);
			variables.Add("TargetName", TargetName);
			variables.Add("TargetPlatform", Platform.ToString());
			variables.Add("TargetArchitectures", Architectures.ToString());
			variables.Add("TargetConfiguration", Configuration.ToString());
			variables.Add("TargetType", TargetType.ToString());
			if (ProjectFile != null)
			{
				variables.Add("ProjectFile", ProjectFile.FullName);
			}
			if (plugin != null)
			{
				variables.Add("PluginDir", plugin.Directory.FullName);
			}
			variables.Add("BinaryDir", Binaries[0].OutputDir.FullName);
			return variables;
		}

		/// <summary>
		/// Write scripts containing the custom build steps for the given host platform
		/// </summary>
		/// <param name="hostPlatform">The current host platform</param>
		/// <param name="directory">The output directory for the scripts</param>
		/// <param name="filePrefix">Bare prefix for all the created script files</param>
		/// <param name="commandBatches">List of custom build steps, and their matching PluginInfo (if appropriate)</param>
		/// <returns>List of created script files</returns>
		private FileReference[] WriteCustomBuildStepScripts(UnrealTargetPlatform hostPlatform, DirectoryReference directory, string filePrefix, List<Tuple<string[], UEBuildPlugin?>> commandBatches)
		{
			List<FileReference> scriptFiles = [];
			foreach (Tuple<string[], UEBuildPlugin?> commandBatch in commandBatches)
			{
				// Find all the standard variables
				Dictionary<string, string> variables = GetTargetVariables(commandBatch.Item2);

				// Get the output path to the script
				string scriptExtension = (hostPlatform == UnrealTargetPlatform.Win64) ? ".bat" : ".sh";
				FileReference scriptFile = FileReference.Combine(directory, String.Format("{0}-{1}{2}", filePrefix, scriptFiles.Count + 1, scriptExtension));

				// Write it to disk
				List<string> contents = [];
				if (hostPlatform == UnrealTargetPlatform.Win64)
				{
					contents.Insert(0, "@echo off");
				}
				foreach (string command in commandBatch.Item1)
				{
					contents.Add(Utils.ExpandVariables(command, variables));
				}
				if (!DirectoryReference.Exists(scriptFile.Directory))
				{
					DirectoryReference.CreateDirectory(scriptFile.Directory);
				}
				File.WriteAllLines(scriptFile.FullName, contents);

				// Add the output file to the list of generated scripts
				scriptFiles.Add(scriptFile);
			}
			return [.. scriptFiles];
		}

		/// <summary>
		/// Finds a list of module names which can be hot-reloaded
		/// </summary>
		/// <returns>Set of module names</returns>
		private HashSet<string> GetHotReloadModuleNames(TargetDescriptor targetDescriptor)
		{
			HashSet<string> hotReloadModuleNames = new(StringComparer.OrdinalIgnoreCase);
			if (Rules.bAllowHotReload && !ShouldCompileMonolithic())
			{
				// Legacy hot reload cannot reload modules from the executable binary
				IEnumerable<UEBuildBinary> validBinaries = targetDescriptor.HotReloadMode == HotReloadMode.FromEditor || targetDescriptor.HotReloadMode == HotReloadMode.FromIDE
					? Binaries.Skip(1)
					: Binaries;
				foreach (UEBuildBinary binary in validBinaries)
				{
					IEnumerable<UEBuildModule> gameModules = binary.FindHotReloadModules();

					// Hot reload renames a module's library by substituting a suffix into its file name, which can't work for a module
					// whose name isn't in the merged library's file name.
					if (binary.Modules.OfType<UEBuildModuleCPP>().Count() > 1)
					{
						gameModules = gameModules.Where(x => x == binary.PrimaryModule);
					}

					if (gameModules.Any())
					{
						if (!Unreal.IsProjectInstalled() || EnabledPlugins!.Where(x => x.Type == PluginType.Mod).Any(x => binary.OutputFilePaths[0].IsUnderDirectory(x.Directory)))
						{
							hotReloadModuleNames.UnionWith(gameModules.OfType<UEBuildModuleCPP>().Where(x => !x.Rules.bUsePrecompiled).Select(x => x.Name));
						}
					}
				}
			}
			return hotReloadModuleNames;
		}

		/// <summary>
		/// Determines which modules can be used to create shared PCHs
		/// </summary>
		/// <param name="originalBinaries">The list of binaries</param>
		/// <param name="globalCompileEnvironment">The compile environment. The shared PCHs will be added to the SharedPCHs list in this.</param>
		/// <param name="logger">Logger for output</param>
		public void FindSharedPCHs(List<UEBuildBinary> originalBinaries, CppCompileEnvironment globalCompileEnvironment, ILogger logger)
		{
			// Find how many other shared PCH modules each module depends on, and use that to sort the shared PCHs by reverse order of size.
			HashSet<UEBuildModuleCPP> sharedPCHModules = [];
			foreach (UEBuildBinary binary in originalBinaries)
			{
				foreach (UEBuildModuleCPP module in binary.Modules.OfType<UEBuildModuleCPP>())
				{
					if (module.Rules.SharedPCHHeaderFile != null)
					{
						sharedPCHModules.Add(module);
					}
				}
			}

			// Find a priority for each shared PCH, determined as the number of other shared PCHs it includes.
			SortedDictionary<string, (int, PrecompiledHeaderTemplate)> sharedPCHModuleToPriority = [];
			Parallel2.ForEach(sharedPCHModules, sharedPCHModule =>
			{
				using ObjectPooled<HashSet<UEBuildModule>> rented = HashSetPool<UEBuildModule>.Rent();
				HashSet<UEBuildModule> dependencies = rented.Value;
				sharedPCHModule.GetAllDependencyModulesForPCH(dependencies, false);
				dependencies.IntersectWith(sharedPCHModules);

				// TODO This is bad.. unfortunately does circular dependency logic not working when getting dependency modules
				// If we have Engine with circular dependency on UnrealEd but then is included via some other module, then we're screwed
				foreach (string circularDependency in sharedPCHModule.Rules.CircularlyReferencedDependentModules)
				{
					if (_modules.TryGetValue(circularDependency, out UEBuildModule? module))
					{
						dependencies.Remove(module);
					}
				}
				int dependencyCount = dependencies.Count;
				PrecompiledHeaderTemplate template = sharedPCHModule.CreateSharedPCHTemplate(this, globalCompileEnvironment, logger);
				lock (sharedPCHModuleToPriority)
				{
					sharedPCHModuleToPriority.Add(sharedPCHModule.Name, (dependencyCount, template));
				}
			});

			// Create the shared PCH modules, in order
			List<PrecompiledHeaderTemplate> orderedSharedPCHModules = globalCompileEnvironment.SharedPCHs;
			foreach (PrecompiledHeaderTemplate template in sharedPCHModuleToPriority.OrderByDescending(x => x.Value.Item1).Select(v => v.Value.Item2))
			{
				orderedSharedPCHModules.Add(template);
			}

			// Print the ordered list of shared PCHs
			if (orderedSharedPCHModules.Count > 0)
			{
				logger.LogDebug("Found {SharedPCHModulesCount} shared PCH headers (listed in order of preference):", sharedPCHModules.Count);
				foreach (PrecompiledHeaderTemplate sharedPCHModule in orderedSharedPCHModules)
				{
					logger.LogDebug("	{ModuleName}", sharedPCHModule.Module.Name);
				}
			}
		}

		/// <summary>
		/// Creates all the shared PCH instances before processing the modules
		/// </summary>
		/// <param name="target">The target being built</param>
		/// <param name="toolChain">The toolchain to build with</param>
		/// <param name="originalBinaries">The list of binaries</param>
		/// <param name="globalCompileEnvironment">The compile environment. The shared PCHs will be added to the SharedPCHs list in this.</param>
		/// <param name="logger">Logger for output</param>
		/// <param name="graph">List of build actions</param>
		public static void CreateSharedPCHInstances(ReadOnlyTargetRules target, UEToolChain toolChain, List<UEBuildBinary> originalBinaries, CppCompileEnvironment globalCompileEnvironment, IActionGraphBuilder graph, ILogger logger)
		{
			int numSharedPCHs = globalCompileEnvironment.SharedPCHs.Count;
			if (!target.bUsePCHFiles || numSharedPCHs == 0)
			{
				return;
			}

			ConcurrentBag<Tuple<UEBuildModuleCPP, CppCompileEnvironment>>[] moduleInfos = new ConcurrentBag<Tuple<UEBuildModuleCPP, CppCompileEnvironment>>[numSharedPCHs];
			for (int sharedPCHIndex = 0; sharedPCHIndex < numSharedPCHs; sharedPCHIndex++)
			{
				moduleInfos[sharedPCHIndex] = [];
			}

			// Sometimes it is one binary with lots of modules, sometimes it is lots of binaries with one module each
			Parallel2.ForEach(originalBinaries, binary =>
			{
				CppCompileEnvironment binaryCompileEnvironment = binary.CreateBinaryCompileEnvironment(globalCompileEnvironment);

				Parallel2.ForEach(binary.Modules.OfType<UEBuildModuleCPP>(), module =>
				{
					CppCompileEnvironment moduleCompileEnvironment = module.CreateModuleCompileEnvironment(target, binaryCompileEnvironment, logger);

					// Is it using a private PCH?
					if (module.Rules.PrivatePCHHeaderFile != null && (module.Rules.PCHUsage == ModuleRules.PCHUsageMode.NoSharedPCHs || module.Rules.PCHUsage == ModuleRules.PCHUsageMode.UseExplicitOrSharedPCHs))
					{
						return;
					}

					// Is it using no PCH?
					if (module.Rules.PCHUsage == ModuleRules.PCHUsageMode.NoPCHs)
					{
						return;
					}

					if (!moduleCompileEnvironment.IsBuildingLibrary && module.Rules.PCHUsage != ModuleRules.PCHUsageMode.NoSharedPCHs)
					{
						// Find all the dependencies of this module
						using ObjectPooled<HashSet<UEBuildModule>> rented = HashSetPool<UEBuildModule>.Rent();
						HashSet<UEBuildModule> referencedModules = rented.Value;
						module.GetAllDependencyModules([], referencedModules, includeDynamicallyLoaded: false, forceCircular: false, onlyDirectDependencies: true);

						// Find the first shared PCH module we can use
						int sharedPCHIndex = moduleCompileEnvironment.SharedPCHs.FindIndex(x => referencedModules.Contains(x.Module));
						if (sharedPCHIndex != -1 && globalCompileEnvironment.SharedPCHs[sharedPCHIndex].IsValidFor(moduleCompileEnvironment))
						{
							moduleInfos[sharedPCHIndex].Add(new Tuple<UEBuildModuleCPP, CppCompileEnvironment>(module, moduleCompileEnvironment));
						}
					}
				});
			});

			// Create the PCH instances
			for (int sharedPCHIndex = numSharedPCHs - 1; sharedPCHIndex >= 0; sharedPCHIndex--)
			{
				foreach (Tuple<UEBuildModuleCPP, CppCompileEnvironment> moduleInfo in moduleInfos[sharedPCHIndex])
				{
					moduleInfo.Item1.FindOrCreateSharedPCH(toolChain, globalCompileEnvironment.SharedPCHs[sharedPCHIndex], moduleInfo.Item2, graph);
				}
			}

			// Throw warnings/errors if there are PCH performance issues
			if (target.CppCompileWarningSettings.PCHPerformanceIssueWarningLevel != WarningLevel.Off)
			{
				bool foundIssues = false;
				LogLevel pchLoggerLevel = target.CppCompileWarningSettings.PCHPerformanceIssueWarningLevel == WarningLevel.Warning ? LogLevel.Warning : LogLevel.Error;
				string prefix = target.CppCompileWarningSettings.PCHPerformanceIssueWarningLevel == WarningLevel.Warning ? "Warning:" : "Error:";
				for (int sharedPCHIndex = numSharedPCHs - 1; sharedPCHIndex >= 0; sharedPCHIndex--)
				{
					// Throw warnings or errors if there are module settings that could result in PCH performance issues
					PrecompiledHeaderTemplate sharedPCH = globalCompileEnvironment.SharedPCHs[sharedPCHIndex];
					if (sharedPCH.Instances.Count != 0)
					{
						// UnsafeTypeCastWarningLevel
						foreach (PrecompiledHeaderInstance unsafeTypeCastWarningInstance in sharedPCH.Instances.Where(instance => instance.Modules.First().Rules.CppCompileWarningSettings.UnsafeTypeCastWarningLevel == WarningLevel.Warning))
						{
							CppCompileEnvironment updatedCppCompileEnvironment = new(unsafeTypeCastWarningInstance.CompileEnvironment);
							updatedCppCompileEnvironment.CppCompileWarnings.UnsafeTypeCastWarningLevel = WarningLevel.Error;
							foreach (PrecompiledHeaderInstance unsafeTypeCastErrorInstance in sharedPCH.Instances.Where(instance => instance.Modules.First().Rules.CppCompileWarningSettings.UnsafeTypeCastWarningLevel == WarningLevel.Error))
							{
								if (UEBuildModuleCPP.IsCompatibleForSharedPCH(unsafeTypeCastErrorInstance.CompileEnvironment, updatedCppCompileEnvironment))
								{
									foreach (UEBuildModuleCPP module in unsafeTypeCastWarningInstance.Modules)
									{
										if (module.RulesFile.ToFileInfo().IsReadOnly) // support for local module changes
										{
											logger.Log(pchLoggerLevel, "{Prefix} Module '{Module}': Please set 'UnsafeTypeCastWarningLevel' to 'WarningLevel.Error' instead of 'WarningLevel.Warning'. This creates PCH permutations.", prefix, module.Name);
											foundIssues = true;
										}
									}
								}
							}
						}

						// OptimizeCode
						foreach (PrecompiledHeaderInstance instance in sharedPCH.Instances.Where(instance => instance.Modules.First().Rules.OptimizeCode == ModuleRules.CodeOptimization.Never))
						{
							foreach (UEBuildModuleCPP module in instance.Modules)
							{
								if (module.RulesFile.ToFileInfo().IsReadOnly && !(target.DisableOptimizeCodeForModules?.Contains(module.Name) ?? false)) // support for local module changes
								{
									logger.Log(pchLoggerLevel, "{Prefix} Module '{Module}': Do not set 'OptimizeCode' to 'CodeOptimization.Never'. This creates PCH permutations.", prefix, module.Name);
									foundIssues = true;
								}
							}
						}
					}
				}

				if (foundIssues && pchLoggerLevel == LogLevel.Error)
				{
					throw new BuildException("PCH performance issues were found.");
				}
			}
		}

		/// <summary>
		/// When building a target, this is called to add any additional modules that should be compiled along
		/// with the main target.  If you override this in a derived class, remember to call the base implementation!
		/// </summary>
		protected void AddExtraModules(ILogger logger)
		{
			// Find all the extra module names
			List<string> extraModuleNames = [.. Rules.ExtraModuleNames];
			UEBuildPlatform.GetBuildPlatform(Platform).AddExtraModules(Rules, extraModuleNames);

			// Add extra modules that will either link into the main binary (monolithic), or be linked into separate DLL files (modular)
			foreach (string moduleName in extraModuleNames)
			{
				UEBuildModuleCPP module = FindOrCreateCppModuleByName(moduleName, ReferenceChain.From(TargetRulesFile.GetFileName()), logger);
				if (module.Binary == null)
				{
					AddModuleToBinary(module);
				}
			}
		}

		/// <summary>
		/// Adds all the precompiled modules into the target. Precompiled modules are compiled alongside the target, but not linked into it unless directly referenced.
		/// </summary>
		protected void AddAllValidModulesToTarget(ILogger logger)
		{
			// Find all the modules that are part of the target
			using ObjectPooled<HashSet<string>> rented = HashSetPool<string>.Rent();
			HashSet<string> validModuleNames = rented.Value;

			foreach (UEBuildModuleCPP module in _modules.Values.OfType<UEBuildModuleCPP>())
			{
				if (module.Binary != null)
				{
					validModuleNames.Add(module.Name);
				}
			}

			// Find all the platform folders to exclude from the list of valid modules
			IReadOnlySet<string> excludeFolders = UEBuildPlatform.GetBuildPlatform(Platform).GetExcludedFolderNames();

			// Set of module names to build
			using ObjectPooled<HashSet<string>> rented2 = HashSetPool<string>.Rent();
			HashSet<string> filteredModuleNames = rented2.Value;

			// Only add engine modules for non-program targets. Programs only compile allowed modules through plugins.
			if (TargetType != TargetType.Program)
			{
				// Find all the known module names in this assembly
				List<string> moduleNames = [];
				RulesAssembly.GetAllModuleNames(moduleNames);

				// Find all the directories containing engine modules that may be compatible with this target
				List<DirectoryReference> directories = [];
				if (TargetType == TargetType.Editor)
				{
					directories.AddRange(Unreal.GetExtensionDirs(Unreal.EngineDirectory, "Source/Editor"));
				}
				directories.AddRange(Unreal.GetExtensionDirs(Unreal.EngineDirectory, "Source/Runtime"));

				// Also allow anything in the developer directory in non-shipping configurations (though we deny by default
				// unless the PrecompileForTargets setting indicates that it's actually useful at runtime).
				if (Rules.bBuildDeveloperTools)
				{
					directories.AddRange(Unreal.GetExtensionDirs(Unreal.EngineDirectory, "Source/Developer"));
				}

				// Find all the modules that are not part of the standard set
				foreach (string moduleName in moduleNames)
				{
					FileReference moduleFileName = RulesAssembly.GetModuleFileName(moduleName)!;
					if (!directories.Any(baseDir => moduleFileName.IsUnderDirectory(baseDir)))
					{
						logger.LogDebug("Excluding module {Module}: Not under compatible directories", moduleName);
						continue;
					}

					Type? rulesType = RulesAssembly.GetModuleRulesType(moduleName);

					if (rulesType == null)
					{
						logger.LogDebug("Excluding module {Module}: Unable to get module rules type from rules assemblies", moduleName);
						continue;
					}
					else if (!ModuleRules.IsValidForTarget(rulesType, Rules, out string? invalidReason))
					{
						logger.LogDebug("Excluding module {Module}: Does not support {InvalidReason}", moduleName, invalidReason);
						continue;
					}

					// Skip platform extension modules. We only care about the base modules, not the platform overrides.
					// The platform overrides get applied at a later stage when we actually come to build the module.
					if (!UEBuildPlatform.GetPlatformFolderNames().Any(name => rulesType.Name.EndsWith("_" + name, StringComparison.Ordinal)))
					{
						if (moduleFileName.ContainsAnyNames(excludeFolders, Unreal.EngineDirectory))
						{
							logger.LogDebug("Excluding module {Module}: Excluded folder name", moduleName);
							continue;
						}
						filteredModuleNames.Add(moduleName);
					}
				}
			}

			// Add all the plugin modules that need to be compiled
			IEnumerable<PluginInfo> plugins = RulesAssembly.EnumeratePlugins().Select(x => x.ChoiceVersion).OfType<PluginInfo>();
			Dictionary<string, PluginInfo> modulePluginSource = [];
			foreach (PluginInfo plugin in plugins)
			{
				// Ignore plugins which are specifically disabled by this target
				if (Rules.DisablePlugins.Contains(plugin.Name))
				{
					continue;
				}

				// Ignore plugins without any modules
				if (plugin.Descriptor.Modules == null)
				{
					continue;
				}

				// Disable any plugin which does not support the target platform. The editor should update such references in the .uproject file on load.
				if (!Rules.bIncludePluginsForTargetPlatforms && !plugin.Descriptor.SupportsTargetPlatform(Platform))
				{
					continue;
				}

				// Disable any plugin that requires the build platform
				if (plugin.Descriptor.RequiresBuildPlatform && ShouldExcludePlugin(plugin, excludeFolders))
				{
					continue;
				}

				// Disable any plugins that aren't compatible with this program
				if (TargetType == TargetType.Program && (plugin.Descriptor.SupportedPrograms == null || !plugin.Descriptor.SupportedPrograms.Contains(TargetName)))
				{
					continue;
				}

				// A test plugin's modules never compile into shipping, whether or not each module denies it
				if (plugin.Descriptor.TestPlugin && Configuration == UnrealTargetConfiguration.Shipping)
				{
					continue;
				}

				// Add all the modules
				foreach (ModuleDescriptor moduleDescriptor in plugin.Descriptor.Modules)
				{
					if (moduleDescriptor.IsCompiledInConfiguration(Platform, Configuration, TargetName, TargetType, Rules.bBuildDeveloperTools, Rules.bBuildRequiresCookedData, Architectures))
					{
						FileReference? moduleFileName = RulesAssembly.GetModuleFileName(moduleDescriptor.Name);
						if (moduleFileName == null)
						{
							throw new BuildException("Unable to find module '{0}' referenced by {1}", moduleDescriptor.Name, plugin.File);
						}
						Type? rulesType = RulesAssembly.GetModuleRulesType(moduleDescriptor.Name);
						if (rulesType == null)
						{
							logger.LogDebug("Excluding plugin {Plugin} module {Module}: Unable to get module rules type from rules assemblies", plugin.Name, moduleDescriptor.Name);
							continue;
						}
						else if (!ModuleRules.IsValidForTarget(rulesType, Rules, out string? invalidReason))
						{
							logger.LogDebug("Excluding plugin {Plugin} module {Module}: Does not support {InvalidReason}", plugin.Name, moduleDescriptor.Name, invalidReason);
							continue;
						}
						if (moduleFileName.ContainsAnyNames(excludeFolders, plugin.Directory))
						{
							logger.LogDebug("Excluding plugin {Plugin} module {Module}: Excluded folder name", plugin.Name, moduleDescriptor.Name);
							continue;
						}
						if (filteredModuleNames.Add(moduleDescriptor.Name))
						{
							modulePluginSource.Add(moduleDescriptor.Name, plugin);
						}
					}
				}
			}

			// Create rules for each remaining module, and check that it's set to be compiled
			foreach (string filteredModuleName in filteredModuleNames)
			{
				// Try to create the rules object, but catch any exceptions if it fails. Some modules (eg. SQLite) may determine that they are unavailable in the constructor.
				ModuleRules? moduleRules;
				try
				{
					ReferenceChain precompileReferenceChain = ReferenceChain.From($"{TargetName} allmodules option");
					if (modulePluginSource.TryGetValue(filteredModuleName, out PluginInfo? value))
					{
						precompileReferenceChain = precompileReferenceChain.Add(value.File.GetFileName());
					}
					moduleRules = RulesAssembly.CreateModuleRules(filteredModuleName, Rules, precompileReferenceChain, logger);
				}
				catch (BuildException)
				{
					moduleRules = null;
				}

				// Figure out if it can be precompiled
				if (moduleRules != null)
				{
					if (!moduleRules.IsValidForTarget(moduleRules.File))
					{
						logger.LogDebug("Excluding module {Module}: Not precompiled for target '{TargetType}'", moduleRules.Name, Rules.Type);
						continue;
					}
					validModuleNames.Add(filteredModuleName);
				}
			}

			// Used to capture modules that were referenced while creating all the precompiled modules

			// Now create all the precompiled modules, making sure they don't reference anything that's not in the precompiled set

			// Gather the set of all modules traversed while processing ValidModuleNames, to ensure we have any extra modules found during RecursivelyCreateModules()
			using ObjectPooled<HashSet<UEBuildModule>> rented3 = HashSetPool<UEBuildModule>.Rent();
			HashSet<UEBuildModule> allModules = rented3.Value;

			foreach (string moduleName in validModuleNames)
			{
				ReferenceChain precompileReferenceChain = ReferenceChain.From($"{TargetName} allmodules option");
				if (modulePluginSource.TryGetValue(moduleName, out PluginInfo? value))
				{
					precompileReferenceChain = precompileReferenceChain.Add(value.File.GetFileName());
				}
				UEBuildModule module = FindOrCreateModuleByName(moduleName, precompileReferenceChain, logger);
				allModules.Add(module);
				module.RecursivelyCreateModules(
					(string moduleName, ReferenceChain referenceChain) =>
					{
						UEBuildModule foundModule = FindOrCreateModuleByName(moduleName, referenceChain, logger);
						allModules.Add(foundModule);
						return foundModule;
					},
					precompileReferenceChain, logger);
			}

			// Exclude additional modules that were added only for include-path-only purposes, and those that will have their Verse dependency satisfied
			HashSet<UEBuildModuleCPP> validModules = [.. allModules.OfType<UEBuildModuleCPP>().Where(x => x.PrivateIncludePathModules != null)];

			// Make sure precompiled modules don't reference any non-precompiled modules
			foreach (UEBuildModuleCPP validModule in validModules)
			{
				foreach (UEBuildModuleCPP referencedModule in validModule.GetDependencies(false, true).OfType<UEBuildModuleCPP>())
				{
					if (!validModules.Contains(referencedModule))
					{
						logger.LogError("Module '{ValidModuleName}' is not usable without module '{ReferencedModuleName}', which is not valid for this target.", validModule.Name, referencedModule.Name);
					}
				}

				if (validModule.Binary == null)
				{
					AddModuleToBinary(validModule);
				}
			}
		}

		public void AddModuleToBinary(UEBuildModuleCPP module)
		{
			if (ShouldCompileMonolithic())
			{
				// When linking monolithically, any unbound modules will be linked into the main executable
				module.Binary = Binaries[0];
				module.Binary.AddModule(module);
			}
			else
			{
				// Otherwise create a new module for it
				module.Binary = CreateDynamicLibraryForModule(module);
				Binaries.Add(module.Binary);
			}
		}

		/// <summary>
		/// Gets the output directory for a target
		/// </summary>
		/// <param name="baseDir">The base directory for output files</param>
		/// <param name="targetFile">Path to the target file</param>
		/// <returns>The output directory for this target</returns>
		public static DirectoryReference GetOutputDirectoryForExecutable(DirectoryReference baseDir, FileReference targetFile)
		{
			return Unreal.GetExtensionDirs(baseDir).Where(x => targetFile.IsUnderDirectory(x)).OrderByDescending(x => x.FullName.Length).FirstOrDefault() ?? Unreal.EngineDirectory;
		}

		/// <summary>
		/// Whether a target in an engine platform or restricted folder outputs its executable to the engine binaries directory, named after the target.
		/// A shared modular executable imports the shared engine libraries at load time, so it can only start from the directory that holds them.
		/// Platforms that load libraries from a load order manifest find them by relative path, and name the manifest after the shared application, so their executables stay where they are.
		/// </summary>
		/// <param name="rules">Rules for the target</param>
		/// <param name="compileMonolithic">Whether the target is compiled monolithically</param>
		/// <returns>True if the executable is output to the engine binaries directory</returns>
		public static bool ShouldOutputExecutableToEngineBinaries(
			ReadOnlyTargetRules rules,
			bool compileMonolithic)
		{
			return rules.Type != TargetType.Program
				&& rules.BuildEnvironment == TargetBuildEnvironment.Shared
				&& !compileMonolithic
				&& GetOutputDirectoryForExecutable(Unreal.EngineDirectory, rules.File) != Unreal.EngineDirectory
				&& !UEBuildPlatform.GetBuildPlatform(rules.Platform).RequiresLoadOrderManifest(rules);
		}

		/// <summary>
		/// Finds the base output directory for build products of the given module
		/// </summary>
		/// <param name="moduleRules">The rules object created for this module</param>
		/// <returns>The base output directory for compiled object files for this module</returns>
		private DirectoryReference GetBaseOutputDirectory(ModuleRules moduleRules)
		{
			return IsModuleBuiltPerTarget(moduleRules) ? ProjectDirectory : moduleRules.Context.DefaultOutputBaseDir;
		}

		/// <summary>
		/// Whether a module is built in a unique build environment for this target rather than shared with other targets
		/// </summary>
		/// <param name="moduleRules">The rules object created for this module</param>
		/// <returns>True if the module goes to the project directory, false if it goes to the shared output directory</returns>
		private bool IsModuleBuiltPerTarget(ModuleRules moduleRules)
		{
			// if this module cares about any SDK overrides, and at least one was overridden, then treat the module as a project module
			bool hasImportantSDKOverride = false;
			if (UEBuildPlatformSDK.HasAnySDKOverride)
			{
				foreach (UnrealTargetPlatform platform in moduleRules.SDKVersionRelevantPlatforms)
				{
					UEBuildPlatformSDK? sdk = UEBuildPlatformSDK.GetSDKForPlatform(platform.ToString());
					if (sdk != null && sdk.HasSDKOverride)
					{
						hasImportantSDKOverride = true;
					}
				}
			}

			bool isShared = UseSharedBuildEnvironment && !hasImportantSDKOverride && !IsCompiledAsProjectModuleForSharedMonolithic(moduleRules) && (moduleRules._plugin == null || (moduleRules._plugin.Type != PluginType.External || moduleRules._plugin.ExplicitPluginTarget));
			return !isShared;
		}

		/// <summary>
		/// Checks whether ModuleRules.bCompileAsProjectModuleForSharedMonolithic applies to a module
		/// </summary>
		/// <param name="moduleRules">The rules object created for this module</param>
		/// <returns>True if the module is compiled for this target alone</returns>
		private bool IsCompiledAsProjectModuleForSharedMonolithic(ModuleRules moduleRules)
		{
			return moduleRules.bCompileAsProjectModuleForSharedMonolithic && CompileMonolithic && !moduleRules.bUsePrecompiled;
		}

		/// <summary>
		/// Whether a module writes its intermediates to the project's Intermediate/External folder
		/// </summary>
		/// <param name="moduleRules">The rules object created for this module</param>
		/// <returns>True for a module of an external plugin that is not the explicit plugin target</returns>
		private static bool UsesExternalIntermediateFolder(ModuleRules moduleRules)
		{
			return moduleRules._plugin != null && moduleRules._plugin.Type == PluginType.External && !moduleRules._plugin.ExplicitPluginTarget;
		}

		/// <summary>
		/// Whether a module is compiled for a monolithic target alone, as a project module of a shared target
		/// </summary>
		/// <param name="targetRules">Rules of the target that builds the module</param>
		/// <param name="moduleRules">Rules of the module</param>
		/// <returns>True for a per-target module</returns>
		private static bool IsPerTargetModule(ReadOnlyTargetRules targetRules, ModuleRules moduleRules)
		{
			// Not dependent on bUsePrecompiled, so a build against a precompiled engine reads a per-target module's manifest from the folder its precompile wrote it to
			return moduleRules.bCompileAsProjectModuleForSharedMonolithic && targetRules.LinkType == TargetLinkType.Monolithic;
		}

		/// <summary>
		/// Gets the configuration that a module is built in. Engine modules compiled in DebugGame use Development, unless compiled for this target alone.
		/// </summary>
		/// <param name="targetRules">Rules of the target that builds the module</param>
		/// <param name="moduleRules">Rules of the module</param>
		/// <returns>The configuration of the module</returns>
		internal static UnrealTargetConfiguration GetModuleConfiguration(ReadOnlyTargetRules targetRules, ModuleRules moduleRules)
		{
			if (targetRules.Configuration == UnrealTargetConfiguration.DebugGame && !moduleRules.Context.CanBuildDebugGame && !moduleRules.Name.Equals(targetRules.LaunchModuleName, StringComparison.OrdinalIgnoreCase) && !IsPerTargetModule(targetRules, moduleRules))
			{
				return UnrealTargetConfiguration.Development;
			}
			return targetRules.Configuration;
		}

		/// <summary>
		/// Finds the base output directory for a module
		/// </summary>
		/// <param name="moduleRules">The rules object created for this module</param>
		/// <param name="architectures">The architectures (or none) to insert into the directory structure</param>
		/// <returns>The output directory for compiled object files for this module</returns>
		private DirectoryReference GetModuleIntermediateDirectory(ModuleRules moduleRules, UnrealArchitectures? architectures)
		{
			// Get the root output directory and base name (target name/app name) for this binary
			DirectoryReference baseOutputDirectory = GetBaseOutputDirectory(moduleRules);
			if (baseOutputDirectory == Unreal.EngineDirectory)
			{
				baseOutputDirectory = GetOutputDirectoryForExecutable(baseOutputDirectory, moduleRules.File);
			}

			bool isPerTargetModule = IsPerTargetModule(Rules, moduleRules);
			UnrealTargetConfiguration moduleConfiguration = GetModuleConfiguration(Rules, moduleRules);

			bool useExternalFolder = UsesExternalIntermediateFolder(moduleRules);

			// Per-target modules use a folder named after the target, unless a project target uses the base target's precompiled module
			string intermediateAppName = AppName;
			if ((isPerTargetModule && !(moduleRules.bUsePrecompiled && ProjectFile != null)) || (TargetType == TargetType.Program && ProjectFile == null && IsModuleBuiltPerTarget(moduleRules)))
			{
				intermediateAppName = TargetName;
			}

			// Get the output and intermediate directories for this module
			DirectoryReference intermediateDirectory = DirectoryReference.Combine(baseOutputDirectory, GetPlatformIntermediateFolder(Platform, architectures, useExternalFolder), GetTargetIntermediateFolderName(intermediateAppName, IntermediateEnvironment), moduleConfiguration.ToString());

			// Append a subdirectory if the module rules specifies one
			if (!String.IsNullOrEmpty(moduleRules.BinariesSubFolder))
			{
				intermediateDirectory = DirectoryReference.Combine(intermediateDirectory, moduleRules.BinariesSubFolder);
			}

			return DirectoryReference.Combine(intermediateDirectory, moduleRules.ShortName ?? moduleRules.Name);
		}

		/// <summary>
		/// Adds a dynamic library for the given module. Does not check whether a binary already exists, or whether a binary should be created for this build configuration.
		/// </summary>
		/// <param name="module">The module to create a binary for</param>
		/// <returns>The new binary. This has not been added to the target.</returns>
		private UEBuildBinary CreateDynamicLibraryForModule(UEBuildModuleCPP module)
		{
			// Get the root output directory and base name (target name/app name) for this binary
			DirectoryReference baseOutputDirectory = GetBaseOutputDirectory(module.Rules);
			DirectoryReference outputDirectory = DirectoryReference.Combine(baseOutputDirectory, "Binaries", Platform.ToString());

			// Append a subdirectory if the module rules specifies one
			if (!String.IsNullOrEmpty(module.Rules.BinariesSubFolder))
			{
				outputDirectory = DirectoryReference.Combine(outputDirectory, module.Rules.BinariesSubFolder);
			}

			// Get the configuration that this module will be built in. Engine modules compiled in DebugGame will use Development.
			UnrealTargetConfiguration moduleConfiguration = Configuration;
			if (Configuration == UnrealTargetConfiguration.DebugGame && !module.Rules.Context.CanBuildDebugGame)
			{
				moduleConfiguration = UnrealTargetConfiguration.Development;
			}

			// Get the output filenames
			FileReference baseBinaryPath = FileReference.Combine(outputDirectory, MakeBinaryFileName($"{AppName}{Rules.DecoratedSeparator}{module.Name}", Rules.DecoratedSeparator, Platform, moduleConfiguration, Architectures, Rules.UndecoratedConfiguration, UEBuildBinaryType.DynamicLinkLibrary));
			List<FileReference> outputFilePaths = UEBuildPlatform.GetBuildPlatform(Platform).FinalizeBinaryPaths(baseBinaryPath, ProjectFile, Rules);

			// Create the binary
			return new UEBuildBinary(
				type: UEBuildBinaryType.DynamicLinkLibrary,
				outputFilePaths: outputFilePaths,
				intermediateDirectory: module.IntermediateDirectory,
				allowExports: true,
				buildAdditionalConsoleApp: false,
				buildConsoleAppOnly: false,
				primaryModule: module,
				usePrecompiled: module.Rules.bUsePrecompiled
			);
		}

		/// <summary>
		/// Adds a dynamic library for the given set of modules. Does not check whether a binary already exists, or whether a binary should be created for this build configuration.
		/// </summary>
		/// <param name="mergedName">The name of the merged binary</param>
		/// <param name="modules">The modules to create a binary for</param>
		/// <returns>The new binary. This has not been added to the target.</returns>
		private UEBuildBinary CreateDynamicLibraryForModules(string mergedName, IEnumerable<UEBuildModuleCPP> modules)
		{
			DirectoryReference mergedIntermediateDirectory = DirectoryReference.Combine(ProjectIntermediateDirectory, mergedName);

			// Get the root output directory and base name (target name/app name) for this binary
			DirectoryReference outputDirectory;
			if (ProjectFile != null && Rules.File.IsUnderDirectory(ProjectDirectory) || modules.Any(x => x.Rules.bUsePrecompiled))
			{
				outputDirectory = GetOutputDirectoryForExecutable(ProjectDirectory, Rules.File);
			}
			else
			{
				outputDirectory = GetOutputDirectoryForExecutable(Unreal.EngineDirectory, Rules.File);
			}

			// Get the configuration that this module will be built in. Engine modules compiled in DebugGame will use Development.
			UnrealTargetConfiguration moduleConfiguration = Configuration;
			if (Configuration == UnrealTargetConfiguration.DebugGame && !modules.All(x => x.Rules.Context.CanBuildDebugGame))
			{
				moduleConfiguration = UnrealTargetConfiguration.Development;
			}

			List<FileReference> outputPaths = MakeBinaryPaths(outputDirectory, AppName + Rules.DecoratedSeparator + mergedName, Platform, Configuration, UEBuildBinaryType.DynamicLinkLibrary, Rules.Architectures, Rules.UndecoratedConfiguration, Rules.ExeBinariesSubFolder, ProjectFile, Rules);

			// Create the binary
			UEBuildBinary binary = new(
				type: UEBuildBinaryType.DynamicLinkLibrary,
				outputFilePaths: outputPaths,
				intermediateDirectory: mergedIntermediateDirectory,
				allowExports: true,
				buildAdditionalConsoleApp: false,
				buildConsoleAppOnly: false,
				primaryModule: modules.First(),
				usePrecompiled: false
			);

			binary.Modules.AddRange(modules.Skip(1));
			return binary;
		}

		/// <summary>
		/// Makes a filename (without path) for a compiled binary (e.g. "Core-Win64-Debug.lib") */
		/// </summary>
		/// <param name="binaryName">The name of this binary</param>
		/// <param name="separator">The separator for a decorated filename</param>
		/// <param name="platform">The platform being built for</param>
		/// <param name="configuration">The configuration being built</param>
		/// <param name="architectures">The target architectures being built</param>
		/// <param name="undecoratedConfiguration">The target configuration which doesn't require a platform and configuration suffix. Development by default.</param>
		/// <param name="binaryType">Type of binary</param>
		/// <returns>Name of the binary</returns>
		public static string MakeBinaryFileName(string binaryName, string separator, UnrealTargetPlatform platform, UnrealTargetConfiguration configuration, UnrealArchitectures architectures, UnrealTargetConfiguration undecoratedConfiguration, UEBuildBinaryType binaryType)
		{
			StringBuilder result = new();

			// If the binary is a library and is on a platform that expects the
			// "lib" library prefix, add the prefix to the library filename.
			// Platforms that expect this are Android, Apple (Mac & iOS), and Linux.
			bool binaryIsLibrary = binaryType is UEBuildBinaryType.DynamicLinkLibrary or UEBuildBinaryType.StaticLibrary;
			bool requiresLibraryFilenamePrefix = UEBuildPlatform.IsPlatformInGroup(platform, UnrealPlatformGroup.Android) ||
			                                      UEBuildPlatform.IsPlatformInGroup(platform, UnrealPlatformGroup.Apple) ||
			                                      UEBuildPlatform.IsPlatformInGroup(platform, UnrealPlatformGroup.Linux);
			if (binaryIsLibrary && requiresLibraryFilenamePrefix)
			{
				result.Append("lib");
			}

			result.Append(binaryName);

			if (configuration != undecoratedConfiguration)
			{
				result.Append(separator);
				result.Append(platform);
				result.Append(separator);
				result.Append(configuration);
			}

			UEBuildPlatform buildPlatform = UEBuildPlatform.GetBuildPlatform(platform);
			if (buildPlatform.ArchitectureConfig.RequiresArchitectureFilenames(architectures))
			{
				result.Append(architectures.ToString());
			}

			result.Append(buildPlatform.GetBinaryExtension(binaryType));

			return result.ToString();
		}

		/// <summary>
		/// Determine the output path for a target's executable
		/// </summary>
		/// <param name="baseDirectory">The base directory for the executable; typically either the engine directory or project directory.</param>
		/// <param name="binaryName">Name of the binary</param>
		/// <param name="platform">Target platform to build for</param>
		/// <param name="configuration">Target configuration being built</param>
		/// <param name="architectures">Architectures being built</param>
		/// <param name="binaryType">The type of binary we're compiling</param>
		/// <param name="undecoratedConfiguration">The configuration which doesn't have a "-{Platform}-{Configuration}" suffix added to the binary</param>
		/// <param name="exeSubFolder">Subfolder for executables. May be null.</param>
		/// <param name="projectFile">The project file containing the target being built</param>
		/// <param name="rules">Rules for the target being built</param>
		/// <returns>List of executable paths for this target</returns>
		public static List<FileReference> MakeBinaryPaths(DirectoryReference baseDirectory, string binaryName, UnrealTargetPlatform platform, UnrealTargetConfiguration configuration, UEBuildBinaryType binaryType, UnrealArchitectures architectures, UnrealTargetConfiguration undecoratedConfiguration, string exeSubFolder, FileReference? projectFile, ReadOnlyTargetRules rules)
		{
			FileReference binaryFile;
			if (rules.OutputFile != null)
			{
				binaryFile = FileReference.Combine(baseDirectory, rules.OutputFile);
			}
			else
			{
				// Get the configuration for the executable. If we're building DebugGame, and this executable only contains engine modules, use the same name as development.
				UnrealTargetConfiguration exeConfiguration = configuration;

				// Build the binary path
				DirectoryReference binaryDirectory = DirectoryReference.Combine(baseDirectory, "Binaries", platform.ToString());
				if (!String.IsNullOrEmpty(exeSubFolder))
				{
					binaryDirectory = DirectoryReference.Combine(binaryDirectory, exeSubFolder);
				}
				binaryFile = FileReference.Combine(binaryDirectory, MakeBinaryFileName(binaryName, rules.DecoratedSeparator, platform, exeConfiguration, architectures, undecoratedConfiguration, binaryType));
			}

			// Allow the platform to customize the output path (and output several executables at once if necessary)
			return UEBuildPlatform.GetBuildPlatform(platform).FinalizeBinaryPaths(binaryFile, projectFile, rules);
		}

		/// <summary>
		/// Sets up the uproject modules for this target
		/// </summary>
		public void SetupProjectModules(ILogger logger)
		{
			if (ProjectDescriptor?.Modules == null)
			{
				return;
			}

			foreach (ModuleDescriptor descriptor in ProjectDescriptor.Modules.Where(x => x.IsCompiledInConfiguration(Platform, Configuration, TargetName, TargetType, Rules.bBuildDeveloperTools, Rules.bBuildRequiresCookedData, Architectures)))
			{
				// To maintain historical behavior any project modules that do not specifically list the program in the ProgramAllowList will not be added even if IsCompiledInConfiguration returns true
				if (Rules.Type == TargetType.Program && (descriptor.ProgramAllowList == null || !descriptor.ProgramAllowList.Contains(TargetName)))
				{
					continue;
				}

				UEBuildModuleCPP module = FindOrCreateCppModuleByName(descriptor.Name, ReferenceChain.From(TargetRulesFile.GetFileName()), logger);
				if (module.Binary == null)
				{
					AddModuleToBinary(module);
				}
			}
		}

		/// <summary>
		/// Sets up the plugins for this target
		/// </summary>
		public void SetupPlugins(ILogger logger)
		{
			// Find all the valid plugins
			Dictionary<string, PluginSet> nameToInfos = RulesAssembly.EnumeratePlugins().ToDictionary(x => x.Name, x => x, StringComparer.InvariantCultureIgnoreCase);

			// Remove any plugins for platforms we don't have
			List<UnrealTargetPlatform> missingPlatforms = [];
			foreach (UnrealTargetPlatform targetPlatform in UnrealTargetPlatform.GetValidPlatforms())
			{
				if (!UEBuildPlatform.TryGetBuildPlatform(targetPlatform, out _))
				{
					missingPlatforms.Add(targetPlatform);
				}
			}

			// Get an array of folders to filter out
			string[] excludeFolders = [.. missingPlatforms.Select(x => x.ToString())];

			// Set of all the plugins that have been referenced
			HashSet<string> referencedNames = new(StringComparer.InvariantCultureIgnoreCase);

			// Map of plugin names to instances of that plugin
			Dictionary<string, UEBuildPlugin> nameToInstance = new(StringComparer.InvariantCultureIgnoreCase);

			// Set up the foreign plugin
			if (ForeignPlugin != null)
			{
				PluginReferenceDescriptor pluginReference = new(ForeignPlugin.GetFileNameWithoutExtension(), null, true);
				AddPlugin(pluginReference, ReferenceChain.From($"{TargetName} command line"), excludeFolders, nameToInstance, nameToInfos, logger);
			}

			// Configure plugins explicitly enabled via target settings
			foreach (string pluginName in Rules.EnablePlugins)
			{
				if (referencedNames.Add(pluginName))
				{
					PluginReferenceDescriptor pluginReference = new(pluginName, null, true);
					AddPlugin(pluginReference, ReferenceChain.From($"{TargetName} EnablePlugins"), excludeFolders, nameToInstance, nameToInfos, logger);
				}
			}

			// Configure plugins explicitly disabled via target settings
			foreach (string pluginName in Rules.DisablePlugins)
			{
				if (referencedNames.Add(pluginName))
				{
					PluginReferenceDescriptor pluginReference = new(pluginName, null, false);
					AddPlugin(pluginReference, ReferenceChain.From($"{TargetName} DisablePlugins"), excludeFolders, nameToInstance, nameToInfos, logger);
				}
			}

			// Configure optional plugins configured via target settings
			foreach (string pluginName in Rules.OptionalPlugins)
			{
				if (referencedNames.Add(pluginName))
				{
					PluginReferenceDescriptor pluginReference = new(pluginName, null, true);
					pluginReference.Optional = true;
					AddPlugin(pluginReference, ReferenceChain.From($"{TargetName} OptionalPlugins"), excludeFolders, nameToInstance, nameToInfos, logger);
				}
			}

			bool allowEnginePluginsEnabledByDefault = Rules.bAllowEnginePluginsEnabledByDefault;

			// Find a map of plugins which are explicitly referenced in the project file
			if (ProjectDescriptor != null)
			{
				// EffectiveAllow = TargetRulesAllow && ProjectAllow;
				if (ProjectDescriptor.DisableEnginePluginsByDefault)
				{
					allowEnginePluginsEnabledByDefault = false;
				}

				if (ProjectDescriptor.Plugins != null)
				{
					HashSet<string> enablePlugins = new(Rules.EnablePlugins, StringComparer.InvariantCultureIgnoreCase);
					HashSet<string> disablePlugins = new(Rules.DisablePlugins, StringComparer.InvariantCultureIgnoreCase);
					ReferenceChain projectReferenceChain = ReferenceChain.From(ProjectFile!.GetFileName());
					foreach (PluginReferenceDescriptor pluginReference in ProjectDescriptor.Plugins)
					{
						if (!enablePlugins.Contains(pluginReference.Name, StringComparer.InvariantCultureIgnoreCase) && !disablePlugins.Contains(pluginReference.Name, StringComparer.InvariantCultureIgnoreCase))
						{
							// Make sure we don't have multiple references to the same plugin
							if (!referencedNames.Add(pluginReference.Name))
							{
								logger.LogWarning("Plugin '{PluginReferenceName}' is listed multiple times in project file '{ProjectFile}'.", pluginReference.Name, ProjectFile);
							}
							else
							{
								AddPlugin(pluginReference, projectReferenceChain, excludeFolders, nameToInstance, nameToInfos, logger);
							}
						}
					}
				}
			}

			// Also synthesize references for plugins which are enabled by default
			if (Rules.bCompileAgainstEngine || Rules.bCompileWithPluginSupport)
			{
				foreach (PluginSet pluginVersions in nameToInfos.Values)
				{
					PluginInfo? plugin = pluginVersions.ChoiceVersion;
					if (plugin != null && plugin.IsEnabledByDefault(allowEnginePluginsEnabledByDefault) && !referencedNames.Contains(plugin.Name))
					{
						referencedNames.Add(plugin.Name);

						PluginReferenceDescriptor pluginReference = new(plugin.Name, null, true);
						pluginReference.SupportedTargetPlatforms = plugin.Descriptor.GetSupportedTargetPlatformNames();
						pluginReference.HasExplicitPlatforms = plugin.Descriptor.HasExplicitPlatforms;
						pluginReference.Optional = true;

						if (pluginReference.HasExplicitPlatforms)
						{
							pluginReference.PlatformAllowList = pluginReference.SupportedTargetPlatforms; //synthesize allow list if it must be explicit
						}

						AddPlugin(pluginReference, ReferenceChain.From($"{TargetName} default plugins"), excludeFolders, nameToInstance, nameToInfos, logger);
					}
				}
			}

			// If this is a program, synthesize references for plugins which are enabled via the config file
			if (TargetType == TargetType.Program)
			{
				DirectoryReference programDir = DirectoryReference.Combine(Unreal.EngineDirectory, "Programs", TargetName);

				if (Rules.ConfigValueTracker.TryGetValues(ConfigHierarchyType.Engine, programDir, Platform, "Plugins", "ProgramEnabledPlugins", out IReadOnlyList<string>? pluginNames))
				{
					foreach (string pluginName in pluginNames)
					{
						if (referencedNames.Add(pluginName))
						{
							PluginReferenceDescriptor pluginReference = new(pluginName, null, true);
							AddPlugin(pluginReference, ReferenceChain.From($"{TargetName} DefaultEngine.ini"), excludeFolders, nameToInstance, nameToInfos, logger);
						}
					}
				}
			}

			// Test plugins: when -EnableAllTestPlugins is set, compile every plugin marked TestPlugin without naming each in BuildPlugins
			// Must run before the EnabledPlugins snapshot so each swept plugin's .uplugin reaches the receipt RuntimeDependencies and stages into cooked builds
			if (Rules.bEnableAllTestPlugins)
			{
				if (Rules.Type == TargetType.Program)
				{
					throw new BuildLogEventException("bEnableAllTestPlugins is set on Program target '{TargetName}', which never builds test plugins. Remove it from this target's rules.", TargetName);
				}

				HashSet<string> testPluginBuildPluginsClosure = ComputeBuildPluginsClosure(nameToInfos);
				HashSet<string> excludedTestPlugins = new(Rules.ExcludeTestPlugins, StringComparer.OrdinalIgnoreCase);
				foreach (PluginInfo plugin in RulesAssembly.EnumeratePlugins().Select(x => x.ChoiceVersion).OfType<PluginInfo>().Where(x => x.Descriptor != null && x.Descriptor.TestPlugin))
				{
					if (excludedTestPlugins.Contains(plugin.Name))
					{
						logger.LogDebug("Skipping test plugin '{PluginName}' for {TargetName}: it is listed in ExcludeTestPlugins.", plugin.Name, TargetName);
						continue;
					}

					if (referencedNames.Add(plugin.Name))
					{
						if (!CanEnableTestPluginForTarget(plugin, nameToInstance, nameToInfos, testPluginBuildPluginsClosure, excludedTestPlugins, logger))
						{
							continue;
						}

						PluginReferenceDescriptor pluginReference = new(plugin.Name, null, true);
						pluginReference.SupportedTargetPlatforms = plugin.Descriptor.GetSupportedTargetPlatformNames();
						pluginReference.HasExplicitPlatforms = plugin.Descriptor.HasExplicitPlatforms;
						pluginReference.Optional = true;

						if (pluginReference.HasExplicitPlatforms)
						{
							pluginReference.PlatformAllowList = pluginReference.SupportedTargetPlatforms; //synthesize allow list if it must be explicit
						}

						AddPlugin(pluginReference, ReferenceChain.From($"{TargetName} bEnableAllTestPlugins"), excludeFolders, nameToInstance, nameToInfos, logger);
					}
				}
			}

			// Create the list of enabled plugins
			EnabledPlugins = [.. nameToInstance.Values];

			// Configure plugins explicitly built but not enabled via target settings
			foreach (string pluginName in Rules.BuildPlugins)
			{
				if (referencedNames.Add(pluginName))
				{
					PluginReferenceDescriptor pluginReference = new(pluginName, null, true);
					AddPlugin(pluginReference, ReferenceChain.From($"{TargetName} BuildPlugins"), excludeFolders, nameToInstance, nameToInfos, logger);
				}
			}

			// Set the list of plugins that should be built
			BuildPlugins = [.. nameToInstance.Values];
			BuildPlugins.SortBy(x => x.Name);

			// Setup the UHT plugins
			SetupUbtPlugins(logger);
		}

		/// <summary>
		/// Returns the directories whose files staging moves elsewhere: the project's additional plugin directories and the sources of its
		/// [Staging] RemapDirectories entries
		/// </summary>
		private List<DirectoryReference> GetStagingRelocatedDirectories()
		{
			List<DirectoryReference> directories = [.. ProjectDescriptor?.AdditionalPluginDirectories ?? []];
			ConfigHierarchy gameConfig = ConfigCache.ReadHierarchy(ConfigHierarchyType.Game, ProjectFile?.Directory, Platform, Rules.CustomConfig);
			if (gameConfig.GetArray("Staging", "RemapDirectories", out List<string>? entries))
			{
				// Remap sources are relative to the root directory and start with Engine or the project name, as in DeploymentContext
				string projectName = ProjectFile?.GetFileNameWithoutExtension() ?? String.Empty;
				foreach (string entry in entries)
				{
					if (ConfigHierarchy.TryParse(entry, out Dictionary<string, string>? properties) && properties.TryGetValue("From", out string? from))
					{
						string[] segments = Utils.ExpandVariables(from, new() { ["ProjectName"] = projectName }, useAdditionalVariablesOnly: true).Split(['/', '\\'], StringSplitOptions.RemoveEmptyEntries);
						if (segments.Length > 1 && segments[0].Equals("Engine", StringComparison.OrdinalIgnoreCase))
						{
							directories.Add(DirectoryReference.Combine(Unreal.EngineDirectory, segments[1..]));
						}
						else if (segments.Length > 1 && ProjectFile != null && segments[0].Equals(projectName, StringComparison.OrdinalIgnoreCase))
						{
							directories.Add(DirectoryReference.Combine(ProjectFile.Directory, segments[1..]));
						}
					}
				}
			}
			return directories;
		}

		/// <summary>
		/// Modify a module rules based on the current target, be very careful not to violate the shared environment!
		/// </summary>
		/// <param name="moduleName">name of the module</param>
		/// <param name="moduleRules">the module's rules</param>
		private void ModifyModuleRulesForTarget(string moduleName, ModuleRules moduleRules)
		{
			if (moduleName == "Projects" && (Rules.Configuration != UnrealTargetConfiguration.Shipping))
			{
				// Monolithic and non-shared environment builds compile in the build plugins. Non-monolithic editor builds save them in the BuildPlugins receipt to avoid invalidating the shared build environment.
				// See Projects.Build.cs
				bool usingTargetReceipt = ((Rules.Type == TargetType.Editor) && (Rules.BuildEnvironment == TargetBuildEnvironment.Shared) && (Rules.LinkType != TargetLinkType.Monolithic));
				if (!usingTargetReceipt)
				{
					// Compile in the build plugins list for the runtime plugin manager to filter optional plugin references against. Only plugins that were actually built
					// should be enabled when another plugin has an optional dependency on the plugin.
					IEnumerable<string> buildPluginStrings = BuildPlugins?.Select(x => $"TEXT(\"{x}\")") ?? [];
					moduleRules.PrivateDefinitions.Add($"UBT_TARGET_BUILD_PLUGINS={String.Join(", ", buildPluginStrings)}");
				}
			}

			// Keeping this target-specific path out of the global environment stops it invalidating every engine module in a
			// shared build environment. BuildSettings exposes it as GetEngineDirectory().
			if (moduleName == "BuildSettings" && (!UseSharedBuildEnvironment || CompileMonolithic) && Binaries.Count > 0)
			{
				string? enginePath = GetRelativeEngineDirectory(Binaries[0]);
				if (enginePath != null)
				{
					moduleRules.PrivateDefinitions.Add($"UE_ENGINE_DIRECTORY=\"{enginePath}\"");
				}
			}

			if (moduleName == "Projects" && Rules.EmbedPluginDescriptors.Any())
			{
				if (moduleRules.bUsePrecompiled)
				{
					throw new BuildLogEventException("EmbedPluginDescriptors is set on target '{TargetName}', which uses a precompiled Projects module. The embedded plugin manifest is compiled into Projects, so it requires Projects to be built for the target.", TargetName);
				}

				moduleRules.PrivateDefinitions.Add("WITH_EMBEDDED_PLUGIN_MANIFEST=1");
				List<UEBuildPlugin> plugins = [];
				// Plugins the target disables, such as with -DisablePlugin=, are not embedded
				foreach (string pluginName in Rules.EmbedPluginDescriptors.Except(Rules.DisablePlugins, StringComparer.OrdinalIgnoreCase))
				{
					UEBuildPlugin plugin = EnabledPlugins?.FirstOrDefault(x => x.Name.Equals(pluginName, StringComparison.OrdinalIgnoreCase))
						?? throw new BuildLogEventException("EmbedPluginDescriptors on target '{TargetName}' lists plugin '{PluginName}', which is not enabled for the target.", TargetName, pluginName);
					plugins.Add(plugin);
				}

				List<string> childPluginSuffixes = [Platform.ToString(), .. UnrealPlatformGroup.GetValidGroups().Where(x => UEBuildPlatform.IsPlatformInGroup(Platform, x)).Select(x => x.ToString())];
				moduleRules.FilesToGenerate.Add("EmbeddedPluginManifest.gen.cpp", EmbeddedPluginManifest.Generate(plugins, Unreal.EngineDirectory, ProjectFile?.Directory, GetStagingRelocatedDirectories(), childPluginSuffixes, Rules.DisablePluginModules));
			}
			// BuildSettings exposes this as GetRelativeBaseDirectory().
			if (moduleName == "BuildSettings" && Binaries.Count > 0)
			{
				moduleRules.PrivateDefinitions.AddRange(GetRelativeBaseDirDefinitions());
			}
		}

		/// <summary>
		/// Definitions of UE_RELATIVE_BASE_DIR, and UE_CMDLET_RELATIVE_BASE_DIR for a target with a console app.
		/// </summary>
		/// <returns>The definitions, none if the primary binary is in Engine/Binaries/Platform or outside the engine</returns>
		private List<string> GetRelativeBaseDirDefinitions()
		{
			List<string> definitions = [];
			string? relativeBaseDir = GetRelativeBaseDir(Binaries[0].OutputDir, Platform);
			if (relativeBaseDir != null)
			{
				definitions.Add($"UE_RELATIVE_BASE_DIR=\"{relativeBaseDir}/\"");
				if (Rules.bBuildAdditionalConsoleApp || Rules.bBuildConsoleAppOnly)
				{
					string? cmdletRelativeBaseDir = GetRelativeBaseDir(GetExecutableDir(), Platform);
					definitions.Add($"UE_CMDLET_RELATIVE_BASE_DIR=\"{cmdletRelativeBaseDir}/\"");
				}
			}
			return definitions;
		}

		/// <summary>
		/// Path from this target's primary binary back to the Engine directory, for UE_ENGINE_DIRECTORY. Absolute if the two are on
		/// different volumes. May be null for cross-platform builds
		/// </summary>
		/// <param name="primaryBinary">The target's primary binary, an executable or a DLL for bShouldCompileAsDLL targets</param>
		/// <returns>The engine path, or null</returns>
		private string? GetRelativeEngineDirectory(UEBuildBinary primaryBinary)
		{
			bool isCurrentPlatform;
			if (!OperatingSystem.IsWindows())
			{
				isCurrentPlatform = Platform == UnrealTargetPlatform.Mac || (UEBuildPlatform.IsPlatformInGroup(Platform, UnrealPlatformGroup.Unix) && Platform == BuildHostPlatform.Current.Platform);
			}
			else
			{
				isCurrentPlatform = Platform.IsInGroup(UnrealPlatformGroup.Windows);
			}

			if (!isCurrentPlatform)
			{
				return null;
			}

			// The hardcoded engine directory needs to be a relative path to match the normal EngineDir format. Not doing so breaks the network file system (TTP#315861).
			string outputFilePath = primaryBinary.OutputFilePath.FullName;
			if (Platform == UnrealTargetPlatform.Mac && outputFilePath.Contains(".app/Contents/MacOS", StringComparison.Ordinal))
			{
				outputFilePath = outputFilePath.Substring(0, outputFilePath.LastIndexOf(".app/Contents/MacOS", StringComparison.Ordinal) + 4);
			}

			DirectoryReference outputDir = new DirectoryReference(outputFilePath).ParentDirectory!;
			DirectoryReference rootDir = Unreal.EngineDirectory.ParentDirectory!;
			string rootPath = rootDir.MakeRelativeTo(outputDir);

			// now get the cleaned engine path (Root/Engine), and make sure to end with /
			return Utils.CleanDirectorySeparators(Path.Combine(rootPath, "Engine/"), '/');
		}

		/// <summary>
		/// Creates a plugin instance from a reference to it
		/// </summary>
		/// <param name="reference">Reference to the plugin</param>
		/// <param name="referenceChain">The chain of references for this plugin</param>
		/// <param name="excludeFolders">Array of folder names to be excluded</param>
		/// <param name="nameToInstance">Map from plugin name to instance of it</param>
		/// <param name="nameToInfos">Map from plugin name to information</param>
		/// <param name="logger">Logger for diagnostic output</param>
		/// <returns>Instance of the plugin, or null if it should not be used</returns>
		private UEBuildPlugin? AddPlugin(PluginReferenceDescriptor reference, ReferenceChain referenceChain, string[] excludeFolders, Dictionary<string, UEBuildPlugin> nameToInstance, Dictionary<string, PluginSet> nameToInfos, ILogger logger)
		{
			// Ignore disabled references
			if (!reference.Enabled)
			{
				return null;
			}

			// Try to get an existing reference to this plugin
			UEBuildPlugin? instance;
			if (nameToInstance.TryGetValue(reference.Name, out instance))
			{
				// If this is a non-optional reference, make sure that and every referenced dependency is staged
				if (!reference.Optional && !instance.DescriptorReferencedExplicitly)
				{
					instance.DescriptorReferencedExplicitly = true;
					if (instance.Descriptor.Plugins != null)
					{
						foreach (PluginReferenceDescriptor nextReference in instance.Descriptor.Plugins)
						{
							
							PluginInfo? info = null;

							PluginSet? pluginVersions;
							if (nameToInfos.TryGetValue(reference.Name, out pluginVersions))
							{
								if (reference.RequestedVersion.HasValue)
								{
									info = pluginVersions.KnownVersions.Find(x => x.Descriptor.Version == reference.RequestedVersion.Value);
									if (info != null)
									{
										pluginVersions.ChoiceVersion = info;
									}
									else
									{
										logger.LogWarning("Failed to find specific version (v{RequestedVersion}) of plugin '{ReferenceName}' (referenced via {ReferenceChain}). Other versions exist, but the explicit version requested could not be found.",
											reference.RequestedVersion.Value, reference.Name, referenceChain.Format());
									}
								}
								else
								{
									info = pluginVersions.ChoiceVersion;
								}
							}

							if (info == null || !Rules.ShouldIgnorePluginDependency(info, nextReference))
							{
								ReferenceChain nextReferenceChain = referenceChain.Add(instance.File.GetFileName());
								AddPlugin(nextReference, nextReferenceChain, excludeFolders, nameToInstance, nameToInfos, logger);
							}
						}
					}
				}
			}
			else
			{
				// Check if the plugin is required for this platform
				if (!reference.IsEnabledForPlatform(Platform))
				{
					logger.LogTrace("Ignoring plugin '{ReferenceName}' (referenced via {ReferenceChain}), not enabled for platform {Platform}", reference.Name, referenceChain.Format(), Platform);
					return null;
				}

				if (!reference.IsEnabledForTargetConfiguration(Configuration))
				{
					logger.LogTrace("Ignoring plugin '{ReferenceName}' (referenced via {ReferenceChain}), not enabled for target configuration {Configuration}", reference.Name, referenceChain.Format(), Configuration);
					return null;
				}

				if (!reference.IsEnabledForTarget(TargetType))
				{
					logger.LogTrace("Ignoring plugin '{ReferenceName}' (referenced via {ReferenceChain}), not enabled for target {TargetType}", reference.Name, referenceChain.Format(), TargetType);
					return null;
				}

				// Disable any plugin reference which does not support the target platform
				if (!Rules.bIncludePluginsForTargetPlatforms && !reference.IsSupportedTargetPlatform(Platform))
				{
					logger.LogTrace("Ignoring plugin '{ReferenceName}' (referenced via {ReferenceChain}) due to unsupported target platform.", reference.Name, referenceChain.Format());
					return null;
				}

				// Find the plugin being enabled
				PluginInfo? info = null;

				PluginSet? pluginVersions;
				if (nameToInfos.TryGetValue(reference.Name, out pluginVersions))
				{
					if (reference.RequestedVersion.HasValue)
					{
						info = pluginVersions.KnownVersions.Find(x => x.Descriptor.Version == reference.RequestedVersion.Value);
						if (info != null)
						{
							pluginVersions.ChoiceVersion = info;
						}
						else
						{
							logger.LogWarning("Failed to find specific version (v{RequestedVersion}) of plugin '{ReferenceName}' (referenced via {ReferenceChain}). Other versions exist, but the explicit version requested could not be found.", reference.RequestedVersion.Value, reference.Name, referenceChain.Format());
						}
					}
					else
					{
						info = pluginVersions.ChoiceVersion;
					}
				}

				if (info == null)
				{
					if (reference.Optional)
					{
						return null;
					}
					else
					{
						throw new BuildLogEventException("Unable to find plugin '{Plugin}' (referenced via {ReferenceChain}). Install it and try again, or remove it from the required plugin list.", reference.Name, referenceChain.Format());
					}
				}

				// Disable any plugin which does not support the target platform. The editor should update such references in the .uproject file on load.
				if (!Rules.bIncludePluginsForTargetPlatforms && !info.Descriptor.SupportsTargetPlatform(Platform))
				{
					LogValue pluginLogValue = LogValue.SourceFile(info.File, info.File.GetFileName());
					throw new BuildLogEventException("{Plugin} is referenced via {ReferenceChain} with a mismatched 'SupportedTargetPlatforms' field. This will cause problems in packaged builds, because the .uplugin file will not be staged. Launch the editor to update references from your project file, or update references from other plugins manually.", pluginLogValue, referenceChain.Format());
				}

				// Disable any plugin that requires the build platform
				if (info.Descriptor.RequiresBuildPlatform && ShouldExcludePlugin(info, excludeFolders))
				{
					logger.LogTrace("Ignoring plugin '{ReferenceName}' (referenced via {ReferenceChain}) due to missing build platform", reference.Name, referenceChain.Format());
					return null;
				}

				// Disable any plugins that aren't compatible with this program
				if (Rules.Type == TargetType.Program && (info.Descriptor.SupportedPrograms == null || !info.Descriptor.SupportedPrograms.Contains(TargetName)))
				{
					logger.LogTrace("Ignoring plugin '{ReferenceName}' (referenced via {ReferenceChain}) due to absence from supported programs list.", reference.Name, referenceChain.Format());
					return null;
				}

				// Detect when a plugin in DisablePlugins has been enabled by another plugin referencing it
				if (Rules.DisablePlugins.Contains(reference.Name))
				{
					WarningLevel disablePluginsConflictWarningLevel = CppCompileWarnings.GetRulesValidationLevel(Rules.CppCompileWarningSettings.DisablePluginsConflictWarningLevel, Rules);
					if (disablePluginsConflictWarningLevel == WarningLevel.Error)
					{
						LogValue pluginLogValue = LogValue.SourceFile(info.File, info.File.GetFileName());
						throw new BuildLogEventException("Error: Plugin '{Plugin}' (referenced via {ReferenceChain}) is being enabled but found in DisablePlugins list. Suppress this message by setting DisablePluginsConflictWarningLevel = WarningLevel.Off in '{TargetRulesFile}'", pluginLogValue, referenceChain.Format(), TargetRulesFile.GetFileName());
					}
					else if (disablePluginsConflictWarningLevel == WarningLevel.Warning)
					{
						logger.LogWarning("Plugin '{ReferenceName}' (referenced via {ReferenceChain}) is being enabled but found in DisablePlugins list. Suppress this message by setting DisablePluginsConflictWarningLevel = WarningLevel.Off in '{TargetRulesFile}'", reference.Name, referenceChain.Format(), TargetRulesFile.GetFileName());
					}
					else if (disablePluginsConflictWarningLevel != WarningLevel.Off)
					{
						logger.LogDebug("Plugin '{ReferenceName}' (referenced via {ReferenceChain}) is being enabled but found in DisablePlugins list. Suppress this message by setting DisablePluginsConflictWarningLevel = WarningLevel.Off in '{TargetRulesFile}'", reference.Name, referenceChain.Format(), TargetRulesFile.GetFileName());
					}
				}

				// Create the new instance and add it to the cache
				logger.LogTrace("Enabling plugin '{ReferenceName}' (referenced via {ReferenceChain})", reference.Name, referenceChain.Format());
				instance = new UEBuildPlugin(info, referenceChain);
				instance.DescriptorReferencedExplicitly = !reference.Optional;
				nameToInstance.Add(info.Name, instance);

				// Get the reference chain for this plugin
				ReferenceChain pluginReferenceChain = referenceChain.Add(info.File.GetFileName());

				// Create modules for this plugin
				//UEBuildBinaryType BinaryType = ShouldCompileMonolithic() ? UEBuildBinaryType.StaticLibrary : UEBuildBinaryType.DynamicLinkLibrary;
				if (info.Descriptor.Modules != null)
				{
					// Look to see if the target disable any modules from this plugin
					Rules.DisablePluginModules.TryGetValue(info.Name, out IEnumerable<string>? disabledPluginModules);

					// A test plugin's modules never compile into shipping, whether or not each module denies it
					bool isTestPluginInShipping = info.Descriptor.TestPlugin && Configuration == UnrealTargetConfiguration.Shipping;

					foreach (ModuleDescriptor moduleInfo in info.Descriptor.Modules)
					{
						if (disabledPluginModules != null && disabledPluginModules.Contains(moduleInfo.Name, StringComparer.OrdinalIgnoreCase))
						{
							logger.LogTrace("Disabling plugin module '{ModuleName}' from plugin '{PluginName}' (Rules.DisablePluginModules)", moduleInfo.Name, info.Name);
							continue;
						}

						if (isTestPluginInShipping)
						{
							logger.LogTrace("Disabling plugin module '{ModuleName}' from test plugin '{PluginName}' ({Configuration})", moduleInfo.Name, info.Name, Configuration);
							continue;
						}

						if (moduleInfo.IsCompiledInConfiguration(Platform, Configuration, TargetName, TargetType, Rules.bBuildDeveloperTools, Rules.bBuildRequiresCookedData, Architectures))
						{
							UEBuildModuleCPP module = FindOrCreateCppModuleByName(moduleInfo.Name, pluginReferenceChain, logger);
							if (!instance.Modules.Contains(module))
							{
								// This could be in a child plugin so scan thorugh those as well
								if (!module.RulesFile.IsUnderDirectory(info.Directory) && !info.ChildFiles.Any(childFile => module.RulesFile.IsUnderDirectory(childFile.Directory)))
								{
									throw new BuildLogEventException("Plugin '{PluginName}' (referenced via {ReferenceChain}) does not contain the '{ModuleName}' module, but lists it in '{PluginFile}'.", info.Name, referenceChain.Format(), moduleInfo.Name, info.File);
								}
								instance.DescriptorNeededAtRuntime = true;
								instance.Modules.Add(module);
							}
						}
					}
				}

				// Create the dependencies set
				HashSet<UEBuildPlugin> dependencies;
				if (info.Descriptor.Plugins != null)
				{
					dependencies = new(info.Descriptor.Plugins.Count + 1);
					foreach (PluginReferenceDescriptor nextReference in info.Descriptor.Plugins)
					{
						// Ignore any plugin dependency which is programmatically filtered out by the target
						if (Rules.ShouldIgnorePluginDependency(info, nextReference))
						{
							logger.LogDebug("Ignoring plugin '{PluginName}' (referenced via {ReferenceChain}) due to it being filtered out by the target rules.", nextReference.Name, referenceChain.Format());
							continue;
						}

						UEBuildPlugin? nextInstance = AddPlugin(nextReference, pluginReferenceChain, excludeFolders, nameToInstance, nameToInfos, logger);
						if (nextInstance != null)
						{
							if (dependencies.Add(nextInstance))
							{
								if (nextInstance.Dependencies == null)
								{
									throw new BuildException($"Found circular plugin dependency. {pluginReferenceChain.Format()} -> {nextReference.Name}");
								}
								dependencies.UnionWith(nextInstance.Dependencies);
							}
						}
					}
				}
				else
				{
					dependencies = [];
				}
					
				instance.Dependencies = dependencies;

				// Stage the descriptor if the plugin contains content or Verse code
				if (info.Descriptor.CanContainContent || info.Descriptor.CanContainVerse || dependencies.Any(x => x.DescriptorNeededAtRuntime))
				{
					instance.DescriptorNeededAtRuntime = true;
				}
			}
			return instance;
		}

		/// <summary>
		/// Checks whether a plugin path contains a platform directory fragment
		/// </summary>
		private bool ShouldExcludePlugin(PluginInfo plugin, IEnumerable<string> excludeFolders)
		{
			if (plugin.LoadedFrom == PluginLoadedFrom.Engine)
			{
				return plugin.File.ContainsAnyNames(excludeFolders, Unreal.EngineDirectory);
			}
			else if (ProjectFile != null)
			{
				return plugin.File.ContainsAnyNames(excludeFolders, ProjectFile.Directory);
			}
			else
			{
				return false;
			}
		}

		/// <summary>
		/// Every plugin name Rules.BuildPlugins will build, plus their own transitive dependencies.
		/// Precomputed here because Rules.BuildPlugins itself isn't processed until later in SetupPlugins.
		/// </summary>
		private HashSet<string> ComputeBuildPluginsClosure(Dictionary<string, PluginSet> nameToInfos)
		{
			HashSet<string> closure = new(Rules.BuildPlugins, StringComparer.InvariantCultureIgnoreCase);
			Queue<string> frontier = new(Rules.BuildPlugins);

			while (frontier.Count > 0)
			{
				string name = frontier.Dequeue();
				if (!nameToInfos.TryGetValue(name, out PluginSet? versions) || versions.ChoiceVersion is not PluginInfo info || info.Descriptor.Plugins == null)
				{
					continue;
				}

				foreach (PluginReferenceDescriptor nextReference in info.Descriptor.Plugins)
				{
					if (!nextReference.Enabled || nextReference.Optional || Rules.ShouldIgnorePluginDependency(info, nextReference))
					{
						continue;
					}

					if (!nextReference.IsEnabledForPlatform(Platform) || !nextReference.IsEnabledForTargetConfiguration(Configuration) || !nextReference.IsEnabledForTarget(TargetType))
					{
						continue;
					}

					if (!Rules.bIncludePluginsForTargetPlatforms && !nextReference.IsSupportedTargetPlatform(Platform))
					{
						continue;
					}

					if (closure.Add(nextReference.Name))
					{
						frontier.Enqueue(nextReference.Name);
					}
				}
			}

			return closure;
		}

		/// <summary>
		/// True if every dependency the plugin declares is already enabled, guaranteed via Rules.BuildPlugins,
		/// or itself a test plugin the target does not exclude - i.e. safe to sweep in without force-enabling something unwanted.
		/// </summary>
		private bool CanEnableTestPluginForTarget(PluginInfo plugin, Dictionary<string, UEBuildPlugin> nameToInstance, Dictionary<string, PluginSet> nameToInfos, HashSet<string> buildPluginsClosure, HashSet<string> excludedTestPlugins, ILogger logger, HashSet<string>? visited = null)
		{
			visited ??= new HashSet<string>(StringComparer.InvariantCultureIgnoreCase);
			if (!visited.Add(plugin.Name) || plugin.Descriptor.Plugins == null)
			{
				return true;
			}

			foreach (PluginReferenceDescriptor nextReference in plugin.Descriptor.Plugins)
			{
				if (!nextReference.Enabled || nextReference.Optional || Rules.ShouldIgnorePluginDependency(plugin, nextReference))
				{
					continue;
				}

				// Excluded for this target/platform/configuration, so this dependency doesn't need to be satisfied.
				if (!nextReference.IsEnabledForPlatform(Platform) || !nextReference.IsEnabledForTargetConfiguration(Configuration) || !nextReference.IsEnabledForTarget(TargetType))
				{
					continue;
				}

				if (!Rules.bIncludePluginsForTargetPlatforms && !nextReference.IsSupportedTargetPlatform(Platform))
				{
					continue;
				}

				if (nameToInstance.ContainsKey(nextReference.Name))
				{
					continue;
				}

				if (excludedTestPlugins.Contains(nextReference.Name))
				{
					logger.LogDebug("Skipping test plugin '{PluginName}' for {TargetName}: dependency '{DependencyName}' is listed in ExcludeTestPlugins.", plugin.Name, TargetName, nextReference.Name);
					return false;
				}

				if (buildPluginsClosure.Contains(nextReference.Name))
				{
					continue;
				}

				if (!nameToInfos.TryGetValue(nextReference.Name, out PluginSet? dependencyVersions) || dependencyVersions.ChoiceVersion is not PluginInfo dependencyInfo)
				{
					// Not optional (handled above), so AddPlugin would throw on a missing plugin here rather than skip it.
					logger.LogDebug("Skipping test plugin '{PluginName}' for {TargetName}: dependency '{DependencyName}' does not exist.", plugin.Name, TargetName, nextReference.Name);
					return false;
				}

				if (!dependencyInfo.Descriptor.TestPlugin)
				{
					logger.LogDebug("Skipping test plugin '{PluginName}' for {TargetName}: dependency '{DependencyName}' is not enabled for this target and is not itself a test plugin.", plugin.Name, TargetName, nextReference.Name);
					return false;
				}

				if (!CanEnableTestPluginForTarget(dependencyInfo, nameToInstance, nameToInfos, buildPluginsClosure, excludedTestPlugins, logger, visited))
				{
					return false;
				}
			}

			return true;
		}

		/// <summary>
		/// Scan for UBT plugins.  This also detects if the current target has a C++ style UHT that don't have
		/// an associated UBT/UHT plugin.  When this happens, the old UHT must be used.
		/// </summary>
		private void SetupUbtPlugins(ILogger logger)
		{
			if (Rules.bGenerateProjectFiles)
			{
				return;
			}

			BuildUbtPlugins(logger);
		}

		/// <summary>
		/// Builds the UBT plugins of the enabled plugins and records the ones that are UHT plugins.
		/// </summary>
		/// <param name="logger">Logger for output</param>
		private void BuildUbtPlugins(ILogger logger)
		{
			if (BuildPlugins == null)
			{
				throw new BuildException("Build plugins has not be populated");
			}

			// Collect the plugins
			UbtPlugins = PluginsBase.EnumerateUbtPlugins(ProjectFile);

			// If we found possible plugins
			(FileReference ProjectFile, FileReference TargetAssembly)[]? builtPlugins = null;
			if (UbtPlugins != null)
			{

				// Filter the UBT plugins based on the enabled plugins
				EnabledUbtPlugins = [];
				EnabledUhtPlugins = [];
				foreach (UEBuildPlugin plugin in BuildPlugins)
				{
					PluginInfo info = plugin.Info;
					EnabledUbtPlugins.AddRange(UbtPlugins.Where(p => p.IsUnderDirectory(info.Directory)));
				}
				EnabledUbtPlugins.SortBy(p => p.FullName);

				// Build the plugins. Scope the rules preprocessor defines to *.ubtplugin.csproj via UnrealEngine.CSharp.targets
				// so they don't leak into shared deps and invalidate their build records (which UAT script compilation also uses).
				Dictionary<string, IEnumerable<string>> customGlobalProperties = new() { { "UbtPluginDefineConstants", RulesAssembly.PreprocessorDefines ?? [] } };
				bool compiled = PluginsBase.BuildUbtPlugins(ProjectFile, EnabledUbtPlugins, customGlobalProperties, logger, out builtPlugins);
				if (!compiled)
				{
					throw new BuildException("Not all plugins compiled");
				}
			}

			// For all the plugins 
			foreach (UEBuildPlugin plugin in BuildPlugins)
			{
				PluginInfo info = plugin.Info;

				// Check to see if this plugin has an associated UBT plugin
				if (builtPlugins != null)
				{
					foreach ((FileReference ProjectFile, FileReference TargetAssembly) builtPlugin in builtPlugins)
					{
						if (builtPlugin.ProjectFile.IsUnderDirectory(info.Directory))
						{
							if (UhtTables.IsUhtPlugin(builtPlugin.TargetAssembly.FullName))
							{
								EnabledUhtPlugins!.Add(builtPlugin.TargetAssembly);
								break;
							}
						}
					}
				}

				EnabledUhtPlugins?.SortBy(p => p.FullName);
			}
		}

		/// <summary>
		/// Sets up the binaries for the target.
		/// </summary>
		protected void SetupBinaries(ILogger logger)
		{
			// If we're using the new method for specifying binaries, fill in the binary configurations now
			if (Rules.LaunchModuleName == null)
			{
				throw new BuildException("LaunchModuleName must be set for all targets.");
			}

			// Create the launch module
			UEBuildModuleCPP launchModule = FindOrCreateCppModuleByName(Rules.LaunchModuleName, ReferenceChain.From(TargetRulesFile.GetFileName()), logger);

			// Get the intermediate directory for the launch module directory. This can differ from the standard engine intermediate directory because it is always configuration-specific.
			DirectoryReference intermediateDirectory = launchModule.RulesFile.IsUnderDirectory(Unreal.EngineDirectory) && !ShouldCompileMonolithic()
				? DirectoryReference.Combine(EngineIntermediateDirectory.ParentDirectory!, Configuration.ToString())
				: ProjectIntermediateDirectory;

			// Construct the output paths for this target's executable
			DirectoryReference outputDirectory;
			// if we are building a program with a project file, and we are making a unique build environment, output the program to that project's binaries
			bool isUniqueBuildProgramWithExternalProject =
					Rules.Type == TargetType.Program && Rules.BuildEnvironment == TargetBuildEnvironment.Unique &&
					Rules.File.IsUnderDirectory(Unreal.EngineDirectory) &&
					ProjectFile != null && !ProjectFile.IsUnderDirectory(Unreal.EngineDirectory);

			bool outputExecutableToEngineBinaries = ShouldOutputExecutableToEngineBinaries(Rules, CompileMonolithic);

			if (isUniqueBuildProgramWithExternalProject)
			{
				// engine programs generally won't be under the directories searched in GetOutputDirectoryForExecutable, so it will return the EngineDir, even tho unique programs
				// built with a ProjectFile want to be under the Project dir, so just force it into the ProjectDir if one wasn't found otherwise
				logger.LogInformation("Overriding output directory for unique build program {Name} from {Output} to {Project}, because it is being built with external project {ProjectFile}", Rules.Name, GetOutputDirectoryForExecutable(ProjectDirectory, Rules.File), ProjectDirectory, ProjectFile);
				outputDirectory = ProjectDirectory;
			}
			else if (ProjectFile != null && (CompileMonolithic || !UseSharedBuildEnvironment) && (Rules.File.IsUnderDirectory(ProjectDirectory)))
			{
				outputDirectory = GetOutputDirectoryForExecutable(ProjectDirectory, Rules.File);
			}
			else if (outputExecutableToEngineBinaries)
			{
				outputDirectory = Unreal.EngineDirectory;
			}
			else
			{
				outputDirectory = GetOutputDirectoryForExecutable(Unreal.EngineDirectory, Rules.File);
			}

			bool compileAsDLL = Rules.bShouldCompileAsDLL && CompileMonolithic;
			// The engine binaries directory already holds the base application's executable, so a target writing there takes its own name.
			// A program's AppName may name the program whose environment it shares, which has its own executable.
			string binaryName = (CompileMonolithic || outputExecutableToEngineBinaries || TargetType == TargetType.Program) ? TargetName : AppName;
			if (Platform == UnrealTargetPlatform.Mac && Rules.MacPlatform.bForceTargetNameAsExeName)
			{
				binaryName = TargetName;
			}
			List<FileReference> outputPaths = MakeBinaryPaths(outputDirectory, binaryName, Platform, Configuration, compileAsDLL ? UEBuildBinaryType.DynamicLinkLibrary : UEBuildBinaryType.Executable, Rules.Architectures, Rules.UndecoratedConfiguration, Rules.ExeBinariesSubFolder, ProjectFile, Rules);

			// Create the binary
			UEBuildBinary binary = new(
				type: Rules.bShouldCompileAsDLL ? UEBuildBinaryType.DynamicLinkLibrary : UEBuildBinaryType.Executable,
				outputFilePaths: outputPaths,
				intermediateDirectory: intermediateDirectory,
				allowExports: Rules.bHasExports,
				buildAdditionalConsoleApp: Rules.bBuildAdditionalConsoleApp,
				buildConsoleAppOnly: Rules.bBuildConsoleAppOnly,
				primaryModule: launchModule,
				usePrecompiled: launchModule.Rules.bUsePrecompiled && outputPaths[0].IsUnderDirectory(Unreal.EngineDirectory)
			);
			Binaries.Add(binary);

			// Add the launch module to it
			launchModule.Binary = binary;
			binary.AddModule(launchModule);

		}

		/// <summary>
		/// Sets up the global compile and link environment for the target.
		/// </summary>
		[SuppressMessage("Maintainability", "CA1505:Avoid unmaintainable code", Justification = "@TODO Refactor into smaller methods")]
		public void SetupGlobalEnvironment(UEToolChain toolChain, CppCompileEnvironment globalCompileEnvironment, LinkEnvironment globalLinkEnvironment)
		{
			UEBuildPlatform buildPlatform = UEBuildPlatform.GetBuildPlatform(Platform);

			toolChain.SetUpGlobalEnvironment(Rules, globalCompileEnvironment, globalLinkEnvironment);

			// @Hack: This to prevent UHT from listing CoreUObject.init.gen.cpp as its dependency.
			// We flag the compile environment when we build UHT so that we don't need to check
			// this for each file when generating their dependencies.
			globalCompileEnvironment.HackHeaderGenerator = (AppName == "UnrealHeaderTool");

			bool useDebugCRT = globalCompileEnvironment.Configuration == CppConfiguration.Debug && Rules.bDebugBuildsActuallyUseDebugCRT;
			globalCompileEnvironment.UseDebugCRT = useDebugCRT;
			globalCompileEnvironment.Definitions.Add(String.Format("IS_PROGRAM={0}", TargetType == TargetType.Program ? "1" : "0"));
			globalCompileEnvironment.Definitions.AddRange(Rules.GlobalDefinitions);
			globalCompileEnvironment.UseSharedBuildEnvironment = (Rules.BuildEnvironment == TargetBuildEnvironment.Shared);
			globalCompileEnvironment.EnableExceptions = Rules.bForceEnableExceptions || (Rules.bCompileAgainstEditor && !Rules.bUseAutoRTFMCompiler);
			globalCompileEnvironment.EnableObjCExceptions = Rules.bForceEnableObjCExceptions || Rules.bCompileAgainstEditor;
			globalCompileEnvironment.DefaultWarningLevel = Rules.DefaultWarningLevel;
			globalCompileEnvironment.CppCompileWarnings = Rules.CppCompileWarningSettings.CloneAsWriteable();
			globalCompileEnvironment.RetainFramePointers = Rules.bRetainFramePointers;
			globalCompileEnvironment.WarningsAsErrors = Rules.bWarningsAsErrors;
			globalCompileEnvironment.OptimizationLevel = Rules.OptimizationLevel;
			globalCompileEnvironment.UseStaticCRT = Rules.bUseStaticCRT;
			globalCompileEnvironment.OmitFramePointers = Rules.bOmitFramePointers;
			globalCompileEnvironment.UsePDBFiles = Rules.bUsePDBFiles;
			globalCompileEnvironment.SupportEditAndContinue = Rules.bSupportEditAndContinue;
			globalCompileEnvironment.PreprocessOnly = Rules.bPreprocessOnly;
			globalCompileEnvironment.WithAssembly = Rules.bWithAssembly;
			globalCompileEnvironment.UseIncrementalLinking = Rules.bUseIncrementalLinking;
			globalCompileEnvironment.AllowLTCG = Rules.bAllowLTCG;
			globalCompileEnvironment.PGOProfileData = Rules.PGOProfileDataFiles;
			globalCompileEnvironment.PGOOptimize = Rules.bPGOOptimize && globalCompileEnvironment.PGOProfileData != null;
			globalCompileEnvironment.PGOProfile = Rules.bPGOProfile;
			globalCompileEnvironment.DevirtualizeFunctionCalls = Rules.bDevirtualizeFunctionCalls;
			globalCompileEnvironment.AllowRemotelyCompiledPCHs = Rules.bAllowRemotelyCompiledPCHs;
			globalCompileEnvironment.UseHeaderUnitsForPch = Rules.bUseHeaderUnitsForPch;
			globalCompileEnvironment.CheckSystemHeadersForModification = Rules.bCheckSystemHeadersForModification;
			globalCompileEnvironment.PrintTimingInfo = Rules.bPrintToolChainTimingInfo;
			globalCompileEnvironment.UseRTTI = Rules.bForceEnableRTTI;
			globalCompileEnvironment.UsePIE = Rules.bEnablePIE;
			globalCompileEnvironment.UseStackProtection = Rules.bEnableStackProtection;
			globalCompileEnvironment.UseInlining = Rules.bUseInlining;
			globalCompileEnvironment.CompileISPC = Rules.bCompileISPC;
			globalCompileEnvironment.HideSymbolsByDefault = !Rules.bPublicSymbolsByDefault;
			globalCompileEnvironment.CppStandardEngine = Rules.CppStandardEngine;
			globalCompileEnvironment.CppStandard = Rules.CppStandard;
			globalCompileEnvironment.CStandard = Rules.CStandard;
			globalCompileEnvironment.MinCpuArchX64 = Rules.MinCpuArchX64;
			globalCompileEnvironment.MinCpuArchAPX = Rules.bMinCpuArchAPX;
			globalCompileEnvironment.MinArm64CpuTarget = Rules.MinArm64CpuTarget;
			globalCompileEnvironment.AdditionalArguments = Rules.AdditionalCompilerArguments ?? String.Empty;
			globalCompileEnvironment.Deterministic = Rules.bDeterministic;
			globalCompileEnvironment.CrashDiagnosticDirectory = Rules.CrashDiagnosticDirectory;
			globalCompileEnvironment.CodeCoverage = Rules.bCodeCoverage;
			globalCompileEnvironment.CodeCoverageFilterFilesListPath = Rules.CodeCoverageFilterFiles;
			globalCompileEnvironment.CodeCoverageMethodOnly = Rules.bCodeCoverageMethodOnly;
			globalCompileEnvironment.CodeCoverageOptimized = Rules.bCodeCoverageOptimized;
			globalCompileEnvironment.ValidateFormatStrings = Rules.bValidateFormatStrings;

			globalLinkEnvironment.UseDebugCRT = useDebugCRT;
			globalLinkEnvironment.UseStaticCRT = Rules.bUseStaticCRT;
			globalLinkEnvironment.IsBuildingConsoleApplication = Rules.bIsBuildingConsoleApplication;
			globalLinkEnvironment.OmitFramePointers = Rules.bOmitFramePointers;
			globalLinkEnvironment.AlignSegmentsForHugePages = Rules.bAlignSegmentsForHugePages;
			globalLinkEnvironment.SupportEditAndContinue = Rules.bSupportEditAndContinue;
			globalLinkEnvironment.CreateMapFile = Rules.bCreateMapFile;
			globalLinkEnvironment.HasExports = Rules.bHasExports;
			globalLinkEnvironment.UsePDBFiles = Rules.bUsePDBFiles;
			globalLinkEnvironment.PackagePath = Rules.PackagePath;
			globalLinkEnvironment.CrashDiagnosticDirectory = Rules.CrashDiagnosticDirectory;
			globalLinkEnvironment.ThinLTOCacheDirectory = Rules.ThinLTOCacheDirectory;
			globalLinkEnvironment.ThinLTOCachePruningArguments = Rules.ThinLTOCachePruningArguments;
			globalLinkEnvironment.BundleDirectory = buildPlatform.GetBundleDirectory(Rules, Binaries[0].OutputFilePaths);
			globalLinkEnvironment.BundleVersion = Rules.BundleVersion;
			globalLinkEnvironment.AllowLTCG = Rules.bAllowLTCG;
			globalLinkEnvironment.PGOProfileData = Rules.PGOProfileDataFiles;
			globalLinkEnvironment.PGOOptimize = Rules.bPGOOptimize && globalLinkEnvironment.PGOProfileData != null;
			globalLinkEnvironment.PGOProfile = Rules.bPGOProfile;
			globalLinkEnvironment.UseIncrementalLinking = Rules.bUseIncrementalLinking;
			globalLinkEnvironment.Deterministic = Rules.bDeterministic;
			globalLinkEnvironment.PrintTimingInfo = Rules.bPrintToolChainTimingInfo;
			globalLinkEnvironment.UsePIE = Rules.bEnablePIE;
			globalLinkEnvironment.AdditionalArguments = Rules.AdditionalLinkerArguments ?? String.Empty;
			globalLinkEnvironment.CodeCoverage = Rules.bCodeCoverage;

			if (Rules.bPGOOptimize && Rules.bPGOProfile)
			{
				throw new BuildException("bPGOProfile and bPGOOptimize are mutually exclusive.");
			}

			if (Rules.bPGOTrainingBuild)
			{
				globalCompileEnvironment.Definitions.Add("ENABLE_PGO_PROFILE=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("ENABLE_PGO_PROFILE=0");
			}

			if (Rules.bUseHeaderUnitsForPch)
			{
				globalCompileEnvironment.Definitions.Add("UE_DEBUG_SECTION=");
				globalCompileEnvironment.Definitions.Add("UE_HEADER_UNITS=");
			}

			// Add the 'Engine/Source' path as a global include path for all modules
			globalCompileEnvironment.UserIncludePaths.Add(Unreal.EngineSourceDirectory);

			//@todo.PLATFORM: Do any platform specific tool chain initialization here if required

			string intermediateAppName = GetTargetIntermediateFolderName(AppName, IntermediateEnvironment);

			UnrealTargetConfiguration engineTargetConfiguration = Configuration == UnrealTargetConfiguration.DebugGame ? UnrealTargetConfiguration.Development : Configuration;
			DirectoryReference linkIntermediateDirectory = DirectoryReference.Combine(Unreal.EngineDirectory, PlatformIntermediateFolder, intermediateAppName, engineTargetConfiguration.ToString());

			// Installed Engine intermediates go to the project's intermediate folder. Installed Engine never writes to the engine intermediate folder. (Those files are immutable)
			// Also, when compiling in monolithic, all intermediates go to the project's folder.  This is because a project can change definitions that affects all engine translation
			// units too, so they can't be shared between different targets.  They are effectively project-specific engine intermediates.
			if (Unreal.IsEngineInstalled() || (ProjectFile != null && ShouldCompileMonolithic()))
			{
				if (ProjectFile != null)
				{
					linkIntermediateDirectory = DirectoryReference.Combine(ProjectFile.Directory, PlatformIntermediateFolder, intermediateAppName, Configuration.ToString());
				}
				else if (ForeignPlugin != null)
				{
					linkIntermediateDirectory = DirectoryReference.Combine(ForeignPlugin.Directory, PlatformIntermediateFolder, intermediateAppName, Configuration.ToString());
				}
			}

			// Put the non-executable output files (PDB, import library, etc) in the intermediate directory.
			globalLinkEnvironment.IntermediateDirectory = linkIntermediateDirectory;
			globalLinkEnvironment.OutputDirectory = globalLinkEnvironment.IntermediateDirectory;

			// By default, shadow source files for this target in the root OutputDirectory
			globalLinkEnvironment.LocalShadowDirectory = globalLinkEnvironment.OutputDirectory;

			bool compileDevTests = (Configuration != UnrealTargetConfiguration.Test && Configuration != UnrealTargetConfiguration.Shipping);
			bool compilePerfTests = compileDevTests;
			if (Rules.bForceCompileDevelopmentAutomationTests)
			{
				compileDevTests = true;
			}
			if (Rules.bForceCompilePerformanceAutomationTests)
			{
				compilePerfTests = true;
			}
			if (Rules.bForceDisableAutomationTests)
			{
				compileDevTests = compilePerfTests = false;
			}

			globalCompileEnvironment.Definitions.Add("WITH_DEV_AUTOMATION_TESTS=" + (compileDevTests ? "1" : "0"));
			globalCompileEnvironment.Definitions.Add("WITH_PERF_AUTOMATION_TESTS=" + (compilePerfTests ? "1" : "0"));

			// Target contains Low Level Tests
			// The modules of a module tests target are built without, so all module tests share them. Its launch module holds the tests and turns this on for itself.
			bool withLowLevelTests = Rules.WithLowLevelTests && Rules.InnerTestTargetRules?.ModuleTestsTarget != true;
			globalCompileEnvironment.Definitions.Add(String.Format("WITH_LOW_LEVEL_TESTS={0}", withLowLevelTests ? "1" : "0"));
			// Target contains Low Level Tests or Functional Tests
			globalCompileEnvironment.Definitions.Add(String.Format("WITH_TESTS={0}", withLowLevelTests || compileDevTests || compilePerfTests ? "1" : "0"));

			globalCompileEnvironment.Definitions.Add("UNICODE");
			globalCompileEnvironment.Definitions.Add("_UNICODE");
			globalCompileEnvironment.Definitions.Add("__UNREAL__");

			globalCompileEnvironment.Definitions.Add($"UE_AUTORTFM={(toolChain.ShouldEnableAutoRTFM(Rules) ? "1" : "0")}");

			globalCompileEnvironment.Definitions.Add(String.Format("IS_MONOLITHIC={0}", ShouldCompileMonolithic() ? "1" : "0"));
			globalCompileEnvironment.Definitions.Add(String.Format("UE_MERGED_MODULES={0}", Rules.bMergeModules ? "1" : "0"));

			globalCompileEnvironment.Definitions.Add(String.Format("WITH_ENGINE={0}", Rules.bCompileAgainstEngine ? "1" : "0"));
			globalCompileEnvironment.Definitions.Add(String.Format("WITH_UNREAL_DEVELOPER_TOOLS={0}", Rules.bBuildDeveloperTools ? "1" : "0"));
			globalCompileEnvironment.Definitions.Add(String.Format("WITH_UNREAL_TARGET_DEVELOPER_TOOLS={0}", Rules.bBuildTargetDeveloperTools ? "1" : "0"));

			// Set a macro to control whether to initialize ApplicationCore. Command line utilities should not generally need this.
			if (Rules.bCompileAgainstApplicationCore)
			{
				globalCompileEnvironment.Definitions.Add("WITH_APPLICATION_CORE=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("WITH_APPLICATION_CORE=0");
			}

			if (Rules.bCompileAgainstCoreUObject)
			{
				globalCompileEnvironment.Definitions.Add("WITH_COREUOBJECT=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("WITH_COREUOBJECT=0");
			}

			if (Rules.bEnableConstInitUObject)
			{
				globalCompileEnvironment.Definitions.Add("UE_WITH_CONSTINIT_UOBJECT=1");
				globalCompileEnvironment.Definitions.Add("WITH_HOT_RELOAD=0");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("UE_WITH_CONSTINIT_UOBJECT=0");
			}

			if (Rules.bEnableTrace)
			{
				globalCompileEnvironment.Definitions.Add("UE_TRACE_ENABLED=1");
				globalCompileEnvironment.Definitions.Add("UE_TRACE_ASSERT_FMT=checkf");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("UE_TRACE_ENABLED=0");
			}

			if (Rules.bForceEnableTrace)
			{
				globalCompileEnvironment.Definitions.Add("UE_TRACE_FORCE_ENABLED=1");
				globalCompileEnvironment.Definitions.Add("UE_TRACE_ASSERT_FMT=checkf");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("UE_TRACE_FORCE_ENABLED=0");
			}

			if (Rules.bUseVerseBPVM)
			{
				globalCompileEnvironment.Definitions.Add("WITH_VERSE_BPVM=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("WITH_VERSE_BPVM=0");
			}

			if (Rules.bCompileWithStatsWithoutEngine)
			{
				globalCompileEnvironment.Definitions.Add("USE_STATS_WITHOUT_ENGINE=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("USE_STATS_WITHOUT_ENGINE=0");
			}

			if (Rules.bCompileWithPluginSupport)
			{
				globalCompileEnvironment.Definitions.Add("WITH_PLUGIN_SUPPORT=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("WITH_PLUGIN_SUPPORT=0");
			}

			if (Rules.bCompileWithAccessibilitySupport && !Rules.bIsBuildingConsoleApplication)
			{
				globalCompileEnvironment.Definitions.Add("WITH_ACCESSIBILITY=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("WITH_ACCESSIBILITY=0");
			}

			if (Rules.bWithPerfCounters)
			{
				globalCompileEnvironment.Definitions.Add("WITH_PERFCOUNTERS=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("WITH_PERFCOUNTERS=0");
			}

			if (Rules.bWithFixedTimeStepSupport)
			{
				globalCompileEnvironment.Definitions.Add("WITH_FIXED_TIME_STEP_SUPPORT=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("WITH_FIXED_TIME_STEP_SUPPORT=0");
			}

			if (Rules.bAllowEngineStdioOutput)
			{
				globalCompileEnvironment.Definitions.Add("UE_ALLOW_ENGINE_STDIO_OUTPUT=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("UE_ALLOW_ENGINE_STDIO_OUTPUT=0");
			}

			if (Rules.bUseLoggingInShipping)
			{
				globalCompileEnvironment.Definitions.Add("USE_LOGGING_IN_SHIPPING=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("USE_LOGGING_IN_SHIPPING=0");
			}

			if (Rules.bUseConsoleInShipping)
			{
				globalCompileEnvironment.Definitions.Add("ALLOW_CONSOLE_IN_SHIPPING=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("ALLOW_CONSOLE_IN_SHIPPING=0");
			}

			if (Rules.bAllowProfileGPUInTest)
			{
				globalCompileEnvironment.Definitions.Add("ALLOW_PROFILEGPU_IN_TEST=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("ALLOW_PROFILEGPU_IN_TEST=0");
			}

			if (Rules.bAllowProfileGPUInShipping)
			{
				globalCompileEnvironment.Definitions.Add("ALLOW_PROFILEGPU_IN_SHIPPING=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("ALLOW_PROFILEGPU_IN_SHIPPING=0");
			}

			if (Rules.bUseChecksInShipping)
			{
				globalCompileEnvironment.Definitions.Add("USE_CHECKS_IN_SHIPPING=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("USE_CHECKS_IN_SHIPPING=0");
			}

			if (Rules.bTCHARIsUTF8)
			{
				globalCompileEnvironment.Definitions.Add("USE_UTF8_TCHARS=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("USE_UTF8_TCHARS=0");
			}

			if (Rules.bUseExecCommandsInShipping)
			{
				globalCompileEnvironment.Definitions.Add("UE_ALLOW_EXEC_COMMANDS_IN_SHIPPING=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("UE_ALLOW_EXEC_COMMANDS_IN_SHIPPING=0");
			}

			if (WithEditor)
			{
				globalCompileEnvironment.Definitions.Add("WITH_EDITOR=1");
				globalCompileEnvironment.Definitions.Add("WITH_IOSTORE_IN_EDITOR=1");
			}
			else if (!globalCompileEnvironment.Definitions.Contains("WITH_EDITOR=0"))
			{
				globalCompileEnvironment.Definitions.Add("WITH_EDITOR=0");
			}

			if (Rules.bBuildWithEditorOnlyData == false)
			{
				globalCompileEnvironment.Definitions.Add("WITH_EDITORONLY_DATA=0");
			}

			// Check if client-only code should be compiled out.
			globalCompileEnvironment.Definitions.Add(String.Format("WITH_CLIENT_CODE={0}", Rules.bWithClientCode ? 1 : 0));

			// Check if server-only code should be compiled out.
			globalCompileEnvironment.Definitions.Add(String.Format("WITH_SERVER_CODE={0}", Rules.bWithServerCode ? 1 : 0));

			globalCompileEnvironment.Definitions.Add(String.Format("UE_FNAME_OUTLINE_NUMBER={0}", Rules.bFNameOutlineNumber ? 1 : 0));

			// Set the defines for Push Model
			if (Rules.bWithPushModel)
			{
				globalCompileEnvironment.Definitions.Add("WITH_PUSH_MODEL=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("WITH_PUSH_MODEL=0");
			}

			// Set the define for whether we're compiling with CEF3
			if (Rules.bCompileCEF3 && (Platform == UnrealTargetPlatform.Win64 || Platform == UnrealTargetPlatform.Mac || Platform == UnrealTargetPlatform.Linux))
			{
				globalCompileEnvironment.Definitions.Add("WITH_CEF3=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("WITH_CEF3=0");
			}

			if(Rules.bMultiViewPerSlateWindowSupport && Rules.bCompileAgainstEditor && UEBuildPlatform.IsPlatformInGroup(Platform, UnrealPlatformGroup.Apple))
			{
				globalCompileEnvironment.Definitions.Add("WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("WITH_MULTI_VIEW_SLATE_WINDOW_SUPPORT=0");
			}

			// Set the define for enabling live coding
			if (Rules.bWithLiveCoding)
			{
				globalCompileEnvironment.Definitions.Add("WITH_LIVE_CODING=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("WITH_LIVE_CODING=0");
			}

			if (Rules.bWithExtendedTLS)
			{
				globalCompileEnvironment.Definitions.Add("WITH_EXTENDED_TLS=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("WITH_EXTENDED_TLS=0");
			}

			// Whether C++20 modules are enabled
			if (Rules.bEnableCppModules)
			{
				globalCompileEnvironment.Definitions.Add("WITH_CPP_MODULES=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("WITH_CPP_MODULES=0");
			}

			if (Rules.bDefineForceInlineHintToInline)
			{
				globalCompileEnvironment.Definitions.Add("UE_DEFINE_FORCEINLINE_HINT_TO_INLINE=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("UE_DEFINE_FORCEINLINE_HINT_TO_INLINE=0");
			}

			if (Rules.bUseSparseSetStrictMode)
			{
				globalCompileEnvironment.Definitions.Add("UE_USE_SPARSE_SET_STRICT_MODE=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("UE_USE_SPARSE_SET_STRICT_MODE=0");
			}

			if (Rules.bUseCompactSetAsDefault)
			{
				globalCompileEnvironment.Definitions.Add("UE_USE_COMPACT_SET_AS_DEFAULT=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("UE_USE_COMPACT_SET_AS_DEFAULT=0");
			}

			// Define the custom config if specified, this should not be set in an editor build
			if (!UseSharedBuildEnvironment && !String.IsNullOrEmpty(Rules.CustomConfig))
			{
				globalCompileEnvironment.Definitions.Add(String.Format("CUSTOM_CONFIG=\"{0}\"", Rules.CustomConfig));
			}

			// Compile in the names of the module manifests
			globalCompileEnvironment.Definitions.Add(String.Format("UBT_MODULE_MANIFEST=\"{0}\"", ModuleManifest.GetStandardFileName(AppName, Platform, Configuration, Architectures, false)));
			globalCompileEnvironment.Definitions.Add(String.Format("UBT_MODULE_MANIFEST_DEBUGGAME=\"{0}\"", ModuleManifest.GetStandardFileName(AppName, Platform, UnrealTargetConfiguration.DebugGame, Architectures, true)));

			// Compile in the names of the loadorder manifests.
			if (!CompileMonolithic && buildPlatform.RequiresLoadOrderManifest(Rules))
			{
				globalCompileEnvironment.Definitions.Add(String.Format("UBT_LOADORDER_MANIFEST=\"{0}\"", LoadOrderManifest.GetStandardFileName(AppName, Platform, Configuration, Architectures)));
				globalCompileEnvironment.Definitions.Add(String.Format("UBT_LOADORDER_MANIFEST_DEBUGGAME=\"{0}\"", LoadOrderManifest.GetStandardFileName(AppName, Platform, UnrealTargetConfiguration.DebugGame, Architectures)));
			}

			// tell the compiled code the name of the UBT platform (this affects folder on disk, etc that the game may need to know)
			globalCompileEnvironment.Definitions.Add(String.Format("UBT_COMPILED_PLATFORM=" + Platform.ToString()));
			globalCompileEnvironment.Definitions.Add(String.Format("UBT_COMPILED_TARGET=" + TargetType.ToString()));
			// We are not setting this for multi-arch builds as they will set it in the CppCompileEnvironment directly.
			// This is the global compile environment, before we separate out per-architecture.
			if (!Architectures.bIsMultiArch)
			{
				globalCompileEnvironment.Definitions.Add(String.Format("UBT_COMPILED_ARCHITECTURE=" + Architectures.SingleArchitecture.ToString()));
			}

			// Set the global app name
			globalCompileEnvironment.Definitions.Add(String.Format("UE_APP_NAME=\"{0}\"", AppName));

			// Set the global
			if (Rules.bWarningsAsErrors)
			{
				globalCompileEnvironment.Definitions.Add("UE_WARNINGS_AS_ERRORS=1");
			}
			else
			{
				globalCompileEnvironment.Definitions.Add("UE_WARNINGS_AS_ERRORS=0");
			}

			// Setup defines for statically selected allocator type
			string[] mapping = [
				"FORCE_ANSI_ALLOCATOR",
				"USE_MALLOC_BINNED2",
				"USE_MALLOC_BINNED3",
				"USE_MALLOC_BINNED4",
			];

			for (int i = 0; i < (int)StaticAllocatorType.None; ++i)
			{
				if (globalCompileEnvironment.Definitions.Contains(mapping[i] + "=0") || globalCompileEnvironment.Definitions.Contains(mapping[i] + "=1"))
				{
					throw new BuildException("Target `{0}` contains a definition for `{1}` allocator define. It conflicts with the new allocator type declatation via UBT. Please use `StaticAllocator = StaticAllocatorType.{2};` in your *.Target.cs instead", TargetName, mapping[i], ((StaticAllocatorType)i).ToString());
				}

				string enabledValue = Rules.StaticAllocator == (StaticAllocatorType)i ? "=1" : "=0";
				globalCompileEnvironment.Definitions.Add(mapping[i] + enabledValue);
			}

			// Initialize the compile and link environments for the platform, configuration, and project.
			buildPlatform.SetUpEnvironment(Rules, globalCompileEnvironment, globalLinkEnvironment);
			buildPlatform.SetUpConfigurationEnvironment(Rules, globalCompileEnvironment, globalLinkEnvironment);
		}

		public static CppConfiguration GetCppConfiguration(UnrealTargetConfiguration configuration)
		{
			switch (configuration)
			{
				case UnrealTargetConfiguration.Debug:
					return CppConfiguration.Debug;
				case UnrealTargetConfiguration.DebugGame:
				case UnrealTargetConfiguration.Development:
					return CppConfiguration.Development;
				case UnrealTargetConfiguration.Shipping:
					return CppConfiguration.Shipping;
				case UnrealTargetConfiguration.Test:
					return CppConfiguration.Shipping;
				default:
					throw new BuildException("Unhandled target configuration");
			}
		}

		/// <summary>
		/// Create a rules object for the given module, and set any default values for this target
		/// </summary>
		private ModuleRules CreateModuleRulesAndSetDefaults(string moduleName, ReferenceChain referenceChain, ILogger logger)
		{
			// Create the rules from the assembly
			ModuleRules rulesObject = RulesAssembly.CreateModuleRules(moduleName, Rules, referenceChain, logger);

			// Set whether the module requires an IMPLEMENT_MODULE macro
			if (!rulesObject.bRequiresImplementModule.HasValue)
			{
				rulesObject.bRequiresImplementModule = (rulesObject.Type == ModuleRules.ModuleType.CPlusPlus && rulesObject.Name != Rules.LaunchModuleName);
			}

			// Reads additional dependencies array for project module from project file and fills PrivateDependencyModuleNames.
			if (ProjectDescriptor != null && ProjectDescriptor.Modules != null)
			{
				ModuleDescriptor? module = ProjectDescriptor.Modules.FirstOrDefault(x => x.Name.Equals(moduleName, StringComparison.OrdinalIgnoreCase));
				if (module != null && module.AdditionalDependencies != null)
				{
					rulesObject.PrivateDependencyModuleNames.AddRange(module.AdditionalDependencies);
				}
			}

			// If compiling with the AutoRTFM compiler, implicitly depend on the AutoRTFM runtime.
			// Exclude Instrumentation to avoid circular dependency (Instrumentation -> AutoRTFM -> Instrumentation).
			// Exclude external modules to avoid circular dependency in test targets (AutoRTFM -> Catch2 -> AutoRTFM).
			if (Rules.bUseAutoRTFMCompiler && moduleName != "AutoRTFM" && moduleName != "Instrumentation" && rulesObject.Type != ModuleRules.ModuleType.External)
			{
				rulesObject.PrivateDependencyModuleNames.Add("AutoRTFM");
			}

			// Make sure include paths don't end in trailing slashes. This can result in enclosing quotes being escaped when passed to command line tools.
			RemoveTrailingSlashes(rulesObject.PublicIncludePaths);
			RemoveTrailingSlashes(rulesObject.PublicSystemIncludePaths);
			RemoveTrailingSlashes(rulesObject.InternalIncludePaths);
			RemoveTrailingSlashes(rulesObject.PrivateIncludePaths);
			RemoveTrailingSlashes(rulesObject.PublicSystemLibraryPaths);

			rulesObject.PrivateDefinitions.Add($"UE_MODULE_NAME=\"{moduleName}\"");
			rulesObject.PrivateDefinitions.Add($"UE_PLUGIN_NAME=\"{(rulesObject._plugin?.Name ?? String.Empty)}\"");

			// Module validation can be found in UEBuildModuleCPP.ValidateModule()

			return rulesObject;
		}

		/// <summary>
		/// Utility function to remove trailing slashes from a list of paths
		/// </summary>
		/// <param name="paths">List of paths to process</param>
		private static void RemoveTrailingSlashes(List<string> paths)
		{
			for (int idx = 0; idx < paths.Count; idx++)
			{
				paths[idx] = paths[idx].TrimEnd('\\');
			}
		}

		/// <summary>
		/// Determines the relative base directory path from the specified Binary directory to the Engine base directory if possible.
		/// </summary>
		/// <param name="binaryDirectory">Directory that contains the platform subdirectoies for each UBT built binary</param>
		/// <param name="targetPlatform">Platform that the binary is for</param>
		/// <returns>A string specifying the relative path from the binary directory to the engine base dir, or null if this isn't contained within the engine hierarhcy</returns>
		public static string? GetRelativeBaseDir(DirectoryReference binaryDirectory, UnrealTargetPlatform targetPlatform)
		{
			if (binaryDirectory.IsUnderDirectory(Unreal.EngineDirectory))
			{
				DirectoryReference baseDir = DirectoryReference.Combine(Unreal.EngineDirectory, "Binaries", targetPlatform.ToString());
				if (baseDir != binaryDirectory)
				{
					return baseDir.MakeRelativeTo(binaryDirectory).Replace(Path.DirectorySeparatorChar, '/');
				}
			}

			return null;
		}

		/// <summary>
		/// Throws an exception if the target does not allow a module. Every kind of reference creates the module, so this finds modules that are
		/// only used for their headers or loaded by name too.
		/// </summary>
		/// <param name="rulesObject">Rules of the module</param>
		/// <param name="referenceChain">Chain of references causing this module to be instantiated, for display in the error message</param>
		private void ThrowIfModuleIsDisallowed(ModuleRules rulesObject, ReferenceChain referenceChain)
		{
			if (Rules.DisallowedModules.Contains(rulesObject.Name) || Rules.DisallowedModuleDirectories.Any(disallowed => rulesObject.GetAllModuleDirectories().Any(x => x.IsUnderDirectory(disallowed))))
			{
				throw new BuildLogEventException("Target '{TargetName}' does not allow module '{ModuleName}' (referenced via {ReferenceChain}), not even for its headers or to load it by name. Remove \"{ModuleName}\" from the last .Build.cs file in that chain, or remove that module from the target. The .Target.cs file lists what is not allowed in DisallowedModules and DisallowedModuleDirectories.", TargetName, rulesObject.Name, referenceChain.Format(), rulesObject.Name);
			}
		}

		/// <summary>
		/// Finds a module given its name.  Throws an exception if the module couldn't be found.
		/// </summary>
		/// <param name="moduleName">Name of the module</param>
		/// <param name="referenceChain">Chain of references causing this module to be instantiated, for display in error messages</param>
		/// <param name="logger">Logger for output</param>
		public UEBuildModule CreateModuleByName(string moduleName, ReferenceChain referenceChain, ILogger logger)
		{
			// @todo projectfiles: Cross-platform modules can appear here during project generation, but they may have already
			//   been filtered out by the project generator.  This causes the projects to not be added to directories properly.
			ModuleRules rulesObject = CreateModuleRulesAndSetDefaults(moduleName, referenceChain, logger);
			ThrowIfModuleIsDisallowed(rulesObject, referenceChain);

			// Clear the bUsePrecompiled flag if we're compiling a foreign plugin; since it's treated like an engine module, it will default to true in an installed build.
			if (rulesObject._plugin != null && rulesObject._plugin.File == ForeignPlugin)
			{
				rulesObject.bPrecompile = true;
				rulesObject.bUsePrecompiled = false;
			}

			// Get the base directory for paths referenced by the module. If the module's under the UProject source directory use that, otherwise leave it relative to the Engine source directory.
			if (ProjectFile != null)
			{
				DirectoryReference projectSourceDirectoryName = DirectoryReference.Combine(ProjectFile.Directory, "Source");
				if (rulesObject.File.IsUnderDirectory(projectSourceDirectoryName))
				{
					rulesObject.PublicIncludePaths = CombinePathList(projectSourceDirectoryName, rulesObject.PublicIncludePaths);
					rulesObject.InternalIncludePaths = CombinePathList(projectSourceDirectoryName, rulesObject.InternalIncludePaths);
					rulesObject.PrivateIncludePaths = CombinePathList(projectSourceDirectoryName, rulesObject.PrivateIncludePaths);
					rulesObject.PublicSystemLibraryPaths = CombinePathList(projectSourceDirectoryName, rulesObject.PublicSystemLibraryPaths);
				}
			}

			// Get the generated code directory. In a shared build environment, plugins write to their own intermediate directory so they can be copied between projects,
			// and engine modules to the engine intermediate directory. External plugins that are not precompiled write to the project's Intermediate/External folder
			// with their other intermediates, and anything else goes in the project folder.
			DirectoryReference? generatedCodeDirectory = null;
			if (rulesObject.Type != ModuleRules.ModuleType.External)
			{
				// Get the base directory. UHT does not write the generated code of precompiled modules, so they read it from where it was built.
				bool useExternalFolder = UsesExternalIntermediateFolder(rulesObject) && !rulesObject.bUsePrecompiled;
				if (UseSharedBuildEnvironment && !useExternalFolder)
				{
					generatedCodeDirectory = rulesObject.Context.DefaultOutputBaseDir;
				}
				else
				{
					generatedCodeDirectory = ProjectDirectory;
				}

				// Get the subfolder containing generated code - we don't need architecture information since these are shared between all arches for a platform, as well as shared between all intermediate environment variants
				generatedCodeDirectory = DirectoryReference.Combine(generatedCodeDirectory, GetPlatformIntermediateFolder(Platform, null, useExternalFolder), AppName, "Inc");

				// Append the binaries subfolder, if present. We rely on this to ensure that build products can be filtered correctly.
				if (rulesObject.BinariesSubFolder != null)
				{
					generatedCodeDirectory = DirectoryReference.Combine(generatedCodeDirectory, rulesObject.BinariesSubFolder);
				}

				// Finally, append the module name (using the ShortName if it has been set)
				generatedCodeDirectory = DirectoryReference.Combine(generatedCodeDirectory, rulesObject.ShortName ?? moduleName);
			}

			// For legacy modules, add a bunch of default include paths.
			if (rulesObject.Type == ModuleRules.ModuleType.CPlusPlus && rulesObject.bAddDefaultIncludePaths && (rulesObject._plugin != null || (ProjectFile != null && rulesObject.File.IsUnderDirectory(ProjectFile.Directory))))
			{
				// Add the module source directory
				DirectoryReference baseSourceDirectory;
				if (rulesObject._plugin != null)
				{
					baseSourceDirectory = DirectoryReference.Combine(rulesObject._plugin.Directory, "Source");
				}
				else
				{
					baseSourceDirectory = DirectoryReference.Combine(ProjectFile!.Directory, "Source");
				}

				// If it's a game module (plugin or otherwise), add the root source directory to the include paths.
				if (rulesObject.File.IsUnderDirectory(baseSourceDirectory) || (rulesObject._plugin != null && rulesObject._plugin.LoadedFrom == PluginLoadedFrom.Project))
				{
					if (DirectoryItem.GetItemByDirectoryReference(baseSourceDirectory).Exists)
					{
						rulesObject.PublicIncludePaths.Add(NormalizeIncludePath(baseSourceDirectory));
					}
				}

				// Resolve private include paths against the project source root
				for (int idx = 0; idx < rulesObject.PrivateIncludePaths.Count; idx++)
				{
					string privateIncludePath = rulesObject.PrivateIncludePaths[idx];
					if (!Path.IsPathRooted(privateIncludePath))
					{
						privateIncludePath = DirectoryReference.Combine(baseSourceDirectory, privateIncludePath).FullName;
					}
					rulesObject.PrivateIncludePaths[idx] = privateIncludePath;
				}
			}

			// Allow the current target to modify the module rules
			ModifyModuleRulesForTarget(moduleName, rulesObject);

			// Allow the current platform to modify the module rules
			UEBuildPlatform.GetBuildPlatform(Platform).ModifyModuleRulesForActivePlatform(moduleName, rulesObject, Rules);

			// Allow all build platforms to 'adjust' the module setting.
			// This will allow undisclosed platforms to make changes without
			// exposing information about the platform in publicly accessible
			// locations.
			UEBuildPlatform.PlatformModifyHostModuleRules(moduleName, rulesObject, Rules);

			// If there are files to generate for module, then we have to create Gen directory and add it as public include
			if (rulesObject.FilesToGenerate.Count != 0)
			{
				DirectoryReference genDir = DirectoryReference.Combine(GetModuleIntermediateDirectory(rulesObject, Architectures), "Gen");
				DirectoryReference.CreateDirectory(genDir);
				rulesObject.PublicIncludePaths.Add(NormalizeIncludePath(genDir));
			}

			// Now, go ahead and create the module builder instance
			UEBuildModule module = InstantiateModule(rulesObject, generatedCodeDirectory, logger);

			// Check if this module conflicts with the ShortName of any other existing modules
			if (!_usedShortNames.TryAdd(module.Rules.ShortName ?? module.Name, module))
			{
				UEBuildModule? conflictingModule = _usedShortNames[module.Rules.ShortName ?? module.Name];
				logger.LogError("Conflicting module short names found, unable to create module {Name}", module.Name);
				logger.LogInformation(" * Name={Name} ShortName={ShortName} Path={Path}", conflictingModule.Name, conflictingModule.Rules.ShortName ?? conflictingModule.Name, conflictingModule.RulesFile);
				logger.LogInformation(" * Name={Name} ShortName={ShortName} Path={Path}", module.Name, module.Rules.ShortName ?? module.Name, module.RulesFile);

				throw new BuildException("Unable to create module {0} (ShortName={1}) as it conflicts with existing module {2} (ShortName={3})",
					module.Name, module.Rules.ShortName ?? module.Name,
					conflictingModule.Name, conflictingModule.Rules.ShortName ?? conflictingModule.Name);
			}
			return module;
		}

		/// <summary>
		/// Finds a module given its name.  Throws an exception if the module couldn't be found.
		/// </summary>
		/// <param name="moduleName">Name of the module</param>
		/// <param name="referenceChain">Chain of references causing this module to be instantiated, for display in error messages</param>
		/// <param name="logger">Logger for output</param>
		public UEBuildModule FindOrCreateModuleByName(string moduleName, ReferenceChain referenceChain, ILogger logger)
		{
			UEBuildModule? module;
			if (!_modules.TryGetValue(moduleName, out module))
			{
				module = CreateModuleByName(moduleName, referenceChain, logger);
				_modules.Add(module.Name, module);
			}

			// Warn if the module reference has incorrect text case
			if (!module.Name.Equals(moduleName, StringComparison.Ordinal) && module.Name.Equals(moduleName, StringComparison.OrdinalIgnoreCase))
			{
				logger.LogWarning("Module '{ModuleName}' (referenced via {ReferenceChain}) has incorrect text case. Did you mean '{PossibleModuleName}'?", moduleName, referenceChain.Format(), module.Name);
			}
			return module;
		}

		/// <summary>
		/// Constructs a new C++ module
		/// </summary>
		/// <param name="moduleName">Name of the module</param>
		/// <param name="referenceChain">Chain of references causing this module to be instantiated, for display in error messages</param>
		/// <param name="logger">Logger for output</param>
		/// <returns>New C++ module</returns>
		public UEBuildModuleCPP FindOrCreateCppModuleByName(string moduleName, ReferenceChain referenceChain, ILogger logger)
		{
			UEBuildModuleCPP? cppModule = FindOrCreateModuleByName(moduleName, referenceChain, logger) as UEBuildModuleCPP;
			if (cppModule == null)
			{
				throw new BuildLogEventException("'{ModuleName}' is not a C++ module (referenced via {ReferenceChain})", moduleName, referenceChain.Format());
			}
			return cppModule;
		}

		protected UEBuildModule InstantiateModule(
			ModuleRules rulesObject,
			DirectoryReference? generatedCodeDirectory,
			ILogger logger)
		{
			switch (rulesObject.Type)
			{
				case ModuleRules.ModuleType.CPlusPlus:
					return new UEBuildModuleCPP(
							rules: rulesObject,
							intermediateDirectory: GetModuleIntermediateDirectory(rulesObject, Architectures),
							intermediateDirectoryNoArch: GetModuleIntermediateDirectory(rulesObject, null),
							generatedCodeDirectory: generatedCodeDirectory,
							logger
						);

				case ModuleRules.ModuleType.External:
					return new UEBuildModuleExternal(
							rules: rulesObject,
							intermediateDirectory: GetModuleIntermediateDirectory(rulesObject, Architectures),
							intermediateDirectoryNoArch: GetModuleIntermediateDirectory(rulesObject, null),
							logger
						);

				default:
					throw new BuildException("Unrecognized module type specified by 'Rules' object {0}", rulesObject.ToString());
			}
		}

		/// <summary>
		/// Normalize an include path to be relative to the engine source directory
		/// </summary>
		public static string NormalizeIncludePath(DirectoryReference directory)
		{
			return Utils.CleanDirectorySeparators(directory.MakeRelativeTo(Unreal.EngineSourceDirectory), '/');
		}

		/// <summary>
		/// Finds a module given its name.  Throws an exception if the module couldn't be found.
		/// </summary>
		public UEBuildModule GetModuleByName(string name)
		{
			UEBuildModule? result;
			if (_modules.TryGetValue(name, out result))
			{
				return result;
			}
			else
			{
				throw new BuildException("Couldn't find referenced module '{0}'.", name);
			}
		}

		/// <summary>
		/// Combines a list of paths with a base path.
		/// </summary>
		/// <param name="basePath">Base path to combine with. May be null or empty.</param>
		/// <param name="pathList">List of input paths to combine with. May be null.</param>
		/// <returns>List of paths relative The build module object for the specified build rules source file</returns>
		private static List<string> CombinePathList(DirectoryReference basePath, List<string> pathList)
		{
			List<string> newPathList = [];
			foreach (string path in pathList)
			{
				if (path.StartsWith("$(", StringComparison.Ordinal))
				{
					newPathList.Add(path);
				}
				else
				{
					newPathList.Add(System.IO.Path.Combine(basePath.FullName, path));
				}
			}
			return newPathList;
		}

		private static void GatherExtraGeneratedCPPFileTypes(TargetMakefile makefile, CppCompileEnvironment globalCompileEnvironment)
		{
			if (makefile.EnabledUhtPlugins == null || makefile.EnabledUhtPlugins.Length == 0)
			{
				return;
			}

			globalCompileEnvironment.HasUndeclaredGeneratedCPPFiles = true;

			UhtTables tables = new();
			tables.AddPlugins(makefile.EnabledUhtPlugins.Select(x => x.FullName));

			foreach (UhtExporter exporter in tables.ExporterTable)
			{
				if (exporter.Options.HasAnyFlags(UhtExporterOptions.CompileOutput))
				{
					globalCompileEnvironment.ExtraGeneratedCPPFileTypes.AddRange(exporter.CppFilters);
				}
			}
		}
	}
}
