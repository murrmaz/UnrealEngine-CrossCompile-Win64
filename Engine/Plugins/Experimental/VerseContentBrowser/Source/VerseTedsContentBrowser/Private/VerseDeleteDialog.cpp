// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VerseDeleteDialog.h"

#include "VerseAssetUtils.h"

#include "AssetDeleteModel.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "AssetThumbnail.h"
#include "AssetToolsModule.h"
#include "ContentBrowserModule.h"
#include "Editor.h"
#include "EditorDirectories.h"
#include "FileHelpers.h"
#include "Framework/Commands/GenericCommands.h"
#include "Framework/Commands/UICommandList.h"
#include "Fonts/FontMeasure.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "Rendering/SlateRenderer.h"
#include "IAssetTools.h"
#include "IContentBrowserSingleton.h"
#include "Misc/MessageDialog.h"
#include "Settings/EditorLoadingSavingSettings.h"
#include "Styling/AppStyle.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "ThumbnailRendering/ThumbnailManager.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Input/SComboButton.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SScrollBar.h"
#include "Widgets/Layout/SScrollBox.h"
#include "Widgets/Notifications/SProgressBar.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SWindow.h"
#include "Widgets/Text/STextBlock.h"
#include "Widgets/Views/SHeaderRow.h"
#include "Widgets/Views/SListView.h"
#include "Widgets/Views/STableRow.h"

#define LOCTEXT_NAMESPACE "VerseDeleteDialog"

namespace VerseContentBrowser::Private
{
	static const FName ColumnName("Name");
	static const FName ColumnVersePath("VersePath");

	/** An item of the delete, with its Verse path. The folders of one module in several plugins are one item */
	struct FDeleteDialogItem
	{
		FString Name;
		FString VersePath;
	};

	class SDeleteDialogItemRow : public SMultiColumnTableRow<TSharedPtr<FDeleteDialogItem>>
	{
	public:
		SLATE_BEGIN_ARGS(SDeleteDialogItemRow) {}
		SLATE_END_ARGS()

		void Construct(const FArguments& Arguments, const TSharedRef<STableViewBase>& OwnerTable, TSharedPtr<FDeleteDialogItem> InItem)
		{
			Item = MoveTemp(InItem);
			SMultiColumnTableRow<TSharedPtr<FDeleteDialogItem>>::Construct(FSuperRowType::FArguments(), OwnerTable);
		}

		// SMultiColumnTableRow
		virtual TSharedRef<SWidget> GenerateWidgetForColumn(const FName& Column) override
		{
			return SNew(STextBlock)
				.Margin(FMargin(3, 0, 0, 0))
				.Text(FText::FromString(Column == ColumnName ? Item->Name : Item->VersePath));
		}
		// ~SMultiColumnTableRow

	private:
		TSharedPtr<FDeleteDialogItem> Item;
	};

	/** A row of an asset of the delete, with the columns of the delete model. A copy of SPendingDeleteRow of SDeleteAssetsDialog */
	class SDeleteDialogAssetRow : public SMultiColumnTableRow<TSharedPtr<FPendingDelete>>
	{
	public:
		SLATE_BEGIN_ARGS(SDeleteDialogAssetRow) {}
		SLATE_END_ARGS()

		void Construct(const FArguments& Arguments, const TSharedRef<STableViewBase>& OwnerTable, TSharedPtr<FPendingDelete> InPendingDelete, TSharedRef<FAssetDeleteModel> InDeleteModel)
		{
			PendingDelete = MoveTemp(InPendingDelete);
			DeleteModel = InDeleteModel;
			SMultiColumnTableRow<TSharedPtr<FPendingDelete>>::Construct(FSuperRowType::FArguments(), OwnerTable);
		}

		// SMultiColumnTableRow
		virtual TSharedRef<SWidget> GenerateWidgetForColumn(const FName& Column) override
		{
			const UE::AssetTools::FAssetDeleteColumn* DeleteColumn = DeleteModel->GetColumns().Find(Column);
			const FText* Cell = DeleteColumn ? DeleteColumn->Cells.Find(PendingDelete->GetObject()) : nullptr;
			if (!Cell)
			{
				return SNullWidget::NullWidget;
			}
			return SNew(STextBlock)
				.Margin(FMargin(3, 0, 0, 0))
				.Text(*Cell);
		}
		// ~SMultiColumnTableRow

	private:
		TSharedPtr<FPendingDelete> PendingDelete;
		TSharedPtr<FAssetDeleteModel> DeleteModel;
	};

	/**
	 * The delete dialog of the Verse Browser. It lists the selected items, then follows the delete dialog of the old Content Browser
	 * (SDeleteAssetsDialog) for the assets: the assets which use them, Force Delete and Replace References
	 */
	class SVerseDeleteDialog : public SCompoundWidget
	{
	public:
		SLATE_BEGIN_ARGS(SVerseDeleteDialog) {}
			SLATE_ARGUMENT(TSharedPtr<SWindow>, ParentWindow)
			SLATE_ARGUMENT(TArray<FVerseEditItem>, Items)
			SLATE_ARGUMENT(TSharedPtr<FVerseAssetDelete>, AssetDelete)
		SLATE_END_ARGS()

		void Construct(const FArguments& Arguments)
		{
			ParentWindow = Arguments._ParentWindow;
			AssetDelete = Arguments._AssetDelete;
			DeleteModel = AssetDelete.IsValid() ? AssetDelete->GetDeleteModel() : nullptr;
			// A module with folders in several plugins gives one item for each folder, and the dialog lists the module once. An asset and a
			// virtual module can share a Verse path, and so can two assets, so the dialog lists each of them. The Verse paths compare with case,
			// as `enemy` and `Enemy` are two items
			TArray<const FVerseEditItem*> ListedItems;
			for (const FVerseEditItem& Item : Arguments._Items)
			{
				const bool bIsListed = ListedItems.ContainsByPredicate([&Item](const FVerseEditItem* Listed)
				{
					return Listed->Kind == Item.Kind && (Item.Asset.IsValid()
						? Listed->Asset.GetSoftObjectPath() == Item.Asset.GetSoftObjectPath()
						: IsSameVersePath(Listed->VersePath, Item.VersePath));
				});
				if (!bIsListed)
				{
					ListedItems.Add(&Item);
					ItemRows.Add(MakeShared<FDeleteDialogItem>(FDeleteDialogItem{ Item.Name, Item.VersePath }));
				}
			}
			ChildSlot
			[
				SAssignNew(RootContainer, SBorder)
				.BorderImage(FAppStyle::GetBrush("AssetDeleteDialog.Background"))
				.Padding(10.0f)
			];
			if (!DeleteModel.IsValid())
			{
				RootContainer->SetContent(MakeDeleteView());
				return;
			}
			ReferencerCommands = MakeShared<FUICommandList>();
			ReferencerCommands->MapAction(FGenericCommands::Get().Delete, FUIAction(
				FExecuteAction::CreateSP(this, &SVerseDeleteDialog::AddReferencersToDelete),
				FCanExecuteAction::CreateSPLambda(this, [this]() { return GetSelectedReferencerAssets.IsBound() && !GetSelectedReferencerAssets.Execute().IsEmpty(); })));
			StartModelTick();
			DeleteModel->OnStateChanged().AddSP(this, &SVerseDeleteDialog::HandleDeleteModelStateChanged);
			HandleDeleteModelStateChanged(DeleteModel->GetState());
		}

		/** Returns the choice of the user, or none after a cancel */
		const TOptional<FVerseAssetDeleteChoice>& GetChoice() const
		{
			return Choice;
		}

		// SWidget
		virtual bool SupportsKeyboardFocus() const override
		{
			return true;
		}

		virtual FReply OnKeyDown(const FGeometry& Geometry, const FKeyEvent& KeyEvent) override
		{
			// The hotkeys of the delete dialog of the old Content Browser
			if (ReferencerCommands.IsValid() && ReferencerCommands->ProcessCommandBindings(KeyEvent))
			{
				return FReply::Handled();
			}
			if (KeyEvent.GetKey() == EKeys::Escape)
			{
				return Close(TOptional<FVerseAssetDeleteChoice>());
			}
			if (KeyEvent.GetKey() == EKeys::Enter && IsScanDone())
			{
				return CanForceDelete() ? OnForceDelete() : OnDelete();
			}
			return FReply::Unhandled();
		}
		// ~SWidget

	private:
		bool IsScanDone() const
		{
			return !DeleteModel.IsValid() || DeleteModel->GetState() == FAssetDeleteModel::Finished;
		}

		bool CanDelete() const
		{
			return !DeleteModel.IsValid() || DeleteModel->CanDelete();
		}

		bool CanForceDelete() const
		{
			return DeleteModel.IsValid() && DeleteModel->CanForceDelete();
		}

		bool HasAssets() const
		{
			return DeleteModel.IsValid() && !DeleteModel->GetPendingDeletedAssets()->IsEmpty();
		}

		void StartModelTick()
		{
			if (!bIsModelTickRegistered)
			{
				bIsModelTickRegistered = true;
				RegisterActiveTimer(0.0f, FWidgetActiveTimerDelegate::CreateSP(this, &SVerseDeleteDialog::TickDeleteModel));
			}
		}

		EActiveTimerReturnType TickDeleteModel(double CurrentTime, float DeltaTime)
		{
			DeleteModel->Tick(DeltaTime);
			bIsModelTickRegistered = DeleteModel->GetState() != FAssetDeleteModel::Finished;
			return bIsModelTickRegistered ? EActiveTimerReturnType::Continue : EActiveTimerReturnType::Stop;
		}

		/** Add the selected assets of the list of the assets which use the deleted assets to the delete, as Add to Pending Deletes of SDeleteAssetsDialog */
		void AddReferencersToDelete()
		{
			// The engine dialog adds any asset, and the Verse Browser refuses an asset which its delete refuses, such as an asset of a read-only package
			FText Reason;
			if (AssetDelete->AddAssets(GetSelectedReferencerAssets.Execute(), Reason) == EVerseAssetLoadResult::Failed)
			{
				FMessageDialog::Open(EAppMsgType::Ok, Reason);
			}
			StartModelTick();
		}

		/** Open the editor of the activated assets, or the level of a level asset, and close the dialog with no delete. A copy of SDeleteAssetsDialog::OnAssetsActivated */
		void OpenReferencerAssets(const TArray<FAssetData>& Assets, EAssetTypeActivationMethod::Type ActivationMethod)
		{
			if (ActivationMethod != EAssetTypeActivationMethod::DoubleClicked && ActivationMethod != EAssetTypeActivationMethod::Opened)
			{
				return;
			}
			Close(TOptional<FVerseAssetDeleteChoice>());
			for (const FAssetData& Asset : Assets)
			{
				FString MapFilePath;
				if (!FEditorFileUtils::IsMapPackageAsset(Asset.GetObjectPathString(), MapFilePath))
				{
					GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->OpenEditorForAsset(Asset.GetAsset());
				}
				else if (Asset.IsAssetLoaded())
				{
					DeleteModel->GoToNextReferenceInLevel();
				}
				else
				{
					// The user can keep the unsaved changes of the current level, or cancel
					if (!GIsDemoMode && !FEditorFileUtils::SaveDirtyPackages(/*bPromptUserToSave=*/ true, /*bSaveMapPackages=*/ true, /*bSaveContentPackages=*/ true))
					{
						return;
					}
					FEditorDirectories::Get().SetLastDirectory(ELastDirectory::LEVEL, FPaths::GetPath(MapFilePath));
					FEditorFileUtils::LoadMap(MapFilePath, /*LoadAsTemplate=*/ false, /*bShowProgress=*/ true);
				}
			}
		}

		/** Returns the menu of the list of the assets which use the deleted assets. A copy of SDeleteAssetsDialog::OnGetAssetContextMenu */
		TSharedPtr<SWidget> MakeReferencerMenu(const TArray<FAssetData>& SelectedAssets)
		{
			FMenuBuilder MenuBuilder(/*bInShouldCloseWindowAfterMenuSelection=*/ true, ReferencerCommands);
			MenuBuilder.BeginSection("AssetOptions", NSLOCTEXT("SDeleteAssetsDialog", "AssetOptionsText", "Asset Options"));
			MenuBuilder.AddMenuEntry(FGenericCommands::Get().Delete, NAME_None,
				NSLOCTEXT("SDeleteAssetsDialog", "AddPendingDelete", "Add to Pending Deletes"),
				NSLOCTEXT("SDeleteAssetsDialog", "AddPendingDeleteTooltip", "Adds the selected assets to the list of pending deleted assets."));
			MenuBuilder.EndSection();
			return MenuBuilder.MakeWidget();
		}

		void HandleDeleteModelStateChanged(FAssetDeleteModel::EState NewState)
		{
			if (NewState == FAssetDeleteModel::StartScanning)
			{
				RootContainer->SetContent(MakeProgressView());
			}
			else if (NewState == FAssetDeleteModel::Finished)
			{
				RootContainer->SetContent(MakeDeleteView());
			}
		}

		TSharedRef<SWidget> MakeProgressView()
		{
			return SNew(SVerticalBox)
				+ SVerticalBox::Slot()
				.VAlign(VAlign_Center)
				.FillHeight(1.0f)
				[
					SNew(SVerticalBox)
					+ SVerticalBox::Slot()
					.Padding(5.0f, 0.0f)
					[
						SNew(STextBlock)
						.Text_Lambda([this]() { return DeleteModel->GetProgressText(); })
					]
					+ SVerticalBox::Slot()
					.AutoHeight()
					.Padding(5.0f, 10.0f)
					[
						SNew(SProgressBar)
						.Percent_Lambda([this]() { return TOptional<float>(DeleteModel->GetProgress()); })
					]
				];
		}

		/** Returns a section of the dialog with its title */
		static TSharedRef<SWidget> MakeSection(const FText& Title, const TSharedRef<SWidget>& Content)
		{
			return SNew(SBorder)
				.BorderImage(FAppStyle::GetBrush("ToolPanel.GroupBorder"))
				.Padding(FMargin(0.0f, 0.0f, 0.0f, 3.0f))
				[
					SNew(SVerticalBox)
					+ SVerticalBox::Slot()
					.AutoHeight()
					[
						SNew(SBorder)
						.BorderImage(FAppStyle::GetBrush("DetailsView.CategoryTop"))
						.BorderBackgroundColor(FLinearColor(0.6f, 0.6f, 0.6f, 1.0f))
						.Padding(3.0f)
						[
							SNew(STextBlock)
							.Text(Title)
							.Font(FAppStyle::GetFontStyle("BoldFont"))
							.ShadowOffset(FVector2D(1.0f, 1.0f))
						]
					]
					+ SVerticalBox::Slot()
					.FillHeight(1.0f)
					[
						Content
					]
				];
		}

		TSharedRef<SWidget> MakeDeleteView()
		{
			TSharedRef<SVerticalBox> View = SNew(SVerticalBox);
			View->AddSlot()
				.FillHeight(0.4f)
				.Padding(5.0f)
				[
					MakeSection(LOCTEXT("PendingDeletedItems", "Pending Deleted Items"),
						SNew(SListView<TSharedPtr<FDeleteDialogItem>>)
						.ListItemsSource(&ItemRows)
						.OnGenerateRow_Lambda([](TSharedPtr<FDeleteDialogItem> Item, const TSharedRef<STableViewBase>& OwnerTable)
						{
							return SNew(SDeleteDialogItemRow, OwnerTable, Item);
						})
						.HeaderRow(
							SNew(SHeaderRow)
							+ SHeaderRow::Column(ColumnName)
							.DefaultLabel(LOCTEXT("ColumnName", "Name"))
							.FillWidth(0.3f)
							+ SHeaderRow::Column(ColumnVersePath)
							.DefaultLabel(LOCTEXT("ColumnVersePath", "Verse Path"))
							.FillWidth(0.7f)))
				];
			if (HasAssets())
			{
				View->AddSlot()
					.FillHeight(0.6f)
					.Padding(5.0f)
					[
						MakeSection(NSLOCTEXT("SDeleteAssetsDialog", "AttemptingDelete", "Pending Deleted Assets"),
							MakeAssetList())
					];
				for (const UE::AssetTools::FAssetDeleteReason& Reason : DeleteModel->GetReasons())
				{
					View->AddSlot()
						.AutoHeight()
						.Padding(5.0f)
						[
							SNew(SBorder)
							.BorderBackgroundColor(GetReasonColor(Reason.Severity))
							.BorderImage(FAppStyle::GetBrush("ToolPanel.GroupBorder"))
							.Padding(5.0f)
							[
								SNew(STextBlock)
								.AutoWrapText(true)
								.Text(Reason.Text)
							]
						];
				}
				if (!DeleteModel->GetAssetReferences().IsEmpty())
				{
					View->AddSlot()
						.FillHeight(0.5f)
						.Padding(5.0f)
						[
							MakeSection(NSLOCTEXT("SDeleteAssetsDialog", "AssetsReferencingPendingDeletedAssets", "Assets Referencing the Pending Deleted Assets"), MakeReferencerAssetView())
						];
				}
			}
			View->AddSlot()
				.AutoHeight()
				.Padding(5.0f)
				[
					MakeActions()
				];
			return View;
		}

		/** Returns the list of the assets of the delete, which scrolls sideways with its scroll bar outside, as in SDeleteAssetsDialog::BuildDeleteDialog */
		TSharedRef<SWidget> MakeAssetList()
		{
			const TSharedRef<SScrollBar> ScrollBar = SNew(SScrollBar);
			return SNew(SHorizontalBox)
				+ SHorizontalBox::Slot()
				.FillWidth(1.0f)
				[
					SNew(SScrollBox)
					.Orientation(Orient_Horizontal)
					+ SScrollBox::Slot()
					.FillSize(1.0f)
					[
						SNew(SListView<TSharedPtr<FPendingDelete>>)
						.ListItemsSource(DeleteModel->GetPendingDeletedAssets())
						.OnGenerateRow_Lambda([this](TSharedPtr<FPendingDelete> PendingDelete, const TSharedRef<STableViewBase>& OwnerTable)
						{
							return SNew(SDeleteDialogAssetRow, OwnerTable, PendingDelete, DeleteModel.ToSharedRef())
								.Visibility(PendingDelete->IsInternal() ? EVisibility::Collapsed : EVisibility::Visible);
						})
						.ExternalScrollbar(ScrollBar)
						.HeaderRow(MakeAssetHeaderRow())
					]
				]
				+ SHorizontalBox::Slot()
				.AutoWidth()
				[
					ScrollBar
				];
		}

		/**
		 * Returns the header row of the assets with the columns of the delete model which hold a text, the name and the class first, each as
		 * wide as its text. A copy of SDeleteAssetsDialog::BuildAssetListHeaderRow
		 */
		TSharedRef<SHeaderRow> MakeAssetHeaderRow() const
		{
			static const FName TextStyleName("NormalText");
			static constexpr float TextPadding = 16.0f;
			static constexpr float MaxColumnWidth = 150.0f;
			const FTextBlockStyle& TextStyle = FAppStyle::GetWidgetStyle<FTextBlockStyle>(TextStyleName);
			const TSharedRef<FSlateFontMeasure> FontMeasure = FSlateApplication::Get().GetRenderer()->GetFontMeasureService();
			auto GetRank = [](FName Name) { return Name == FAssetDeleteModel::ColumnName_Asset ? 0 : Name == FAssetDeleteModel::ColumnName_AssetClass ? 1 : 2; };
			struct FColumnWidth
			{
				FName Name;
				FText Label;
				float Width = 0.0f;
			};
			TArray<FColumnWidth> Columns;
			const float MaxTextWidth = MaxColumnWidth - TextPadding;
			for (const TPair<FName, UE::AssetTools::FAssetDeleteColumn>& Column : DeleteModel->GetColumns())
			{
				float TextWidth = 0.0f;
				for (const auto& Cell : Column.Value.Cells)
				{
					if (!Cell.Value.IsEmpty())
					{
						TextWidth = FMath::Min(FMath::Max(TextWidth, FontMeasure->Measure(Cell.Value, TextStyle.Font).X), MaxTextWidth);
					}
				}
				// A column with no text shows only for the name and the class
				if (TextWidth == 0.0f && GetRank(Column.Key) == 2)
				{
					continue;
				}
				TextWidth = FMath::Min(FMath::Max(TextWidth, FontMeasure->Measure(Column.Value.Label, TextStyle.Font).X), MaxTextWidth);
				Columns.Add({ Column.Key, Column.Value.Label, TextWidth + TextPadding });
			}
			Columns.StableSort([&GetRank](const FColumnWidth& A, const FColumnWidth& B) { return GetRank(A.Name) < GetRank(B.Name); });
			TSharedRef<SHeaderRow> HeaderRow = SNew(SHeaderRow);
			for (int32 Index = 0; Index < Columns.Num(); ++Index)
			{
				SHeaderRow::FColumn::FArguments ColumnArguments = SHeaderRow::Column(Columns[Index].Name)
					.DefaultLabel(Columns[Index].Label)
					.HAlignHeader(HAlign_Left);
				if (Index == Columns.Num() - 1)
				{
					ColumnArguments.FillWidth(1.0f);
				}
				else
				{
					ColumnArguments.ManualWidth(Columns[Index].Width);
				}
				HeaderRow->AddColumn(ColumnArguments);
			}
			return HeaderRow;
		}

		static FLinearColor GetReasonColor(UE::AssetTools::FAssetDeleteReason::ESeverity Severity)
		{
			switch (Severity)
			{
			case UE::AssetTools::FAssetDeleteReason::ESeverity::Error:
				return FLinearColor::Red;
			case UE::AssetTools::FAssetDeleteReason::ESeverity::Warning:
				return FLinearColor::Yellow;
			default:
				return FLinearColor::White;
			}
		}

		/** Returns the list of the assets which use the assets of the delete. A copy of SDeleteAssetsDialog::MakeAssetViewForReferencerAssets */
		TSharedRef<SWidget> MakeReferencerAssetView()
		{
			FAssetPickerConfig AssetPickerConfig;
			AssetPickerConfig.bAllowDragging = false;
			AssetPickerConfig.bCanShowClasses = false;
			AssetPickerConfig.bAllowNullSelection = false;
			AssetPickerConfig.bShowBottomToolbar = false;
			AssetPickerConfig.bAutohideSearchBar = true;
			AssetPickerConfig.AssetShowWarningText = TAttribute<FText>(this, &SVerseDeleteDialog::GetNotShownReferencesText);
			AssetPickerConfig.AssetShowWarningTextJustification = ETextJustify::Left;
			AssetPickerConfig.AssetShowWarningTextSelectable = true;
			AssetPickerConfig.InitialAssetViewType = EAssetViewType::List;
			AssetPickerConfig.OnAssetsActivated = FOnAssetsActivated::CreateSP(this, &SVerseDeleteDialog::OpenReferencerAssets);
			AssetPickerConfig.OnGetAssetContextMenu = FOnGetAssetContextMenu::CreateSP(this, &SVerseDeleteDialog::MakeReferencerMenu);
			AssetPickerConfig.GetCurrentSelectionDelegates.Add(&GetSelectedReferencerAssets);
			AssetPickerConfig.OnShouldFilterAsset = FOnShouldFilterAsset::CreateSPLambda(this, [this](const FAssetData& Asset)
			{
				// A redirector shows only for the main asset of its package
				return (Asset.IsRedirector() && !Asset.IsUAsset()) || !DeleteModel->GetAssetReferences().Contains(Asset.PackageName);
			});
			return FModuleManager::LoadModuleChecked<FContentBrowserModule>(TEXT("ContentBrowser")).Get().CreateAssetPicker(AssetPickerConfig);
		}

		/** Returns the text of the list of the assets which use the assets of the delete when it shows none of them. A copy of SDeleteAssetsDialog::GetReferencingAssetsEmptyText */
		FText GetNotShownReferencesText() const
		{
			FString DiskReferences = TEXT("There Are Some Non-Displayable References\n\n");
			const IAssetTools& AssetTools = FAssetToolsModule::GetModule().Get();
			const TSet<FName>& AssetReferences = DeleteModel->GetAssetReferences();
			TMap<FName, FAssetData> PackageAssets;
			UE::AssetRegistry::GetAssetForPackages(AssetReferences.Array(), PackageAssets);
			for (const FName& DiskReference : AssetReferences)
			{
				const FAssetData* Asset = PackageAssets.Find(DiskReference);
				if (!Asset)
				{
					DiskReferences += AssetTools.GetUserFacingLongPackageName(DiskReference) + TEXT("\n");
				}
				else if (Asset->GetOptionalOuterPathName().IsNone())
				{
					DiskReferences += AssetTools.GetUserFacingLongPackageName(*Asset) + TEXT("\n");
				}
				else
				{
					DiskReferences += FString::Printf(TEXT("%s (%s)\n"), *AssetTools.GetUserFacingName(*Asset).ToString(), *AssetTools.GetUserFacingOuterLongPackageName(*Asset));
				}
			}
			return FText::FromString(DiskReferences);
		}

		/** Returns the question and the buttons of the dialog, as in SDeleteAssetsDialog */
		TSharedRef<SWidget> MakeActions()
		{
			TSharedRef<SHorizontalBox> Buttons = SNew(SHorizontalBox);
			if (DeleteModel.IsValid() && DeleteModel->HasReferencesToReplace())
			{
				Buttons->AddSlot()
					.FillWidth(1.0f)
					.Padding(6.0f, 0.0f)
					[
						DeleteModel->CanReplaceReferences()
							? MakeReplaceReferences()
							: StaticCastSharedRef<SWidget>(SNew(STextBlock)
								.AutoWrapText(true)
								.Text(NSLOCTEXT("SDeleteAssetsDialog", "ReplaceReferencesNotAvailabeText", "Not all objects are compatible, so Replace References is unavailable.")))
					];
			}
			if (CanForceDelete())
			{
				Buttons->AddSlot()
					.FillWidth(1.0f)
					.Padding(6.0f, 0.0f)
					[
						SNew(SVerticalBox)
						+ SVerticalBox::Slot()
						.FillHeight(1.0f)
						.Padding(0.0f, 0.0f, 0.0f, 3.0f)
						[
							SNew(STextBlock)
							.AutoWrapText(true)
							.Text(NSLOCTEXT("SDeleteAssetsDialog", "ForceDeleteText", "Delete the asset anyway, but referencers may not work correctly anymore.\n\nUse as a last resort."))
						]
						+ SVerticalBox::Slot()
						.AutoHeight()
						[
							SNew(SButton)
							.HAlign(HAlign_Center)
							.Text(NSLOCTEXT("SDeleteAssetsDialog", "ForceDelete", "Force Delete"))
							.ToolTipText(NSLOCTEXT("SDeleteAssetsDialog", "ForceDeleteTooltipText", "Force Delete will obliterate all references to this asset and is dangerous.\n\nUse as a last resort."))
							.ButtonStyle(FAppStyle::Get(), "FlatButton.Danger")
							.TextStyle(FAppStyle::Get(), "FlatButton.DefaultTextStyle")
							.OnClicked(this, &SVerseDeleteDialog::OnForceDelete)
						]
					];
			}
			if (CanDelete())
			{
				Buttons->AddSlot()
					.FillWidth(1.0f)
					.Padding(6.0f, 0.0f)
					.VAlign(VAlign_Bottom)
					[
						SNew(SButton)
						.HAlign(HAlign_Center)
						.Text(NSLOCTEXT("SDeleteAssetsDialog", "Delete", "Delete"))
						.ToolTipText(NSLOCTEXT("SDeleteAssetsDialog", "DeleteTooltipText", "Perform the delete"))
						.ButtonStyle(FAppStyle::Get(), "FlatButton.Danger")
						.TextStyle(FAppStyle::Get(), "FlatButton.DefaultTextStyle")
						.OnClicked(this, &SVerseDeleteDialog::OnDelete)
					];
			}
			Buttons->AddSlot()
				.FillWidth(1.0f)
				.Padding(6.0f, 0.0f)
				.VAlign(VAlign_Bottom)
				[
					SNew(SButton)
					.HAlign(HAlign_Center)
					.Text(NSLOCTEXT("SDeleteAssetsDialog", "Cancel", "Cancel"))
					.ToolTipText(NSLOCTEXT("SDeleteAssetsDialog", "CancelDeleteTooltipText", "Cancel the delete"))
					.ButtonStyle(FAppStyle::Get(), "FlatButton.Default")
					.TextStyle(FAppStyle::Get(), "FlatButton.DefaultTextStyle")
					.OnClicked_Lambda([this]() { return Close(TOptional<FVerseAssetDeleteChoice>()); })
				];
			TSharedRef<SVerticalBox> Actions = SNew(SVerticalBox)
				+ SVerticalBox::Slot()
				.AutoHeight()
				[
					SNew(SBorder)
					.BorderImage(FAppStyle::GetBrush("DetailsView.CategoryTop"))
					.BorderBackgroundColor(FLinearColor(0.6f, 0.6f, 0.6f, 1.0f))
					.Padding(3.0f)
					.HAlign(HAlign_Center)
					[
						SNew(STextBlock)
						.Text(CanDelete() ? NSLOCTEXT("SDeleteAssetsDialog", "AreYouSure", "Are you sure you want to delete these items?") : NSLOCTEXT("SDeleteAssetsDialog", "HandleIt", "How do you want to handle this?"))
						.Font(FAppStyle::GetFontStyle("BoldFont"))
						.ShadowOffset(FVector2D(1.0f, 1.0f))
					]
				];
			if (DeleteModel.IsValid() && DeleteModel->HasAnySourceContentFilesToDelete())
			{
				Actions->AddSlot()
					.AutoHeight()
					.Padding(6.0f, 4.0f)
					[
						SNew(SCheckBox)
						.IsChecked_Lambda([this]() { return bDeleteSourceFiles ? ECheckBoxState::Checked : ECheckBoxState::Unchecked; })
						.OnCheckStateChanged_Lambda([this](ECheckBoxState State) { bDeleteSourceFiles = State == ECheckBoxState::Checked; })
						[
							SNew(STextBlock)
							.Text(NSLOCTEXT("SDeleteAssetsDialog", "DeleteSourceFiles", "Also delete related source content files"))
							.ToolTipText(this, &SVerseDeleteDialog::GetDeleteSourceFilesToolTip)
						]
					];
			}
			Actions->AddSlot()
				.AutoHeight()
				.Padding(0.0f, 4.0f)
				[
					Buttons
				];
			return SNew(SBorder)
				.BorderImage(FAppStyle::GetBrush("ToolPanel.GroupBorder"))
				.Padding(0.0f)
				[
					Actions
				];
		}

		/** Returns the text of the source content files of the deleted assets. A copy of SDeleteAssetsDialog::GetDeleteSourceContentTooltip */
		FText GetDeleteSourceFilesToolTip() const
		{
			static const int32 MaxNumPathsToShow = 25;
			TArray<FString> Paths;
			int32 TotalCount = 0;
			for (const TPair<FString, int32>& PathAndAssetCount : DeleteModel->GetPendingDeletedSourceFileCounts())
			{
				// A file which a kept asset still uses stays
				if (PathAndAssetCount.Value != 0)
				{
					continue;
				}
				++TotalCount;
				if (TotalCount <= MaxNumPathsToShow)
				{
					Paths.Add(PathAndAssetCount.Key);
				}
			}
			const FText AllFiles = FText::FromString(FString::Join(Paths, TEXT("\n")));
			return Paths.Num() < TotalCount
				? FText::Format(NSLOCTEXT("SDeleteAssetsDialog", "DeleteSourceFilesAndMore_Tooltip", "When checked, the following source content files will also be deleted along with the assets:\n\n{0}\n... and {1} more."),
					AllFiles, FText::AsNumber(TotalCount - Paths.Num()))
				: FText::Format(NSLOCTEXT("SDeleteAssetsDialog", "DeleteSourceFiles_Tooltip", "When checked, the following source content files will also be deleted along with the assets:\n\n{0}"), AllFiles);
		}

		/** Returns the picker of the asset which takes the references, and the Replace References button. A copy of SDeleteAssetsDialog::BuildReplaceReferencesWidget */
		TSharedRef<SWidget> MakeReplaceReferences()
		{
			// A scan of the model makes this widget again, and the asset picked before stays picked
			ConsolidationAssetThumbnail = MakeShared<FAssetThumbnail>(ConsolidationAsset, 40, 40, UThumbnailManager::Get().GetSharedThumbnailPool());
			return SNew(SVerticalBox)
				+ SVerticalBox::Slot()
				.FillHeight(1.0f)
				.Padding(0.0f, 0.0f, 0.0f, 3.0f)
				[
					SNew(STextBlock)
					.AutoWrapText(true)
					.Text(NSLOCTEXT("SDeleteAssetsDialog", "ReplaceReferencesText", "Delete the assets and update referencers to point at an asset of your choosing."))
				]
				+ SVerticalBox::Slot()
				.AutoHeight()
				[
					SAssignNew(ConsolidationPickerComboButton, SComboButton)
					.HAlign(HAlign_Fill)
					.VAlign(VAlign_Center)
					.ComboButtonStyle(FAppStyle::Get(), "ToolbarComboButton")
					.ForegroundColor(FLinearColor::White)
					.ContentPadding(3.0f)
					.MenuPlacement(MenuPlacement_BelowAnchor)
					.OnGetMenuContent(this, &SVerseDeleteDialog::MakeConsolidationAssetPicker)
					.ButtonContent()
					[
						SNew(SHorizontalBox)
						+ SHorizontalBox::Slot()
						.AutoWidth()
						[
							SNew(SBox)
							.WidthOverride(40.0f)
							.HeightOverride(40.0f)
							[
								ConsolidationAssetThumbnail->MakeThumbnailWidget()
							]
						]
						+ SHorizontalBox::Slot()
						.FillWidth(1.0f)
						.VAlign(VAlign_Center)
						.Padding(5.0f, 0.0f)
						[
							SNew(STextBlock)
							.Text_Lambda([this]()
							{
								return ConsolidationAsset.IsValid() ? FText::FromName(ConsolidationAsset.AssetName) : NSLOCTEXT("SDeleteAssetsDialog", "None", "None");
							})
						]
					]
				]
				+ SVerticalBox::Slot()
				.AutoHeight()
				[
					SNew(SButton)
					.HAlign(HAlign_Center)
					.Text(NSLOCTEXT("SDeleteAssetsDialog", "Replace References", "Replace References"))
					.ButtonStyle(FAppStyle::Get(), "FlatButton.Danger")
					.TextStyle(FAppStyle::Get(), "FlatButton.DefaultTextStyle")
					.OnClicked(this, &SVerseDeleteDialog::OnReplaceReferences)
				];
		}

		/** Returns the picker of the assets which can take the references. A copy of SDeleteAssetsDialog::MakeConsolidationAssetPicker */
		TSharedRef<SWidget> MakeConsolidationAssetPicker()
		{
			FAssetPickerConfig AssetPickerConfig;
			AssetPickerConfig.OnAssetSelected = FOnAssetSelected::CreateSPLambda(this, [this](const FAssetData& Asset)
			{
				ConsolidationAssetThumbnail->SetAsset(Asset);
				ConsolidationAssetThumbnail->RefreshThumbnail();
				ConsolidationAsset = Asset;
				ConsolidationPickerComboButton->SetIsOpen(false);
			});
			AssetPickerConfig.OnShouldFilterAsset = FOnShouldFilterAsset::CreateSPLambda(this, [this](const FAssetData& Asset)
			{
				return DeleteModel->CanReplaceReferencesWith(Asset);
			});
			AssetPickerConfig.bAllowNullSelection = false;
			AssetPickerConfig.InitialAssetViewType = EAssetViewType::List;
			AssetPickerConfig.bFocusSearchBoxWhenOpened = true;
			AssetPickerConfig.bShowBottomToolbar = true;
			AssetPickerConfig.bAllowDragging = false;
			AssetPickerConfig.bCanShowClasses = false;
			AssetPickerConfig.SelectionMode = ESelectionMode::Single;
			AssetPickerConfig.bAddFilterUI = true;
			return SNew(SBox)
				.HeightOverride(250.0f)
				.WidthOverride(300.0f)
				[
					FModuleManager::LoadModuleChecked<FContentBrowserModule>(TEXT("ContentBrowser")).Get().CreateAssetPicker(AssetPickerConfig)
				];
		}

		/** Returns the choice with the state of the check box of the source content files, which it saves as the old Content Browser does */
		FVerseAssetDeleteChoice MakeChoice(EVerseAssetDeleteAction Action) const
		{
			FVerseAssetDeleteChoice NewChoice{ .Action = Action, .ReplaceReferencesWith = ConsolidationAsset };
			if (DeleteModel.IsValid() && DeleteModel->HasAnySourceContentFilesToDelete())
			{
				NewChoice.bDeleteSourceFiles = bDeleteSourceFiles;
				GetMutableDefault<UEditorLoadingSavingSettings>()->bDeleteSourceFilesWithAssets = bDeleteSourceFiles;
			}
			return NewChoice;
		}

		FReply OnDelete()
		{
			return CanDelete() ? Close(MakeChoice(EVerseAssetDeleteAction::Delete)) : FReply::Handled();
		}

		FReply OnForceDelete()
		{
			return Close(MakeChoice(EVerseAssetDeleteAction::ForceDelete));
		}

		FReply OnReplaceReferences()
		{
			// CanReplaceReferencesWith is true for an asset which the picker hides, such as an asset added to the delete after its pick
			if (!ConsolidationAsset.IsValid() || DeleteModel->CanReplaceReferencesWith(ConsolidationAsset))
			{
				ConsolidationAsset = FAssetData();
				ConsolidationAssetThumbnail->SetAsset(FAssetData());
				return FReply::Handled();
			}
			// CanReplaceReferencesWith reads the asset data only, and the replace asserts on an asset which does not load
			if (!ConsolidationAsset.GetAsset())
			{
				FMessageDialog::Open(EAppMsgType::Ok, FText::Format(LOCTEXT("ReplacementNotLoaded", "Cannot replace the references with ``{0}``: it does not load. The Output Log gives the reason."),
					FText::FromName(ConsolidationAsset.AssetName)));
				return FReply::Handled();
			}
			const FText Message = FText::Format(NSLOCTEXT("SDeleteAssetsDialog", "ReplaceMessage", "This will replace any reference to the pending deleted assets with {0}; and then delete them.\n\nAre you sure?"),
				FText::FromName(ConsolidationAsset.AssetName));
			if (FMessageDialog::Open(EAppMsgType::OkCancel, Message, NSLOCTEXT("SDeleteAssetsDialog", "ReplaceTitle", "Replace References?")) != EAppReturnType::Ok)
			{
				return FReply::Handled();
			}
			return Close(MakeChoice(EVerseAssetDeleteAction::ReplaceReferences));
		}

		FReply Close(TOptional<FVerseAssetDeleteChoice> NewChoice)
		{
			Choice = MoveTemp(NewChoice);
			if (const TSharedPtr<SWindow> Window = ParentWindow.Pin())
			{
				Window->RequestDestroyWindow();
			}
			return FReply::Handled();
		}

		TWeakPtr<SWindow> ParentWindow;
		TSharedPtr<FVerseAssetDelete> AssetDelete;
		TSharedPtr<FAssetDeleteModel> DeleteModel;
		TArray<TSharedPtr<FDeleteDialogItem>> ItemRows;
		TSharedPtr<SBorder> RootContainer;
		TSharedPtr<SComboButton> ConsolidationPickerComboButton;
		TSharedPtr<FAssetThumbnail> ConsolidationAssetThumbnail;
		TSharedPtr<FUICommandList> ReferencerCommands;

		/** Returns the selected assets of the list of the assets which use the deleted assets */
		FGetCurrentSelectionDelegate GetSelectedReferencerAssets;

		bool bIsModelTickRegistered = false;

		/** The state of the check box of the source content files, which a new scan of the delete model keeps */
		bool bDeleteSourceFiles = GetDefault<UEditorLoadingSavingSettings>()->bDeleteSourceFilesWithAssets;

		/** The asset which takes the references to the deleted assets */
		FAssetData ConsolidationAsset;

		TOptional<FVerseAssetDeleteChoice> Choice;
	};
} // namespace VerseContentBrowser::Private

template <>
struct TWidgetTypeTraits<VerseContentBrowser::Private::SVerseDeleteDialog>
{
	static constexpr bool SupportsInvalidation() { return true; }
};

namespace VerseContentBrowser
{
	TOptional<FVerseAssetDeleteChoice> OpenDeleteDialog(TConstArrayView<FVerseEditItem> Items, const TSharedPtr<FVerseAssetDelete>& AssetDelete)
	{
		const bool bHasAssets = AssetDelete.IsValid() && AssetDelete->GetDeleteModel().IsValid();
		const TSharedRef<SWindow> Window = SNew(SWindow)
			.Title(LOCTEXT("DeleteTitle", "Delete Items"))
			.ClientSize(bHasAssets ? FVector2f(600.0f, 700.0f) : FVector2f(500.0f, 300.0f))
			.SupportsMinimize(false)
			.SupportsMaximize(false);
		const TSharedRef<Private::SVerseDeleteDialog> Dialog = SNew(Private::SVerseDeleteDialog)
			.ParentWindow(Window)
			.Items(TArray<FVerseEditItem>(Items))
			.AssetDelete(AssetDelete);
		Window->SetContent(Dialog);
		Window->SetWidgetToFocusOnActivate(Dialog);
		GEditor->EditorAddModalWindow(Window);
		return Dialog->GetChoice();
	}
} // namespace VerseContentBrowser

#undef LOCTEXT_NAMESPACE
