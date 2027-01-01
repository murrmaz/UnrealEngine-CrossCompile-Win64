// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/Build.h"

// The Verse path staging helpers these tests use only exist with the automation worker.
#if WITH_DEV_AUTOMATION_TESTS && WITH_AUTOMATION_WORKER

#include "AssetRegistry/IAssetRegistry.h"
#include "VerseContentSource.h"
#include "VerseContextMenu.h"
#include "VerseAssetUtils.h"
#include "VerseDetailsWidget.h"
#include "VerseExtraItems.h"
#include "VerseFileUtils.h"
#include "VerseContentBrowserClassOpener.h"
#include "VerseNewFileMenu.h"
#include "VerseReadOnlyDomains.h"

#include "Algo/AllOf.h"
#include "Algo/Count.h"
#include "AssetDefinition.h"
#include "AssetDefinitionRegistry.h"
#include "CollectionManagerModule.h"
#include "ContentBrowserItemWidgets.h"
#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "ContentBrowserDataSubsystem.h"
#include "ContentSources/Columns/ContentSourcesColumns.h"
#include "ContentSources/ContentSourceAddNewMenuContext.h"
#include "ContentSources/IContentSource.h"
#include "DataStorage/Features.h"
#include "Elements/Columns/TedsTypeInfoColumns.h"
#include "Elements/Columns/TypedElementTypeInfoColumns.h"
#include "Elements/Framework/TypedElementSearcher.h"
#include "Elements/Framework/TypedElementSorter.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "Engine/Texture2D.h"
#include "Features/IModularFeatures.h"
#include "Framework/MultiBox/MultiBox.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "HAL/FileManager.h"
#include "ICollectionContainer.h"
#include "ICollectionManager.h"
#include "ICollectionSource.h"
#include "IContentBrowserDataModule.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/Guid.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "TedsAssetDataColumns.h"
#include "TedsVersePathAccess.h"
#include "TedsVersePathRegistry.h"
#include "Styling/SlateIconFinder.h"
#include "ToolMenu.h"
#include "ToolMenus.h"
#include "UObject/UObjectIterator.h"
#include "VerseFields/VerseFieldsAPI.h"
#include "VerseTileWidget.h"
#include "VerseTooltipWidget.h"
#include "Widgets/SRowToolTip.h"
#include "VerseVM/VVMVerseClass.h"

/** Records the Verse paths it is asked to open */
class FVerseContentSourceTestClassOpener final : public IVerseContentBrowserClassOpener
{
public:
	TArray<FString> OpenedPaths;

	virtual void OpenClass(const FString& VersePath) override { OpenedPaths.Add(VersePath); }
};

/**
 * A source of collection files in a new folder for each share type, with a new name for each test, so a container left by a failed
 * cleanup does not block the next test
 */
class FVerseContentSourceTestCollectionSource final : public ICollectionSource
{
public:
	FVerseContentSourceTestCollectionSource()
	{
		for (int32 ShareType = 0; ShareType < ECollectionShareType::CST_All; ++ShareType)
		{
			Folders[ShareType] = FPaths::Combine(RootFolder, ECollectionShareType::ToString(static_cast<ECollectionShareType::Type>(ShareType)));
		}
	}

	FName Name = *(TEXT("VerseContentSourceTests_") + FGuid::NewGuid().ToString());
	FString RootFolder = FPaths::Combine(FPaths::AutomationTransientDir(), Name.ToString());
	FString Folders[ECollectionShareType::CST_All];

	virtual FName GetName() const override { return Name; }
	virtual FText GetTitle() const override { return FText::FromString(TEXT("Test Collections")); }
	virtual const FString& GetCollectionFolder(const ECollectionShareType::Type ShareType) const override { return Folders[FMath::Clamp(static_cast<int32>(ShareType), 0, ECollectionShareType::CST_All - 1)]; }
	virtual FString GetEditorPerProjectIni() const override { return GEditorPerProjectIni; }
	virtual FString GetSourceControlStatusHintFilename() const override { return RootFolder; }
	virtual TArray<FText> GetSourceControlCheckInDescription(FName CollectionName) const override { return {}; }
};

/** A collection container of FVerseContentSourceTestCollectionSource, which the destructor removes with its files */
struct FVerseContentSourceTestCollections
{
	FVerseContentSourceTestCollections()
		: Source(MakeShared<FVerseContentSourceTestCollectionSource>())
		, Container(FCollectionManagerModule::GetModule().Get().AddCollectionContainer(Source))
	{
	}

	~FVerseContentSourceTestCollections()
	{
		if (Container)
		{
			FCollectionManagerModule::GetModule().Get().RemoveCollectionContainer(Container.ToSharedRef());
		}
		IFileManager::Get().DeleteDirectory(*Source->RootFolder, /*RequireExists=*/ false, /*Tree=*/ true);
	}

	/** Creates a local collection of the given name and storage mode. Returns it, or an invalid collection when the container fails */
	FCollectionRef CreateCollection(FName Name, ECollectionStorageMode::Type StorageMode = ECollectionStorageMode::Static) const
	{
		const bool bIsCreated = Container && Container->CreateCollection(Name, ECollectionShareType::CST_Local, StorageMode);
		return FCollectionRef(bIsCreated ? Container : nullptr, Name, ECollectionShareType::CST_Local);
	}

	TSharedRef<FVerseContentSourceTestCollectionSource> Source;
	TSharedPtr<ICollectionContainer> Container;
};

/**
 * Checks the Verse content source on Verse path rows staged under a domain of their own. AfterEach removes the rows
 */
BEGIN_DEFINE_SPEC(FVerseContentSourceSpec, "VEI.VerseContentBrowser.ContentSource",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

	// The Verse Code Model declares an EVersePathKind of its own outside any namespace
	using EVersePathKind = UE::Editor::DataStorage::EVersePathKind;

	UE::Editor::DataStorage::ICoreProvider* Storage = nullptr;
	FString Domain;
	TArray<UE::Editor::DataStorage::RowHandle> StagedRows;
	TArray<FString> StagedPaths;

	// The staged rows which are no Verse path rows: the value rows, the type info rows and the asset rows
	TArray<UE::Editor::DataStorage::RowHandle> StagedDataRows;
	UE::Editor::ContentBrowser::FTableViewerInitParams InitParams;
	TUniquePtr<FVerseContentSource> ContentSource;

	// The test mount point of the extra items, its Verse path, and the extra items which the tests update by hand
	FString ExtraMountName;
	FString ExtraMountVersePath;
	TUniquePtr<VerseContentBrowser::FVerseExtraItems> ExtraItems;

	// The shared extra items of the content source of a test, and the shared extra items of the open views, which come back after it
	TSharedPtr<VerseContentBrowser::FVerseExtraItems> TestSharedExtraItems;
	TSharedPtr<VerseContentBrowser::FVerseExtraItems> EditorSharedExtraItems;

	// The paths of the staged asset rows, which the extra items list in place of the asset registry, and which AfterEach unmaps
	TArray<FSoftObjectPath> StagedAssetPaths;
	// The handler of a latent test on the updates of the data storage, which AfterEach removes when the test ends before it
	FDelegateHandle UpdateCompletedHandle;
	TUniquePtr<FVerseContentSourceTestClassOpener> TestClassOpener;
	TArray<IVerseContentBrowserClassOpener*> OtherClassOpeners;

	/** Returns true if Filter is set and Row matches its conditions or its PassesFilter, as the view tests a badge */
	bool MatchesFilter(TOptional<UE::Editor::ContentBrowser::FSearchFilter> Filter, UE::Editor::DataStorage::RowHandle Row) const
	{
		if (!Filter.IsSet())
		{
			return false;
		}
		if (Filter->Conditions.IsSet())
		{
			Filter->Conditions->Compile(UE::Editor::DataStorage::Queries::FEditorStorageQueryConditionCompileContext(Storage));
			return Storage->MatchesColumns(Row, *Filter->Conditions);
		}
		return Filter->PassesFilter && Filter->PassesFilter(Row);
	}

	/** Returns true if Filter has conditions or a PassesFilter and Row fails them, so a missing filter fails the test */
	bool RejectsRow(TOptional<UE::Editor::ContentBrowser::FSearchFilter> Filter, UE::Editor::DataStorage::RowHandle Row) const
	{
		const bool bHasFilter = Filter.IsSet() && (Filter->Conditions.IsSet() || Filter->PassesFilter);
		return bHasFilter && !MatchesFilter(MoveTemp(Filter), Row);
	}

	TArray<FString> GetQueryValues(const TCHAR* Key) const
	{
		return ContentSource->GetQuerySuggestions(Key);
	}

	/** Returns the text of Row in the search of the cell constructor Constructor */
	FString ReadSearchableText(FTypedElementWidgetConstructor&& Constructor, UE::Editor::DataStorage::RowHandle Row) const
	{
		FString Text;
		for (const TSharedPtr<const UE::Editor::DataStorage::FColumnSearcherInterface>& Searcher : Constructor.ConstructColumnSearchers(Storage, nullptr, UE::Editor::DataStorage::FMetaDataView()))
		{
			Searcher->GetSearchableString(Text, *Storage, Row);
		}
		return Text;
	}

	/** Returns a mounted plugin with content and a Verse path, or null when the project mounts none */
	static TSharedPtr<IPlugin> FindMountedVersePlugin()
	{
		for (const TSharedRef<IPlugin>& ContentPlugin : IPluginManager::Get().GetEnabledPluginsWithContent())
		{
			if (ContentPlugin->IsMounted() && !ContentPlugin->GetVersePath().IsEmpty())
			{
				return ContentPlugin;
			}
		}
		return nullptr;
	}

	/** Stages a Verse path row at the test domain followed by Suffix */
	UE::Editor::DataStorage::RowHandle AddRow(
		UE::Editor::DataStorage::EVersePathKind Kind,
		const TCHAR* Suffix,
		UE::Editor::DataStorage::RowHandle ParentRow)
	{
		return AddRowAtPath(Kind, Domain + Suffix, ParentRow);
	}

	/** Stages a Verse path row at Path */
	UE::Editor::DataStorage::RowHandle AddRowAtPath(
		UE::Editor::DataStorage::EVersePathKind Kind,
		const FString& Path,
		UE::Editor::DataStorage::RowHandle ParentRow)
	{
		const UE::Editor::DataStorage::RowHandle Row = UE::Editor::DataStorage::AddVersePathRowForTesting(*Storage, Kind, Path, ParentRow);
		// A path which failed to stage can belong to another row, so AfterEach leaves its mapping
		if (TestTrue(*FString::Printf(TEXT("'%s' is staged"), *Path), Row != UE::Editor::DataStorage::InvalidRowHandle))
		{
			StagedRows.Add(Row);
			StagedPaths.Add(Path);
		}
		return Row;
	}

	/** Stages a row with no column, which AfterEach removes */
	UE::Editor::DataStorage::RowHandle AddDataRow()
	{
		const FName TableName(TEXT("Editor_VerseContentSourceTestsTable"));
		UE::Editor::DataStorage::TableHandle Table = Storage->FindTable(TableName);
		if (Table == UE::Editor::DataStorage::InvalidTableHandle)
		{
			Table = Storage->RegisterTable(TableName);
		}
		const UE::Editor::DataStorage::RowHandle Row = Storage->AddRow(Table);
		StagedDataRows.Add(Row);
		return Row;
	}

	/** Returns the domain or the module row of VersePath, staged with the rows above it when the registry has none */
	UE::Editor::DataStorage::RowHandle FindOrAddLocationRow(const FString& VersePath)
	{
		using namespace UE::Editor::DataStorage;

		const RowHandle Row = ResolveVersePathRow(*Storage, VersePath).GetValueOr(FTedsRowHandle{});
		if (Storage->IsRowAvailable(Row))
		{
			return Row;
		}
		const FString ParentPath = GetParentVersePath(VersePath);
		return ParentPath.IsEmpty()
			? AddRowAtPath(EVersePathKind::Domain, VersePath, GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}))
			: AddRowAtPath(EVersePathKind::Module, VersePath, FindOrAddLocationRow(ParentPath));
	}

	/** Stages an asset row of an asset named Name in the package folder PackagePath, mapped by its path as TEDS maps an asset row */
	UE::Editor::DataStorage::RowHandle AddAssetRow(const FString& PackagePath, const TCHAR* Name, const TCHAR* ClassPath = TEXT("/Script/Engine.StaticMesh"))
	{
		const UE::Editor::DataStorage::RowHandle Row = AddDataRow();
		const FAssetData AssetData(FName(PackagePath / Name), FName(PackagePath), FName(Name), FTopLevelAssetPath(ClassPath));
		Storage->ChangeColumns(Row).AddData(FAssetDataColumn_Experimental{ .AssetData = AssetData }).AddZeroed<FAssetTag>().Commit();
		Storage->MapRow(UE::Editor::AssetData::MappingDomain, UE::Editor::DataStorage::FMapKey(AssetData.GetSoftObjectPath()), Row);
		StagedAssetPaths.Add(AssetData.GetSoftObjectPath());
		return Row;
	}

	/** Returns the extra items of Location in ExtraItems, once all the items of the staged assets are made */
	TArray<UE::Editor::DataStorage::RowHandle> FindExtraItems(UE::Editor::DataStorage::RowHandle Location)
	{
		ExtraItems->FinishBuildForTesting();
		return ExtraItems->FindItems(Location);
	}

	/** Returns the extra items of Location which the content source gives the view, once all the items of the staged assets are made */
	TArray<UE::Editor::DataStorage::RowHandle> FindViewExtraItems(UE::Editor::DataStorage::RowHandle Location)
	{
		TestSharedExtraItems->FinishBuildForTesting();
		return InitParams.Hierarchy->FindExtraItems(Location);
	}

	/** Returns the package path of the folder Folder of the test mount point of the extra items, or of its root for an empty folder */
	FString GetExtraPackagePath(const TCHAR* Folder) const
	{
		const FString MountPath = TEXT("/") + ExtraMountName;
		return *Folder ? MountPath / Folder : MountPath;
	}

	/** Returns the extra item of Items with the name Name, else InvalidRowHandle */
	UE::Editor::DataStorage::RowHandle FindExtraItemByName(TConstArrayView<UE::Editor::DataStorage::RowHandle> Items, const TCHAR* Name) const
	{
		const UE::Editor::DataStorage::RowHandle* Item = Items.FindByPredicate([this, Name](UE::Editor::DataStorage::RowHandle Row)
		{
			const FVerseExtraItemColumn* ExtraItem = Storage->GetColumn<FVerseExtraItemColumn>(Row);
			return ExtraItem && ExtraItem->Name.Equals(Name, ESearchCase::CaseSensitive);
		});
		return Item ? *Item : UE::Editor::DataStorage::InvalidRowHandle;
	}

	/** Returns true when the widget factories of the purpose PurposeID give Row a widget constructor of the type ConstructorType */
	bool MatchesWidgetConstructor(
		const UE::Editor::DataStorage::IUiProvider::FPurposeID& PurposeID,
		UE::Editor::DataStorage::RowHandle Row,
		const UScriptStruct* ConstructorType) const
	{
		using namespace UE::Editor::DataStorage;

		IUiProvider* StorageUi = GetMutableDataStorageFeature<IUiProvider>(UiFeatureName);
		if (!StorageUi)
		{
			return false;
		}
		bool bMatches = false;
		StorageUi->CreateWidgetConstructors(StorageUi->FindPurpose(PurposeID), IUiProvider::EMatchApproach::LongestMatch, Row, FMetaDataView(),
			[&bMatches, ConstructorType](IUiProvider::FWidgetConstructorPtr Constructor, TConstArrayView<TWeakObjectPtr<const UScriptStruct>>)
			{
				bMatches |= Constructor && Constructor->GetTypeInfo() == ConstructorType;
				return true;
			});
		return bMatches;
	}

	/** Stages a type info row of a class, with the Verse path of the test domain followed by Suffix, or no Verse path for null */
	UE::Editor::DataStorage::RowHandle AddTypeInfoRow(const TCHAR* Suffix)
	{
		const UE::Editor::DataStorage::RowHandle Row = AddDataRow();
		if (Suffix)
		{
			Storage->ChangeColumns(Row).AddData(UE::Editor::DataStorage::FTypeInfoVersePathColumn{ .VersePath = FText::FromString(Domain + Suffix) }).Commit();
		}
		return Row;
	}

	/**
	 * Stages the value of FieldRow, as the module-level constant of an asset: a value row linked to FieldRow, to the type info
	 * row TypeInfoRow of its class, and to an asset row with AssetData when AssetData is valid
	 */
	void StageFieldValue(UE::Editor::DataStorage::RowHandle FieldRow, UE::Editor::DataStorage::RowHandle TypeInfoRow, const FAssetData& AssetData)
	{
		using namespace UE::Editor::DataStorage;

		const RelationTypeHandle FieldValueOfRelation = UE::EntityEditor::VerseFields::FindFieldValueOfRelationType(*Storage);
		const RelationTypeHandle TypeInheritsFromRelation = Storage->FindRelationType(TypeInfo::TypeInheritsFromRelationName);
		const RelationTypeHandle VerseTypeAssetRelation = Storage->FindRelationType(UE::Editor::AssetData::VerseTypeAssetRelationName);
		if (!TestTrue(TEXT("The relations of a field value are registered"), Storage->IsValidRelationType(FieldValueOfRelation)
			&& Storage->IsValidRelationType(TypeInheritsFromRelation)
			&& Storage->IsValidRelationType(VerseTypeAssetRelation)))
		{
			return;
		}
		const RowHandle ValueRow = AddDataRow();
		TestNotEqual(TEXT("The value is linked to the field"), Storage->CreateRelation(FieldValueOfRelation, ValueRow, FieldRow), InvalidRowHandle);
		TestNotEqual(TEXT("The value is linked to the type info of its class"), Storage->CreateRelation(TypeInheritsFromRelation, ValueRow, TypeInfoRow), InvalidRowHandle);
		if (AssetData.IsValid())
		{
			const RowHandle AssetRow = AddDataRow();
			Storage->ChangeColumns(AssetRow).AddData(FAssetDataColumn_Experimental{ .AssetData = AssetData }).Commit();
			TestNotEqual(TEXT("The value is linked to its asset"), Storage->CreateRelation(VerseTypeAssetRelation, ValueRow, AssetRow), InvalidRowHandle);
		}
	}

	/** Returns the names of the entries of the menu of MenuBuilder, in their order */
	static TArray<FName> ReadMenuEntryNames(FMenuBuilder& MenuBuilder)
	{
		TArray<FName> Names;
		for (const TSharedRef<const FMultiBlock>& Block : MenuBuilder.GetMultiBox()->GetBlocks())
		{
			if (Block->GetType() == EMultiBlockType::MenuEntry)
			{
				Names.Add(Block->GetExtensionHook());
			}
		}
		return Names;
	}

	/** Returns whether the entry named Name of the menu of MenuBuilder can run. False when there is no such entry */
	static bool CanRunMenuEntry(FMenuBuilder& MenuBuilder, FName Name)
	{
		for (const TSharedRef<const FMultiBlock>& Block : MenuBuilder.GetMultiBox()->GetBlocks())
		{
			if (Block->GetType() == EMultiBlockType::MenuEntry && Block->GetExtensionHook() == Name)
			{
				return Block->GetDirectActions().CanExecute();
			}
		}
		return false;
	}

	/** Runs the entry named Name of the menu of MenuBuilder. Returns false when there is no such entry */
	static bool RunMenuEntry(FMenuBuilder& MenuBuilder, FName Name)
	{
		for (const TSharedRef<const FMultiBlock>& Block : MenuBuilder.GetMultiBox()->GetBlocks())
		{
			if (Block->GetType() == EMultiBlockType::MenuEntry && Block->GetExtensionHook() == Name)
			{
				return Block->GetDirectActions().Execute();
			}
		}
		return false;
	}

	/** Returns the names of the entries of a generated tool menu, in their order. Empty for a null menu */
	static TArray<FName> ReadMenuEntryNames(const UToolMenu* Menu)
	{
		TArray<FName> Names;
		for (const FToolMenuSection& Section : Menu ? Menu->Sections : TArray<FToolMenuSection>())
		{
			for (const FToolMenuEntry& Entry : Section.Blocks)
			{
				Names.Add(Entry.Name);
			}
		}
		return Names;
	}

	/** Returns the block of the entry named Name of a generated tool menu, as its widget shows it, or null */
	static TSharedPtr<const FMultiBlock> FindMenuEntryBlock(UToolMenu* Menu, FName Name)
	{
		if (!Menu)
		{
			return nullptr;
		}
		const TSharedRef<SWidget> Widget = UToolMenus::Get()->GenerateWidget(Menu);
		if (Widget->GetType() != FName(TEXT("SMultiBoxWidget")))
		{
			return nullptr;
		}
		for (const TSharedRef<const FMultiBlock>& Block : StaticCastSharedRef<SMultiBoxWidget>(Widget)->GetMultiBox()->GetBlocks())
		{
			if (Block->GetType() == EMultiBlockType::MenuEntry && Block->GetExtensionHook() == Name)
			{
				return Block;
			}
		}
		return nullptr;
	}

	/** Returns whether the entry named Name of a generated tool menu can run. False when there is no such entry */
	static bool CanRunMenuEntry(UToolMenu* Menu, FName Name)
	{
		const TSharedPtr<const FMultiBlock> Block = FindMenuEntryBlock(Menu, Name);
		return Block && Block->GetDirectActions().CanExecute();
	}

	/** Runs the entry named Name of a generated tool menu. Returns false when there is no such entry */
	static bool RunMenuEntry(UToolMenu* Menu, FName Name)
	{
		const TSharedPtr<const FMultiBlock> Block = FindMenuEntryBlock(Menu, Name);
		return Block && Block->GetDirectActions().Execute();
	}

	/** Returns the last folder of Directory, as a disk which holds each folder in the case of Directory */
	static FString FindFolderNameAsWritten(const FString& Directory)
	{
		return FPaths::GetCleanFilename(Directory);
	}

	/**
	 * Lists a class and a struct template, and one editable package at the test domain whose folders all exist. The module has a
	 * new_class.verse file
	 */
	void SetTestNewVerseFileSources(bool bFoldersExist)
	{
		VerseContentBrowser::FNewVerseFileSources Sources;
		FVerseTemplateItem ClassTemplate{ .TemplateFilePath = TEXT("C:/Templates/ClassTemplate.verse") };
		ClassTemplate.Descriptor.Replacements.Add({ .Title = TEXT("Class Name"), .Token = TEXT("new_class_template") });
		Sources.Templates.Add(MoveTemp(ClassTemplate));
		Sources.Templates.Add({ .TemplateFilePath = TEXT("C:/Templates/StructTemplate.verse") });
		Sources.Packages.Add({ .VersePath = Domain, .bIsReadOnly = false, .DirPath = TEXT("C:/Project/Content") });
		Sources.Disk.FindFolderNameOnDisk = [bFoldersExist](const FString& Directory) { return bFoldersExist ? FindFolderNameAsWritten(Directory) : FString(); };
		Sources.Disk.FileExists = [](const FString& FilePath) { return FilePath.EndsWith(TEXT("/Mod/new_class.verse")); };
		Sources.LoadText = [](const FString&) { return FString(TEXT("new_class_template := class:")); };
		VerseContentBrowser::SetNewVerseFileSourcesForTesting(MoveTemp(Sources));
	}

	/** The Add menu of the content source for Folders, as the view generates it, whose new items go in NewItemRequests */
	UToolMenu* GenerateAddNewMenu(TArray<UE::Editor::DataStorage::RowHandle> Folders)
	{
		UContentSourceAddNewMenuContext* Context = NewObject<UContentSourceAddNewMenuContext>();
		Context->CurrentFolders = MoveTemp(Folders);
		Context->BeginNewItem = [Requests = NewItemRequests](UE::Editor::ContentBrowser::FNewItemRequest Request)
		{
			Requests->Add(MoveTemp(Request));
		};
		return UToolMenus::Get()->GenerateMenu(ContentSource->GetAddNewMenuName(), FToolMenuContext(Context));
	}

	TSharedRef<TArray<UE::Editor::ContentBrowser::FNewItemRequest>> NewItemRequests = MakeShared<TArray<UE::Editor::ContentBrowser::FNewItemRequest>>();

	/** Returns the asset data of a texture of the engine, which no test loads */
	static FAssetData MakeEngineTextureAssetData()
	{
		return FAssetData(
			FName(TEXT("/Engine/EngineResources/DefaultTexture")),
			FName(TEXT("/Engine/EngineResources")),
			FName(TEXT("DefaultTexture")),
			UTexture2D::StaticClass()->GetClassPathName());
	}

END_DEFINE_SPEC(FVerseContentSourceSpec)

void FVerseContentSourceSpec::Define()
{
	using namespace UE::Editor::DataStorage;

	BeforeEach([this]()
	{
		// The tests run in the editor, which always has the data storage
		Storage = GetMutableDataStorageFeature<ICoreProvider>(StorageFeatureName);
		check(Storage);
		Domain = FString::Printf(TEXT("/vcb%s.com"), *FGuid::NewGuid().ToString(EGuidFormats::Digits).ToLower());
		InitParams = {};
		ContentSource = MakeUnique<FVerseContentSource>();
		// As SContentSource does before it makes the view
		ContentSource->OnContentSourceEnabled();
		ContentSource->GetAssetViewInitParams(InitParams);
		// No template from the disk, so the menus don't depend on the plugins of the editor
		VerseContentBrowser::SetNewVerseFileSourcesForTesting(VerseContentBrowser::FNewVerseFileSources{});
		NewItemRequests->Reset();
	});

	AfterEach([this]()
	{
		VerseContentBrowser::SetNewVerseFileSourcesForTesting({});
		// Released first, so its observers do not see the rows removed below
		ContentSource.Reset();
		for (const RowHandle Row : StagedDataRows)
		{
			if (Storage->IsRowAvailable(Row))
			{
				Storage->RemoveRow(Row);
			}
		}
		StagedDataRows.Reset();
		for (const FSoftObjectPath& AssetPath : StagedAssetPaths)
		{
			Storage->RemoveRowMapping(UE::Editor::AssetData::MappingDomain, FMapKeyView(AssetPath));
		}
		StagedAssetPaths.Reset();
		for (int32 Index = StagedRows.Num() - 1; Index >= 0; --Index)
		{
			RemoveVersePathRowMappingForTesting(*Storage, StagedPaths[Index]);
			if (Storage->IsRowAvailable(StagedRows[Index]))
			{
				Storage->RemoveRow(StagedRows[Index]);
			}
		}
		StagedRows.Reset();
		StagedPaths.Reset();
	});

	Describe("ReadOnlyDomains", [this]()
	{
		It("MakesADomainReadOnlyWhenNoneOfItsPackagesCanBeEdited", [this]()
		{
			using VerseContentBrowser::FVersePackagePath;
			using VerseContentBrowser::IsReadOnlyVerseDomain;
			const FString Below = Domain + TEXT("/Mod");
			TestTrue(TEXT("A read-only package below the domain"), IsReadOnlyVerseDomain(Domain, { FVersePackagePath{ Below, true } }));
			TestTrue(TEXT("A read-only package at the domain, in another case"),
				IsReadOnlyVerseDomain(Domain, { FVersePackagePath{ Domain.ToUpper(), true } }));
			TestTrue(TEXT("A read-only package above the domain"),
				IsReadOnlyVerseDomain(Below, { FVersePackagePath{ Domain + TEXT("/"), true } }));
			TestFalse(TEXT("An editable package below the domain"),
				IsReadOnlyVerseDomain(Domain, { FVersePackagePath{ Below, true }, FVersePackagePath{ Domain + TEXT("/Other"), false } }));
			TestFalse(TEXT("No package"), IsReadOnlyVerseDomain(Domain, {}));
			TestFalse(TEXT("Only the package of another domain which starts with the same letters"),
				IsReadOnlyVerseDomain(Domain, { FVersePackagePath{ Domain + TEXT("x"), true } }));
		});

		It("TagsTheReadOnlyDomainsAndKeepsTheTagsOfOthers", [this]()
		{
			using VerseContentBrowser::FVersePackagePath;
			const RowHandle RootRow = GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{});
			const RowHandle ReadOnlyRow = AddRow(EVersePathKind::Domain, TEXT(""), RootRow);
			const RowHandle EditableRow = AddRow(EVersePathKind::Domain, TEXT("e"), RootRow);
			const RowHandle TaggedByOthersRow = AddRow(EVersePathKind::Domain, TEXT("t"), RootRow);
			Storage->AddColumn<FReadOnlyNavigableRowTag>(TaggedByOthersRow);
			const TArray<FVersePackagePath> Packages({
				FVersePackagePath{ Domain + TEXT("/Mod"), true },
				FVersePackagePath{ Domain + TEXT("e"), false },
				FVersePackagePath{ Domain + TEXT("e/Lib"), true },
				FVersePackagePath{ Domain + TEXT("t"), true } });

			TSet<RowHandle> TaggedRows;
			VerseContentBrowser::UpdateReadOnlyDomains(*Storage, Packages, {}, {}, TaggedRows);
			TestTrue(TEXT("The read-only domain is tagged"), Storage->HasColumns<FReadOnlyNavigableRowTag>(ReadOnlyRow));
			TestFalse(TEXT("A domain with an editable package is not"), Storage->HasColumns<FReadOnlyNavigableRowTag>(EditableRow));
			TestEqual(TEXT("Only the rows tagged by the update"), TaggedRows.Array(), TArray<RowHandle>({ ReadOnlyRow }));

			VerseContentBrowser::UpdateReadOnlyDomains(*Storage, { FVersePackagePath{ Domain, false }, FVersePackagePath{ Domain + TEXT("t"), false } }, {}, {}, TaggedRows);
			TestFalse(TEXT("A domain which turns editable loses its tag"), Storage->HasColumns<FReadOnlyNavigableRowTag>(ReadOnlyRow));
			TestTrue(TEXT("The tag of others stays"), Storage->HasColumns<FReadOnlyNavigableRowTag>(TaggedByOthersRow));

			VerseContentBrowser::UpdateReadOnlyDomains(*Storage, Packages, {}, {}, TaggedRows);
			VerseContentBrowser::UpdateReadOnlyDomains(*Storage, {}, {}, {}, TaggedRows);
			TestFalse(TEXT("No package, as with no Verse compiler, tags no domain"), Storage->HasColumns<FReadOnlyNavigableRowTag>(ReadOnlyRow));
			TestTrue(TEXT("The clear keeps the tag of others"), Storage->HasColumns<FReadOnlyNavigableRowTag>(TaggedByOthersRow));
			TestTrue(TEXT("No tagged row left"), TaggedRows.IsEmpty());
		});

		It("Tags the virtual domain of a read-only plugin", [this]()
		{
			using VerseContentBrowser::FVersePackagePath;
			// A plugin with assets and no Verse code has no domain in the registry, so the extra items give it a virtual module
			const RowHandle VirtualDomainRow = Storage->AddRow(Storage->FindTable(UVerseExtraItemsFactory::VirtualModuleTableName));
			ON_SCOPE_EXIT
			{
				Storage->RemoveRow(VirtualDomainRow);
			};
			FVerseExtraItemColumn* ItemColumn = Storage->GetColumn<FVerseExtraItemColumn>(VirtualDomainRow);
			if (!TestNotNull(TEXT("The virtual domain"), ItemColumn))
			{
				return;
			}
			ItemColumn->VersePath = Domain + TEXT("v");

			// A plugin with no Verse code has no package, so the domain of its assets is read-only by the plugin, also with no package at all
			const TArray<FVersePackagePath> Packages;
			TSet<RowHandle> TaggedRows;
			VerseContentBrowser::UpdateReadOnlyDomains(*Storage, Packages, { FVersePackagePath{ Domain + TEXT("v/Props"), true } }, { VirtualDomainRow }, TaggedRows);
			TestTrue(TEXT("The virtual domain of a read-only plugin is tagged"), Storage->HasColumns<FReadOnlyNavigableRowTag>(VirtualDomainRow));

			VerseContentBrowser::UpdateReadOnlyDomains(*Storage, Packages, { FVersePackagePath{ Domain + TEXT("v/Props"), false } }, { VirtualDomainRow }, TaggedRows);
			TestFalse(TEXT("The virtual domain of an editable plugin is not"), Storage->HasColumns<FReadOnlyNavigableRowTag>(VirtualDomainRow));
		});

		It("Keeps a domain of read-only packages read-only beside an editable plugin with no package", [this]()
		{
			using VerseContentBrowser::FVersePackagePath;
			// A plugin of Epic with no Verse code and no API scope, such as one at /Fortnite.com/Season44_BRLobby, is editable
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			TSet<RowHandle> TaggedRows;
			VerseContentBrowser::UpdateReadOnlyDomains(*Storage, { FVersePackagePath{ Domain, true } }, { FVersePackagePath{ Domain + TEXT("/Lobby"), false } }, {}, TaggedRows);
			TestTrue(TEXT("The domain of the read-only packages is tagged"), Storage->HasColumns<FReadOnlyNavigableRowTag>(DomainRow));
		});
	});

	Describe("Queries", [this]()
	{
		It("GivesTheQueryKeysOfTheVerseKindsTypesAccessAndSpecifiers", [this]()
		{
			TestEqual(TEXT("The query keys"), ContentSource->GetQuerySuggestions({}), TArray<FString>({ TEXT("kind"), TEXT("type"), TEXT("component"), TEXT("path"), TEXT("<access>"), TEXT("<specifier>") }));
			TestEqual(TEXT("The kinds"), GetQueryValues(TEXT("kind")), TArray<FString>({ TEXT("module"), TEXT("class"), TEXT("interface"), TEXT("constant"), TEXT("variable") }));
			TestEqual(TEXT("Every access level of Verse"), GetQueryValues(TEXT("<access>")),
				TArray<FString>({ TEXT("public"), TEXT("internal"), TEXT("protected"), TEXT("private"), TEXT("scoped"), TEXT("epic_internal") }));
			TestEqual(TEXT("The specifiers of the registry flags, then of the loaded class, then the access levels"), GetQueryValues(TEXT("<specifier>")),
				TArray<FString>({ TEXT("abstract"), TEXT("final"), TEXT("concrete"), TEXT("castable"), TEXT("native"), TEXT("final_super"), TEXT("public"), TEXT("internal"), TEXT("protected"), TEXT("private"), TEXT("scoped"), TEXT("epic_internal") }));
		});

		It("ListsOnlyThePublicFinalSuperComponents", [this]()
		{
			using namespace UE::Editor::DataStorage;
			TMap<FString, EVerseAccessLevel> Levels;
			for (TObjectIterator<UVerseClass> It; It; ++It)
			{
				const RowHandle ClassRow = It->IsFinalSuper() ? ResolveClassVersePathRow(*Storage, **It).GetValueOr(FTedsRowHandle{}) : InvalidRowHandle;
				if (!Storage->IsRowAvailable(ClassRow))
				{
					continue;
				}
				const TValueOrError<EVerseAccessLevel, UE::UnifiedError::FError> Access = GetVersePathAccess(*Storage, ClassRow, EVersePathAccessSetting::Read);
				if (Access.HasValue())
				{
					// A name of a public class and of an internal one stays public
					EVerseAccessLevel& Level = Levels.FindOrAdd(GetVersePathName(*Storage, ClassRow).GetValueOr(NAME_None).ToString(), Access.GetValue());
					Level = Access.GetValue() == EVerseAccessLevel::Public ? EVerseAccessLevel::Public : Level;
				}
			}
			for (const FString& Value : GetQueryValues(TEXT("component")))
			{
				const EVerseAccessLevel* Level = Levels.Find(Value);
				TestTrue(FString::Printf(TEXT("The final_super %s is public"), *Value), Level && *Level == EVerseAccessLevel::Public);
			}
		});

		It("MatchesTheComponentAndThePathOfAClass", [this]()
		{
			using namespace UE::Editor::DataStorage;
			auto FindRow = [this](const TCHAR* VersePath)
			{
				const RowHandle Row = Storage->LookupMappedRow(GetVersePathRootMapping().Key, FMapKey(NormalizeVersePathForLookup(VersePath)));
				return Storage->IsRowAvailable(Row) ? Row : InvalidRowHandle;
			};
			const RowHandle SpotLight = FindRow(TEXT("/Verse.org/SceneGraph/spot_light_component"));
			const RowHandle Mesh = FindRow(TEXT("/Verse.org/SceneGraph/mesh_component"));
			if (SpotLight == InvalidRowHandle || Mesh == InvalidRowHandle)
			{
				AddInfo(TEXT("SKIPPED: needs the Scene Graph Verse classes."));
				return;
			}
			TestTrue(TEXT("A spot light is a light"), MatchesFilter(ContentSource->MakeSearchFilter(TEXT("component"), TEXT("light_component")), SpotLight));
			TestTrue(TEXT("A component class which is no final_super matches"), MatchesFilter(ContentSource->MakeSearchFilter(TEXT("component"), TEXT("spot_light_component")), SpotLight));
			TestTrue(TEXT("A mesh is no light"), RejectsRow(ContentSource->MakeSearchFilter(TEXT("component"), TEXT("light_component")), Mesh));
			TestTrue(TEXT("The component values list the light"), GetQueryValues(TEXT("component")).Contains(TEXT("light_component")));
			TestFalse(TEXT("The component values list only the final_supers"), GetQueryValues(TEXT("component")).Contains(TEXT("spot_light_component")));
			if (const RowHandle Perspective = FindRow(TEXT("/Verse.org/SceneGraph/perspective_camera_component")); Perspective != InvalidRowHandle)
			{
				TestTrue(TEXT("A subclass matches its super"), MatchesFilter(ContentSource->MakeSearchFilter(TEXT("component"), TEXT("camera_component")), Perspective));
			}
			TestTrue(TEXT("Under its module"), MatchesFilter(ContentSource->MakeSearchFilter(TEXT("path"), TEXT("/Verse.org/SceneGraph")), SpotLight));
			TestTrue(TEXT("Not under a module of the same start"), RejectsRow(ContentSource->MakeSearchFilter(TEXT("path"), TEXT("/Verse.org/Scene")), SpotLight));
			TestTrue(TEXT("Under the root"), MatchesFilter(ContentSource->MakeSearchFilter(TEXT("path"), TEXT("/")), SpotLight));
			TestTrue(TEXT("Not in another domain of the same start"), RejectsRow(ContentSource->MakeSearchFilter(TEXT("path"), TEXT("/Verse")), SpotLight));
			TestTrue(TEXT("Every component class is a component"), MatchesFilter(ContentSource->MakeSearchFilter(TEXT("component"), TEXT("component")), SpotLight));
			FAssetData DragAsset;
			TestTrue(TEXT("A class row drags"), ContentSource->GetDragAssetData(SpotLight, DragAsset) && DragAsset.IsValid());
			// The class icons of FVerseContentBrowserStyle are named by the Verse names of the classes
			const UClass* SpotLightClass = VerseContentBrowser::Private::FindRowClass(*Storage, SpotLight);
			const FSlateIcon SpotLightIcon = FSlateIconFinder::FindIcon(TEXT("ClassIcon.spot_light_component"));
			TestTrue(TEXT("The spot light has its icon"), SpotLightClass && SpotLightIcon.IsSet()
				&& FSlateIconFinder::FindIconForClass(SpotLightClass).GetIcon() == SpotLightIcon.GetIcon());
		});

		It("MakesTheFilterOfEachQuery", [this]()
		{
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);
			const RowHandle ClassRow = AddRow(EVersePathKind::Class, TEXT("/Mod/my_class"), ModuleRow);
			const RowHandle ConstantRow = AddRow(EVersePathKind::Field, TEXT("/Mod/my_constant"), ModuleRow);
			const RowHandle VariableRow = AddRow(EVersePathKind::Field, TEXT("/Mod/my_variable"), ModuleRow);
			SetVersePathFlagForTesting(*Storage, VariableRow, EVersePathFlag::Var, true);
			SetVersePathFlagForTesting(*Storage, ClassRow, EVersePathFlag::Abstract, true);

			const TOptional<UE::Editor::ContentBrowser::FSearchFilter> ModuleFilter = ContentSource->MakeSearchFilter(TEXT("kind"), TEXT("module"));
			TestTrue(TEXT("The module filter matches a module"), MatchesFilter(ModuleFilter, ModuleRow));
			TestTrue(TEXT("The module filter does not match a class"), RejectsRow(ModuleFilter, ClassRow));
			TestTrue(TEXT("The class filter, in another case, matches a class"), MatchesFilter(ContentSource->MakeSearchFilter(TEXT("KIND"), TEXT("Class")), ClassRow));
			TestTrue(TEXT("The variable filter matches a variable"), MatchesFilter(ContentSource->MakeSearchFilter(TEXT("kind"), TEXT("variable")), VariableRow));
			TestTrue(TEXT("The constant filter does not match a variable"), RejectsRow(ContentSource->MakeSearchFilter(TEXT("kind"), TEXT("constant")), VariableRow));
			TestTrue(TEXT("The constant filter matches a constant"), MatchesFilter(ContentSource->MakeSearchFilter(TEXT("kind"), TEXT("constant")), ConstantRow));
			TestTrue(TEXT("The abstract filter matches an abstract class"), MatchesFilter(ContentSource->MakeSearchFilter(TEXT("<specifier>"), TEXT("abstract")), ClassRow));
			TestTrue(TEXT("The final filter does not match the class"), RejectsRow(ContentSource->MakeSearchFilter(TEXT("<specifier>"), TEXT("final")), ClassRow));

			// A domain has no access level, so no access filter matches it
			TestTrue(TEXT("The internal filter does not match a domain"), RejectsRow(ContentSource->MakeSearchFilter(TEXT("<access>"), TEXT("internal")), DomainRow));
			// The editor cannot set private access, so the test writes it as a compile of a nested class would
			SetCompiledVersePathAccessForTesting(*Storage, ClassRow, EVersePathAccessSetting::Read, FVerseAccessSpecifier(EVerseAccessLevel::Private));
			TestTrue(TEXT("The private filter matches a private class"), MatchesFilter(ContentSource->MakeSearchFilter(TEXT("<access>"), TEXT("private")), ClassRow));
			TestTrue(TEXT("The public filter does not match a private class"), RejectsRow(ContentSource->MakeSearchFilter(TEXT("<access>"), TEXT("public")), ClassRow));
			TestTrue(TEXT("The private specifier matches a private class"), MatchesFilter(ContentSource->MakeSearchFilter(TEXT("<specifier>"), TEXT("private")), ClassRow));

			const RowHandle MemberRow = AddRow(EVersePathKind::Field, TEXT("/Mod/my_class.my_field"), ClassRow);
			TestTrue(TEXT("A member is under its class"), MatchesFilter(ContentSource->MakeSearchFilter(TEXT("path"), Domain + TEXT("/Mod/my_class")), MemberRow));
			TestTrue(TEXT("A member is under its module"), MatchesFilter(ContentSource->MakeSearchFilter(TEXT("path"), Domain + TEXT("/Mod")), MemberRow));
			TestTrue(TEXT("A member is not under a domain of the same start"), RejectsRow(ContentSource->MakeSearchFilter(TEXT("path"), Domain.LeftChop(4)), MemberRow));

			TestTrue(TEXT("The filter of an unknown kind matches no class"), RejectsRow(ContentSource->MakeSearchFilter(TEXT("kind"), TEXT("struct")), ClassRow));
			TestTrue(TEXT("The filter of an unknown access level matches no class"), RejectsRow(ContentSource->MakeSearchFilter(TEXT("<access>"), TEXT("open")), ClassRow));
			// Any word of the specifier key gives a filter, which matches no row until a class has that specifier
			const TOptional<UE::Editor::ContentBrowser::FSearchFilter> UnknownSpecifierFilter = ContentSource->MakeSearchFilter(TEXT("<specifier>"), TEXT("my_specifier"));
			TestTrue(TEXT("A filter for a specifier which the menu does not list"), UnknownSpecifierFilter.IsSet());
			TestFalse(TEXT("The filter of an unknown specifier does not match the class"), MatchesFilter(UnknownSpecifierFilter, ClassRow));
			TestFalse(TEXT("No filter for an unknown key"), ContentSource->MakeSearchFilter(TEXT("color"), TEXT("red")).IsSet());
		});
	});

	Describe("ShownRows", [this]()
	{
		It("HidesTheFieldsWithNoAssetTheFunctionsAndTheAliases", [this]()
		{
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);
			const RowHandle ClassRow = AddRow(EVersePathKind::Class, TEXT("/Mod/my_class"), ModuleRow);
			const RowHandle InterfaceRow = AddRow(EVersePathKind::Interface, TEXT("/Mod/my_interface"), ModuleRow);
			const RowHandle FieldRow = AddRow(EVersePathKind::Field, TEXT("/Mod/my_constant"), ModuleRow);
			const RowHandle FunctionRow = AddRow(EVersePathKind::Function, TEXT("/Mod/my_function"), ModuleRow);
			const RowHandle AliasRow = AddRow(EVersePathKind::Alias, TEXT("/Mod/my_alias"), ModuleRow);

			const TFunction<bool(RowHandle)>& ExcludedItems = InitParams.ExcludedItems;
			if (!TestTrue(TEXT("The content source excludes rows"), static_cast<bool>(ExcludedItems)))
			{
				return;
			}
			TestFalse(TEXT("A module shows"), ExcludedItems(ModuleRow));
			TestFalse(TEXT("A class with no asset shows"), ExcludedItems(ClassRow));
			TestFalse(TEXT("An interface shows"), ExcludedItems(InterfaceRow));
			TestTrue(TEXT("A field with no asset is hidden"), ExcludedItems(FieldRow));
			TestTrue(TEXT("A function is hidden"), ExcludedItems(FunctionRow));
			TestTrue(TEXT("An alias is hidden"), ExcludedItems(AliasRow));
		});
	});

	Describe("VerseTypes", [this]()
	{
		It("ShowsTheVerseTypeOfTheClassOfTheValueOfAField", [this]()
		{
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);
			AddRow(EVersePathKind::Class, TEXT("/Mod/verse_cb_test_texture"), ModuleRow);
			AddRow(EVersePathKind::Interface, TEXT("/Mod/test_interface"), ModuleRow);

			const RowHandle VerseClassFieldRow = AddRow(EVersePathKind::Field, TEXT("/Mod/VerseClassValue"), ModuleRow);
			StageFieldValue(VerseClassFieldRow, AddTypeInfoRow(TEXT("/Mod/verse_cb_test_texture")), MakeEngineTextureAssetData());
			TestEqualSensitive(TEXT("The type of a value of a class with a Verse path"),
				ReadSearchableText(FVerseTypeCellWidgetConstructor(), VerseClassFieldRow), FString(TEXT("verse_cb_test_texture")));

			// A native class has no Verse path, so the type comes from its super class, and never from an interface which it implements
			const RowHandle NativeClassTypeInfoRow = AddTypeInfoRow(nullptr);
			const RowHandle InterfaceTypeInfoRow = AddTypeInfoRow(TEXT("/Mod/test_interface"));
			Storage->ChangeColumns(InterfaceTypeInfoRow).AddZeroed<FTypeInfoInterfaceTag>().Commit();
			const RelationTypeHandle TypeInheritsFromRelation = Storage->FindRelationType(TypeInfo::TypeInheritsFromRelationName);
			Storage->CreateRelation(TypeInheritsFromRelation, NativeClassTypeInfoRow, InterfaceTypeInfoRow);
			Storage->CreateRelation(TypeInheritsFromRelation, NativeClassTypeInfoRow, AddTypeInfoRow(TEXT("/Mod/verse_cb_test_texture")));
			const RowHandle NativeClassFieldRow = AddRow(EVersePathKind::Field, TEXT("/Mod/NativeClassValue"), ModuleRow);
			StageFieldValue(NativeClassFieldRow, NativeClassTypeInfoRow, MakeEngineTextureAssetData());
			TestEqualSensitive(TEXT("The type of a value of a native class"),
				ReadSearchableText(FVerseTypeCellWidgetConstructor(), NativeClassFieldRow), FString(TEXT("verse_cb_test_texture")));
		});
	});

	Describe("Details", [this]()
	{
		It("GivesTheVerseLinesOfAFieldThenTheEngineLinesOfItsAsset", [this]()
		{
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);
			AddRow(EVersePathKind::Class, TEXT("/Mod/verse_cb_test_texture"), ModuleRow);
			const RowHandle FieldRow = AddRow(EVersePathKind::Field, TEXT("/Mod/MyTexture"), ModuleRow);
			StageFieldValue(FieldRow, AddTypeInfoRow(TEXT("/Mod/verse_cb_test_texture")), MakeEngineTextureAssetData());

			TMap<FName, FString> VerseValues;
			for (const UE::Editor::ContentBrowser::FItemDetailsProperty& Property : VerseContentBrowser::MakeVerseInfoProperties(Storage, FieldRow))
			{
				VerseValues.Add(Property.Id, Property.Value.Get().ToString());
			}
			TestEqualSensitive(TEXT("The Verse type of the field"), VerseValues.FindRef(TEXT("Verse.VerseType")), FString(TEXT("verse_cb_test_texture")));
			TestTrue(TEXT("The specifiers line"), VerseValues.Contains(TEXT("Verse.Specifiers")));
			TestFalse(TEXT("No base type for a field"), VerseValues.Contains(TEXT("Verse.BaseType")));

			const TArray<UE::Editor::ContentBrowser::FItemDetailsProperty> EngineLines = VerseContentBrowser::MakeEngineInfoProperties(MakeEngineTextureAssetData());
			const UE::Editor::ContentBrowser::FItemDetailsProperty* PathLine = EngineLines.FindByPredicate([](const UE::Editor::ContentBrowser::FItemDetailsProperty& Property)
			{
				return Property.Id == TEXT("Verse.EnginePath");
			});
			if (TestNotNull(TEXT("The package path line"), PathLine))
			{
				// "Engine" before a key which a Verse reader could take for Verse data
				TestEqualSensitive(TEXT("The key of the package path"), PathLine->Label.BuildSourceString(), FString(TEXT("Engine Path")));
				TestEqualSensitive(TEXT("The package path"), PathLine->Value.Get().ToString(), FString(TEXT("/Engine/EngineResources")));
			}
		});
	});

	Describe("Filters", [this]()
	{
		It("ListsTheVerseTypesOfTheAssetsAndNoEngineClass", [this]()
		{
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);
			AddRow(EVersePathKind::Class, TEXT("/Mod/verse_cb_test_texture"), ModuleRow);
			const RowHandle TextureRow = AddRow(EVersePathKind::Field, TEXT("/Mod/TextureValue"), ModuleRow);
			StageFieldValue(TextureRow, AddTypeInfoRow(TEXT("/Mod/verse_cb_test_texture")), MakeEngineTextureAssetData());

			const TArray<FString> TypeNames = GetQueryValues(TEXT("type"));
			TestTrue(TEXT("The Verse type of the texture is a value"), TypeNames.Contains(TEXT("verse_cb_test_texture")));
			// The test uses the staged row, so a Verse type named Texture2D on another asset does not change the result
			TestTrue(TEXT("The filter of the engine class does not match the texture"), RejectsRow(ContentSource->MakeSearchFilter(TEXT("type"), TEXT("Texture2D")), TextureRow));
			TestTrue(TEXT("The filter of the type, in another case, matches the texture"), MatchesFilter(ContentSource->MakeSearchFilter(TEXT("type"), TEXT("Verse_CB_Test_Texture")), TextureRow));
			TestTrue(TEXT("The material filter does not match the texture"), RejectsRow(ContentSource->MakeSearchFilter(TEXT("type"), TEXT("material")), TextureRow));
		});

		It("MatchesTheTypesOfTheFieldsOfTwoClasses", [this]()
		{
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);
			AddRow(EVersePathKind::Class, TEXT("/Mod/verse_cb_test_texture"), ModuleRow);
			AddRow(EVersePathKind::Class, TEXT("/Mod/verse_cb_test_material"), ModuleRow);
			const RowHandle TextureTypeInfoRow = AddTypeInfoRow(TEXT("/Mod/verse_cb_test_texture"));
			const RowHandle FirstTextureRow = AddRow(EVersePathKind::Field, TEXT("/Mod/FirstTexture"), ModuleRow);
			StageFieldValue(FirstTextureRow, TextureTypeInfoRow, MakeEngineTextureAssetData());
			const RowHandle SecondTextureRow = AddRow(EVersePathKind::Field, TEXT("/Mod/SecondTexture"), ModuleRow);
			StageFieldValue(SecondTextureRow, TextureTypeInfoRow, MakeEngineTextureAssetData());
			const RowHandle MaterialRow = AddRow(EVersePathKind::Field, TEXT("/Mod/Material"), ModuleRow);
			StageFieldValue(MaterialRow, AddTypeInfoRow(TEXT("/Mod/verse_cb_test_material")), MakeEngineTextureAssetData());

			// One filter tests every row, so the type of a class is kept for its own fields only
			const TOptional<UE::Editor::ContentBrowser::FSearchFilter> TextureFilter = ContentSource->MakeSearchFilter(TEXT("type"), TEXT("verse_cb_test_texture"));
			TestTrue(TEXT("The first texture matches"), MatchesFilter(TextureFilter, FirstTextureRow));
			TestTrue(TEXT("The material does not match"), RejectsRow(TextureFilter, MaterialRow));
			TestTrue(TEXT("The second texture, of the same class, matches"), MatchesFilter(TextureFilter, SecondTextureRow));
			const TOptional<UE::Editor::ContentBrowser::FSearchFilter> MaterialFilter = ContentSource->MakeSearchFilter(TEXT("type"), TEXT("verse_cb_test_material"));
			TestTrue(TEXT("The material matches its type"), MatchesFilter(MaterialFilter, MaterialRow));
			TestTrue(TEXT("A texture does not match the material"), RejectsRow(MaterialFilter, SecondTextureRow));
			TestTrue(TEXT("Both types are values"), GetQueryValues(TEXT("type")).Contains(TEXT("verse_cb_test_material")) && GetQueryValues(TEXT("type")).Contains(TEXT("verse_cb_test_texture")));
		});

		It("FollowsTheVerseRowOfAClassWhichComesAfterTheFirstTest", [this]()
		{
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);
			AddRow(EVersePathKind::Class, TEXT("/Mod/verse_cb_test_texture"), ModuleRow);
			// The class of the value has a Verse path, but no Verse row yet, so the type comes from its super class until then
			const RowHandle LateTypeInfoRow = AddTypeInfoRow(TEXT("/Mod/verse_cb_test_late_texture"));
			const RelationTypeHandle TypeInheritsFromRelation = Storage->FindRelationType(TypeInfo::TypeInheritsFromRelationName);
			Storage->CreateRelation(TypeInheritsFromRelation, LateTypeInfoRow, AddTypeInfoRow(TEXT("/Mod/verse_cb_test_texture")));
			const RowHandle FieldRow = AddRow(EVersePathKind::Field, TEXT("/Mod/LateTexture"), ModuleRow);
			StageFieldValue(FieldRow, LateTypeInfoRow, MakeEngineTextureAssetData());

			const TOptional<UE::Editor::ContentBrowser::FSearchFilter> LateFilter = ContentSource->MakeSearchFilter(TEXT("type"), TEXT("verse_cb_test_late_texture"));
			TestTrue(TEXT("Before the Verse row of its class, the field has the type of the super class"), RejectsRow(LateFilter, FieldRow));
			AddRow(EVersePathKind::Class, TEXT("/Mod/verse_cb_test_late_texture"), ModuleRow);
			TestTrue(TEXT("Then the field has the type of its class"), MatchesFilter(LateFilter, FieldRow));
		});

		It("ListsOneValueForTheTypesOfOneNameInTwoModules", [this]()
		{
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			for (const TCHAR* ModulePath : { TEXT("/ModA"), TEXT("/ModB") })
			{
				const RowHandle ModuleRow = AddRow(EVersePathKind::Module, ModulePath, DomainRow);
				const FString TypePath = FString(ModulePath) + TEXT("/verse_cb_test_texture");
				AddRow(EVersePathKind::Class, *TypePath, ModuleRow);
				const RowHandle TextureRow = AddRow(EVersePathKind::Field, *(FString(ModulePath) + TEXT("/TextureValue")), ModuleRow);
				StageFieldValue(TextureRow, AddTypeInfoRow(*TypePath), MakeEngineTextureAssetData());
			}

			const TArray<FString> TypeNames = GetQueryValues(TEXT("type"));
			TestEqual(TEXT("The two types of one name are one value"), static_cast<int32>(Algo::Count(TypeNames, TEXT("verse_cb_test_texture"))), 1);
		});

		It("Reads the queries of the Content Browser as Verse queries", [this]()
		{
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);
			AddRow(EVersePathKind::Class, TEXT("/Mod/verse_cb_test_texture"), ModuleRow);
			AddRow(EVersePathKind::Class, TEXT("/Mod/verse_cb_test_material"), ModuleRow);
			AddRow(EVersePathKind::Class, TEXT("/Mod/verse_cb_test_mesh"), ModuleRow);
			// Classes which no other asset has, so the Verse types of their assets are the staged ones: the textures have only
			// OneTypeClass, the material and the mesh have TwoTypesClass, and the material type also has SharedTypeClass
			const FTopLevelAssetPath OneTypeClass(TEXT("/Script/VerseContentBrowserTests"), TEXT("VerseCBTestOneTypeAsset"));
			const FTopLevelAssetPath TwoTypesClass(TEXT("/Script/VerseContentBrowserTests"), TEXT("VerseCBTestTwoTypesAsset"));
			const FTopLevelAssetPath SharedTypeClass(TEXT("/Script/VerseContentBrowserTests"), TEXT("VerseCBTestSharedTypeAsset"));
			auto MakeAssetData = [](const TCHAR* AssetName, const FTopLevelAssetPath& ClassPath)
			{
				return FAssetData(FName(FString(TEXT("/Engine/VerseCBTests/")) + AssetName), FName(TEXT("/Engine/VerseCBTests")), FName(AssetName), ClassPath);
			};
			const RowHandle TextureTypeInfoRow = AddTypeInfoRow(TEXT("/Mod/verse_cb_test_texture"));
			const RowHandle MaterialTypeInfoRow = AddTypeInfoRow(TEXT("/Mod/verse_cb_test_material"));
			const RowHandle TextureRow = AddRow(EVersePathKind::Field, TEXT("/Mod/Texture"), ModuleRow);
			StageFieldValue(TextureRow, TextureTypeInfoRow, MakeAssetData(TEXT("Texture"), OneTypeClass));
			const RowHandle SecondTextureRow = AddRow(EVersePathKind::Field, TEXT("/Mod/SecondTexture"), ModuleRow);
			StageFieldValue(SecondTextureRow, TextureTypeInfoRow, MakeAssetData(TEXT("SecondTexture"), OneTypeClass));
			const RowHandle MaterialRow = AddRow(EVersePathKind::Field, TEXT("/Mod/Material"), ModuleRow);
			StageFieldValue(MaterialRow, MaterialTypeInfoRow, MakeAssetData(TEXT("Material"), TwoTypesClass));
			const RowHandle MeshRow = AddRow(EVersePathKind::Field, TEXT("/Mod/Mesh"), ModuleRow);
			StageFieldValue(MeshRow, AddTypeInfoRow(TEXT("/Mod/verse_cb_test_mesh")), MakeAssetData(TEXT("Mesh"), TwoTypesClass));
			const RowHandle SharedMaterialRow = AddRow(EVersePathKind::Field, TEXT("/Mod/SharedMaterial"), ModuleRow);
			StageFieldValue(SharedMaterialRow, MaterialTypeInfoRow, MakeAssetData(TEXT("SharedMaterial"), SharedTypeClass));

			auto Convert = [this](const TCHAR* SearchText) { return ContentSource->ConvertContentBrowserSearch(SearchText); };
			// The All folder, as SContentBrowser saves it in the search of a dynamic collection
			TestEqualSensitive(TEXT("The All folder is the root of the Verse paths"), Convert(TEXT("Path:'/All'...")), FString(TEXT("path:/")));
			TestEqualSensitive(TEXT("Each query of a saved search keeps its brackets"), Convert(TEXT("(Path:'/All'...) AND (kind:class )")), FString(TEXT("(path:/) AND (kind:class )")));
			TestEqualSensitive(TEXT("A query with == is a query with ="), Convert(TEXT("Class==VerseCBTestOneTypeAsset")), FString(TEXT("type:verse_cb_test_texture")));
			TestEqualSensitive(TEXT("A query with !: hides the type"), Convert(TEXT("Class!:VerseCBTestOneTypeAsset")), FString(TEXT("not(type:verse_cb_test_texture)")));
			TestEqualSensitive(TEXT("The one class of a Verse type is the query of the type"), Convert(TEXT("Class=VerseCBTestOneTypeAsset")), FString(TEXT("type:verse_cb_test_texture")));
			TestTrue(TEXT("The query of the type matches the assets of the class"), MatchesFilter(ContentSource->MakeSearchFilter(TEXT("type"), TEXT("verse_cb_test_texture")), SecondTextureRow));
			TestEqualSensitive(TEXT("The type key with the name of a class reads it as the class"), Convert(TEXT("Type=VerseCBTestOneTypeAsset")), FString(TEXT("type:verse_cb_test_texture")));
			// The old Content Browser query "Type=/Script/Module.Class" names the class by its path, which is no Verse type name
			TestEqualSensitive(TEXT("The type key with the path of a class reads it as the class"), Convert(TEXT("Type=/Script/VerseContentBrowserTests.VerseCBTestOneTypeAsset")), FString(TEXT("type:verse_cb_test_texture")));
			TestEqualSensitive(TEXT("The class key with the path of a class reads it as the class"), Convert(TEXT("Class=/Script/VerseContentBrowserTests.VerseCBTestOneTypeAsset")), FString(TEXT("type:verse_cb_test_texture")));
			TestEqualSensitive(TEXT("A class which is not equal hides the assets of its type"), Convert(TEXT("Class!=VerseCBTestOneTypeAsset")), FString(TEXT("not(type:verse_cb_test_texture)")));
			TestEqualSensitive(TEXT("A class after the ! of NOT hides the assets of its type"), Convert(TEXT("!Class=VerseCBTestOneTypeAsset")), FString(TEXT("not(type:verse_cb_test_texture)")));
			TestEqualSensitive(TEXT("A class in the brackets of NOT hides the assets of its type"), Convert(TEXT("NOT(Class=VerseCBTestOneTypeAsset)")), FString(TEXT("not(type:verse_cb_test_texture)")));
			TestEqualSensitive(TEXT("A class in the brackets of NOT with a space before the closing bracket hides the assets of its type"),
				Convert(TEXT("NOT(Class=VerseCBTestOneTypeAsset )")), FString(TEXT("not(type:verse_cb_test_texture)")));
			TestEqualSensitive(TEXT("A class after NOT and a space hides the assets of its type"), Convert(TEXT("NOT Class=VerseCBTestOneTypeAsset")), FString(TEXT("not(type:verse_cb_test_texture)")));
			TestEqualSensitive(TEXT("A word before the ! of NOT stays apart from the query"), Convert(TEXT("Rock!Class=VerseCBTestOneTypeAsset")), FString(TEXT("Rock not(type:verse_cb_test_texture)")));
			TestEqualSensitive(TEXT("A word after the brackets of a hiding query stays apart from the query"),
				Convert(TEXT("(Class!=VerseCBTestOneTypeAsset)Rock")), FString(TEXT("not(type:verse_cb_test_texture) Rock")));
			TestEqualSensitive(TEXT("A class which is not equal, alone in the brackets of a saved search, loses the brackets"),
				Convert(TEXT("(Class!=VerseCBTestOneTypeAsset) AND (Path:'/All'...)")), FString(TEXT("not(type:verse_cb_test_texture) AND (path:/)")));
			TestEqualSensitive(TEXT("A class after NOT, alone in the brackets of a saved search, loses the brackets"),
				Convert(TEXT("(NOT Class=VerseCBTestOneTypeAsset ) AND (Path:'/All'...)")), FString(TEXT("not(type:verse_cb_test_texture) AND (path:/)")));
			TestEqualSensitive(TEXT("A NOT bracket around a query and a word stays, and the query converts"),
				Convert(TEXT("NOT(Class=VerseCBTestOneTypeAsset AND Rock)")), FString(TEXT("NOT(type:verse_cb_test_texture AND Rock)")));
			TestEqualSensitive(TEXT("Each class around an OR with no space converts, with a space around the OR"),
				Convert(TEXT("Class=VerseCBTestOneTypeAsset||Class=VerseCBTestTwoTypesAsset")), FString(TEXT("type:verse_cb_test_texture || type:verse_cb_test_material")));
			TestEqualSensitive(TEXT("Each class around an OR with spaces converts"),
				Convert(TEXT("Class=VerseCBTestOneTypeAsset OR Class=VerseCBTestTwoTypesAsset")), FString(TEXT("type:verse_cb_test_texture OR type:verse_cb_test_material")));
			TestEqualSensitive(TEXT("A class with spaces around its sign converts"), Convert(TEXT("Class = VerseCBTestOneTypeAsset")), FString(TEXT("type:verse_cb_test_texture")));
			TestEqualSensitive(TEXT("A class in quotes converts"), Convert(TEXT("Class=\"VerseCBTestOneTypeAsset\"")), FString(TEXT("type:verse_cb_test_texture")));
			TestEqualSensitive(TEXT("A class after a key in quotes converts"), Convert(TEXT("\"Class\"=VerseCBTestOneTypeAsset")), FString(TEXT("type:verse_cb_test_texture")));
			TestEqualSensitive(TEXT("A class with the + mark of a whole value is the query of its type"), Convert(TEXT("Type=+VerseCBTestOneTypeAsset")), FString(TEXT("type:verse_cb_test_texture")));
			TestEqualSensitive(TEXT("A class with the - mark of a different value hides the assets of its type"), Convert(TEXT("Class=-VerseCBTestOneTypeAsset")), FString(TEXT("not(type:verse_cb_test_texture)")));
			TestEqualSensitive(TEXT("A class with the ... mark of a part stays a search"), Convert(TEXT("Class=VerseCBTestOne...")), FString(TEXT("Class=VerseCBTestOne...")));

			TestEqualSensitive(TEXT("A class of two types is the query of the first type by name"), Convert(TEXT("Class=VerseCBTestTwoTypesAsset")), FString(TEXT("type:verse_cb_test_material")));
			TestTrue(TEXT("The query of the first type matches the asset of the first type"), MatchesFilter(ContentSource->MakeSearchFilter(TEXT("type"), TEXT("verse_cb_test_material")), MaterialRow));
			TestTrue(TEXT("The query of the first type does not match the asset of the other type"), RejectsRow(ContentSource->MakeSearchFilter(TEXT("type"), TEXT("verse_cb_test_material")), MeshRow));

			TestEqualSensitive(TEXT("A class which shares its Verse type is the query of the type"), Convert(TEXT("Class=VerseCBTestSharedTypeAsset")), FString(TEXT("type:verse_cb_test_material")));
			TestTrue(TEXT("The query of the shared type matches the asset of the class"), MatchesFilter(ContentSource->MakeSearchFilter(TEXT("type"), TEXT("verse_cb_test_material")), SharedMaterialRow));

			TestEqualSensitive(TEXT("A part of a class name is the query of a type of that name"), Convert(TEXT("Class=VerseCBTestOneType")), FString(TEXT("type:VerseCBTestOneType")));
			TestTrue(TEXT("A type of a part of a class name does not match the assets of the class"), RejectsRow(ContentSource->MakeSearchFilter(TEXT("type"), TEXT("VerseCBTestOneType")), TextureRow));
			TestEqualSensitive(TEXT("The class name matches with another case"), Convert(TEXT("Class=versecbtestonetypeasset")), FString(TEXT("type:verse_cb_test_texture")));

			TestEqualSensitive(TEXT("A Verse type stays a Verse query"), Convert(TEXT("type:verse_cb_test_texture")), FString(TEXT("type:verse_cb_test_texture")));
			TestTrue(TEXT("A type which no row has yet is a Verse query"), ContentSource->MakeSearchFilter(TEXT("type"), TEXT("verse_cb_test_later_type")).IsSet());
			TestEqualSensitive(TEXT("A type which is only a part of a class name stays a Verse query"), Convert(TEXT("type:VerseCBTest")), FString(TEXT("type:VerseCBTest")));
			TestEqualSensitive(TEXT("A class of no Verse asset is the query of a type of that name"), Convert(TEXT("Class=Actor")), FString(TEXT("type:Actor")));
			TestTrue(TEXT("The type of a class of no Verse asset matches no asset"), RejectsRow(ContentSource->MakeSearchFilter(TEXT("type"), TEXT("Actor")), TextureRow));
			// The virtual path of the folder, which has "/All" before it while the Content Browser shows the All folder
			TStringBuilder<256> FolderPath;
			UContentBrowserDataSubsystem* Subsystem = IContentBrowserDataModule::Get().GetSubsystem();
			if (!TestNotNull(TEXT("The Content Browser data subsystem"), Subsystem))
			{
				return;
			}
			Subsystem->ConvertInternalPathToVirtual(TEXTVIEW("/Engine/VerseCBTests"), FolderPath);
			const FString NoModuleQuery = TEXT("Path:") + FString(FolderPath.ToView());
			TestEqualSensitive(TEXT("A folder of the Content Browser with no Verse path stays a path query"), Convert(*NoModuleQuery), NoModuleQuery);
			TestTrue(TEXT("The filter of a folder of the Content Browser with no Verse path matches no asset"), RejectsRow(ContentSource->MakeSearchFilter(TEXT("path"), FolderPath.ToView()), TextureRow));
		});

		It("Reads a folder of a plugin as the Verse path of the plugin", [this]()
		{
			const TSharedPtr<IPlugin> Plugin = FindMountedVersePlugin();
			if (!Plugin)
			{
				AddInfo(TEXT("Skipped: this project mounts no plugin with content and a Verse path"));
				return;
			}
			UContentBrowserDataSubsystem* Subsystem = IContentBrowserDataModule::Get().GetSubsystem();
			if (!TestNotNull(TEXT("The Content Browser data subsystem"), Subsystem))
			{
				return;
			}
			const FString PluginPackagePath = TEXT("/") + Plugin->GetName();
			TStringBuilder<256> PluginFolderPath;
			Subsystem->ConvertInternalPathToVirtual(PluginPackagePath, PluginFolderPath);
			TStringBuilder<256> PropsFolderPath;
			Subsystem->ConvertInternalPathToVirtual(PluginPackagePath + TEXT("/Props"), PropsFolderPath);

			// SContentBrowser saves a folder with "..." after it for its subfolders
			TestEqualSensitive(TEXT("The folder of a plugin is the Verse path of the plugin"),
				ContentSource->ConvertContentBrowserSearch(TEXT("Path:") + FString(PluginFolderPath.ToView()) + TEXT("...")), TEXT("path:") + Plugin->GetVersePath());
			TestEqualSensitive(TEXT("A subfolder of a plugin is the Verse path of the plugin with the subfolder"),
				ContentSource->ConvertContentBrowserSearch(TEXT("Path:") + FString(PropsFolderPath.ToView()) + TEXT("...")), TEXT("path:") + Plugin->GetVersePath() + TEXT("/Props"));
		});

		It("Gives a key to the folder of a module and none to a folder at the Verse path of a class", [this]()
		{
			const TSharedPtr<IPlugin> Plugin = FindMountedVersePlugin();
			if (!Plugin)
			{
				AddInfo(TEXT("Skipped: this project mounts no plugin with content and a Verse path"));
				return;
			}
			// A folder keeps its key while the asset registry loads, as it can still find an asset of the folder
			IAssetRegistry::GetChecked().WaitForCompletion();
			const FString Name = FString::Printf(TEXT("Vcb%s"), *FGuid::NewGuid().ToString(EGuidFormats::Digits));
			AddRowAtPath(EVersePathKind::Module, Plugin->GetVersePath() + TEXT("/") + Name + TEXT("Module"), InvalidRowHandle);
			AddRowAtPath(EVersePathKind::Class, Plugin->GetVersePath() + TEXT("/") + Name + TEXT("Class"), InvalidRowHandle);
			const FString PackagePath = TEXT("/") + Plugin->GetName() + TEXT("/") + Name;
			TestFalse(TEXT("A key for the folder of a module"), ContentSource->GetFolderPathKey(PackagePath + TEXT("Module")).IsEmpty());
			TestTrue(TEXT("No key for a folder with no module at the Verse path of a class"), ContentSource->GetFolderPathKey(PackagePath + TEXT("Class")).IsEmpty());
		});

		It("Converts a query after the first NAME_SIZE characters of a saved search", [this]()
		{
			FString Words;
			while (Words.Len() < NAME_SIZE)
			{
				Words += TEXT("Rock ");
			}
			TestEqualSensitive(TEXT("The query at the end converts"), ContentSource->ConvertContentBrowserSearch(Words + TEXT("Path:'/All'...")), Words + TEXT("path:/"));
		});

		It("Keeps a saved search with a word of NAME_SIZE characters as it is", [this]()
		{
			// The reader of the old search makes an FName of the key of the long word
			const FString SearchText = TEXT("Path:'/All'... ") + FString::ChrN(NAME_SIZE, TEXT('a')) + TEXT("=Rock Path:'/All'...");
			TestEqualSensitive(TEXT("The saved search stays"), ContentSource->ConvertContentBrowserSearch(SearchText), SearchText);
		});

		It("Keeps a saved search with a quoted key of NAME_SIZE characters with spaces as it is", [this]()
		{
			// The reader of the old search makes an FName of the quoted key, spaces included
			FString QuotedKey = TEXT("\"");
			while (QuotedKey.Len() <= NAME_SIZE)
			{
				QuotedKey += TEXT("a ");
			}
			const FString SearchText = TEXT("Path:'/All'... ") + QuotedKey + TEXT("\"=Rock");
			TestEqualSensitive(TEXT("The saved search stays"), ContentSource->ConvertContentBrowserSearch(SearchText), SearchText);
		});

		It("Keeps a saved search with brackets deeper than 32 brackets as it is", [this]()
		{
			// The reader of the old search compiles each bracket in a call of its own, with room for each word after it
			const FString SearchText = TEXT("Path:'/All'... AND ") + FString::ChrN(33, TEXT('(')) + TEXT("Path:'/All'...") + FString::ChrN(33, TEXT(')'));
			TestEqualSensitive(TEXT("The saved search stays"), ContentSource->ConvertContentBrowserSearch(SearchText), SearchText);
		});
	});

	// Each test stages a test mount point with the Verse path <test domain>/Mount, its module, and asset rows in its folders
	Describe("ExtraItems", [this]()
	{
		BeforeEach([this]()
		{
			ExtraMountName = FString::Printf(TEXT("VcbMount%s"), *FGuid::NewGuid().ToString(EGuidFormats::Digits));
			ExtraMountVersePath = Domain + TEXT("/Mount");
			VerseContentBrowser::FVerseExtraItems::SetVerseMountsForTesting({ { ExtraMountName, ExtraMountVersePath } }, [this]() { return StagedAssetPaths; });
			// The content source of a test gets shared items of its own, so an open Verse Browser keeps its items while the test runs. The
			// content source of the outer BeforeEach has the shared items of the views, so the test makes its content source again
			EditorSharedExtraItems = VerseContentBrowser::FVerseExtraItems::GetShared(*Storage);
			TestSharedExtraItems = MakeShared<VerseContentBrowser::FVerseExtraItems>(*Storage);
			VerseContentBrowser::FVerseExtraItems::SetSharedForTesting(TestSharedExtraItems.ToSharedRef());
			ContentSource = MakeUnique<FVerseContentSource>();
			ContentSource->OnContentSourceEnabled();
			InitParams = {};
			ContentSource->GetAssetViewInitParams(InitParams);
			ExtraItems = MakeUnique<VerseContentBrowser::FVerseExtraItems>(*Storage);
			// The extra items wait for the first domain row of the registry, so a test of a domain with no row does not depend on the
			// domains of the editor
			FindOrAddLocationRow(Domain);
		});

		AfterEach([this]()
		{
			Storage->OnUpdateCompleted().Remove(UpdateCompletedHandle);
			UpdateCompletedHandle.Reset();
			// Before the staged rows go, so the observers do not see them
			ExtraItems.Reset();
			VerseContentBrowser::FVerseExtraItems::SetVerseMountsForTesting({}, nullptr);
			TestSharedExtraItems->Reset();
			TestSharedExtraItems.Reset();
			VerseContentBrowser::FVerseExtraItems::SetSharedForTesting(EditorSharedExtraItems.ToSharedRef());
			EditorSharedExtraItems.Reset();
		});

		It("Lists an asset in the virtual module of its path", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("Sub")), TEXT("SM_Rock"));

			const TArray<RowHandle> ModuleItems = FindExtraItems(ModuleRow);
			const RowHandle VirtualSubModule = FindExtraItemByName(ModuleItems, TEXT("Sub"));
			if (!TestTrue(TEXT("The virtual module"), Storage->IsRowAvailable(VirtualSubModule)) || !TestEqual(TEXT("The virtual module only in the module"), ModuleItems, TArray<RowHandle>({ VirtualSubModule })))
			{
				return;
			}
			const TArray<RowHandle> SubItems = FindExtraItems(VirtualSubModule);
			const RowHandle RockItem = FindExtraItemByName(SubItems, TEXT("SM_Rock"));
			TestTrue(TEXT("The asset in the virtual module"), Storage->IsRowAvailable(RockItem));
			TestEqualSensitive(TEXT("The Verse path of the asset"), VerseContentBrowser::GetItemVersePath(*Storage, RockItem), ExtraMountVersePath + TEXT("/Sub/SM_Rock"));
			InitParams.Hierarchy->NavigableConditions.Compile(Queries::FEditorStorageQueryConditionCompileContext(Storage));
			TestTrue(TEXT("The view can open the virtual module"), Storage->MatchesColumns(VirtualSubModule, InitParams.Hierarchy->NavigableConditions));
			TestFalse(TEXT("The view cannot open the asset"), Storage->MatchesColumns(RockItem, InitParams.Hierarchy->NavigableConditions));
			TestFalse(TEXT("The asset passes ExcludedItems"), InitParams.ExcludedItems && InitParams.ExcludedItems(RockItem));
		});

		It("Puts a new Verse file of the Add menu in the folder of a virtual module", [this]()
		{
			SetTestNewVerseFileSources(/*bFoldersExist=*/ false);
			// The default name of the new file asks if the file is taken in the folder of the module
			VerseContentBrowser::FNewVerseFileSources Sources = VerseContentBrowser::GatherNewVerseFileSources();
			const TSharedRef<TArray<FString>> CheckedFiles = MakeShared<TArray<FString>>();
			Sources.Disk.FileExists = [CheckedFiles](const FString& FilePath)
			{
				CheckedFiles->Add(FilePath);
				return false;
			};
			VerseContentBrowser::SetNewVerseFileSourcesForTesting(MoveTemp(Sources));
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("Sub")), TEXT("SM_Rock"));
			const RowHandle VirtualSubModule = FindExtraItemByName(FindViewExtraItems(ModuleRow), TEXT("Sub"));
			if (!TestTrue(TEXT("The virtual module"), Storage->IsRowAvailable(VirtualSubModule)))
			{
				return;
			}

			TestTrue(TEXT("The entry runs"), RunMenuEntry(GenerateAddNewMenu({ VirtualSubModule }), TEXT("ClassTemplate")));
			TestTrue(TEXT("The new file goes to the folder of the virtual module"), CheckedFiles->ContainsByPredicate([](const FString& FilePath)
			{
				return FilePath.Equals(TEXT("C:/Project/Content/Mount/Sub/new_class.verse"), ESearchCase::CaseSensitive);
			}));
		});

		It("Lists no redirector or asset with a Verse definition", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Moved"), TEXT("/Script/CoreUObject.ObjectRedirector"));
			const RowHandle LinkedAssetRow = AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Linked"));
			Storage->CreateRelation(Storage->FindRelationType(UE::Editor::AssetData::VerseTypeAssetRelationName), AddDataRow(), LinkedAssetRow);
			AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Shown"));

			const TArray<RowHandle> Items = FindExtraItems(ModuleRow);
			TestEqual(TEXT("The item of the plain asset only"), Items, TArray<RowHandle>({ FindExtraItemByName(Items, TEXT("SM_Shown")) }));
		});

		It("Lists no asset of a link which waits for its asset", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			const RowHandle AssetRow = AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Rock"));
			// A Verse build makes the links again, which wait one update of the data storage for the asset row
			Storage->ChangeColumns(AddDataRow())
				.AddData(FUnresolvedVerseAssetRelationColumn{ .AssetPath = Storage->GetColumn<FAssetDataColumn_Experimental>(AssetRow)->AssetData.GetSoftObjectPath() })
				.Commit();
			AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Shown"));

			const TArray<RowHandle> Items = FindExtraItems(ModuleRow);
			TestEqual(TEXT("The item of the plain asset only"), Items, TArray<RowHandle>({ FindExtraItemByName(Items, TEXT("SM_Shown")) }));
		});

		It("Lists no asset with no Verse path", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(TEXT("/Engine/VerseCBTests"), TEXT("SM_Engine"));
			AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Shown"));

			const TArray<RowHandle> Items = FindExtraItems(ModuleRow);
			TestEqual(TEXT("The item of the asset with a Verse path only"), Items, TArray<RowHandle>({ FindExtraItemByName(Items, TEXT("SM_Shown")) }));
			TestEqual(TEXT("No item at the root"), FindExtraItems(GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{})).Num(), 0);
		});

		It("Keeps apart the items of two Verse paths which differ only by case, as Verse does", [this]()
		{
			const FString OtherMountName = FString::Printf(TEXT("VcbMount%s"), *FGuid::NewGuid().ToString(EGuidFormats::Digits));
			const FString OtherMountVersePath = Domain + TEXT("/mount");
			VerseContentBrowser::FVerseExtraItems::SetVerseMountsForTesting({ { ExtraMountName, ExtraMountVersePath }, { OtherMountName, OtherMountVersePath } }, [this]() { return StagedAssetPaths; });
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Rock"));
			AddAssetRow(TEXT("/") + OtherMountName, TEXT("SM_Tree"));

			const TArray<RowHandle> ModuleItems = FindExtraItems(ModuleRow);
			TestEqual(TEXT("Only the asset of the module in the module"), ModuleItems, TArray<RowHandle>({ FindExtraItemByName(ModuleItems, TEXT("SM_Rock")) }));
			const TArray<RowHandle> DomainItems = FindExtraItems(FindOrAddLocationRow(Domain));
			const RowHandle OtherModule = FindExtraItemByName(DomainItems, TEXT("mount"));
			if (!TestTrue(TEXT("A virtual module for the Verse path in the other case"), Storage->IsRowAvailable(OtherModule)))
			{
				return;
			}
			const TArray<RowHandle> OtherItems = FindExtraItems(OtherModule);
			TestEqual(TEXT("Only the asset of the other case in its virtual module"), OtherItems, TArray<RowHandle>({ FindExtraItemByName(OtherItems, TEXT("SM_Tree")) }));
			TestEqual(TEXT("No item at the Verse path of the module in the other case"), ExtraItems->FindItemsByVersePath(OtherMountVersePath + TEXT("/SM_Rock")).Num(), 0);
		});

		It("Spells the domain of a path key as the virtual module of the domain", [this]()
		{
			// Two plugins whose Verse paths differ only by the case of a domain with no Verse definition share one virtual module
			const FString VirtualDomain = FString::Printf(TEXT("/vcb%s.org"), *FGuid::NewGuid().ToString(EGuidFormats::Digits).ToLower());
			const FString OtherMountName = FString::Printf(TEXT("VcbMount%s"), *FGuid::NewGuid().ToString(EGuidFormats::Digits));
			VerseContentBrowser::FVerseExtraItems::SetVerseMountsForTesting({ { ExtraMountName, VirtualDomain + TEXT("/A") }, { OtherMountName, VirtualDomain.ToUpper() + TEXT("/B") } },
				[this]() { return StagedAssetPaths; });
			AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Rock"));
			AddAssetRow(TEXT("/") + OtherMountName, TEXT("SM_Tree"));
			const TArray<RowHandle> DomainItems = FindExtraItems(GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			const FVerseExtraItemColumn* DomainItem = DomainItems.Num() == 1 ? Storage->GetColumn<FVerseExtraItemColumn>(DomainItems[0]) : nullptr;
			if (!TestNotNull(TEXT("One virtual module for the domain in both cases"), DomainItem))
			{
				return;
			}
			// The upper case comes first in case-sensitive order, whichever asset the build reaches first
			TestEqualSensitive(TEXT("The virtual module takes the first spelling of the plugins"), DomainItem->Name, FPaths::GetCleanFilename(VirtualDomain.ToUpper()));

			for (const FString& ModulePath : { VirtualDomain + TEXT("/A"), VirtualDomain.ToUpper() + TEXT("/B") })
			{
				UE::Core::FVersePath VersePath;
				UE::Core::FVersePath::TryMake(VersePath, ModulePath);
				TestEqualSensitive(*FString::Printf(TEXT("The key of %s spells the domain as its virtual module"), *ModulePath),
					FVerseContentSource::MakePathKey(*Storage, ExtraItems.Get(), VersePath, FStringView(), /*bIsFolder=*/ true),
					UE::Editor::ContentBrowser::MakeItemPathKey({ DomainItem->Name, FPaths::GetCleanFilename(ModulePath) }, FStringView()));
			}
		});

		It("Spells the domain of a path key as the shown virtual module after a plugin with another spelling mounts", [this]()
		{
			const FString VirtualDomain = FString::Printf(TEXT("/vcb%s.org"), *FGuid::NewGuid().ToString(EGuidFormats::Digits).ToLower());
			const FString OtherMountName = FString::Printf(TEXT("VcbMount%s"), *FGuid::NewGuid().ToString(EGuidFormats::Digits));
			VerseContentBrowser::FVerseExtraItems::SetVerseMountsForTesting({ { ExtraMountName, VirtualDomain + TEXT("/A") } }, [this]() { return StagedAssetPaths; });
			AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Rock"));
			const RowHandle RootRow = GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{});
			const TArray<RowHandle> DomainItems = FindExtraItems(RootRow);
			if (!TestEqual(TEXT("One virtual module for the domain"), DomainItems.Num(), 1))
			{
				return;
			}

			// The upper case comes first in case-sensitive order, so the new plugin would name a new virtual module of the domain
			ExtraItems->SetMountForTesting(OtherMountName, VirtualDomain.ToUpper() + TEXT("/B"));
			AddAssetRow(TEXT("/") + OtherMountName, TEXT("SM_Tree"));
			TestEqual(TEXT("The same virtual module for the domain"), FindExtraItems(RootRow), DomainItems);
			const FVerseExtraItemColumn* DomainItem = Storage->GetColumn<FVerseExtraItemColumn>(DomainItems[0]);
			if (!TestNotNull(TEXT("The virtual module of the domain"), DomainItem))
			{
				return;
			}
			TestEqualSensitive(TEXT("The virtual module keeps its name"), DomainItem->Name, FPaths::GetCleanFilename(VirtualDomain));
			UE::Core::FVersePath VersePath;
			UE::Core::FVersePath::TryMake(VersePath, VirtualDomain.ToUpper() + TEXT("/B"));
			TestEqualSensitive(TEXT("The key of the new plugin spells the domain as the shown virtual module"),
				FVerseContentSource::MakePathKey(*Storage, ExtraItems.Get(), VersePath, FStringView(), /*bIsFolder=*/ true),
				UE::Editor::ContentBrowser::MakeItemPathKey({ DomainItem->Name, TEXT("B") }, FStringView()));
		});

		// A test mount point is no plugin, so the tests below set its Verse path as the handlers of the plugin events do
		It("Names the virtual module of a domain when a plugin below it mounts", [this]()
		{
			const FString VirtualDomain = FString::Printf(TEXT("/vcb%s.org"), *FGuid::NewGuid().ToString(EGuidFormats::Digits).ToLower());
			VerseContentBrowser::FVerseExtraItems::SetVerseMountsForTesting({ { ExtraMountName, VirtualDomain + TEXT("/A/Sub") } }, [this]() { return StagedAssetPaths; });
			AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Rock"));
			const TArray<RowHandle> DomainItems = FindExtraItems(GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			if (!TestEqual(TEXT("One virtual module for the domain"), DomainItems.Num(), 1))
			{
				return;
			}
			TArray<RowHandle> ChangedRows;
			const FDelegateHandle ChangedHandle = ExtraItems->OnItemsChanged().AddLambda([&ChangedRows](TConstArrayView<RowHandle> Rows)
			{
				ChangedRows.Append(Rows);
			});

			// The plugins tell if the domain is read-only, and the new plugin adds no item to the domain
			ExtraItems->SetMountForTesting(FString::Printf(TEXT("VcbMount%s"), *FGuid::NewGuid().ToString(EGuidFormats::Digits)), VirtualDomain + TEXT("/A/Other"));
			ExtraItems->OnItemsChanged().Remove(ChangedHandle);
			TestTrue(TEXT("The change names the virtual module of the domain"), ChangedRows.Contains(DomainItems[0]));
		});

		It("Moves the items of a plugin whose Verse path changes", [this]()
		{
			const RowHandle DomainRow = FindOrAddLocationRow(Domain);
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Rock"));
			if (!TestEqual(TEXT("The item of the asset at the first Verse path"), FindExtraItems(ModuleRow).Num(), 1))
			{
				return;
			}

			ExtraItems->SetMountForTesting(ExtraMountName, Domain + TEXT("/Moved"));
			ExtraItems->ApplyChanges();
			// The new Verse path lists the assets of the mount point again, so FindItems reads the items, with no time slice for that list
			TestEqual(TEXT("No item at the first Verse path"), ExtraItems->FindItems(ModuleRow).Num(), 0);
			const RowHandle MovedModule = FindExtraItemByName(ExtraItems->FindItems(DomainRow), TEXT("Moved"));
			TestTrue(TEXT("The item of the asset at the new Verse path"), Storage->IsRowAvailable(FindExtraItemByName(ExtraItems->FindItems(MovedModule), TEXT("SM_Rock"))));
		});

		It("Removes the items of a plugin which unmounts", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("Sub")), TEXT("SM_Rock"));
			const RowHandle VirtualSubModule = FindExtraItemByName(FindExtraItems(ModuleRow), TEXT("Sub"));
			if (!TestTrue(TEXT("The virtual module before the unmount"), Storage->IsRowAvailable(VirtualSubModule)))
			{
				return;
			}

			ExtraItems->SetMountForTesting(ExtraMountName, FString());
			ExtraItems->ApplyChanges();
			TestEqual(TEXT("No extra item after the unmount"), FindExtraItems(ModuleRow).Num(), 0);
			TestFalse(TEXT("The empty virtual module is removed"), Storage->IsRowAvailable(VirtualSubModule));
		});

		It("Gives the virtual module the type of a module and the asset the type of the Content Browser", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			const RowHandle AssetRow = AddAssetRow(GetExtraPackagePath(TEXT("Sub")), TEXT("SM_Rock"));
			const RowHandle VirtualSubModule = FindExtraItemByName(FindExtraItems(ModuleRow), TEXT("Sub"));
			const RowHandle RockItem = FindExtraItemByName(FindExtraItems(VirtualSubModule), TEXT("SM_Rock"));

			TestEqualSensitive(TEXT("The name of the virtual module"), ReadSearchableText(FVerseNameCellWidgetConstructor(), VirtualSubModule), FString(TEXT("Sub")));
			TestEqualSensitive(TEXT("The name of the asset"), ReadSearchableText(FVerseNameCellWidgetConstructor(), RockItem), FString(TEXT("SM_Rock")));
			TestEqualSensitive(TEXT("The type of the virtual module"), ReadSearchableText(FVerseTypeCellWidgetConstructor(), VirtualSubModule), FString(TEXT("module")));
			const UAssetDefinitionRegistry* Registry = UAssetDefinitionRegistry::Get();
			const UAssetDefinition* AssetDefinition = Registry ? Registry->GetAssetDefinitionForAsset(Storage->GetColumn<FAssetDataColumn_Experimental>(AssetRow)->AssetData) : nullptr;
			if (TestNotNull(TEXT("The asset definition of a static mesh"), AssetDefinition))
			{
				TestEqualSensitive(TEXT("The type of the asset"), ReadSearchableText(FVerseTypeCellWidgetConstructor(), RockItem), AssetDefinition->GetAssetDisplayName().ToString());
			}
		});

		It("Adds the item of a new asset, named with its location in OnItemsChanged", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			TestEqual(TEXT("No extra item before the asset"), FindExtraItems(ModuleRow).Num(), 0);
			TArray<RowHandle> ChangedRows;
			const FDelegateHandle ChangedHandle = ExtraItems->OnItemsChanged().AddLambda([&ChangedRows](TConstArrayView<RowHandle> Rows)
			{
				ChangedRows.Append(Rows);
			});

			AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Rock"));
			const RowHandle RockItem = FindExtraItemByName(FindExtraItems(ModuleRow), TEXT("SM_Rock"));
			ExtraItems->OnItemsChanged().Remove(ChangedHandle);
			TestTrue(TEXT("The item of the new asset"), Storage->IsRowAvailable(RockItem));
			TestTrue(TEXT("The change names the item"), ChangedRows.Contains(RockItem));
			TestTrue(TEXT("The change names the location of the item"), ChangedRows.Contains(ModuleRow));
		});

		It("Removes the item of a removed asset", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			const RowHandle AssetRow = AddAssetRow(GetExtraPackagePath(TEXT("Sub")), TEXT("SM_Rock"));
			const RowHandle VirtualSubModule = FindExtraItemByName(FindExtraItems(ModuleRow), TEXT("Sub"));
			if (!TestTrue(TEXT("The item of the asset in its virtual module before the removal"),
				Storage->IsRowAvailable(FindExtraItemByName(FindExtraItems(VirtualSubModule), TEXT("SM_Rock")))))
			{
				return;
			}

			Storage->RemoveRow(AssetRow);
			ExtraItems->ApplyChanges();
			TestEqual(TEXT("No extra item after the removal"), FindExtraItems(ModuleRow).Num(), 0);
			TestFalse(TEXT("The empty virtual module is removed"), Storage->IsRowAvailable(VirtualSubModule));
		});

		It("Moves the item of a renamed asset", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			const RowHandle AssetRow = AddAssetRow(GetExtraPackagePath(TEXT("Sub")), TEXT("SM_Rock"));
			const RowHandle VirtualSubModule = FindExtraItemByName(FindExtraItems(ModuleRow), TEXT("Sub"));

			// A rename in place, as the asset registry gives the same row the new asset data
			const FString PackagePath = GetExtraPackagePath(TEXT(""));
			Storage->GetColumn<FAssetDataColumn_Experimental>(AssetRow)->AssetData =
				FAssetData(FName(PackagePath / TEXT("SM_Stone")), FName(PackagePath), FName(TEXT("SM_Stone")), FTopLevelAssetPath(TEXT("/Script/Engine.StaticMesh")));
			Storage->ChangeColumns(AssetRow).AddZeroed<FUpdatedPathTag>().Commit();
			ExtraItems->ApplyChanges();
			const TArray<RowHandle> ModuleItems = FindExtraItems(ModuleRow);
			TestEqual(TEXT("The renamed asset in the module"), ModuleItems, TArray<RowHandle>({ FindExtraItemByName(ModuleItems, TEXT("SM_Stone")) }));
			TestFalse(TEXT("The empty virtual module is removed"), Storage->IsRowAvailable(VirtualSubModule));
		});

		It("Shows the new case of a rename which changes only the case", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			const RowHandle AssetRow = AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_rock"));
			TestTrue(TEXT("The item of the first name"), Storage->IsRowAvailable(FindExtraItemByName(FindExtraItems(ModuleRow), TEXT("SM_rock"))));

			const FString PackagePath = GetExtraPackagePath(TEXT(""));
			Storage->GetColumn<FAssetDataColumn_Experimental>(AssetRow)->AssetData =
				FAssetData(FName(PackagePath / TEXT("SM_Rock")), FName(PackagePath), FName(TEXT("SM_Rock")), FTopLevelAssetPath(TEXT("/Script/Engine.StaticMesh")));
			Storage->ChangeColumns(AssetRow).AddZeroed<FUpdatedPathTag>().Commit();
			ExtraItems->ApplyChanges();
			const TArray<RowHandle> ModuleItems = FindExtraItems(ModuleRow);
			const RowHandle RockItem = FindExtraItemByName(ModuleItems, TEXT("SM_Rock"));
			TestEqual(TEXT("The item of the new name only"), ModuleItems, TArray<RowHandle>({ RockItem }));
			TestEqualSensitive(TEXT("The name in the new case"), ReadSearchableText(FVerseNameCellWidgetConstructor(), RockItem), FString(TEXT("SM_Rock")));
		});

		It("Removes the item of an asset which gets a Verse definition", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			const RowHandle AssetRow = AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Rock"));
			TestEqual(TEXT("The item before the link"), FindExtraItems(ModuleRow).Num(), 1);

			// The link resolves as in the processor of the links: the relation, then the removal of the request
			const RowHandle LinkRow = AddDataRow();
			Storage->ChangeColumns(LinkRow).AddData(FUnresolvedVerseAssetRelationColumn{ .AssetPath = Storage->GetColumn<FAssetDataColumn_Experimental>(AssetRow)->AssetData.GetSoftObjectPath() }).Commit();
			Storage->CreateRelation(Storage->FindRelationType(UE::Editor::AssetData::VerseTypeAssetRelationName), LinkRow, AssetRow);
			Storage->ChangeColumns(LinkRow).Remove<FUnresolvedVerseAssetRelationColumn>().Commit();
			ExtraItems->ApplyChanges();
			TestEqual(TEXT("No item after the link"), FindExtraItems(ModuleRow).Num(), 0);
		});

		It("Adds the item of an asset whose link request goes with no link", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			const RowHandle AssetRow = AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Rock"));
			const FSoftObjectPath AssetPath = Storage->GetColumn<FAssetDataColumn_Experimental>(AssetRow)->AssetData.GetSoftObjectPath();
			const RowHandle LinkRow = AddDataRow();
			Storage->ChangeColumns(LinkRow).AddData(FUnresolvedVerseAssetRelationColumn{ .AssetPath = AssetPath }).Commit();
			TestEqual(TEXT("No item while the request waits"), FindExtraItems(ModuleRow).Num(), 0);

			// A field which loses its asset path removes its request, and no link comes
			Storage->ChangeColumns(LinkRow).Remove<FUnresolvedVerseAssetRelationColumn>().Commit();
			ExtraItems->ApplyChanges();
			TestTrue(TEXT("The item of the asset"), Storage->IsRowAvailable(FindExtraItemByName(FindExtraItems(ModuleRow), TEXT("SM_Rock"))));
		});

		It("Adds the item of an asset whose last link goes on a refresh", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			const RowHandle AssetRow = AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Rock"));
			const RowHandle LinkRow = AddDataRow();
			Storage->ChangeColumns(LinkRow).AddZeroed<FVerseAssetTag>().Commit();
			Storage->CreateRelation(Storage->FindRelationType(UE::Editor::AssetData::VerseTypeAssetRelationName), LinkRow, AssetRow);
			TestEqual(TEXT("No item while a Verse definition links to the asset"), FindExtraItems(ModuleRow).Num(), 0);

			// A Verse build removes the value row of a field which became a class
			Storage->RemoveRow(LinkRow);
			ExtraItems->Refresh();
			TestTrue(TEXT("The item of the asset"), Storage->IsRowAvailable(FindExtraItemByName(FindExtraItems(ModuleRow), TEXT("SM_Rock"))));
		});

		It("Adds the item of an asset on a refresh when its only link is the old value of a field which became a class", [this]()
		{
			const RelationTypeHandle FieldValueOfRelation = UE::EntityEditor::VerseFields::FindFieldValueOfRelationType(*Storage);
			if (!TestTrue(TEXT("The relation of a field value is registered"), Storage->IsValidRelationType(FieldValueOfRelation)))
			{
				return;
			}
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			const RowHandle AssetRow = AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Rock"));
			const RowHandle FieldRow = AddRowAtPath(EVersePathKind::Field, ExtraMountVersePath + TEXT("/rock_field"), ModuleRow);
			const RowHandle ClassRow = AddRowAtPath(EVersePathKind::Class, ExtraMountVersePath + TEXT("/rock_class"), ModuleRow);
			const RowHandle ValueRow = AddDataRow();
			Storage->ChangeColumns(ValueRow).AddZeroed<FVerseAssetTag>().Commit();
			Storage->CreateRelation(FieldValueOfRelation, ValueRow, FieldRow);
			Storage->CreateRelation(Storage->FindRelationType(UE::Editor::AssetData::VerseTypeAssetRelationName), ValueRow, AssetRow);
			TestEqual(TEXT("No item while the value of a field links to the asset"), FindExtraItems(ModuleRow).Num(), 0);

			// As a recompile which changes the field into a class: the old value row keeps its link and points at a row which is not a field
			Storage->DestroyRelation(FieldValueOfRelation, ValueRow, FieldRow);
			Storage->CreateRelation(FieldValueOfRelation, ValueRow, ClassRow);
			ExtraItems->Refresh();
			TestTrue(TEXT("The item of the asset"), Storage->IsRowAvailable(FindExtraItemByName(FindExtraItems(ModuleRow), TEXT("SM_Rock"))));
		});

		It("Keeps the items of a virtual module under the module of a build", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("Sub")), TEXT("SM_Rock"));
			const RowHandle VirtualSubModule = FindExtraItemByName(FindExtraItems(ModuleRow), TEXT("Sub"));
			const RowHandle RockItem = FindExtraItemByName(FindExtraItems(VirtualSubModule), TEXT("SM_Rock"));

			// A build makes the module, and updates the registry
			const RowHandle SubModuleRow = AddRowAtPath(EVersePathKind::Module, ExtraMountVersePath + TEXT("/Sub"), ModuleRow);
			ExtraItems->Refresh();
			TestFalse(TEXT("The virtual module is removed"), Storage->IsRowAvailable(VirtualSubModule));
			TestEqual(TEXT("No virtual module beside the new module"), FindExtraItems(ModuleRow).Num(), 0);
			// The item keeps its row, so a view keeps its selection
			TestEqual(TEXT("The item of the asset in the new module"), FindExtraItems(SubModuleRow), TArray<RowHandle>({ RockItem }));
		});

		It("Makes a virtual module for a module which a build removes", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			const FString SubModulePath = ExtraMountVersePath + TEXT("/Sub");
			const RowHandle SubModuleRow = AddRowAtPath(EVersePathKind::Module, SubModulePath, ModuleRow);
			AddAssetRow(GetExtraPackagePath(TEXT("Sub")), TEXT("SM_Rock"));
			const RowHandle RockItem = FindExtraItemByName(FindExtraItems(SubModuleRow), TEXT("SM_Rock"));
			TestTrue(TEXT("The item in the module"), Storage->IsRowAvailable(RockItem));

			// A build removes the module, and updates the registry
			RemoveVersePathRowMappingForTesting(*Storage, SubModulePath);
			Storage->RemoveRow(SubModuleRow);
			ExtraItems->Refresh();
			const RowHandle VirtualSubModule = FindExtraItemByName(FindExtraItems(ModuleRow), TEXT("Sub"));
			TestTrue(TEXT("The virtual module in place of the module"), Storage->IsRowAvailable(VirtualSubModule));
			TestEqual(TEXT("The item of the asset in the virtual module"), FindExtraItems(VirtualSubModule), TArray<RowHandle>({ RockItem }));
		});

		It("Answers the view with the items shared by all the content sources", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Rock"));
			const TArray<RowHandle> Items = FindViewExtraItems(ModuleRow);
			TestTrue(TEXT("The item of the asset"), Storage->IsRowAvailable(FindExtraItemByName(Items, TEXT("SM_Rock"))));

			FVerseContentSource OtherContentSource;
			UE::Editor::ContentBrowser::FTableViewerInitParams OtherInitParams;
			OtherContentSource.GetAssetViewInitParams(OtherInitParams);
			TestEqual(TEXT("The same rows for another content source"), OtherInitParams.Hierarchy->FindExtraItems(ModuleRow), Items);
		});

		LatentIt("Keeps the extra items while the content source turns off and on again", [this](const FDoneDelegate& Done)
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("Sub")), TEXT("SM_Rock"));
			const TArray<RowHandle> Items = FindViewExtraItems(ModuleRow);
			if (!TestEqual(TEXT("The virtual module"), Items.Num(), 1))
			{
				Done.Execute();
				return;
			}

			// SContentSource turns off the content source, then destroys its view, which saves its current location by its path
			ContentSource->OnContentSourceDisabled();
			TestTrue(TEXT("The virtual module while the view saves its state"), Algo::AllOf(Items, [this](RowHandle Item) { return Storage->IsRowAvailable(Item); }));
			ContentSource->OnContentSourceEnabled();
			// The content source runs its ticker on the next frame. The editor updates the data storage on each frame
			const TSharedRef<int32> NumUpdates = MakeShared<int32>(0);
			UpdateCompletedHandle = Storage->OnUpdateCompleted().AddLambda([this, ModuleRow, Items, Done, NumUpdates]()
			{
				++(*NumUpdates);
				constexpr int32 NumWaitedUpdates = 2;
				if (*NumUpdates < NumWaitedUpdates)
				{
					return;
				}
				TestEqual(TEXT("The same rows after the content source turns on again"), FindViewExtraItems(ModuleRow), Items);
				Done.Execute();
				// The removal destroys this lambda and its captures, so it comes last
				FTypedElementOnDataStorageUpdate& UpdateCompleted = Storage->OnUpdateCompleted();
				const FDelegateHandle Handle = UpdateCompletedHandle;
				UpdateCompletedHandle.Reset();
				UpdateCompleted.Remove(Handle);
			});
		});

		LatentIt("Forwards the changes of the extra items to OnItemsChanged", [this](const FDoneDelegate& Done)
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			FindViewExtraItems(ModuleRow);
			const TSharedRef<TArray<RowHandle>> ChangedRows = MakeShared<TArray<RowHandle>>();
			// An empty change tells that any row can have changed, which names each row. Only an empty change after the item exists names it
			const TSharedRef<bool> bAreAllRowsChanged = MakeShared<bool>(false);
			const FDelegateHandle ChangedHandle = ContentSource->OnItemsChanged().AddLambda([this, ModuleRow, ChangedRows, bAreAllRowsChanged](TConstArrayView<RowHandle> Rows)
			{
				ChangedRows->Append(Rows);
				*bAreAllRowsChanged = *bAreAllRowsChanged
					|| (Rows.IsEmpty() && Storage->IsRowAvailable(FindExtraItemByName(InitParams.Hierarchy->FindExtraItems(ModuleRow), TEXT("SM_Rock"))));
			});

			AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Rock"));
			// The ticker of the extra items, then the ticker of the content source, run on the next frames. The editor updates the data
			// storage on each frame. The extra items make the item in a time slice, and the scheduler gives a time slice no frame limit, so
			// the test waits until the timeout of the latent test
			UpdateCompletedHandle = Storage->OnUpdateCompleted().AddLambda([this, ModuleRow, Done, ChangedRows, bAreAllRowsChanged, ChangedHandle]()
			{
				const RowHandle RockItem = FindExtraItemByName(InitParams.Hierarchy->FindExtraItems(ModuleRow), TEXT("SM_Rock"));
				const bool bIsItemNamed = *bAreAllRowsChanged || ChangedRows->Contains(RockItem);
				const bool bIsLocationNamed = *bAreAllRowsChanged || ChangedRows->Contains(ModuleRow);
				if (!(Storage->IsRowAvailable(RockItem) && bIsItemNamed && bIsLocationNamed))
				{
					return;
				}
				ContentSource->OnItemsChanged().Remove(ChangedHandle);
				Done.Execute();
				// The removal destroys this lambda and its captures, so it comes last
				FTypedElementOnDataStorageUpdate& UpdateCompleted = Storage->OnUpdateCompleted();
				const FDelegateHandle Handle = UpdateCompletedHandle;
				UpdateCompletedHandle.Reset();
				UpdateCompleted.Remove(Handle);
			});
		});

		It("Finds the asset row of an extra asset before its item follows a rename", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			const RowHandle AssetRow = AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Rock"));
			const RowHandle RockItem = FindExtraItemByName(FindViewExtraItems(ModuleRow), TEXT("SM_Rock"));
			if (!TestTrue(TEXT("The asset item"), Storage->IsRowAvailable(RockItem)))
			{
				return;
			}

			// A rename maps the asset row to its new path at once, and the item reads its new asset data only at the next update
			const FSoftObjectPath OldPath = Storage->GetColumn<FAssetDataColumn_Experimental>(AssetRow)->AssetData.GetSoftObjectPath();
			const FSoftObjectPath NewPath(GetExtraPackagePath(TEXT("")) / TEXT("SM_Stone.SM_Stone"));
			Storage->RemapRow(UE::Editor::AssetData::MappingDomain, FMapKeyView(OldPath), FMapKey(NewPath));
			StagedAssetPaths.Add(NewPath);
			TestEqual(TEXT("The asset row of the item"), VerseContentBrowser::FindItemAssetRow(*Storage, RockItem), AssetRow);
		});

		It("Drags the asset of an extra item", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			const RowHandle AssetRow = AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Rock"));
			const RowHandle RockItem = FindExtraItemByName(FindViewExtraItems(ModuleRow), TEXT("SM_Rock"));

			FAssetData DragAssetData;
			TestTrue(TEXT("The content source answers the drag"), ContentSource->GetDragAssetData(RockItem, DragAssetData));
			TestTrue(TEXT("The asset of the item"), DragAssetData == Storage->GetColumn<FAssetDataColumn_Experimental>(AssetRow)->AssetData);
		});

		It("Gives an extra asset Open, Rename, Delete and the path entries", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Rock"));
			const RowHandle RockItem = FindExtraItemByName(FindViewExtraItems(ModuleRow), TEXT("SM_Rock"));
			if (!TestTrue(TEXT("The asset item"), Storage->IsRowAvailable(RockItem)))
			{
				return;
			}

			FMenuBuilder MenuBuilder(/*bInShouldCloseWindowAfterMenuSelection=*/ true, /*InCommandList=*/ nullptr);
			TestTrue(TEXT("A menu for the asset"), ContentSource->FillItemContextMenu(MenuBuilder, { RockItem }));
			TestEqual(TEXT("The entries of the menu"), ReadMenuEntryNames(MenuBuilder), TArray<FName>{ TEXT("Open"), TEXT("Rename"), TEXT("Delete"), TEXT("FindInExplorer"), TEXT("CopyVersePath"), TEXT("CopyFilePath") });
		});

		It("Gives the reason of an edit which cannot run", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Rock"));
			const RowHandle RockItem = FindExtraItemByName(FindViewExtraItems(ModuleRow), TEXT("SM_Rock"));
			if (!TestTrue(TEXT("The asset item"), Storage->IsRowAvailable(RockItem)))
			{
				return;
			}

			// The edits wait for the discovery of the assets, which gives its own reason
			if (IAssetRegistry::GetChecked().IsGathering())
			{
				AddInfo(TEXT("The asset registry discovers assets, so the edits give the reason of the discovery."));
				return;
			}
			// No Verse package of the project holds the domain of the test
			FText Reason;
			TestFalse(TEXT("The content source refuses the delete"), ContentSource->CanDeleteItem(RockItem, &Reason));
			const FText NoOwnerReason = FText::Format(NSLOCTEXT("VerseItemActions", "NoOwner", "Cannot {0} ``{1}``: no Verse package or plugin of the project holds it."),
				NSLOCTEXT("VerseItemActions", "DeleteVerb", "delete"), FText::FromString(TEXT("SM_Rock")));
			TestEqualSensitive(TEXT("With the reason of an item which no package or plugin holds"), Reason.ToString(), NoOwnerReason.ToString());
			FText RenameReason;
			TestFalse(TEXT("The content source refuses the rename"), ContentSource->CanRenameItem(RockItem, /*NewName=*/ nullptr, &RenameReason));
			const FText NoOwnerRenameReason = FText::Format(NSLOCTEXT("VerseItemActions", "NoOwner", "Cannot {0} ``{1}``: no Verse package or plugin of the project holds it."),
				NSLOCTEXT("VerseItemActions", "RenameVerb", "rename"), FText::FromString(TEXT("SM_Rock")));
			TestEqualSensitive(TEXT("With the same reason for a rename"), RenameReason.ToString(), NoOwnerRenameReason.ToString());
		});

		It("Gives a virtual module Rename, Delete and the path entries, and no Open", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("Sub")), TEXT("SM_Rock"));
			const RowHandle VirtualSubModule = FindExtraItemByName(FindViewExtraItems(ModuleRow), TEXT("Sub"));
			if (!TestTrue(TEXT("The virtual module"), Storage->IsRowAvailable(VirtualSubModule)))
			{
				return;
			}

			FMenuBuilder MenuBuilder(/*bInShouldCloseWindowAfterMenuSelection=*/ true, /*InCommandList=*/ nullptr);
			TestTrue(TEXT("A menu for the virtual module"), ContentSource->FillItemContextMenu(MenuBuilder, { VirtualSubModule }));
			TestEqual(TEXT("The entries of the menu"), ReadMenuEntryNames(MenuBuilder), TArray<FName>{ TEXT("Explore"), TEXT("Rename"), TEXT("Delete"), TEXT("CopyVersePath"), TEXT("CopyFilePath") });
		});

		It("Copies the Verse paths of the extra items", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("Sub")), TEXT("SM_Rock"));
			const RowHandle VirtualSubModule = FindExtraItemByName(FindViewExtraItems(ModuleRow), TEXT("Sub"));
			const RowHandle RockItem = FindExtraItemByName(FindViewExtraItems(VirtualSubModule), TEXT("SM_Rock"));

			// The text which Copy Verse Path copies, read without the clipboard, which a test machine may not open
			TestEqualSensitive(TEXT("The Verse paths, one per line"), VerseContentBrowser::GetVersePathsText(*Storage, { VirtualSubModule, RockItem }),
				ExtraMountVersePath + TEXT("/Sub") LINE_TERMINATOR + ExtraMountVersePath + TEXT("/Sub/SM_Rock"));
		});

		It("Gives the extra items the Verse tooltip", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("Sub")), TEXT("SM_Rock"));
			const RowHandle VirtualSubModule = FindExtraItemByName(FindViewExtraItems(ModuleRow), TEXT("Sub"));
			const RowHandle RockItem = FindExtraItemByName(FindViewExtraItems(VirtualSubModule), TEXT("SM_Rock"));

			// SRowToolTip picks the tooltip of a row by the widget factories of its purpose
			const UScriptStruct* TooltipType = FVerseTooltipWidgetConstructor::StaticStruct();
			TestTrue(TEXT("The tooltip of the asset"), MatchesWidgetConstructor(SRowToolTip::RowToolTipPurposeID, RockItem, TooltipType));
			TestTrue(TEXT("The tooltip of the virtual module"), MatchesWidgetConstructor(SRowToolTip::RowToolTipPurposeID, VirtualSubModule, TooltipType));
			FVerseTooltipWidgetConstructor TooltipConstructor;
			TestTrue(TEXT("A tooltip widget for the asset"), TooltipConstructor.CreateWidget(Storage, nullptr, RockItem, InvalidRowHandle, FMetaDataView()).IsValid());
			TestTrue(TEXT("A tooltip widget for the virtual module"),
				TooltipConstructor.CreateWidget(Storage, nullptr, VirtualSubModule, InvalidRowHandle, FMetaDataView()).IsValid());
		});

		It("Gives the extra items the Verse details", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("Sub")), TEXT("SM_Rock"));
			const RowHandle VirtualSubModule = FindExtraItemByName(FindViewExtraItems(ModuleRow), TEXT("Sub"));
			const RowHandle RockItem = FindExtraItemByName(FindViewExtraItems(VirtualSubModule), TEXT("SM_Rock"));

			// The details panel picks the details of a row by the widget factories of its purpose
			const IUiProvider::FPurposeID DetailsPurpose = UE::Editor::ContentBrowser::GetItemDetailsPurpose();
			const UScriptStruct* DetailsType = FVerseItemDetailsWidgetConstructor::StaticStruct();
			TestTrue(TEXT("The details of the asset"), MatchesWidgetConstructor(DetailsPurpose, RockItem, DetailsType));
			TestTrue(TEXT("The details of the virtual module"), MatchesWidgetConstructor(DetailsPurpose, VirtualSubModule, DetailsType));
		});

		It("Selects the extra items in the query of the content source", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("Sub")), TEXT("SM_Rock"));
			const RowHandle VirtualSubModule = FindExtraItemByName(FindExtraItems(ModuleRow), TEXT("Sub"));
			const RowHandle RockItem = FindExtraItemByName(FindExtraItems(VirtualSubModule), TEXT("SM_Rock"));
			if (!TestTrue(TEXT("The extra items"), Storage->IsRowAvailable(VirtualSubModule) && Storage->IsRowAvailable(RockItem)))
			{
				return;
			}
			// The search, the badges and the collections of the view list the rows of the query
			Queries::FConditions QueryConditions = InitParams.QueryDescription.Conditions.GetValue();
			QueryConditions.Compile(Queries::FEditorStorageQueryConditionCompileContext(Storage));
			TestTrue(TEXT("The query selects the virtual module"), Storage->MatchesColumns(VirtualSubModule, QueryConditions));
			TestTrue(TEXT("The query selects the asset"), Storage->MatchesColumns(RockItem, QueryConditions));
		});

		It("Matches the virtual modules with the module badge", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("Sub")), TEXT("SM_Rock"));
			const RowHandle VirtualSubModule = FindExtraItemByName(FindExtraItems(ModuleRow), TEXT("Sub"));
			const RowHandle RockItem = FindExtraItemByName(FindExtraItems(VirtualSubModule), TEXT("SM_Rock"));
			if (!TestTrue(TEXT("The extra items"), Storage->IsRowAvailable(VirtualSubModule) && Storage->IsRowAvailable(RockItem)))
			{
				return;
			}
			TestTrue(TEXT("The virtual module is a module"), MatchesFilter(ContentSource->MakeSearchFilter(TEXT("kind"), TEXT("module")), VirtualSubModule));
			TestTrue(TEXT("The asset is no module"), RejectsRow(ContentSource->MakeSearchFilter(TEXT("kind"), TEXT("module")), RockItem));
		});

		It("Matches an extra asset with the type badge of the type which its tile shows", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Rock"));
			const RowHandle RockItem = FindExtraItemByName(FindExtraItems(ModuleRow), TEXT("SM_Rock"));
			const FVerseExtraAssetColumn* AssetColumn = Storage->GetColumn<FVerseExtraAssetColumn>(RockItem);
			if (!TestNotNull(TEXT("The asset item"), AssetColumn))
			{
				return;
			}
			const FString TypeText = AssetColumn->TypeText.ToString();
			TestTrue(TEXT("The type of the tile matches"), MatchesFilter(ContentSource->MakeSearchFilter(TEXT("type"), TypeText.ToUpper()), RockItem));
			TestTrue(TEXT("Another type does not match"), RejectsRow(ContentSource->MakeSearchFilter(TEXT("type"), TEXT("material")), RockItem));
		});

		It("Matches an extra asset with the type badge of the path of its class", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Rock"));
			const RowHandle RockItem = FindExtraItemByName(FindExtraItems(ModuleRow), TEXT("SM_Rock"));
			if (!TestTrue(TEXT("The asset item"), Storage->IsRowAvailable(RockItem)))
			{
				return;
			}
			// An old search Class=/Script/Engine.StaticMesh converts to this badge when no Verse type has assets of the class
			TestTrue(TEXT("The path of the class matches"), MatchesFilter(ContentSource->MakeSearchFilter(TEXT("type"), TEXT("/Script/Engine.StaticMesh")), RockItem));
			TestTrue(TEXT("The path of another class does not match"), RejectsRow(ContentSource->MakeSearchFilter(TEXT("type"), TEXT("/Script/Engine.Texture2D")), RockItem));
		});

		It("Matches an extra asset with the type badge which an old search of its class converts to", [this]()
		{
			const RowHandle TypeModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), FindOrAddLocationRow(Domain));
			AddRow(EVersePathKind::Class, TEXT("/Mod/verse_cb_test_texture"), TypeModuleRow);
			// A class which no other asset has, so the Verse type of its assets is the staged one
			const FTopLevelAssetPath TestClassPath(TEXT("/Script/VerseContentBrowserTests"), TEXT("VerseCBTestOneTypeAsset"));
			StageFieldValue(AddRow(EVersePathKind::Field, TEXT("/Mod/Texture"), TypeModuleRow), AddTypeInfoRow(TEXT("/Mod/verse_cb_test_texture")),
				FAssetData(FName(TEXT("/Engine/VerseCBTests/Texture")), FName(TEXT("/Engine/VerseCBTests")), FName(TEXT("Texture")), TestClassPath));
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("T_Rock"), *TestClassPath.ToString());
			const RowHandle RockItem = FindExtraItemByName(FindExtraItems(ModuleRow), TEXT("T_Rock"));
			if (!TestTrue(TEXT("The asset item"), Storage->IsRowAvailable(RockItem))
				|| !TestEqualSensitive(TEXT("An old search of the class converts to the Verse type"), ContentSource->ConvertContentBrowserSearch(TEXT("Class=VerseCBTestOneTypeAsset")),
					FString(TEXT("type:verse_cb_test_texture"))))
			{
				return;
			}
			TestTrue(TEXT("The Verse type of the class matches"), MatchesFilter(ContentSource->MakeSearchFilter(TEXT("type"), TEXT("verse_cb_test_texture")), RockItem));
		});

		It("Matches an extra asset with the path badge of its Verse path", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("Sub")), TEXT("SM_Rock"));
			const RowHandle VirtualSubModule = FindExtraItemByName(FindExtraItems(ModuleRow), TEXT("Sub"));
			const RowHandle RockItem = FindExtraItemByName(FindExtraItems(VirtualSubModule), TEXT("SM_Rock"));
			if (!TestTrue(TEXT("The asset item"), Storage->IsRowAvailable(RockItem)))
			{
				return;
			}
			TestTrue(TEXT("The path of its virtual module matches"), MatchesFilter(ContentSource->MakeSearchFilter(TEXT("path"), ExtraMountVersePath + TEXT("/Sub")), RockItem));
			TestTrue(TEXT("Another path does not match"), RejectsRow(ContentSource->MakeSearchFilter(TEXT("path"), ExtraMountVersePath + TEXT("/Other")), RockItem));
		});

		LatentIt("Adds the item of an asset whose last link goes once the Verse rows stop changing", [this](const FDoneDelegate& Done)
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			const RowHandle AssetRow = AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Rock"));
			const RowHandle LinkRow = AddDataRow();
			Storage->ChangeColumns(LinkRow).AddZeroed<FVerseAssetTag>().Commit();
			Storage->CreateRelation(Storage->FindRelationType(UE::Editor::AssetData::VerseTypeAssetRelationName), LinkRow, AssetRow);
			TestEqual(TEXT("No item while a Verse definition links to the asset"), FindExtraItems(ModuleRow).Num(), 0);

			// A Verse build removes the value row of a field which became a class. The editor updates the data storage on each frame, and
			// another system of the editor can change the Verse rows for any number of frames, so the test waits until the timeout of the
			// latent test
			Storage->RemoveRow(LinkRow);
			UpdateCompletedHandle = Storage->OnUpdateCompleted().AddLambda([this, ModuleRow, Done]()
			{
				if (Storage->IsRowAvailable(FindExtraItemByName(FindExtraItems(ModuleRow), TEXT("SM_Rock"))))
				{
					Done.Execute();
					// The removal destroys this lambda and its captures, so it comes last
					FTypedElementOnDataStorageUpdate& UpdateCompleted = Storage->OnUpdateCompleted();
					const FDelegateHandle Handle = UpdateCompletedHandle;
					UpdateCompletedHandle.Reset();
					UpdateCompleted.Remove(Handle);
				}
			});
		});

		LatentIt("Makes the items of the listed assets in a time slice of the data storage, and names them in OnItemsChanged", [this](const FDoneDelegate& Done)
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Rock"));
			const TSharedRef<TArray<RowHandle>> ChangedRows = MakeShared<TArray<RowHandle>>();
			const FDelegateHandle ChangedHandle = ExtraItems->OnItemsChanged().AddLambda([ChangedRows](TConstArrayView<RowHandle> Rows)
			{
				ChangedRows->Append(Rows);
			});
			ExtraItems->Build();
			TestEqual(TEXT("No item before a time slice"), ExtraItems->FindItems(ModuleRow).Num(), 0);

			// The editor updates the data storage on each frame, and the data storage runs its time slices in its update. The scheduler
			// gives a time slice no frame limit, so the test waits until the timeout of the latent test
			UpdateCompletedHandle = Storage->OnUpdateCompleted().AddLambda([this, ModuleRow, Done, ChangedRows, ChangedHandle]()
			{
				const RowHandle RockItem = FindExtraItemByName(ExtraItems->FindItems(ModuleRow), TEXT("SM_Rock"));
				if (Storage->IsRowAvailable(RockItem))
				{
					TestTrue(TEXT("The change names the item"), ChangedRows->Contains(RockItem));
					TestTrue(TEXT("The change names the location of the item"), ChangedRows->Contains(ModuleRow));
					ExtraItems->OnItemsChanged().Remove(ChangedHandle);
					Done.Execute();
					// The removal destroys this lambda and its captures, so it comes last
					FTypedElementOnDataStorageUpdate& UpdateCompleted = Storage->OnUpdateCompleted();
					const FDelegateHandle Handle = UpdateCompletedHandle;
					UpdateCompletedHandle.Reset();
					UpdateCompleted.Remove(Handle);
				}
			});
		});

		It("Tells that it makes items until the listed assets have their items", [this]()
		{
			// The import of the old folder favorites keeps the folders of a plugin while the items are made, as their virtual modules can still come
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("Sub")), TEXT("SM_Rock"));
			ExtraItems->Build();
			TestTrue(TEXT("Making items before the items of the listed asset exist"), ExtraItems->IsMakingItems());

			ExtraItems->FinishBuildForTesting();
			TestTrue(TEXT("The virtual module of the listed asset"), Storage->IsRowAvailable(FindExtraItemByName(ExtraItems->FindItems(ModuleRow), TEXT("Sub"))));
			TestFalse(TEXT("No item to make after the items of the listed asset exist"), ExtraItems->IsMakingItems());
		});

		It("Finds an asset for an item only in a folder with an asset which gets an item", [this]()
		{
			// The import of the old folder favorites keeps only the folders which can still get a virtual module
			FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("Plain/Sub")), TEXT("SM_Shown"));
			AddAssetRow(GetExtraPackagePath(TEXT("Moved")), TEXT("SM_Moved"), TEXT("/Script/CoreUObject.ObjectRedirector"));
			const RowHandle LinkedAssetRow = AddAssetRow(GetExtraPackagePath(TEXT("Linked")), TEXT("SM_Linked"));
			Storage->CreateRelation(Storage->FindRelationType(UE::Editor::AssetData::VerseTypeAssetRelationName), AddDataRow(), LinkedAssetRow);
			const RowHandle PendingAssetRow = AddAssetRow(GetExtraPackagePath(TEXT("Pending")), TEXT("SM_Pending"));
			Storage->ChangeColumns(AddDataRow())
				.AddData(FUnresolvedVerseAssetRelationColumn{ .AssetPath = Storage->GetColumn<FAssetDataColumn_Experimental>(PendingAssetRow)->AssetData.GetSoftObjectPath() })
				.Commit();
			// A hyphen is no part of a Verse identifier, so the asset has no Verse path
			AddAssetRow(GetExtraPackagePath(TEXT("NoVersePath")), TEXT("SM-Rock"));
			ExtraItems->Build();

			TestTrue(TEXT("The folder of a plain asset"), ExtraItems->HasAssetForItem(GetExtraPackagePath(TEXT("Plain/Sub"))));
			TestTrue(TEXT("A folder above a plain asset"), ExtraItems->HasAssetForItem(GetExtraPackagePath(TEXT("Plain"))));
			TestFalse(TEXT("No asset for an item in the folder of a redirector"), ExtraItems->HasAssetForItem(GetExtraPackagePath(TEXT("Moved"))));
			TestFalse(TEXT("No asset for an item in the folder of an asset with a Verse definition"), ExtraItems->HasAssetForItem(GetExtraPackagePath(TEXT("Linked"))));
			TestFalse(TEXT("No asset for an item in the folder of an asset of a link which waits for its asset"),
				ExtraItems->HasAssetForItem(GetExtraPackagePath(TEXT("Pending"))));
			TestFalse(TEXT("No asset for an item in the folder of an asset with no Verse path"), ExtraItems->HasAssetForItem(GetExtraPackagePath(TEXT("NoVersePath"))));
		});

		It("Finds an asset for an item at a Verse path in each plugin of that Verse path", [this]()
		{
			const FString OtherMountName = FString::Printf(TEXT("VcbMount%s"), *FGuid::NewGuid().ToString(EGuidFormats::Digits));
			const FString DeepMountName = FString::Printf(TEXT("VcbMount%s"), *FGuid::NewGuid().ToString(EGuidFormats::Digits));
			VerseContentBrowser::FVerseExtraItems::SetVerseMountsForTesting({ { ExtraMountName, ExtraMountVersePath }, { OtherMountName, ExtraMountVersePath },
				{ DeepMountName, ExtraMountVersePath + TEXT("/Deep/Er") } }, [this]() { return StagedAssetPaths; });
			FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(TEXT("/") + OtherMountName + TEXT("/Plain"), TEXT("SM_Rock"));
			AddAssetRow(TEXT("/") + DeepMountName, TEXT("SM_Tree"));
			// The folder of another case is the folder of another Verse path
			AddAssetRow(TEXT("/") + OtherMountName + TEXT("/lower"), TEXT("SM_Leaf"));
			ExtraItems->Build();

			TestFalse(TEXT("No asset in the folder of the first plugin"), ExtraItems->HasAssetForItem(GetExtraPackagePath(TEXT("Plain"))));
			TestTrue(TEXT("The asset of the other plugin at the same Verse path"), ExtraItems->HasAssetForItemAtVersePath(ExtraMountVersePath + TEXT("/Plain")));
			TestTrue(TEXT("The asset of a plugin below the Verse path"), ExtraItems->HasAssetForItemAtVersePath(ExtraMountVersePath + TEXT("/Deep")));
			TestFalse(TEXT("No asset at a Verse path which no asset is below"), ExtraItems->HasAssetForItemAtVersePath(ExtraMountVersePath + TEXT("/Empty")));
			TestFalse(TEXT("No asset of a folder of another case"), ExtraItems->HasAssetForItemAtVersePath(ExtraMountVersePath + TEXT("/Lower")));
			TestTrue(TEXT("The asset of the folder of the same case"), ExtraItems->HasAssetForItemAtVersePath(ExtraMountVersePath + TEXT("/lower")));
		});

		It("Gives a key to the folder of a plugin while another plugin at its Verse path makes its virtual module", [this]()
		{
			// The Verse path of a folder comes from its plugin, so the folder is in a mounted plugin, and the asset in a test mount point at
			// the Verse path of that plugin
			const TSharedPtr<IPlugin> Plugin = FindMountedVersePlugin();
			if (!Plugin)
			{
				AddInfo(TEXT("Skipped: this project mounts no plugin with content and a Verse path"));
				return;
			}
			const FString Name = FString::Printf(TEXT("Vcb%s"), *FGuid::NewGuid().ToString(EGuidFormats::Digits));
			const FString OtherMountName = FString::Printf(TEXT("VcbMount%s"), *FGuid::NewGuid().ToString(EGuidFormats::Digits));
			VerseContentBrowser::FVerseExtraItems::SetVerseMountsForTesting({ { OtherMountName, Plugin->GetVersePath() } }, [this]() { return StagedAssetPaths; });
			TestSharedExtraItems->Reset();
			AddAssetRow(TEXT("/") + OtherMountName + TEXT("/") + Name, TEXT("SM_Rock"));
			// The folder of the plugin holds no asset, and the extra items of the test mount point are not made yet. GetFolderPathKey starts
			// their build, which lists the staged asset, so IsMakingItems is true
			TestFalse(TEXT("A key for the folder"), ContentSource->GetFolderPathKey(TEXT("/") + Plugin->GetName() + TEXT("/") + Name).IsEmpty());
		});

		It("Reads back the items of a Verse path of a collection, with no module or virtual module", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("Sub")), TEXT("SM_Rock"));
			// An asset with the Verse path of the virtual module Sub
			AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("Sub"));
			const TArray<RowHandle> ModuleItems = FindViewExtraItems(ModuleRow);
			const RowHandle* SubModule = ModuleItems.FindByPredicate([this](RowHandle Row) { return Storage->HasColumns<FVerseVirtualModuleTag>(Row); });
			const RowHandle* SubAsset = ModuleItems.FindByPredicate([this](RowHandle Row) { return !Storage->HasColumns<FVerseVirtualModuleTag>(Row); });
			if (!TestNotNull(TEXT("The virtual module of the Verse path"), SubModule) || !TestNotNull(TEXT("The asset of the Verse path"), SubAsset))
			{
				return;
			}
			FVerseContentSourceTestCollections Collections;
			const FCollectionRef Collection = Collections.CreateCollection(TEXT("Picked"));
			if (!TestTrue(TEXT("The collection is created"), Collection.IsValid()))
			{
				return;
			}

			TestTrue(TEXT("The rows are added"), ContentSource->AddRowsToCollection(Collection, { ModuleRow, *SubModule, *SubAsset }));
			TestEqual(TEXT("Only the asset in the collection"), ContentSource->GetRowsInCollection(Collection), TArray<RowHandle>({ *SubAsset }));
		});

		It("Reads back an extra asset added to a collection", [this]()
		{
			const RowHandle ModuleRow = FindOrAddLocationRow(ExtraMountVersePath);
			AddAssetRow(GetExtraPackagePath(TEXT("")), TEXT("SM_Rock"));
			const RowHandle RockItem = FindExtraItemByName(FindViewExtraItems(ModuleRow), TEXT("SM_Rock"));
			FVerseContentSourceTestCollections Collections;
			const FCollectionRef Collection = Collections.CreateCollection(TEXT("Picked"));
			if (!TestTrue(TEXT("The collection is created"), Collection.IsValid()))
			{
				return;
			}

			TestTrue(TEXT("The asset is added"), ContentSource->AddRowsToCollection(Collection, { RockItem }));
			TestEqual(TEXT("The item of the asset in the collection"), ContentSource->GetRowsInCollection(Collection), TArray<RowHandle>({ RockItem }));
		});
	});

	Describe("Collections", [this]()
	{
		// A collection which holds the row of a Verse class and the row of an asset
		struct FPickedRows
		{
			FVerseContentSourceTestCollections Collections;
			FCollectionRef Collection = FCollectionRef(nullptr, NAME_None, ECollectionShareType::CST_Local);
			RowHandle ClassRow = InvalidRowHandle;
			RowHandle TextureRow = InvalidRowHandle;
		};
		auto AddPickedRows = [this](FPickedRows& Out)
		{
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);
			Out.ClassRow = AddRow(EVersePathKind::Class, TEXT("/Mod/my_class"), ModuleRow);
			Out.TextureRow = AddRow(EVersePathKind::Field, TEXT("/Mod/Texture"), ModuleRow);
			StageFieldValue(Out.TextureRow, AddTypeInfoRow(TEXT("/Mod/verse_cb_test_texture")), MakeEngineTextureAssetData());
			Out.Collection = Out.Collections.CreateCollection(TEXT("Picked"));
			return TestTrue(TEXT("The collection is created"), Out.Collection.IsValid())
				&& TestTrue(TEXT("The rows are added"), ContentSource->AddRowsToCollection(Out.Collection, { Out.ClassRow, Out.TextureRow }));
		};

		It("Writes the Verse path of each added row", [this, AddPickedRows]()
		{
			FPickedRows Picked;
			if (!AddPickedRows(Picked))
			{
				return;
			}
			TArray<UE::Core::FVersePath> VersePaths;
			TestTrue(TEXT("The Verse paths are read"), Picked.Collection.Container->GetVersePathsInCollection(Picked.Collection.Name, Picked.Collection.Type, VersePaths));
			TArray<FString> VersePathTexts;
			for (const UE::Core::FVersePath& VersePath : VersePaths)
			{
				VersePathTexts.Add(VersePath.ToString());
			}
			VersePathTexts.Sort();
			if (TestEqual(TEXT("A Verse path for each row"), VersePathTexts.Num(), 2))
			{
				TestEqualSensitive(TEXT("The Verse path of the class"), VersePathTexts[0], Domain + TEXT("/Mod/my_class"));
				TestEqualSensitive(TEXT("The Verse path of the asset"), VersePathTexts[1], Domain + TEXT("/Mod/Texture"));
			}
		});

		It("Reads back the rows added to a collection", [this, AddPickedRows]()
		{
			FPickedRows Picked;
			if (!AddPickedRows(Picked))
			{
				return;
			}
			const TArray<RowHandle> Rows = ContentSource->GetRowsInCollection(Picked.Collection);
			TestTrue(TEXT("The class row is read back"), Rows.Contains(Picked.ClassRow));
			TestTrue(TEXT("The asset row is read back"), Rows.Contains(Picked.TextureRow));
		});

		It("Gives the search of an old dynamic collection as a Verse search", [this]()
		{
			const FVerseContentSourceTestCollections Collections;
			const FCollectionRef Collection = Collections.CreateCollection(TEXT("Actors"), ECollectionStorageMode::Dynamic);
			if (!TestTrue(TEXT("The collection is created"), Collection.IsValid())
				|| !TestTrue(TEXT("The search is saved"), Collection.Container->SetDynamicQueryText(Collection.Name, Collection.Type, TEXT("(Class=Actor ) AND (Path:'/All'...)"))))
			{
				return;
			}
			const TOptional<FString> SearchText = ContentSource->GetSearchTextOfCollection(Collection);
			if (TestTrue(TEXT("A search for the dynamic collection"), SearchText.IsSet()))
			{
				TestEqualSensitive(TEXT("The Verse search"), SearchText.GetValue(), FString(TEXT("(type:Actor ) AND (path:/)")));
			}
		});

		It("Gives an error for rows which a collection cannot hold", [this]()
		{
			const FVerseContentSourceTestCollections Collections;
			const FCollectionRef Collection = Collections.CreateCollection(TEXT("Fields"));
			if (!TestTrue(TEXT("The collection is created"), Collection.IsValid()))
			{
				return;
			}

			FText Error;
			TestFalse(TEXT("No row is added"), ContentSource->AddRowsToCollection(Collection, { AddDataRow() }, nullptr, &Error));
			TestFalse(TEXT("The change gives an error"), Error.IsEmpty());
		});
	});

	Describe("ContextMenu", [this]()
	{
		It("AddsNoEntryForTheRootOrAnEmptySelection", [this]()
		{
			const RowHandle RootRow = GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{});
			if (!TestTrue(TEXT("The root row is registered"), Storage->IsRowAssigned(RootRow)))
			{
				return;
			}
			FMenuBuilder MenuBuilder(/*bInShouldCloseWindowAfterMenuSelection=*/ true, /*InCommandList=*/ nullptr);
			TestFalse(TEXT("No menu for the root"), ContentSource->FillItemContextMenu(MenuBuilder, { RootRow }));
			TestFalse(TEXT("No menu for an empty selection"), ContentSource->FillItemContextMenu(MenuBuilder, {}));
			TestEqual(TEXT("No entry"), ReadMenuEntryNames(MenuBuilder).Num(), 0);
		});

		It("CopiesTheVersePathsOfTheSelection", [this]()
		{
			const RowHandle RootRow = GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{});
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), RootRow);
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);
			const RowHandle ClassRow = AddRow(EVersePathKind::Class, TEXT("/Mod/my_class"), ModuleRow);

			// The root in the selection adds no path
			FMenuBuilder MenuBuilder(/*bInShouldCloseWindowAfterMenuSelection=*/ true, /*InCommandList=*/ nullptr);
			if (!TestTrue(TEXT("A menu for the selection"), ContentSource->FillItemContextMenu(MenuBuilder, { RootRow, ModuleRow, ClassRow })))
			{
				return;
			}
			const TArray<FName> EntryNames = ReadMenuEntryNames(MenuBuilder);
			TestFalse(TEXT("No Open for rows with no asset"), EntryNames.Contains(TEXT("Open")));
			TestTrue(TEXT("Copy Verse Path"), EntryNames.Contains(TEXT("CopyVersePath")));
			// The text which Copy Verse Path copies, read without the clipboard, which a test machine may not open
			TestEqualSensitive(TEXT("The Verse paths, one per line"), VerseContentBrowser::GetVersePathsText(*Storage, { RootRow, ModuleRow, ClassRow }),
				Domain + TEXT("/Mod") LINE_TERMINATOR + Domain + TEXT("/Mod/my_class"));
		});

		It("OpensOnlyWhenARowOfTheSelectionHasAnAsset", [this]()
		{
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);
			AddRow(EVersePathKind::Class, TEXT("/Mod/verse_cb_test_texture"), ModuleRow);
			const RowHandle FieldRow = AddRow(EVersePathKind::Field, TEXT("/Mod/MyTexture"), ModuleRow);
			StageFieldValue(FieldRow, AddTypeInfoRow(TEXT("/Mod/verse_cb_test_texture")), MakeEngineTextureAssetData());

			FMenuBuilder MenuBuilder(/*bInShouldCloseWindowAfterMenuSelection=*/ true, /*InCommandList=*/ nullptr);
			TestTrue(TEXT("A menu for a module and a field with an asset"), ContentSource->FillItemContextMenu(MenuBuilder, { ModuleRow, FieldRow }));
			TestEqual(TEXT("Open, Rename, Delete and the path entries"), ReadMenuEntryNames(MenuBuilder), TArray<FName>{ TEXT("Open"), TEXT("Rename"), TEXT("Delete"), TEXT("FindInExplorer"), TEXT("CopyVersePath"), TEXT("CopyFilePath") });
		});

		It("Finds the package file of the asset of an item", [this]()
		{
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);
			const RowHandle ClassRow = AddRow(EVersePathKind::Class, TEXT("/Mod/verse_cb_test_texture"), ModuleRow);
			const RowHandle FieldRow = AddRow(EVersePathKind::Field, TEXT("/Mod/MyTexture"), ModuleRow);
			StageFieldValue(FieldRow, AddTypeInfoRow(TEXT("/Mod/verse_cb_test_texture")), MakeEngineTextureAssetData());
			FAssetData CookedTexture = MakeEngineTextureAssetData();
			CookedTexture.PackageFlags = PKG_Cooked;
			const RowHandle CookedFieldRow = AddRow(EVersePathKind::Field, TEXT("/Mod/MyCookedTexture"), ModuleRow);
			StageFieldValue(CookedFieldRow, AddTypeInfoRow(TEXT("/Mod/verse_cb_test_texture")), CookedTexture);

			using namespace VerseContentBrowser;
			const FString TextureFile = FPaths::ConvertRelativePathToFull(FPaths::EngineContentDir() / TEXT("EngineResources/DefaultTexture.uasset"));
			if (!TestTrue(TEXT("The file of the engine texture"), FPaths::FileExists(TextureFile)))
			{
				return;
			}
			TestEqualSensitive(TEXT("The package file of the asset of a field"), FindPathOnDisk(*Storage, MakeItemDiskSource(*Storage, FieldRow), {}, {}), TextureFile);
			TestTrue(TEXT("No file for a class with no asset"), FindPathOnDisk(*Storage, MakeItemDiskSource(*Storage, ClassRow), {}, {}).IsEmpty());
			TestTrue(TEXT("No file for a cooked asset"), FindPathOnDisk(*Storage, MakeItemDiskSource(*Storage, CookedFieldRow), {}, {}).IsEmpty());
		});

		It("Finds the folder of a virtual module only among the plugins", [this]()
		{
			using namespace VerseContentBrowser;
			const TArray<FVersePackagePath> Plugins = FindVersePluginPaths();
			if (Plugins.IsEmpty())
			{
				AddInfo(TEXT("Skipped: this project mounts no plugin with content and a Verse path"));
				return;
			}
			FString ContentFolder = Plugins[0].DirPath;
			FPaths::NormalizeDirectoryName(ContentFolder);
			const FVerseItemDiskSource Folder{ .FolderVersePath = Plugins[0].VersePath, .bIsVirtualModule = true };
			TestEqualSensitive(TEXT("The content folder of the plugin"), FindPathOnDisk(*Storage, Folder, {}, Plugins), ContentFolder);
			// A package of Verse C++ code can have the Verse path of its plugin and its source folder
			const TArray<FVersePackagePath> SourcePackages({ FVersePackagePath{ .VersePath = Plugins[0].VersePath, .DirPath = FPaths::EngineSourceDir() } });
			TestEqualSensitive(TEXT("Not the folder of a package"), FindPathOnDisk(*Storage, Folder, SourcePackages, Plugins), ContentFolder);
			TestTrue(TEXT("A module looks only among the packages"),
				FindPathOnDisk(*Storage, FVerseItemDiskSource{ .FolderVersePath = Plugins[0].VersePath }, {}, Plugins).IsEmpty());
		});

		It("Enables the file entries only for a selection with a file on disk", [this]()
		{
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);
			const RowHandle ClassRow = AddRow(EVersePathKind::Class, TEXT("/Mod/verse_cb_test_texture"), ModuleRow);
			const RowHandle FieldRow = AddRow(EVersePathKind::Field, TEXT("/Mod/MyTexture"), ModuleRow);
			StageFieldValue(FieldRow, AddTypeInfoRow(TEXT("/Mod/verse_cb_test_texture")), MakeEngineTextureAssetData());

			FMenuBuilder FileMenu(/*bInShouldCloseWindowAfterMenuSelection=*/ true, /*InCommandList=*/ nullptr);
			ContentSource->FillItemContextMenu(FileMenu, { ClassRow, FieldRow });
			TestTrue(TEXT("Show in Explorer for a selection with a file"), CanRunMenuEntry(FileMenu, TEXT("FindInExplorer")));
			TestTrue(TEXT("Copy File Path for a selection with a file"), CanRunMenuEntry(FileMenu, TEXT("CopyFilePath")));

			// The test module has no Verse package, so it has no folder
			FMenuBuilder NoFileMenu(/*bInShouldCloseWindowAfterMenuSelection=*/ true, /*InCommandList=*/ nullptr);
			ContentSource->FillItemContextMenu(NoFileMenu, { ModuleRow, ClassRow });
			TestFalse(TEXT("No Show in Explorer with no file"), CanRunMenuEntry(NoFileMenu, TEXT("FindInExplorer")));
			TestFalse(TEXT("No Copy File Path with no file"), CanRunMenuEntry(NoFileMenu, TEXT("CopyFilePath")));
			TestTrue(TEXT("Copy Verse Path with no file"), CanRunMenuEntry(NoFileMenu, TEXT("CopyVersePath")));
		});

		It("Finds the folder of a module from its deepest package or plugin", [this]()
		{
			using VerseContentBrowser::FindModuleFolder;
			using VerseContentBrowser::FVersePackagePath;
			const TArray<FVersePackagePath> FolderRoots({
				FVersePackagePath{ .VersePath = Domain, .DirPath = TEXT("C:/Project/Content") },
				FVersePackagePath{ .VersePath = Domain + TEXT("/Lib/"), .DirPath = TEXT("C:/Lib/Content") },
				FVersePackagePath{ .VersePath = Domain + TEXT("/NoFolder"), .DirPath = TEXT("") },
				FVersePackagePath{ .VersePath = Domain + TEXT("/Shared"), .DirPath = TEXT("C:/First/Content") },
				FVersePackagePath{ .VersePath = Domain + TEXT("/Shared"), .DirPath = TEXT("C:/Second/Content") },
				FVersePackagePath{ .VersePath = Domain + TEXT("x"), .DirPath = TEXT("C:/Other/Content") } });
			auto Exists = [](const FString&) { return true; };

			TestEqualSensitive(TEXT("The folder of the root"), FindModuleFolder(Domain, FolderRoots, Exists), FString(TEXT("C:/Project/Content")));
			TestEqualSensitive(TEXT("A module below, by its folders"), FindModuleFolder(Domain + TEXT("/A/B"), FolderRoots, Exists), FString(TEXT("C:/Project/Content/A/B")));
			TestEqualSensitive(TEXT("The deepest root, whose path ends with a slash"), FindModuleFolder(Domain + TEXT("/Lib/Util"), FolderRoots, Exists),
				FString(TEXT("C:/Lib/Content/Util")));
			TestEqualSensitive(TEXT("A domain in another case, as Verse paths ignore it"), FindModuleFolder(Domain.ToUpper() + TEXT("/Lib/Util"), FolderRoots, Exists),
				FString(TEXT("C:/Lib/Content/Util")));
			TestEqualSensitive(TEXT("A module in another case is another module"), FindModuleFolder(Domain + TEXT("/lib/Util"), FolderRoots, Exists),
				FString(TEXT("C:/Project/Content/lib/Util")));
			TestEqualSensitive(TEXT("A root with no folder is skipped"), FindModuleFolder(Domain + TEXT("/NoFolder/Mod"), FolderRoots, Exists),
				FString(TEXT("C:/Project/Content/NoFolder/Mod")));
			TestEqualSensitive(TEXT("The first root of a shared Verse path with the folder"),
				FindModuleFolder(Domain + TEXT("/Shared/Sub"), FolderRoots, [](const FString& Directory) { return Directory.StartsWith(TEXT("C:/Second")); }),
				FString(TEXT("C:/Second/Content/Sub")));
			TestTrue(TEXT("No root above a domain"), FindModuleFolder(TEXT("/"), FolderRoots, Exists).IsEmpty());
			TestTrue(TEXT("No root for a domain which only starts with the letters of another"), FindModuleFolder(Domain + TEXT("y/Mod"), FolderRoots, Exists).IsEmpty());
			TestTrue(TEXT("No folder on disk for a module defined in a Verse file"),
				FindModuleFolder(Domain + TEXT("/A/inner"), FolderRoots, [](const FString& Directory) { return !Directory.EndsWith(TEXT("inner")); }).IsEmpty());
		});

		It("LeavesTheTemplatesOfAFolderToTheAddMenu", [this]()
		{
			SetTestNewVerseFileSources(/*bFoldersExist=*/ true);
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);

			// The view adds the Add menu of one selected folder
			FMenuBuilder ModuleMenu(/*bInShouldCloseWindowAfterMenuSelection=*/ true, /*InCommandList=*/ nullptr);
			ContentSource->FillItemContextMenu(ModuleMenu, { ModuleRow });
			TestEqual(TEXT("Rename, Delete and the path entries only"), ReadMenuEntryNames(ModuleMenu), TArray<FName>{ TEXT("Explore"), TEXT("Rename"), TEXT("Delete"), TEXT("CopyVersePath"), TEXT("CopyFilePath") });
		});

		It("Runs the templates in a plugin which can hold Verse code and has no package", [this]()
		{
			SetTestNewVerseFileSources(/*bFoldersExist=*/ false);
			VerseContentBrowser::FNewVerseFileSources Sources = VerseContentBrowser::GatherNewVerseFileSources();
			Sources.Packages.Reset();
			Sources.Plugins = { VerseContentBrowser::FVersePackagePath{ .VersePath = Domain + TEXT("/Mod"), .bIsReadOnly = false, .DirPath = TEXT("C:/Plugin/Content") } };
			VerseContentBrowser::SetNewVerseFileSourcesForTesting(MoveTemp(Sources));
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);

			TestTrue(TEXT("The entry runs in the plugin"), CanRunMenuEntry(GenerateAddNewMenu({ ModuleRow }), TEXT("ClassTemplate")));
			TestFalse(TEXT("Not in the domain above the plugin"), CanRunMenuEntry(GenerateAddNewMenu({ DomainRow }), TEXT("ClassTemplate")));
		});

		It("Runs the templates of a module with no folder, as a module which a Verse file defines", [this]()
		{
			SetTestNewVerseFileSources(/*bFoldersExist=*/ false);
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);

			UToolMenu* Menu = GenerateAddNewMenu({ ModuleRow });
			TestTrue(TEXT("The entry shows"), ReadMenuEntryNames(Menu).Contains(TEXT("ClassTemplate")));
			TestTrue(TEXT("The entry runs"), CanRunMenuEntry(Menu, TEXT("ClassTemplate")));
		});

		It("BeginsANewItemNamedFromTheTemplate", [this]()
		{
			SetTestNewVerseFileSources(/*bFoldersExist=*/ true);
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);

			TestTrue(TEXT("The entry runs"), RunMenuEntry(GenerateAddNewMenu({ ModuleRow }), TEXT("ClassTemplate")));
			if (!TestEqual(TEXT("One new item"), NewItemRequests->Num(), 1))
			{
				return;
			}
			const UE::Editor::ContentBrowser::FNewItemRequest& Request = (*NewItemRequests)[0];
			TestEqualSensitive(TEXT("Named from the token, past the file of the module"), Request.DefaultName, FString(TEXT("new_class1")));
			TestTrue(TEXT("With an icon"), Request.Icon.IsSet());
			if (!TestTrue(TEXT("It checks names"), (bool)Request.VerifyName))
			{
				return;
			}
			FText Error;
			TestTrue(TEXT("A free name is valid"), Request.VerifyName(TEXT("my_class"), Error));
			TestFalse(TEXT("The name of a file of the module is not"), Request.VerifyName(TEXT("new_class"), Error));
			TestFalse(TEXT("With an error"), Error.IsEmpty());
			TestTrue(TEXT("And it creates"), (bool)Request.Create);
		});

		It("FillsTheAddMenuForTheCurrentFolder", [this]()
		{
			const RowHandle RootRow = GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{});
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), RootRow);
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);

			TestEqual(TEXT("VerseContentBrowser.AddNewMenu"), ContentSource->GetAddNewMenuName(), FName(TEXT("VerseContentBrowser.AddNewMenu")));
			TestTrue(TEXT("Registered"), UToolMenus::Get()->IsMenuRegistered(ContentSource->GetAddNewMenuName()));
			TestTrue(TEXT("No entry without a template"), ReadMenuEntryNames(GenerateAddNewMenu({ ModuleRow })).IsEmpty());

			SetTestNewVerseFileSources(/*bFoldersExist=*/ true);
			UToolMenu* ModuleMenu = GenerateAddNewMenu({ ModuleRow, DomainRow });
			TestEqual(TEXT("One entry per template"), ReadMenuEntryNames(ModuleMenu), TArray<FName>{ TEXT("ClassTemplate"), TEXT("StructTemplate") });
			TestTrue(TEXT("In the Create section"), ModuleMenu && ModuleMenu->FindSection(TEXT("ContentBrowserNewAsset")) != nullptr);
			TestTrue(TEXT("The current folder, first, has a folder"), CanRunMenuEntry(ModuleMenu, TEXT("ClassTemplate")));

			// Only the module has a package, so the entries run only when the menu targets the module, not its domain
			SetTestNewVerseFileSources(/*bFoldersExist=*/ true);
			VerseContentBrowser::FNewVerseFileSources ModuleOnly = VerseContentBrowser::GatherNewVerseFileSources();
			ModuleOnly.Packages = { VerseContentBrowser::FVersePackagePath{ .VersePath = Domain + TEXT("/Mod"), .bIsReadOnly = false, .DirPath = TEXT("C:/Project/Content/Mod") } };
			VerseContentBrowser::SetNewVerseFileSourcesForTesting(MoveTemp(ModuleOnly));
			TestTrue(TEXT("The menu targets the first current folder"), CanRunMenuEntry(GenerateAddNewMenu({ ModuleRow, DomainRow }), TEXT("ClassTemplate")));
			UToolMenu* DomainFirstMenu = GenerateAddNewMenu({ DomainRow, ModuleRow });
			TestTrue(TEXT("The entry shows for the domain"), ReadMenuEntryNames(DomainFirstMenu).Contains(TEXT("ClassTemplate")));
			TestFalse(TEXT("Not the other current folders"), CanRunMenuEntry(DomainFirstMenu, TEXT("ClassTemplate")));

			SetTestNewVerseFileSources(/*bFoldersExist=*/ true);
			UToolMenu* RootMenu = GenerateAddNewMenu({ RootRow });
			TestTrue(TEXT("With the template entries"), ReadMenuEntryNames(RootMenu).Contains(TEXT("ClassTemplate")));
			TestFalse(TEXT("Which can't run, as the root is no module"), CanRunMenuEntry(RootMenu, TEXT("ClassTemplate")));
		});
	});

	Describe("NewVerseFile", [this]()
	{
		It("ResolvesTheFolderOfAModuleFromItsDeepestEditablePackage", [this]()
		{
			using VerseContentBrowser::FVersePackagePath;
			using VerseContentBrowser::ResolveNewVerseFileTarget;
			const TArray<FVersePackagePath> Packages({
				FVersePackagePath{ .VersePath = Domain, .bIsReadOnly = false, .DirPath = TEXT("C:/Project/Content") },
				FVersePackagePath{ .VersePath = Domain + TEXT("/Lib/"), .bIsReadOnly = false, .DirPath = TEXT("C:/Lib/Content") },
				FVersePackagePath{ .VersePath = Domain + TEXT("/Api"), .bIsReadOnly = true, .DirPath = TEXT("C:/Api/Content") },
				FVersePackagePath{ .VersePath = Domain + TEXT("x"), .bIsReadOnly = false, .DirPath = TEXT("C:/Other/Content") } });

			TestEqualSensitive(TEXT("The package's own module"), ResolveNewVerseFileTarget(Domain, Packages, { .FindFolderNameOnDisk = FindFolderNameAsWritten }).Directory, FString(TEXT("C:/Project/Content")));
			TestEqualSensitive(TEXT("A module below, by its folders"), ResolveNewVerseFileTarget(Domain + TEXT("/A/B"), Packages, { .FindFolderNameOnDisk = FindFolderNameAsWritten }).Directory,
				FString(TEXT("C:/Project/Content/A/B")));
			TestEqualSensitive(TEXT("The deepest package, whose path ends with a slash"), ResolveNewVerseFileTarget(Domain + TEXT("/Lib/Util"), Packages, { .FindFolderNameOnDisk = FindFolderNameAsWritten }).Directory,
				FString(TEXT("C:/Lib/Content/Util")));
			TestEqualSensitive(TEXT("A domain in another case, as Verse paths ignore it"), ResolveNewVerseFileTarget(Domain.ToUpper() + TEXT("/Lib/Util"), Packages, { .FindFolderNameOnDisk = FindFolderNameAsWritten }).Directory,
				FString(TEXT("C:/Lib/Content/Util")));
			TestEqualSensitive(TEXT("A module in another case is another module"), ResolveNewVerseFileTarget(Domain + TEXT("/lib/Util"), Packages, { .FindFolderNameOnDisk = FindFolderNameAsWritten }).Directory,
				FString(TEXT("C:/Project/Content/lib/Util")));

			const VerseContentBrowser::FNewVerseFileTarget ReadOnly = ResolveNewVerseFileTarget(Domain + TEXT("/Api/Mod"), Packages, { .FindFolderNameOnDisk = FindFolderNameAsWritten });
			TestTrue(TEXT("No folder in a read-only package"), ReadOnly.Directory.IsEmpty() && !ReadOnly.Reason.IsEmpty());
			TestTrue(TEXT("No package above a domain"), ResolveNewVerseFileTarget(TEXT("/"), Packages, { .FindFolderNameOnDisk = FindFolderNameAsWritten }).Directory.IsEmpty());
			TestTrue(TEXT("Only the package of another domain which starts with the same letters"),
				ResolveNewVerseFileTarget(Domain + TEXT("y/Mod"), Packages, { .FindFolderNameOnDisk = FindFolderNameAsWritten }).Directory.IsEmpty());

			const VerseContentBrowser::FNewVerseFileTarget InFile = ResolveNewVerseFileTarget(Domain + TEXT("/A/inner"), Packages,
				{ .FindFolderNameOnDisk = [](const FString& Directory) { return Directory.EndsWith(TEXT("inner")) ? FString() : FPaths::GetCleanFilename(Directory); } });
			TestEqualSensitive(TEXT("A new folder for a module which a file defines"), InFile.Directory, FString(TEXT("C:/Project/Content/A/inner")));
		});

		It("Gives no folder to a module whose folder the disk holds in another case", [this]()
		{
			using VerseContentBrowser::FVersePackagePath;
			const TArray<FVersePackagePath> Packages({ FVersePackagePath{ .VersePath = Domain, .bIsReadOnly = false, .DirPath = TEXT("C:/Project/Content") } });
			// The disk of Windows finds the folder m of the module m for the module M
			const VerseContentBrowser::FNewVerseFileTarget Target = VerseContentBrowser::ResolveNewVerseFileTarget(Domain + TEXT("/M/Inner"), Packages,
				{ .FindFolderNameOnDisk = [](const FString& Directory) { return Directory.EndsWith(TEXT("/M"), ESearchCase::CaseSensitive) ? FString(TEXT("m")) : FString(); } });
			TestTrue(TEXT("No folder"), Target.Directory.IsEmpty());
			TestFalse(TEXT("With the reason"), Target.Reason.IsEmpty());
			TestEqualSensitive(TEXT("The folder of the module in the same case"), VerseContentBrowser::ResolveNewVerseFileTarget(Domain + TEXT("/m/Inner"), Packages,
				{ .FindFolderNameOnDisk = [](const FString& Directory) { return Directory.EndsWith(TEXT("/m"), ESearchCase::CaseSensitive) ? FString(TEXT("m")) : FString(); } }).Directory,
				FString(TEXT("C:/Project/Content/m/Inner")));
		});

		It("Gives no folder to a module whose folder the disk holds as a file", [this]()
		{
			using VerseContentBrowser::FVersePackagePath;
			const TArray<FVersePackagePath> Packages({ FVersePackagePath{ .VersePath = Domain, .bIsReadOnly = false, .DirPath = TEXT("C:/Project/Content") } });
			const VerseContentBrowser::FNewVerseFileTarget Target = VerseContentBrowser::ResolveNewVerseFileTarget(Domain + TEXT("/M/Inner"), Packages,
				{ .FileExists = [](const FString& FilePath) { return FilePath.Equals(TEXT("C:/Project/Content/M"), ESearchCase::CaseSensitive); } });
			TestTrue(TEXT("No folder"), Target.Directory.IsEmpty());
			TestFalse(TEXT("With the reason"), Target.Reason.IsEmpty());
		});

		It("Gives no folder to a module of a package with a legacy vmodule file", [this]()
		{
			using VerseContentBrowser::FVersePackagePath;
			const TArray<FVersePackagePath> Packages({
				FVersePackagePath{ .VersePath = Domain + TEXT("/Legacy"), .bIsReadOnly = false, .DirPath = TEXT("C:/Legacy/Content") },
				FVersePackagePath{ .VersePath = Domain + TEXT("/Game"), .bIsReadOnly = false, .DirPath = TEXT("C:/Game/Content") } });
			const VerseContentBrowser::FNewVerseFileDisk Disk{
				.FindFolderNameOnDisk = FindFolderNameAsWritten,
				.HasModuleFiles = [](const FString& PackageDir) { return PackageDir.Equals(TEXT("C:/Legacy/Content"), ESearchCase::CaseSensitive); } };

			const VerseContentBrowser::FNewVerseFileTarget Legacy = VerseContentBrowser::ResolveNewVerseFileTarget(Domain + TEXT("/Legacy/M/Inner"), Packages, Disk);
			TestTrue(TEXT("No folder in the package with the .vmodule file"), Legacy.Directory.IsEmpty() && !Legacy.Reason.IsEmpty());
			TestEqualSensitive(TEXT("The folder in another package"), VerseContentBrowser::ResolveNewVerseFileTarget(Domain + TEXT("/Game/M"), Packages, Disk).Directory,
				FString(TEXT("C:/Game/Content/M")));
		});

		It("Puts a new Verse file in the plugin which holds the folder of the module, among plugins of one Verse path", [this]()
		{
			using VerseContentBrowser::FVersePackagePath;
			const TArray<FVersePackagePath> Packages({
				FVersePackagePath{ .VersePath = Domain + TEXT("/Loot"), .bIsReadOnly = false, .DirPath = TEXT("C:/LootA/Content") },
				FVersePackagePath{ .VersePath = Domain + TEXT("/Loot"), .bIsReadOnly = false, .DirPath = TEXT("C:/LootB/Content") } });
			auto FindFolderInLootB = [](const FString& Directory) { return Directory.StartsWith(TEXT("C:/LootB/")) ? FindFolderNameAsWritten(Directory) : FString(); };

			TestEqualSensitive(TEXT("The plugin with the folder"), VerseContentBrowser::ResolveNewVerseFileTarget(Domain + TEXT("/Loot/Chests"), Packages, { .FindFolderNameOnDisk = FindFolderInLootB }).Directory,
				FString(TEXT("C:/LootB/Content/Chests")));
			TestEqualSensitive(TEXT("The first plugin when none has the folder"), VerseContentBrowser::ResolveNewVerseFileTarget(Domain + TEXT("/Loot/Chests"), Packages, {}).Directory, FString(TEXT("C:/LootA/Content/Chests")));

			const TArray<FVersePackagePath> ReadOnlyFirst({
				FVersePackagePath{ .VersePath = Domain + TEXT("/Loot"), .bIsReadOnly = true, .DirPath = TEXT("C:/LootA/Content") },
				FVersePackagePath{ .VersePath = Domain + TEXT("/Loot"), .bIsReadOnly = false, .DirPath = TEXT("C:/LootB/Content") } });
			TestEqualSensitive(TEXT("The editable plugin when none has the folder"), VerseContentBrowser::ResolveNewVerseFileTarget(Domain + TEXT("/Loot/Chests"), ReadOnlyFirst, {}).Directory, FString(TEXT("C:/LootB/Content/Chests")));
		});

		It("Puts the first Verse file of a plugin with no package in the content folder of the plugin", [this]()
		{
			using VerseContentBrowser::FVersePackagePath;
			TArray<FVersePackagePath> Packages({ FVersePackagePath{ .VersePath = Domain + TEXT("/Game"), .bIsReadOnly = false, .DirPath = TEXT("C:/Game/Content") } });
			Packages.Append(VerseContentBrowser::FindVersePluginsWithNoPackage(Packages, {
				FVersePackagePath{ .VersePath = Domain.ToUpper() + TEXT("/Game/"), .bIsReadOnly = false, .DirPath = TEXT("C:/Game/Content/") },
				FVersePackagePath{ .VersePath = Domain + TEXT("/Props"), .bIsReadOnly = false, .DirPath = TEXT("C:/Props/Content") },
				FVersePackagePath{ .VersePath = Domain + TEXT("/Api"), .bIsReadOnly = true, .DirPath = TEXT("C:/Api/Content") } }));

			TestEqual(TEXT("The package and each plugin with no package"), Packages.Num(), 3);
			TestEqualSensitive(TEXT("The package, not its plugin"),
				VerseContentBrowser::ResolveNewVerseFileTarget(Domain + TEXT("/Game/Maps"), Packages, { .FindFolderNameOnDisk = FindFolderNameAsWritten }).Directory, FString(TEXT("C:/Game/Content/Maps")));
			TestEqualSensitive(TEXT("The content folder of a plugin with no package"),
				VerseContentBrowser::ResolveNewVerseFileTarget(Domain + TEXT("/Props/Rocks"), Packages, { .FindFolderNameOnDisk = FindFolderNameAsWritten }).Directory, FString(TEXT("C:/Props/Content/Rocks")));
			const VerseContentBrowser::FNewVerseFileTarget ReadOnly = VerseContentBrowser::ResolveNewVerseFileTarget(Domain + TEXT("/Api/Mod"), Packages, { .FindFolderNameOnDisk = FindFolderNameAsWritten });
			TestTrue(TEXT("No folder in a read-only plugin with no package"), ReadOnly.Directory.IsEmpty() && !ReadOnly.Reason.IsEmpty());
		});

		It("Gives no folder to an editable plugin with no package in a domain of read-only packages", [this]()
		{
			// As a plugin of Epic with no Verse scope and no Verse file, at the domain /Fortnite.com of read-only packages
			using VerseContentBrowser::FVersePackagePath;
			TArray<FVersePackagePath> Packages({ FVersePackagePath{ .VersePath = Domain + TEXT("/Core"), .bIsReadOnly = true, .DirPath = TEXT("C:/Core/Content") } });
			Packages.Append(VerseContentBrowser::FindVersePluginsWithNoPackage(Packages, {
				FVersePackagePath{ .VersePath = Domain + TEXT("/Lobby"), .bIsReadOnly = false, .DirPath = TEXT("C:/Lobby/Content") } }));

			const VerseContentBrowser::FNewVerseFileTarget Target = VerseContentBrowser::ResolveNewVerseFileTarget(Domain + TEXT("/Lobby/Maps"), Packages, { .FindFolderNameOnDisk = FindFolderNameAsWritten });
			TestTrue(TEXT("No folder"), Target.Directory.IsEmpty());
			TestFalse(TEXT("With the reason"), Target.Reason.IsEmpty());
		});

		It("NamesAndFillsANewFile", [this]()
		{
			using namespace VerseContentBrowser;
			FVerseTemplateItem Template{ .TemplateFilePath = TEXT("C:/Templates/StructTemplate.verse") };
			Template.Descriptor.Replacements.Add({ .Title = TEXT("Struct Name"), .Token = TEXT("new_struct_template") });
			Template.Descriptor.Replacements.Add({ .Title = TEXT("Other"), .Token = TEXT("other_token") });
			auto NoneTaken = [](const FString&) { return false; };
			TestEqualSensitive(TEXT("The token without _template"), MakeNewVerseFileDefaultName(Template, NoneTaken), FString(TEXT("new_struct")));
			TestEqualSensitive(TEXT("A number past the taken names"), MakeNewVerseFileDefaultName(Template,
				[](const FString& Name) { return Name == TEXT("new_struct") || Name == TEXT("new_struct1"); }), FString(TEXT("new_struct2")));
			TestEqualSensitive(TEXT("The file name with no replacement"), MakeNewVerseFileDefaultName(FVerseTemplateItem{ .TemplateFilePath = TEXT("C:/T/Thing.verse") }, NoneTaken),
				FString(TEXT("Thing")));

			FText Error;
			TestTrue(TEXT("An identifier"), VerifyNewVerseFileName(TEXT("_my_struct2"), NoneTaken, Error));
			TestFalse(TEXT("Not empty"), VerifyNewVerseFileName(TEXT(""), NoneTaken, Error));
			TestFalse(TEXT("Not a digit first"), VerifyNewVerseFileName(TEXT("2d"), NoneTaken, Error));
			TestFalse(TEXT("No space"), VerifyNewVerseFileName(TEXT("my struct"), NoneTaken, Error));
			TestFalse(TEXT("No letter out of ASCII"), VerifyNewVerseFileName(TEXT("caf\u00e9"), NoneTaken, Error));

			TestEqualSensitive(TEXT("Only the first token is replaced"),
				FillVerseTemplate(TEXT("new_struct_template := struct:\n    X:other_token\nnew_struct_template"), Template.Descriptor, TEXT("point")),
				FString(TEXT("point := struct:\n    X:other_token\npoint")));
			TestEqualSensitive(TEXT("Without the copyright and EULA lines of the engine's templates"),
				FillVerseTemplate(TEXT("# Copyright Epic Games, Inc. All Rights Reserved.\r\n# Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt.\r\n\r\n# Mine\r\nnew_struct_template := struct:"),
					Template.Descriptor, TEXT("point")),
				FString(TEXT("# Mine\r\npoint := struct:")));
			TestEqualSensitive(TEXT("Only at the start of the file"),
				FillVerseTemplate(TEXT("new_struct_template := struct:\n# Copyright Epic Games, Inc. All Rights Reserved.\n"), Template.Descriptor, TEXT("point")),
				FString(TEXT("point := struct:\n# Copyright Epic Games, Inc. All Rights Reserved.\n")));
		});

		It("ListsOnlyTheTemplatesOfTheEngineWhichNameNoFortnitePath", [this]()
		{
			using VerseContentBrowser::IsGenericVerseTemplate;
			const TCHAR* EngineDir = TEXT("C:/UE/Engine/");
			TestTrue(TEXT("An engine template"), IsGenericVerseTemplate(TEXT("C:/UE/Engine/Plugins/Solaris/ScriptTemplates/ClassTemplate.verse"),
				TEXT("using { /Verse.org/Simulation }"), EngineDir));
			TestFalse(TEXT("A Fortnite template"), IsGenericVerseTemplate(TEXT("C:/UE/FortniteGame/Plugins/VerseDevices/ScriptTemplates/DeviceTemplate.verse"),
				TEXT("using { /Verse.org/Simulation }"), EngineDir));
			TestFalse(TEXT("An engine template which uses a Fortnite module"), IsGenericVerseTemplate(TEXT("C:/UE/Engine/Plugins/X/ScriptTemplates/T.verse"),
				TEXT("using { /fortnite.com/Devices }"), EngineDir));
		});
	});

	Describe("ClassOpener", [this]()
	{
		// Each test has the test opener alone, so that nothing opens in the Verse Class Editor
		BeforeEach([this]()
		{
			const FName FeatureName = IVerseContentBrowserClassOpener::GetModularFeatureName();
			OtherClassOpeners = IModularFeatures::Get().GetModularFeatureImplementations<IVerseContentBrowserClassOpener>(FeatureName);
			for (IVerseContentBrowserClassOpener* Opener : OtherClassOpeners)
			{
				IModularFeatures::Get().UnregisterModularFeature(FeatureName, Opener);
			}
			TestClassOpener = MakeUnique<FVerseContentSourceTestClassOpener>();
			IModularFeatures::Get().RegisterModularFeature(FeatureName, TestClassOpener.Get());
		});

		AfterEach([this]()
		{
			const FName FeatureName = IVerseContentBrowserClassOpener::GetModularFeatureName();
			IModularFeatures::Get().UnregisterModularFeature(FeatureName, TestClassOpener.Get());
			TestClassOpener.Reset();
			for (IVerseContentBrowserClassOpener* Opener : OtherClassOpeners)
			{
				IModularFeatures::Get().RegisterModularFeature(FeatureName, Opener);
			}
			OtherClassOpeners.Reset();
		});

		It("OpensAClassWithNoAssetOnADoubleClick", [this]()
		{
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);
			const RowHandle ClassRow = AddRow(EVersePathKind::Class, TEXT("/Mod/my_class"), ModuleRow);
			const RowHandle InterfaceRow = AddRow(EVersePathKind::Interface, TEXT("/Mod/my_interface"), ModuleRow);

			TestTrue(TEXT("The double-click on a class is handled"), ContentSource->OnItemDoubleClicked(ClassRow));
			ContentSource->OnItemDoubleClicked(InterfaceRow);
			ContentSource->OnItemDoubleClicked(ModuleRow);
			TestEqual(TEXT("The class and the interface open, and not the module"), TestClassOpener->OpenedPaths,
				TArray<FString>{ Domain + TEXT("/Mod/my_class"), Domain + TEXT("/Mod/my_interface") });
		});

		It("OffersOpenInVerseClassEditorForTheClassesOfTheSelection", [this]()
		{
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);
			const RowHandle ClassRow = AddRow(EVersePathKind::Class, TEXT("/Mod/my_class"), ModuleRow);

			FMenuBuilder ClassMenuBuilder(/*bInShouldCloseWindowAfterMenuSelection=*/ true, /*InCommandList=*/ nullptr);
			ContentSource->FillItemContextMenu(ClassMenuBuilder, { ModuleRow, ClassRow });
			TestEqual(TEXT("Open in Verse Class Editor, Rename, Delete and the path entries for a module and a class"), ReadMenuEntryNames(ClassMenuBuilder),
				TArray<FName>{ TEXT("OpenInVerseClassEditor"), TEXT("Rename"), TEXT("Delete"), TEXT("FindInExplorer"), TEXT("CopyVersePath"), TEXT("CopyFilePath") });
			TestEqual(TEXT("The class paths of the selection"), VerseContentBrowser::GetClassPaths(*Storage, { ModuleRow, ClassRow }),
				TArray<FString>{ Domain + TEXT("/Mod/my_class") });

			FMenuBuilder ModuleMenuBuilder(/*bInShouldCloseWindowAfterMenuSelection=*/ true, /*InCommandList=*/ nullptr);
			ContentSource->FillItemContextMenu(ModuleMenuBuilder, { ModuleRow });
			TestEqual(TEXT("Rename, Delete and the path entries for a module"), ReadMenuEntryNames(ModuleMenuBuilder), TArray<FName>{ TEXT("Explore"), TEXT("Rename"), TEXT("Delete"), TEXT("CopyVersePath"), TEXT("CopyFilePath") });
		});

		It("OffersNoClassEntryWithoutAClassOpener", [this]()
		{
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);
			const RowHandle ClassRow = AddRow(EVersePathKind::Class, TEXT("/Mod/my_class"), ModuleRow);
			IModularFeatures::Get().UnregisterModularFeature(IVerseContentBrowserClassOpener::GetModularFeatureName(), TestClassOpener.Get());

			FMenuBuilder MenuBuilder(/*bInShouldCloseWindowAfterMenuSelection=*/ true, /*InCommandList=*/ nullptr);
			ContentSource->FillItemContextMenu(MenuBuilder, { ClassRow });
			TestEqual(TEXT("Rename, Delete and the path entries"), ReadMenuEntryNames(MenuBuilder), TArray<FName>{ TEXT("Rename"), TEXT("Delete"), TEXT("FindInExplorer"), TEXT("CopyVersePath"), TEXT("CopyFilePath") });
			TestTrue(TEXT("A double-click on the class opens nothing"), ContentSource->OnItemDoubleClicked(ClassRow) && TestClassOpener->OpenedPaths.IsEmpty());
		});
	});

	Describe("Names", [this]()
	{
		It("GivesTheNamesOfTheVersePathRows", [this]()
		{
			// The view builds the breadcrumb, the sort and the navigation tree from these names
			const RowHandle RootRow = GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{});
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), RootRow);
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);
			const RowHandle ClassRow = AddRow(EVersePathKind::Class, TEXT("/Mod/my_class"), ModuleRow);
			const RowHandle MemberRow = AddRow(EVersePathKind::Field, TEXT("/Mod/my_class.member"), ClassRow);

			TestEqualSensitive(TEXT("The name of the domain"), ReadSearchableText(FVerseNameCellWidgetConstructor(), DomainRow), Domain.RightChop(1));
			TestEqualSensitive(TEXT("The name of the module"), ReadSearchableText(FVerseNameCellWidgetConstructor(), ModuleRow), FString(TEXT("Mod")));
			TestEqualSensitive(TEXT("The name of the class"), ReadSearchableText(FVerseNameCellWidgetConstructor(), ClassRow), FString(TEXT("my_class")));
			TestEqualSensitive(TEXT("The name of the member"), ReadSearchableText(FVerseNameCellWidgetConstructor(), MemberRow), FString(TEXT("member")));
			TestEqualSensitive(TEXT("The Verse path of the member"), ReadSearchableText(FVersePathCellWidgetConstructor(), MemberRow),
				Domain + TEXT("/Mod/my_class.member"));
		});

		It("GivesTheModulesARowToolTip", [this]()
		{
			// The navigation tree and the items show the Verse tooltip of a module, where the headings of the tree show none
			const RowHandle RootRow = GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{});
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), RootRow);
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);
			const TSharedRef<UE::Editor::DataStorage::SRowToolTip> ToolTip = SNew(UE::Editor::DataStorage::SRowToolTip).DataRowHandle(ModuleRow);
			TestFalse(TEXT("The module has a tooltip"), ToolTip->IsEmpty());
		});

		It("NamesTheRowsWithTheNameColumnOfItsCellPurpose", [this]()
		{
			// The view looks up the searcher and the sorter of the first column in CellWidgetPurpose, also for the tiles
			if (!TestEqual(TEXT("The Name, Type and Path columns"), InitParams.ColumnParams.Num(), 3))
			{
				return;
			}
			TestTrue(TEXT("The Name column"), InitParams.ColumnParams[0].Type == FVerseNameColumnDummyTag::StaticStruct());
			TestTrue(TEXT("The Verse cell purpose"), InitParams.CellWidgetPurpose == UVerseTileWidgetFactory::GetCellPurpose());
			FVerseNameCellWidgetConstructor NameCell;
			TestEqual(TEXT("The Name cell sorts"), NameCell.ConstructColumnSorters(Storage, nullptr, FMetaDataView()).Num(), 1);
		});

		It("NamesTheRootDomainsAndTheFoldersModules", [this]()
		{
			if (!TestTrue(TEXT("The Verse paths have a hierarchy"), InitParams.Hierarchy.IsSet()))
			{
				return;
			}
			// The view shows these names in the navigation tree, the breadcrumb and the Show section of the Settings menu
			TestEqualSensitive(TEXT("The root"), InitParams.Hierarchy->RootDisplayName.ToString(), FString(TEXT("Domains")));
			TestEqualSensitive(TEXT("The folders"), InitParams.Hierarchy->NavigableRowsDisplayName.ToString(), FString(TEXT("Modules")));
			TestEqualSensitive(TEXT("The heading of the domains of the project"), InitParams.Hierarchy->TreeTitle.ToString(), FString(TEXT("My Modules")));
			TestEqualSensitive(TEXT("The heading of the read-only domains"), InitParams.Hierarchy->ReadOnlyTreeTitle.ToString(), FString(TEXT("Dependencies")));
		});

		It("StartsInTheGridViewWithItsOwnTiles", [this]()
		{
			TestEqual(TEXT("The Grid view first"), InitParams.InitialViewMode, EAssetViewType::Tile);
			TestTrue(TEXT("The view settings"), InitParams.bShowViewSettings);
			// The deprecated TableViewMode would give the tiles the cell purpose, which has no tile constructor
			PRAGMA_DISABLE_DEPRECATION_WARNINGS
			TestEqual(TEXT("No deprecated view mode"), InitParams.TableViewMode, ETableViewMode::List);
			PRAGMA_ENABLE_DEPRECATION_WARNINGS
		});
	});
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_AUTOMATION_WORKER
