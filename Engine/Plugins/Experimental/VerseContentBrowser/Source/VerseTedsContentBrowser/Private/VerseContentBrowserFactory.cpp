// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VerseContentBrowserFactory.h"

#include "VerseAssetUtils.h"
#include "VerseCodeActions.h"
#include "VerseContentSource.h"
#include "VerseExtraItems.h"
#include "VerseItemActions.h"

#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "ContentBrowserItemWidgets.h"
#include "Containers/VersePath.h"
#include "ContentSources/IContentSource.h"
#include "DataStorage/Features.h"
#include "DataStorage/MapKey.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "IContentBrowserSingleton.h"
#include "Misc/PackageName.h"
#include "Modules/ModuleManager.h"
#include "TedsVersePathRegistry.h"
#include "UObject/SoftObjectPath.h"
#include "UObject/TopLevelAssetPath.h"
#include "VersePathKinds.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(VerseContentBrowserFactory)

void UVerseContentBrowserFactory::PostRegister(UE::Editor::DataStorage::ICoreProvider& DataStorage)
{
	if (IAssetRegistry* AssetRegistry = IAssetRegistry::Get())
	{
		AssetRenamedHandle = AssetRegistry->OnAssetRenamed().AddUObject(this, &UVerseContentBrowserFactory::OnAssetRenamed);
	}

	IContentBrowserSingleton::Get().RegisterContentSourceFactory(
		FVerseContentSource::ContentSourceName,
		IContentBrowserSingleton::FContentSourceFactory::CreateUObject(this, &UVerseContentBrowserFactory::CreateContentSource));
	bContentSourceRegistered = true;
	ExtraItems = VerseContentBrowser::FVerseExtraItems::GetShared(DataStorage);
	ExtraItems->Build();
}

void UVerseContentBrowserFactory::PreShutdown(UE::Editor::DataStorage::ICoreProvider& DataStorage)
{
	Shutdown();
}

void UVerseContentBrowserFactory::Shutdown()
{
	if (bContentSourceRegistered && FModuleManager::Get().IsModuleLoaded("ContentBrowser"))
	{
		IContentBrowserSingleton::Get().UnregisterContentSourceFactory(FVerseContentSource::ContentSourceName);
	}
	bContentSourceRegistered = false;
	if (IAssetRegistry* AssetRegistry = IAssetRegistry::Get())
	{
		AssetRegistry->OnAssetRenamed().Remove(AssetRenamedHandle);
	}
	AssetRenamedHandle.Reset();
	// An open Content Browser can keep the extra items after the data storage, so their rows go now
	if (ExtraItems)
	{
		ExtraItems->Reset();
		ExtraItems.Reset();
	}
}

TSharedRef<UE::Editor::ContentBrowser::IContentSource> UVerseContentBrowserFactory::CreateContentSource()
{
	return MakeShared<FVerseContentSource>();
}

void UVerseContentBrowserFactory::OnAssetRenamed(const FAssetData& AssetData, const FString& OldObjectPath)
{
	using namespace UE::Editor::DataStorage;

	ICoreProvider* Storage = GetMutableDataStorageFeature<ICoreProvider>(StorageFeatureName);
	if (!Storage)
	{
		return;
	}
	const FSoftObjectPath OldAssetPath(OldObjectPath);
	const UE::Core::FVersePath OldVersePath = FPackageName::GetVersePath(
		FTopLevelAssetPath(OldAssetPath.GetLongPackageFName(), OldAssetPath.GetAssetFName()));
	const UE::Core::FVersePath NewVersePath = AssetData.GetVersePath();
	if (OldVersePath.IsValid() && NewVersePath.IsValid())
	{
		// The asset reflection of Verse also writes the value of an asset after its class, as the variable M_Layer_asset after the class
		// M_Layer, and the view shows that variable as an item. A domain with no domain row and no virtual module, such as before the
		// first rows of the registry, takes the first spelling of its plugins in the keys. When the plugins spell the domain in two cases,
		// a favorite saved with the other spelling stays at the old path, as the shared favorites compare the whole key with its case
		const TPair<FString, FString> ClassKeys(FVerseContentSource::MakePathKey(*Storage, ExtraItems.Get(), OldVersePath, TEXTVIEW("")),
			FVerseContentSource::MakePathKey(*Storage, ExtraItems.Get(), NewVersePath, TEXTVIEW("")));
		const TPair<FString, FString> VariableKeys(FVerseContentSource::MakePathKey(*Storage, ExtraItems.Get(), OldVersePath, TEXTVIEW("_asset")),
			FVerseContentSource::MakePathKey(*Storage, ExtraItems.Get(), NewVersePath, TEXTVIEW("_asset")));
		// Another asset with the name of the variable, such as a level Foo_asset beside a level Foo, has that key, so its favorite stays.
		// The asset registry has each asset at once, and the extra items come over several frames. The renamed asset is not that other
		// asset, as for Foo renamed to Foo_asset
		IAssetRegistry* AssetRegistry = IAssetRegistry::Get();
		const FSoftObjectPath NewAssetPath = AssetData.GetSoftObjectPath();
		const auto HasVariableNamedAsset = [AssetRegistry, &NewAssetPath](FName PackageName, FName AssetName)
		{
			const FString VariableName = AssetName.ToString() + TEXT("_asset");
			const FString VariablePackageName = FPackageName::GetLongPackagePath(PackageName.ToString()) / VariableName;
			const FSoftObjectPath VariableAssetPath{ FTopLevelAssetPath(FName(VariablePackageName), FName(VariableName)) };
			const FAssetData VariableAssetData = AssetRegistry && VariableAssetPath != NewAssetPath ? AssetRegistry->GetAssetByObjectPath(VariableAssetPath) : FAssetData();
			return VariableAssetData.IsValid() && VerseContentBrowser::FVerseExtraItems::IsShownAsset(VariableAssetData);
		};
		if (HasVariableNamedAsset(OldAssetPath.GetLongPackageFName(), OldAssetPath.GetAssetFName()) || HasVariableNamedAsset(AssetData.PackageName, AssetData.AssetName))
		{
			UE::Editor::ContentBrowser::RenameFavorites(*Storage, FVerseContentSource::ContentSourceName, ClassKeys.Key, ClassKeys.Value);
			return;
		}
		// A move to the old key of the other item goes last, so a favorite moves once, as for Foo renamed to Foo_asset
		const bool bClassMovesToVariable = ClassKeys.Value.Equals(VariableKeys.Key, ESearchCase::CaseSensitive);
		for (const TPair<FString, FString>* Keys : { bClassMovesToVariable ? &VariableKeys : &ClassKeys, bClassMovesToVariable ? &ClassKeys : &VariableKeys })
		{
			UE::Editor::ContentBrowser::RenameFavorites(*Storage, FVerseContentSource::ContentSourceName, Keys->Key, Keys->Value);
		}
		// The engine rename moves the collection lines of the asset itself, and a collection holds the variable only as a Verse path. A field of
		// a .verse file can have the Verse path of a variable, so the line moves only when the row at that path links to the renamed asset, and
		// no .verse file declares it. After a failed Verse build, the Verse Code Model cannot tell the file, and before the data storage resolves
		// the link of the row, the row cannot tell the asset. The line then moves as the favorite does
		const FString OldVariableVersePath = OldVersePath.ToString() + TEXT("_asset");
		const RowHandle VariableRow = ResolveVersePathRow(*Storage, OldVariableVersePath).GetValueOr(FTedsRowHandle{});
		const FSoftObjectPath VariableAssetPath = Storage->IsRowAvailable(VariableRow) ? VerseContentBrowser::FindVerseAssetData(*Storage, VariableRow).GetSoftObjectPath() : FSoftObjectPath();
		const bool bMayLinkToAsset = Storage->IsRowAvailable(VariableRow) && (VariableAssetPath.IsNull() || VariableAssetPath == OldAssetPath || VariableAssetPath == NewAssetPath);
		// An asset renamed to the name of its variable, as Foo to Foo_asset, has the old Verse path of the variable, and the engine moved its line
		// there already
		const bool bIsRenamedToVariable = VerseContentBrowser::IsSameVersePath(NewVersePath.ToString(), OldVariableVersePath);
		if (!bIsRenamedToVariable && bMayLinkToAsset && !VerseContentBrowser::IsDefinedInVerseFile(OldVariableVersePath))
		{
			VerseContentBrowser::RenameCollectionVersePaths({ .OldVersePath = OldVariableVersePath, .NewVersePath = NewVersePath.ToString() + TEXT("_asset") });
		}
	}
}
