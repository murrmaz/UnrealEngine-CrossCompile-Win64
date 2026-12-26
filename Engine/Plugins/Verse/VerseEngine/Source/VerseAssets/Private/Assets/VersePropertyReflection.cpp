// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Assets/VersePropertyReflection.h"
#include "Assets/VersePropertyReflectionCache.h"

#include "Algo/StableSort.h"
#include "VerseAssetsModule.h"
#include "AssetRegistry/AssetData.h"
#include "Assets/AssetTypes.h"
#include "Assets/ManifestGenerationUtils.h"
#include "Containers/VersePath.h"
#include "CoreGlobals.h"
#include "Engine/EngineTypes.h"
#include "HAL/IConsoleManager.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "ULangUEUtils.h"

#include "Templates/Function.h"
#include "Templates/TypeHash.h"
#include "UObject/NameTypes.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"
#include "VerseAssetReflection.h"
#include "VerseVM/VVMNames.h"
#include "VerseVM/VVMVerseClass.h"
#include "VerseInteropTypes.h"

namespace verse
{

namespace IPropertyReflection
{
	bool bEnableVersePropertyReflection = true;
	FAutoConsoleVariableRef CVarEnableVersePropertyReflection(
		TEXT("Valkyrie.EnablePropertyReflection"),
		bEnableVersePropertyReflection,
		TEXT("Reflect properties in asset digest (true/false)")
	);

	bool bEnableVerseParentChildAssetMapping = true;
	FAutoConsoleVariableRef CVarEnableVerseParentChildAssetMapping(
		TEXT("Valkyrie.EnableParentChildAssetMapping"),
		bEnableVerseParentChildAssetMapping,
		TEXT("Reflect classes as children of their parent class if a known mapping is available.")
	);

	bool bEnableVerseGetterSetterPropertyReflection = true;
	FAutoConsoleVariableRef CVarEnableVerseGetterSetterPropertyReflection(
		TEXT("Valkyrie.EnableGetterSetterPropertyReflection"),
		bEnableVerseGetterSetterPropertyReflection,
		TEXT("Reflect properties using getters and setters instead of the OnPropertyChangedFromVerse path")
	);

	bool bLoadCacheHitsForCook = true;
	FAutoConsoleVariableRef CVarLoadCacheHitsForCook(
		TEXT("Valkyrie.AssetReflection.LoadCacheHitsForCook"),
		bLoadCacheHitsForCook,
		TEXT("In a cook other than a DLC plugin cook, start loading the assets a reflector preloads even on an asset reflection cache hit, so the cook cooks them. The load is not waited on.")
	);


#if WITH_VERSE_COMPILER
	bool InstancedReflection::IsParentChildAssetMappingEnabled(const Verse::AssetReflection::FRootModule* RootModule) const
	{
		return (bEnableVerseParentChildAssetMapping && RootModule && RootModule->CanHackPublicAccess()) || UsesParentChildAssetMapping();
	}

	bool CanEnableGetterSetterPropertyReflection(const Verse::AssetReflection::FRootModule* RootModule)
	{
		return bEnableVerseGetterSetterPropertyReflection && RootModule && RootModule->CanHackPublicAccess();
	}

	uint32 InstancedReflection::GetReflectionConfigHash() const
	{
		// Every console variable here changes the generated class shape, so each must invalidate the
		// asset manifest DDC.  Derived reflectors combine their own settings with this value.
		const uint32 ConfigBits =
			(bEnableVersePropertyReflection				? 1u << 0 : 0u) |
			(bEnableVerseParentChildAssetMapping		? 1u << 1 : 0u) |
			(bEnableVerseGetterSetterPropertyReflection	? 1u << 2 : 0u) |
			// Gates class generation and the redirector class alias. Derived reflectors back it with their own console variables.
			(IsReflectionEnabledForAssetClass()			? 1u << 3 : 0u);

		// The reflection cache stores the class ReflectInstancedAsset writes. Change this when it would write a different class
		// from the same properties, so cached classes are written again.
		constexpr uint32 ClassFragmentVersion = 1;
		return HashCombine(ConfigBits, ClassFragmentVersion);
	}

	FVerseTypeReference::FVerseTypeReference(const FTopLevelAssetPath& AssetPath)
	{
		if (!AssetPath.IsValid())
		{
			return;
		}
		ON_SCOPE_EXIT
		{
			OutputCache::RecordTypeReference(AssetPath, *this);
		};

		const FString PackageNameString = AssetPath.GetPackageName().ToString();

		const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindEnabledPluginFromPath(PackageNameString);
		if (Plugin.IsValid() && (Plugin->CanContainContent() || Plugin->CanContainVerse()))
		{
			const FString PluginMountPath = Plugin->GetMountedAssetPath();
			const FString PluginVersePath = Plugin->GetVersePath();
			if (!PluginMountPath.IsEmpty() && PackageNameString.StartsWith(PluginMountPath) && !PluginVersePath.IsEmpty())
			{
				// Set type name
				TypeName = FULangConversionUtils::FNameToULangStr(AssetPath.GetAssetName());

				// Set type path
				FString InnerPath = PackageNameString.RightChop(PluginMountPath.Len());
				InnerPath.RemoveFromStart(TEXT("_Verse"));

				TypePath = FULangConversionUtils::FStringToULangStr(PluginVersePath + InnerPath);

				// Set type package
				FString MountPointName = PluginMountPath;
				MountPointName.RemoveFromStart(TEXT("/"));
				MountPointName.RemoveFromEnd(TEXT("/"));
				TypePackage = FULangConversionUtils::FStringToULangStr(MountPointName);

				// Done
				return;
			}
		}

		// We failed to resolve the plugin this type belongs to
		UE_LOGF(LogVerseAssets, Warning, "FVerseTypeReference: Failed to find plugin for type asset path '%ls'", *AssetPath.ToString());
	}

	void InstancedReflection::AddRequiredDependencies(const FPropertyGeneratorOutput& VerseProperties, FInstancedAssetReflectionOutput& Output) const
	{
		AddReplicationDependencies(Output);

		if (VerseProperties.bRequiresGetterSetterDependencies)
		{
			AddGetterSetterDependencies(Output);
		}

		if (VerseProperties.bRequiresSceneGraphDependencies)
		{
			AddSceneGraphDependencies(Output);
		}

		if (VerseProperties.bRequiresSimulationDependencies)
		{
			AddSimulationDependencies(Output);
		}

		if (VerseProperties.bRequiresAvailableAttributeDependencies)
		{
			AddAvailableAttributeDependenciesDependencies(Output);
		}

		for (const uLang::CUTF8String& UsingPath : VerseProperties.ParametersUsingPaths)
		{
			if (!Output.UsingPaths.Contains(UsingPath))
			{
				Output.UsingPaths.Add(UsingPath);
			}
		}

		for (const uLang::CUTF8String& DependencyPackage : VerseProperties.ParametersDependencyPackages)
		{
			if (!Output.DependencyPackages.Contains(DependencyPackage))
			{
				Output.DependencyPackages.Add(DependencyPackage);
			}
		}
	}

	bool InstancedReflection::CanAccessInstancedAsset(const FInstancedAssetQueryInput& Input) const
	{
		if (bEnableVersePropertyReflection)
		{
			if (Input.bProjectRequiresInternalAPI)
			{
				return true;
			}
			else
			{
				const FString PropertyClass = GetPropertyAssetClass();
				if (const FVerseAssetConfig* FoundConfig = Input.AssetsConfig.GetAssetConfig(PropertyClass))
				{
					return FoundConfig->IsParameterizedAssetAvailableAtUploadedFNVersion(Input.VerseUploadedAtFNVersion);
				}
			}
		}

		return false;
	}

	bool InstancedReflection::IsCompatibleNameIdentifier(const uLang::TSet<uLang::CUTF8String>& ReservedWords, const FString& InVarName)
	{
		if (UE::Core::FVersePath::IsValidIdent(*InVarName)
			&& !ReservedWords.Contains(FULangConversionUtils::FStringToULangStr(InVarName)))
		{
			return true;
		}
		return false;
	}

	TArray<FPropertyConversion> InstancedReflection::GetPrimitivePropertyConversions()
	{
		TArray<FPropertyConversion> Conversions;
		Conversions.Add({ "logic", "logic", "logic" });
		Conversions.Add({ "int", "int", "int" });
		Conversions.Add({ "float", "float", "float" });
		Conversions.Add({ "string", "string", "string" });
		return Conversions;
	}
	
	
	TArray<FPropertyConversion> InstancedReflection::GetSpatialMathCompositePropertyConversions()
	{
		TArray<FPropertyConversion> Conversions;
		// Composite public vars require per-component ([]char->float) substring accessors alongside the whole-struct getter/setter
		Conversions.Add({ "vector2", "vector2", "(/UnrealEngine.com/Temporary/UI:)vector2", "SetProperty", { "X", "Y" }, "float", "0.0" });
		Conversions.Add({ "vector3", "vector3", "(/Verse.org/SpatialMath:)vector3", "SetProperty", { "Forward", "Left", "Up" }, "float", "0.0" });
		return Conversions;
	}

	bool InstancedReflection::CanAccessAssetParameter(const FString& ParameterType, const uint32 VerseUploadedAtFNVersion, const UVerseAssetsConfig* AssetsConfig) const
	{
		const FString PropertyClass = GetPropertyAssetClass();
		const FVerseAssetConfig* FoundConfig = AssetsConfig ? AssetsConfig->GetAssetConfig(PropertyClass) : nullptr;
		return FoundConfig && FoundConfig->IsParameterAvailableAtUploadedFNVersion(ParameterType, VerseUploadedAtFNVersion);
	}

	Verse::AssetReflection::EMakeAssetType InstancedReflection::GetDefaultMakeAssetType(bool bIsSceneGraphEnabled) const
	{
		return EMakeAssetType::None;
	}

	void InstancedReflection::AddRedirectorFragments(FInstancedAssetQueryOutput& Output, const FInstancedAssetQueryInput& Input) const
	{
		// Create a class alias. This requires the target class, which is only generated when property reflection and class reflection (see QueryInstancedAsset) are enabled.
		if (bEnableVersePropertyReflection && IsReflectionEnabledForAssetClass())
		{
			Output.AddRedirectorAliasFragment();
		}

		// Also create an alias for the "_asset" entry.
		if (GetDefaultMakeAssetType(Input.bIsSceneGraphEnabled) == EMakeAssetType::AssetSuffix)
		{
			Output.AddAssetRedirectorAliasFragment();
		}
	}

	bool InstancedReflection::OptionalParentRemapping(
		const FInstancedAssetReflectionInput& Input,
		const uLang::CUTF8String& DefaultQualifier,
		const uLang::CUTF8String& DefaultType,
		uLang::CUTF8String& OutInheritedType) const
	{
		OutInheritedType = uLang::CUTF8String("%s%s", *DefaultQualifier, *DefaultType);
		return false;
	}

	uLang::CUTF8String InstancedReflection::GetVerseAssetDeclaration(
		const FPropertyGeneratorInput& Input, 
		const FString& FullAssetPath, 
		const uLang::CUTF8String& FullAssetTypePath,
		const bool bRequiresInstantiation) const
	{
		// Ensure we follow all redirects as necessary when dealing with object paths to keep asset manifests deterministic
		FString ResolvedAssetPath = Verse::AssetReflection::GetResolvedObjectPathString(FSoftObjectPath(FullAssetPath));
		OutputCache::RecordRedirect(FullAssetPath, ResolvedAssetPath);

		uLang::CUTF8String OutDecl;
		if (Input.RootModule)
		{
			// Used as a property initialiser, so this is a value position.
			const FString ReferencingPath = FPaths::GetPath(Input.AssetData->PackageName.ToString());
			OutDecl = Input.RootModule->FindVerseAssetDecl(
				Input.AssetAccessLevel,
				Verse::AssetReflection::EAssetDeclKind::Value,
				ResolvedAssetPath,
				ReferencingPath);
			OutputCache::RecordDeclLookup(Input.AssetAccessLevel, Verse::AssetReflection::EAssetDeclKind::Value, ResolvedAssetPath, ReferencingPath, OutDecl);
		}

		if (OutDecl.IsFilled())
		{
			if (bRequiresInstantiation)
			{
				OutDecl = uLang::CUTF8String("%s{}", *OutDecl);
			}
		}
		else
		{
			OutDecl = uLang::CUTF8String("MakeAsset(%s, \"%s\")", *FullAssetTypePath, *FULangConversionUtils::FStringToULangStr(ResolvedAssetPath));
		}

		return OutDecl;
	}

	TArray<FPropertyConversion> InstancedReflection::GetAccessibleConversions(const FInstancedAssetReflectionInput& Input) const
	{
		TArray<FPropertyConversion> AvailableConversions;
		GetAvailableConversions(AvailableConversions);
		for (FPropertyConversion& Conversion : AvailableConversions)
		{
			Conversion.bIsAccessible = CanAccessAssetParameter(FULangConversionUtils::ULangStrToFString(Conversion.VerseType), Input.VerseUploadedAtFNVersion, &Input.AssetsConfig);
		}
		return AvailableConversions;
	}

	void InstancedReflection::ReflectInstancedAsset(FInstancedAssetReflectionOutput& Output, const FInstancedAssetReflectionInput& Input, 
		const FDefinition& Definition, const uLang::CUTF8String& ThisType, const uLang::CUTF8String& ThisModulePath, TArray<FPropertyConversion> AvailableConversions) const
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(verse::IPropertyReflection::InstancedReflection::ReflectInstanceAsset);

		uLang::CUTF8String GeneratedClassName = TCHAR_TO_UTF8(*Definition.Name);

		// <final> (no subtypes) and <final_super> (the designated super for a subtype) are mutually exclusive; a reflector
		// that sets both would emit an invalid class attribute list that only surfaces as a cryptic Verse digest error.
		ensureMsgf(!(IsVerseClassFinal() && IsVerseClassFinalSuper()),
			TEXT("Verse asset reflector for '%hs' sets both IsVerseClassFinal and IsVerseClassFinalSuper (mutually exclusive)."),
			GeneratedClassName.AsCString());

		if (AvailableConversions.IsEmpty())
		{
			return;
		}

		uLang::CUTF8String AssetName = FULangConversionUtils::FNameToULangStr(Input.Asset.Data.AssetName);
		const EAccessLevel AssetAccessLevel = Input.Asset.GetAccessLevel();
		uLang::CUTF8String ThisQualifier = ThisModulePath.IsEmpty() ? "" : uLang::CUTF8String("(%s:)", *ThisModulePath);
		
		uLang::CUTF8String InheritedType;
		bool bUsesParent = false;
		if (IsParentChildAssetMappingEnabled(Input.RootModule))
		{
			bUsesParent = OptionalParentRemapping(Input, ThisQualifier, ThisType, InheritedType);
		}

		const FPropertyGeneratorInput GeneratorInputs(
			&Input.Asset.Data, 
			Input.Asset.Type,
			AssetAccessLevel, 
			AvailableConversions, 
			Input.ReservedWords, 
			GeneratedClassName, 
			Input.RootModule, 
			Input.Indent,
			bUsesParent,
			Input.VerseUploadedAtFNVersion,
			Input.bIsSceneGraphAnimationEnabled);

		FPropertyGeneratorOutput VerseProperties(Output.Manifest, Output.DigestNotes);
		const bool bPropertiesGenerated = GetVersePropertiesFromObjectProperties(GeneratorInputs, VerseProperties) && Input.bDefsInClasses;

		// A non-parented class derives the asset default or a reflection-supplied override
		// Note: Must be called after GetVersePropertiesFromObjectProperties as that could adjust the BaseClassOverride
		if (!bUsesParent)
		{
			const uLang::CUTF8String& BaseType = VerseProperties.BaseClassOverride.IsFilled() ? VerseProperties.BaseClassOverride : ThisType;
			InheritedType = uLang::CUTF8String("%s%s", *ThisQualifier, *BaseType);
		}

		const Verse::FIndent ErrorMessageIndent = Input.Indent[1];
		const Verse::FIndent ParameterIndent = Input.Indent[2];
		const bool bHasBadIndentifiers = VerseProperties.ParametersBadIdentifier.Num() > 0;
		auto BadIdentifierErrorMessage = [&ErrorMessageIndent, &ParameterIndent, &bHasBadIndentifiers, &AssetName](uLang::CUTF8StringBuilder& ErrorReportStringBuilder, const TArray<uLang::CUTF8String>& ParametersBadIdentifier)
			{
				if(bHasBadIndentifiers)
				{
					ErrorReportStringBuilder.AppendFormat(" %sSome parameters from %s were skipped due to being an invalid identifier: \n", *ErrorMessageIndent, *AssetName);

					for (const uLang::CUTF8String& Parameter : ParametersBadIdentifier)
					{
						ErrorReportStringBuilder.AppendFormat(" %s'%s'\n", *ParameterIndent, *Parameter);
					}

					ErrorReportStringBuilder.Append("\n");
				}
			};

		const bool bHasDuplicatedParams = VerseProperties.ParametersDuplicated.Num() > 0;
		auto DuplicateErrorMessage = [&ErrorMessageIndent, &ParameterIndent, &bHasDuplicatedParams, &AssetName](uLang::CUTF8StringBuilder& ErrorReportStringBuilder, const TArray<uLang::CUTF8String>& ParametersDuplicated)
			{
				if(ParametersDuplicated.Num() > 0)
				{
					ErrorReportStringBuilder.AppendFormat(" %sSome parameters from %s were skipped due to having a name that is already used: \n", *ErrorMessageIndent, *AssetName);

					for (const uLang::CUTF8String& Parameter : ParametersDuplicated)
					{
						ErrorReportStringBuilder.AppendFormat(" %s'%s'\n", *ParameterIndent, *Parameter);
					}

					ErrorReportStringBuilder.Append("\n");
				}
			};

			uLang::CUTF8StringBuilder ClassStringBuilder;
			uLang::CUTF8String AssetAccessSpecifier = GetAccessSpecifier(AssetAccessLevel, *Input.PackageVersePath);

			// Print prefixes to the class
			for (const uLang::CUTF8String& PreFix : VerseProperties.PreFixes)
			{
				ClassStringBuilder.AppendFormat("%s\n", *PreFix);
			}

			uLang::CUTF8StringBuilder FullInheritanceString;
			FullInheritanceString.Append(*InheritedType);

			if (VerseProperties.InterfaceReferences.Num() > 0)
			{
				TArray<FVerseTypeReference> ClassInterfaces = VerseProperties.InterfaceReferences.Array();
				Algo::StableSortBy(
					ClassInterfaces,
					[](const FVerseTypeReference& V)
					{
						// Note needs conversion to FString to avoid dragging in uLang deps
						return FULangConversionUtils::ULangStrToFString(uLang::CUTF8String("%s,%s,%s", *V.TypeName, *V.TypePath, *V.TypePackage));
					}
				);

				for (const FVerseTypeReference& InterfaceReference : ClassInterfaces)
				{
					if (InterfaceReference.IsValid())
					{
						Output.DependencyPackages.Add(InterfaceReference.TypePackage);
						Output.UsingPaths.Add(InterfaceReference.TypePath);

						FullInheritanceString.AppendFormat(", (%s:)%s", *InterfaceReference.TypePath, *InterfaceReference.TypeName);
					}
				}
			}

			ClassStringBuilder.AppendFormat(
				"%s%s%s := class%s%s%s%s(%s):\n",
				*Input.Indent,
				*GeneratedClassName,
				*AssetAccessSpecifier,
				IsVerseClassFinal() ? "<final>" : "",
				IsVerseClassConcrete() ? "<concrete>" : "",
				*AssetAccessSpecifier,
				IsVerseClassFinalSuper() ? "<final_super>" : "",
				*FullInheritanceString
			);

			const uLang::CUTF8String ObjectPathString = FULangConversionUtils::FStringToULangStr(Input.Asset.GetObjectPathString());
			const uLang::CUTF8String AssetDependencyString = GetAssetDependencyString(ObjectPathString);
			if (AssetDependencyString.IsFilled())
			{
				ClassStringBuilder.AppendFormat("%s%s\n",
					*Input.Indent[1],
					*AssetDependencyString);
			}

			static const uLang::CUTF8String RawOverrideText = "<override>";
			TArray<uLang::CUTF8String> BadOverrides;
			if (bPropertiesGenerated)
			{
				// Check to see if we should enable getters & setters
				// This is predicated on an explicit opt-in, CanEnableGetterSetterPropertyReflection (console variable + epic_internal) or using interface properties.
				// Interface properties need to use <override> which doesn't allow on rep to this class, we use a setter to call into the class to handle the value change.
				const bool bGetterSetterEnabled =
					VerseProperties.bUseGetterSetterReflection ||
					CanEnableGetterSetterPropertyReflection(Input.RootModule) ||
					VerseProperties.ParametersFound.ContainsByPredicate([](const FVerseProperty& Entry) { return Entry.InterfaceReference.IsSet(); });

				for (const FVerseProperty& Entry : VerseProperties.ParametersFound)
				{
					uLang::CUTF8String PropertyAccessSpecifier = GetAccessSpecifier(Entry.AccessLevel, *Input.PackageVersePath);

					// A property may carry its own setter
					FPropertyConversion EntrySetterConversion(FString(), Entry.Type, Entry.Type, Entry.SetterCall);
					EntrySetterConversion.OptionalSubstrings = Entry.FieldInfo;
					EntrySetterConversion.bIsArray = Entry.bIsArray;
					EntrySetterConversion.bSetterTakesNotifyArg = Entry.bSetterTakesNotifyArg;

					FPropertyConversion* AvailableSetConversion = nullptr;
					if (Entry.bIsReplicated && Entry.bIsVar)
					{
						FPropertyConversion* MatchedConversion = nullptr;
						if (Entry.SetterCall.IsFilled())
						{
							MatchedConversion = &EntrySetterConversion;
						}
						else
						{
							MatchedConversion = AvailableConversions.FindByPredicate(
								[&Entry](FPropertyConversion& Conversion)
								{
									if (Conversion.FullPath == Entry.Type)
									{
										return Conversion.SetterCall.IsFilled();
									}
									return false;
								}
							);
						}

						// Arrays always use accessors (per-index/field operators); others only when getter/setter enabled
						if (MatchedConversion && (bGetterSetterEnabled || MatchedConversion->bIsArray))
						{
							AvailableSetConversion = MatchedConversion;
						}

						// Properties belonging to interfaces must have an available conversion as they use getters and setters
						if (bGetterSetterEnabled && Entry.InterfaceReference.IsSet() && !AvailableSetConversion)
						{
							const FVerseTypeReference& InterfaceReference = Entry.InterfaceReference.GetValue();
							Output.DigestNotes.AppendFormat(" %sInterface (%s) Parameter (%s) for (%s) did not have conversion operators and is therefore skipped\n", *ErrorMessageIndent, *InterfaceReference.TypeName, *Entry.Name, *AssetName);
							continue;
						}
					}

					uLang::CUTF8String FullQualifiedPropertyName;
					if (Entry.InterfaceReference.IsSet())
					{
						const FVerseTypeReference& InterfaceReference = Entry.InterfaceReference.GetValue();
						FullQualifiedPropertyName = uLang::CUTF8String("(%s/%s:)%s", *InterfaceReference.TypePath, *InterfaceReference.TypeName, *Entry.Name);
						PropertyAccessSpecifier = RawOverrideText;
					}
					else
					{
						FullQualifiedPropertyName = Entry.Name;
					}

					uLang::CUTF8String PropertySetGetDecl;
					if (AvailableSetConversion)
					{
						/**
						* We take the mangled name for the base property name at this point to use it for the reference the the internal version of the matching property. 
						* The reason for this is that the mangled name is a unique property name identifier for us to use on the UE side. It's so unique that adding "internal"
						* to the end of it for our internal name is the safest way to ensure we never have a name clash with a real property ending with "_Internal".
						* This internal property is never "unmangled", and would be useless if it was, hence this is safe to remain as a truly unique reference.
						*/
						const uLang::CUTF8String MangledName = FULangConversionUtils::FStringToULangStr(Verse::Names::VersePropToUEName(FULangConversionUtils::ULangStrToFString(FullQualifiedPropertyName)));

						//InternalProperty
						uLang::CUTF8String InternalDecl("%s__Internal", *MangledName);

						if (bUsesParent)
						{
							ClassStringBuilder.AppendFormat("%svar %s<override>:%s = %s\n",
								*Input.Indent[1],
								*InternalDecl,
								*Entry.Type,
								*Entry.Value);
						}
						else
						{
							if (!VerseProperties.bRequiresGetterSetterDependencies)
							{
								VerseProperties.bRequiresGetterSetterDependencies = true;
							}

							// <private> (not <epic_internal>) keeps the storage var + accessors out of the digest surface.
							const uLang::CUTF8String InternalAccess = VerseProperties.bEmitInternalStorageAsPrivate ? "private" : "epic_internal";

							// @editable/@display_name go on the storage var (only it has a backing FProperty); @display_name restores the
							// original name, as this var's own identifier is the mangled "<name>Internal". Mirrors mesh_component's CollidableInternal.
							if (VerseProperties.bEmitEditableOnInternalStorage && Entry.bIsEditable)
							{
								ClassStringBuilder.AppendFormat("%s@editable\n", *Input.Indent[1]);
								ClassStringBuilder.AppendFormat("%s@category(\"%s\")\n", *Input.Indent[1], *Entry.Category);
								ClassStringBuilder.AppendFormat("%s@display_name(\"%s\")\n", *Input.Indent[1], *Entry.Name);
								VerseProperties.bRequiresSimulationDependencies = true;
							}
							ClassStringBuilder.AppendFormat("%s@replicated(\"RepNotify=OnRep_%s%s\")\n", *Input.Indent[1], *InternalDecl, *Entry.AccessorRepNotifySuffix);
							ClassStringBuilder.AppendFormat("%svar %s<%s>:%s = %s\n",
								*Input.Indent[1],
								*InternalDecl,
								*InternalAccess,
								*Entry.Type,
								*Entry.Value);

							//Getter/Setter Decls
							uLang::CUTF8String SetterDecl("Set%s", *InternalDecl);
							uLang::CUTF8String GetterDecl("Get%s", *InternalDecl);

							const uLang::CUTF8String IndexArg = VerseAssetsReflection::MakeAccessorArgName("Index", InternalDecl);
							const uLang::CUTF8String ValueArg = VerseAssetsReflection::MakeAccessorArgName("NewValue", InternalDecl);
							const uLang::CUTF8String FieldArg = VerseAssetsReflection::MakeAccessorArgName("FieldName", InternalDecl);
							const uLang::CUTF8String FieldValueArg = VerseAssetsReflection::MakeAccessorArgName("NewFieldValue", InternalDecl);
							const uLang::CUTF8String ExistingValueArg = VerseAssetsReflection::MakeAccessorArgName("ExistingValue", InternalDecl);

							const uLang::CUTF8String& SourcePropertyName = Entry.SourcePropertyName.Get(Entry.Name);

							// Emits the native setter call
							auto AppendSetterCall =
								[&](const Verse::FIndent& Indent, const uLang::CUTF8String& ValueExpr, bool bNotify, bool bSpaceAfterComma)
								{
									if (AvailableSetConversion->bSetterTakesNotifyArg)
									{
										ClassStringBuilder.AppendFormat("%s%s(\"%s\", %s, %s)\n", *Indent, *AvailableSetConversion->SetterCall, *SourcePropertyName, *ValueExpr, bNotify ? "true" : "false");
									}
									else if (bSpaceAfterComma)
									{
										ClassStringBuilder.AppendFormat("%s%s(\"%s\", %s)\n", *Indent, *AvailableSetConversion->SetterCall, *SourcePropertyName, *ValueExpr);
									}
									else
									{
										ClassStringBuilder.AppendFormat("%s%s(\"%s\",%s)\n", *Indent, *AvailableSetConversion->SetterCall, *SourcePropertyName, *ValueExpr);
									}
								};

							const bool bRequiresSubstringReflection = AvailableSetConversion->OptionalSubstrings.IsValid();
							const bool bIsArrayConversion = AvailableSetConversion->bIsArray;
							const uLang::CUTF8String ElementType = Entry.Type.Replace("[]", "");

							//PropertySetters
							ClassStringBuilder.AppendFormat("%s%s<%s>(:accessor, %s:%s)<transacts>:void=\n", *Input.Indent[1], *SetterDecl, *InternalAccess, *ValueArg, *Entry.Type);
							ClassStringBuilder.AppendFormat("%sset %s = %s\n", *Input.Indent[2], *InternalDecl, *ValueArg);
							AppendSetterCall(Input.Indent[2], ValueArg, true, true);

							if (bRequiresSubstringReflection && !bIsArrayConversion)
							{
								ClassStringBuilder.AppendFormat("%s%s<%s>(:accessor, %s:[]char, %s:%s)<transacts>:void=\n", *Input.Indent[1], *SetterDecl, *InternalAccess, *FieldArg, *FieldValueArg, *AvailableSetConversion->OptionalSubstrings.Type);
								ClassStringBuilder.AppendFormat("%svar %s:%s = %s\n", *Input.Indent[2], *ValueArg, *Entry.Type, *InternalDecl);
								ClassStringBuilder.AppendFormat("%scase(%s):\n", *Input.Indent[2], *FieldArg);
								for (uLang::CUTF8String& Substring : AvailableSetConversion->OptionalSubstrings.Substrings)
								{
									ClassStringBuilder.AppendFormat("%s\"%s\" => set %s.%s = %s\n", *Input.Indent[3], *Substring, *ValueArg, *Substring, *FieldValueArg);
								}
								/*default*/	ClassStringBuilder.AppendFormat("%s_ =>\n", *Input.Indent[3]);

								ClassStringBuilder.AppendFormat("%sset %s = %s\n", *Input.Indent[2], *InternalDecl, *ValueArg);
								AppendSetterCall(Input.Indent[2], ValueArg, true, true);
							}

							//PropertyGetters
							ClassStringBuilder.AppendFormat("%s%s<%s>(:accessor)<transacts>:%s=\n", *Input.Indent[1], *GetterDecl, *InternalAccess, *Entry.Type);
							ClassStringBuilder.AppendFormat("%s%s\n", *Input.Indent[2], *InternalDecl);

							if (bRequiresSubstringReflection && !bIsArrayConversion)
							{
								//A default substring return value MUST be specified.
								ClassStringBuilder.AppendFormat("%s%s<%s>(:accessor, %s:[]char)<transacts>:%s=\n", *Input.Indent[1], *GetterDecl, *InternalAccess, *FieldArg, *AvailableSetConversion->OptionalSubstrings.Type);
								ClassStringBuilder.AppendFormat("%svar %s:%s = %s\n", *Input.Indent[2], *ExistingValueArg, *Entry.Type, *InternalDecl);
								ClassStringBuilder.AppendFormat("%scase(%s):\n", *Input.Indent[2], *FieldArg);
								for (uLang::CUTF8String& Substring : AvailableSetConversion->OptionalSubstrings.Substrings)
								{
									ClassStringBuilder.AppendFormat("%s\"%s\" => return %s.%s\n", *Input.Indent[3], *Substring, *ExistingValueArg, *Substring);
								}
								/*default*/	ClassStringBuilder.AppendFormat("%s_ => return %s\n", *Input.Indent[3], *AvailableSetConversion->OptionalSubstrings.DefaultReturnValue);
							}

							// Array element (and element-field) accessors
							if (bIsArrayConversion)
							{
								ClassStringBuilder.AppendFormat("%s%s<%s>(:accessor, %s:int)<decides><transacts>:%s=\n", *Input.Indent[1], *GetterDecl, *InternalAccess, *IndexArg, *ElementType);
								ClassStringBuilder.AppendFormat("%s%s[%s]\n", *Input.Indent[2], *InternalDecl, *IndexArg);

								ClassStringBuilder.AppendFormat("%s%s<%s>(:accessor, %s:int, %s:%s)<decides><transacts>:void=\n", *Input.Indent[1], *SetterDecl, *InternalAccess, *IndexArg, *ValueArg, *ElementType);
								ClassStringBuilder.AppendFormat("%sset %s[%s] = %s\n", *Input.Indent[2], *InternalDecl, *IndexArg, *ValueArg);
								AppendSetterCall(Input.Indent[2], InternalDecl, true, true);

								if (bRequiresSubstringReflection)
								{
									ClassStringBuilder.AppendFormat("%s%s<%s>(:accessor, %s:int, %s:[]char)<decides><transacts>:%s=\n", *Input.Indent[1], *GetterDecl, *InternalAccess, *IndexArg, *FieldArg, *AvailableSetConversion->OptionalSubstrings.Type);
									ClassStringBuilder.AppendFormat("%svar %s:%s = %s[%s]\n", *Input.Indent[2], *ExistingValueArg, *ElementType, *InternalDecl, *IndexArg);
									ClassStringBuilder.AppendFormat("%scase(%s):\n", *Input.Indent[2], *FieldArg);
									for (uLang::CUTF8String& Substring : AvailableSetConversion->OptionalSubstrings.Substrings)
									{
										ClassStringBuilder.AppendFormat("%s\"%s\" => return %s.%s\n", *Input.Indent[3], *Substring, *ExistingValueArg, *Substring);
									}
									ClassStringBuilder.AppendFormat("%s_ => return %s\n", *Input.Indent[3], *AvailableSetConversion->OptionalSubstrings.DefaultReturnValue);

									ClassStringBuilder.AppendFormat("%s%s<%s>(:accessor, %s:int, %s:[]char, %s:%s)<decides><transacts>:void=\n", *Input.Indent[1], *SetterDecl, *InternalAccess, *IndexArg, *FieldArg, *FieldValueArg, *AvailableSetConversion->OptionalSubstrings.Type);
									ClassStringBuilder.AppendFormat("%svar %s:%s = %s[%s]\n", *Input.Indent[2], *ValueArg, *ElementType, *InternalDecl, *IndexArg);
									ClassStringBuilder.AppendFormat("%scase(%s):\n", *Input.Indent[2], *FieldArg);
									for (uLang::CUTF8String& Substring : AvailableSetConversion->OptionalSubstrings.Substrings)
									{
										ClassStringBuilder.AppendFormat("%s\"%s\" => set %s.%s = %s\n", *Input.Indent[3], *Substring, *ValueArg, *Substring, *FieldValueArg);
									}
									ClassStringBuilder.AppendFormat("%s_ =>\n", *Input.Indent[3]);
									ClassStringBuilder.AppendFormat("%sset %s[%s] = %s\n", *Input.Indent[2], *InternalDecl, *IndexArg, *ValueArg);
									AppendSetterCall(Input.Indent[2], InternalDecl, true, true);
								}
							}

							//InternalOnRep
							ClassStringBuilder.AppendFormat("%sOnRep_%s%s<%s>()<transacts>:void=\n", *Input.Indent[1], *InternalDecl, *Entry.AccessorRepNotifySuffix, *InternalAccess);
							AppendSetterCall(Input.Indent[2], InternalDecl, false, false);

							//Update the SetGetDecl for the property write
							PropertySetGetDecl = uLang::CUTF8String("<getter(%s)><setter(%s)>", *GetterDecl, *SetterDecl);
						}
					}
					else
					{
						if (bUsesParent)
						{
							if (Entry.bIsOverride)
							{
								//If override, we only use the override keyword
								PropertyAccessSpecifier = RawOverrideText;
							}
							else
							{
								/**
								* Expected to be unreachable.  A class that does not inherit declares every parameter, and the ancestor walk
								* always ends at one of those.  Reaching here means either the ancestor set was computed wrongly (an internal
								* bug), or the child's parameter identities genuinely differ from its ancestors' (for example, a remapped
								* layer stack changes associations, which could theoretically change how the duplicate-name cull resolves).
								* Reported rather than dropped, to avoid the parameter being quietly missing, while allowing investigation.
								* Internal bugs if they occurred would surface as duplicate member compile errors.
								*/
								BadOverrides.Add(Entry.Name);
							}
						}
					}

					//Add a comment highlighting the (sanitized) default value so the user can see it rather than "external"
					uLang::CUTF8String DefaultValueStr = Entry.Value.Replace("MakeAsset", "").Replace("(", "").Replace(")", "");
					//This will not print unless immediately before a public variable, 
					//but we can't override getter/setter variables directly, so this needs addressing somehow.
					//For MICs we always want this written out as a note to the user for what values are overridden
					ClassStringBuilder.AppendFormat("%s# %s Default Value = %s\n",
						*Input.Indent[1],
						*Entry.Name,
						*DefaultValueStr);

					/**
					* For getters and setters we override the internal value instead due to the nature of how these work.
					* So we should never write out the base property a second time.
					*/
					if (!(AvailableSetConversion && bUsesParent))
					{
						// Skip when the reflector emitted @editable on the storage var above - it'd be inert on this external{} var (no FProperty).
						const bool bEditableEmittedOnStorage = VerseProperties.bEmitEditableOnInternalStorage && AvailableSetConversion != nullptr;
						if (Entry.bIsEditable && !bEditableEmittedOnStorage)
						{
							ClassStringBuilder.AppendFormat("%s@editable\n", *Input.Indent[1]);
							ClassStringBuilder.AppendFormat("%s@category(\"%s\")\n",
								*Input.Indent[1],
								*Entry.Category);

							VerseProperties.bRequiresSimulationDependencies = true;
						}
						// An override inherits deprecation from the definition it overrides, so the marker goes on the base declaration only.
						if (Entry.bIsDeprecated && PropertyAccessSpecifier != RawOverrideText)
						{
							ClassStringBuilder.AppendFormat("%s@deprecated\n", *Input.Indent[1]);
						}

						if (Entry.bIsExperimental)
						{
							ClassStringBuilder.AppendFormat("%s@experimental\n", *Input.Indent[1]);
						}

						if (Entry.bIsAvailable)
						{
							ClassStringBuilder.AppendFormat("%s@available{MinUploadedAtFNVersion := %s}\n", *Input.Indent[1], *Entry.Available);

							VerseProperties.bRequiresAvailableAttributeDependencies = true; 
						}

						if (!AvailableSetConversion && Entry.bIsReplicated && !Entry.InterfaceReference.IsSet())
						{
							uLang::CUTF8String RepNotifyString;
							if (Entry.bHasRepNotify)
							{
								RepNotifyString = VerseProperties.GroupedRepNotifyMethod.IsFilled() ? uLang::CUTF8String("GroupedRepNotify=%s", *VerseProperties.GroupedRepNotifyMethod) : uLang::CUTF8String("RepNotify=___PropertyInterface_On_%s_Changed", *Entry.Name);
							}
							ClassStringBuilder.AppendFormat("%s@replicated(\"%s\")\n", *Input.Indent[1], *RepNotifyString);
						}

						const uLang::CUTF8String VarStr = Entry.bIsVar ? "var " : "";
						const uLang::CUTF8String FinalStr = Entry.bIsFinal ? "<final>" : "";
						ClassStringBuilder.AppendFormat(
							"%s%s%s%s%s%s:%s = %s\n",
							*Input.Indent[1],
							*VarStr,
							*FullQualifiedPropertyName,
							*PropertyAccessSpecifier,
							*FinalStr,
							*PropertySetGetDecl,
							*Entry.Type,
							PropertySetGetDecl.IsFilled() ? "external{}" : *Entry.Value
						);
					}
				}
			}
			
			// Emit class-body blocks after all fields.
			for (const uLang::CUTF8String& Block : VerseProperties.ClassBodyBlocks)
			{
				ClassStringBuilder.Append(Block);
			}

			if (bHasBadIndentifiers || bHasDuplicatedParams)
			{
				// Write out to digest notes if we can't append to class definition
				uLang::CUTF8StringBuilder ErrorReportStringBuilder;

				ErrorReportStringBuilder.AppendFormat("\n%s<#> %s contain properties that were not reflected.\n", *Input.Indent, *GeneratedClassName);
				BadIdentifierErrorMessage(ErrorReportStringBuilder, VerseProperties.ParametersBadIdentifier);
				DuplicateErrorMessage(ErrorReportStringBuilder, VerseProperties.ParametersDuplicated);

				Output.DigestNotes.Append(ErrorReportStringBuilder);
			}

			/**
			* Kept out of the block above: unlike bad identifiers and duplicates, these parameters *were* reflected,
			* just declared rather than inherited.  This list is expected to stay empty - see above where it is filled.
			*/
			if (!BadOverrides.IsEmpty())
			{
				uLang::CUTF8StringBuilder UnexpectedOverrideStringBuilder;

				UnexpectedOverrideStringBuilder.AppendFormat("\n%s<#> %s declared these reflected properties instead of inheriting from its parent class:\n", *Input.Indent, *GeneratedClassName);
				for (const uLang::CUTF8String& Parameter : BadOverrides)
				{
					UnexpectedOverrideStringBuilder.AppendFormat(" %s'%s'\n", *ParameterIndent, *Parameter);
				}
				UnexpectedOverrideStringBuilder.Append("\n");

				Output.DigestNotes.Append(UnexpectedOverrideStringBuilder);
			}

			Output.Manifest.Append(ClassStringBuilder);
			AddRequiredDependencies(VerseProperties, Output);
	}

	void InstancedReflection::QueryInstancedAsset(FInstancedAssetQueryOutput& Output, const FInstancedAssetQueryInput& Input) const
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(verse::IPropertyReflection::InstancedReflection::QueryInstancedAsset);

		FTypeRemap OptionalTypeRemapper;
		OptionalTypeRemapping(Input, OptionalTypeRemapper);

		const bool bSkipOptionalTypeRemapping = OptionalTypeRemapper.InheritedAssetType.IsEmpty();

		uLang::CUTF8String PublifiedClassName = FULangConversionUtils::TCharToULangStr(Input.Asset.Type.PublifiedClassDesc.VerseScopeName);
		uLang::CUTF8String ThisType = bSkipOptionalTypeRemapping ? PublifiedClassName : OptionalTypeRemapper.InheritedAssetType;
		uLang::CUTF8String ThisModulePath = bSkipOptionalTypeRemapping ? FULangConversionUtils::TCharToULangStr(Input.Asset.Type.PublifiedClassDesc.VerseModulePath) : "";
		uLang::CUTF8String AssetName = FULangConversionUtils::FNameToULangStr(Input.Asset.Data.AssetName);
		uLang::CUTF8String GeneratedClassName = AssetName;
		if (!Input.bIsSceneGraphEnabled)
		{
			GeneratedClassName = uLang::CUTF8String("%s_%s", *GeneratedClassName, OptionalTypeRemapper.bUseOverrideForName ? *ThisType : *PublifiedClassName);
		}

		if (bEnableVersePropertyReflection && IsReflectionEnabledForAssetClass())
		{
			Output.AddFragment(
				FDefinition{ .Name = FULangConversionUtils::ULangStrToFString(GeneratedClassName), .AccessLevel = Input.Asset.GetAccessLevel() },
				[this, ThisType, ThisModulePath](FInstancedAssetReflectionOutput& Output, const FInstancedAssetReflectionInput& Input) {
					check(Input.Definitions.Num() == 1);
					const FDefinition& Definition = Input.Definitions[0];
					TArray<FPropertyConversion> AvailableConversions = GetAccessibleConversions(Input);
					OutputCache::FReflectionCacheController* Cache = GetReflectionCache();
					if (!Cache)
					{
						ReflectInstancedAsset(Output, Input, Definition, ThisType, ThisModulePath, MoveTemp(AvailableConversions));
						return;
					}
					const uint64 ClassInputHash = OutputCache::HashClassInput(ThisType, ThisModulePath, AvailableConversions);
					// A hit skips the reflector's compile checks by design; see ReflectFragment.
					Cache->ReflectFragment(Input, Output,
						[this, &Input, &Definition, &ThisType, &ThisModulePath, &AvailableConversions](FInstancedAssetReflectionOutput& FragmentOutput)
						{
							ReflectInstancedAsset(FragmentOutput, Input, Definition, ThisType, ThisModulePath, AvailableConversions);
							// A property result that can't be cached is reported by GetVersePropertiesFromObjectProperties.
							return EReflectionResult::Properties;
						},
						ClassInputHash);
				});

			if (BeginAssetQuery(Input))
			{
				Output.PreloadAsset(Input.Asset.Data);
			}
			else if (bPreloadAsset)
			{
				const bool bCookRequested = Output.RequestCook(Input.Asset.Data);
				if (!bCookRequested && bLoadCacheHitsForCook && IsRunningCookCommandlet())
				{
					// A cache hit skips the preload; outside a DLC plugin cook, start loading so the asset cooks as a startup package.
					// Not waited on: the cook flushes loads before collecting startup packages.
					const FString PackageName = Input.Asset.Data.PackageName.ToString();
					if (!FindPackage(nullptr, *PackageName))
					{
						LoadPackageAsync(PackageName);
					}
				}
			}
		}

		Output.AddMakeAssetFragment(Input, GetDefaultMakeAssetType(Input.bIsSceneGraphEnabled));
	}
#endif //WITH_VERSE_COMPILER
} //IPropertyReflection

} //verse

