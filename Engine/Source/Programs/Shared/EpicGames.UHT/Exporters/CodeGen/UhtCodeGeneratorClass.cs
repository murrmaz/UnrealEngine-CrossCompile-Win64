// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using System.Collections.Generic;
using System.Linq;
using System.Text;
using EpicGames.Core;
using EpicGames.UHT.Tables;
using EpicGames.UHT.Types;
using EpicGames.UHT.Utils;

namespace EpicGames.UHT.Exporters.CodeGen;

static class UhtCodeGeneratorClass
{
	extension(StringBuilder builder)
	{
		#region Class Declarations
		public StringBuilder AppendClassDecl(UhtPreprocessorDefineFactory defineFactory, UhtClass classObj)
		{
			UhtModule module = classObj.Module;
			UhtSession session = module.Session;

			string api = classObj.ClassFlags.HasAnyFlags(EClassFlags.MinimalAPI) ? module.Api : "NO_API ";
			bool usesLegacy = classObj.ClassExportFlags.HasAnyFlags(UhtClassExportFlags.UsesGeneratedBodyLegacy);

			builder.AppendConstInitBlock(session, () =>
			{
				// Predeclare class object outside class body macro
				builder.Append($"\t{classObj.ConstInitExternalDecl}\r\n");
			});

			// With interfaces, there are cases where we use the native interface class export flags to check for legacy macro
			bool alternateUsesLegacy = classObj.SelfOrNativeInterface.ClassExportFlags.HasAnyFlags(UhtClassExportFlags.UsesGeneratedBodyLegacy);

			// Collect the callback function and sort by name to make the order stable
			List<UhtFunction> callbackFunctions = [.. classObj.Functions.Where(x => x.FunctionFlags.HasAnyFlags(EFunctionFlags.Event) && x.SuperFunction == null)];
			callbackFunctions.Sort((x, y) => StringComparerUE.OrdinalIgnoreCase.Compare(x.EngineName, y.EngineName));

			// Write the spare declarations
			builder.AppendSparseDecls(defineFactory, classObj);

			// Output the RPC methods
			builder.AppendRpcFunctionDecls(defineFactory, classObj, alternateUsesLegacy);

			// Output the verse native callback functions
			builder.AppendVerseNativeCallableFunctionDecls(defineFactory, classObj);

			// Output property accessors
			builder.AppendPropertyAccessorDecls(defineFactory, classObj);

			// Generate the RPC wrappers for the callbacks
			builder.AppendCallbackRpcWrapperDecls(defineFactory, classObj, callbackFunctions);

			// Output the cloned properties
			builder.AppendClonedPropertyDecls(defineFactory, classObj);

			// Only write out adapters if the user has provided one or the other of the Serialize overloads
			if (classObj.SerializerArchiveType != UhtSerializerArchiveType.None && classObj.SerializerArchiveType != UhtSerializerArchiveType.All)
			{
				builder.AppendSerializerDecls(defineFactory, classObj, api, UhtSerializerArchiveType.Archive, "DECLARE_FARCHIVE_SERIALIZER");
				builder.AppendSerializerDecls(defineFactory, classObj, api, UhtSerializerArchiveType.StructuredArchiveRecord, "DECLARE_FSTRUCTUREDARCHIVE_SERIALIZER");
			}

			if (!classObj.ClassExportFlags.HasAnyFlags(UhtClassExportFlags.NoExport))
			{
				builder.Append($"struct {classObj.StaticsName};\r\n");
			}

			// For functions with custom thunks, make the functions _Statics struct will need to be a friend of the class
			// We need to forward declare it outside of the class body to properly handle classes in namespaces
			foreach (UhtType child in classObj.Children)
			{
				if (child is UhtFunction function && function.FunctionExportFlags.HasAllFlags(UhtFunctionExportFlags.CustomThunk))
				{
					builder.Append($"\tstruct {function.StaticsName}; \\\r\n");
				}
			}

			// Partials of the class are friends of it, forward declare them outside of the class body for the same reason
			foreach (UhtPartial partial in classObj.GetModulePartials())
			{
				builder.AppendForwardDeclarationWithNamespace(partial);
			}

			// Declaration of global function fetching UClass of type
			builder.Append($"{classObj.Module.Api}UClass* {classObj.RegisteredSingletonName}(ETypeConstructPhase);\r\n\r\n");

			if (classObj.ClassFlags.HasAnyFlags(EClassFlags.Interface))
			{

				// NOTE: This must appear prior to the constructors
				using (UhtPreprocessorDefine macro = defineFactory.Make(builder, classObj, UhtSuffix.GeneratedUInterfaceBody))
				{
					builder.AppendCommonGeneratedBodyDecl(defineFactory, classObj);
				}

				if (usesLegacy)
				{
					builder.AppendStandardConstructorDecls(defineFactory, classObj, api);
				}
				else
				{
					builder.AppendEnhancedConstructorDecls(defineFactory, classObj, api);
				}

				if (usesLegacy)
				{
					using UhtPreprocessorDefine macro = defineFactory.Make(builder, classObj, UhtSuffix.GeneratedBodyLegacy);
					builder.Append($"\t{UhtCodeGenerator.DisableDeprecationWarnings} \\\r\n");
					defineFactory.AppendDefines(builder, classObj, UhtSuffixOutput.Constructor);
					builder.Append($"\t{UhtCodeGenerator.EnableDeprecationWarnings} \\\r\n");
				}
				else
				{
					using UhtPreprocessorDefine macro = defineFactory.Make(builder, classObj, UhtSuffix.GeneratedBody);
					builder.Append($"\t{UhtCodeGenerator.DisableDeprecationWarnings} \\\r\n");
					defineFactory.AppendDefines(builder, classObj, UhtSuffixOutput.Constructor);
					builder.Append($"{classObj.GeneratedBodyAccessSpecifierText} \\\r\n");
					builder.Append($"\t{UhtCodeGenerator.EnableDeprecationWarnings} \\\r\n");
				}

				if (alternateUsesLegacy)
				{
					using UhtPreprocessorDefine macro = defineFactory.Make(builder, classObj, UhtSuffix.InClassIInterface);
					builder.AppendInClassIInterfaceDecl(classObj, callbackFunctions, api);
				}
				else
				{
					using UhtPreprocessorDefine macro = defineFactory.Make(builder, classObj, UhtSuffix.InClassIInterfaceNoPureDecls);
					builder.AppendInClassIInterfaceDecl(classObj, callbackFunctions, api);
				}

				builder.AppendPrologDecl(defineFactory, classObj);
				builder.AppendGeneratedBodyMacroBlockDecl(defineFactory, classObj, classObj.NativeInterfaceClass, alternateUsesLegacy);
			}
			else
			{
				if (usesLegacy)
				{
					using (UhtPreprocessorDefine macro = defineFactory.Make(builder, classObj, UhtSuffix.InClass))
					{
						builder.AppendClassGeneratedBodyDecl(defineFactory, classObj, api);
					}
					builder.AppendStandardConstructorDecls(defineFactory, classObj, api);
				}
				else
				{
					using (UhtPreprocessorDefine macro = defineFactory.Make(builder, classObj, UhtSuffix.InClassNoPureDecls))
					{
						builder.AppendClassGeneratedBodyDecl(defineFactory, classObj, api);
					}
					builder.AppendEnhancedConstructorDecls(defineFactory, classObj, api);
				}

				builder.AppendFieldNotifyDecl(defineFactory, classObj);
				builder.AppendAutoGettersSetterDecls(defineFactory, classObj, api);
				builder.AppendPrologDecl(defineFactory, classObj);
				builder.AppendGeneratedBodyMacroBlockDecl(defineFactory, classObj, classObj, usesLegacy);
			}

			// For interfaces, the VINTERFACES macro generates nothing
			if (classObj.VerseInterfacesLine != 0)
			{
				using UhtPreprocessorDefine macro = defineFactory.Make(builder, classObj.VerseInterfacesLine, UhtSuffix.VInterfaces);
				if (!classObj.ClassFlags.HasAnyFlags(EClassFlags.Interface))
				{
					foreach (UhtClass verseInterface in classObj.UniqueVerseInterfaces)
					{
						builder.Append($", public {verseInterface.FullyQualifiedSourceName} \\\r\n");
					}
				}
			}

			// For back compat we still need to forward declare the class here
			builder.AppendForwardDeclarationWithNamespace(classObj);

			// Verse declarations
			if (classObj.IsVerseField)
			{
				if (!classObj.FieldExportFlags.HasAnyFlags(UhtFieldExportFlags.NoVerseAlias) && classObj.Namespace.FullSourceName != "verse::")
				{
					if (classObj.ClassType == UhtClassType.Class)
					{
						builder.Append($"namespace verse {{ using {classObj.VerseName} = {classObj.SourceName}; }}\r\n");
					}
				}
			}

			// If this is a autogenerated class, then build the definition
			if (classObj.IsAutoGenerated)
			{
				if (classObj.ClassType != UhtClassType.VModule)
				{
					throw new UhtIceException("Only autogenerating Verse modules is supported");
				}
				classObj.Namespace.AppendMultipleLines(builder, builder =>
				{
					builder.Append($"{UhtPreprocessorDefineFactory.MakeMacroName(defineFactory.FileID, classObj.PrologLineNumber, UhtSuffix.Prolog)}\r\n");
					builder.Append($"class {classObj.SourceName}");
					if (classObj.Super != null)
					{
						builder.Append($" : public {classObj.Super.FullyQualifiedSourceName}");
					}
					builder.Append("\r\n");
					builder.Append($"{{\r\n");
					builder.Append($"\t{UhtPreprocessorDefineFactory.MakeMacroName(defineFactory.FileID, classObj.GeneratedBodyLineNumber, UhtSuffix.GeneratedBody)}\r\n");
					builder.Append($"}};\r\n");
				});
			}

			session.Tables!.CodeGeneratorInjectorTable.Inject(builder, classObj, UhtCodeGeneratorInjectionLocation.Header);
			builder.Append("\r\n");
			return builder;
		}

		private StringBuilder AppendPrologDecl(UhtPreprocessorDefineFactory defineFactory, UhtClass classObj)
		{
			using UhtPreprocessorDefine macro = defineFactory.Make(builder, classObj.PrologLineNumber, UhtSuffix.Prolog);
			return builder;
		}

		private StringBuilder AppendFieldNotifyDecl(UhtPreprocessorDefineFactory defineFactory, UhtClass classObj)
		{
			if (!classObj.NeedFieldNotifyCodeGen)
			{
				return builder;
			}

			UhtModule module = classObj.Module;
			UhtUsedDefineScopes<UhtType> notifyTypes = classObj.GetFieldNotifyTypes();
			return builder.AppendSingleMacro(notifyTypes, defineFactory, classObj, UhtSuffix.FieldNotify,
				(builder, filteredTypes) =>
				{
					builder.Append($"\tUE_FIELD_NOTIFICATION_DECLARE_CLASS_DESCRIPTOR_BEGIN({module.Api}) \\\r\n");

					// UE_FIELD_NOTIFICATION_DECLARE_FIELD
					foreach (UhtType notifyType in filteredTypes)
					{
						builder.Append($"\tUE_FIELD_NOTIFICATION_DECLARE_FIELD({notifyType.NotifyTypeName},{module.Api}) \\\r\n");
					}

					// UE_FIELD_NOTIFICATION_DECLARE_ENUM_FIELD
					UhtFirstCheck firstCheck = new();
					foreach (UhtType notifyType in filteredTypes)
					{
						builder.Append($"\tUE_FIELD_NOTIFICATION_DECLARE_ENUM_FIELD{(firstCheck.CheckFirst() ? "_BEGIN" : null)}({notifyType.NotifyTypeName}) \\\r\n");
					}
					builder.Append("\tUE_FIELD_NOTIFICATION_DECLARE_ENUM_FIELD_END() \\\r\n");
					builder.Append("\tUE_FIELD_NOTIFICATION_DECLARE_CLASS_DESCRIPTOR_END(); \\\r\n");
				});
		}

		private StringBuilder AppendAutoGettersSetterDecls(UhtPreprocessorDefineFactory defineFactory, UhtClass classObj, string api)
		{
			// Collect the auto getter setter properties
			UhtUsedDefineScopes<UhtProperty> autoGetterSetterProperties = classObj.GetAutoGetterSetterProperties();

			if (autoGetterSetterProperties.IsEmpty)
			{
				return builder;
			}

			return builder.AppendMultiScopedMacros(autoGetterSetterProperties, defineFactory, classObj, UhtSuffix.AutoGettersSetters,
				(builder, properties) =>
				{
					foreach (UhtProperty property in properties)
					{
						if (property.PropertyExportFlags.HasAnyFlags(UhtPropertyExportFlags.GetterSpecifiedAuto))
						{
							string getterCallText = property.Getter ?? "Get" + property.SourceName;
							builder.Append($"\t{api}{property.TypeText.GetterRetValFullDecl}{getterCallText}() const; \\\r\n");
						}
						if (property.PropertyExportFlags.HasAnyFlags(UhtPropertyExportFlags.SetterSpecifiedAuto))
						{
							string setterCallText = property.Setter ?? "Set" + property.SourceName;
							builder.Append($"\t{api}void {setterCallText}({property.TypeText.SetterParameterArgTypeFullDecl}InValue); \\\r\n");
						}
					}
				});
		}

		private static IEnumerable<UhtProperty> EnumerateSparseDataStructPropertyDecls(IEnumerable<UhtScriptStruct> sparseScriptStructs)
		{
			foreach (UhtScriptStruct sparseScriptStruct in sparseScriptStructs)
			{
				foreach (UhtProperty property in sparseScriptStruct.Properties)
				{
					if (!property.MetaData.ContainsKey(UhtNames.NoGetter))
					{
						yield return property;
					}
				}
			}
		}

		private StringBuilder AppendSparseDecls(UhtPreprocessorDefineFactory defineFactory, UhtClass classObj)
		{
			// Collect sparse data information
			IEnumerable<UhtScriptStruct> sparseScriptStructs = classObj.GetSparseDataStructsToExport();
			UhtUsedDefineScopes<UhtProperty> sparseProperties = new(EnumerateSparseDataStructPropertyDecls(sparseScriptStructs));

			if (!sparseScriptStructs.Any())
			{
				return builder;
			}

			builder.AppendSparseStructDecls(defineFactory, classObj, sparseScriptStructs);

			builder.AppendMultiScopedMacros(sparseProperties, defineFactory, classObj, UhtSuffix.SparseDataPropertyAccessors,
				(builder, properties) =>
				{
					foreach (UhtProperty property in properties)
					{
						string propertyName = property.SourceName;
						ReadOnlySpan<char> cleanPropertyName = propertyName.AsSpan();
						if (property is UhtBoolProperty && propertyName.StartsWith('b'))
						{
							cleanPropertyName = cleanPropertyName[1..];
						}

						if (property.MetaData.ContainsKey(UhtNames.GetByRef))
						{
							builder.Append($"const {property.TypeText.Sparse}& Get{cleanPropertyName}() const");
						}
						else
						{
							builder.Append($"{property.TypeText.Sparse} Get{cleanPropertyName}() const");
						}
						builder.Append($" {{ return Get{property.Outer?.EngineName}(EGetSparseClassDataMethod::ArchetypeIfNull)->{propertyName}; }} \\\r\n");
					}
				});
			return builder;
		}

		private StringBuilder AppendSparseStructDecls(UhtPreprocessorDefineFactory defineFactory, UhtClass classObj, IEnumerable<UhtScriptStruct> sparseScriptStructs)
		{
			using (UhtPreprocessorDefine macro = defineFactory.Make(builder, classObj, UhtSuffix.SparseData))
			{
				string api = classObj.ClassFlags.HasAnyFlags(EClassFlags.MinimalAPI) ? classObj.Module.Api : "";

				foreach (UhtScriptStruct sparseScriptStruct in sparseScriptStructs)
				{
					string sparseDataType = sparseScriptStruct.EngineName;

					builder.Append($"UE_DEPRECATED(5.6, \"Use (preferably) Get{sparseDataType}(EGetSparseClassDataMethod::ArchetypeIfNull), or GetMutable{sparseDataType}() instead if you need to mutate the sparse class data (best avoided at runtime)\")\\\r\n");
					builder.Append($"{api}F{sparseDataType}* Get{sparseDataType}() const; \\\r\n");

					builder.Append($"{api}F{sparseDataType}* GetMutable{sparseDataType}() const; \\\r\n");
					builder.Append($"{api}const F{sparseDataType}* Get{sparseDataType}(EGetSparseClassDataMethod GetMethod) const; \\\r\n");
					builder.Append($"{api}static UScriptStruct* StaticGet{sparseDataType}ScriptStruct(); \\\r\n");
				}
			}

			return builder;
		}

		private StringBuilder AppendRpcFunctionDecls(UhtPreprocessorDefineFactory defineFactory, UhtClass classObj, bool usesLegacy)
		{
			// Collect the rpc functions in reversed order
			List<UhtFunction> reversedRpcFunctions = [.. classObj.Functions.Where(x => x.IsRpcFunction)];
			reversedRpcFunctions.Reverse();
			UhtUsedDefineScopes<UhtFunction> functions = new(reversedRpcFunctions);

			builder.AppendMultiScopedMacros(functions, defineFactory, classObj, usesLegacy ? UhtSuffix.RpcWrappers : UhtSuffix.RpcWrappersNoPureDecls,
				(builder, functions) =>
				{
					if (usesLegacy)
					{
						builder.AppendAutogeneratedBlueprintFunctionDecls(classObj, functions);
						builder.AppendRpcWrapperDecls(functions);
					}
					else
					{
						if (classObj.GeneratedCodeVersion <= EGeneratedCodeVersion.V1)
						{
							builder.AppendAutogeneratedBlueprintFunctionOnlyNotDeclaredDecls(classObj, functions);
						}
						builder.AppendRpcWrapperDecls(functions);
					}
				});
			return builder;
		}

		private StringBuilder AppendVerseNativeCallableFunctionDecls(UhtPreprocessorDefineFactory defineFactory, UhtClass classObj)
		{
			// If this is a autogenerated module, then no function need to be declared
			if (classObj.IsAutoGenerated && classObj.ClassType == UhtClassType.VModule)
			{
				return builder;
			}

			// Collect the verse native callable functions
			UhtUsedDefineScopes<UhtFunction> functions = new(classObj.VerseNativeCallableFunctions);

			builder.AppendMultiScopedMacros(functions, defineFactory, classObj, UhtSuffix.VerseNativeCallableWrappers,
				(builder, functions) =>
				{
					foreach (UhtFunction function in functions)
					{
						builder.Append('\t').AppendVerseNativeCallableSignature(classObj, function, classObj.GetFunctionImplementationName(function, false), true).Append("; \\\r\n");
					}
				});
			return builder;
		}

		private StringBuilder AppendClonedPropertyDecls(UhtPreprocessorDefineFactory defineFactory, UhtClass classObj)
		{
			UhtProperty[] clonedProperties = [.. classObj.Properties.Where(x => x.IsAutoGenerated)];

			builder.AppendMultiScopedMacros(new UhtUsedDefineScopes<UhtProperty>(clonedProperties), defineFactory, classObj, UhtSuffix.Properties,
				(builder, properties) =>
				{
					UhtPropertyExportFlags previousFlags = UhtPropertyExportFlags.None;
					foreach (UhtProperty property in properties)
					{
						UhtPropertyExportFlags currentFlags = property.PropertyExportFlags & (UhtPropertyExportFlags.Public | UhtPropertyExportFlags.Protected | UhtPropertyExportFlags.Private);
						if (currentFlags != previousFlags)
						{
							previousFlags = currentFlags;
							if (currentFlags.HasAnyFlags(UhtPropertyExportFlags.Public))
							{
								builder.Append("public: \\\r\n");
							}
							else if (currentFlags.HasAnyFlags(UhtPropertyExportFlags.Protected))
							{
								builder.Append("protected: \\\r\n");
							}
							else if (currentFlags.HasAnyFlags(UhtPropertyExportFlags.Private))
							{
								builder.Append("private: \\\r\n");
							}
						}
						if (property.MacroType == UhtPropertyMacroType.None)
						{
							// The full declaration includes wrappers such as TVal, TPtr, and TNonNullPtr, which don't create properties
							builder.Append($"\t{property.TypeTokens.FullDeclarationTokens.CppText} {property.SourceName}");
							if (!String.IsNullOrEmpty(property.ArrayDimensions))
							{
								builder.Append($"[{property.ArrayDimensions}]");

							}
							else if (property.IsBitfield)
							{
								builder.Append(" : 1");
							}
							builder.Append($"{property.DefaultValueTokens.CppText}; \\\r\n");
						}
						else
						{
							builder.Append($"\t{property.MacroType.MacroName}(({property.TypeTokens.FullDeclarationTokens.CppText}), {property.SourceName}");
							if (property.MacroType.IsArray)
							{
								builder.Append($", {property.ArrayDimensions}");
							}
							else if (property.MacroType.IsBitfield)
							{
								builder.Append($", 1");
							}
							else if (property.MacroType.HasInitializer)
							{
								builder.Append($", {property.DefaultValueTokens.CppText}");
							}
							builder.Append($"); \\\r\n");
						}
					}

					// We must leave with a public
					builder.Append("public: \\\r\n");
				});
			return builder;
		}

		private StringBuilder AppendPropertyAccessorDecls(UhtPreprocessorDefineFactory defineFactory, UhtClass classObj)
		{
			bool hasGettersOrSetters = classObj.Properties.Any(x => x.PropertyExportFlags.HasAnyFlags(UhtPropertyExportFlags.GetterFound | UhtPropertyExportFlags.SetterFound));
			if (hasGettersOrSetters)
			{
				using UhtPreprocessorDefine macro = defineFactory.Make(builder, classObj, UhtSuffix.Accessors);
				builder.AppendPropertyAccessorDecls(0, classObj.Properties);
			}
			return builder;
		}

		private StringBuilder AppendAutogeneratedBlueprintFunctionDecls(UhtClass classObj, IEnumerable<UhtFunction> functions)
		{
			foreach (UhtFunction function in functions)
			{
				builder.AppendAutoGeneratedBlueprintFunctionDeclaration(classObj, function);
			}
			return builder;
		}

		private StringBuilder AppendAutogeneratedBlueprintFunctionOnlyNotDeclaredDecls(UhtClass classObj, IEnumerable<UhtFunction> functions)
		{
			foreach (UhtFunction function in functions)
			{
				builder.AppendAutoGeneratedBlueprintFunctionDeclarationOnlyNotDeclared(classObj, function);
			}
			return builder;
		}

		private StringBuilder AppendRpcWrapperDecls(IEnumerable<UhtFunction> functions)
		{
			foreach (UhtFunction function in functions)
			{
				if (function.ShouldExportFunction)
				{
					builder.Append($"\tDECLARE_FUNCTION({function.UnMarshalAndCallName}); \\\r\n");
				}
				if (function.FunctionExportFlags.HasAnyFlags(UhtFunctionExportFlags.VerseCallable))
				{
					if (function.FunctionExportFlags.HasAnyFlags(UhtFunctionExportFlags.VerseNoRollback))
					{
						builder.Append($"\tV_DECLARE_EXEC_NOROLLBACK({function.SourceName}); \\\r\n");
					}
					else if (function.FunctionExportFlags.HasAnyFlags(UhtFunctionExportFlags.VerseSuspends))
					{
						builder.Append($"\tV_DECLARE_EXEC_SUSPENDS({function.SourceName}); \\\r\n");
					}
					else
					{
						builder.Append($"\tV_DECLARE_EXEC({function.SourceName}); \\\r\n");
					}
					builder.Append($"\tV_DECLARE_IMPL_NO_PRED({function.SourceName}); \\\r\n");
				}
			}
			return builder;
		}

		private StringBuilder AppendCallbackRpcWrapperDecls(UhtPreprocessorDefineFactory defineFactory, UhtClass classObj, List<UhtFunction> callbackFunctions)
		{
			if (callbackFunctions.Count > 0)
			{
				using UhtPreprocessorDefine macro = defineFactory.Make(builder, classObj, UhtSuffix.CallbackWrappers);
				foreach (UhtFunction function in callbackFunctions)
				{
					if (!function.FunctionFlags.HasAnyFlags(EFunctionFlags.NetResponse) &&
						function.EngineName != function.MarshalAndCallName)
					{
						builder.AppendNativeFunctionHeader(function, UhtPropertyTextType.EventFunctionArgOrRetVal, true, null, null, UhtFunctionExportFlags.None, 1, " \\\r\n");
						builder.Append(" \\\r\n");
					}
				}
			}
			return builder;
		}

		private StringBuilder AppendSerializerDecls(UhtPreprocessorDefineFactory defineFactory, UhtClass classObj, string api, UhtSerializerArchiveType type, string declare)
		{
			if (!classObj.SerializerArchiveType.HasAnyFlags(type))
			{
				builder.AppendScopedMacro(classObj.SerializerDefineScope, defineFactory, classObj, UhtSuffix.ArchiveSerializer, false,
					builder => builder.Append($"\t{declare}({classObj.SourceName}, ").Append(api[0..^1]).Append(") \\\r\n"));
			}
			return builder;
		}

		/// <summary>
		/// Generates standard constructor declarations
		/// </summary>
		/// <param name="defineFactory">Collection of macros used to build the GENERATE_BODY macro</param>
		/// <param name="classObj">Class being exported</param>
		/// <param name="api">API text to be used</param>
		/// <returns>Output builder</returns>
		private StringBuilder AppendStandardConstructorDecls(UhtPreprocessorDefineFactory defineFactory, UhtClass classObj, string api)
		{
			using (UhtPreprocessorDefine macro = defineFactory.Make(builder, classObj, UhtSuffix.StandardConstructors))
			{
				if (!classObj.ClassExportFlags.HasAnyFlags(UhtClassExportFlags.HasCustomConstructor))
				{
					builder.Append("\t/** Standard constructor, called after all reflected properties have been initialized */ \\\r\n");
					builder.Append($"\t{api}{classObj.SourceName}(const FObjectInitializer& ObjectInitializer");
					if (!classObj.ClassExportFlags.HasAnyFlags(UhtClassExportFlags.HasDefaultConstructor))
					{
						builder.Append(" = FObjectInitializer::Get()");
					}
					builder.Append("); \\\r\n");
				}
				if (classObj.ClassFlags.HasAnyFlags(EClassFlags.Abstract))
				{
					builder.Append($"\tDEFINE_ABSTRACT_DEFAULT_OBJECT_INITIALIZER_CONSTRUCTOR_CALL({classObj.SourceName}) \\\r\n");
				}
				else
				{
					builder.Append($"\tDEFINE_DEFAULT_OBJECT_INITIALIZER_CONSTRUCTOR_CALL({classObj.SourceName}) \\\r\n");
				}

				builder.AppendVTableHelperCtorAndCallerDecls(classObj, api);
				builder.AppendCopyConstructorDecl(classObj);
				builder.AppendDestructorDecls(classObj, api);
			}
			return builder;
		}

		/// <summary>
		/// Generates enhanced constructor declaration.
		/// </summary>
		/// <param name="defineFactory">Collection of macros used to build the GENERATE_BODY macro</param>
		/// <param name="classObj">Class being exported</param>
		/// <param name="api">API text to be used</param>
		/// <returns>Output builder</returns>
		private StringBuilder AppendEnhancedConstructorDecls(UhtPreprocessorDefineFactory defineFactory, UhtClass classObj, string api)
		{
			using (UhtPreprocessorDefine macro = defineFactory.Make(builder, classObj, UhtSuffix.EnhancedConstructors))
			{
				AppendConstructorDecl(builder, classObj, api);
				AppendVTableHelperCtorAndCallerDecls(builder, classObj, api);
				AppendDefaultConstructorCallDecl(builder, classObj);
				AppendDestructorDecls(builder, classObj, api);
			}
			return builder;
		}

		/// <summary>
		/// Generates vtable helper caller and eventual constructor body.
		/// </summary>
		/// <param name="classObj">Class being exported</param>
		/// <param name="api">API text to be used</param>
		/// <returns>Output builder</returns>
		private StringBuilder AppendVTableHelperCtorAndCallerDecls(UhtClass classObj, string api)
		{
			if (!classObj.ClassExportFlags.HasAnyFlags(UhtClassExportFlags.HasCustomVTableHelperConstructor))
			{
				builder.Append("\tDECLARE_VTABLE_PTR_HELPER_CTOR(").Append(api[0..^1]).Append($", {classObj.SourceName}); \\\r\n");
			}
			builder.Append($"\tDEFINE_VTABLE_PTR_HELPER_CTOR_CALLER({classObj.SourceName}); \\\r\n");
			return builder;
		}

		/// <summary>
		/// Generates private copy-constructor declaration.
		/// </summary>
		/// <param name="classObj">Class being exported</param>
		/// <returns>Output builder</returns>
		private StringBuilder AppendCopyConstructorDecl(UhtClass classObj)
		{
			builder.Append("\t/** Deleted move- and copy-constructors, should never be used */ \\\r\n");
			builder.Append($"\t{classObj.SourceName}({classObj.SourceName}&&) = delete; \\\r\n");
			builder.Append($"\t{classObj.SourceName}(const {classObj.SourceName}&) = delete; \\\r\n");
			return builder;
		}

		/// <summary>
		/// Generates a destructor
		/// </summary>
		/// <param name="classObj">Class being exported</param>
		/// <param name="api">API text to be used</param>
		/// <returns>Output builder</returns>
		private StringBuilder AppendDestructorDecls(UhtClass classObj, string api)
		{
			if (!classObj.ClassExportFlags.HasAnyFlags(UhtClassExportFlags.HasDestructor))
			{
				builder.Append('\t');

				if (!classObj.ClassFlags.HasAnyFlags(EClassFlags.Interface))
				{
					builder.Append(api);
				}

				if (!classObj.ClassExportFlags.HasAnyFlags(UhtClassExportFlags.Final))
				{
					builder.Append("virtual ");
				}

				builder.Append($"~{classObj.SourceName}");

				if (classObj.ClassFlags.HasAnyFlags(EClassFlags.Interface))
				{
					builder.Append("() = default; \\\r\n");
				}
				else
				{
					builder.Append("(); \\\r\n");
				}
			}
			return builder;
		}

		/// <summary>
		/// Generates private copy-constructor declaration.
		/// </summary>
		/// <param name="classObj">Class being exported</param>
		/// <param name="api">API text to be used</param>
		/// <returns>Output builder</returns>
		private StringBuilder AppendConstructorDecl(UhtClass classObj, string api)
		{
			if (!classObj.ClassExportFlags.HasAnyFlags(UhtClassExportFlags.HasConstructor))
			{
				builder.Append("\t/** Standard constructor, called after all reflected properties have been initialized */ \\\r\n");
				switch (classObj.ConstructorType)
				{
					case UhtConstructorType.ObjectInitializer:
						builder.Append($"\t{api}{classObj.SourceName}(const FObjectInitializer& ObjectInitializer = FObjectInitializer::Get()); \\\r\n");
						break;

					case UhtConstructorType.Default:
						builder.Append($"\t{api}{classObj.SourceName}(); \\\r\n");
						break;
				}
			}
			AppendCopyConstructorDecl(builder, classObj);
			return builder;
		}

		/// <summary>
		/// Generates constructor call definition
		/// </summary>
		/// <param name="classObj">Class being exported</param>
		/// <returns>Output builder</returns>
		private StringBuilder AppendDefaultConstructorCallDecl(UhtClass classObj)
		{
			switch (classObj.ConstructorType)
			{
				case UhtConstructorType.ObjectInitializer:
					if (classObj.ClassFlags.HasAnyFlags(EClassFlags.Abstract))
					{
						builder.Append($"\tDEFINE_ABSTRACT_DEFAULT_OBJECT_INITIALIZER_CONSTRUCTOR_CALL({classObj.SourceName}) \\\r\n");
					}
					else
					{
						builder.Append($"\tDEFINE_DEFAULT_OBJECT_INITIALIZER_CONSTRUCTOR_CALL({classObj.SourceName}) \\\r\n");
					}
					break;

				case UhtConstructorType.Default:
					if (classObj.ClassFlags.HasAnyFlags(EClassFlags.Abstract))
					{
						builder.Append($"\tDEFINE_ABSTRACT_DEFAULT_CONSTRUCTOR_CALL({classObj.SourceName}) \\\r\n");
					}
					else
					{
						builder.Append($"\tDEFINE_DEFAULT_CONSTRUCTOR_CALL({classObj.SourceName}) \\\r\n");
					}
					break;

				case UhtConstructorType.ForbiddenDefault:
					builder.Append($"\tDEFINE_FORBIDDEN_DEFAULT_CONSTRUCTOR_CALL({classObj.SourceName}) \\\r\n");
					break;

				default:
					throw new UhtIceException("Unexpected constructor type");
			}
			return builder;
		}

		/// <summary>
		/// Generates generated body code for classes
		/// </summary>
		/// <param name="defineFactory">Collection of macros used to build the GENERATE_BODY macro</param>
		/// <param name="classObj">Class being exported</param>
		/// <param name="api">API text to be used</param>
		/// <returns>Output builder</returns>
		private StringBuilder AppendClassGeneratedBodyDecl(UhtPreprocessorDefineFactory defineFactory, UhtClass classObj, string api)
		{
			builder.AppendCommonGeneratedBodyDecl(defineFactory, classObj);

			// export the class's config name
			UhtClass? superClass = classObj.SuperClass;
			if (classObj.Config.Length > 0 && (superClass == null || classObj.Config != superClass.Config))
			{
				builder.Append($"\tstatic constexpr const TCHAR* StaticConfigName() {{return TEXT(\"{classObj.Config}\");}} \\\r\n \\\r\n");
			}

			// export implementation of _getUObject for classes that implement interfaces
			foreach (UhtStruct baseStruct in classObj.Bases)
			{
				if (baseStruct is UhtClass baseClass)
				{
					if (baseClass.ClassFlags.HasAnyFlags(EClassFlags.Interface))
					{
						builder.Append($"\t[[deprecated(\"Do not call _getUObject(), use Cast.\")]] virtual UObject* _getUObject() const override {{ return const_cast<{classObj.SourceName}*>(this); }} \\\r\n");
						break;
					}
				}
			}

			if (classObj.ClassExportFlags.HasAnyFlags(UhtClassExportFlags.SelfHasReplicatedProperties))
			{
				AppendReplicatedMacroDataDecls(builder, classObj, api);
			}

			return builder;
		}

		/// <summary>
		/// Generates standard generated body code for interfaces and non-interfaces
		/// </summary>
		/// <param name="defineFactory">Collection of macros used to build the GENERATE_BODY macro</param>
		/// <param name="classObj">Class being exported</param>
		/// <returns>Output builder</returns>
		private StringBuilder AppendCommonGeneratedBodyDecl(UhtPreprocessorDefineFactory defineFactory, UhtClass classObj)
		{
			UhtSession session = classObj.Session;

			builder.Append("private: \\\r\n");
			if (!classObj.ClassExportFlags.HasAnyFlags(UhtClassExportFlags.NoExport))
			{
				builder.Append($"\tfriend struct ::{classObj.RegisteredSingletonName}_Statics; \\\r\n");
			}

			// For functions with custom thunks, make the functions _Statics struct a friend so it can take the address
			// of the thunk even if it's private
			foreach (UhtType child in classObj.Children)
			{
				if (child is UhtFunction function && function.FunctionExportFlags.HasAllFlags(UhtFunctionExportFlags.CustomThunk))
				{
					builder.Append($"\tfriend struct ::{function.StaticsName}; \\\r\n");
				}
			}

			// Partials extend the class, so they get the same access to it as its own members
			foreach (UhtPartial partial in classObj.GetModulePartials())
			{
				builder.Append($"\tfriend struct ::{partial.Namespace.FullSourceName}{partial.SourceName}; \\\r\n");
			}

			builder.Append("\tfriend ").Append(classObj.Module.Api).Append("UClass* ::").Append(classObj.RegisteredSingletonName).Append("(ETypeConstructPhase); \\\r\n");

			builder.Append("public: \\\r\n");

			UhtClass? superClass = classObj.SuperClass;
			bool castedClass = classObj.ClassCastFlags.HasAnyFlags(EClassCastFlags.AllFlags) && superClass != null && classObj.ClassCastFlags != superClass.ClassCastFlags;

			builder
				.Append($"\tDECLARE_CLASS2({classObj}, ")
				.Append(superClass != null ? superClass.SourceName : classObj.SourceName) // UObject passes itself as super to the macro
				.Append($", COMPILED_IN_FLAGS({classObj.CompiledInClassFlags}), ");
			if (castedClass)
			{
				builder
					.Append("CASTCLASS_")
					.Append(classObj.ClassCastFlags.ToString());
			}
			else
			{
				builder.Append("CASTCLASS_None");
			}
			builder.Append($", TEXT(\"{classObj.Package.SourceName}\"), {classObj.RegisteredSingletonName}) \\\r\n");

			if (classObj != session.UObject)
			{
				builder.Append($"\tDECLARE_SERIALIZER({classObj.SourceName}) \\\r\n");
			}

			// Add any macros that should appear in this block
			defineFactory.AppendDefines(builder, classObj, UhtSuffixOutput.CommonGeneratedBody);

			if (superClass != null && classObj.ClassWithin != superClass.ClassWithin)
			{
				if (classObj.ClassWithin == session.UPackage)
				{
					builder.Append("\tDECLARE_WITHIN_UPACKAGE() \\\r\n");

				}
				else
				{
					builder.Append($"\tDECLARE_WITHIN({classObj.ClassWithin.SourceName}) \\\r\n");
				}
			}

			// Every class that can have partials gets its own GetPartial<>(), since the one it would inherit rejects the partials that extend this class.
			// The flag is inherited, so this includes derived classes that don't specify Partial themselves
			if (classObj.ClassFlags.HasAnyFlags(EClassFlags.Partial))
			{
				builder.Append("\tDECLARE_GET_PARTIAL() \\\r\n");
			}

			return builder;
		}

		private StringBuilder AppendInClassIInterfaceDecl(UhtClass classObj, List<UhtFunction> callbackFunctions, string api)
		{
			UhtSession session = classObj.Session;
			string interfaceSourceName = classObj.NativeInterfaceClass.SourceName;

			builder.Append("protected: \\\r\n");
			// The destructor is protected, so it can't be called through the interface and doesn't need to be virtual, which saves code size
			builder.Append("\tPRAGMA_DISABLE_MISSING_VIRTUAL_DESTRUCTOR_WARNINGS \\\r\n");
			builder.Append($"\t~{interfaceSourceName}() {{}} \\\r\n");
			builder.Append("\tPRAGMA_ENABLE_MISSING_VIRTUAL_DESTRUCTOR_WARNINGS \\\r\n");
			builder.Append("public: \\\r\n");
			builder.Append($"\ttypedef {classObj.SourceName} UClassType; \\\r\n");
			builder.Append($"\ttypedef {interfaceSourceName} ThisClass; \\\r\n");

			AppendInterfaceCallFunctionDecls(builder, callbackFunctions);

			// we'll need a way to get to the UObject portion of a native interface, so that we can safely pass native interfaces
			// to script VM functions
			if (classObj.IsVerseField || (classObj.SuperClass != null && classObj.SuperClass == session.UInterface))
			{
				// Note: This used to be declared as a pure virtual function, but it was changed here in order to allow the Blueprint nativization process
				// to detect C++ interface classes that explicitly declare pure virtual functions via type traits. This code will no longer trigger that check.
				builder.Append("\t[[deprecated(\"Do not call _getUObject(), use Cast.\")]] virtual UObject* _getUObject() const { return nullptr; } \\\r\n");
			}

			if (classObj.ClassExportFlags.HasAnyFlags(UhtClassExportFlags.SelfHasReplicatedProperties))
			{
				AppendReplicatedMacroDataDecls(builder, classObj, api);
			}

			return builder;
		}

		private StringBuilder AppendReplicatedMacroDataDecls(UhtClass classObj, string api)
		{
			if (!classObj.ClassExportFlags.HasAnyFlags(UhtClassExportFlags.HasGetLifetimeReplicatedProps))
			{
				// Default version autogenerates declarations. UObject's version registers the replicated properties of partials.
				if (classObj.GeneratedCodeVersion == EGeneratedCodeVersion.V1 && classObj.HasOwnReplicatedProperties)
				{
					builder.Append($"\t{api}void GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const override; \\\r\n");
				}
			}

			builder.AppendNetDataDecl(classObj, api);

			// If this class has replicated properties and it owns the first one, that means
			// it's the base most replicated class. In that case, go ahead and add our interface macro.
			if (classObj.ClassExportFlags.HasExactFlags(UhtClassExportFlags.HasReplciatedProperties, UhtClassExportFlags.SelfHasReplicatedProperties))
			{
				// Make sure the client hasn't implemented it themselves
				bool alreadyDefinedPushModel = false;
				UhtClass? checkForReplicatedBaseClass = classObj;
				while (!alreadyDefinedPushModel && checkForReplicatedBaseClass != null)
				{
					alreadyDefinedPushModel = checkForReplicatedBaseClass.TryGetDeclaration("REPLICATED_BASE_CLASS", out _);
					checkForReplicatedBaseClass = checkForReplicatedBaseClass.SuperClass;
				}

				if (!alreadyDefinedPushModel)
				{
					builder.Append("private: \\\r\n");
					builder.Append($"\tREPLICATED_BASE_CLASS({classObj.SourceName}) \\\r\n");
					builder.Append("public: \\\r\n");
				}
			}
			return builder;
		}

		private StringBuilder AppendNetDataDecl(UhtClass classObj, string api)
		{
			bool hasArray = false;
			foreach (UhtProperty property in classObj.EnumerateReplicatedProperties(false))
			{
				if (property.IsStaticArray)
				{
					if (!hasArray)
					{
						hasArray = true;
						builder.Append("\tenum class EArrayDims_Private : uint16 \\\r\n");
						builder.Append("\t{ \\\r\n");
					}
					builder.Append($"\t\t{property.SourceName}={property.ArrayDimensions}, \\\r\n");
				}
			}

			if (hasArray)
			{
				builder.Append("\t}; \\\r\n");
			}

			builder.Append("\tenum class ENetFields_Private : uint16 \\\r\n");
			builder.Append("\t{ \\\r\n");
			builder.Append("\t\tNETFIELD_REP_START=(uint16)((int32)Super::ENetFields_Private::NETFIELD_REP_END + (int32)1), \\\r\n");

			UhtFirstCheck firstCheck = new();
			UhtProperty? lastProperty = null;
			foreach (UhtProperty property in classObj.EnumerateReplicatedProperties(false))
			{
				lastProperty = property;
				string? netFieldRepStart = firstCheck.CheckFirst() ? "=NETFIELD_REP_START" : null;
				if (!property.IsStaticArray)
				{
					builder.Append($"\t\t{property.SourceName}{netFieldRepStart}, \\\r\n");
				}
				else
				{
					builder.Append($"\t\t{property.SourceName}_STATIC_ARRAY{netFieldRepStart}, \\\r\n");

					builder
						.Append("\t\t")
						.Append(property.SourceName)
						.Append("_STATIC_ARRAY_END=((uint16)")
						.Append(property.SourceName)
						.Append("_STATIC_ARRAY + (uint16)EArrayDims_Private::")
						.Append(property.SourceName)
						.Append(" - (uint16)1), \\\r\n");
				}
			}

			if (lastProperty != null)
			{
				builder.Append($"\t\tNETFIELD_REP_END={lastProperty.SourceName}");
				if (lastProperty.IsStaticArray)
				{
					builder.Append("_STATIC_ARRAY_END");
				}
			}
			builder.Append("\t}; \\\r\n");

			builder.Append("\tDECLARE_VALIDATE_GENERATED_REP_ENUMS(").Append(api[0..^1]).Append(") \\\r\n");

			return builder;
		}

		private StringBuilder AppendInterfaceCallFunctionDecls(List<UhtFunction> callbackFunctions)
		{
			const string ExtraArg = "UObject* O";
			const string ConstExtraArg = "const UObject* O";

			foreach (UhtFunction function in callbackFunctions)
			{
				builder.AppendNativeFunctionHeader(function, UhtPropertyTextType.InterfaceFunctionArgOrRetVal, true, null,
					function.FunctionFlags.HasAnyFlags(EFunctionFlags.Const) ? ConstExtraArg : ExtraArg, UhtFunctionExportFlags.None,
					1, "; \\\r\n");
			}
			return builder;
		}

		private StringBuilder AppendGeneratedBodyMacroBlockDecl(UhtPreprocessorDefineFactory defineFactory, UhtClass classObj, UhtClass bodyClassObj, bool isLegacy)
		{
			using (UhtPreprocessorDefine macro = defineFactory.Make(builder, bodyClassObj, isLegacy ? UhtSuffix.GeneratedBodyLegacy : UhtSuffix.GeneratedBody))
			{
				UhtSession session = classObj.Session;
				builder.Append($"{UhtCodeGenerator.DisableDeprecationWarnings} \\\r\n");
				builder.Append("public: \\\r\n");
				defineFactory.AppendDefines(builder, classObj, classObj != bodyClassObj ? UhtSuffixOutput.Implementation : UhtSuffixOutput.ConstructorOrImplementation);
				if (isLegacy)
				{
					builder.Append("public: \\\r\n");
				}
				else
				{
					builder.Append($"{classObj.GeneratedBodyAccessSpecifierText} \\\r\n");
				}
				builder.Append($"{UhtCodeGenerator.EnableDeprecationWarnings} \\\r\n");
				session.Tables!.CodeGeneratorInjectorTable.Inject(builder, classObj, UhtCodeGeneratorInjectionLocation.GeneratedMacro);
			}
			return builder;
		}
		#endregion

		#region Class Definitions
		public StringBuilder AppendClassDef(UhtObjectLinker linker, UhtClass classObj, UhtUsedDefineScopes<UhtFunction> functions, ReadOnlyMemory<UhtDefineScopeNext<UhtFunction>> nexts)
		{
			// Add the auto getters/setters
			builder.AppendAutoGetterSetterDefs(classObj);

			// Add the accessors
			builder.AppendPropertyAccessorDefs(classObj, classObj.Properties);

			// Add sparse accessors
			builder.AppendSparseAccessorDefs(classObj);

			builder.AppendNativeGeneratedInitCodeDefs(linker, classObj, functions, nexts);

			if (!classObj.ClassExportFlags.HasAnyFlags(UhtClassExportFlags.HasConstructor))
			{
				if (!classObj.ClassExportFlags.HasAnyFlags(UhtClassExportFlags.UsesGeneratedBodyLegacy))
				{
					switch (classObj.ConstructorType)
					{
						case UhtConstructorType.ObjectInitializer:
							builder.Append($"{classObj.FullyQualifiedSourceName}::{classObj.SourceName}(const FObjectInitializer& ObjectInitializer) : Super(ObjectInitializer) {{}}\r\n");
							break;

						case UhtConstructorType.Default:
							builder.Append($"{classObj.FullyQualifiedSourceName}::{classObj.SourceName}() {{}}\r\n");
							break;
					}
				}
			}

			if (!classObj.ClassExportFlags.HasAnyFlags(UhtClassExportFlags.HasCustomVTableHelperConstructor))
			{
				builder.Append($"DEFINE_VTABLE_PTR_HELPER_CTOR_NS({classObj.Namespace.FullSourceName}, {classObj.SourceName});\r\n");
			}

			if (!classObj.ClassExportFlags.HasAnyFlags(UhtClassExportFlags.HasDestructor) && !classObj.ClassFlags.HasAnyFlags(EClassFlags.Interface))
			{
				builder.Append($"{classObj.FullyQualifiedSourceName}::~{classObj.SourceName}() {{}}\r\n");
			}

			builder.AppendFieldNotifyDef(classObj);

			// Only write out adapters if the user has provided one or the other of the Serialize overloads
			if (classObj.SerializerArchiveType != UhtSerializerArchiveType.None && classObj.SerializerArchiveType != UhtSerializerArchiveType.All)
			{
				builder.AppendSerializerDef(classObj, UhtSerializerArchiveType.Archive, "IMPLEMENT_FARCHIVE_SERIALIZER");
				builder.AppendSerializerDef(classObj, UhtSerializerArchiveType.StructuredArchiveRecord, "IMPLEMENT_FSTRUCTUREDARCHIVE_SERIALIZER");
			}
			return builder;
		}

		private StringBuilder AppendFieldNotifyDef(UhtClass classObj)
		{
			if (!classObj.NeedFieldNotifyCodeGen)
			{
				return builder;
			}

			UhtUsedDefineScopes<UhtType> notifyTypes = classObj.GetFieldNotifyTypes();

			//UE_FIELD_NOTIFICATION_DECLARE_FIELD
			builder.AppendInstances(notifyTypes,
				(builder, notifyType, _) =>
				{
					builder.Append($"\tUE_FIELD_NOTIFICATION_IMPLEMENT_FIELD({classObj.SourceName}, {notifyType.NotifyTypeName})\r\n");
				});

			//UE_FIELD_NOTIFICATION_DECLARE_ENUM_FIELD
			builder.AppendInstances(notifyTypes,
				builder => builder.Append($"\tUE_FIELD_NOTIFICATION_IMPLEMENTATION_BEGIN({classObj.SourceName})\r\n"),
				(builder, notifyType, _) =>
				{
					builder.Append($"\tUE_FIELD_NOTIFICATION_IMPLEMENT_ENUM_FIELD({classObj.SourceName}, {notifyType.NotifyTypeName})\r\n");
				},
				builder => builder.Append($"\tUE_FIELD_NOTIFICATION_IMPLEMENTATION_END({classObj.SourceName});\r\n"));

			return builder;
		}

		private StringBuilder AppendAutoGetterSetterDefs(UhtClass classObj)
		{
			UhtUsedDefineScopes<UhtProperty> autoGetterSetterProperties = classObj.GetAutoGetterSetterProperties();
			if (autoGetterSetterProperties.IsEmpty)
			{
				return builder;
			}

			return builder.AppendInstances(autoGetterSetterProperties,
				(builder, property, _) =>
				{
					if (property.PropertyExportFlags.HasAnyFlags(UhtPropertyExportFlags.GetterSpecifiedAuto))
					{
						string getterCallText = property.Getter ?? "Get" + property.SourceName;
						builder.Append($"{property.TypeText.GetterRetValFullDecl}{classObj.FullyQualifiedSourceName}::{getterCallText}() const\r\n");
						builder.Append("{\r\n");
						builder.Append($"\treturn {property.SourceName};\r\n");
						builder.Append("}\r\n");
					}
					if (property.PropertyExportFlags.HasAnyFlags(UhtPropertyExportFlags.SetterSpecifiedAuto))
					{
						string setterCallText = property.Setter ?? "Set" + property.SourceName;
						builder.Append($"void {classObj.FullyQualifiedSourceName}::{setterCallText}({property.TypeText.SetterParameterArgTypeFullDecl}InValue)\r\n");
						builder.Append("{\r\n");
						// @todo: setter definition
						builder.Append("}\r\n");
					}
				});
		}

		private StringBuilder AppendSparseAccessorDefs(UhtClass classObj)
		{
			foreach (UhtScriptStruct sparseScriptStruct in classObj.GetSparseDataStructsToExport())
			{
				string sparseDataType = sparseScriptStruct.EngineName;

				builder.Append($"F{sparseDataType}* {classObj.SourceName}::Get{sparseDataType}() const \r\n");
				builder.Append("{\r\n");
				builder.Append($"\treturn static_cast<F{sparseDataType}*>(GetClass()->GetOrCreateSparseClassData());\r\n");
				builder.Append("}\r\n");

				builder.Append($"F{sparseDataType}* {classObj.SourceName}::GetMutable{sparseDataType}() const \r\n");
				builder.Append("{\r\n");
				builder.Append($"\treturn static_cast<F{sparseDataType}*>(GetClass()->GetOrCreateSparseClassData());\r\n");
				builder.Append("}\r\n");

				builder.Append($"const F{sparseDataType}* {classObj.SourceName}::Get{sparseDataType}(EGetSparseClassDataMethod GetMethod) const\r\n");
				builder.Append("{\r\n");
				builder.Append($"\treturn static_cast<const F{sparseDataType}*>(GetClass()->GetSparseClassData(GetMethod));\r\n");
				builder.Append("}\r\n");

				builder.Append($"UScriptStruct* {classObj.SourceName}::StaticGet{sparseDataType}ScriptStruct()\r\n");
				builder.Append("{\r\n");
				builder.Append($"\treturn F{sparseDataType}::StaticStruct();\r\n");
				builder.Append("}\r\n");
			}
			return builder;
		}

		private StringBuilder AppendSerializerDef(UhtClass classObj, UhtSerializerArchiveType serializerType, string macroText)
		{
			if (!classObj.SerializerArchiveType.HasAnyFlags(serializerType))
			{
				builder.AppendScoped(classObj.SerializerDefineScope,
					builder => builder.Append($"{macroText}({classObj.FullyQualifiedSourceName})\r\n"));
			}
			return builder;
		}

#pragma warning disable CA1505 //  'AppendNativeGeneratedInitCodeDefs' has a maintainability index of '5'. Rewrite or refactor the code to increase its maintainability index (MI) above '9'. 

		private StringBuilder AppendNativeGeneratedInitCodeDefs(UhtObjectLinker linker, UhtClass classObj, UhtUsedDefineScopes<UhtFunction> functions, ReadOnlyMemory<UhtDefineScopeNext<UhtFunction>> nexts)
		{
			UhtSession session = linker.Session;
			string registrationName = $"Z_Registration_Info_UClass_{classObj.SourceName}";
			string[]? sparseDataTypes = classObj.MetaData.GetStringArray(UhtNames.SparseClassDataTypes);

			using UhtStaticsEmitter statics = new(builder, classObj);

			bool hasInterfaces = classObj.Bases.Any(x => x is UhtClass baseClass && baseClass.ClassFlags.HasAnyFlags(EClassFlags.Interface)) || classObj.AllVerseInterfaces.Count > 0;

			// Everything from this point on will be part of the definition hash
			int hashCodeBlockStart = builder.Length;

			// Collect the properties
			using UhtDefineScopeAutoNexts<UhtProperty> propertyNexts = new(session, classObj.Properties);
			UhtUsedDefineScopes<UhtProperty> properties = new(classObj.Properties);
			UhtPropertyMemberContext context = new(linker, classObj, propertyNexts.Nexts);
			UhtUsedDefineScopes<UhtFunction> nativeFunctions = new();
			bool hasNativeFunctions = false;
			bool hasVerseCallableFunctions = false;

			// Declare the statics object
			{
				builder.Append("struct UHT_STATICS\r\n");
				builder.Append("{\r\n");

				builder.AppendConditionalMetaData(classObj, UhtNames.TypeId, context, properties, 1);

				builder.AppendPropertiesDecl(context, properties, propertyNexts.Nexts, 1);

				if (!classObj.ClassExportFlags.HasAnyFlags(UhtClassExportFlags.NoExport))
				{
					// Filter to only native non-net functions for exporting
					nativeFunctions.AddRange(functions.Instances.Where(x => x.FunctionFlags.HasExactFlags(EFunctionFlags.Native | EFunctionFlags.NetRequest, EFunctionFlags.Native)));
					hasNativeFunctions = !nativeFunctions.IsEmpty;
					hasVerseCallableFunctions = (classObj.ClassType == UhtClassType.Class || classObj.ClassType == UhtClassType.VModule) &&
						nativeFunctions.Instances.Any(x => x.IsVerseField && x.FunctionExportFlags.HasAnyFlags(UhtFunctionExportFlags.VerseCallable));
					if (hasNativeFunctions)
					{
						using UhtPreprocessorConditionalBlock blockEmitter = new(builder, nativeFunctions.SoleScope);
						builder.Append("\tstatic constexpr UE::CodeGen::FClassNativeFunction Funcs[] = {\r\n");

						foreach (UhtFunction function in nativeFunctions.Instances)
						{
							blockEmitter.Set(function.DefineScope);
							builder
								.Append($"\t\t{{ .NameUTF8 = UTF8TEXT({function.EngineName.Utf8Literal}), .Pointer = &")
								.Append($"{classObj.SelfOrNativeInterface.FullyQualifiedSourceName}")
								.Append($"::exec{function.SourceName} }},\r\n");
						}

						if (hasVerseCallableFunctions)
						{
							builder.Append("#if WITH_VERSE_BPVM\r\n");
							foreach (UhtFunction function in nativeFunctions.Instances)
							{
								if (function.IsVerseField && function.FunctionExportFlags.HasAnyFlags(UhtFunctionExportFlags.VerseCallable))
								{
									blockEmitter.Set(function.DefineScope);
									builder
										.Append($"\t\t{{ UTF8TEXT({function.GetEncodedVerseDecoratedName().Utf8Literal}), &")
										.Append($"{classObj.SelfOrNativeInterface.FullyQualifiedSourceName}")
										.Append($"::_exec_{function.SourceName}___ }},\r\n");
								}
							}
							builder.Append("#endif\r\n");
						}

						// This will close the block if we have one that isn't editor only
						blockEmitter.Set(nativeFunctions.SoleScope);

						builder.Append("\t};\r\n");
					}

					if (hasVerseCallableFunctions)
					{
						builder.Append("#if WITH_VERSE_VM\r\n");
						using UhtPreprocessorConditionalBlock blockEmitter = new(builder, nativeFunctions.SoleScope);
						builder.Append("\tstatic constexpr FVerseCallableThunk VerseFuncs[] = {\r\n");

						foreach (UhtFunction function in nativeFunctions.Instances)
						{
							if (function.IsVerseField && function.FunctionExportFlags.HasAnyFlags(UhtFunctionExportFlags.VerseCallable))
							{
								blockEmitter.Set(function.DefineScope);
								builder
									.Append($"\t\t{{ {function.VerseDecoratedName.Utf8Literal}, &")
									.Append($"{classObj.SelfOrNativeInterface.FullyQualifiedSourceName}")
									.Append($"::_exec_{function.SourceName}___ }},\r\n");
							}
						}

						// This will close the block if we have one that isn't editor only
						blockEmitter.Set(nativeFunctions.SoleScope);

						builder.Append("\t};\r\n");
						builder.Append("#endif\r\n");
					}
				}

				builder.AppendParamsBlock(session, () =>
				{
					builder.Append("\tstatic FTypeConstructFunc* DependentSingletons[];\r\n");
				});

				// Functions
				builder.AppendConstInitBlock(session, () =>
				{
					builder.AppendFirstFunction(linker, nexts.Span, 1);
				});

				builder.AppendParamsBlock(session, () =>
				{
					builder.AppendInstances(functions,
						builder =>
						{
							builder.Append("\tstatic constexpr FClassFunctionLinkInfo FuncInfo[] = {\r\n");
						},
						(builder, function, _) =>
						{
							builder
								.Append($"\t\t{{ &{function.RegisteredSingletonName}, {function.EngineName.Utf8Literal} }},")
								.AppendObjectHash(classObj, context, function)
								.Append("\r\n");
						},
						builder =>
						{
							builder.Append("\t};\r\n");
							builder.Append("\tstatic_assert(UE_ARRAY_COUNT(FuncInfo) < 2048);\r\n");
						});
				});

				if (hasInterfaces)
				{
					builder.AppendConstInitBlock(session, () =>
					{
						builder.Append("\tstatic UE::CodeGen::ConstInit::FClassImplementedInterface Interfaces[];\r\n");
					});

					builder.AppendParamsBlock(session, () =>
					{
						builder.Append("\tstatic const UECodeGen_Private::FImplementedInterfaceParams InterfaceParams[];\r\n");
					});
				}

				builder.Append("\tstatic constexpr FCppClassTypeInfoStatic StaticCppClassTypeInfo = {\r\n");
				builder.Append($"\t\tTCppClassTypeTraits<{classObj.SelfOrNativeInterface.FullyQualifiedSourceName}>::IsAbstract,\r\n");
				builder.Append($"\t\tTCppClassTypeTraits<{classObj.SelfOrNativeInterface.FullyQualifiedSourceName}>::WithNessCompatibleSerializer,\r\n");
				builder.Append("\t};\r\n");

				builder.AppendConstInitBlock(session, () =>
				{
					builder.Append("\tstatic UE_CONSTINIT_UOBJECT_DECL inline UE::CodeGen::ConstInit::TCompiledInObjectPtr<const FStructBaseChain> StructBases[] = {\r\n");
					if (classObj.SuperClass is not null)
					{
						List<UhtClass> supers = [];
						for (UhtClass? super = classObj.SuperClass; super is not null; super = super.SuperClass)
						{
							supers.Add(super);
						}
						foreach (UhtClass super in supers.AsEnumerable().Reverse())
						{
							builder.AppendLine($"\t\tUHT_STRUCT_BASE({linker.ConstInitSingletonRef(super)}), ");
						}
					}
					builder.AppendLine($"\t\tUHT_STRUCT_BASE({linker.ConstInitSingletonRef(classObj)}),");
					builder.Append("\t};\r\n");
				});

				builder.AppendParamsBlock(session, () =>
				{
					builder.Append($"\tstatic const UECodeGen_Private::{classObj.ParamsType} ClassParams;\r\n");
				});

				if (classObj.IsVerseField)
				{
					builder.AppendVniTypeDesc(classObj);
				}

				builder.Append($"}}; // struct UHT_STATICS\r\n");
			}

			// Define the statics object
			{
				builder.AppendPropertiesDefs(context, properties, propertyNexts.Nexts, 0);

				// Dependent singletons
				builder.AppendParamsBlock(session, () =>
				{
					builder.Append("FTypeConstructFunc* UHT_STATICS::DependentSingletons[] = {\r\n");
					if (classObj.SuperClass != null && classObj.SuperClass != classObj)
					{
						builder.Append($"\t(FTypeConstructFunc*){classObj.SuperClass!.RegisteredSingletonName},\r\n");
					}
					builder.Append($"\t(FTypeConstructFunc*){classObj.Package.RegisteredSingletonName},\r\n");
					builder.Append("};\r\n");
					builder.Append("static_assert(UE_ARRAY_COUNT(UHT_STATICS::DependentSingletons) < 16);\r\n");
				});

				// Implemented interfaces
				if (hasInterfaces)
				{
					builder.AppendConstInitBlock(session, () =>
					{
						builder.Append("UE::CodeGen::ConstInit::FClassImplementedInterface UHT_STATICS::Interfaces[] = {\r\n");
						void AppendConstInitInterfaceParam(UhtClass interfaceObj)
						{
							if (interfaceObj.ClassFlags.HasAnyFlags(EClassFlags.Interface))
							{
								string isVerseDirectInterface = interfaceObj.IsVerseField && classObj.VerseInterfaces.Contains(interfaceObj) ? "true" : "false";
								builder.Append($"\t{{ .Class = {linker.ConstInitSingletonRef(interfaceObj.InterfaceClass)}, ")
									.Append(interfaceObj.IsVerseField
										? ".PointerOffset= 0, .bImplementedByK2 = true, "
										: $".PointerOffset = (int32)VTABLE_OFFSET({classObj.FullyQualifiedSourceName}, {interfaceObj.FullyQualifiedSourceName}), .bImplementedByK2 = false, ")
									.Append($".bVerseDirectInterface = {isVerseDirectInterface}, }},")
									.AppendObjectHash(classObj, context, interfaceObj.InterfaceClass)
									.Append("\r\n");
							}
						}
						foreach (UhtStruct structObj in classObj.Bases)
						{
							if (structObj is UhtClass interfaceObj)
							{
								AppendConstInitInterfaceParam(interfaceObj);
							}
						}
						foreach (UhtClass interfaceObj in classObj.AllVerseInterfaces)
						{
							AppendConstInitInterfaceParam(interfaceObj);
						}
						builder.Append("};\r\n");
					});

					builder.AppendParamsBlock(session, () =>
					{
						builder.Append("const UECodeGen_Private::FImplementedInterfaceParams UHT_STATICS::InterfaceParams[] = {\r\n");
						foreach (UhtStruct structObj in classObj.Bases)
						{
							if (structObj is UhtClass interfaceObj)
							{
								AppendImplementedInterfaceParamDefs(builder, context, classObj, interfaceObj);
							}
						}
						foreach (UhtClass interfaceObj in classObj.AllVerseInterfaces)
						{
							AppendImplementedInterfaceParamDefs(builder, context, classObj, interfaceObj);
						}
						builder.Append("};\r\n");
					});
				}

				EClassFlags classFlags = classObj.ClassFlags & EClassFlags.SaveInCompiledInClasses;
				// Propagate class flags without allowing removal for UClass::ClassFlags
				for (UhtClass? superClass = classObj.SuperClass; superClass is not null; superClass = superClass.SuperClass)
				{
					classFlags |= superClass.ClassFlags & EClassFlags.SaveInCompiledInClasses & EClassFlags.Inherit;
				}

				builder.AppendConstInitBlock(session, () =>
				{
					builder.Append($"UE_CONSTINIT_UOBJECT_DECL TNoDestroy<U{classObj.EngineClassName}> {classObj.ConstInitSingletonName}{{NoDestroyConstEval,\r\n")
						.AppendConstInitObjectParams(classObj, linker, 1, "|RF_Standalone")
						.Append("\tUE::CodeGen::ConstInit::FUFieldParams{},\r\n\tUE::CodeGen::ConstInit::FStructParams{\r\n")
						.AppendLine($"\t\t.Super = {linker.ConstInitSingletonRef(classObj.Super)}, ")
						.Append("\t\t.FirstChild = UHT_STATICS::GetFirstFunction(),\r\n")
						.Append("\t\t.BaseChain = MakeArrayView(UHT_STATICS::StructBases),\r\n")
						.Append("\t\t.ChildProperties = UHT_STATICS::GetFirstProperty(),\r\n")
						.Append($"\t\t.PropertiesSize = DataSizeOf<{classObj.FullyQualifiedSourceName}>(),\r\n")
						.Append($"\t\t.MinAlignment = alignof({classObj.FullyQualifiedSourceName}),\r\n")
						.Append("\t\tIF_WITH_METADATA(.MetaData = ").AppendMetaDataArrayView(classObj.MetaData, UhtNames.StaticsTypeId, 0, ",)\r\n")
						.Append("\t},\r\n")
						.Append("\tUE::CodeGen::ConstInit::FClassParams{\r\n")
						.Append($"\t\t.ConfigName = {classObj.FullyQualifiedSourceName}::StaticConfigName(),\r\n")
						.Append($"\t\t.ClassConstructor = InternalConstructor<{classObj.FullyQualifiedSourceName}>,\r\n")
						.Append($"\t\t.ClassVTableHelperCtorCaller = InternalVTableHelperCtorCaller<{classObj.FullyQualifiedSourceName}>,\r\n")
						.Append($"\t\t.CppClassStaticFunctions = FUObjectCppClassStaticFunctions::ForClass<{classObj.FullyQualifiedSourceName}>(),\r\n")
						.Append($"\t\t.ClassFlags = (EClassFlags)0x{(uint)classFlags:X8}u | TCppClassTypeTraits<{classObj.Namespace.FullSourceName}{classObj.SourceName}>::ClassFlags,\r\n")
						.Append($"\t\t.ClassCastFlags = {classObj.FullyQualifiedSourceName}::StaticAllClassCastFlags(),\r\n") // Propagate cast flags at compile time
						.Append("\t\t.CppClassTypeInfo = &UHT_STATICS::StaticCppClassTypeInfo,\r\n");
					if (hasNativeFunctions)
					{
						builder.Append("\t\t.NativeFunctions = ").AppendArrayView(nativeFunctions, UhtNames.StaticsFuncsId, 0, ",\r\n");
					}
					if (classObj.ClassWithin is not null && classObj != session.UObject)
					{
						builder.AppendLine($"\t\t.ClassWithin = {linker.ConstInitSingletonRef(classObj.ClassWithin)}, ");
					}
					if (hasInterfaces)
					{
						builder.Append("\t\t.Interfaces = MakeArrayView(UHT_STATICS::Interfaces),\r\n");
					}
					if (classObj.SparseClassDataStruct is not null)
					{
						builder.Append($"\t\t.SparseClassDataStruct = {linker.ConstInitSingletonRef(classObj.SparseClassDataStruct)}\r\n");
					}
					builder.Append("\t},\r\n");
					if (classObj.IsVerseField)
					{
						EVerseClassFlags verseClassFlags = classObj.ClassType == UhtClassType.VModule ? EVerseClassFlags.Module : EVerseClassFlags.None;
						builder.Append("\tUE::CodeGen::ConstInit::FVerseClassParams{\r\n")
							.Append("\t\t.PackageRelativeVersePath = UTF8TEXT(\"").AppendVerseScopeAndName(classObj, UhtVerseNameMode.PackageRelativeWithSlashes).Append("\"),\r\n")
							.Append("\t\t.MangledPackageVersePath = UTF8TEXT(\"").Append(VerseNameMangling.MangleCasedName(classObj.Module.Module.VersePath).Result).Append("\"),\r\n")
							.Append("\t\t.NativeTypeDesc = &UHT_STATICS::NativeTypeDesc,\r\n");
						if (hasVerseCallableFunctions)
						{
							builder.Append("\t\tIF_WITH_VERSE_VM((.VerseCallableThunks = ").AppendArrayView(UhtNames.StaticsVerseFuncsId, 0, ",)").Append(",)\r\n");
						}
						builder
							.Append($"\t\t.VerseClassFlags = 0x{(uint)verseClassFlags:X8}u,\r\n\t}},\r\n");
					}
					builder.Append("};\r\n");
				});

				builder.AppendParamsBlock(session, () =>
				{
					builder.Append($"const UECodeGen_Private::{classObj.ParamsType} UHT_STATICS::ClassParams = {{\r\n");
					if (classObj.IsVerseField)
					{
						builder.Append("\t{\r\n");
					}
					builder.Append($"\t&{classObj.RegisteredSingletonName},\r\n");
					if (classObj.Config.Length > 0)
					{
						builder.Append($"\t{classObj.Config.Utf8Literal},\r\n");
					}
					else
					{
						builder.Append("\tnullptr,\r\n");
					}
					builder.Append("\t&StaticCppClassTypeInfo,\r\n");
					builder.Append("\tDependentSingletons,\r\n");
					builder.AppendArrayPtrLine(functions, UhtNames.FuncInfoId, 1, ",\r\n");
					builder.AppendArrayPtrLine(properties, UhtNames.StaticsPropPointersId, 1, ",\r\n");
					builder.Append('\t').Append(hasInterfaces ? "InterfaceParams" : "nullptr").Append(",\r\n");
					builder.Append("\tUE_ARRAY_COUNT(DependentSingletons),\r\n");
					builder.AppendArrayCountLine(functions, UhtNames.FuncInfoId, 1, ",\r\n");
					builder.AppendArrayCountLine(properties, UhtNames.StaticsPropPointersId, 1, ",\r\n");
					builder.Append('\t').Append(hasInterfaces ? "UE_ARRAY_COUNT(InterfaceParams)" : "0").Append(",\r\n");
					builder.Append($"\t0x{(uint)classFlags:X8}u,\r\n");
					builder.Append('\t').AppendMetaDataParams(classObj, UhtNames.StaticsTypeId).Append("\r\n");
					if (classObj.IsVerseField)
					{
						EVerseClassFlags verseClassFlags = classObj.ClassType == UhtClassType.VModule ? EVerseClassFlags.Module : EVerseClassFlags.None;
						builder.Append("\t},\r\n");
						if (classObj.ClassType == UhtClassType.Class || classObj.ClassType == UhtClassType.VModule || classObj.ClassType == UhtClassType.Interface)
						{
							builder.Append("\t\"").AppendVerseScopeAndName(classObj, UhtVerseNameMode.PackageRelativeWithSlashes).Append("\",\r\n");
						}
						else
						{
							builder.Append("\t\"\",\r\n");
						}
						builder.Append("\t\"").Append(VerseNameMangling.MangleCasedName(classObj.Module.Module.VersePath).Result).Append("\",\r\n");
						builder.Append("\t&UHT_STATICS::NativeTypeDesc,\r\n");
						builder.Append($"\t0x{(uint)verseClassFlags:X8}u,\r\n");
					}
					builder.Append("};\r\n");
				});
			}

			builder.AppendParamsBlock(session, () =>
			{
				string registerNativesFuncName = "nullptr";
				if (hasNativeFunctions)
				{
					registerNativesFuncName = $"{classObj.SourceName}_StaticRegisterNatives{classObj.SourceName}";
					builder.Append($"static void {registerNativesFuncName}()\r\n");
					builder.Append("{\r\n");
					builder.Append($"\tUClass* Class = {classObj.FullyQualifiedSourceName}::StaticClass();\r\n");
					builder.Append($"\tFNativeFunctionRegistrar::RegisterFunctions(Class, ").AppendArrayView(nativeFunctions, UhtNames.StaticsFuncsId, 2, ");\r\n");
					if (hasVerseCallableFunctions)
					{
						builder.Append("#if WITH_VERSE_VM\r\n");
						builder.Append("\tVerse::CodeGen::Private::RegisterVerseCallableThunks(Class, UHT_STATICS::VerseFuncs, UE_ARRAY_COUNT(UHT_STATICS::VerseFuncs));\r\n");
						builder.Append("#endif\r\n");
					}
					builder.Append("}\r\n"); // Close StaticRegisterNatives function
				}

				builder.Append($"FClassRegistrationInfo {registrationName};\r\n");
				builder.Append($"UClass* {classObj.RegisteredSingletonName}(ETypeConstructPhase Phase)\r\n");
				builder.Append("{\r\n");
				builder.Append("\tif (Phase == ETypeConstructPhase::Inner)\r\n");
				builder.Append("\t{\r\n");
				builder.Append($"\t\tusing TClass = {classObj.FullyQualifiedSourceName};\r\n");
				builder.Append($"\t\tif (!{registrationName}.InnerSingleton)\r\n");
				builder.Append("\t\t{\r\n");
				builder.Append("\t\t\t").Append(classObj.IsVerseField ? "Verse::CodeGen::Private::ConstructUVerseClassNoInit" : "GetPrivateStaticClassBody").Append("(\r\n");
				builder.Append("\t\t\t\tTClass::StaticPackage(),\r\n");
				builder.Append($"\t\t\t\tTEXT(\"{classObj.EngineName}\"),\r\n");
				builder.Append($"\t\t\t\t{registrationName}.InnerSingleton,\r\n");
				builder.Append($"\t\t\t\t{registerNativesFuncName},\r\n");
				builder.Append("\t\t\t\tDataSizeOf<TClass>(),\r\n");
				builder.Append("\t\t\t\talignof(TClass),\r\n");
				builder.Append("\t\t\t\tTClass::StaticClassFlags | TCppClassTypeTraits<TClass>::ClassFlags,\r\n");
				builder.Append("\t\t\t\tTClass::StaticClassCastFlags(),\r\n");
				builder.Append("\t\t\t\tTClass::StaticConfigName(),\r\n");
				builder.Append("\t\t\t\t(UClass::ClassConstructorType)InternalConstructor<TClass>,\r\n");
				builder.Append("\t\t\t\t(UClass::ClassVTableHelperCtorCallerType)InternalVTableHelperCtorCaller<TClass>,\r\n");
				builder.Append("\t\t\t\tUOBJECT_CPPCLASS_STATICFUNCTIONS_FORCLASS(TClass),\r\n");
				builder.Append("\t\t\t\t&TClass::Super::StaticClass,\r\n");
				builder.Append("\t\t\t\t&TClass::WithinClass::StaticClass\r\n");
				builder.Append("\t\t\t);\r\n");
				builder.Append("\t\t}\r\n");
				builder.Append($"\t\treturn {registrationName}.InnerSingleton;\r\n");
				builder.Append("\t}\r\n");
				builder.Append($"\tif (!{registrationName}.OuterSingleton)\r\n");
				builder.Append("\t{\r\n");
				builder.Append("\t\t")
					.Append(classObj.IsVerseField ? "Verse::CodeGen::Private::ConstructUVerseClass(" : "UECodeGen_Private::ConstructUClass(")
					.Append($"{registrationName}.OuterSingleton, UHT_STATICS::ClassParams);\r\n");
				if (sparseDataTypes != null)
				{
					foreach (string sparseClass in sparseDataTypes)
					{
						builder.Append($"\t\t{registrationName}.OuterSingleton->SetSparseClassDataStruct({classObj.SourceName}::StaticGet{sparseClass}ScriptStruct());\r\n");
					}
				}
				builder.Append("\t}\r\n");
				builder.Append($"\treturn {registrationName}.OuterSingleton;\r\n");
				builder.Append("}\r\n");
			});

			builder.AppendConstInitBlock(session, () =>
			{
				builder.Append($"UClass* {classObj.RegisteredSingletonName}(ETypeConstructPhase Phase)\r\n");
				builder.Append("{\r\n");
				builder.Append($"\treturn &{classObj.ConstInitSingletonName};\r\n");
				builder.Append("}\r\n");
			});

			// At this point, we can compute the hash... HOWEVER, in the old UHT extra data is appended to the hash block that isn't emitted to the actual output
			using (BorrowStringBuilder hashBorrower = new(StringBuilderCache.Small))
			{
				StringBuilder hashBuilder = hashBorrower.StringBuilder;
				hashBuilder.Append(builder, hashCodeBlockStart, builder.Length - hashCodeBlockStart);

				int saveLength = hashBuilder.Length;

				// Append base class' hash at the end of the generated code, this will force update derived classes
				// when base class changes during hot-reload.
				IoHash baseClassHash = IoHash.Zero;
				if (classObj.SuperClass != null && !classObj.SuperClass.ClassFlags.HasAnyFlags(EClassFlags.Intrinsic))
				{
					baseClassHash = linker.TypeInfo.Objects[classObj.SuperClass.ObjectTypeIndex].Hash;
				}
				hashBuilder.Append($"\r\n// {baseClassHash}\r\n");

				// Append info for the sparse class data struct onto the text to be hashed
				if (sparseDataTypes != null)
				{
					foreach (string sparseDataType in sparseDataTypes)
					{
						UhtType? type = session.EngineSymbolTable.FindType(classObj, UhtFindOptions.ScriptStruct, sparseDataType);
						if (type != null)
						{
							hashBuilder.Append($"{type.EngineName}\r\n");
							for (UhtScriptStruct? sparseStruct = type as UhtScriptStruct; sparseStruct != null; sparseStruct = sparseStruct.SuperScriptStruct)
							{
								foreach (UhtProperty property in sparseStruct.Properties)
								{
									hashBuilder.Append($"{property.TypeTokens.DeclarationTokens.CppText} {property.SourceName}\r\n");
								}
							}
						}
					}
				}

				if (classObj.ClassExportFlags.HasAnyFlags(UhtClassExportFlags.NoExport))
				{
					builder.Append($"/* friend declarations for pasting into noexport class {classObj.SourceName}\r\n");
					builder.Append("friend struct UHT_STATICS;\r\n");
					builder.Append("*/\r\n");
				}

				if (session.IncludeDebugOutput)
				{
					using UhtRentedPoolBuffer<char> borrowBuffer = hashBuilder.RentPoolBuffer(saveLength, hashBuilder.Length - saveLength);
					builder.Append("#if 0\r\n");
					builder.Append(borrowBuffer.Buffer.Memory);
					builder.Append("#endif\r\n");
				}

				// Calculate generated class initialization code hash so that we know when it changes after hot-reload
				{
					using UhtRentedPoolBuffer<char> borrowBuffer = hashBuilder.RentPoolBuffer();
					linker.TypeInfo.Objects[classObj.ObjectTypeIndex].Hash = IoHash.Compute<char>(borrowBuffer.Buffer.Memory.Span);
				}
			}

			if (classObj.ClassExportFlags.HasAnyFlags(UhtClassExportFlags.SelfHasReplicatedProperties))
			{
				builder.Append("#if VALIDATE_CLASS_REPS\r\n");
				builder.Append($"void {classObj.SourceName}::ValidateGeneratedRepEnums(const TArray<struct FRepRecord>& ClassReps) const\r\n");
				builder.Append("{\r\n");

				foreach (UhtProperty property in classObj.EnumerateReplicatedProperties(false))
				{
					// Do not make this a static const.  It causes issues with live coding
					builder.Append("\tstatic FName Name_").Append(property.SourceName).Append("(TEXT(\"").Append(property.SourceName).Append("\"));\r\n");
				}
				builder.Append("\tconst bool bIsValid = true");
				foreach (UhtProperty property in classObj.EnumerateReplicatedProperties(false))
				{
					if (!property.IsStaticArray)
					{
						builder.Append("\r\n\t\t&& Name_").Append(property.SourceName).Append(" == ClassReps[(int32)ENetFields_Private::").Append(property.SourceName).Append("].Property->GetFName()");
					}
					else
					{
						builder.Append("\r\n\t\t&& Name_").Append(property.SourceName).Append(" == ClassReps[(int32)ENetFields_Private::").Append(property.SourceName).Append("_STATIC_ARRAY].Property->GetFName()");
					}
				}
				builder.Append(";\r\n");
				builder.Append($"\tcheckf(bIsValid, TEXT(\"UHT Generated Rep Indices do not match runtime populated Rep Indices for properties in {classObj.SourceName}\"));\r\n");
				builder.Append("}\r\n");
				builder.Append("#endif\r\n");
			}
			return builder;
		}
#pragma warning restore CA1505 //  'AppendNativeGeneratedInitCodeDefs' has a maintainability index of '5'. Rewrite or refactor the code to increase its maintainability index (MI) above '9'. 

		private StringBuilder AppendImplementedInterfaceParamDefs(UhtPropertyMemberContext context, UhtClass classObj, UhtClass interfaceObj)
		{
			if (interfaceObj.ClassFlags.HasAnyFlags(EClassFlags.Interface))
			{
				builder.Append($"\t{{ {interfaceObj.InterfaceClass.RegisteredSingletonName}");
				if (interfaceObj.IsVerseField)
				{
					builder
						.Append(", 0, true");
					if (classObj.VerseInterfaces.Contains(interfaceObj))
					{
						builder.Append(", true");
					}
				}
				else
				{
					builder
						.Append($", (int32)VTABLE_OFFSET({classObj.FullyQualifiedSourceName}, {interfaceObj.FullyQualifiedSourceName}), false");
				}
				builder
					.Append(" }, ")
					.AppendObjectHash(classObj, context, interfaceObj.InterfaceClass)
					.Append("\r\n");
			}
			return builder;
		}
		#endregion
	}
}
