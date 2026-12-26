// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VerseAssetTypes.h"

#if WITH_VERSE_COMPILER || defined(__INTELLISENSE__)
#include "AutoRTFM/Defines.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Interfaces/IPluginManager.h"
#include "ISolarisModule.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/Crc.h"
#include "IVerseNativeModule.h"
#include "Misc/PackageName.h"
#include "VerseIterationScope.h"
#include "SolarisCVars.h"
#include "SolarisIde.h"
#include "SolarisLogging.h"
#include "SolarisRuntime.h"
#include "SolarisSettings.h"
#include "SolarisStringKey.h"
#include "String/ParseTokens.h"
#include "VerseVM/VVMCVars.h"
#include "VerseVM/VVMNames.h"
#include "VerseVM/VVMPackageName.h"
#include "VerseAsset.h"
#include "VerseAssetsConfig.h"
#include "VerseDigest.h"
#include "VerseInteropTypes.h"
#include "VerseScope.h"
#include "UObject/Package.h"
#include "uLang/Common/Algo/Cases.h"
#include "uLang/Parser/ReservedSymbols.h"
#include "uLang/SourceProject/UploadedAtFNVersion.h"
#include "ULangUEUtils.h"
#include "VerseAssetCookRequests.h"

// DDC includes
#if WITH_EDITORONLY_DATA
#include "DerivedDataCache.h"
#include "DerivedDataCacheKey.h"
#include "DerivedDataCacheKeyBuilder.h"
#include "DerivedDataRequestOwner.h"
#include "DerivedDataRequestTypes.h"
#include "DerivedDataValue.h"
#include "Hash/Blake3.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#endif

bool bEnableVerseAssetReflectionDDC = false;
FAutoConsoleVariableRef CVarEnableVerseAssetReflectionDDC(
	TEXT("Valkyrie.EnableVerseAssetReflectionDDC"),
	bEnableVerseAssetReflectionDDC,
	TEXT("Store Asset Reflection Results in DDC")
);

int32 GEnableVerseRelativeAssetRemapping = 2;
FAutoConsoleVariableRef CVarEnableVerseRelativeAssetRemapping(
	TEXT("Valkyrie.EnableVerseRelativeAssetRemapping"),
	GEnableVerseRelativeAssetRemapping,
	TEXT("Reflect known digest assets when referenced by other assets instead of using MakeAsset\n")
	TEXT("0 = Disabled\n")
	TEXT("1 = Enabled when CanHackPublicAccess is true\n")
	TEXT("2 = Enabled when upload version is 43.00 or later")
);

int32 GEnableVerseExternalParentReflection = 2;
FAutoConsoleVariableRef CVarEnableVerseExternalParentReflection(
	TEXT("Valkyrie.EnableVerseExternalParentReflection"),
	GEnableVerseExternalParentReflection,
	TEXT("Copy the parent of a material instance that lives under another mount point into the asset manifest, so the instance inherits\n")
	TEXT("from the copy and only declares its overrides. Epic-internal projects copy from any mount point, other projects from Epic content.\n")
	TEXT("Off while asset reflection DDC is enabled.\n")
	TEXT("0 = Disabled\n")
	TEXT("1 = Enabled\n")
	TEXT("2 = Enabled when upload version is 44.00 or later")
);

// A word reserved only from a later Verse version still compiles as a definition name (with a warning).
AUTORTFM_DISABLE static uLang::TSet<uLang::CUTF8String> GetDefinitionReservedWords(const uint32 VerseVersion, const uint32 UploadedAtFNVersion)
{
	uLang::TSet<uLang::CUTF8String> Result = uLang::GetReservedSymbols(VerseVersion, UploadedAtFNVersion);
#define VISIT_RESERVED_SYMBOL(Name, Symbol, Reservation, SymbolVerseVersion, SymbolFNVersion) \
	if (uLang::GetReservationForSymbol(uLang::EReservedSymbol::Name, VerseVersion, UploadedAtFNVersion) == uLang::EIsReservedSymbolResult::ReservedFuture) \
	{ \
		Result.Remove(uLang::CUTF8String(reinterpret_cast<const char*>(Symbol))); \
	}
	VERSE_ENUMERATE_RESERVED_SYMBOLS(VISIT_RESERVED_SYMBOL)
#undef VISIT_RESERVED_SYMBOL
	return Result;
}

// The asset name alone doesn't cover what an asset emits: an entity prefab is checked as `<Name>_asset` but also defines a class
// named `<Name>`.  Each definition name has to be usable, or the asset digest package fails to compile.
static bool HasValidDefinitionNames(const Verse::AssetReflection::FModuleAsset& Asset, const uLang::TSet<uLang::CUTF8String>& ReservedWords)
{
	for (const Verse::AssetReflection::FDefinition& Definition : Asset.Definitions)
	{
		if (!Definition.Name.IsEmpty()
			&& (!UE::Core::FVersePath::IsValidIdent(*Definition.Name) || ReservedWords.Contains(FULangConversionUtils::FStringToULangStr(Definition.Name))))
		{
			return false;
		}
	}
	return true;
}

void Verse::AssetReflection::FModule::AddAsset(TArray<FString>& PathParts, FModuleAsset&& Asset)
{
	// Store asset info in the module that it belongs to
	FString ObjectPath = Asset.Asset.Data.GetObjectPathString();
	PathParts.Reset();
	ObjectPath.ParseIntoArray(PathParts, TEXT("/"));

	// Note: Index starts at 1 (to skip mount point), and omits last part (the file name)
	FRootModule* RootModule = static_cast<FRootModule*>(this);
	ensure(RootModule);

	// The module tree omits the mount point, so assets under another mount point would collide with same-named paths here
	if (!ensureMsgf(!PathParts.IsEmpty() && PathParts[0] == RootModule->MountPoint, TEXT("Asset `%s` is not under the root module's mount point `%s`; it will not be reflected."), *ObjectPath, *RootModule->MountPoint))
	{
		return;
	}

	FString AssetName = Asset.Asset.GetAssetName();

	FModule* Module = RootModule;
	Module->bIsValid = true;
	FString CurrentPath;
	for (int32 Index = 1; Index < PathParts.Num() - 1; ++Index)
	{
		FModule* ParentModule = Module;
		Module = ParentModule->Submodules.Find(PathParts[Index]);
		if (!Module)
		{
			//If a new submodule is added, invalidate any asset with the same name if it exists.
			if (FModuleAsset* ExistingAsset = ParentModule->Assets.Find(PathParts[Index]))
			{
				ExistingAsset->ValidationState = EAssetValidationState::ConflictingModules;
			}

			Module = &ParentModule->Submodules.Add(PathParts[Index], FModule(RootModule));
			Module->ParentPath = CurrentPath;
		}

		//Fill out the details of the Submodule if not already present and validate module and asset for this module
		CurrentPath = Module->ParentPath.IsEmpty() ? PathParts[Index] : FString::Printf(TEXT("%s.%s"), *CurrentPath, *PathParts[Index]);
		if (Module->Name.IsEmpty())
		{
			Module->Name = PathParts[Index];

			// Validate any new module paths for each added asset.
			const uLang::CUTF8String Utf8PathName = FULangConversionUtils::FStringToULangStr(Module->Name);
			Module->bIsValid = ParentModule->bIsValid
						&& uLang::CSourceFileProject::IsValidModuleName(Utf8PathName)
						&& !RootModule->ReservedWords.Contains(Utf8PathName);		
		}
	}

	//If we have reached this point without invalidating the asset, check the remaining validation paths for the asset, but mark valid if passed.
	if (!Module->bIsValid)
	{
		Asset.ValidationState = EAssetValidationState::InvalidModulePaths;
	}
	else if (!UE::Core::FVersePath::IsValidIdent(*AssetName) || RootModule->ReservedWords.Contains(FULangConversionUtils::FStringToULangStr(AssetName)))
	{
		Asset.ValidationState = EAssetValidationState::InvalidIdentifiers;
	}
	else if(Module->Submodules.Contains(AssetName))
	{
		Asset.ValidationState = EAssetValidationState::ConflictingModules;
	}
	// Checked after the duplicate name check, so a rejected asset can't replace a valid one with the same name
	else if (!Module->Assets.Contains(AssetName) && !HasValidDefinitionNames(Asset, RootModule->DefinitionReservedWords))
	{
		Asset.ValidationState = EAssetValidationState::InvalidIdentifiers;
	}
	else if (Module->Assets.Contains(AssetName) || !Module->ValidateAsset(Asset))
	{
		Asset.ValidationState = EAssetValidationState::Duplicate;
		Module->DuplicateAssets.Add(Asset);
		return;
	}
	else
	{
		Asset.ValidationState = EAssetValidationState::Valid;
	}	

	Module->Assets.Emplace(MoveTemp(AssetName), Asset);

	//Dependencies are stored at this point
	RootModule->UsingPaths.Add(FULangConversionUtils::TCharToULangStr(Asset.Asset.Type.ClassDesc.VerseModulePath));
	RootModule->DependencyPackages.Add(FULangConversionUtils::TCharToULangStr(Asset.Asset.Type.ClassDesc.VersePackageName));
}

bool Verse::AssetReflection::FModule::ValidateAsset(const FModuleAsset& Asset)
{
	bool bDuplicatesFound = false;
	FString AssetName = Asset.Asset.GetAssetName();
	for (const Verse::AssetReflection::FDefinition& Definition : Asset.Definitions)
	{
		if (!Definition.Name.IsEmpty())
		{
			FName* DefiningAsset = Definitions.Find(Definition.Name);
			if (DefiningAsset != nullptr)
			{
				Notes.Emplace(FString::Printf(TEXT("The definition '%s' in asset '%s' could not be generated because asset '%s' is already generating that name."),
					*Definition.Name, *AssetName, *DefiningAsset->ToString()));
				bDuplicatesFound = true;
			}
		}
	}

	if (!bDuplicatesFound)
	{
		for (const Verse::AssetReflection::FDefinition& Definition : Asset.Definitions)
		{
			if (!Definition.Name.IsEmpty())
			{
				Definitions.Emplace(Definition.Name, AssetName);
			}
		}
	}
	return !bDuplicatesFound;
}

void Verse::AssetReflection::FRootModule::AddExternalParentAssets(const FString& ModuleName, TArray<FModuleAsset>&& ExternalParents)
{
	const uLang::CUTF8String Utf8ModuleName = FULangConversionUtils::FStringToULangStr(ModuleName);
	if (!uLang::CSourceFileProject::IsValidModuleName(Utf8ModuleName) || ReservedWords.Contains(Utf8ModuleName)
		|| Submodules.Contains(ModuleName) || Assets.Contains(ModuleName) || Definitions.Contains(ModuleName))
	{
		return;
	}

	FModule Module(this);
	Module.Name = ModuleName;
	Module.bIsValid = true;
	// Added after ComputeAccessLevel() ran, so this holds: children in sibling modules can only reach the copies through a <public> module
	Module.AccessLevel = EAccessLevel::Public;
	const FString ModuleFolder = FString::Printf(TEXT("/%s/%s"), *MountPoint, *ModuleName);
	for (FModuleAsset& ExternalParent : ExternalParents)
	{
		FString AssetName = ExternalParent.Asset.GetAssetName();
		if (!UE::Core::FVersePath::IsValidIdent(*AssetName) || ReservedWords.Contains(FULangConversionUtils::FStringToULangStr(AssetName))
			|| !HasValidDefinitionNames(ExternalParent, DefinitionReservedWords) || Module.Assets.Contains(AssetName) || !Module.ValidateAsset(ExternalParent))
		{
			continue;
		}

		ExternalParent.ValidationState = EAssetValidationState::Valid;
		ExternalParentFolders.Add(ExternalParent.Asset.Data.PackageName, ModuleFolder);
		UsingPaths.Add(FULangConversionUtils::TCharToULangStr(ExternalParent.Asset.Type.ClassDesc.VerseModulePath));
		DependencyPackages.Add(FULangConversionUtils::TCharToULangStr(ExternalParent.Asset.Type.ClassDesc.VersePackageName));
		Module.Assets.Emplace(MoveTemp(AssetName), MoveTemp(ExternalParent));
	}

	if (!Module.Assets.IsEmpty())
	{
		Submodules.Add(ModuleName, MoveTemp(Module));
	}
}

void Verse::AssetReflection::FModule::ComputeAccessLevel()
{
	using namespace Verse::AssetReflection;

	// We are not propagating the module access to the parent module due to conflicts that might happen 
	// with existing definitions. Also, with the new support of <epic_internal>, we can't start marking 
	// the containing module as <epic_internal> or <public> due to possible conflicts with existing content.
	//
	// Pending a refactor of how module definitions work and/or how asset reflection code gen is done,
	// a workaround exists.
	//
	// For example, if there exists an <epic_internal> or <public> asset in the following nested modules
	// (Module1, Module2, Module3), Module1 and Module2 will not be marked as <public> making the asset
	// inaccessible.  In order to work around this issue, the following code can be introduced into a verse 
	// file in the same plugin/project containing the reflected assets.
	// 
	// # Module Access
	// OtherModule<public> := module {}
	// Module1<public> := module:
	//     Module2<public> := module:
	//         Module3<public> := module {}
	//
	// NOTE: Some more testing will be required to verify this will work in a plugin.  This technique is
	// already being used in internal projects.
	for (TPair<FString, FModule>& Kvp : Submodules)
	{
		Kvp.Value.ComputeAccessLevel();
	}
	
	bool bHackPublicAccessLevel = false;
	// NOTE: (yiliang.siew) This is a HACK to make modules always have their assets reflected as `<public>` into the asset manifest. For more context, see: CORO-9291.
	if (const FRootModule* RootModule = GetRootModule(); ensureMsgf(RootModule, TEXT("Unable to determine the root module for the current module: %s; the access level computed might be inaccurate!"), *Name))
	{
		if (RootModule->CanHackPublicAccess())
		{
			AccessLevel = EAccessLevel::Public;
			bHackPublicAccessLevel = true;
		}
	}
	
	if (!bHackPublicAccessLevel)
	{
		// Compute my access level
		AccessLevel = GetRequiredDefinitionAccessLevel();
	}
}

Verse::AssetReflection::EAccessLevel Verse::AssetReflection::FModule::GetRequiredDefinitionAccessLevel() const
{
	//Default to EpicInternal to ensure we lock module access unless an asset is explicitly allowed here
	EAccessLevel Access = EAccessLevel::EpicInternal;

	for (const auto& [AssetName, ModuleAsset] : Assets)
	{
		const EAccessLevel CurrentAssetLevel = ModuleAsset.Asset.GetAccessLevel();
		
		if (CurrentAssetLevel < Access)
		{
			Access = CurrentAssetLevel;

			// If we hit public, that's the most exposed access level and we can early out.
			if (Access == EAccessLevel::Public)
			{
				break;
			}
		}
	}

	return Access;
}

bool CompareAccessLevels(Verse::AssetReflection::EAccessLevel RequiredLevel, Verse::AssetReflection::EAccessLevel CurrentLevel)
{
	if (CurrentLevel == Verse::AssetReflection::EAccessLevel::Inherit
		|| RequiredLevel == Verse::AssetReflection::EAccessLevel::Inherit)
	{
		//Currently can't support inherited access levels for comparison due to lack of context outside of specified requirement
		return false;
	}

	return CurrentLevel <= RequiredLevel;
}

bool Verse::AssetReflection::FModule::CheckModuleAccessLevel(EAccessLevel RequiredLevel) const
{
	return CompareAccessLevels(RequiredLevel, AccessLevel);
}

bool Verse::AssetReflection::FModule::IsRootModule() const
{
	return (const FModule*)GetRootModule() == this;
}

const uLang::CUTF8String Verse::AssetReflection::FRootModule::FindVerseAssetDecl(const EAccessLevel& RequiredAccessLevel, EAssetDeclKind Kind, const FString& FolderPath, const FString& AssetName, const FString& ReferencingFolderPath) const
{
	uLang::CUTF8String Decl;
	if (!IsRelativeAssetRemappingEnabled())
	{
		//Modules must be accessible to reference known asset types
		return Decl;
	}

	if (!bIsValid || FolderPath.IsEmpty() || AssetName.IsEmpty())
	{
		return Decl;
	}

	/**
	* Value references are deliberately not remapped yet.  A class body initializer that names another asset's data definition
	* requires that definition to already have been emitted, but assets are written in arbitrary module-tree order with no regard
	* for reference dependencies, producing the error "Can't access a data definition's value from a preceding expression").  The
	* fallback MakeAsset takes a path string and carries no such dependency.  Lifting this restriction could involve a prepass to
	* establish an emission order, and only remap a reference when its target is ordered earlier.
	*/
	if (Kind == EAssetDeclKind::Value)
	{
		return Decl;
	}

	if (GEnableVerseRelativeAssetRemapping != 2 && !CheckModuleAccessLevel(RequiredAccessLevel))
	{
		return Decl;
	}

	/**
	* Resolve the referencing asset's own module chain up front.  Every module in that chain either is, or encloses, the
	* module the reference will be written from, so it is already in scope and needs no access specifier to be named.  A
	* module off that chain is entered from a sibling branch, and one that renders bare cannot be entered that way - the
	* generated Verse fails with "Invalid access of <access> class constructor `X` from class `Y`".  If the referencing
	* path does not resolve, the chain stays empty and every module is treated as cross-branch - the strict, fail-safe case,
	* which is also what an empty ReferencingFolderPath gives.
	*/
	TSet<const FModule*> ReferencingChain;
	if (!ReferencingFolderPath.IsEmpty())
	{
		TArray<FString> ReferencingParts;
		ReferencingFolderPath.ParseIntoArray(ReferencingParts, TEXT("/"));

		if (!ReferencingParts.IsEmpty() && ReferencingParts[0] == MountPoint)
		{
			const FModule* ReferencingModule = this;
			ReferencingChain.Add(ReferencingModule);
			for (int32 Index = 1; Index < ReferencingParts.Num(); ++Index)
			{
				ReferencingModule = ReferencingModule->Submodules.Find(ReferencingParts[Index]);
				if (!ReferencingModule)
				{
					break;
				}
				ReferencingChain.Add(ReferencingModule);
			}
		}
	}

	TArray<FString> PathParts;
	FolderPath.ParseIntoArray(PathParts, TEXT("/"));

	// The module walk below skips the mount point, so check it here.  Cross-package inheritance isn't supported for asset reflection.
	if (PathParts.IsEmpty() || PathParts[0] != MountPoint)
	{
		return Decl;
	}

	//First ensure that the object path maps to a valid module path
	const FModule* CurrentModule = this;
	for (int32 Index = 1; Index < PathParts.Num(); ++Index)
	{
		if (const FModule* Submodule = CurrentModule->Submodules.Find(PathParts[Index]))
		{
			CurrentModule = Submodule;
		}
		else
		{
			//Early out as path is not present.
			return Decl;
		}

		if (!CurrentModule->bIsValid)
		{
			return Decl;
		}


		/**
		* Modules in the referencing asset's own chain (which are implicitly already in scope) and public modules may be traversed.
		* Modules without a specifier normally inherit from the most permissible contained asset, but empty modules with no specifier
		* default to epic internal access, making them impossible to traverse.  Modules can't be given <scoped> specifiers to solve
		* this (in FKnownAssetTypesImpl::ReflectAssetsForModule below), which could theoretically broaden accessibility, as it can
		* conflict with partial definitions in the project's _exports.verse, leading to the compile error "Attributes of partial
		* module definition differ from attributes of related other partial definition.(3623)".  A workaround for creators is
		* to manually set empty intermediate path modules to public, but some sort of fundamental architectural change to Verse would
		* otherwise be required to generalize accessibility here.
		*/
		if (!ReferencingChain.Contains(CurrentModule)
			&& (!CurrentModule->IsPublic() || !CurrentModule->CheckModuleAccessLevel(RequiredAccessLevel)))
		{
			return Decl;
		}
	}

	//Then find the existing asset within the specified module, if it exists, process the exact Verse path reference
	if (const FModuleAsset* ExistingAsset = CurrentModule->Assets.Find(AssetName))
	{
		//Check that the specified asset allows for the required access level.
		EAccessLevel ExistingAssetAccessLevel = ExistingAsset->Asset.GetAccessLevel();
		if (!CompareAccessLevels(RequiredAccessLevel, ExistingAssetAccessLevel))
		{
			/**
			* CanHackPublicAccess is currently used to ensure we have access to all modules/assets via epic_internal hacks,
			* so we also have to gate this feature to ensure support with the same system until module and asset dependencies are cleaned up.
			*/
			if (!(ExistingAssetAccessLevel == EAccessLevel::EpicInternal && CanHackPublicAccess()))
			{
				return Decl;
			}
		}

		/**
		* CanHackPublicAccess() forces everything public, regardless of what the asset specifies.  Without it we accept Public and
		* Scoped assets: unlike modules (handled above), asset definitions do include their own <scoped{...}> specifier, so the resolved
		* name is legal, and CompareAccessLevels() above has already enforced that this asset is at least as permissive as the
		* referencing one.  Scoped is safe to admit because scoped{} is keyed on PackageVersePath and this lookup only ever walks the
		* current root module's submodules, so a resolved parent is always in the same package and therefore the same scope.
		*/
		if (!CanHackPublicAccess()
			&& ExistingAssetAccessLevel != EAccessLevel::Public
			&& ExistingAssetAccessLevel != EAccessLevel::Scoped)
		{
			return Decl;
		}

		if (ExistingAsset->ValidationState == EAssetValidationState::Valid)
		{
			/**
			* Resolve against the definitions the asset generates, so the returned name matches the kind the caller needs and
			* carries whatever suffix that definition was emitted under.  An asset can produce a class and a MakeAsset variable
			* whose names differ only by an "_asset" suffix, and using the wrong one yields "Expected a type, got <name> instead".
			*/
			const FDefinition* MatchingDefinition = ExistingAsset->Definitions.FindByPredicate(
				[Kind](const FDefinition& Definition)
				{
					return Definition.Kind == Kind && !Definition.Name.IsEmpty();
				});

			if (!MatchingDefinition)
			{
				return Decl;
			}

			/**
			* Always qualify.  This used to be done only for submodules, but this fails inside a class body, where the root module
			* scope isn't (yet?) visible, producing the error ("Accessing instance member `X` from this scope is not yet implemented").
			*/
			uLang::CUTF8String ModuleQualifier;
			if (Verse::CVarFullyQualifyModulesInManifest.GetValueOnAnyThread())
			{
				uLang::CUTF8StringBuilder QualifierBuilder;

				QualifierBuilder.AppendFormat("(%s:)", *PackageVersePath);

				if (!CurrentModule->ParentPath.IsEmpty())
				{
					QualifierBuilder.Append(*FULangConversionUtils::FStringToULangStr(CurrentModule->ParentPath));

					if (!CurrentModule->ParentPath.EndsWith(".") && !CurrentModule->Name.StartsWith(TEXT(".")))
					{
						QualifierBuilder.Append(".");
					}
				}

				if (!CurrentModule->Name.IsEmpty())
				{
					QualifierBuilder.Append(*FULangConversionUtils::FStringToULangStr(CurrentModule->Name));
					if (!CurrentModule->Name.EndsWith(TEXT(".")))
					{
						QualifierBuilder.Append(".");
					}
				}

				ModuleQualifier = QualifierBuilder.MoveToString();
			}

			Decl = uLang::CUTF8String("%s%s",
				*ModuleQualifier,
				*FULangConversionUtils::FStringToULangStr(MatchingDefinition->Name));
		}
	}

	return Decl;
}

const uLang::CUTF8String Verse::AssetReflection::FRootModule::FindVerseAssetDecl(const EAccessLevel& RequiredAccessLevel, EAssetDeclKind Kind, const FSoftObjectPath& SoftObjectPath, const FString& ReferencingFolderPath) const
{
	// For a child allowed to inherit it, a parent copied in from another mount point is declared in the submodule standing in for it
	const FString* ExternalParentFolder = CanInheritExternalParent(RequiredAccessLevel) ? ExternalParentFolders.Find(SoftObjectPath.GetLongPackageFName()) : nullptr;
	return FindVerseAssetDecl(RequiredAccessLevel, Kind, ExternalParentFolder ? *ExternalParentFolder : FPaths::GetPath(SoftObjectPath.GetLongPackageName()), SoftObjectPath.GetAssetName(), ReferencingFolderPath);
}

bool Verse::AssetReflection::FRootModule::IsRelativeAssetRemappingEnabled() const
{
	switch (GEnableVerseRelativeAssetRemapping)
	{
	case 0:
		return false;
	case 1:
		return CanHackPublicAccess();
	case 2:
		return VerseFN::UploadedAtFNVersion::EnableVerseRelativeAssetRemapping(VerseUploadedAtFNVersion);
	default:
		return true;
	}
}

bool Verse::AssetReflection::FRootModule::CanHackPublicAccess() const
{
	TArray<FString> PublicAccessPathPrefixes;
	GConfig->GetArray(TEXT("Verse.PublicAccessHack"), TEXT("PathPrefixes"), PublicAccessPathPrefixes, GEngineIni);

	const uLang::CUTF8StringView VersePathView = PackageVersePath.ToStringView();
	for (const FString& Prefix : PublicAccessPathPrefixes)
	{
		const uLang::CUTF8String Prefix8 = FULangConversionUtils::FStringToULangStr(Prefix);
		if (VersePathView.StartsWith(Prefix8.ToStringView()))
		{
			return true;
		}
	}

	return false;
}

namespace Verse::Assets::Private
{
	using FModuleAsset = Verse::AssetReflection::FModuleAsset;
	using FModule = Verse::AssetReflection::FModule;
	using FRootModule = Verse::AssetReflection::FRootModule;

FAssetData ResolveRedirector(const FAssetData& SourceAsset)
{
	if (SourceAsset.IsRedirector())
	{
		FString DestinationPath;
		if (SourceAsset.GetTagValue<FString>("DestinationObject", DestinationPath))
		{
			return ResolveRedirector(FAssetRegistryModule::GetRegistry().GetAssetByObjectPath(DestinationPath));
		}
	}

	return SourceAsset;
}

// Data structure keeping track of assets that were skipped during manifest generation
struct FSkippedAssets
{
	struct FEntry
	{
		FEntry(const FString& InAssetName, const FString& InPath) : AssetName(InAssetName), Path(InPath) {}

		FString AssetName;
		FString Path;
	};

	bool HasSkippedAssets() const { return InvalidModulePaths.Num() > 0 || InvalidIdentifiers.Num() > 0 || ConflictingModules.Num(); }

	void ReportSkipped(uLang::CUTF8StringBuilder& Manifest, Verse::FIndent Indent)
	{
		if (HasSkippedAssets())
		{
			Manifest.Append("\n<#>\n Some assets were skipped due to errors: \n\n");

			if (ConflictingModules.Num() > 0)
			{
				Manifest.AppendFormat("%sAssets whose names conflict with identically-named modules: \n", *Indent);
				ReportSkipped(Manifest, ConflictingModules, Indent[1]);
				Manifest.Append("\n");
			}

			if (InvalidIdentifiers.Num() > 0)
			{
				Manifest.AppendFormat("%sInvalid asset names: \n", *Indent);
				ReportSkipped(Manifest, InvalidIdentifiers, Indent[1]);
				Manifest.Append("\n");
			}

			if (InvalidModulePaths.Num() > 0)
			{
				Manifest.AppendFormat("%sAssets with invalid module path: \n", *Indent);
				ReportSkipped(Manifest, InvalidModulePaths, Indent[1]);
				Manifest.Append("\n");
			}

			if (Duplicates.Num() > 0)
			{
				Manifest.AppendFormat("%sDuplicated asset names/paths: \n", *Indent);
				ReportSkipped(Manifest, Duplicates, Indent[1]);
				Manifest.Append("\n");
			}

			if (Unknowns.Num() > 0)
			{
				Manifest.AppendFormat("%sAssets skipped for unknown reason: \n", *Indent);
				UE_LOGF(LogSolaris, Warning, "Verse reflection skipped assets for unknown reason:");
				ReportSkipped(Manifest, Unknowns, Indent[1], true);
				Manifest.Append("\n");
			}
		}
	}

	void ReportSkipped(uLang::CUTF8StringBuilder& Manifest, const TArray<FEntry>& Skipped, Verse::FIndent Indent, bool bWriteErrorToLog = false)
	{
		for (const FSkippedAssets::FEntry& AssetEntry : Skipped)
		{
			uLang::CUTF8String Utf8Name = FULangConversionUtils::FStringToULangStr(AssetEntry.AssetName);
			if (AssetEntry.Path.IsEmpty())
			{
				Manifest.AppendFormat("%s'%s' in root\n", *Indent, *Utf8Name);
				
				if (bWriteErrorToLog)
				{
					UE_LOGF(LogSolaris, Warning, "%s'%s' in root", *Indent, *Utf8Name);
				}
			}
			else
			{
				uLang::CUTF8String Utf8Path = FULangConversionUtils::FStringToULangStr(AssetEntry.Path);
				Manifest.AppendFormat("%s'%s' in module %s\n", *Indent, *Utf8Name, *Utf8Path);

				if (bWriteErrorToLog)
				{
					UE_LOGF(LogSolaris, Warning, "%s'%s' in module %s", *Indent, *Utf8Name, *Utf8Path);
				}
			}			
		}
	}

	TArray<FEntry> InvalidModulePaths;
	TArray<FEntry> InvalidIdentifiers;
	TArray<FEntry> ConflictingModules;
	TArray<FEntry> Duplicates;
	TArray<FEntry> Unknowns;
};

// The context is just all of the elements and gathered settings collected into a single structure to make it 
// easier to pass around to functions instead of capturing each individual value.
struct AUTORTFM_DISABLE FGeneratorContext
{
	FGeneratorContext(
		const uLang::CSourcePackage::SSettings& Settings,
		const uLang::CUTF8String& InPackageName,
		const bool bInProjectRequiresInternalAPI,
		TSet<uLang::CUTF8String>& InOutDependencyPackages,
		TSet<FSoftObjectPath>& InOutClassImports)
		: PackageName(InPackageName)
		, bProjectRequiresInternalAPI(bInProjectRequiresInternalAPI)
		, AssetsConfig(GetDefault<UVerseAssetsConfig>())
		, AllowlistSettings(GetDefault<USolarisGameSettings>())
		, VerseUploadedAtFNVersion(FSolarisIde::GetVerseUploadedAtFNVersion())
		, bAllowRedirectorReflection(Settings._bEnableAssetRedirectorReflection)
		, EffectiveVerseVersion(Settings._VerseVersion.Get(Verse::Version::Default))
		, ReservedWords(uLang::GetReservedSymbols(EffectiveVerseVersion, VerseUploadedAtFNVersion))
		, DefinitionReservedWords(GetDefinitionReservedWords(EffectiveVerseVersion, VerseUploadedAtFNVersion))
		, PackageVersePath(Settings._VersePath)
		, bIsSceneGraphEnabled(Settings._bEnableSceneGraph)
		, bIsSceneGraphAnimationEnabled(Settings._bEnableSceneGraphAnimation)
		, bIsSkeletalMeshAsComponentEnabled(Settings._bEnableSkeletalMeshAsComponent)
		, bDefsInClasses(Settings._bDefsInClassesInAssetManifests)
		, OutDependencyPackages(InOutDependencyPackages)
		, OutClassImports(InOutClassImports)
	{
		UsingPaths.Reserve(32); // We don't need a lot of using paths.  This is just a very gross outside value
	}

	// Inputs from calling GenerateAssetManifest
	const CUTF8String PackageName;
	const bool bProjectRequiresInternalAPI;

	// Constant gathered settings from calling GenerateAssetManifest
	const UVerseAssetsConfig* AssetsConfig;
	const USolarisGameSettings* AllowlistSettings;
	const uint32 VerseUploadedAtFNVersion;
	const bool bAllowRedirectorReflection;
	const uint32 EffectiveVerseVersion;
	const uLang::TSet<uLang::CUTF8String> ReservedWords;
	const uLang::TSet<uLang::CUTF8String> DefinitionReservedWords;
	const CUTF8String& PackageVersePath;
	const bool bIsSceneGraphEnabled;
	const bool bIsSceneGraphAnimationEnabled;
	const bool bIsSkeletalMeshAsComponentEnabled;
	const bool bDefsInClasses;
	/// Controls if asset type reflection is limited to implementations belonging to this plugin or its dependencies.
	bool bReflectTypesFromAllPlugins = false;
	/// The names of the plugins that this package may use types from.
	TSet<FString> CachedUseAssetTypesFromPlugins;

	// Outputs from calling GenerateAssetManifest
	TSet<uLang::CUTF8String>& OutDependencyPackages;
	TSet<FSoftObjectPath>& OutClassImports;

	// Scratch values used to gather information about the manifest
	FSkippedAssets SkippedAssets;
	TSet<uLang::CUTF8String> UsingPaths;

	// Destination builders
	uLang::CUTF8StringBuilder Manifest;
	uLang::CUTF8StringBuilder DigestNotesText;
	uLang::CUTF8StringBuilder Redirectors;

	// The following assets are being preloaded via async loading.
	TSet<FString> LoadingAssets;
	TArray<int> LoadingAssetIds;

	// Owns the FAssetData of parents copied in from other mount points, which the module tree only references
	TArray<TUniquePtr<FAssetData>> ExternalParentAssetData;

#if WITH_EDITORONLY_DATA
	// ObjectPath to DDC Key
	TMap<UE::FSharedString, UE::DerivedData::FCacheKey> AssetDDCKeys;
#endif
};

// Instanced asset implementation that just populates the default fragments (i.e. MakeAsset)
struct AUTORTFM_DISABLE FDefaultInstancedAsset : public Verse::AssetReflection::IInstancedAsset
{
	FString EmptyString;

	virtual const FString& GetAssetTypeName() const override
	{
		checkNoEntry();
		return EmptyString;
	}

	virtual bool Query(FInstancedAssetQueryOutput& Output, const FInstancedAssetQueryInput& Input) const override
	{
		if (Input.ShouldReflectType(false))
		{
			Output.AddDefaultFragments(Input);
			return true;
		}
		return false;
	}
};

namespace
{
	// -1 where an asset or module is not gated at all.
	// We consider both when the asset should start being reflected and the minimum uploaded-at FN version of its type,
	// since both influence when user code can see it.
	int32 GetAssetAvailableVersion(const FGeneratorContext& Context, const Verse::AssetReflection::FAsset& Asset)
	{
		if (!Context.AllowlistSettings)
		{
			return -1;
		}
		const int32 AllowlistedVersion = Context.AllowlistSettings->GetAllowlistedAssetVersion(Asset.Data.GetSoftObjectPath());
		const int32 TypeVersion = Asset.AssetTypeConfig ? static_cast<int32>(Asset.AssetTypeConfig->MinUploadedAtFNVersion) : 0;
		return AllowlistedVersion > 0 ? FMath::Max(AllowlistedVersion, TypeVersion) : AllowlistedVersion;
	}

	// A module is reachable as soon as any one of its assets is, so it takes the lowest version among them.
	//
	// Only what actually gets emitted counts: an asset that failed validation, or one under a submodule whose path
	// did, is skipped when the module's contents are written. Three outcomes, which have to stay distinct - a
	// subtree that emits nothing must not read as one that emits something ungated, or it would drag every module
	// above it down with it:
	//	-1  emits nothing, so contributes nothing to an enclosing module
	//	 0  emits something ungated, so nothing enclosing it can be gated either
	//	>0  everything it emits is gated, at the lowest version among them
	int32 GetModuleAvailableVersion(const FGeneratorContext& Context, const FModule& Module)
	{
		int32 Lowest = -1;
		for (const TTuple<FString, FModuleAsset>& KV : Module.Assets)
		{
			if (KV.Value.ValidationState != Verse::AssetReflection::EAssetValidationState::Valid)
			{
				continue;
			}

			const int32 AssetVersion = GetAssetAvailableVersion(Context, KV.Value.Asset);
			if (AssetVersion < 0)
			{
				return 0;
			}
			Lowest = Lowest < 0 ? AssetVersion : FMath::Min(Lowest, AssetVersion);
		}

		for (const TTuple<FString, FModule>& KV : Module.Submodules)
		{
			if (!KV.Value.bIsValid)
			{
				continue;
			}

			const int32 SubmoduleVersion = GetModuleAvailableVersion(Context, KV.Value);
			if (SubmoduleVersion == 0)
			{
				return 0;
			}
			if (SubmoduleVersion < 0)
			{
				continue;
			}
			Lowest = Lowest < 0 ? SubmoduleVersion : FMath::Min(Lowest, SubmoduleVersion);
		}

		return Lowest;
	}

	void AppendAvailableAttribute(FGeneratorContext& Context, uLang::CUTF8StringBuilder& Builder, const Verse::FIndent& Indent, int32 Version)
	{
		// Real gates are always positive, so anything at or below zero - ungated, or nothing to gate - writes nothing.
		if (Version <= 0)
		{
			return;
		}

		Builder.AppendFormat("%s@available{MinUploadedAtFNVersion := %d}\n", *Indent, Version);
		Context.UsingPaths.Add("/Verse.org/Native");
		Context.OutDependencyPackages.Add("Verse/Verse");
	}
} // anonymous namespace

// Bump GAssetManifestCacheVersion whenever verse asset manifest generation logic changes.
// Bump GTypeSystemCacheVersion whenever KnownAssetTypes registration/type system changes.
static constexpr FGuid GAssetManifestCacheVersion(0x0E04879E, 0xA198404C, 0x90A509B0, 0x446A5248);
static constexpr FGuid GTypeSystemCacheVersion(0x1E3F9B47, 0xC6A28D50, 0x73E4012C, 0xB95D8A67);

// Per-asset payload stored in DDC. Captures everything Fragment.Function() writes for one asset.
struct FPerAssetDDCPayload
{
	FString VerseDefinition;
	FString RedirectorCode;
	TArray<FString> UsingPaths;
	TArray<FString> DependencyPackages;
	TArray<FString> ClassImports;
};

// DDC is only available in editor processes, and the caching implementation relies on 
// PackageSaveHash which is only available in builds WITH_EDITORONLY_DATA
#if WITH_EDITORONLY_DATA
namespace
{
	constexpr uint32 DDCPayloadMagic = 0x56414D43u; // "VAMC"
	// 2: FindVerseAssetDecl() no longer resolves paths under another package's mount point
	constexpr uint32 DDCPayloadVersion = 2u;

	void SerializeDDCPayload(const FPerAssetDDCPayload& Payload, TArray<uint8>& OutBytes)
	{
		FMemoryWriter Writer(OutBytes, true /*bIsPersistent*/);
		uint32 Magic = DDCPayloadMagic;
		uint32 Ver = DDCPayloadVersion;
		Writer << Magic;
		Writer << Ver;
		Writer << const_cast<FString&>(Payload.VerseDefinition);
		Writer << const_cast<FString&>(Payload.RedirectorCode);
		Writer << const_cast<TArray<FString>&>(Payload.UsingPaths);
		Writer << const_cast<TArray<FString>&>(Payload.DependencyPackages);
		Writer << const_cast<TArray<FString>&>(Payload.ClassImports);
	}

	bool DeserializeDDCPayload(const FSharedBuffer& Buffer, FPerAssetDDCPayload& OutPayload)
	{
		if (!Buffer)
		{
			return false;
		}
		FMemoryReaderView Reader(Buffer, true /*bIsPersistent*/);
		uint32 Magic = 0;
		uint32 Ver = 0;
		Reader << Magic;
		Reader << Ver;
		if (Magic != DDCPayloadMagic || Ver != DDCPayloadVersion)
		{
			return false;
		}
		Reader << OutPayload.VerseDefinition;
		Reader << OutPayload.RedirectorCode;
		Reader << OutPayload.UsingPaths;
		Reader << OutPayload.DependencyPackages;
		Reader << OutPayload.ClassImports;
		return !Reader.IsError();
	}

	// Redirectors generate an alias based on the target's path, type and access specifier.
	static void AddRedirectorDDCKeyData(UE::DerivedData::FCacheKeyBuilder& KeyBuilder, const FAssetData& RedirectorTargetData)
	{
		KeyBuilder << RedirectorTargetData.GetObjectPathString();
		KeyBuilder << RedirectorTargetData.AssetClassPath.ToString();
		KeyBuilder << static_cast<uint8>(RedirectorTargetData.GetAssetAccessSpecifier());
	}

	// Build a per-asset DDC key.
	// PackageSavedHash is the .uasset file hash.
	// SiblingContextHash captures the runtime type system state so that cooked and uncooked
	// sessions (which differ in digest availability, and thus TranslationMap contents) produce
	// different keys and do not incorrectly share cached payloads.
	UE::DerivedData::FCacheKey BuildAssetDDCKey(
		const FAssetData& AssetData,
		const FIoHash& PackageSavedHash,
		const FGeneratorContext& Context,
		const FIoHash& SiblingContextHash,
		const FAssetData& RedirectorTargetData = {})
	{
		UE::DerivedData::FCacheKeyBuilder KeyBuilder;
		KeyBuilder << GAssetManifestCacheVersion;
		KeyBuilder << GTypeSystemCacheVersion;

		FString ObjectPath = AssetData.GetObjectPathString();
		KeyBuilder << ObjectPath;
		KeyBuilder << PackageSavedHash;
		KeyBuilder << SiblingContextHash;
		
		if (RedirectorTargetData.IsValid())
		{
			// Redirectors depend on their target's data, too.
			AddRedirectorDDCKeyData(KeyBuilder, RedirectorTargetData);
		}

		// // Tri-state, uses 2 bits.  Clamped to avoid spilling into other bits on out of range values.
		const uint16 AssetRemapBits = (uint8)FMath::Min((uint32)GEnableVerseRelativeAssetRemapping, 3u);

		const uint16 ConfigBits =	(Context.bIsSceneGraphEnabled			? 1 << 0 : 0) |
									(Context.bIsSceneGraphAnimationEnabled	? 1 << 1 : 0) |
									(Context.bProjectRequiresInternalAPI	? 1 << 2 : 0) |
									(Context.bDefsInClasses					? 1 << 3 : 0) |
									(Context.bAllowRedirectorReflection		? 1 << 4 : 0) |
									// Affects the sibling context results.  Static analysis strangely throws an implicit
									// conversion error for (AssetRemapBits << 4) |, so OR individual bits to the result.
									((AssetRemapBits & 1)					? 1 << 5 : 0) |
									((AssetRemapBits & 2)					? 1 << 6 : 0) |
									(Verse::CVarFullyQualifyModulesInManifest.GetValueOnAnyThread() ? 1 << 8 : 0) |
									(Context.bIsSkeletalMeshAsComponentEnabled	? 1 << 9 : 0) |
									(!Context.bReflectTypesFromAllPlugins	? 1 << 10 : 0);
		KeyBuilder << ConfigBits;

		if (!Context.bReflectTypesFromAllPlugins)
		{
			TArray<FString> AllowedMountPoints = Context.CachedUseAssetTypesFromPlugins.Array();
			AllowedMountPoints.Sort();
			for (const FString& MountPoint : AllowedMountPoints)
			{
				KeyBuilder << MountPoint;
			}
		}
		KeyBuilder << Context.EffectiveVerseVersion;
		KeyBuilder << Context.VerseUploadedAtFNVersion;

		static UE::DerivedData::FCacheBucket CacheBucket(ANSITEXTVIEW("VerseAssetManifest"));
		return KeyBuilder.Build(CacheBucket);
	}
} // anonymous namespace

struct FDDCPendingWrite
{
	UE::FSharedString ObjectPath;
	UE::DerivedData::FCacheKey Key;
	FPerAssetDDCPayload Payload;
};
#endif // WITH_EDITORONLY_DATA

class AUTORTFM_DISABLE FKnownAssetTypesImpl : public FKnownAssetTypes
{
public:
	using FAssetType = Verse::AssetReflection::FAssetType;
	using FAsset = Verse::AssetReflection::FAsset;

	// FKnownAssetTypes overrides
	virtual uLang::CUTF8String GenerateAssetManifest(
		const TArray<FAssetData>& BinaryAssets,
		const uLang::CUTF8String& PackageName,
		const uLang::CSourcePackage::SSettings& Settings,
		const bool bRequiresInternalAPI,
		TSet<uLang::CUTF8String>& OutDependencyPackages,
		TSet<FSoftObjectPath>& OutClassImports,
		uLang::CUTF8String& OutDigestNotes) const override;

	virtual void Refresh(FSolarisRuntime& Runtime) override;
	virtual void RegisterAssetReflectionOverride(Verse::AssetReflection::IOverride* Override) override;
	virtual void UnregisterAssetReflectionOverride(Verse::AssetReflection::IOverride* Override) override;
	virtual void RegisterInstancedAssetReflection(Verse::AssetReflection::IInstancedAsset* InstancedAsset) override;
	virtual void UnregisterInstancedAssetReflection(Verse::AssetReflection::IInstancedAsset* InstancedAsset) override;

	// Other methods
	bool IsValid() const { return (bool)BaseAssetType; }

private:
	TOptional<FAssetType> BaseAssetType; // The base Verse "asset" class
	TSolarisCaseSensitiveMap<Verse::AssetReflection::IInstancedAsset*> InstancedAssetReflectionMapping;
	TArray<Verse::AssetReflection::IOverride*> AssetReflectionOverrides;
	TMap<FTopLevelAssetPath, FAssetType> TranslationMap;

	Verse::AssetReflection::IInstancedAsset* FindInstancedAssetMapping(const FAssetType* AssetType) const
	{
		static FDefaultInstancedAsset DefaultInstancedAsset;
		Verse::AssetReflection::IInstancedAsset* const* InstancedAsset = InstancedAssetReflectionMapping.Find(FString(AssetType->ClassDesc.UEName));
		return InstancedAsset ? *InstancedAsset : &DefaultInstancedAsset;
	}

	// Collects the fragments and definitions Asset generates into Output.  False when the asset isn't reflected at all.
	bool QueryAsset(const FGeneratorContext& Ctx, const FAsset& Asset, Verse::AssetReflection::FInstancedAssetQueryOutput& Output, TOptional<uint32> ExternalParentContextHash = {}) const
	{
		const Verse::AssetReflection::FInstancedAssetQueryInput QueryInput =
		{
			.Asset = Asset,
			.AssetsConfig = *Ctx.AssetsConfig,
			.bIsSceneGraphEnabled = Ctx.bIsSceneGraphEnabled,
			.bIsSceneGraphAnimationEnabled = Ctx.bIsSceneGraphAnimationEnabled,
			.bIsSkeletalMeshAsComponentEnabled = Ctx.bIsSkeletalMeshAsComponentEnabled,
			.bProjectRequiresInternalAPI = Ctx.bProjectRequiresInternalAPI,
			.bIsRedirector = Ctx.bIsSceneGraphEnabled && Ctx.bAllowRedirectorReflection && Asset.Data.IsRedirector(),
			.VerseUploadedAtFNVersion = Ctx.VerseUploadedAtFNVersion,
			.ExternalParentContextHash = ExternalParentContextHash,
		};
		return FindInstancedAssetMapping(&Asset.Type)->Query(Output, QueryInput);
	}

	const FVniTypeDesc* GetPublifiedType(
		IVerseNativeModule& NativeModule,
		UVerseClass* VerseClass);

	TOptional<FAssetType> MakeAssetType(
		FSolarisRuntime& Runtime, 
		IVerseNativeModule& NativeModule, 
		UVerseClass* VerseClass, 
		const FVniTypeDesc* ClassDesc);

	bool IsAssetTypeReflectable(const FGeneratorContext& Ctx, const FAssetType& AssetType) const;

	const FAssetType* FindReflectableAssetType(FGeneratorContext& Ctx, const FAssetData& Asset, const FTopLevelAssetPath& AssetClassPath) const;

	const FAssetType* FindAssetTypeForClass(FGeneratorContext& Ctx, const FAssetData& Asset, const FTopLevelAssetPath& AssetClassPath) const;

	const FAssetType* FindAssetType(
		FGeneratorContext& Ctx,
		const FAssetData& Asset,
		const FAssetData& RedirectorTarget) const;

	FRootModule SplitAssetsIntoModules(
		FGeneratorContext& Ctx,
		const TArray<FAssetData>& BinaryAssets,
		const TSet<FStringView>& DDCHitAssets) const;

	void ReflectExternalParentAssets(FGeneratorContext& Ctx, FRootModule& RootModule) const;

	void ReflectAssetsForModule(
		FGeneratorContext& Ctx,
		Verse::FIndent Indent,
		const FModule& Module
#if WITH_EDITORONLY_DATA
		, const TMap<UE::FSharedString, FPerAssetDDCPayload>& CachedPayloads
		, TArray<FDDCPendingWrite>& PendingWrites
#endif
	) const;
};

void FKnownAssetTypesImpl::Refresh(FSolarisRuntime& Runtime)
{
	using namespace ::Verse::Names;

	IVerseNativeModule& NativeModule = IVerseNativeModule::Get();

	TArray<UClass*> VerseAssetClasses;
	GetDerivedClasses(UVerseAsset::StaticClass(), VerseAssetClasses, true);

	auto GetReflectedAssetClass =
		[](const UClass* InClass) -> const UClass*
		{
			return (InClass && InClass->IsChildOf(UVerseAsset::StaticClass())) ? InClass->GetDefaultObject<UVerseAsset>()->GetAssetClass() : nullptr;
		};

	BaseAssetType.Reset();
	TranslationMap.Reset();
	TranslationMap.Reserve(VerseAssetClasses.Num() + AssetReflectionOverrides.Num());
	for (UClass* AssetClass : VerseAssetClasses)
	{
		// Skip dead/hidden/re-instanced classes
		if (!AssetClass->HasAnyClassFlags(CLASS_Hidden | CLASS_NewerVersionExists))
		{
			if (UVerseClass* VerseAssetClass = Cast<UVerseClass>(AssetClass))
			{
				if (const FVniTypeDesc* ClassDesc = VerseAssetClass->GetNativeTypeDesc())
				{
					static const FName BaseAssetClassName("Assets_asset");
					if (VerseAssetClass->GetFName() == BaseAssetClassName)
					{
						BaseAssetType = FAssetType
						{ 
							.ClassDesc = *ClassDesc,
							.PublifiedClassDesc = *ClassDesc, 
							.bIsInternal = false
						};
					}
					else
					{
						// Pick only subtypes with a valid AssetClass that introduce it (not ones that merely inherit it from a parent).
						const UClass* UEAssetClass = GetReflectedAssetClass(VerseAssetClass);
						if (UEAssetClass && UEAssetClass != GetReflectedAssetClass(VerseAssetClass->GetSuperClass()))
						{
							TOptional<FAssetType> AssetType = MakeAssetType(Runtime, NativeModule, VerseAssetClass, ClassDesc);
							if (AssetType.IsSet())
							{
								TranslationMap.Add(UEAssetClass->GetClassPathName(), AssetType.GetValue());
							}
						}
					}
				}
			}
		}
	}

	// Apply overrides
	for (const Verse::AssetReflection::IOverride* AssetReflectionOverride : AssetReflectionOverrides)
	{
		const FTopLevelAssetPath& UEAssetClassPathName = AssetReflectionOverride->GetUEAssetClassPath();
		const FTopLevelAssetPath& VerseAssetClassPath = AssetReflectionOverride->GetVerseAssetClassPath();
		if (ensure(UEAssetClassPathName.IsValid() && VerseAssetClassPath.IsValid()))
		{
			FAssetType* FoundAssetType = TranslationMap.Find(UEAssetClassPathName);
			if (FoundAssetType && ensure(VerseAssetClassPath.GetAssetName() == FName(FoundAssetType->ClassDesc.UEName, EFindName::FNAME_Find)))
			{
				// Add the override to existing AssetType
				FoundAssetType->AssetReflectionOverride = AssetReflectionOverride;
			}
			else
			{
				// Create a new AssetType
				UVerseClass* VerseAssetClass = FindObject<UVerseClass>(VerseAssetClassPath);
				if (ensure(VerseAssetClass) && !VerseAssetClass->HasAnyClassFlags(CLASS_Hidden | CLASS_NewerVersionExists))
				{
					static const FName BaseAssetClassName("Assets_asset");
					if (ensure(VerseAssetClass->GetFName() != BaseAssetClassName))
					{
						if (const FVniTypeDesc* ClassDesc = VerseAssetClass->GetNativeTypeDesc())
						{
							TOptional<FAssetType> AssetTypeResult = MakeAssetType(Runtime, NativeModule, VerseAssetClass, ClassDesc);
							if (AssetTypeResult.IsSet())
							{
								AssetTypeResult->AssetReflectionOverride = AssetReflectionOverride;
								AssetTypeResult->bAddedByOverride = true;
								TranslationMap.Add(UEAssetClassPathName, AssetTypeResult.GetValue());
							}
						}
					}
				}
			}
		}
	}

	// HACK remove support for umaps and blueprints for now since it can lead to ambiguous definitions
	TranslationMap.Remove({ "/Script/Engine", "World" });
	TranslationMap.Remove({ "/Script/Engine", "Blueprint" });
}

const FVniTypeDesc* FKnownAssetTypesImpl::GetPublifiedType(IVerseNativeModule& NativeModule, UVerseClass* VerseClass)
{
	for (const FImplementedInterface& Interface : VerseClass->Interfaces)
	{
		if (UVerseClass* InterfaceClass = Cast<UVerseClass>(Interface.Class))
		{
			if (InterfaceClass->IsUniversallyAccessible())
			{
				return InterfaceClass->GetNativeTypeDesc();
			}
		}
	}

	if (UVerseClass* SuperClass = Cast<UVerseClass>(VerseClass->GetSuperClass()))
	{
		if (SuperClass->IsUniversallyAccessible())
		{
			return SuperClass->GetNativeTypeDesc();
		}
	}

	for (const FImplementedInterface& Interface : VerseClass->Interfaces)
	{
		if (UVerseClass* InterfaceClass = Cast<UVerseClass>(Interface.Class))
		{
			if (const FVniTypeDesc* PublifiedType = GetPublifiedType(NativeModule, InterfaceClass))
			{
				return PublifiedType;
			}
		}
	}

	if (UVerseClass* SuperClass = Cast<UVerseClass>(VerseClass->GetSuperClass()))
	{
		if (const FVniTypeDesc* PublifiedType = GetPublifiedType(NativeModule, SuperClass))
		{
			return PublifiedType;
		}
	}

	return nullptr;
}

TOptional<Verse::AssetReflection::FAssetType> FKnownAssetTypesImpl::MakeAssetType(FSolarisRuntime& Runtime, IVerseNativeModule& NativeModule, UVerseClass* VerseClass, const FVniTypeDesc* ClassDesc)
{
	// Make sure the package this type is declared in is either public, or its digest is present
	const FVniPackageDesc* PackageDesc = ClassDesc->VersePackageDesc;
	if (ensure(PackageDesc))
	{
		const bool bIsInternal = PackageDesc->VerseScope == ::EVerseScope::InternalAPI || VerseClass->IsEpicInternal();
		if (!bIsInternal || Runtime.GetDigestCodeForPackage(ClassDesc->VersePackageName))
		{
			const FVniTypeDesc* PublifiedType = bIsInternal ? GetPublifiedType(NativeModule, VerseClass) : nullptr;
			return FAssetType
			{ 
				.ClassDesc = *ClassDesc, 
				.PublifiedClassDesc = PublifiedType != nullptr ? *PublifiedType : *ClassDesc, 
				.bIsInternal = bIsInternal,
			};
		}
	}
	return {};
}

void FKnownAssetTypesImpl::RegisterAssetReflectionOverride(Verse::AssetReflection::IOverride* Override)
{
	check(Override != nullptr);
	const FTopLevelAssetPath& UEAssetClassPathName = Override->GetUEAssetClassPath();
	const FTopLevelAssetPath& VerseAssetClassPath = Override->GetVerseAssetClassPath();
	if (ensure(UEAssetClassPathName.IsValid() && VerseAssetClassPath.IsValid()))
	{
		const bool bContains = AssetReflectionOverrides.ContainsByPredicate([&UEAssetClassPathName](Verse::AssetReflection::IOverride* Other) { return Other->GetUEAssetClassPath() == UEAssetClassPathName; });
		if (ensure(!bContains))
		{
			AssetReflectionOverrides.Add(Override);
		}
	}
}

void FKnownAssetTypesImpl::UnregisterAssetReflectionOverride(Verse::AssetReflection::IOverride* Override)
{
	check(Override != nullptr);
	int32 RemoveCount = AssetReflectionOverrides.RemoveSwap(Override);
	check(RemoveCount > 0);

	// Remove the modification made in CacheKnownAssetTypes
	if (FAssetType* AssetType = TranslationMap.Find(Override->GetUEAssetClassPath()))
	{
		if (ensure(AssetType->AssetReflectionOverride == Override))
		{
			AssetType->AssetReflectionOverride = nullptr;
			if (AssetType->bAddedByOverride)
			{
				TranslationMap.Remove(Override->GetUEAssetClassPath());
			}
		}
	}
}

void FKnownAssetTypesImpl::RegisterInstancedAssetReflection(Verse::AssetReflection::IInstancedAsset* InstancedAsset)
{
	check(InstancedAsset != nullptr);
	InstancedAssetReflectionMapping.Emplace(InstancedAsset->GetAssetTypeName(), InstancedAsset);
}

void FKnownAssetTypesImpl::UnregisterInstancedAssetReflection(Verse::AssetReflection::IInstancedAsset* InstancedAsset)
{
	check(InstancedAsset != nullptr);
	InstancedAssetReflectionMapping.FindAndRemoveChecked(InstancedAsset->GetAssetTypeName());
}

uLang::CUTF8String FKnownAssetTypesImpl::GenerateAssetManifest(
	const TArray<FAssetData>& BinaryAssets, 
	const uLang::CUTF8String& PackageName,
	const uLang::CSourcePackage::SSettings& Settings,
	const bool bRequiresInternalAPI,
	TSet<uLang::CUTF8String>& OutDependencyPackages,
	TSet<FSoftObjectPath>& OutClassImports,
	uLang::CUTF8String& OutDigestNotes) const
{
	using namespace Verse::AssetReflection;
	VERSE_ITERATION_SCOPE(SolarisModule_GenerateAssetManifest);

	// CacheKnownAssetTypes() should have run prior to executing this code
	if (ensure(IsValid()))
	{
		// Always include the asset base class in the dependencies
		OutDependencyPackages.Add(FULangConversionUtils::TCharToULangStr(BaseAssetType->ClassDesc.VersePackageName));
	}

	FGeneratorContext Ctx(Settings, PackageName, bRequiresInternalAPI, OutDependencyPackages, OutClassImports);

	// NOTE: (yiliang.siew) User-scoped plugins get to utilize asset reflection from any currently loaded plugin
	// since they don't have their dependencies explicitly specified in the UPlugin descriptors - those are determined
	// later on during staging.
	if (Settings._VerseScope == uLang::Cases<uLang::EVerseScope::PublicUser, uLang::EVerseScope::InternalUser>)
	{
		Ctx.bReflectTypesFromAllPlugins = true;
	}
	else
	{
		// NOTE: (yiliang.siew) Walks plugin dependencies transitively and caches which plugins are in the allowlist.
		TArray<FString> PendingMountPoints;
		PendingMountPoints.Add(Verse::FPackageName::GetMountPointName(*FULangConversionUtils::ULangStrToFString(PackageName)));
		if (BaseAssetType && BaseAssetType->ClassDesc.VersePackageDesc && BaseAssetType->ClassDesc.VersePackageDesc->Name.MountPointName)
		{
			PendingMountPoints.Add(BaseAssetType->ClassDesc.VersePackageDesc->Name.MountPointName);
		}

		IPluginManager& PluginManager = IPluginManager::Get();
		while (!PendingMountPoints.IsEmpty())
		{
			const FString MountPoint = PendingMountPoints.Pop(EAllowShrinking::No);
			bool bAlreadyAllowed = false;
			Ctx.CachedUseAssetTypesFromPlugins.Add(MountPoint, &bAlreadyAllowed);
			if (bAlreadyAllowed)
			{
				continue;
			}

			if (const TSharedPtr<IPlugin> Plugin = PluginManager.FindPlugin(MountPoint))
			{
				for (const FPluginReferenceDescriptor& Dependency : Plugin->GetDescriptor().Plugins)
				{
					if (Dependency.bEnabled && !Dependency.bOptional)
					{
						PendingMountPoints.Add(Dependency.Name);
					}
				}
			}
		}
	}

	// Compute per-asset DDC keys using PackageSavedHash (asset identity).
	// 
	// Since PackageSavedHash is only available with editor-only data, the DDC fetches are only conditionally performed. 
	// Normal slow reflection generation is done when keys cannot be generated or we get a DDC cache miss.
	// 
	// Note, there is an opportunity to improve the DDC caching here. When we can more cheaply parse assets, we can expand 
	// DDCKey generation to be derived from the type schema and any type specific value data in the asset rather than using the entire
	// package hash. This would allow reflection generation to be avoided when values irrelevant to reflection are made in a given asset.
	TSet<FStringView> DDCHitAssets;
#if WITH_EDITORONLY_DATA
	TMap<UE::FSharedString, FPerAssetDDCPayload> CachedPayloads;
	if (!BinaryAssets.IsEmpty() && bEnableVerseAssetReflectionDDC)
	{
		if (UE::DerivedData::ICache* DDCCache = UE::DerivedData::TryGetCache())
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(FSolarisModule::GenerateAssetManifest::DDCGet);

			// Collect per-package saved hashes
			IAssetRegistry& Registry = FAssetRegistryModule::GetRegistry();
			Ctx.AssetDDCKeys.Reserve(BinaryAssets.Num());

			// Compute a hash of the current type system state (which Verse asset types are registered
			// and their access levels). The per-asset DDC payload can reference sibling assets by Verse
			// path via FindVerseAssetDecl(), which depends on which assets appear in the RootModule.
			// RootModule membership is determined by TranslationMap (digest-dependent at runtime), so
			// this hash must be included in the DDC key to prevent stale cross-session cache hits
			// between cooked (digest available) and uncooked (no digest) UEFN sessions.
			FIoHash SiblingContextHash;
			{
				TArray<FTopLevelAssetPath> TypePaths;
				TranslationMap.GetKeys(TypePaths);
				// Sorting required to maintain determinism.
				// Use ToSring instead of CompareFast as the latter is not deterministic across process lifetime
				Algo::SortBy(TypePaths, UE_PROJECTION_MEMBER(FTopLevelAssetPath, ToString));

				FBlake3 SiblingContextBuilder;
				for (const FTopLevelAssetPath& TypePath : TypePaths)
				{
					const FAssetType& AssetType = TranslationMap[TypePath];
					TStringBuilder<256> TypePathStr(InPlace, TypePath);
					SiblingContextBuilder.Update(TypePathStr.ToView().GetData(), TypePathStr.ToView().NumBytes());

					// GetAccessLevel() encodes both bIsInternal and HasPublifiedClassDesc(), both of
					// which affect FindVerseAssetDecl() results for sibling assets in the RootModule.
					const uint8 AccessByte = static_cast<uint8>(AssetType.GetAccessLevel());
					SiblingContextBuilder.Update(&AccessByte, sizeof(AccessByte));

					// Reflection output also depends on console variables owned by the modules that
					// implement IInstancedAsset.
					const uint32 ReflectionConfigHash = FindInstancedAssetMapping(&AssetType)->GetReflectionConfigHash();
					SiblingContextBuilder.Update(&ReflectionConfigHash, sizeof(ReflectionConfigHash));
				}

				// FRootModule::CanHackPublicAccess() matches the package's Verse path against this list.  Editing the list
				// therefore can change generated output for affected projects without touching any console variable.
				TArray<FString> PublicAccessPathPrefixes;
				GConfig->GetArray(TEXT("Verse.PublicAccessHack"), TEXT("PathPrefixes"), PublicAccessPathPrefixes, GEngineIni);
				PublicAccessPathPrefixes.Sort();
				for (const FString& Prefix : PublicAccessPathPrefixes)
				{
					SiblingContextBuilder.Update(*Prefix, Prefix.Len() * sizeof(TCHAR));
				}

				// The default MakeAsset fragment writes the `@available` gate from each asset type's config into the cached output.
				for (const FVerseAssetConfig& AssetConfig : Ctx.AssetsConfig->GetAssetConfigList())
				{
					if (AssetConfig.MinUploadedAtFNVersion > 0)
					{
						SiblingContextBuilder.Update(*AssetConfig.AssetType, AssetConfig.AssetType.Len() * sizeof(TCHAR));
						SiblingContextBuilder.Update(&AssetConfig.MinUploadedAtFNVersion, sizeof(AssetConfig.MinUploadedAtFNVersion));
					}
				}

				SiblingContextHash = FIoHash(SiblingContextBuilder.Finalize());
			}

			for (const FAssetData& AssetData : BinaryAssets)
			{
				TOptional<FAssetPackageData> PackageData = Registry.GetAssetPackageDataCopy(AssetData.PackageName);
				if (PackageData.IsSet())
				{
					UE::FSharedString ObjectPath = UE::FSharedString(AssetData.GetObjectPathString());
					const FIoHash SavedHash = PackageData->GetPackageSavedHash();
					const FAssetData RedirectorTargetData = Ctx.bAllowRedirectorReflection && AssetData.IsRedirector() ? ResolveRedirector(AssetData) : FAssetData();
					Ctx.AssetDDCKeys.Add(ObjectPath, BuildAssetDDCKey(AssetData, SavedHash, Ctx, SiblingContextHash, RedirectorTargetData));
				}
			}

			TArray<UE::FSharedString> RequestPaths;
			TArray<UE::DerivedData::FCacheGetValueRequest> GetRequests;
			GetRequests.Reserve(Ctx.AssetDDCKeys.Num());
			RequestPaths.Reserve(Ctx.AssetDDCKeys.Num());
			for (const TPair<UE::FSharedString, UE::DerivedData::FCacheKey>& Pair : Ctx.AssetDDCKeys)
			{
				RequestPaths.Add(Pair.Key);
				const int32 RequestIndex = GetRequests.Num();
				UE::DerivedData::FCacheGetValueRequest& Req = GetRequests.AddDefaulted_GetRef();

				// Store request index in UserData to allow storing results to the same index below
				Req.Name = Pair.Key;
				Req.Key = Pair.Value;
				Req.UserData = RequestIndex;
			}

			TArray<TOptional<FPerAssetDDCPayload>> DDCResults;
			DDCResults.SetNum(GetRequests.Num());

			UE::DerivedData::FRequestOwner GetOwner(UE::DerivedData::EPriority::Blocking);
			DDCCache->GetValue(GetRequests, GetOwner,
				[&](UE::DerivedData::FCacheGetValueResponse&& Response)
				{
					if (Response.Status == UE::DerivedData::EStatus::Ok)
					{
						FPerAssetDDCPayload Payload;
						FSharedBuffer RawBuf = Response.Value.GetData().Decompress();
						if (DeserializeDDCPayload(RawBuf, Payload))
						{
							const int32 RequestIndex = static_cast<int32>(Response.UserData);
							DDCResults[RequestIndex] = MoveTemp(Payload);
						}
					}
				});
			GetOwner.Wait();

			// Collect cache hits
			CachedPayloads.Reserve(DDCResults.Num());
			DDCHitAssets.Reserve(DDCResults.Num());
			for (int32 Idx = 0; Idx < DDCResults.Num(); ++Idx)
			{
				if (DDCResults[Idx].IsSet())
				{
					CachedPayloads.Add(RequestPaths[Idx], MoveTemp(*DDCResults[Idx]));
					DDCHitAssets.Add(RequestPaths[Idx]);
				}
			}

			UE_LOGF(LogSolaris, Verbose, "AssetManifest DDC [%s]: %d/%d hits",
				PackageName.AsCString(), CachedPayloads.Num(), Ctx.AssetDDCKeys.Num());
		}
	}
#endif // WITH_EDITORONLY_DATA

	FRootModule RootModule = SplitAssetsIntoModules(Ctx, BinaryAssets, DDCHitAssets);

	// Precompute the module access levels
	RootModule.ComputeAccessLevel();

	// Preload assets without a DDC hit
	if (Ctx.LoadingAssetIds.Num() > 0)
	{
		UE_LOGF(LogSolaris, Log, "Asset reflection is loading %d assets asynchronously for package: %s", Ctx.LoadingAssetIds.Num(), PackageName.AsCString());
		TRACE_CPUPROFILER_EVENT_SCOPE(FSolarisModule::GenerateAssetManifest::PreloadAssets);
		FlushAsyncLoading(Ctx.LoadingAssetIds);
	}

	// Needs the preloaded assets to follow their parent links
	ReflectExternalParentAssets(Ctx, RootModule);

	// Generate the verse scripts
	if (RootModule.Assets.IsEmpty() && RootModule.Submodules.IsEmpty())
	{
		Ctx.Manifest.Append("# This project contains no assets that are understood by Verse\n");
	}
	else
	{
		Ctx.UsingPaths.Add(FULangConversionUtils::TCharToULangStr(BaseAssetType->ClassDesc.VerseModulePath)); // For MakeAsset

		// Generate the scripts starting at the root module
		FIndent::FactoryType IndentFactory;
		FIndent Indent = IndentFactory.Indent(0);
#if WITH_EDITORONLY_DATA
		TArray<FDDCPendingWrite> PendingWrites;
		ReflectAssetsForModule(Ctx, Indent, RootModule, CachedPayloads, PendingWrites);
#else
		ReflectAssetsForModule(Ctx, Indent, RootModule);
#endif

		Ctx.SkippedAssets.ReportSkipped(Ctx.DigestNotesText, Indent[1]);

		if (!Ctx.DigestNotesText.IsEmpty())
		{
			Ctx.Manifest.Append('\n');
			Ctx.Manifest.Append(Ctx.DigestNotesText);
		}

		// Append required using declarations at the end of the file
		Ctx.Manifest.Append('\n');

		// Deterministic sorting so we can reliably generate the same asset manifests for fingerprinting
		Ctx.UsingPaths.Sort([](const uLang::CUTF8String& Lhs, const uLang::CUTF8String& Rhs)
			{
				return Lhs < Rhs;
			});
		for (const uLang::CUTF8String& UsingPath : Ctx.UsingPaths)
		{
			Ctx.Manifest.AppendFormat("using { %s }\n", *UsingPath);
		}

		// Append redirectors
		{
			Ctx.Manifest.Append("\n# Redirectors:\n");
			Ctx.Manifest.Append(Ctx.Redirectors);
		}

#if WITH_EDITORONLY_DATA
		// If we generated any reflection data, commit that back to DDC
		if (!PendingWrites.IsEmpty())
		{
			if (UE::DerivedData::ICache* DDCCache = UE::DerivedData::TryGetCache())
			{
				TRACE_CPUPROFILER_EVENT_SCOPE(FSolarisModule::GenerateAssetManifest::DDCPut);
				TArray<UE::DerivedData::FCachePutValueRequest> PutRequests;
				PutRequests.Reserve(PendingWrites.Num());
				for (FDDCPendingWrite& Write : PendingWrites)
				{
					TArray<uint8> Bytes;
					SerializeDDCPayload(Write.Payload, Bytes);
					FSharedBuffer Buffer = MakeSharedBufferFromArray(MoveTemp(Bytes));
					UE::DerivedData::FCachePutValueRequest& Req = PutRequests.AddDefaulted_GetRef();
					Req.Name = Write.ObjectPath;
					Req.Key = Write.Key;
					Req.Value = UE::DerivedData::FValue::Compress(Buffer);
				}

				// No need to block on this cache write request
				UE::DerivedData::FRequestOwner PutOwner(UE::DerivedData::EPriority::Normal);
				PutOwner.KeepAlive();
				DDCCache->PutValue(PutRequests, PutOwner);
			}
		}
#endif
	}

	OutDigestNotes = Ctx.DigestNotesText.MoveToString();

	// NOTE: (yiliang.siew) This debugging functionality should not be enabled in production builds.
	CUTF8String Manifest = Ctx.Manifest.MoveToString();
	const bool bLogAssetManifest = Verse::CVarLogAssetManifest.GetValueOnAnyThread();
	if (bLogAssetManifest)
	{
		UE_LOGF(LogSolaris, Log, "Asset manifest for package: %s:\n%s\n", PackageName.AsCString(), Manifest.AsCString());
	}
	const bool bWriteAssetManifest = Verse::CVarWriteAssetManifest.GetValueOnAnyThread();
	if (bWriteAssetManifest)
	{
		const FString DebugAssetManifestFilename = FPaths::ProjectIntermediateDir() / TEXT("DebugAssetManifest") / FULangConversionUtils::ULangStrToFString(PackageName) / TEXT("assets.verse");
		IFileManager& FileManager = IFileManager::Get();
		if (ensureMsgf(FFileHelper::SaveStringToFile(FULangConversionUtils::ULangStrToFString(Manifest),
			*DebugAssetManifestFilename, FFileHelper::EEncodingOptions::AutoDetect, &FileManager, FILEWRITE_AllowRead), TEXT("Failed to write debug asset manifest for package: %hs!"),
			PackageName.AsCString()))
		{
			UE_LOGF(LogSolaris, Log, "Wrote asset manifest for package: %s: to: %ls", PackageName.AsCString(), *FPaths::ConvertRelativePathToFull(DebugAssetManifestFilename));
		}
	}

	return Manifest;
}

void FKnownAssetTypesImpl::ReflectAssetsForModule(
	FGeneratorContext& Ctx,
	Verse::FIndent Indent,
	const FModule& Module
#if WITH_EDITORONLY_DATA
	, const TMap<UE::FSharedString, FPerAssetDDCPayload>& CachedPayloads
	, TArray<FDDCPendingWrite>& PendingWrites
#endif
) const
{
	using namespace Verse::AssetReflection;

	// Generate the current path and validity of the module definition
	const bool bIsSubModule = !Module.IsRootModule();
	Verse::FIndent ChildrenIndent = bIsSubModule ? Indent[1] : Indent;

	FString CurrentFullPath;
	const bool bIsValidModulePath = Module.bIsValid;

	// Add the module declaration to the output
	if (bIsSubModule)
	{
		CurrentFullPath = Module.ParentPath.IsEmpty() ? Module.Name : FString::Printf(TEXT("%s.%s"), *Module.ParentPath, *Module.Name);

		// Fully qualify modules: `(/Org.com/A/B:)C` where A.B is the ParentPath of C
		uLang::CUTF8String ModuleQualifier;
		if (Verse::CVarFullyQualifyModulesInManifest.GetValueOnAnyThread())
		{
			if (Module.ParentPath.IsEmpty())
			{
				ModuleQualifier = uLang::CUTF8String{ "(%s:)", *Ctx.PackageVersePath };
			}
			else
			{
				ModuleQualifier = uLang::CUTF8String{ "(%s/%s:)",
					*Ctx.PackageVersePath,
					*FULangConversionUtils::FStringToULangStr(Module.ParentPath.Replace(TEXT("."), TEXT("/")))
				};
			}
		}

		// The redirector block is appended to this same manifest below, so a module with redirectors ends up
		// declared twice in it, as two partial definitions of one module:
		//
		//	@available{MinUploadedAtFNVersion := 4310}
		//	Nested<public> := module:
		//	    <assets>
		//
		//	# Redirectors:
		//	@available{MinUploadedAtFNVersion := 4310}
		//	Nested<public> := module:
		//
		// Every part has to agree on @available, and a part carrying none counts as disagreeing, so both get it.
		//
		// An invalid module path is commented out below rather than dropped, and an attribute has to prefix a
		// definition, so there is nothing to gate in that case.
		const int32 ModuleVersion = bIsValidModulePath ? GetModuleAvailableVersion(Ctx, Module) : -1;
		AppendAvailableAttribute(Ctx, Ctx.Manifest, Indent, ModuleVersion);
		AppendAvailableAttribute(Ctx, Ctx.Redirectors, Indent, ModuleVersion);

		const uLang::CUTF8String ModuleDefinition("%s%s%s%s%s := module:\n",
			*Indent,
			bIsValidModulePath ? "" : "# ", // Comment out invalid module paths
			*ModuleQualifier,
			*FULangConversionUtils::FStringToULangStr(Module.Name),
			Module.IsPublic() ? "<public>" : "");

		Ctx.Manifest.Append(ModuleDefinition);
		Ctx.Redirectors.Append(ModuleDefinition);
	}

	for (const FString& Note : Module.Notes)
	{
		Ctx.DigestNotesText << '\n' << *ChildrenIndent << "<#> " << Note << '\n';
	}

	for (const TTuple<FString, FModuleAsset>& KV : Module.Assets)
	{
		const FModuleAsset& ModuleAsset = KV.Value;
		if (bIsValidModulePath && ModuleAsset.ValidationState == EAssetValidationState::Valid)
		{
#if WITH_EDITORONLY_DATA
			if (ModuleAsset.bIsDDCCached)
			{
				const FString ObjectPath = ModuleAsset.Asset.Data.GetObjectPathString();
				if (const FPerAssetDDCPayload* Cached = CachedPayloads.FindByHash(GetTypeHash(ObjectPath), FStringView(ObjectPath)))
				{
#if WITH_EDITOR && WITH_VERSE_COMPILER
					// Verse can reach every asset the manifest defines, whether or not reflection loaded it.
					if (!Cached->VerseDefinition.IsEmpty())
					{
						Verse::AssetReflection::RequestCookPackage(ModuleAsset.Asset.Data.PackageName);
					}
#endif
					AppendAvailableAttribute(Ctx, Ctx.Manifest, ChildrenIndent, GetAssetAvailableVersion(Ctx, ModuleAsset.Asset));
					Ctx.Manifest.Append(TCHAR_TO_UTF8(*Cached->VerseDefinition));
					Ctx.Redirectors.Append(TCHAR_TO_UTF8(*Cached->RedirectorCode));
					for (const FString& Path : Cached->UsingPaths)
					{
						Ctx.UsingPaths.Add(FULangConversionUtils::TCharToULangStr(*Path));
					}
					for (const FString& Dep : Cached->DependencyPackages)
					{
						Ctx.OutDependencyPackages.Add(FULangConversionUtils::TCharToULangStr(*Dep));
					}
					for (const FString& Import : Cached->ClassImports)
					{
						Ctx.OutClassImports.Add(FSoftObjectPath(Import));
					}
					continue;
				}
			}
#endif

			// If we have no DDC hit, use local builders to capture per-asset output
			// generated in Fragment.Function() below, and append it to our context after
			uLang::CUTF8StringBuilder LocalManifest;
			uLang::CUTF8StringBuilder LocalRedirectors;
			uLang::CUTF8StringBuilder LocalDigestNotes;
			TSet<uLang::CUTF8String> LocalUsingPaths;
			TSet<uLang::CUTF8String> LocalDependencyPackages;
			TSet<FSoftObjectPath> LocalClassImports;

			for (const FInstancedAssetQueryOutput::FFragment& Fragment : ModuleAsset.Fragments)
			{
				FInstancedAssetReflectionInput Input =
				{
					.Asset = ModuleAsset.Asset,
					.Definitions = TArrayView<const FDefinition>(ModuleAsset.Definitions.GetData() + Fragment.BeginDefinitions, Fragment.EndDefinitions - Fragment.BeginDefinitions),
					.AssetsConfig = *Ctx.AssetsConfig,
					.PackageVersePath = Ctx.PackageVersePath,
					.ReservedWords = Ctx.ReservedWords,
					.VerseUploadedAtFNVersion = Ctx.VerseUploadedAtFNVersion,
					.CurrentPath = FULangConversionUtils::FStringToULangStr(CurrentFullPath),
					.Indent = ChildrenIndent,
					.RootModule = Module.GetRootModule(),
					.bIsValidModulePath = bIsValidModulePath,
					.bProjectRequiresInternalAPI = Ctx.bProjectRequiresInternalAPI,
					.bIsSceneGraphEnabled = Ctx.bIsSceneGraphEnabled,
					.bIsSceneGraphAnimationEnabled = Ctx.bIsSceneGraphAnimationEnabled,
					.bIsSkeletalMeshAsComponentEnabled = Ctx.bIsSkeletalMeshAsComponentEnabled,
					.bDefsInClasses = Ctx.bDefsInClasses,
				};

				FInstancedAssetReflectionOutput Output =
				{
					.Manifest = LocalManifest,
					.DigestNotes = LocalDigestNotes,
					.Redirectors = LocalRedirectors,
					.UsingPaths = LocalUsingPaths,
					.DependencyPackages = LocalDependencyPackages,
					.ClassImports = LocalClassImports,
				};

				Fragment.Function(Output, Input);
			}

#if WITH_EDITOR && WITH_VERSE_COMPILER
			// Verse can reach every asset the manifest defines, whether or not reflection loaded it.
			if (LocalManifest.IsFilled())
			{
				Verse::AssetReflection::RequestCookPackage(ModuleAsset.Asset.Data.PackageName);
			}
#endif
			AppendAvailableAttribute(Ctx, Ctx.Manifest, ChildrenIndent, GetAssetAvailableVersion(Ctx, ModuleAsset.Asset));
			Ctx.Manifest.Append(LocalManifest);
			Ctx.Redirectors.Append(LocalRedirectors);
			Ctx.DigestNotesText.Append(LocalDigestNotes);
			for (const uLang::CUTF8String& Path : LocalUsingPaths)
			{
				Ctx.UsingPaths.Add(Path);
			}
			for (const uLang::CUTF8String& Dep : LocalDependencyPackages)
			{
				Ctx.OutDependencyPackages.Add(Dep);
			}
			for (const FSoftObjectPath& Import : LocalClassImports)
			{
				Ctx.OutClassImports.Add(Import);
			}

#if WITH_EDITORONLY_DATA
			// Queue DDC write for this asset
			const FString ObjectPath = ModuleAsset.Asset.Data.GetObjectPathString();
			FSetElementId AssetDDCKeyId = Ctx.AssetDDCKeys.FindIdByHash(GetTypeHash(ObjectPath), FStringView(ObjectPath));
			if (Ctx.AssetDDCKeys.IsValidId(AssetDDCKeyId))
			{
				const TPair<UE::FSharedString, UE::DerivedData::FCacheKey>& Pair = Ctx.AssetDDCKeys.Get(AssetDDCKeyId);
				const UE::FSharedString& SharedObjectPath = Pair.Key;
				const UE::DerivedData::FCacheKey& DDCKey = Pair.Value;

				FPerAssetDDCPayload NewPayload;
				NewPayload.VerseDefinition = FULangConversionUtils::ULangStrToFString(LocalManifest.MoveToString());
				NewPayload.RedirectorCode = FULangConversionUtils::ULangStrToFString(LocalRedirectors.MoveToString());
				for (const uLang::CUTF8String& Path : LocalUsingPaths)
				{
					NewPayload.UsingPaths.Add(FULangConversionUtils::ULangStrToFString(Path));
				}
				for (const uLang::CUTF8String& Dep : LocalDependencyPackages)
				{
					NewPayload.DependencyPackages.Add(FULangConversionUtils::ULangStrToFString(Dep));
				}
				for (const FSoftObjectPath& Import : LocalClassImports)
				{
					NewPayload.ClassImports.Add(Import.ToString());
				}
				PendingWrites.Emplace(SharedObjectPath, DDCKey, MoveTemp(NewPayload));
			}
#endif
		}
		else if(ModuleAsset.Asset.GetAccessLevel() != Verse::AssetReflection::EAccessLevel::EpicInternal)
		{
			FString AssetName = ModuleAsset.Asset.GetAssetName();
			switch (ModuleAsset.ValidationState)
			{
			case EAssetValidationState::InvalidModulePaths:
				Ctx.SkippedAssets.InvalidModulePaths.Emplace(AssetName, CurrentFullPath); break;
			case EAssetValidationState::InvalidIdentifiers:
				Ctx.SkippedAssets.InvalidIdentifiers.Emplace(AssetName, CurrentFullPath); break;
			case EAssetValidationState::ConflictingModules:
				Ctx.SkippedAssets.ConflictingModules.Emplace(AssetName, CurrentFullPath); break;
			case EAssetValidationState::Duplicate:
				break;
			case EAssetValidationState::Unknown:
			default:
				Ctx.SkippedAssets.Unknowns.Emplace(AssetName, CurrentFullPath); break;
			}
		}
	}

	for (const FModuleAsset& Duplicate : Module.DuplicateAssets)
	{
		Ctx.SkippedAssets.Duplicates.Emplace(Duplicate.Asset.GetAssetName(), CurrentFullPath);
	}

	// Then recurse into submodules of this module
	for (const TPair<FString, FModule>& Submodule : Module.Submodules)
	{
		ReflectAssetsForModule(Ctx, ChildrenIndent, Submodule.Value
#if WITH_EDITORONLY_DATA
			, CachedPayloads
			, PendingWrites
#endif
		);
	}
}

bool FKnownAssetTypesImpl::IsAssetTypeReflectable(const FGeneratorContext& Ctx, const FAssetType& AssetType) const
{
	if (Ctx.bReflectTypesFromAllPlugins)
	{
		return true;
	}

	const FVniPackageDesc* PackageDesc = AssetType.ClassDesc.VersePackageDesc;
	return PackageDesc && PackageDesc->Name.MountPointName
		&& (Verse::Names::IsEngineMountPoint(PackageDesc->Name.MountPointName)
			|| Ctx.CachedUseAssetTypesFromPlugins.Contains(FString(PackageDesc->Name.MountPointName)));
}

const Verse::AssetReflection::FAssetType* FKnownAssetTypesImpl::FindReflectableAssetType(FGeneratorContext& Ctx, const FAssetData& Asset, const FTopLevelAssetPath& AssetClassPath) const
{
	const FAssetType* AssetType = TranslationMap.Find(AssetClassPath);
	if (AssetType && !IsAssetTypeReflectable(Ctx, *AssetType))
	{
		UE_LOGF(LogSolaris, Log,
			"Asset reflection for package `%ls` will not reflect asset `%ls` as Verse asset type `%ls` from Verse package `%ls`: the plugin that owns that type is not a dependency of this plugin.",
			*FULangConversionUtils::ULangStrToFString(Ctx.PackageName), *Asset.GetObjectPathString(), AssetType->ClassDesc.UEName, AssetType->ClassDesc.VersePackageName);
		return nullptr;
	}
	return AssetType;
}

// Given an asset class path, return the FAssetType of that class or of its nearest known superclass
const Verse::AssetReflection::FAssetType* FKnownAssetTypesImpl::FindAssetTypeForClass(FGeneratorContext& Ctx, const FAssetData& Asset, const FTopLevelAssetPath& AssetClassPath) const
{
	const FAssetType* AssetType = FindReflectableAssetType(Ctx, Asset, AssetClassPath);
	if (!AssetType)
	{
		// If this class is unknown see if any of its superclasses are known
		UClass* Class = FindObject<UClass>(AssetClassPath);
		if (Class)
		{
			// Only allow this for compiled-in classes not BPGCs since those have unpredictable lifetimes
			UPackage* ClassPackage = Class->GetOutermost();
			if (ClassPackage && ClassPackage->HasAnyPackageFlags(PKG_CompiledIn) && ::FPackageName::IsScriptPackage(ClassPackage->GetName()))
			{
				// Once we found a compiled-in script class, assume that all parents are also compiled-in
				do
				{
					Class = Class->GetSuperClass();
					if (!Class || Class == UObject::StaticClass())
					{
						break;
					}
					AssetType = FindReflectableAssetType(Ctx, Asset, Class->GetClassPathName());
				} while (!AssetType);
			}
		}
	}
	return AssetType;
}

// Given an FAssetData instance, return the FArrayType
const Verse::AssetReflection::FAssetType* FKnownAssetTypesImpl::FindAssetType(
	FGeneratorContext& Ctx,
	const FAssetData& Asset,
	const FAssetData& RedirectorTarget) const
{
	const FAssetType* AssetType = FindAssetTypeForClass(Ctx, Asset, Asset.AssetClassPath);

	// Is this a redirector?
	if (Ctx.bAllowRedirectorReflection && (AssetType == nullptr) && Asset.IsRedirector())
	{
		AssetType = FindAssetTypeForClass(Ctx, RedirectorTarget, RedirectorTarget.AssetClassPath);
	}
	return AssetType;
}

// Construct the FModule tree from the collection of binary assets.  The assets will be distributed into the module hierarchy
FRootModule FKnownAssetTypesImpl::SplitAssetsIntoModules(
	FGeneratorContext& Ctx,
	const TArray<FAssetData>& BinaryAssets,
	const TSet<FStringView>& DDCHitAssets) const
{
	using namespace Verse::AssetReflection;

	// Build module hierarchy of assets
	FRootModule RootModule(
		Ctx.PackageVersePath,
		Ctx.ReservedWords,
		Ctx.DefinitionReservedWords,
		Ctx.UsingPaths,
		Ctx.OutDependencyPackages,
		Ctx.VerseUploadedAtFNVersion,
		Verse::FPackageName::GetMountPointName(*FULangConversionUtils::ULangStrToFString(Ctx.PackageName)));

	TArray<FString> PathParts; // Sadly, we need the FStrings to perform searches
	for (const FAssetData& AssetData : BinaryAssets)
	{
		FAssetData RedirectorTargetAssetData = Ctx.bAllowRedirectorReflection && AssetData.IsRedirector() ? ResolveRedirector(AssetData) : AssetData;
		const FAssetType* AssetType = FindAssetType(Ctx, AssetData, RedirectorTargetAssetData);
		if (AssetType == nullptr)
		{
			continue;
		}

		// Generate the asset
		FAsset Asset =
		{
			.Data = AssetData,
			.Type = *AssetType,
			.RedirectorTarget = MoveTemp(RedirectorTargetAssetData),
			.AssetTypeConfig = Ctx.AssetsConfig->GetAssetConfig(AssetType->ClassDesc.UEName),
		};

		// The Query() call below reaches out into any implementor of IInstancedAsset which might internally call PreloadAsset.
		// To prevent those callsites from issuing unnecessary loads, replace the context loading assets with an empty list
		// when we are are processing an asset whose reflection data we can fetch from DDC.
		TSet<FString> DummyLoadingAssets;
		TArray<int> DummyLoadingAssetIds;
		const FString AssetObjectPath = AssetData.GetObjectPathString();
		const bool bIsDDCHit = DDCHitAssets.ContainsByHash(GetTypeHash(AssetObjectPath), AssetObjectPath);
		FInstancedAssetQueryOutput QueryOutput(
			bIsDDCHit ? DummyLoadingAssets : Ctx.LoadingAssets,
			bIsDDCHit ? DummyLoadingAssetIds : Ctx.LoadingAssetIds);

		if (QueryAsset(Ctx, Asset, QueryOutput))
		{
			RootModule.AddAsset(PathParts,
				{
					.Asset = MoveTemp(Asset),
					.Fragments = MoveTemp(QueryOutput.Fragments),
					.Definitions = MoveTemp(QueryOutput.Definitions),
					.bIsDDCCached = bIsDDCHit,
				});
		}
	}
	return RootModule;
}

// Content shipped with the engine or the game: a mount point that isn't a plugin (Engine, Game), or a plugin without Verse or with an
// Epic API Verse scope.  UEFN modules, Epic-internal ones included, always declare a VersePath with a user scope.
static bool IsEpicContentMountPoint(const FString& MountPoint)
{
	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(MountPoint);
	return !Plugin || Plugin->GetVersePath().IsEmpty()
		|| Plugin->GetDescriptor().VerseScope == ::EVerseScope::PublicAPI || Plugin->GetDescriptor().VerseScope == ::EVerseScope::InternalAPI;
}

// A child whose parent lives under another mount point finds no class to inherit from, so each such parent is copied once into a
// submodule standing in for its mount point and the child only declares its overrides.  Copies are reflected parentless: full set.
// The submodule only exists in the generated asset manifest, with no content folder behind it; its classes still make the original
// parent assets, and the project's Verse code can reference them like any other reflected asset.
void FKnownAssetTypesImpl::ReflectExternalParentAssets(FGeneratorContext& Ctx, FRootModule& RootModule) const
{
	using namespace Verse::AssetReflection;
	TRACE_CPUPROFILER_EVENT_SCOPE(FSolarisModule::GenerateAssetManifest::ReflectExternalParentAssets);

	// Never alongside DDC payloads: their per-asset keys don't cover the copies a child resolves against
	if (GEnableVerseExternalParentReflection == 0
		|| (GEnableVerseExternalParentReflection == 2 && !VerseFN::UploadedAtFNVersion::EnableVerseExternalParentReflection(Ctx.VerseUploadedAtFNVersion))
		|| bEnableVerseAssetReflectionDDC || !RootModule.IsRelativeAssetRemappingEnabled())
	{
		return;
	}

	// Epic-internal projects copy from any mount point, as <epic_internal> classes that every child resolves through the access hack.
	// Other projects copy Epic content only, as <scoped> classes for their <scoped> children (see CanInheritExternalParent).
	const bool bHackPublicAccess = RootModule.CanHackPublicAccess();
	const EAccessLevel CopyAccessLevel = bHackPublicAccess ? EAccessLevel::EpicInternal : EAccessLevel::Scoped;
	// A copy is generated for this module, at the access level above, so the same parent copied into another module produces
	// different output.
	const uint32 ExternalParentContextHash = HashCombine(FCrc::MemCrc32(Ctx.PackageVersePath.AsCString(), Ctx.PackageVersePath.ByteLen()), static_cast<uint32>(CopyAccessLevel));

	// Keyed by mount point, then by object path, so that the output doesn't depend on traversal order
	TSortedMap<FString, TSortedMap<FString, FSoftObjectPath>> ParentsByMountPoint;
	TArray<const FModule*> PendingModules{ &RootModule };
	while (!PendingModules.IsEmpty())
	{
		const FModule* Module = PendingModules.Pop();
		for (const TPair<FString, FModule>& Submodule : Module->Submodules)
		{
			PendingModules.Add(&Submodule.Value);
		}

		for (const TPair<FString, FModuleAsset>& KV : Module->Assets)
		{
			const FModuleAsset& ModuleAsset = KV.Value;
			if (ModuleAsset.ValidationState != EAssetValidationState::Valid)
			{
				continue;
			}

			const FSoftObjectPath ParentPath = FindInstancedAssetMapping(&ModuleAsset.Asset.Type)->GetParentAsset(ModuleAsset.Asset.Data, RootModule);
			if (ParentPath.IsNull())
			{
				continue;
			}

			const FString ParentMountPoint = ::FPackageName::SplitPackageNameRoot(ParentPath.GetLongPackageFName(), nullptr);
			if (ParentMountPoint != RootModule.MountPoint
				&& (bHackPublicAccess || IsEpicContentMountPoint(ParentMountPoint))
				&& RootModule.CanInheritExternalParent(ModuleAsset.Asset.GetAccessLevel()))
			{
				ParentsByMountPoint.FindOrAdd(ParentMountPoint).Add(ParentPath.ToString(), ParentPath);
			}
		}
	}

	// A preload requested after the flush in GenerateAssetManifest would not be waited on, so the parents' preloads are flushed
	// here, together once every parent has been queried, so that their loads overlap.
	const int32 NumLoadingAssetIds = Ctx.LoadingAssetIds.Num();
	for (const TPair<FString, TSortedMap<FString, FSoftObjectPath>>& MountPointParents : ParentsByMountPoint)
	{
		TArray<FModuleAsset> ExternalParents;
		for (const TPair<FString, FSoftObjectPath>& ParentByPath : MountPointParents.Value)
		{
			// Not loaded when its child was answered from the asset reflection cache, and the parent may be too: it is only
			// loaded below if its query misses. One the registry doesn't know is loaded to describe it.
			FAssetData RegistryData = FAssetRegistryModule::GetRegistry().GetAssetByObjectPath(ParentByPath.Value);
			if (!RegistryData.IsValid())
			{
				const UObject* Parent = ParentByPath.Value.TryLoad();
				if (Parent == nullptr)
				{
					UE_LOGF(LogSolaris, Warning, "Asset reflection could not load external parent '%ls' from mount point '%ls', so it is not copied into the module.", *ParentByPath.Key, *MountPointParents.Key);
					continue;
				}
				RegistryData = FAssetData(Parent, FAssetData::ECreationFlags::SkipAssetRegistryTagsGathering);
			}

			FAssetData& ParentData = *Ctx.ExternalParentAssetData.Emplace_GetRef(MakeUnique<FAssetData>(MoveTemp(RegistryData)));
			// The copy takes the project-wide access chosen above, whatever the parent's own; Scoped is Private in package-flag terms
			ParentData.PackageFlags = CopyAccessLevel == EAccessLevel::Scoped
				? ParentData.PackageFlags | PKG_NotExternallyReferenceable
				: (ParentData.PackageFlags & ~PKG_NotExternallyReferenceable) | PKG_AccessSpecifierEpicInternal;

			const FAssetType* AssetType = FindAssetType(Ctx, ParentData, ParentData);
			if (AssetType == nullptr)
			{
				continue;
			}

			FAsset Asset =
			{
				.Data = ParentData,
				.Type = *AssetType,
				.RedirectorTarget = ParentData,
				.AssetTypeConfig = Ctx.AssetsConfig->GetAssetConfig(AssetType->ClassDesc.UEName),
			};

			// A copy is only worth emitting when it yields a class for the children to inherit from.
			FInstancedAssetQueryOutput QueryOutput(Ctx.LoadingAssets, Ctx.LoadingAssetIds);
			const bool bGeneratesType = QueryAsset(Ctx, Asset, QueryOutput, ExternalParentContextHash)
				&& QueryOutput.Definitions.ContainsByPredicate([](const FDefinition& Definition) { return Definition.Kind == EAssetDeclKind::Type; });
			if (bGeneratesType)
			{
				ExternalParents.Add(FModuleAsset
					{
						.Asset = MoveTemp(Asset),
						.Fragments = MoveTemp(QueryOutput.Fragments),
						.Definitions = MoveTemp(QueryOutput.Definitions),
					});
			}
		}

		// Prefixed to keep clear of authored identifiers, which aren't checked: only generated names and keywords are
		const FString ModuleName = UE::Core::MakeValidVerseIdentifier(TEXT("ExternalParent_") + MountPointParents.Key);
		RootModule.AddExternalParentAssets(ModuleName, MoveTemp(ExternalParents));
	}
	if (Ctx.LoadingAssetIds.Num() > NumLoadingAssetIds)
	{
		FlushAsyncLoading(MakeArrayView(Ctx.LoadingAssetIds).RightChop(NumLoadingAssetIds));
	}

	UE_CLOGF(!RootModule.ExternalParentFolders.IsEmpty(), LogSolaris, Log, "Asset reflection copied %d parents from other mount points into package %s", RootModule.ExternalParentFolders.Num(), Ctx.PackageName.AsCString());
}

} // namespace Verse::Assets::Private

namespace Verse::Assets
{
	TUniquePtr<FKnownAssetTypes> FKnownAssetTypes::MakeInstance()
	{
		return TUniquePtr<FKnownAssetTypes>(new Private::FKnownAssetTypesImpl());
	}
} // namespace Verse::Assets

#endif //  WITH_VERSE_COMPILER || defined(__INTELLISENSE__)
