// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Linq;
using System.Text;
using EpicGames.Core;
using EpicGames.UHT.Types;
using EpicGames.UHT.Utils;

namespace EpicGames.UHT.Exporters.CodeGen;

static class UhtClassGeneratorPackage
{
	extension(StringBuilder builder)
	{
		public StringBuilder AppendPackage(UhtObjectLinker linker, UhtPackage package, List<UhtField> singletons, IoHash bodiesHash, IoHash declarationsHash)
		{
			UhtSession session = linker.Session;
			UhtUsedDefineScopes<UhtField> packageSingletons = new([.. singletons.Where(x => x.Package == package)]);
			EPackageFlags flags = package.PackageFlags & (EPackageFlags.ClientOptional | EPackageFlags.ServerSideOnly | EPackageFlags.EditorOnly | EPackageFlags.Developer | EPackageFlags.UncookedOnly);

			// A shared package exists only where one of its types is compiled, so a module whose types are all scoped
			// out (for example test types without WITH_TESTS) doesn't register the other module's package
			List<UhtType>? sharedTypes = package.IsSharedScriptPackage ? [.. RegisteredTypes(package)] : null;
			bool wrapPackage = sharedTypes != null && AreAllScoped(sharedTypes);
			if (wrapPackage)
			{
				builder.AppendIfAnyScope(new UhtUsedDefineScopes<UhtType>(sharedTypes!));
			}

			// Entire loop body is #if/#else/#endif
			builder.AppendConstInitBlock(session, () =>
			{
				builder.Append($"constinit UPackage {package.ConstInitSingletonName}( \r\n")
					.Append("\tUE::CodeGen::ConstInit::FPackageParams{\r\n")
					.Append("\t\t.Object = UE::CodeGen::ConstInit::FObjectParams{\r\n")
					.Append("\t\t\t.Flags = RF_Public,\r\n")
					.Append($"\t\t\t.Class = {linker.ConstInitSingletonRef(session.UPackage)},\r\n")
					.Append($"\t\t\t.NameUTF8 = UTF8TEXT({package.SourceName.Utf8Literal}),\r\n")
					.Append("\t\t\t.Outer = nullptr,\r\n")
					.Append("\t\t},\r\n")
					.Append($"\t\t.Flags = EPackageFlags(PKG_CompiledIn | 0x{(uint)flags:X8}),\r\n")
					.Append($"\t\tIF_WITH_METADATA(.MetaData = ").AppendMetaDataArrayView(package.MetaData, UhtNames.TypeId, 0, ",)\r\n")
					.Append($"\t\t.BodiesHash = 0x{(uint)bodiesHash:X8},\r\n\t\t.DeclarationsHash = 0x{(uint)declarationsHash:X8},\r\n}});\r\n\r\n");
			});

			builder.AppendParamsBlock(session, () =>
			{
				builder.Append($"static FPackageRegistrationInfo Z_Registration_Info_UPackage_{package.StrippedName};\r\n")
					.Append($"FORCENOINLINE UPackage* {package.RegisteredSingletonName}(ETypeConstructPhase)\r\n")
					.Append("{\r\n")
					.Append($"\tif (!Z_Registration_Info_UPackage_{package.StrippedName}.OuterSingleton)\r\n")
					.Append("\t{\r\n");

				builder.AppendInstances(packageSingletons,
					builder => builder.Append("\t\tstatic FTypeConstructFunc* SingletonFuncArray[] = {\r\n"),
					(builder, fieldObj, _) => builder.Append($"\t\t\t(FTypeConstructFunc*){fieldObj.RegisteredSingletonName},\r\n"),
					builder => builder.Append("\t\t};\r\n"));

				builder.Append("\t\tstatic const UECodeGen_Private::FPackageParams PackageParams = {\r\n");
				builder.Append($"\t\t\t{package.SourceName.Utf8Literal},\r\n");
				builder.AppendArrayPtrLine(packageSingletons, UhtNames.SingletonFuncArrayId, 3, ",\r\n");
				builder.AppendArrayCountLine(packageSingletons, UhtNames.SingletonFuncArrayId, 3, ",\r\n");
				builder.Append($"\t\t\tPKG_CompiledIn | 0x{(uint)flags:X8},\r\n");
				builder.Append($"\t\t\t0x{(uint)bodiesHash:X8},\r\n");
				builder.Append($"\t\t\t0x{(uint)declarationsHash:X8},\r\n");
				builder.Append("\t\t\t").AppendMetaDataParams(package, UhtNames.TypeId).Append("\r\n");
				builder.Append("\t\t};\r\n");
				// A shared package is the package of another module: that module's construction owns the package settings
				string constructFunction = package.IsSharedScriptPackage ? "ConstructSharedUPackage" : "ConstructUPackage";
				builder.Append($"\t\tUECodeGen_Private::{constructFunction}(Z_Registration_Info_UPackage_{package.StrippedName}.OuterSingleton, PackageParams);\r\n");
				builder.Append("\t}\r\n");
				builder.Append($"\treturn Z_Registration_Info_UPackage_{package.StrippedName}.OuterSingleton;\r\n");
				builder.Append("}\r\n");

				// Do not change the Z_CompiledInDeferPackage_UPackage_ without changing LC_SymbolPatterns
				builder.Append($"static FRegisterCompiledInInfo Z_CompiledInDeferPackage_UPackage_{package.StrippedName}({package.RegisteredSingletonName}")
					.Append($", TEXT(\"{package.SourceName}\")");
				if (package.IsSharedScriptPackage)
				{
					// Keeps the reload registration of each module that constructs the package apart
					builder.Append($", TEXT(\"{package.Module.ShortName}\")");
				}
				builder.Append($", Z_Registration_Info_UPackage_{package.StrippedName}, CONSTRUCT_RELOAD_VERSION_INFO(FPackageReloadVersionInfo, ")
					.Append($"0x{(uint)bodiesHash:X8}, 0x{(uint)declarationsHash:X8}").Append("));\r\n");
			});
			if (wrapPackage)
			{
				builder.Append("#endif\r\n");
			}
			return builder;
		}

		public void AppendPackageRegistration(UhtObjectLinker linker, UhtPackage package, UhtRegistrations registrations)
		{
			UhtPackageRegistrations? packageRegistrations = registrations.TryGet(package);
			if (packageRegistrations == null)
			{
				return;
			}

			UhtSession session = linker.Session;
			UhtTypeInfo typeInfo = linker.TypeInfo;

			UhtUsedDefineScopes<UhtScriptStruct> rigVMStructScopes = new(packageRegistrations.RigVMStructs);
			UhtUsedDefineScopes<UhtEnum> enumScopes = new(packageRegistrations.Enumerations);
			UhtUsedDefineScopes<UhtScriptStruct> scriptStructScopes = new(packageRegistrations.ScriptStructs);
			UhtUsedDefineScopes<UhtClass> classScopes = new(packageRegistrations.Classes);
			UhtUsedDefineScopes<UhtPartial> partialScopes = new(packageRegistrations.Partials);

			// Partials in different scopes and none without a scope: the array exists when the scope of one of them is active.
			// The shared array helpers would test that all the scopes are active.
			bool partialsInAnyScope = !partialScopes.IsEmpty && partialScopes.SoleScope == UhtDefineScope.Invalid && !partialScopes.HasNoneScope;

			string name = $"Z_CompiledInDeferFile_{linker.FileID}_{package.StrippedName}";

			IoHash combinedHash = new(UInt64.MaxValue, UInt64.MaxValue, UInt32.MaxValue);

			using UhtCodeBlockComment blockComment = new(builder, "Registration");
			using UhtStaticsEmitter statics = new(builder, $"{name}_Statics");
			builder.Append($"struct UHT_STATICS\r\n");
			builder.Append("{\r\n");

			builder.AppendConstInitBlock(session, () =>
			{
				// Registration for RigVM functions
				builder.AppendInstances(rigVMStructScopes,
					builder => builder.Append("\tstatic inline constinit FRigVMCompiledInStruct RigVMStructs[] = {\r\n"),
					(builder, scriptStruct, _) => builder.Append($"\t\t{{ .Struct = {linker.ConstInitSingletonRef(scriptStruct)}, ")
						 .Append($".Functions = MakeArrayView({scriptStruct.StaticsName}::RigVMFunctions), ")
						.Append(" },\r\n"),
					builder => builder.Append("\t};\r\n"));
			});

			builder.AppendParamsBlock(session, () =>
			{
				// Non-constinit version
				builder.AppendInstances(enumScopes,
					builder => builder.Append("\tstatic constexpr FEnumRegisterCompiledInInfo EnumInfo[] = {\r\n"),
					(builder, enumObj, _) =>
					{
						IoHash hash = typeInfo.Objects[enumObj.ObjectTypeIndex].Hash;
						builder
							.Append($"\t\t{{ {enumObj.RegisteredSingletonName}, ")
							.Append($"TEXT(\"{enumObj.EngineName}\"), ")
							.Append($"&ZRIE_{enumObj.SourceName}, ")
							.Append($"CONSTRUCT_RELOAD_VERSION_INFO(FEnumReloadVersionInfo, {(uint)hash}U) }},\r\n");
						combinedHash = IoHash.Combine(combinedHash, hash);
					},
					builder => builder.Append("\t};\r\n"));

				builder.AppendInstances(scriptStructScopes,
					builder => builder.Append("\tstatic constexpr FStructRegisterCompiledInInfo ScriptStructInfo[] = {\r\n"),
					(builder, scriptStruct, _) =>
					{
						IoHash hash = typeInfo.Objects[scriptStruct.ObjectTypeIndex].Hash;
						builder
							.Append($"\t\t{{ {scriptStruct.RegisteredSingletonName}, ")
							.Append($"{scriptStruct.StaticsName}::NewStructOps, ")
							.Append($"TEXT(\"{scriptStruct.EngineName}\"),")
							.Append($"&Z_Registration_Info_UScriptStruct_{scriptStruct.SourceName}, ")
							.Append($"CONSTRUCT_RELOAD_VERSION_INFO(FStructReloadVersionInfo, sizeof({scriptStruct.FullyQualifiedSourceName}), {(uint)hash}U) }},\r\n");
						combinedHash = IoHash.Combine(combinedHash, hash);
					},
					builder => builder.Append("\t};\r\n"));

				builder.AppendInstances(classScopes,
					builder => builder.Append("\tstatic constexpr FClassRegisterCompiledInInfo ClassInfo[] = {\r\n"),
					(builder, classObj, _) =>
					{
						IoHash hash = typeInfo.Objects[classObj.ObjectTypeIndex].Hash;
						builder
							.Append($"\t\t{{ {classObj.RegisteredSingletonName}, ")
							.Append($"TEXT(\"{(classObj.IsVerseField ? classObj.EngineName : classObj.SourceName)}\"), ")
							.Append($"&Z_Registration_Info_UClass_{classObj.SourceName}, ")
							.Append($"CONSTRUCT_RELOAD_VERSION_INFO(FClassReloadVersionInfo, sizeof({classObj.FullyQualifiedSourceName}), {(uint)hash}U) }},\r\n");
						combinedHash = IoHash.Combine(combinedHash, hash);
					},
					builder => builder.Append("\t};\r\n"));

				if (partialsInAnyScope)
				{
					builder.AppendIfAnyScope(partialScopes);
				}
				builder.AppendInstances(partialScopes,
					builder => builder.Append("\tstatic constexpr FPartialRegisterCompiledInInfo PartialInfo[] = {\r\n"),
					(builder, partial, _) =>
					{
						IoHash hash = typeInfo.Objects[partial.ObjectTypeIndex].Hash;
						builder.Append("\t\t{ ")
							.Append($"[](ETypeConstructPhase) -> UE::CoreUObject::Private::FPartialClass* {{ return &{partial.RegisteredSingletonName}_PartialParams; }},")
							.Append($"TEXT(\"{partial.EngineName}\"), ")
							.Append($"&Z_Registration_Info_Partial_{partial.SourceName}, ")
							.Append($"CONSTRUCT_RELOAD_VERSION_INFO(FPartialReloadVersionInfo, sizeof({partial.FullyQualifiedSourceName}), {(uint)hash}U)")
							.Append(" },\r\n");
						combinedHash = IoHash.Combine(combinedHash, hash);
					},
					builder => builder.Append("\t};\r\n"));
				if (partialsInAnyScope)
				{
					builder.Append("#endif\r\n");
				}
			});

			builder.Append($"}}; // UHT_STATICS \r\n");

			builder.AppendConstInitBlock(session, () =>
			{
				if (!rigVMStructScopes.IsEmpty)
				{
					builder.Append($"static FRegisterRigVMStructs RigVM_{name}{{\r\n")
						.AppendArrayView(rigVMStructScopes, UhtNames.StaticsRigVMStructsId, 1, "\r\n")
						.Append("};\r\n");
				}
			});

			// Registering types in a shared package records the sharing module, so it must not happen where none of
			// those types is compiled
			List<UhtType>? sharedTypes = package.IsSharedScriptPackage ? [.. packageRegistrations.Classes, .. packageRegistrations.ScriptStructs, .. packageRegistrations.Enumerations] : null;
			bool wrapRegistration = sharedTypes != null && AreAllScoped(sharedTypes);

			builder.AppendParamsBlock(session, () =>
			{
				if (wrapRegistration)
				{
					builder.AppendIfAnyScope(new UhtUsedDefineScopes<UhtType>(sharedTypes!));
				}
				builder.Append($"static FRegisterCompiledInInfo {name}_{combinedHash}{{\r\n\tTEXT(\"{package.EngineName}\"),\r\n");
				if (package.IsSharedScriptPackage)
				{
					// The package name doesn't give the module of these types
					builder.Append($"\tTEXT(\"{package.Module.ShortName}\"),\r\n");
				}
				builder
					.AppendArrayPtrAndCountLine(classScopes, UhtNames.StaticsClassInfoId, 1, ",\r\n")
					.AppendArrayPtrAndCountLine(scriptStructScopes, UhtNames.StaticsScriptStructInfoId, 1, ",\r\n")
					.AppendArrayPtrAndCountLine(enumScopes, UhtNames.StaticsEnumInfoId, 1, ",\r\n");
				if (partialsInAnyScope)
				{
					builder.AppendIfAnyScope(partialScopes)
						.Append($"\t{UhtNames.StaticsPartialInfoId}, UE_ARRAY_COUNT({UhtNames.StaticsPartialInfoId}),\r\n")
						.Append("#else\r\n")
						.Append("\tnullptr, 0,\r\n")
						.Append("#endif\r\n");
				}
				else
				{
					builder.AppendArrayPtrAndCountLine(partialScopes, UhtNames.StaticsPartialInfoId, 1, ",\r\n");
				}
				builder.Append("};\r\n");
				if (wrapRegistration)
				{
					builder.Append("#endif\r\n");
				}
			});
		}

		public StringBuilder AppendModuleRegistration(UhtObjectLinker linker, List<UhtObject> linkableObjectsOrdered, List<UhtPartial> partials)
		{
			UhtSession session = linker.Session;
			UhtModule module = linker.Module;

			// In constinit format, emit one registration struct per module, not per-package
			builder.AppendConstInitBlock(session, () =>
			{
				builder.AppendLine($"static UPackage* const Z_Packages_{module.ShortName}[] = {{");
				// Almost no module adds types to another module's package, so the list exists only when one does
				List<UhtPackage>? sharedPackages = null;
				foreach (UhtPackage package in module.Packages)
				{
					if (package.IsSharedScriptPackage)
					{
						(sharedPackages ??= []).Add(package);
						continue;
					}
					builder.AppendLine($"\t{linker.ConstInitSingletonRef(package)}, ");
				}
				builder.AppendLine($"}};");

				// The packages of other modules that this module adds types to are this module's own objects with the
				// same name: registration keeps one package per name and moves the types of the others into it. Each
				// exists only where one of its types is compiled, as AppendPackage emits it.
				string sharedPackagesInit = String.Empty;
				if (sharedPackages != null)
				{
					List<UhtType> allSharedTypes = [.. sharedPackages.SelectMany(RegisteredTypes)];
					bool wrapSharedArray = AreAllScoped(allSharedTypes);
					string sharedPackagesIf = wrapSharedArray ? new StringBuilder().AppendIfAnyScope(new UhtUsedDefineScopes<UhtType>(allSharedTypes)).ToString() : String.Empty;
					builder.Append(sharedPackagesIf);
					builder.AppendLine($"static UPackage* const Z_SharedPackages_{module.ShortName}[] = {{");
					foreach (UhtPackage package in sharedPackages)
					{
						List<UhtType> packageTypes = [.. RegisteredTypes(package)];
						// The #if around the array already covers a sole package
						bool scopePackage = sharedPackages.Count > 1 && AreAllScoped(packageTypes);
						if (scopePackage)
						{
							builder.AppendIfAnyScope(new UhtUsedDefineScopes<UhtType>(packageTypes));
						}
						builder.AppendLine($"\t{linker.ConstInitSingletonRef(package)}, ");
						if (scopePackage)
						{
							builder.Append("#endif\r\n");
						}
					}
					builder.AppendLine($"}};");
					if (wrapSharedArray)
					{
						builder.Append("#endif\r\n");
					}
					sharedPackagesInit = $".SharedPackages = MakeConstArrayView(Z_SharedPackages_{module.ShortName}), .SharingModuleName = TEXT(\"{module.ShortName}\"),";
					if (wrapSharedArray)
					{
						sharedPackagesInit = $"\r\n{sharedPackagesIf}\t{sharedPackagesInit}\r\n#endif";
					}
				}

				// UhtSession orders types according to UhtObject.LinkOrder to guarantee this ordering
				(int classesStart, int classesEnd) = GetTypeRange<UhtClass>(linkableObjectsOrdered.AsReadOnly(), 0);
				(int structsStart, int structsEnd) = GetTypeRange<UhtScriptStruct>(linkableObjectsOrdered.AsReadOnly(), classesEnd);
				(int enumsStart, int enumsEnd) = GetTypeRange<UhtEnum>(linkableObjectsOrdered.AsReadOnly(), structsEnd);
				int othersStart = enumsEnd;
				// A module whose only types are partials has no linkable objects array, so its views stay empty
				string linkableObjects = linkableObjectsOrdered.Count != 0 ? $"MakeConstArrayView({module.LinkableObjects})" : "TConstArrayView<UObject* const>()";
				builder.AppendLine($$"""
							static FRegisterCompiledInObjects Z_Register_Module{{module.ShortName}}{ {
							#if !IS_MONOLITHIC
								.LinkedModules = {{module.LinkedModules}},
								.LinkableObjects = {{linkableObjects}},
							#endif // !IS_MONOLITHIC
								.Packages = MakeConstArrayView(Z_Packages_{{module.ShortName}}),
								{{sharedPackagesInit}}
								.Classes = {{linkableObjects}}.Mid({{classesStart}}, {{classesEnd - classesStart}}),
								.Structs = {{linkableObjects}}.Mid({{structsStart}}, {{structsEnd - structsStart}}),
								.Enums = {{linkableObjects}}.Mid({{enumsStart}}, {{enumsEnd - enumsStart}}),
								.Others = {{linkableObjects}}.RightChop({{othersStart}}),
							""");
				if (partials.Count > 0)
				{
					builder.Append($"\t.Partials = MakeConstArrayView(Z_Partials_{module.ShortName}),\r\n");
				}
				builder.AppendLine("} };");
			});
			return builder;
		}
	}

	/// <summary>
	/// True if there are types and each is inside a define scope, so code that exists only for them goes inside an #if
	/// that is true when one of those scopes is active
	/// </summary>
	private static bool AreAllScoped(IReadOnlyCollection<UhtType> types)
	{
		return types.Count != 0 && types.All(x => x.DefineScope != UhtDefineScope.None);
	}

	/// <summary>
	/// The package's types that register with it: its classes, structs and enums, not the native C++ side of interfaces
	/// </summary>
	private static IEnumerable<UhtType> RegisteredTypes(UhtPackage package)
	{
		return package.Children.Where(x => x is UhtEnum or UhtScriptStruct or UhtClass { ClassType: not UhtClassType.NativeInterface });
	}

	private static (int Start, int End) GetTypeRange<T>(ReadOnlyCollection<UhtObject> objects, int start) where T : UhtObject
	{
		if (objects.Count > start && objects[start] is T)
		{
			for (int i = start + 1; i < objects.Count; ++i)
			{
				if (objects[i] is not T)
				{
					return (start, i);
				}
			}
			return (start, objects.Count);
		}
		return (start, start);
	}
}