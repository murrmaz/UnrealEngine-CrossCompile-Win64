// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/Build.h"

// The Verse path staging helpers these tests use only exist with the automation worker.
#if WITH_DEV_AUTOMATION_TESTS && WITH_AUTOMATION_WORKER

#include "VerseContentSource.h"
#include "VerseContextMenu.h"
#include "VerseContentBrowserClassOpener.h"
#include "VerseNewFileMenu.h"
#include "VerseReadOnlyDomains.h"

#include "Algo/Count.h"
#include "CollectionManagerModule.h"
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

	UE::Editor::DataStorage::ICoreProvider* Storage = nullptr;
	FString Domain;
	TArray<UE::Editor::DataStorage::RowHandle> StagedRows;
	TArray<FString> StagedPaths;

	// The staged rows which are no Verse path rows: the value rows, the type info rows and the asset rows
	TArray<UE::Editor::DataStorage::RowHandle> StagedDataRows;
	UE::Editor::ContentBrowser::FTableViewerInitParams InitParams;
	TUniquePtr<FVerseContentSource> ContentSource;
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

	/** Stages a Verse path row at the test domain followed by Suffix */
	UE::Editor::DataStorage::RowHandle AddRow(
		UE::Editor::DataStorage::EVersePathKind Kind,
		const TCHAR* Suffix,
		UE::Editor::DataStorage::RowHandle ParentRow)
	{
		const FString Path = Domain + Suffix;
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
		Sources.DirectoryExists = [bFoldersExist](const FString&) { return bFoldersExist; };
		Sources.FileExists = [](const FString& FilePath) { return FilePath.EndsWith(TEXT("/Mod/new_class.verse")); };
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
			VerseContentBrowser::UpdateReadOnlyDomains(*Storage, Packages, TaggedRows);
			TestTrue(TEXT("The read-only domain is tagged"), Storage->HasColumns<FReadOnlyNavigableRowTag>(ReadOnlyRow));
			TestFalse(TEXT("A domain with an editable package is not"), Storage->HasColumns<FReadOnlyNavigableRowTag>(EditableRow));
			TestEqual(TEXT("Only the rows tagged by the update"), TaggedRows.Array(), TArray<RowHandle>({ ReadOnlyRow }));

			VerseContentBrowser::UpdateReadOnlyDomains(*Storage, { FVersePackagePath{ Domain, false }, FVersePackagePath{ Domain + TEXT("t"), false } }, TaggedRows);
			TestFalse(TEXT("A domain which turns editable loses its tag"), Storage->HasColumns<FReadOnlyNavigableRowTag>(ReadOnlyRow));
			TestTrue(TEXT("The tag of others stays"), Storage->HasColumns<FReadOnlyNavigableRowTag>(TaggedByOthersRow));

			VerseContentBrowser::UpdateReadOnlyDomains(*Storage, Packages, TaggedRows);
			VerseContentBrowser::UpdateReadOnlyDomains(*Storage, {}, TaggedRows);
			TestFalse(TEXT("No package, as with no Verse compiler, tags no domain"), Storage->HasColumns<FReadOnlyNavigableRowTag>(ReadOnlyRow));
			TestTrue(TEXT("The clear keeps the tag of others"), Storage->HasColumns<FReadOnlyNavigableRowTag>(TaggedByOthersRow));
			TestTrue(TEXT("No tagged row left"), TaggedRows.IsEmpty());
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
			TSharedPtr<IPlugin> Plugin;
			for (const TSharedRef<IPlugin>& ContentPlugin : IPluginManager::Get().GetEnabledPluginsWithContent())
			{
				if (ContentPlugin->IsMounted() && !ContentPlugin->GetVersePath().IsEmpty())
				{
					Plugin = ContentPlugin;
					break;
				}
			}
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
			TestEqual(TEXT("Open and Copy Verse Path"), ReadMenuEntryNames(MenuBuilder), TArray<FName>{ TEXT("Open"), TEXT("CopyVersePath") });
		});

		It("LeavesTheTemplatesOfAFolderToTheAddMenu", [this]()
		{
			SetTestNewVerseFileSources(/*bFoldersExist=*/ true);
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);

			// The view adds the Add menu of one selected folder
			FMenuBuilder ModuleMenu(/*bInShouldCloseWindowAfterMenuSelection=*/ true, /*InCommandList=*/ nullptr);
			ContentSource->FillItemContextMenu(ModuleMenu, { ModuleRow });
			TestEqual(TEXT("Copy Verse Path only"), ReadMenuEntryNames(ModuleMenu), TArray<FName>{ TEXT("CopyVersePath") });
		});

		It("DisablesTheTemplatesOfAModuleWithNoFolder", [this]()
		{
			SetTestNewVerseFileSources(/*bFoldersExist=*/ false);
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);

			UToolMenu* Menu = GenerateAddNewMenu({ ModuleRow });
			TestTrue(TEXT("The entry shows"), ReadMenuEntryNames(Menu).Contains(TEXT("ClassTemplate")));
			TestFalse(TEXT("But can't run"), CanRunMenuEntry(Menu, TEXT("ClassTemplate")));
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

			// Only the folder of the module exists, so the entries run only when the menu targets the module, not its domain
			SetTestNewVerseFileSources(/*bFoldersExist=*/ true);
			VerseContentBrowser::FNewVerseFileSources ModuleOnly = VerseContentBrowser::GatherNewVerseFileSources();
			ModuleOnly.DirectoryExists = [](const FString& Directory) { return Directory.EndsWith(TEXT("/Mod")); };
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
			auto Exists = [](const FString&) { return true; };

			TestEqualSensitive(TEXT("The package's own module"), ResolveNewVerseFileTarget(Domain, Packages, Exists).Directory, FString(TEXT("C:/Project/Content")));
			TestEqualSensitive(TEXT("A module below, by its folders"), ResolveNewVerseFileTarget(Domain + TEXT("/A/B"), Packages, Exists).Directory,
				FString(TEXT("C:/Project/Content/A/B")));
			TestEqualSensitive(TEXT("The deepest package, whose path ends with a slash"), ResolveNewVerseFileTarget(Domain + TEXT("/Lib/Util"), Packages, Exists).Directory,
				FString(TEXT("C:/Lib/Content/Util")));
			TestEqualSensitive(TEXT("A domain in another case, as Verse paths ignore it"), ResolveNewVerseFileTarget(Domain.ToUpper() + TEXT("/Lib/Util"), Packages, Exists).Directory,
				FString(TEXT("C:/Lib/Content/Util")));
			TestEqualSensitive(TEXT("A module in another case is another module"), ResolveNewVerseFileTarget(Domain + TEXT("/lib/Util"), Packages, Exists).Directory,
				FString(TEXT("C:/Project/Content/lib/Util")));

			const VerseContentBrowser::FNewVerseFileTarget ReadOnly = ResolveNewVerseFileTarget(Domain + TEXT("/Api/Mod"), Packages, Exists);
			TestTrue(TEXT("No folder in a read-only package"), ReadOnly.Directory.IsEmpty() && !ReadOnly.Reason.IsEmpty());
			TestTrue(TEXT("No package above a domain"), ResolveNewVerseFileTarget(TEXT("/"), Packages, Exists).Directory.IsEmpty());
			TestTrue(TEXT("Only the package of another domain which starts with the same letters"),
				ResolveNewVerseFileTarget(Domain + TEXT("y/Mod"), Packages, Exists).Directory.IsEmpty());

			const VerseContentBrowser::FNewVerseFileTarget InFile = ResolveNewVerseFileTarget(Domain + TEXT("/A/inner"), Packages,
				[](const FString& Directory) { return !Directory.EndsWith(TEXT("inner")); });
			TestTrue(TEXT("No folder for a module which a file defines"), InFile.Directory.IsEmpty() && !InFile.Reason.IsEmpty());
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
			TestEqual(TEXT("Open in Verse Class Editor and Copy Verse Path for a module and a class"), ReadMenuEntryNames(ClassMenuBuilder),
				TArray<FName>{ TEXT("OpenInVerseClassEditor"), TEXT("CopyVersePath") });
			TestEqual(TEXT("The class paths of the selection"), VerseContentBrowser::GetClassPaths(*Storage, { ModuleRow, ClassRow }),
				TArray<FString>{ Domain + TEXT("/Mod/my_class") });

			FMenuBuilder ModuleMenuBuilder(/*bInShouldCloseWindowAfterMenuSelection=*/ true, /*InCommandList=*/ nullptr);
			ContentSource->FillItemContextMenu(ModuleMenuBuilder, { ModuleRow });
			TestEqual(TEXT("Only Copy Verse Path for a module"), ReadMenuEntryNames(ModuleMenuBuilder), TArray<FName>{ TEXT("CopyVersePath") });
		});

		It("OffersNoClassEntryWithoutAClassOpener", [this]()
		{
			const RowHandle DomainRow = AddRow(EVersePathKind::Domain, TEXT(""), GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{}));
			const RowHandle ModuleRow = AddRow(EVersePathKind::Module, TEXT("/Mod"), DomainRow);
			const RowHandle ClassRow = AddRow(EVersePathKind::Class, TEXT("/Mod/my_class"), ModuleRow);
			IModularFeatures::Get().UnregisterModularFeature(IVerseContentBrowserClassOpener::GetModularFeatureName(), TestClassOpener.Get());

			FMenuBuilder MenuBuilder(/*bInShouldCloseWindowAfterMenuSelection=*/ true, /*InCommandList=*/ nullptr);
			ContentSource->FillItemContextMenu(MenuBuilder, { ClassRow });
			TestEqual(TEXT("Only Copy Verse Path"), ReadMenuEntryNames(MenuBuilder), TArray<FName>{ TEXT("CopyVersePath") });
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
