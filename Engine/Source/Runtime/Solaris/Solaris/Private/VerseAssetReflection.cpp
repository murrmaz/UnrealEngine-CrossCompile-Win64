// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VerseAssetReflection.h"
#include "VerseAssetReflectionPass.h"
#include "VerseAssetsConfig.h"
#include "VerseVM/VVMNames.h"
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "CoreGlobals.h"
#include "SolarisLogging.h"
#include "VerseAssetCookRequests.h"

#include "HAL/IConsoleManager.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/CommandLine.h"
#include "Misc/PackageName.h"
#include "Misc/Parse.h"
#include "Misc/ScopeLock.h"
#include "ULangUEUtils.h"

#if WITH_VERSE_COMPILER || defined(__INTELLISENSE__)

namespace Verse::AssetReflection
{

static TAutoConsoleVariable<bool> CVarbCorrectTargetHandling(
	TEXT("verse.reflection.CorrectTargetHandling"),
	true,
	TEXT("-"));

const TCHAR* ToString(ESuffix Suffix)
{
	switch (Suffix)
	{
	case ESuffix::None:
		return TEXT("");

	case ESuffix::Asset:
		return TEXT("_asset");

	default:
		checkNoEntry();
		return TEXT("");
	}
}
FString GetResolvedObjectPathString(const FAsset& Asset)
{
	if (Asset.Type.AssetReflectionOverride != nullptr)
	{
		return Asset.GetObjectPathString();
	}

	if (Asset.Data.IsRedirector() && Asset.RedirectorTarget.IsValid())
	{
		return Asset.RedirectorTarget.GetObjectPathString();
	}

	const FSoftObjectPath SoftObjectPath = Asset.Data.GetSoftObjectPath();
	return GetResolvedObjectPathString(SoftObjectPath);
}

TMulticastDelegate<void(TConstArrayView<FAssetData> Assets)>& OnReflectionPassBegin()
{
	static TMulticastDelegate<void(TConstArrayView<FAssetData> Assets)> Delegate;
	return Delegate;
}

FSimpleMulticastDelegate& OnReflectionPassEnd()
{
	static FSimpleMulticastDelegate Delegate;
	return Delegate;
}

FString GetResolvedObjectPathString(const FSoftObjectPath& SoftObjectPath)
{
	if (SoftObjectPath.IsNull())
	{
		return FString();
	}

	if (IAssetRegistry* AssetRegistry = IAssetRegistry::Get())
	{
		return AssetRegistry->GetRedirectedObjectPath(SoftObjectPath).ToString();
	}

	return SoftObjectPath.ToString();
}

FString FAsset::GetObjectPathString() const
{
	return Type.AssetReflectionOverride ? Type.AssetReflectionOverride->GetAssetObjectPath(Data) : Data.GetObjectPathString();
}

FString FAsset::GetAssetName(ESuffix InSuffix/* = ESuffix::None */) const
{
	FString AssetName = Type.AssetReflectionOverride ? Type.AssetReflectionOverride->GetAssetName(Data) : Data.AssetName.ToString();
	AssetName += ToString(InSuffix);
	return AssetName;
}

UObject* FAsset::LoadObjectInternal() const
{
#if WITH_EDITOR
	// Loaded or found, the asset is one reflection reads, which a DLC plugin cook cooks only by request.
	RequestCookPackage(Data.PackageName);
#endif
	FString ObjectPath = Data.GetObjectPathString();
	UObject* Object = ::FindObject<UObject>(nullptr, *ObjectPath);
	if (Object == nullptr)
	{
		UE_LOGF(LogSolaris, Log, "Asset reflection is loading the asset '%ls' on demand. Please use PreloadAsset to load all assets asynchronously.", *ObjectPath);
		Object = ::LoadObject<UObject>(nullptr, *ObjectPath);
	}
	return Object;
}

static EAccessLevel CombineAccessLevels(EAccessLevel TypeAccessLevel, EAssetAccessSpecifier DataAccessLevel)
{
	// IMPORTANT:
	// This is an exception to the simple rules below.  For internal projects that have access type
	// <epic_internal> types, it is possible to create private UASSETS that will use those <epic_internal>
	// types for asset reflection.
	//
	// If we were to mark generated types (i.e. MakeAsset) as <scoped>, then we will get compile errors regarding
	// a mismatch between the generate type being <scoped> while the type is <epic_internal>.  <epic_internal> is
	// not a superset of <scoped>.
	//
	// To prevent this problem, we will continue to mark those definitions as <epic_internal> which technically
	// means it will leak internally.
	if (TypeAccessLevel == EAccessLevel::EpicInternal && DataAccessLevel == EAssetAccessSpecifier::Private)
	{
		return EAccessLevel::EpicInternal;
	}

	// TODO SOL-8776:
	// This code tries hard to combine the two access levels into a common one.  The current algorithm is based
	// on the notion that there is some natural order to the access levels which isn't true.  Future modification
	// will probably be needed.
	check(TypeAccessLevel != EAccessLevel::Inherit);
	if (TypeAccessLevel == EAccessLevel::Scoped || DataAccessLevel == EAssetAccessSpecifier::Private)
	{
		return EAccessLevel::Scoped;
	}
	if (TypeAccessLevel == EAccessLevel::EpicInternal || DataAccessLevel == EAssetAccessSpecifier::EpicInternal)
	{
		return EAccessLevel::EpicInternal;
	}
	if (TypeAccessLevel == EAccessLevel::Public || DataAccessLevel == EAssetAccessSpecifier::Public)
	{
		return EAccessLevel::Public;
	}
	checkNoEntry();
	return EAccessLevel::Scoped;
}

EAccessLevel FAsset::GetAccessLevel() const
{
	EAccessLevel TypeAccessLevel = Type.GetAccessLevel();

	// Redirectors generate an alias that must take the target's data access specifier.
	const FAssetData& DataToUse = (Data.IsRedirector() && RedirectorTarget.IsValid()) ? RedirectorTarget : Data;
	return CombineAccessLevels(TypeAccessLevel, DataToUse.GetAssetAccessSpecifier());
}

uLang::CUTF8String FDefinition::GetNameAndAccessAsString(const FInstancedAssetReflectionInput& Input) const
{
	return uLang::CUTF8String("%s%s",
		TCHAR_TO_UTF8(*Name),
		*Input.GetAccessSpecifier(AccessLevel)
	);
}

bool FInstancedAssetQueryInput::ShouldReflectType(bool bHasAccessToInstancedAsset) const
{
	const bool bIsTypePublic = Asset.Type.GetAccessLevel() == EAccessLevel::Public;
	const bool bIsAvailableAtUploadedVersion = Asset.AssetTypeConfig != nullptr && Asset.AssetTypeConfig->IsAssetAvailableAtUploadedFNVersion(VerseUploadedAtFNVersion);

	// The asset can be reflected:
	// - Always when the project has internal access
	// or
	// - The asset is listed in VerseAssetsConfig
	// - If we have an upload version (content worker normally) then only if the version supports this new asset (the version is defined in the ini files)
	// - If the asset is public, or if it can have access to the instanced asset
	return bProjectRequiresInternalAPI || (bIsAvailableAtUploadedVersion && (bIsTypePublic || bHasAccessToInstancedAsset));
}

void FInstancedAssetQueryOutput::AddFragment(std::initializer_list<FDefinition>&& InDefinitions, const FFragmentFunction& InFunction)
{
	int32 BeginDefinitions = Definitions.Num();
	Definitions.Append(MoveTemp(InDefinitions));
	int32 EndDefinitions = Definitions.Num();
	Fragments.Emplace(
		FFragment
		{
			.Function = InFunction,
			.BeginDefinitions = BeginDefinitions,
			.EndDefinitions = EndDefinitions,
		});
}

// Helper to get VersePath from an asset's package name
static bool GetVerseNameAndPathForPackage(FName PackageName, uLang::CUTF8String& OutName, uLang::CUTF8String& OutPath)
{
	FString PackageNameStr = PackageName.ToString();
	FStringView MountPointName = ::FPackageName::SplitPackageNameRoot(PackageNameStr, nullptr);

	if (!MountPointName.IsEmpty())
	{
		IPluginManager& PluginManager = IPluginManager::Get();
		TSharedPtr<IPlugin> Plugin = PluginManager.FindPlugin(FString(MountPointName));

		if (Plugin.IsValid() && !Plugin->GetVersePath().IsEmpty())
		{
			OutName = FULangConversionUtils::TCharToULangStr(*Verse::Names::GetVersePackageNameForAssets(MountPointName));
			OutPath = FULangConversionUtils::FStringToULangStr(Plugin->GetVersePath());
			return true;
		}
	}

	return false;
}

static void AddRedirectorAliasFragmentInternal(FInstancedAssetQueryOutput& QueryOutput, ESuffix Suffix, TOptional<EAccessLevel> AccessLevel, FString Type)
{
	QueryOutput.AddFragment(
		{},
		[Suffix, AccessLevel, Type = MoveTemp(Type)](FInstancedAssetReflectionOutput& Output, const FInstancedAssetReflectionInput& Input)
		{
			using namespace Verse::Formatting;

			FString TargetModuleSubpath = Input.Asset.RedirectorTarget.PackageName.ToString();
			{
				// Convert from UE path to Verse target path
				// From: /VerseModule/Folder1/Folder2/AssetName
				// To:   Folder1.Folder2.AssetName

				TargetModuleSubpath.ReplaceCharInline('/', '.');
				TargetModuleSubpath.RemoveFromStart(TEXT("."));

				int32 FirstPeriodIndex;
				if (ensure(TargetModuleSubpath.FindChar(TEXT('.'), FirstPeriodIndex)))
				{
					// Remove the VerseModule from the path, as it is part of the target qualifier below.
					// Note the the qualified verse module is more complex than the UE-facing version in this string.
					TargetModuleSubpath.RightChopInline(FirstPeriodIndex + 1);
				}
			}

			// For classes, the type is deduced automatically with ":=", but for "variables", we need to supply the type.
			// Asset variables are given a suffix "_asset". Does not apply to "classes", e.g. mesh_component.
			const TCHAR* SourceType = !Type.IsEmpty() ? *Type : Suffix == ESuffix::Asset ? Input.Asset.Type.ClassDesc.VerseScopeName : TEXT("");

			Output.Redirectors << '\n';
			if (Input.Asset.AssetTypeConfig && Input.Asset.AssetTypeConfig->MinUploadedAtFNVersion > 0)
			{
				Output.Redirectors.AppendFormat("%s@available{MinUploadedAtFNVersion := %u}\n", *Input.Indent, Input.Asset.AssetTypeConfig->MinUploadedAtFNVersion);
				Output.UsingPaths.Add("/Verse.org/Native");
				Output.DependencyPackages.Add("Verse/Verse");
			}
			Output.Redirectors << *Input.Indent << "@deprecated{Message := \"This asset has been renamed or moved.\"}\n";
			Output.Redirectors
				<< *Input.Indent << TId(*Input.GetFullPath(), *Input.Asset.Data.AssetName.ToString(), Suffix) << Input.AccessFmt(AccessLevel.Get(Input.Asset.GetAccessLevel())) << ':' << SourceType << "= ";

			bool bUsedTargetPath = false;
			if (CVarbCorrectTargetHandling.GetValueOnAnyThread())
			{
				uLang::CUTF8String TargetVersePackageName;
				uLang::CUTF8String TargetVersePath;
				if (GetVerseNameAndPathForPackage(Input.Asset.RedirectorTarget.PackageName, TargetVersePackageName, TargetVersePath))
				{
					if (TargetVersePath != Input.PackageVersePath)
					{
						// Redirecting across package boundaries, so we need a using statement and a dependency for the alias to be valid.
						Output.UsingPaths.FindOrAdd(TargetVersePath);
						Output.DependencyPackages.FindOrAdd(TargetVersePackageName);
					}

					Output.Redirectors << TId(*TargetVersePath, *TargetModuleSubpath, Suffix);

					bUsedTargetPath = true;
				}
			}

			if (!bUsedTargetPath)
			{
				Output.Redirectors << TId(*Input.PackageVersePath, *TargetModuleSubpath, Suffix);
			}

			Output.Redirectors << "\n\n";
		});
}

void FInstancedAssetQueryOutput::AddRedirectorAliasFragment(const FAliasParams& Params)
{
	AddRedirectorAliasFragmentInternal(*this, ESuffix::None, Params.AccessLevel, Params.Type);
}

void FInstancedAssetQueryOutput::AddAssetRedirectorAliasFragment()
{
	AddRedirectorAliasFragmentInternal(*this, ESuffix::Asset, NullOpt, FString());
}

void FInstancedAssetQueryOutput::AddMakeAssetFragment(
	const FInstancedAssetQueryInput& Input)
{
	AddMakeAssetFragment(Input, Input.GetDefaultMakeAssetType());
}

void FInstancedAssetQueryOutput::AddMakeAssetFragment(
	const FInstancedAssetQueryInput& Input,
	Verse::AssetReflection::EMakeAssetType MakeAssetType)
{
	using namespace Verse::AssetReflection;
	using namespace Verse::Formatting;

	ESuffix Suffix;
	switch (MakeAssetType)
	{
	case EMakeAssetType::None:
		return;
	case EMakeAssetType::OriginalName:
		Suffix = ESuffix::None;
		break;
	case EMakeAssetType::AssetSuffix:
		Suffix = ESuffix::Asset;
		break;
	default:
		checkNoEntry();
		return;
	}

	// Generate the MakeAsset if needed
	FString AssetName = Input.Asset.GetAssetName(Suffix);
	EAccessLevel AccessLevel = Input.Asset.GetAccessLevel();
	AddFragment(
		// This fragment emits a value of the form "Name<access>:type = MakeAsset(...)", not a class.
		FDefinition{ .Name = AssetName, .AccessLevel = AccessLevel, .Kind = EAssetDeclKind::Value },
		[](FInstancedAssetReflectionOutput& Output, const FInstancedAssetReflectionInput& Input)
		{
			check(Input.Definitions.Num() == 1);
			const FDefinition& Definition = Input.Definitions[0];

			if (Input.Asset.AssetTypeConfig && Input.Asset.AssetTypeConfig->MinUploadedAtFNVersion > 0)
			{
				Output.Manifest.AppendFormat("%s@available{MinUploadedAtFNVersion := %u}\n", *Input.Indent, Input.Asset.AssetTypeConfig->MinUploadedAtFNVersion);
				Output.UsingPaths.Add("/Verse.org/Native");
				Output.DependencyPackages.Add("Verse/Verse");
			}

			Output.Manifest
				<< *Input.Indent
				<< *Definition.Name << Input.AccessFmt(Definition.AccessLevel) << ':' << Input.Asset.Type.PublifiedClassIdFmt()
				<< " = " << TMakeAsset(Input.Asset.Type.ClassIdFmt(), *GetResolvedObjectPathString(Input.Asset)) << "\n\n";
		});
}

#if WITH_EDITOR
namespace Private
{
	/** Guards GRequestedCookPackages; RequestCookPackage is called from any thread. */
	FCriticalSection GRequestedCookPackagesLock;
	/** Packages recorded by RequestCookPackage, taken by TakeRequestedCookPackages. */
	TSet<FName> GRequestedCookPackages;
}

bool IsCookingDLCPlugin()
{
	static const bool bIsCookingDLCPlugin = []() -> bool
	{
		if (!IsRunningCookCommandlet())
		{
			return false;
		}
		const TCHAR* CommandLine = FCommandLine::Get();
		FString DLCName;
		FParse::Value(CommandLine, TEXT("DLCNAME="), DLCName);
		// Without -DlcPluginOnly the cook can include other plugins' packages, so it keeps the startup packages it would cook.
		const bool bIsDlcPluginOnly = FParse::Param(CommandLine, TEXT("DlcPluginOnly"));
		return !DLCName.IsEmpty() && bIsDlcPluginOnly;
	}();
	return bIsCookingDLCPlugin;
}

void RequestCookPackage(FName PackageName)
{
	if (!IsCookingDLCPlugin())
	{
		return;
	}
	FScopeLock Lock(&Private::GRequestedCookPackagesLock);
	Private::GRequestedCookPackages.Add(PackageName);
}

TSet<FName> TakeRequestedCookPackages()
{
	FScopeLock Lock(&Private::GRequestedCookPackagesLock);
	return MoveTemp(Private::GRequestedCookPackages);
}
#endif // WITH_EDITOR

bool FInstancedAssetQueryOutput::RequestCook(const FAssetData& Data)
{
#if WITH_EDITOR
	RequestCookPackage(Data.PackageName);
	return IsCookingDLCPlugin();
#else
	return false;
#endif
}

void FInstancedAssetQueryOutput::PreloadAsset(const FAssetData& Data)
{
	RequestCook(Data);

	FString ObjectPath = Data.GetObjectPathString();
	if (LoadingAssets.Contains(ObjectPath))
	{
		return;
	}

	UObject* Object = ::FindObject<UObject>(nullptr, *ObjectPath);
	if (Object != nullptr)
	{
		return;
	}

	LoadingAssetIds.Add(LoadAssetAsync(FTopLevelAssetPath(ObjectPath), {}, {}));
}

uLang::CUTF8String FInstancedAssetReflectionInput::GetFullPath() const
{
	if (!CurrentPath.IsEmpty())
	{
		return uLang::CUTF8String("%s/%s", *PackageVersePath, *CurrentPath.Replace('.', '/'));
	}
	else
	{
		return PackageVersePath;
	}
}

uLang::CUTF8String GetAccessSpecifier(EAccessLevel AccessLevel, const char* PackageVersePath)
{
	switch (AccessLevel)
	{
	case EAccessLevel::Public:
		return "<public>";

	case EAccessLevel::EpicInternal:
		return "<epic_internal>";

	case EAccessLevel::Internal:
		return "<internal>";

	case EAccessLevel::Scoped:
		check(PackageVersePath != nullptr && PackageVersePath[0] != 0);
		return uLang::CUTF8String("<scoped{%s}>", PackageVersePath);

	case EAccessLevel::Inherit:
		return uLang::CUTF8String();

	default:
		checkNoEntry();
		return uLang::CUTF8String();
	}
}

EAccessLevel AccessLevelFromString(const TCHAR* AccessLevel)
{
	if (AccessLevel == nullptr || AccessLevel[0] == 0)
	{
		return EAccessLevel::Inherit;
	}
	if (FCString::Strcmp(AccessLevel, TEXT("<public>")) == 0)
	{
		return EAccessLevel::Public;
	}
	if (FCString::Strcmp(AccessLevel, TEXT("<epic_internal>")) == 0)
	{
		return EAccessLevel::EpicInternal;
	}
	if (FCString::Strcmp(AccessLevel, TEXT("<internal>")) == 0)
	{
		return EAccessLevel::Internal;
	}

	// Access levels contained in asset tags only encode <scoped>.
	// Future enhancements might parse/skip the verse path if present.
	if (FCString::Strcmp(AccessLevel, TEXT("<scoped>")) == 0)
	{
		return EAccessLevel::Scoped;
	}
	checkNoEntry();
	return EAccessLevel::Inherit;
}

bool FInstancedAssetImpl::Query(FInstancedAssetQueryOutput& Output, const FInstancedAssetQueryInput& Input) const
{
	bool bHasAccessInstancedAsset = CanAccessInstancedAsset(Input);
	bool bIsAccessible = Input.ShouldReflectType(bHasAccessInstancedAsset);

	// If we aren't accessible, then do nothing.
	if (!bIsAccessible)
	{
		return false;
	}

	// If instance assets aren't enabled for this input, then generated the default fragments.
	bool bInstancedEnabled = Input.bIsSceneGraphEnabled || CanReflectWithoutSceneGraph();
	if (!bHasAccessInstancedAsset || !bInstancedEnabled)
	{
		Output.AddDefaultFragments(Input);
		return true;
	}

	// Generate the instanced asset fragments
	if (Input.bIsRedirector) // bIsRedirector implies Scene Graph
	{
		AddRedirectorFragments(Output, Input);
	}
	else
	{
		QueryInstancedAsset(Output, Input);
	}
	return true;
}

} // namespace Verse::AssetReflection

#endif //  WITH_VERSE_COMPILER || defined(__INTELLISENSE__)