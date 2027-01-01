// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VerseContextMenu.h"

#include "VerseAssetUtils.h"
#include "VerseContentBrowserClassOpener.h"
#include "VerseExtraItems.h"
#include "VerseFileUtils.h"
#include "VerseItemActions.h"

#include "Algo/AllOf.h"
#include "Algo/AnyOf.h"
#include "DataStorage/Features.h"
#include "DataStorage/MapKey.h"
#include "Features/IModularFeatures.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "Framework/Commands/GenericCommands.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformApplicationMisc.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"
#include "Misc/MessageDialog.h"
#include "Misc/Paths.h"
#include "Styling/AppStyle.h"
#include "TedsAssetDataColumns.h"
#include "TedsVersePathRegistry.h"
#include "Textures/SlateIcon.h"

#define LOCTEXT_NAMESPACE "VerseContextMenu"

namespace VerseContentBrowser
{
	namespace Private
	{
		/**
		 * Returns why the edit of EditKind cannot run on Rows, or an empty text when the edit can run. Checks a delete on each row alone, as the
		 * view deletes the rows which can be deleted
		 */
		static FText FindEditReason(
			const UE::Editor::DataStorage::ICoreProvider& Storage,
			TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows,
			EVerseEditKind EditKind)
		{
			// The checks of sibling modules read the same parent folder, and the menu changes nothing on disk while it opens
			const FScopedFolderQueryCache FolderQueryCache;
			FText FirstReason;
			if (EditKind != EVerseEditKind::Delete)
			{
				if (MakeVerseItemEdit(Storage, FVerseEdit{ .Kind = EditKind, .Rows = Rows }, &FirstReason))
				{
					return FText();
				}
			}
			else
			{
				for (const UE::Editor::DataStorage::RowHandle Row : Rows)
				{
					FText Reason;
					if (MakeVerseItemEdit(Storage, FVerseEdit{ .Kind = EditKind, .Rows = MakeArrayView(&Row, 1) }, &Reason))
					{
						return FText();
					}
					if (FirstReason.IsEmpty())
					{
						FirstReason = MoveTemp(Reason);
					}
				}
			}
			// A check can refuse with no reason, such as the check of a Content Browser data source, or a row which a refresh removed
			return FirstReason.IsEmpty() ? FText::Format(LOCTEXT("EditRefused", "Cannot {0} the selected items."), GetVerseEditVerb(EditKind)) : FirstReason;
		}

		/**
		 * Adds the menu entry of Command with Label and ToolTip. When the edit of EditKind cannot run on Rows, the entry shows the reason in
		 * place of ToolTip
		 */
		static void AddEditEntry(
			FMenuBuilder& MenuBuilder,
			const UE::Editor::DataStorage::ICoreProvider& Storage,
			TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows,
			EVerseEditKind EditKind,
			const TSharedPtr<FUICommandInfo>& Command,
			const FText& Label,
			const FText& ToolTip)
		{
			// The reason is read when the menu opens, as each check reads the disk. A Verse build which ends while the menu is open shows in the
			// next menu
			const FText Reason = FindEditReason(Storage, Rows, EditKind);
			MenuBuilder.AddMenuEntry(Command, Command->GetCommandName(), Label, Reason.IsEmpty() ? ToolTip : Reason);
		}

		/** Returns false for the root, whose Verse path is "/", and for a row which is neither a live Verse path row nor an extra item */
		static bool HasVersePath(UE::Editor::DataStorage::ICoreProvider& Storage, UE::Editor::DataStorage::RowHandle Row)
		{
			return GetItemVersePath(Storage, Row).Len() > 1;
		}

		/** Returns the Verse path of each live Verse path row and each extra item of Rows */
		static TArray<FString> GetVersePaths(UE::Editor::DataStorage::ICoreProvider& Storage, TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows)
		{
			TArray<FString> VersePaths;
			for (const UE::Editor::DataStorage::RowHandle Row : Rows)
			{
				FString VersePath = GetItemVersePath(Storage, Row);
				if (!VersePath.IsEmpty())
				{
					VersePaths.Add(MoveTemp(VersePath));
				}
			}
			return VersePaths;
		}

		/** Returns the Verse path row of each of VersePaths which has one */
		static TArray<UE::Editor::DataStorage::RowHandle> FindVersePathRows(const UE::Editor::DataStorage::ICoreProvider& Storage, TConstArrayView<FString> VersePaths)
		{
			using namespace UE::Editor::DataStorage;

			const FName VersePathDomain = GetVersePathRootMapping().Key;
			TArray<RowHandle> Rows;
			for (const FString& VersePath : VersePaths)
			{
				const RowHandle Row = Storage.LookupMappedRow(VersePathDomain, FMapKey(NormalizeVersePathForLookup(VersePath)));
				if (Storage.IsRowAssigned(Row))
				{
					Rows.Add(Row);
				}
			}
			return Rows;
		}

		/** Returns the asset data of each of AssetRows which still exists */
		static TArray<FAssetData> FindAssetsOfAssetRows(const UE::Editor::DataStorage::ICoreProvider& Storage, TConstArrayView<UE::Editor::DataStorage::RowHandle> AssetRows)
		{
			TArray<FAssetData> Assets;
			for (const UE::Editor::DataStorage::RowHandle AssetRow : AssetRows)
			{
				const FAssetDataColumn_Experimental* AssetData =
					Storage.IsRowAssigned(AssetRow) ? Storage.GetColumn<FAssetDataColumn_Experimental>(AssetRow) : nullptr;
				if (AssetData)
				{
					Assets.Add(AssetData->AssetData);
				}
			}
			return Assets;
		}

		/** What finds the selected items on disk, with the folders of the Verse packages and of the plugins when a folder is selected */
		struct FDiskLookup
		{
			TArray<FVerseItemDiskSource> Sources;
			TArray<FVersePackagePath> Packages;
			TArray<FVersePackagePath> Plugins;

			FString FindPath(const UE::Editor::DataStorage::ICoreProvider& Storage, const FVerseItemDiskSource& Source) const
			{
				return FindPathOnDisk(Storage, Source, Packages, Plugins);
			}

			/** Returns the path on disk of each of Sources which has one */
			TArray<FString> FindPaths(const UE::Editor::DataStorage::ICoreProvider& Storage) const
			{
				// The paths of sibling modules read the same parent folder, and the search changes nothing on disk
				const FScopedFolderQueryCache FolderQueryCache;
				TArray<FString> Paths;
				for (const FVerseItemDiskSource& Source : Sources)
				{
					FString Path = FindPath(Storage, Source);
					if (!Path.IsEmpty())
					{
						Paths.Add(MoveTemp(Path));
					}
				}
				return Paths;
			}
		};

		/** Returns PathOnDisk as the platform writes it, or a line which says that the item of Source has no file. Copy of ContentBrowserUtils::GetItemFilePathText */
		static FString MakeFilePathText(const FVerseItemDiskSource& Source, FString PathOnDisk)
		{
			if (PathOnDisk.IsEmpty())
			{
				return FString::Printf(TEXT("%s: No file on disk"), *Source.Name);
			}
			FPaths::MakePlatformFilename(PathOnDisk);
			return PathOnDisk;
		}

		/** Returns Description, then FirstPath and the count of the other paths, as the tooltips of the copy entries of the Content Browser */
		static FText MakePathsToolTip(const FText& Description, const FString& FirstPath, int32 PathCount)
		{
			TArray<FText> Lines = { Description, FText::FromString(FirstPath) };
			if (PathCount > 1)
			{
				Lines.Add(FText::Format(LOCTEXT("AdditionalPathCount", "+{0} more"), FText::AsNumber(PathCount - 1)));
			}
			return FText::Join(FText::FromStringView(TEXTVIEW("\n")), Lines);
		}

		/** Returns the label of the Show in Explorer entry, with the name of the file manager of the platform. Copy of ContentBrowserUtils::GetExploreFolderText */
		static FText GetExploreFolderText()
		{
			FFormatNamedArguments Args;
			Args.Add(TEXT("FileManagerName"), FPlatformMisc::GetFileManagerName());
			return FText::Format(NSLOCTEXT("GenericPlatform", "ShowInFileManager", "Show in {FileManagerName}"), Args);
		}

		/**
		 * Shows each of Paths in the file manager of the platform, and asks before each batch of 10 when there are more. Copy of
		 * ContentBrowserUtils::ExploreFolders, which takes Content Browser items
		 */
		static void ExploreFolders(TConstArrayView<FString> Paths)
		{
			constexpr int32 BatchSize = 10;
			const FText FileManagerName = FPlatformMisc::GetFileManagerName();
			const bool bHasMultipleBatches = Paths.Num() > BatchSize;
			for (int32 Index = 0; Index < Paths.Num(); ++Index)
			{
				if (bHasMultipleBatches && Index % BatchSize == 0)
				{
					const int32 RemainingCount = Paths.Num() - Index;
					const int32 NextCount = FMath::Min(BatchSize, RemainingCount);
					const FText Prompt = FText::Format(LOCTEXT("ExecuteExploreConfirm", "Show {0} {0}|plural(one=item,other=items) in {1}?\nThere {2}|plural(one=is,other=are) {2} remaining."),
						NextCount, FileManagerName, RemainingCount);
					if (FMessageDialog::Open(EAppMsgType::YesNo, Prompt) != EAppReturnType::Yes)
					{
						return;
					}
				}
				FPlatformProcess::ExploreFolder(*IFileManager::Get().ConvertToAbsolutePathForExternalAppForRead(*Paths[Index]));
			}
		}
	} // namespace Private

	bool FillContextMenu(
		FMenuBuilder& MenuBuilder,
		UE::Editor::DataStorage::ICoreProvider& Storage,
		TConstArrayView<UE::Editor::DataStorage::RowHandle> SelectedRows)
	{
		using namespace UE::Editor::DataStorage;

		TArray<RowHandle> Rows(SelectedRows);
		Rows.RemoveAll([&Storage](RowHandle Row)
		{
			return !Private::HasVersePath(Storage, Row);
		});
		if (Rows.IsEmpty())
		{
			return false;
		}

		TArray<RowHandle> RowsWithAsset = Rows.FilterByPredicate([&Storage](RowHandle Row)
		{
			return FindVerseAssetData(Storage, Row).IsValid();
		});
		// Open keeps the asset row of each extra asset, not its Verse path, as a Verse definition can have the Verse path of an extra
		// asset. A virtual module has no asset
		TArray<RowHandle> ExtraAssetRows;
		TArray<RowHandle> VersePathRows;
		for (const RowHandle Row : Rows)
		{
			if (Storage.HasColumns<FVerseExtraAssetColumn>(Row))
			{
				if (const RowHandle AssetRow = FindItemAssetRow(Storage, Row); AssetRow != InvalidRowHandle)
				{
					ExtraAssetRows.Add(AssetRow);
				}
			}
			else if (!Storage.HasColumns<FVerseExtraItemColumn>(Row))
			{
				VersePathRows.Add(Row);
			}
		}

		TArray<FString> ClassPaths = GetClassPaths(Storage, Rows);

		// The section names are those of the asset menu of the Content Browser. Open keeps the Verse path of each selected Verse path
		// row, also of a row with no asset yet, and finds the rows again on a click, because a compile can replace the rows while the
		// menu is open
		const bool bIsFolderSelection = Algo::AllOf(Rows, [&Storage](RowHandle Row)
		{
			return IsVerseFolder(Storage, Row);
		});
		if (!bIsFolderSelection)
		{
			MenuBuilder.BeginSection("CommonAssetActions", LOCTEXT("CommonAssetActionsSection", "Common"));
		}
		if (!RowsWithAsset.IsEmpty())
		{
			MenuBuilder.AddMenuEntry(
				LOCTEXT("Open", "Open"),
				LOCTEXT("OpenToolTip", "Opens the selected assets in their editors."),
				FSlateIcon(FAppStyle::GetAppStyleSetName(), "Icons.Edit"),
				FUIAction(FExecuteAction::CreateLambda([VersePaths = Private::GetVersePaths(Storage, VersePathRows), ExtraAssetRows = MoveTemp(ExtraAssetRows)]()
				{
					// The data storage can shut down while the menu is open
					if (const ICoreProvider* ClickStorage = GetDataStorageFeature<ICoreProvider>(StorageFeatureName))
					{
						// One call opens the assets of one type together, as the Open of the Content Browser
						TArray<FAssetData> Assets = FindVerseAssetDataForRows(*ClickStorage, Private::FindVersePathRows(*ClickStorage, VersePaths));
						Assets.Append(Private::FindAssetsOfAssetRows(*ClickStorage, ExtraAssetRows));
						OpenAssetEditors(Assets);
					}
				})),
				"Open");
		}
		if (!ClassPaths.IsEmpty())
		{
			MenuBuilder.AddMenuEntry(
				LOCTEXT("OpenInVerseClassEditor", "Open in Verse Class Editor"),
				LOCTEXT("OpenInVerseClassEditorToolTip", "Opens the selected classes and interfaces in the Verse Class Editor."),
				FSlateIcon(FAppStyle::GetAppStyleSetName(), "Icons.Edit"),
				FUIAction(FExecuteAction::CreateLambda([ClassPaths = MoveTemp(ClassPaths)]()
				{
					OpenClassPaths(ClassPaths);
				})),
				"OpenInVerseClassEditor");
		}
		if (!bIsFolderSelection)
		{
			// The Rename command takes the rows of the whole selection, as the root row selected with an item makes two rows. The checks of
			// Rename and Delete read the same folders
			const FScopedFolderQueryCache FolderQueryCache;
			Private::AddEditEntry(MenuBuilder, Storage, SelectedRows, EVerseEditKind::Rename, FGenericCommands::Get().Rename,
				LOCTEXT("Rename", "Rename"), LOCTEXT("RenameToolTip", "Rename the selected item."));
			Private::AddEditEntry(MenuBuilder, Storage, Rows, EVerseEditKind::Delete, FGenericCommands::Get().Delete,
				LOCTEXT("Delete", "Delete"), LOCTEXT("DeleteToolTip", "Delete the selected items."));
			MenuBuilder.EndSection();
		}

		// The menu keeps what finds each item on disk, and looks on disk when it opens only until it finds a file, as the asset menu of the
		// Content Browser. The paths of the copy and of the explore are found on a click
		const TSharedRef<Private::FDiskLookup> DiskLookup = MakeShared<Private::FDiskLookup>();
		for (const RowHandle Row : Rows)
		{
			DiskLookup->Sources.Add(MakeItemDiskSource(Storage, Row));
		}
		auto IsFolder = [](const FVerseItemDiskSource& Source) { return !Source.FolderVersePath.IsEmpty(); };
		if (Algo::AnyOf(DiskLookup->Sources, IsFolder))
		{
			DiskLookup->Packages = FindVersePackagePaths();
			DiskLookup->Plugins = FindVersePluginPaths();
		}
		const bool bHasPathOnDisk = Algo::AnyOf(DiskLookup->Sources, [&Storage, &DiskLookup = *DiskLookup](const FVerseItemDiskSource& Source)
		{
			return !DiskLookup.FindPath(Storage, Source).IsEmpty();
		});
		const FExecuteAction Explore = FExecuteAction::CreateLambda([DiskLookup]()
		{
			// The data storage can shut down while the menu is open
			if (const ICoreProvider* ClickStorage = GetDataStorageFeature<ICoreProvider>(StorageFeatureName))
			{
				Private::ExploreFolders(DiskLookup->FindPaths(*ClickStorage));
			}
		});
		const FCanExecuteAction CanRunWithPathOnDisk = FCanExecuteAction::CreateLambda([bHasPathOnDisk]()
		{
			return bHasPathOnDisk;
		});
		const TArray<FString> VersePaths = Private::GetVersePaths(Storage, Rows);

		// A selection of folders gets the entries of the folder menu of the Content Browser, in its one section
		if (bIsFolderSelection)
		{
			MenuBuilder.BeginSection("PathViewFolderOptions", LOCTEXT("ModuleOptionsSection", "Module Options"));
			MenuBuilder.AddMenuEntry(
				Private::GetExploreFolderText(),
				LOCTEXT("ExploreToolTip", "Finds the folder of this module on disk."),
				FSlateIcon(FAppStyle::GetAppStyleSetName(), "Icons.BrowseContent"),
				FUIAction(Explore, CanRunWithPathOnDisk),
				"Explore");
			// The checks of Rename and Delete read the same folders
			const FScopedFolderQueryCache FolderQueryCache;
			Private::AddEditEntry(MenuBuilder, Storage, SelectedRows, EVerseEditKind::Rename, FGenericCommands::Get().Rename,
				LOCTEXT("RenameModule", "Rename"), LOCTEXT("RenameModuleToolTip", "Rename the selected module."));
			Private::AddEditEntry(MenuBuilder, Storage, Rows, EVerseEditKind::Delete, FGenericCommands::Get().Delete,
				LOCTEXT("DeleteModule", "Delete"), LOCTEXT("DeleteModuleToolTip", "Delete the selected modules."));
		}
		else
		{
			MenuBuilder.BeginSection("AssetContextExploreMenuOptions", LOCTEXT("ExploreSection", "Explore"));
			MenuBuilder.AddMenuEntry(
				Private::GetExploreFolderText(),
				LOCTEXT("FindInExplorerToolTip", "Finds the selection on disk."),
				FSlateIcon(FAppStyle::GetAppStyleSetName(), "ContentBrowser.ShowInExplorer"),
				FUIAction(Explore, CanRunWithPathOnDisk),
				"FindInExplorer");
			MenuBuilder.EndSection();
			MenuBuilder.BeginSection("AssetContextReferences", LOCTEXT("ReferencesSection", "References"));
		}
		MenuBuilder.AddMenuEntry(
			LOCTEXT("CopyVersePath", "Copy Verse Path"),
			Private::MakePathsToolTip(LOCTEXT("CopyVersePathToolTip", "Copies the Verse paths of the selection to the clipboard:"), VersePaths[0], VersePaths.Num()),
			FSlateIcon(FAppStyle::GetAppStyleSetName(), "GenericCommands.Copy"),
			FUIAction(FExecuteAction::CreateLambda([VersePathsText = GetVersePathsText(Storage, Rows)]()
			{
				FPlatformApplicationMisc::ClipboardCopy(*VersePathsText);
			})),
			"CopyVersePath");
		const FVerseItemDiskSource& FirstSource = DiskLookup->Sources[0];
		MenuBuilder.AddMenuEntry(
			LOCTEXT("CopyFilePath", "Copy File Path"),
			Private::MakePathsToolTip(LOCTEXT("CopyFilePathToolTip", "Copies the file paths on disk of the selection to the clipboard:"),
				Private::MakeFilePathText(FirstSource, DiskLookup->FindPath(Storage, FirstSource)), DiskLookup->Sources.Num()),
			FSlateIcon(FAppStyle::GetAppStyleSetName(), "GenericCommands.Copy"),
			FUIAction(FExecuteAction::CreateLambda([DiskLookup]()
				{
					if (const ICoreProvider* ClickStorage = GetDataStorageFeature<ICoreProvider>(StorageFeatureName))
					{
						TArray<FString> FilePathTexts;
						for (const FVerseItemDiskSource& Source : DiskLookup->Sources)
						{
							FilePathTexts.Add(Private::MakeFilePathText(Source, DiskLookup->FindPath(*ClickStorage, Source)));
						}
						FPlatformApplicationMisc::ClipboardCopy(*FString::Join(FilePathTexts, LINE_TERMINATOR));
					}
				}),
				CanRunWithPathOnDisk),
			"CopyFilePath");
		MenuBuilder.EndSection();

		return true;
	}

	TArray<FString> GetClassPaths(UE::Editor::DataStorage::ICoreProvider& Storage, TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows)
	{
		using namespace UE::Editor::DataStorage;

		if (!IModularFeatures::Get().IsModularFeatureAvailable(IVerseContentBrowserClassOpener::GetModularFeatureName()))
		{
			return {};
		}
		TArray<RowHandle> ClassRows(Rows);
		ClassRows.RemoveAll([&Storage](RowHandle Row)
		{
			const UE::Editor::DataStorage::EVersePathKind Kind = GetVersePathKind(Storage, Row).GetValueOr(UE::Editor::DataStorage::EVersePathKind::Undetermined);
			return Kind != UE::Editor::DataStorage::EVersePathKind::Class && Kind != UE::Editor::DataStorage::EVersePathKind::Interface;
		});
		return Private::GetVersePaths(Storage, ClassRows);
	}

	void OpenClassPaths(TConstArrayView<FString> ClassPaths)
	{
		const FName FeatureName = IVerseContentBrowserClassOpener::GetModularFeatureName();
		if (!IModularFeatures::Get().IsModularFeatureAvailable(FeatureName))
		{
			return;
		}
		IVerseContentBrowserClassOpener& Opener = IModularFeatures::Get().GetModularFeature<IVerseContentBrowserClassOpener>(FeatureName);
		for (const FString& ClassPath : ClassPaths)
		{
			Opener.OpenClass(ClassPath);
		}
	}

	FString GetVersePathsText(UE::Editor::DataStorage::ICoreProvider& Storage, TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows)
	{
		TArray<UE::Editor::DataStorage::RowHandle> VersePathRows(Rows);
		VersePathRows.RemoveAll([&Storage](UE::Editor::DataStorage::RowHandle Row)
		{
			return !Private::HasVersePath(Storage, Row);
		});
		return FString::Join(Private::GetVersePaths(Storage, VersePathRows), LINE_TERMINATOR);
	}
} // namespace VerseContentBrowser

#undef LOCTEXT_NAMESPACE
