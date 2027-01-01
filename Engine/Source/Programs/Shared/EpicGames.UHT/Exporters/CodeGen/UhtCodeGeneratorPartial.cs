// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.Collections.Generic;
using System.Linq;
using System.Text;
using EpicGames.Core;
using EpicGames.UHT.Types;
using EpicGames.UHT.Utils;

namespace EpicGames.UHT.Exporters.CodeGen;

static class UhtCodeGeneratorPartial
{
	extension(StringBuilder builder)
	{
		public StringBuilder AppendPartialDecl(UhtPreprocessorDefineFactory defineFactory, UhtPartial partial)
		{
			UhtModule module = partial.Module;

			// Forward declare the statics struct at global scope so the partial can befriend it.
			// The statics take member offsets and construct/destruct the partial, which must work for non-public members.
			builder.Append($"struct {partial.StaticsName};\r\n\r\n");

			using (UhtPreprocessorDefine macro = defineFactory.Make(builder, partial, UhtSuffix.GeneratedBody))
			{
				builder.Append($"\tfriend struct ::{partial.StaticsName}; \\\r\n");
				if (partial.BasePartial == null)
				{
					// Overriding partials inherit the PartialOffset of the partial they override since they share its memory.
					// Members of an exported struct can't be exported themselves (C2487)
					builder.Append('\t').Append(partial.IsRequiredApi ? "" : module.Api).Append("static int32 PartialOffset; \\\r\n");
				}
				// GetPartial checks the object it's called on against this. An overriding partial hides the one of the partial it overrides
				builder.Append("\tusing UhtOwnerType = ").Append(partial.OwnerClassName).Append("; \\\r\n");
				// CA_ASSUME keeps the static analyzer from reporting the offset arithmetic as core.NullPointerArithm on paths where it
				// failed to prove the caller's pointer valid. Calling a member on null is undefined anyway. The local avoids clang's
				// -Wundefined-bool-conversion on a direct test of this.
				builder.Append('\t').Append(partial.OwnerClassName).Append("& GetOwner() { const void* UhtThis = this; CA_ASSUME(UhtThis);");
				builder.Append(" return *reinterpret_cast<").Append(partial.OwnerClassName).Append("*>((uint8*)this - PartialOffset); } \\\r\n");
				builder.Append("\tconst ").Append(partial.OwnerClassName).Append("& GetOwner() const { const void* UhtThis = this; CA_ASSUME(UhtThis);");
				builder.Append(" return *reinterpret_cast<const ").Append(partial.OwnerClassName).Append("*>((const uint8*)this - PartialOffset); } \\\r\n");
				// Hook wrappers are members of the partial declaring the hook, so they can call it when it's private and overriding partials
				// inherit them. The partial overriding this one starts at the same address, since it has no interfaces or data of its own.
				if (partial.HasCreateDefaultSubobjects)
				{
					builder.Append("\tstatic void CreateDefaultSubobjectsPartial(void* Memory, const FObjectInitializer& ObjectInitializer) { static_cast<").Append(partial.SourceName).Append("*>(Memory)->CreateDefaultSubobjects(ObjectInitializer); } \\\r\n");
				}
				if (partial.HasPostInitProperties)
				{
					builder.Append("\tstatic void PostInitPropertiesPartial(void* Memory) { static_cast<").Append(partial.SourceName).Append("*>(Memory)->PostInitProperties(); } \\\r\n");
				}
				if (partial.HasPostLoad)
				{
					builder.Append("\tstatic void PostLoadPartial(void* Memory) { static_cast<").Append(partial.SourceName).Append("*>(Memory)->PostLoad(); } \\\r\n");
				}
				if (partial.HasBeginDestroy)
				{
					builder.Append("\tstatic void BeginDestroyPartial(void* Memory) { static_cast<").Append(partial.SourceName).Append("*>(Memory)->BeginDestroy(); } \\\r\n");
				}
				if (partial.HasGetLifetimeReplicatedProps)
				{
					builder.Append("\tstatic void GetLifetimeReplicatedPropsPartial(void* Memory, TArray<FLifetimeProperty>& OutLifetimeProps) { static_cast<const ")
						.Append(partial.SourceName).Append("*>(Memory)->GetLifetimeReplicatedProps(OutLifetimeProps); } \\\r\n");
				}
				// The wrappers of the functions the owner forwards are templates, so that they only need the function and its parameter types when the
				// generated code takes their address with the function pointer type of FPartialClass. Editor-only functions may only be declared in editor builds
				foreach ((string name, string? _, bool isStatic) in UhtPartial.ForwardedOwnerFunctions)
				{
					if (partial.TryGetDeclaration(name, out _))
					{
						if (isStatic)
						{
							builder.Append($"\ttemplate <typename UhtPartialType = {partial.SourceName}, typename... UhtArgTypes> static decltype(auto) {name}Partial(UhtArgTypes... Args)");
							builder.Append($" {{ return UhtPartialType::{name}(Args...); }} \\\r\n");
						}
						else
						{
							builder.Append($"\ttemplate <typename UhtPartialType = {partial.SourceName}, typename... UhtArgTypes> static decltype(auto) {name}Partial(void* Memory, UhtArgTypes... Args)");
							builder.Append($" {{ return static_cast<UhtPartialType*>(Memory)->{name}(Args...); }} \\\r\n");
						}
					}
				}
				builder.AppendPropertyAccessorDecls(1, partial.Properties);
				if (partial.Interfaces.Any())
				{
					// The owner's UObject is at the start of the owner, so it can be found without the owner type being complete
					builder.Append($"\t{UhtCodeGenerator.DisableDeprecationWarnings} \\\r\n");
					builder.Append("\t[[deprecated(\"Do not call _getUObject(), use Cast.\")]] virtual UObject* _getUObject() const override {");
					builder.Append(" return reinterpret_cast<UObject*>(const_cast<uint8*>((const uint8*)this - PartialOffset)); } \\\r\n");
					builder.Append($"\t{UhtCodeGenerator.EnableDeprecationWarnings} \\\r\n");
				}
				if (partial.Functions.Count > 0)
				{
					builder.Append("\t \\\r\n");
					foreach (UhtFunction function in partial.Functions)
					{
						// Matches the thunks AppendClassFunction defines, custom thunks are declared by the user
						if (function.IsRpcFunction)
						{
							builder.Append($"\tDECLARE_FUNCTION({function.UnMarshalAndCallName}); \\\r\n");
						}
					}
				}
			}

			return builder;
		}

		public StringBuilder AppendPartialDef(UhtObjectLinker linker, UhtPartial partial)
		{
			UhtSession session = linker.Session;

			// Generate functions for this partial first
			// Functions must be generated before the function pointer array
			//TODO: Use the sorted version.  Keeping it unsorted with the IndexOf to keep output the same
			List<UhtFunction> sortedFunctions = [.. partial.Functions];
			sortedFunctions.Sort((x, y) => StringComparerUE.OrdinalIgnoreCase.Compare(x.EngineName, y.EngineName));
			using UhtDefineScopeAutoNexts<UhtFunction> functionNexts = new(session, sortedFunctions);

			for (int index = 0; index < partial.Functions.Count; index++)
			{
				int nextIndex = sortedFunctions.IndexOf(partial.Functions[index]);
				if (nextIndex < 0)
				{
					throw new UhtIceException("Could not find function index");
				}
				builder.AppendClassFunction(linker, partial.OwnerClass!, partial.Functions[index], functionNexts.GetNexts(nextIndex));
			}

			string registrationName = $"Z_Registration_Info_Partial_{partial.SourceName}";

			builder.AppendParamsBlock(session, () =>
			{
				builder.Append($"static FPartialRegistrationInfo {registrationName};\r\n");
			});

			// Collect the properties
			using UhtDefineScopeAutoNexts<UhtProperty> propertyNexts = new(session, partial.Properties);
			UhtUsedDefineScopes<UhtProperty> properties = new(partial.Properties);
			UhtPropertyMemberContext context = new(linker, partial, propertyNexts.Nexts);

			using UhtStaticsEmitter statics = new(builder, partial);// staticsName);

			builder.Append($"struct UHT_STATICS\r\n");
			builder.Append("{\r\n");

			// Meta data
			// No need adding this since the partial "disappears" in runtime so there is way to access the information here
			builder.AppendConditionalMetaData(partial, UhtNames.TypeId, context, properties, 1);

			// Declare properties
			// ROBM: NOTE: This should already create property linked lists in the constinit case, but the head of the list is usually a field in a UStruct
			builder.AppendPropertiesDecl(context, properties, propertyNexts.Nexts, 1);

			if (partial.Functions.Count > 0)
			{
				builder.AppendConstInitBlock(session, () =>
				{
					builder.AppendFirstFunction(linker, functionNexts.GetNexts(-1).Span, 1);
				});
			}

			// Lifetime wrappers live in the statics struct, which the partial befriends, so they can reach a non-public constructor or destructor.
			// The CreateDefaultSubobjects, PostInitProperties, PostLoad, BeginDestroy and GetLifetimeReplicatedProps wrappers are declared in GENERATED_BODY instead, see AppendPartialDecl.
			// Partials may take the FObjectInitializer of the owner in their constructor, like a subclass would. The compiler picks the constructor, so
			// inherited constructors work too; the check is in a template so it is done with the access of the statics struct instead of failing to compile.
			// The memory always holds exactly the partial, so the destructor call is qualified, which keeps clang from warning about partials with virtual functions.
			string partialFullName = $"{partial.Namespace.FullSourceName}{partial.SourceName}";
			builder.Append($"\tstatic void ConstructPartial(void* Memory, const FObjectInitializer& ObjectInitializer) {{ ConstructPartialAs<{partialFullName}>(Memory, ObjectInitializer); }}\r\n");
			builder.Append("\ttemplate <typename T> static void ConstructPartialAs(void* Memory, const FObjectInitializer& ObjectInitializer)\r\n");
			builder.Append("\t{\r\n");
			builder.Append("\t\tif constexpr (requires(const FObjectInitializer& Initializer) { T(Initializer); }) { new(Memory) T(ObjectInitializer); } else { new(Memory) T(); }\r\n");
			builder.Append("\t}\r\n");
			builder.Append($"\tstatic void DestructPartial(void* Memory) {{ (({partialFullName}*)Memory)->{partialFullName}::~{partial.SourceName}(); }}\r\n");
			// An overriding partial shares the PartialOffset member of the partial at the root of its override chain. When that one is in
			// another module, the address of the member is not a constant in non-monolithic builds, so it is fetched through a function
			UhtPartial offsetOwner = partial;
			while (offsetOwner.BasePartial != null)
			{
				offsetOwner = offsetOwner.BasePartial;
			}
			bool isOffsetInOtherModule = offsetOwner.Module != partial.Module;
			if (isOffsetInOtherModule)
			{
				builder.Append($"\tstatic int32* GetPartialOffsetPtr() {{ return &{partialFullName}::PartialOffset; }}\r\n");
			}
			// The same goes for the construct function of the class when the class is in another module: the address of an imported function
			// is not a constant, and the params below are constinit
			bool isOwnerInOtherModule = partial.OwnerClass!.Module != partial.Module;
			if (isOwnerInOtherModule)
			{
				builder.AppendParamsBlock(session, () =>
				{
					builder.Append($"\tstatic UClass* GetOwnerClass(ETypeConstructPhase Phase) {{ return {partial.OwnerClass.RegisteredSingletonName}(Phase); }}\r\n");
				});
			}
			bool hasCreateDefaultSubobjects = partial.HasCreateDefaultSubobjectsInHierarchy;
			bool hasPostInitProperties = partial.HasPostInitPropertiesInHierarchy;
			bool hasPostLoad = partial.HasPostLoadInHierarchy;
			bool hasBeginDestroy = partial.HasBeginDestroyInHierarchy;
			bool hasGetLifetimeReplicatedProps = partial.HasGetLifetimeReplicatedPropsInHierarchy;

			builder.Append("};\r\n\r\n");

			// Define properties
			builder.AppendPropertiesDefs(context, properties, propertyNexts.Nexts, 0);
			builder.Append("\r\n");

			if (partial.BasePartial == null)
			{
				// Define static PartialOffset member
				builder.Append($"int32 {partialFullName}::PartialOffset;\r\n\r\n");
			}
			else
			{
				// The overriding partial is constructed in the memory of the partial it overrides
				string basePartialFullName = $"{partial.BasePartial.Namespace.FullSourceName}{partial.BasePartial.SourceName}";
				builder.Append($"static_assert(sizeof({partialFullName}) == sizeof({basePartialFullName}) && alignof({partialFullName}) == alignof({basePartialFullName}), ");
				builder.Append($"\"Partial '{partial.SourceName}' overrides '{partial.BasePartial.SourceName}' and can't add data members\");\r\n\r\n");
			}

			builder.AppendPropertyAccessorDefs(partial, partial.Properties);

			// Forward declare the partial class for partial function compilation
			if (partial.Functions.Count > 0)
			{
				builder.Append($"class {partial.OwnerClass!.FullyQualifiedSourceName};\r\n\r\n");
			}

			// Only native functions have thunks to register, net requests are only called remotely like on classes
			List<UhtFunction> nativeFunctions = [.. partial.Functions.Where(f => f.FunctionFlags.HasExactFlags(EFunctionFlags.Native | EFunctionFlags.NetRequest, EFunctionFlags.Native))];

			// Generate function arrays for partial functions (after functions are generated)
			if (partial.Functions.Count > 0)
			{
				builder.AppendParamsBlock(session, () =>
				{
					bool allIsEditorOnly = partial.Functions.All(f => f.FunctionFlags.HasAnyFlags(EFunctionFlags.EditorOnly));
					using UhtPreprocessorSimpleConditionalBlock editorBlock = new(builder, UhtNames.WithEditorOnlyData, allIsEditorOnly);

					// Function constructor pointers (for creating UFunctions)
					builder.Append($"static UFunction* (*PartialFunctionConstructors_{partial.SourceName}[])(ETypeConstructPhase) = {{\r\n");
					foreach (UhtFunction function in partial.Functions)
					{
						builder.Append($"\t&{function.RegisteredSingletonName},\r\n");
					}
					builder.Append("};\r\n");

					// Native function bindings (for registering exec functions)
					if (nativeFunctions.Count > 0)
					{
						builder.Append($"static constexpr UE::CodeGen::FClassNativeFunction PartialNativeFunctions_{partial.SourceName}[] = {{\r\n");
						foreach (UhtFunction function in nativeFunctions)
						{
							builder.Append($"\t{{ .NameUTF8 = UTF8TEXT(\"{function.EngineName}\"), .Pointer = &{partial.SourceName}::{function.UnMarshalAndCallName} }},\r\n");
						}
						builder.Append("};\r\n");
					}
					builder.Append("\r\n");
				});
			}

			// Implemented interfaces, with offsets relative to the partial. The runtime adds the partial offset when registering them on the owner class
			List<UhtClass> interfaces = [.. partial.Interfaces];
			if (interfaces.Count > 0)
			{
				builder.AppendConstInitBlock(session, () =>
				{
					builder.Append($"static UE::CodeGen::ConstInit::FClassImplementedInterface PartialInterfaces_{partial.SourceName}[] = {{\r\n");
					foreach (UhtClass interfaceObj in interfaces)
					{
						builder.Append($"\t{{ .Class = {linker.ConstInitSingletonRef(interfaceObj.InterfaceClass)}, .PointerOffset = (int32)VTABLE_OFFSET({partialFullName}, {interfaceObj.FullyQualifiedSourceName}), .bImplementedByK2 = false, .bVerseDirectInterface = false, }},\r\n");
					}
					builder.Append("};\r\n");
				});
				builder.AppendParamsBlock(session, () =>
				{
					builder.Append($"static const UECodeGen_Private::FImplementedInterfaceParams PartialInterfaces_{partial.SourceName}[] = {{\r\n");
					foreach (UhtClass interfaceObj in interfaces)
					{
						builder.Append($"\t{{ {interfaceObj.InterfaceClass.RegisteredSingletonName}, (int32)VTABLE_OFFSET({partialFullName}, {interfaceObj.FullyQualifiedSourceName}), false }},\r\n");
					}
					builder.Append("};\r\n");
				});
				builder.Append("\r\n");
			}

			// ROBM: There should be an if/else constinit case here, and the constinit case should just store the head of the linked list of properties etc
			// See UClass/UStruct versions 
			// There should be a global var like `Z_ConstInit_UPartial_{BaseName}_{PartialName}` here that can be linked in the package code generator 
			builder.Append($"UE_CONSTINIT_UOBJECT_DECL UE::CoreUObject::Private::FPartialClass {partial.RegisteredSingletonName}_PartialParams\r\n");
			builder.Append("{\r\n");
			builder.Append($"\t.Name = TEXT(\"{partial.SourceName}\"),\r\n");
			builder.Append($"\t.Size = std::is_empty_v<{partialFullName}> ? 0 : sizeof({partialFullName}),\r\n");
			builder.Append($"\t.Alignment = alignof({partialFullName}),\r\n");

			builder.AppendConstInitBlock(session, () =>
			{
				// The owner class can be in another module
				builder.Append($"\t.Class = {linker.ConstInitSingletonRef(partial.OwnerClass!)},\r\n");

				if (partial.Properties.Count > 0)
				{
					builder.Append($"\t.FirstProperty = UHT_STATICS::GetFirstProperty(),\r\n");
				}
				if (partial.Functions.Count > 0)
				{
					builder.Append($"\t.FirstChild = UHT_STATICS::GetFirstFunction(),\r\n");
				}
			});

			builder.AppendParamsBlock(session, () =>
			{
				builder.Append($"\t.Class = {(isOwnerInOtherModule ? "&UHT_STATICS::GetOwnerClass" : partial.OwnerClass!.RegisteredSingletonName)},\r\n");
				if (partial.Properties.Count > 0)
				{
					bool allIsEditorOnly = partial.Properties.All(p => p.PropertyFlags.HasAnyFlags(EPropertyFlags.EditorOnly));
					using UhtPreprocessorSimpleConditionalBlock editorBlock = new(builder, UhtNames.WithEditorOnlyData, allIsEditorOnly);
					builder.Append($"\t.Properties = UHT_STATICS::PropPointers,\r\n");
					builder.Append($"\t.NumProperties = UE_ARRAY_COUNT(UHT_STATICS::PropPointers),\r\n");
				}
				if (partial.Functions.Count > 0)
				{
					bool allIsEditorOnly = partial.Functions.All(f => f.FunctionFlags.HasAnyFlags(EFunctionFlags.EditorOnly));
					using UhtPreprocessorSimpleConditionalBlock editorBlock = new(builder, UhtNames.WithEditorOnlyData, allIsEditorOnly);
					builder.Append($"\t.FunctionConstructors = PartialFunctionConstructors_{partial.SourceName},\r\n");
					builder.Append($"\t.NumFunctions = {partial.Functions.Count},\r\n");
					if (nativeFunctions.Count > 0)
					{
						builder.Append($"\t.NativeFunctions = PartialNativeFunctions_{partial.SourceName},\r\n");
						builder.Append($"\t.NumNativeFunctions = {nativeFunctions.Count},\r\n");
					}
				}
			});

			if (interfaces.Count > 0)
			{
				builder.Append($"\t.Interfaces = PartialInterfaces_{partial.SourceName},\r\n");
				builder.Append($"\t.NumInterfaces = {interfaces.Count},\r\n");
			}

			if (isOffsetInOtherModule)
			{
				builder.Append("\t.GetPartialOffsetPtr = &UHT_STATICS::GetPartialOffsetPtr,\r\n");
			}
			else
			{
				builder.Append($"\t.PartialOffsetPtr = &{partialFullName}::PartialOffset,\r\n");
			}
			if (partial.BasePartial != null)
			{
				builder.Append("\t.bOverridesBasePartial = true,\r\n");
			}
			builder.Append("\t.Constructor = &UHT_STATICS::ConstructPartial,\r\n");
			if (hasCreateDefaultSubobjects)
			{
				builder.Append($"\t.CreateDefaultSubobjects = &{partialFullName}::CreateDefaultSubobjectsPartial,\r\n");
			}
			builder.Append($"\t.PostInitProperties = {(hasPostInitProperties ? $"&{partialFullName}::PostInitPropertiesPartial" : "nullptr")},\r\n");
			builder.Append($"\t.PostLoad = {(hasPostLoad ? $"&{partialFullName}::PostLoadPartial" : "nullptr")},\r\n");
			builder.Append($"\t.BeginDestroy = {(hasBeginDestroy ? $"&{partialFullName}::BeginDestroyPartial" : "nullptr")},\r\n");
			builder.Append($"\t.Destructor = std::is_trivially_destructible_v<{partialFullName}> ? nullptr : &UHT_STATICS::DestructPartial,\r\n");
			builder.Append($"\t.GetLifetimeReplicatedProps = {(hasGetLifetimeReplicatedProps ? $"&{partialFullName}::GetLifetimeReplicatedPropsPartial" : "nullptr")},\r\n");
			foreach ((string name, string? define, bool isStatic) in UhtPartial.ForwardedOwnerFunctions)
			{
				// A static function is called on each partial that declares it, not in place of the partial it overrides, so an overriding
				// partial that inherits it leaves it to the partial it overrides
				if (isStatic ? partial.TryGetDeclaration(name, out _) : partial.HasDeclarationInHierarchy(name))
				{
					if (define != null)
					{
						builder.Append($"#if {define}\r\n");
					}
					builder.Append($"\t.{name} = &{partialFullName}::{name}Partial,\r\n");
					if (define != null)
					{
						builder.Append("#endif\r\n");
					}
				}
			}
			builder.Append("};\r\n");

			return builder;
		}
	}
}
