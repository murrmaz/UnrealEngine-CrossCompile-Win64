// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "USDAnimDialogs.h"

#include "DesktopPlatformModule.h"
#include "DetailWidgetRow.h"
#include "EditorDirectories.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Notifications/NotificationManager.h"
#include "GameFramework/Actor.h"
#include "IDesktopPlatform.h"
#include "IDetailsView.h"
#include "Input/Events.h"
#include "InputCoreTypes.h"
#include "IPropertyTypeCustomization.h"
#include "ISequencer.h"
#include "LevelSequence.h"
#include "LevelSequenceEditorBlueprintLibrary.h"
#include "Misc/FrameNumber.h"
#include "Misc/Guid.h"
#include "Misc/Optional.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "MovieScene.h"
#include "MovieSceneBinding.h"
#include "PropertyEditorDelegates.h"
#include "PropertyEditorModule.h"
#include "PropertyHandle.h"
#include "Styling/AppStyle.h"
#include "Styling/StyleColors.h"
#include "Templates/Tuple.h"
#include "UObject/Class.h"
#include "UObject/UnrealType.h"
#include "UObject/WeakObjectPtrTemplates.h"
#include "USDAnimControlNameMap.h"
#include "USDAnimExporter.h"
#include "USDAnimImporter.h"
#include "USDAnimOptions.h"
#include "USDAnimTypes.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SComboBox.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SExpandableArea.h"
#include "Widgets/Layout/SGridPanel.h"
#include "Widgets/Layout/SScrollBox.h"
#include "Widgets/Layout/SSplitter.h"
#include "Widgets/Layout/SUniformGridPanel.h"
#include "Widgets/Notifications/SNotificationList.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SCompoundWidget.h"
#include "Widgets/SWindow.h"
#include "Widgets/Text/STextBlock.h"
#include "Widgets/Views/SExpanderArrow.h"
#include "Widgets/Views/SHeaderRow.h"
#include "Widgets/Views/STableRow.h"
#include "Widgets/Views/STreeView.h"

#define LOCTEXT_NAMESPACE "SequencerAnimUSDDialogs"

namespace UE::SequencerAnimUSD
{
	namespace DialogsPrivate
	{
		/** A label and value of a dialog's header; the value and visibility can be bound. */
		struct FInfoRow
		{
			FInfoRow(const FText& InLabel, const TAttribute<FText>& InValue, const TAttribute<EVisibility>& InVisibility = EVisibility::Visible)
				: Label(InLabel)
				, Value(InValue)
				, Visibility(InVisibility)
			{
			}

			FText Label;
			TAttribute<FText> Value;
			TAttribute<EVisibility> Visibility;
		};

		using FInfoRows = TArray<FInfoRow>;

		const FName ItemColumnName("Item");
		const FName StatusColumnName("Status");
		const FName DetailColumnName("Detail");

		FText NumberText(int32 Value)
		{
			return FText::AsNumber(Value, &FNumberFormattingOptions::DefaultNoGrouping());
		}

		FText GetStatusText(EUSDAnimMatchStatus Status)
		{
			return StaticEnum<EUSDAnimMatchStatus>()->GetDisplayNameTextByValue(static_cast<int64>(Status));
		}

		FSlateColor GetStatusColor(EUSDAnimMatchStatus Status)
		{
			switch (Status)
			{
			case EUSDAnimMatchStatus::Mapped:
				return FStyleColors::AccentGreen;
			case EUSDAnimMatchStatus::Renamed:
			case EUSDAnimMatchStatus::TypeMismatch:
				return FStyleColors::Warning;
			case EUSDAnimMatchStatus::WillCreate:
				return FStyleColors::AccentBlue;
			case EUSDAnimMatchStatus::Missing:
				return FStyleColors::Error;
			case EUSDAnimMatchStatus::Skipped:
				return FSlateColor::UseSubduedForeground();
			case EUSDAnimMatchStatus::UsesBaked:
				return FStyleColors::AccentYellow;
			default:
				return FSlateColor::UseForeground();
			}
		}

		/** Shows a frame number as one numeric field, in the frames it holds. */
		class FFrameNumberCustomization : public IPropertyTypeCustomization
		{
		public:
			virtual void CustomizeHeader(TSharedRef<IPropertyHandle> PropertyHandle, FDetailWidgetRow& HeaderRow, IPropertyTypeCustomizationUtils& CustomizationUtils) override
			{
				const TSharedPtr<IPropertyHandle> ValueHandle = PropertyHandle->GetChildHandle(GET_MEMBER_NAME_CHECKED(FFrameNumber, Value));
				HeaderRow
				.NameContent()
				[
					PropertyHandle->CreatePropertyNameWidget()
				]
				.ValueContent()
				[
					ValueHandle.IsValid() ? ValueHandle->CreatePropertyValueWidget() : PropertyHandle->CreatePropertyValueWidget()
				];
			}

			virtual void CustomizeChildren(TSharedRef<IPropertyHandle> PropertyHandle, IDetailChildrenBuilder& ChildBuilder, IPropertyTypeCustomizationUtils& CustomizationUtils) override
			{
			}
		};

		/** One entry of an import preview, with the entries under it. */
		struct FPreviewItem
		{
			FUSDAnimMatchEntry Entry;

			/** Character entries: where the character goes and how it got there. */
			TOptional<FUSDAnimCharacterMatch> Character;

			TArray<TSharedPtr<FPreviewItem>> Children;
		};

		/** A binding a file character can be imported onto; an invalid binding leaves the character out. */
		struct FTargetOption
		{
			FGuid Binding;
			FText Name;
		};

		DECLARE_DELEGATE_TwoParams(FOnTargetChosen, int32 /* FileCharacterIndex */, const FGuid& /* Binding */);

		/** Don't Import, then every character binding of the sequence by name, with its actor label when that differs. */
		TArray<TSharedPtr<FTargetOption>> MakeTargetOptions(ULevelSequence* Sequence)
		{
			TArray<TSharedPtr<FTargetOption>> Options;
			Options.Add(MakeShared<FTargetOption>(FTargetOption{ FGuid(), LOCTEXT("DontImport", "Don't Import") }));
			UMovieScene* MovieScene = Sequence ? Sequence->GetMovieScene() : nullptr;
			if (!MovieScene)
			{
				return Options;
			}
			const TSharedPtr<ISequencer> Sequencer = ULevelSequenceEditorBlueprintLibrary::GetCurrentSequencer();
			const bool bSequencerOnSequence = Sequencer.IsValid() && Sequencer->GetFocusedMovieSceneSequence() == Sequence;
			TArray<TSharedPtr<FTargetOption>> Bindings;
			for (const FMovieSceneBinding& Binding : static_cast<const UMovieScene*>(MovieScene)->GetBindings())
			{
				const FGuid BindingGuid = Binding.GetObjectGuid();
				if (FindCharacterRootBinding(*MovieScene, BindingGuid) != BindingGuid)
				{
					continue;
				}
				FString Name = MovieScene->GetObjectDisplayName(BindingGuid).ToString();
				if (bSequencerOnSequence)
				{
					const TArrayView<TWeakObjectPtr<>> Objects = Sequencer->FindObjectsInCurrentSequence(BindingGuid);
					const AActor* Actor = Objects.IsEmpty() ? nullptr : Cast<AActor>(Objects[0].Get());
					if (Actor && Actor->GetActorLabel() != Name)
					{
						Name = FString::Printf(TEXT("%s (%s)"), *Name, *Actor->GetActorLabel());
					}
				}
				Bindings.Add(MakeShared<FTargetOption>(FTargetOption{ BindingGuid, FText::FromString(Name) }));
			}
			Bindings.Sort([](const TSharedPtr<FTargetOption>& First, const TSharedPtr<FTargetOption>& Second)
			{
				return First->Name.CompareTo(Second->Name) < 0;
			});
			Options.Append(Bindings);
			return Options;
		}

		/** Puts each entry under the closest earlier entry that's less deep. */
		TArray<TSharedPtr<FPreviewItem>> BuildPreviewTree(const TArray<FUSDAnimMatchEntry>& Entries)
		{
			TArray<TSharedPtr<FPreviewItem>> Roots;
			TArray<TSharedPtr<FPreviewItem>> LastAtDepth;
			for (const FUSDAnimMatchEntry& Entry : Entries)
			{
				const TSharedRef<FPreviewItem> Item = MakeShared<FPreviewItem>();
				Item->Entry = Entry;
				const int32 Depth = FMath::Max(0, Entry.Depth);
				TSharedPtr<FPreviewItem> Parent;
				for (int32 ParentDepth = FMath::Min(Depth, LastAtDepth.Num()) - 1; ParentDepth >= 0 && !Parent.IsValid(); --ParentDepth)
				{
					Parent = LastAtDepth[ParentDepth];
				}
				if (Parent.IsValid())
				{
					Parent->Children.Add(Item);
				}
				else
				{
					Roots.Add(Item);
				}
				LastAtDepth.SetNum(Depth + 1);
				LastAtDepth[Depth] = Item;
			}
			return Roots;
		}

		TSharedRef<SWidget> MakeInfoGrid(const FInfoRows& Rows)
		{
			const TSharedRef<SGridPanel> Grid = SNew(SGridPanel).FillColumn(1, 1.0f);
			for (int32 Row = 0; Row < Rows.Num(); ++Row)
			{
				Grid->AddSlot(0, Row)
				.Padding(FMargin(0.0f, 2.0f, 12.0f, 2.0f))
				[
					SNew(STextBlock)
					.Text(Rows[Row].Label)
					.Visibility(Rows[Row].Visibility)
					.ColorAndOpacity(FSlateColor::UseSubduedForeground())
				];
				Grid->AddSlot(1, Row)
				.Padding(FMargin(0.0f, 2.0f))
				[
					SNew(STextBlock)
					.Text(Rows[Row].Value)
					.Visibility(Rows[Row].Visibility)
					.AutoWrapText(true)
				];
			}
			return Grid;
		}

		class SPreviewRow : public SMultiColumnTableRow<TSharedPtr<FPreviewItem>>
		{
		public:
			SLATE_BEGIN_ARGS(SPreviewRow)
				: _TargetOptions(nullptr)
				{}
				/** The bindings a character row offers as its target. */
				SLATE_ARGUMENT(const TArray<TSharedPtr<FTargetOption>>*, TargetOptions)
				SLATE_EVENT(FOnTargetChosen, OnTargetChosen)
			SLATE_END_ARGS()

			void Construct(const FArguments& InArgs, const TSharedRef<STableViewBase>& OwnerTable, const TSharedRef<FPreviewItem>& InItem)
			{
				Item = InItem;
				TargetOptions = InArgs._TargetOptions;
				OnTargetChosen = InArgs._OnTargetChosen;
				FSuperRowType::Construct(FTableRowArgs(), OwnerTable);
			}

			virtual TSharedRef<SWidget> GenerateWidgetForColumn(const FName& ColumnName) override
			{
				const FUSDAnimMatchEntry& Entry = Item->Entry;
				if (ColumnName == ItemColumnName)
				{
					return SNew(SHorizontalBox)
						+ SHorizontalBox::Slot()
						.AutoWidth()
						[
							SNew(SExpanderArrow, SharedThis(this))
						]
						+ SHorizontalBox::Slot()
						.FillWidth(1.0f)
						.VAlign(VAlign_Center)
						[
							SNew(STextBlock)
							.Text(FText::FromString(Entry.Label))
							.ToolTipText(FText::FromString(Entry.Label))
						];
				}
				if (ColumnName == StatusColumnName)
				{
					return SNew(STextBlock)
						.Text(GetStatusText(Entry.Status))
						.ColorAndOpacity(GetStatusColor(Entry.Status));
				}
				if (Item->Character.IsSet() && TargetOptions)
				{
					return MakeTargetPicker(Item->Character.GetValue());
				}
				return SNew(STextBlock)
					.Text(FText::FromString(Entry.Detail))
					.ToolTipText(FText::FromString(Entry.Detail));
			}

		private:
			/** The character's target in a drop-down of the bindings, then how it got that target. */
			TSharedRef<SWidget> MakeTargetPicker(const FUSDAnimCharacterMatch& Character)
			{
				const FText PairingText = GetPairingText(Character);
				return SNew(SHorizontalBox)
					+ SHorizontalBox::Slot()
					.AutoWidth()
					.Padding(0.0f, 1.0f, 6.0f, 1.0f)
					[
						SNew(SComboBox<TSharedPtr<FTargetOption>>)
						.OptionsSource(TargetOptions)
						.OnGenerateWidget_Lambda([](TSharedPtr<FTargetOption> Option) -> TSharedRef<SWidget>
						{
							return SNew(STextBlock).Text(Option->Name);
						})
						.OnSelectionChanged(this, &SPreviewRow::HandleTargetSelected)
						[
							SNew(STextBlock)
							.Text(GetTargetText(Character))
						]
					]
					+ SHorizontalBox::Slot()
					.FillWidth(1.0f)
					.VAlign(VAlign_Center)
					[
						SNew(STextBlock)
						.Text(PairingText)
						.ToolTipText(PairingText)
					];
			}

			FText GetTargetText(const FUSDAnimCharacterMatch& Character) const
			{
				if (!Character.TargetBinding.IsValid())
				{
					return Character.bChosenTarget ? LOCTEXT("DontImport", "Don't Import") : LOCTEXT("NotPaired", "Not Paired");
				}
				for (const TSharedPtr<FTargetOption>& Option : *TargetOptions)
				{
					if (Option->Binding == Character.TargetBinding)
					{
						return Option->Name;
					}
				}
				return FText::FromString(Character.TargetName);
			}

			static FText GetPairingText(const FUSDAnimCharacterMatch& Character)
			{
				if (Character.TargetBinding.IsValid() && !Character.bChosenTarget)
				{
					return FText::Format(LOCTEXT("PairedBy", "paired by {0}"), FText::FromString(Character.MatchedBy));
				}
				return FText::FromString(Character.MatchedBy);
			}

			void HandleTargetSelected(TSharedPtr<FTargetOption> Option, ESelectInfo::Type SelectInfo)
			{
				if (Option.IsValid() && Item->Character.IsSet() && SelectInfo != ESelectInfo::OnNavigation)
				{
					OnTargetChosen.ExecuteIfBound(Item->Character->FileCharacterIndex, Option->Binding);
				}
			}

			TSharedPtr<FPreviewItem> Item;
			const TArray<TSharedPtr<FTargetOption>>* TargetOptions = nullptr;
			FOnTargetChosen OnTargetChosen;
		};

		/** What an import will do: each character, component, track, section and control with its status, then the messages. */
		class SImportPreview : public SCompoundWidget
		{
		public:
			SLATE_BEGIN_ARGS(SImportPreview) {}
				/** The bindings each character row offers as its target. */
				SLATE_ARGUMENT(TArray<TSharedPtr<FTargetOption>>, TargetOptions)
				SLATE_EVENT(FOnTargetChosen, OnTargetChosen)
			SLATE_END_ARGS()

			void Construct(const FArguments& InArgs)
			{
				TargetOptions = InArgs._TargetOptions;
				OnTargetChosen = InArgs._OnTargetChosen;
				ChildSlot
				[
					SNew(SVerticalBox)
					+ SVerticalBox::Slot()
					.FillHeight(1.0f)
					[
						SAssignNew(TreeView, STreeView<TSharedPtr<FPreviewItem>>)
						.TreeItemsSource(&Roots)
						.OnGenerateRow(this, &SImportPreview::GenerateRow)
						.OnGetChildren(this, &SImportPreview::GetItemChildren)
						.SelectionMode(ESelectionMode::Single)
						.HeaderRow
						(
							SNew(SHeaderRow)
							+ SHeaderRow::Column(ItemColumnName)
							.DefaultLabel(LOCTEXT("ItemColumn", "Item"))
							.FillWidth(0.4f)
							+ SHeaderRow::Column(StatusColumnName)
							.DefaultLabel(LOCTEXT("StatusColumn", "Status"))
							.FillWidth(0.15f)
							+ SHeaderRow::Column(DetailColumnName)
							.DefaultLabel(LOCTEXT("DetailColumn", "Detail"))
							.FillWidth(0.45f)
						)
					]
					+ SVerticalBox::Slot()
					.AutoHeight()
					.Padding(0.0f, 4.0f, 0.0f, 0.0f)
					[
						SAssignNew(MessageArea, SExpandableArea)
						.InitiallyCollapsed(true)
						.AreaTitle(this, &SImportPreview::GetMessagesTitle)
						.BodyContent()
						[
							SNew(SBox)
							.MaxDesiredHeight(160.0f)
							[
								SAssignNew(MessageList, SScrollBox)
							]
						]
					]
				];
			}

			void SetResult(const FUSDAnimResult& Result)
			{
				bSucceeded = Result.bSuccess;
				NumErrors = Result.Messages.Errors.Num();
				NumWarnings = Result.Messages.Warnings.Num();
				MessageList->ClearChildren();
				AddMessages(Result.Messages.Errors, FStyleColors::Error);
				AddMessages(Result.Messages.Warnings, FStyleColors::Warning);
				AddMessages(Result.Messages.Infos, FSlateColor::UseSubduedForeground());
				if (NumErrors > 0)
				{
					MessageArea->SetExpanded(true);
				}

				Roots = BuildPreviewTree(Result.Match.Entries);
				for (const TSharedPtr<FPreviewItem>& Root : Roots)
				{
					const int32 FileCharacterIndex = Root->Entry.FileCharacterIndex;
					const FUSDAnimCharacterMatch* Character = Result.Match.Characters.FindByPredicate([FileCharacterIndex](const FUSDAnimCharacterMatch& Match)
					{
						return Match.FileCharacterIndex == FileCharacterIndex;
					});
					if (FileCharacterIndex != INDEX_NONE && Character)
					{
						Root->Character = *Character;
					}
				}
				TreeView->RequestTreeRefresh();
				for (const TSharedPtr<FPreviewItem>& Root : Roots)
				{
					ExpandAbove(Root, 3);
				}
			}

			bool CanImport() const
			{
				return bSucceeded;
			}

		private:
			TSharedRef<ITableRow> GenerateRow(TSharedPtr<FPreviewItem> InItem, const TSharedRef<STableViewBase>& OwnerTable)
			{
				return SNew(SPreviewRow, OwnerTable, InItem.ToSharedRef())
					.TargetOptions(&TargetOptions)
					.OnTargetChosen(OnTargetChosen);
			}

			void GetItemChildren(TSharedPtr<FPreviewItem> InItem, TArray<TSharedPtr<FPreviewItem>>& OutChildren)
			{
				OutChildren = InItem->Children;
			}

			/** Expands the entries less deep than Depth, so the sections show and their controls don't. */
			void ExpandAbove(const TSharedPtr<FPreviewItem>& InItem, int32 Depth)
			{
				if (InItem->Entry.Depth >= Depth || InItem->Children.IsEmpty())
				{
					return;
				}
				TreeView->SetItemExpansion(InItem, true);
				for (const TSharedPtr<FPreviewItem>& Child : InItem->Children)
				{
					ExpandAbove(Child, Depth);
				}
			}

			void AddMessages(const TArray<FString>& Messages, const FSlateColor& Color)
			{
				for (const FString& Message : Messages)
				{
					MessageList->AddSlot()
					.Padding(2.0f)
					[
						SNew(STextBlock)
						.Text(FText::FromString(Message))
						.ColorAndOpacity(Color)
						.AutoWrapText(true)
					];
				}
			}

			FText GetMessagesTitle() const
			{
				return FText::Format(LOCTEXT("MessagesTitle", "Messages: {0} errors, {1} warnings"), NumErrors, NumWarnings);
			}

			TArray<TSharedPtr<FPreviewItem>> Roots;
			TArray<TSharedPtr<FTargetOption>> TargetOptions;
			FOnTargetChosen OnTargetChosen;
			TSharedPtr<STreeView<TSharedPtr<FPreviewItem>>> TreeView;
			TSharedPtr<SExpandableArea> MessageArea;
			TSharedPtr<SScrollBox> MessageList;
			int32 NumErrors = 0;
			int32 NumWarnings = 0;
			bool bSucceeded = false;
		};

		struct FDialogContent
		{
			FText Title;
			FVector2f ClientSize = FVector2f(560.0f, 600.0f);

			/** The settings object the details view edits in place. */
			UObject* Settings = nullptr;

			/** Names the details view, which remembers its expanded categories by it. */
			FName ViewIdentifier;

			FText AcceptText;
			FInfoRows InfoRows;

			/** Shown left of the settings. */
			TSharedPtr<SWidget> SidePane;

			/** Shown under the settings. */
			TSharedPtr<SWidget> SettingsFooter;

			TAttribute<bool> CanAccept = true;
			FSimpleDelegate OnSettingsChanged;

			/** Puts the settings back to their defaults, for the Reset to Default button. */
			FSimpleDelegate OnResetToDefault;
		};

		/** Info rows and a Reset to Default button, an optional side pane, the settings, and accept and cancel buttons. */
		class SOptionsDialog : public SCompoundWidget
		{
		public:
			SLATE_BEGIN_ARGS(SOptionsDialog) {}
				SLATE_ARGUMENT(TSharedPtr<SWindow>, Window)
			SLATE_END_ARGS()

			void Construct(const FArguments& InArgs, const FDialogContent& Content)
			{
				Window = InArgs._Window;
				Settings = Content.Settings;
				OnSettingsChanged = Content.OnSettingsChanged;
				OnResetToDefault = Content.OnResetToDefault;

				FPropertyEditorModule& PropertyEditor = FModuleManager::LoadModuleChecked<FPropertyEditorModule>("PropertyEditor");
				FDetailsViewArgs DetailsViewArgs;
				DetailsViewArgs.bShowOptions = false;
				DetailsViewArgs.bAllowSearch = false;
				DetailsViewArgs.bShowPropertyMatrixButton = false;
				DetailsViewArgs.bUpdatesFromSelection = false;
				DetailsViewArgs.bLockable = false;
				DetailsViewArgs.NameAreaSettings = FDetailsViewArgs::HideNameArea;
				DetailsViewArgs.ViewIdentifier = Content.ViewIdentifier;
				DetailsView = PropertyEditor.CreateDetailView(DetailsViewArgs);
				DetailsView->RegisterInstancedCustomPropertyTypeLayout("FrameNumber", FOnGetPropertyTypeCustomizationInstance::CreateLambda([]() -> TSharedRef<IPropertyTypeCustomization>
				{
					return MakeShared<FFrameNumberCustomization>();
				}));
				DetailsView->SetObject(Content.Settings);
				DetailsView->OnFinishedChangingProperties().AddSP(this, &SOptionsDialog::HandleSettingsChanged);

				TSharedRef<SWidget> Body = DetailsView.ToSharedRef();
				if (Content.SettingsFooter.IsValid())
				{
					Body = SNew(SVerticalBox)
						+ SVerticalBox::Slot()
						.FillHeight(1.0f)
						[
							DetailsView.ToSharedRef()
						]
						+ SVerticalBox::Slot()
						.AutoHeight()
						.Padding(0.0f, 6.0f, 0.0f, 0.0f)
						[
							Content.SettingsFooter.ToSharedRef()
						];
				}
				if (Content.SidePane.IsValid())
				{
					const TSharedRef<SWidget> SettingsColumn = Body;
					Body = SNew(SSplitter)
						.Orientation(Orient_Horizontal)
						+ SSplitter::Slot()
						.Value(0.6f)
						[
							Content.SidePane.ToSharedRef()
						]
						+ SSplitter::Slot()
						.Value(0.4f)
						[
							SettingsColumn
						];
				}

				ChildSlot
				[
					SNew(SBorder)
					.Padding(FMargin(10.0f, 6.0f))
					.BorderImage(FAppStyle::GetBrush("ToolPanel.DarkGroupBorder"))
					[
						SNew(SVerticalBox)
						+ SVerticalBox::Slot()
						.AutoHeight()
						.Padding(0.0f, 0.0f, 0.0f, 6.0f)
						[
							SNew(SHorizontalBox)
							+ SHorizontalBox::Slot()
							.FillWidth(1.0f)
							[
								MakeInfoGrid(Content.InfoRows)
							]
							+ SHorizontalBox::Slot()
							.AutoWidth()
							.VAlign(VAlign_Top)
							.Padding(8.0f, 0.0f, 0.0f, 0.0f)
							[
								SNew(SButton)
								.Text(LOCTEXT("ResetToDefault", "Reset to Default"))
								.Visibility(OnResetToDefault.IsBound() ? EVisibility::Visible : EVisibility::Collapsed)
								.OnClicked(this, &SOptionsDialog::ResetToDefault)
							]
						]
						+ SVerticalBox::Slot()
						.FillHeight(1.0f)
						[
							Body
						]
						+ SVerticalBox::Slot()
						.AutoHeight()
						.HAlign(HAlign_Right)
						.Padding(0.0f, 8.0f, 0.0f, 2.0f)
						[
							SNew(SUniformGridPanel)
							.SlotPadding(2.0f)
							+ SUniformGridPanel::Slot(0, 0)
							[
								SNew(SButton)
								.HAlign(HAlign_Center)
								.Text(Content.AcceptText)
								.IsEnabled(Content.CanAccept)
								.OnClicked(this, &SOptionsDialog::Close, true)
							]
							+ SUniformGridPanel::Slot(1, 0)
							[
								SNew(SButton)
								.HAlign(HAlign_Center)
								.Text(LOCTEXT("Cancel", "Cancel"))
								.OnClicked(this, &SOptionsDialog::Close, false)
							]
						]
					]
				];
			}

			virtual bool SupportsKeyboardFocus() const override
			{
				return true;
			}

			virtual FReply OnKeyDown(const FGeometry& MyGeometry, const FKeyEvent& InKeyEvent) override
			{
				if (InKeyEvent.GetKey() == EKeys::Escape)
				{
					return Close(false);
				}
				return FReply::Unhandled();
			}

			bool IsAccepted() const
			{
				return bAccepted;
			}

		private:
			FReply Close(bool bAccept)
			{
				bAccepted = bAccept;
				if (const TSharedPtr<SWindow> PinnedWindow = Window.Pin())
				{
					PinnedWindow->RequestDestroyWindow();
				}
				return FReply::Handled();
			}

			FReply ResetToDefault()
			{
				OnResetToDefault.ExecuteIfBound();
				// Rebuilds the rows so they show the reset values
				DetailsView->SetObject(Settings.Get(), true);
				OnSettingsChanged.ExecuteIfBound();
				return FReply::Handled();
			}

			void HandleSettingsChanged(const FPropertyChangedEvent& Event)
			{
				OnSettingsChanged.ExecuteIfBound();
			}

			TWeakPtr<SWindow> Window;
			TSharedPtr<IDetailsView> DetailsView;
			TWeakObjectPtr<UObject> Settings;
			FSimpleDelegate OnSettingsChanged;
			FSimpleDelegate OnResetToDefault;
			bool bAccepted = false;
		};

		/** Shows the dialog over the active window and waits for it to close; returns whether the user accepted. */
		bool RunModal(const FDialogContent& Content)
		{
			const TSharedRef<SWindow> Window = SNew(SWindow)
				.Title(Content.Title)
				.SizingRule(ESizingRule::UserSized)
				.ClientSize(Content.ClientSize)
				.SupportsMinimize(false)
				.SupportsMaximize(false);
			const TSharedRef<SOptionsDialog> Dialog = SNew(SOptionsDialog, Content).Window(Window);
			Window->SetContent(Dialog);
			Window->SetWidgetToFocusOnActivate(Dialog);
			FSlateApplication::Get().AddModalWindow(Window, FSlateApplication::Get().FindBestParentWindowForDialogs(nullptr));
			return Dialog->IsAccepted();
		}

		FString DescribeCharacter(const FUSDAnimCharacter& Character)
		{
			if (Character.ActorLabel.IsEmpty() || Character.ActorLabel == Character.BindingName)
			{
				return Character.BindingName;
			}
			return FString::Printf(TEXT("%s (%s)"), *Character.BindingName, *Character.ActorLabel);
		}

		/** Shows the errors and warnings of a map file load or save as a notification. */
		void NotifyMapFile(const FText& Title, const FUSDAnimMessages& Messages)
		{
			TArray<FString> Lines = Messages.Errors;
			Lines.Append(Messages.Warnings);
			FNotificationInfo Info(Title);
			Info.SubText = FText::FromString(FString::Join(Lines, TEXT("\n")));
			Info.ExpireDuration = Messages.HasErrors() ? 10.f : 5.f;
			if (const TSharedPtr<SNotificationItem> Notification = FSlateNotificationManager::Get().AddNotification(Info))
			{
				Notification->SetCompletionState(Messages.HasErrors() ? SNotificationItem::CS_Fail : SNotificationItem::CS_None);
			}
		}

		/** The session's control name map in a details view, with Load Map..., Save Map... and Clear. */
		class SControlNameMapArea : public SCompoundWidget
		{
		public:
			SLATE_BEGIN_ARGS(SControlNameMapArea) {}
				/** Runs after every change to the map. */
				SLATE_EVENT(FSimpleDelegate, OnChanged)
			SLATE_END_ARGS()

			void Construct(const FArguments& InArgs)
			{
				OnChanged = InArgs._OnChanged;
				FPropertyEditorModule& PropertyEditor = FModuleManager::LoadModuleChecked<FPropertyEditorModule>("PropertyEditor");
				FDetailsViewArgs DetailsViewArgs;
				DetailsViewArgs.bShowOptions = false;
				DetailsViewArgs.bAllowSearch = false;
				DetailsViewArgs.bShowPropertyMatrixButton = false;
				DetailsViewArgs.bUpdatesFromSelection = false;
				DetailsViewArgs.bLockable = false;
				DetailsViewArgs.NameAreaSettings = FDetailsViewArgs::HideNameArea;
				DetailsViewArgs.ViewIdentifier = "USD Animation Control Name Map";
				DetailsView = PropertyEditor.CreateDetailView(DetailsViewArgs);
				DetailsView->SetObject(GetMutableDefault<USequencerAnimUSDControlNameMap>());
				DetailsView->OnFinishedChangingProperties().AddSP(this, &SControlNameMapArea::HandleMapChanged);

				ChildSlot
				[
					SNew(SVerticalBox)
					+ SVerticalBox::Slot()
					.AutoHeight()
					[
						DetailsView.ToSharedRef()
					]
					+ SVerticalBox::Slot()
					.AutoHeight()
					.HAlign(HAlign_Right)
					.Padding(0.0f, 4.0f, 0.0f, 0.0f)
					[
						SNew(SHorizontalBox)
						+ SHorizontalBox::Slot()
						.AutoWidth()
						.Padding(2.0f, 0.0f)
						[
							SNew(SButton)
							.Text(LOCTEXT("LoadMap", "Load Map..."))
							.ToolTipText(LOCTEXT("LoadMapTooltip", "Replace the control name map with a map file's"))
							.OnClicked(this, &SControlNameMapArea::LoadMap)
						]
						+ SHorizontalBox::Slot()
						.AutoWidth()
						.Padding(2.0f, 0.0f)
						[
							SNew(SButton)
							.Text(LOCTEXT("SaveMap", "Save Map..."))
							.ToolTipText(LOCTEXT("SaveMapTooltip", "Save the control name map to a map file"))
							.OnClicked(this, &SControlNameMapArea::SaveMap)
						]
						+ SHorizontalBox::Slot()
						.AutoWidth()
						.Padding(2.0f, 0.0f)
						[
							SNew(SButton)
							.Text(LOCTEXT("ClearMap", "Clear"))
							.ToolTipText(LOCTEXT("ClearMapTooltip", "Remove every entry of the control name map"))
							.OnClicked(this, &SControlNameMapArea::ClearMap)
						]
					]
				];
			}

		private:
			static constexpr const TCHAR* MapFileTypes = TEXT("Control name map (*.json)|*.json");

			void HandleMapChanged(const FPropertyChangedEvent& Event)
			{
				OnChanged.ExecuteIfBound();
			}

			/** Shows the map's current entries and reports the change. */
			void Refresh()
			{
				DetailsView->SetObject(GetMutableDefault<USequencerAnimUSDControlNameMap>(), true);
				OnChanged.ExecuteIfBound();
			}

			FReply LoadMap()
			{
				IDesktopPlatform* DesktopPlatform = FDesktopPlatformModule::Get();
				TArray<FString> FileNames;
				const bool bPicked = DesktopPlatform && DesktopPlatform->OpenFileDialog(
					FSlateApplication::Get().FindBestParentWindowHandleForDialogs(AsShared()),
					LOCTEXT("LoadMapTitle", "Load Control Name Map").ToString(),
					FEditorDirectories::Get().GetLastDirectory(ELastDirectory::GENERIC_OPEN),
					FString(),
					MapFileTypes,
					EFileDialogFlags::None,
					FileNames);
				if (!bPicked || FileNames.IsEmpty())
				{
					return FReply::Handled();
				}
				const FString FilePath = FPaths::ConvertRelativePathToFull(FileNames[0]);
				FEditorDirectories::Get().SetLastDirectory(ELastDirectory::GENERIC_OPEN, FPaths::GetPath(FilePath));
				TMap<FName, FName> Entries;
				FUSDAnimMessages Messages;
				if (ReadControlNameMap(FilePath, Entries, Messages))
				{
					USequencerAnimUSDControlNameMap* Map = GetMutableDefault<USequencerAnimUSDControlNameMap>();
					Map->Entries = MoveTemp(Entries);
					Map->SourceFile = FilePath;
					Refresh();
				}
				if (Messages.HasErrors() || !Messages.Warnings.IsEmpty())
				{
					NotifyMapFile(FText::Format(LOCTEXT("LoadMapMessages", "Loading {0}"), FText::FromString(FPaths::GetCleanFilename(FilePath))), Messages);
				}
				return FReply::Handled();
			}

			FReply SaveMap()
			{
				IDesktopPlatform* DesktopPlatform = FDesktopPlatformModule::Get();
				USequencerAnimUSDControlNameMap* Map = GetMutableDefault<USequencerAnimUSDControlNameMap>();
				TArray<FString> FileNames;
				const bool bPicked = DesktopPlatform && DesktopPlatform->SaveFileDialog(
					FSlateApplication::Get().FindBestParentWindowHandleForDialogs(AsShared()),
					LOCTEXT("SaveMapTitle", "Save Control Name Map").ToString(),
					Map->SourceFile.IsEmpty() ? FEditorDirectories::Get().GetLastDirectory(ELastDirectory::GENERIC_OPEN) : FPaths::GetPath(Map->SourceFile),
					Map->SourceFile.IsEmpty() ? FString(TEXT("ControlNameMap.json")) : FPaths::GetCleanFilename(Map->SourceFile),
					MapFileTypes,
					EFileDialogFlags::None,
					FileNames);
				if (!bPicked || FileNames.IsEmpty())
				{
					return FReply::Handled();
				}
				const FString FilePath = FPaths::ConvertRelativePathToFull(FileNames[0]);
				FEditorDirectories::Get().SetLastDirectory(ELastDirectory::GENERIC_OPEN, FPaths::GetPath(FilePath));
				FUSDAnimMessages Messages;
				if (WriteControlNameMap(FilePath, Map->Entries, Messages))
				{
					Map->SourceFile = FilePath;
					Refresh();
				}
				else
				{
					NotifyMapFile(FText::Format(LOCTEXT("SaveMapMessages", "Saving {0}"), FText::FromString(FPaths::GetCleanFilename(FilePath))), Messages);
				}
				return FReply::Handled();
			}

			FReply ClearMap()
			{
				USequencerAnimUSDControlNameMap* Map = GetMutableDefault<USequencerAnimUSDControlNameMap>();
				Map->Entries.Empty();
				Map->SourceFile.Empty();
				Refresh();
				return FReply::Handled();
			}

			TSharedPtr<IDetailsView> DetailsView;
			FSimpleDelegate OnChanged;
		};

		/** "12 entries, hand_swap.json" for the session's control name map. */
		FText GetControlNameMapText()
		{
			const USequencerAnimUSDControlNameMap* Map = GetDefault<USequencerAnimUSDControlNameMap>();
			if (Map->SourceFile.IsEmpty())
			{
				return FText::Format(LOCTEXT("ControlMapEntries", "{0} entries"), NumberText(Map->Entries.Num()));
			}
			return FText::Format(LOCTEXT("ControlMapEntriesFromFile", "{0} entries, {1}"), NumberText(Map->Entries.Num()),
				FText::FromString(FPaths::GetCleanFilename(Map->SourceFile)));
		}
	}

	bool ShowExportDialog(const FExportDialogInfo& Info, USequencerAnimUSDExportSettings& Settings)
	{
		using namespace DialogsPrivate;

		// A custom range starts out as the playback range
		const FSimpleDelegate UsePlaybackRange = FSimpleDelegate::CreateLambda([&Info, &Settings]()
		{
			if (!Settings.Options.bUseCustomFrameRange)
			{
				Settings.Options.StartFrame = Info.PlaybackStart;
				Settings.Options.EndFrame = Info.PlaybackEnd;
			}
		});
		UsePlaybackRange.Execute();

		FDialogContent Content;
		Content.Title = LOCTEXT("ExportTitle", "USD Animation Export Options");
		Content.Settings = &Settings;
		Content.ViewIdentifier = "Export USD Animation";
		Content.AcceptText = LOCTEXT("ExportButton", "Export");
		Content.InfoRows.Emplace(LOCTEXT("FileLabel", "File"), FText::FromString(Info.FilePath));
		Content.InfoRows.Emplace(LOCTEXT("SequenceLabel", "Sequence"), FText::FromString(Info.SequenceName));
		Content.InfoRows.Emplace(LOCTEXT("CharactersLabel", "Characters"), FText::FromString(FString::Join(Info.CharacterNames, TEXT(", "))));
		Content.InfoRows.Emplace(LOCTEXT("PlaybackRangeLabel", "Playback Range"), FText::Format(LOCTEXT("FrameRangeFormat", "frames {0} to {1} at {2}"),
			NumberText(Info.PlaybackStart.Value), NumberText(Info.PlaybackEnd.Value), Info.DisplayRate.ToPrettyText()));
		Content.OnResetToDefault = FSimpleDelegate::CreateLambda([&Settings, UsePlaybackRange]()
		{
			Settings.ResetToDefault();
			UsePlaybackRange.Execute();
		});
		return RunModal(Content);
	}

	bool ShowImportDialog(const FString& FilePath, const FUSDAnimFile& File, FImportRequest& Request, USequencerAnimUSDImportSettings& Settings)
	{
		using namespace DialogsPrivate;

		const FUSDAnimHeader& Header = File.Header;
		const UMovieScene* MovieScene = Request.Sequence ? Request.Sequence->GetMovieScene() : nullptr;
		// The file's export start puts the keys back on the frames they were exported from
		const FFrameNumber ExportStartFrame = MovieScene
			? FFrameRate::TransformTime(FFrameTime(Header.ExportStart), Header.TickResolution, MovieScene->GetDisplayRate()).RoundToFrame()
			: Settings.Options.SpecifiedFrame;
		Settings.Options.SpecifiedFrame = ExportStartFrame;

		// The source range starts as the file's export range, in its display frames, and the fit end where that range ends unscaled
		const FFrameNumber FileStartFrame = FFrameRate::TransformTime(FFrameTime(Header.ExportStart), Header.TickResolution, Header.DisplayRate).RoundToFrame();
		const FFrameNumber FileEndFrame = FFrameRate::TransformTime(FFrameTime(Header.ExportEnd), Header.TickResolution, Header.DisplayRate).RoundToFrame();
		const ULevelSequence* Sequence = Request.Sequence;
		const FSimpleDelegate SetRangeDefaults = FSimpleDelegate::CreateLambda([&Settings, &Header, MovieScene, Sequence, FileStartFrame, FileEndFrame]()
		{
			Settings.Options.SourceStartFrame = FileStartFrame;
			Settings.Options.SourceEndFrame = FileEndFrame;
			if (!MovieScene)
			{
				return;
			}
			const FFrameRate DisplayRate = MovieScene->GetDisplayRate();
			FFrameNumber ImportFrame = Settings.Options.SpecifiedFrame;
			if (Settings.Options.ImportTime == EUSDAnimImportTime::CurrentFrame)
			{
				const TSharedPtr<ISequencer> Sequencer = ULevelSequenceEditorBlueprintLibrary::GetCurrentSequencer();
				if (Sequencer.IsValid() && Sequencer->GetFocusedMovieSceneSequence() == Sequence)
				{
					ImportFrame = Sequencer->GetLocalTime().ConvertTo(DisplayRate).FloorToFrame();
				}
			}
			else if (Settings.Options.ImportTime == EUSDAnimImportTime::SelectionRange)
			{
				const TRange<FFrameNumber> Selection = MovieScene->GetSelectionRange();
				if (!Selection.IsEmpty() && Selection.HasLowerBound())
				{
					ImportFrame = FFrameRate::TransformTime(FFrameTime(Selection.GetLowerBoundValue()), MovieScene->GetTickResolution(), DisplayRate).RoundToFrame();
				}
			}
			Settings.Options.FitEndFrame = ImportFrame + FFrameRate::TransformTime(FFrameTime(FileEndFrame - FileStartFrame), Header.DisplayRate, DisplayRate).RoundToFrame();
		});
		SetRangeDefaults.Execute();

		FSimpleDelegate RefreshPreview;
		const TSharedRef<SImportPreview> Preview = SNew(SImportPreview)
			.TargetOptions(MakeTargetOptions(Request.Sequence))
			.OnTargetChosen_Lambda([&Request, &RefreshPreview](int32 FileCharacterIndex, const FGuid& Binding)
			{
				// Another character that had the binding goes back to automatic pairing
				if (Binding.IsValid())
				{
					for (auto It = Request.CharacterTargets.CreateIterator(); It; ++It)
					{
						if (It->Key != FileCharacterIndex && It->Value == Binding)
						{
							It.RemoveCurrent();
						}
					}
				}
				Request.CharacterTargets.Add(FileCharacterIndex, Binding);
				RefreshPreview.ExecuteIfBound();
			});
		const TWeakPtr<SImportPreview> WeakPreview = Preview;
		RefreshPreview = FSimpleDelegate::CreateLambda([WeakPreview, &Settings, &File, &Request]()
		{
			const TSharedPtr<SImportPreview> PinnedPreview = WeakPreview.Pin();
			if (!PinnedPreview.IsValid())
			{
				return;
			}
			FImportRequest PreviewRequest = Request;
			PreviewRequest.Options = Settings.Options;
			PreviewRequest.Options.ControlNameMap = GetDefault<USequencerAnimUSDControlNameMap>()->Entries;
			PreviewRequest.bPreviewOnly = true;
			PinnedPreview->SetResult(ImportFile(PreviewRequest, File));
		});
		RefreshPreview.Execute();

		TArray<FString> Characters;
		for (const FUSDAnimCharacter& Character : File.Characters)
		{
			Characters.Add(DescribeCharacter(Character));
		}
		const int32 StartFrame = FFrameRate::TransformTime(FFrameTime(Header.ExportStart), Header.TickResolution, Header.DisplayRate).RoundToFrame().Value;
		const int32 EndFrame = FFrameRate::TransformTime(FFrameTime(Header.ExportEnd), Header.TickResolution, Header.DisplayRate).RoundToFrame().Value;

		FDialogContent Content;
		Content.Title = LOCTEXT("ImportTitle", "USD Animation Import Options");
		Content.ClientSize = FVector2f(1100.0f, 680.0f);
		Content.Settings = &Settings;
		Content.ViewIdentifier = "Import USD Animation";
		Content.AcceptText = LOCTEXT("ImportButton", "Import");
		Content.InfoRows.Emplace(LOCTEXT("FileLabel", "File"), FText::FromString(FilePath));
		Content.InfoRows.Emplace(LOCTEXT("ExportedFromLabel", "Exported From"), FText::FromString(Header.SequencePath.IsEmpty() ? Header.SequenceName : Header.SequencePath));
		Content.InfoRows.Emplace(LOCTEXT("CharactersLabel", "Characters"), FText::FromString(FString::Join(Characters, TEXT(", "))));
		Content.InfoRows.Emplace(LOCTEXT("ExportRangeLabel", "Export Range"), FText::Format(LOCTEXT("FrameRangeFormat", "frames {0} to {1} at {2}"),
			NumberText(StartFrame), NumberText(EndFrame), Header.DisplayRate.ToPrettyText()));
		Content.InfoRows.Emplace(LOCTEXT("CreatedLabel", "Created"), FText::Format(LOCTEXT("CreatedFormat", "{0} by {1} on {2}"),
			FText::AsDateTime(Header.DateCreated), FText::FromString(Header.User), FText::FromString(Header.Machine)));
		Content.InfoRows.Emplace(LOCTEXT("EngineLabel", "Engine"), FText::Format(LOCTEXT("EngineFormat", "{0}, changelist {1}, format {2}"),
			FText::FromString(Header.EngineVersion), NumberText(Header.EngineChangelist), FText::FromString(Header.FormatVersion)));
		Content.InfoRows.Emplace(LOCTEXT("ControlMapLabel", "Control Map"), TAttribute<FText>::CreateStatic(&GetControlNameMapText),
			TAttribute<EVisibility>::CreateLambda([]()
			{
				return GetDefault<USequencerAnimUSDControlNameMap>()->Entries.IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible;
			}));
		Content.SidePane = Preview;
		Content.SettingsFooter = SNew(SControlNameMapArea).OnChanged(RefreshPreview);
		Content.CanAccept = MakeAttributeSP(Preview, &SImportPreview::CanImport);
		Content.OnSettingsChanged = RefreshPreview;
		Content.OnResetToDefault = FSimpleDelegate::CreateLambda([&Settings, ExportStartFrame, SetRangeDefaults]()
		{
			Settings.ResetToDefault();
			Settings.Options.SpecifiedFrame = ExportStartFrame;
			SetRangeDefaults.Execute();
		});
		return RunModal(Content);
	}
}

#undef LOCTEXT_NAMESPACE
