// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ContentSourceCollectionMenus.h"

#include "Algo/AllOf.h"
#include "Algo/AnyOf.h"
#include "Algo/Count.h"
#include "CollectionManagerModule.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "ContentSources/IContentSource.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Commands/GenericCommands.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "Framework/Notifications/NotificationManager.h"
#include "ICollectionContainer.h"
#include "ICollectionManager.h"
#include "ICollectionSource.h"
#include "ISourceControlModule.h"
#include "ISourceControlProvider.h"
#include "ISourceControlState.h"
#include "Misc/MessageDialog.h"
#include "Styling/AppStyle.h"
#include "Styling/SlateTypes.h"
#include "Widgets/Colors/SColorBlock.h"
#include "Widgets/Colors/SColorPicker.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Notifications/SNotificationList.h"
#include "Widgets/SBoxPanel.h"

#define LOCTEXT_NAMESPACE "NavigableContentView"

namespace TedsContentBrowser::Private::Collections
{
	namespace Local
	{
		bool IsWritable(const FCollectionRef& Collection)
		{
			return Collection.Container && !Collection.Container->IsReadOnly(Collection.Type);
		}

		void SetColor(TConstArrayView<FCollectionRef> Collections, const TOptional<FLinearColor>& Color)
		{
			for (const FCollectionRef& Collection : Collections)
			{
				FText Error;
				if (CanChangeCollection(Collection) && !Collection.Container->SetCollectionColor(Collection.Name, Collection.Type, Color, &Error))
				{
					ShowError(Error);
				}
			}
		}

		void PickColor(const TArray<FCollectionRef>& Collections)
		{
			FColorPickerArgs PickerArgs;
			PickerArgs.bIsModal = true;
			PickerArgs.InitialColor = Collections.IsEmpty() ? FLinearColor::White : GetColor(Collections[0]);
			PickerArgs.OnColorCommitted = FOnLinearColorValueChanged::CreateLambda([Collections](FLinearColor Color)
			{
				SetColor(Collections, Color);
			});
			OpenColorPicker(PickerArgs);
		}

		// Set Color becomes a submenu of the colors already in use once a collection has a color, as in SCollectionView
		void AddSetColorEntry(FMenuBuilder& MenuBuilder, const TArray<FCollectionRef>& Collections)
		{
			const bool bCanChangeColor = Collections.ContainsByPredicate(&CanChangeCollection);
			// The selected collections can belong to several containers
			TArray<FLinearColor> UsedColors;
			TArray<ICollectionContainer*, TInlineAllocator<2>> Containers;
			for (const FCollectionRef& Collection : Collections)
			{
				TArray<FLinearColor> ContainerColors;
				if (Collection.Container && !Containers.Contains(Collection.Container.Get()) && Collection.Container->HasCollectionColors(&ContainerColors))
				{
					for (const FLinearColor& Color : ContainerColors)
					{
						UsedColors.AddUnique(Color);
					}
				}
				Containers.AddUnique(Collection.Container.Get());
			}
			const bool bHasUsedColors = !UsedColors.IsEmpty();
			const FText Label = LOCTEXT("SetColor", "Set Color");
			const FText ToolTip = LOCTEXT("SetCollectionColorTooltip", "Sets the color this collection should appear as.");
			if (!bCanChangeColor || !bHasUsedColors)
			{
				MenuBuilder.AddMenuEntry(
					Label,
					ToolTip,
					FSlateIcon(),
					FUIAction(
						FExecuteAction::CreateLambda([Collections]() { PickColor(Collections); }),
						FCanExecuteAction::CreateLambda([bCanChangeColor]() { return bCanChangeColor; })));
				return;
			}
			MenuBuilder.AddSubMenu(
				Label,
				ToolTip,
				FNewMenuDelegate::CreateLambda([Collections, UsedColors](FMenuBuilder& SubMenu)
				{
					SubMenu.AddMenuEntry(
						LOCTEXT("NewColor", "New Color"),
						LOCTEXT("NewCollectionColorTooltip", "Changes the color this collection should appear as."),
						FSlateIcon(),
						FUIAction(FExecuteAction::CreateLambda([Collections]() { PickColor(Collections); })));
					const bool bHasCustomColor = Collections.ContainsByPredicate([](const FCollectionRef& Collection)
					{
						TOptional<FLinearColor> Color;
						return Collection.Container->GetCollectionColor(Collection.Name, Collection.Type, Color) && Color.IsSet();
					});
					if (bHasCustomColor)
					{
						SubMenu.AddMenuEntry(
							LOCTEXT("ClearColor", "Clear Color"),
							LOCTEXT("ClearCollectionColorTooltip", "Resets the color this collection appears as."),
							FSlateIcon(),
							FUIAction(FExecuteAction::CreateLambda([Collections]() { SetColor(Collections, TOptional<FLinearColor>()); })));
					}
					SubMenu.BeginSection("CollectionUsedColors", LOCTEXT("CustomColorsExistingColors", "Existing Colors"));
					for (const FLinearColor& Color : UsedColors)
					{
						SubMenu.AddWidget(
							SNew(SHorizontalBox)
							+ SHorizontalBox::Slot()
							.AutoWidth()
							.Padding(2.f, 0.f, 0.f, 0.f)
							[
								SNew(SButton)
								.ButtonStyle(FAppStyle::Get(), "Menu.Button")
								.OnClicked_Lambda([Collections, Color]()
								{
									SetColor(Collections, Color);
									FSlateApplication::Get().DismissAllMenus();
									return FReply::Handled();
								})
								[
									SNew(SColorBlock)
									.Color(Color)
									.Size(FVector2D(77.f, 16.f))
								]
							],
							FText::GetEmpty(),
							/*bNoIndent=*/ true);
					}
					SubMenu.EndSection();
				}));
		}

		void AddShareTypeEntries(FMenuBuilder& MenuBuilder, const FCollectionRef& Collection)
		{
			const TOptional<FCollectionNameType> Parent = Collection.Container->GetParentCollection(Collection.Name, Collection.Type);
			TArray<FCollectionNameType> Children;
			Collection.Container->GetChildCollections(Collection.Name, Collection.Type, Children);
			MenuBuilder.BeginSection("CollectionShareType", LOCTEXT("CollectionShareTypeMenuHeading", "Collection Share Type"));
			for (const ECollectionShareType::Type ShareType : { ECollectionShareType::CST_Shared, ECollectionShareType::CST_Private, ECollectionShareType::CST_Local })
			{
				const bool bFitsParentAndChildren = (!Parent.IsSet() || ECollectionShareType::IsValidChildType(Parent->Type, ShareType))
					&& Algo::AllOf(Children, [ShareType](const FCollectionNameType& Child)
					{
						return ECollectionShareType::IsValidChildType(ShareType, Child.Type);
					});
				MenuBuilder.AddMenuEntry(
					ECollectionShareType::ToText(ShareType),
					ECollectionShareType::GetDescription(ShareType),
					FSlateIcon(FAppStyle::GetAppStyleSetName(), ECollectionShareType::GetIconStyleName(ShareType)),
					FUIAction(
						FExecuteAction::CreateLambda([Collection, ShareType]()
						{
							FText Error;
							if (!Collection.Container->RenameCollection(Collection.Name, Collection.Type, Collection.Name, ShareType, &Error))
							{
								ShowError(Error);
							}
						}),
						FCanExecuteAction::CreateLambda([Collection, ShareType, bFitsParentAndChildren]()
						{
							// The file of the old share type goes, so both share types need revision control unless both are local
							return ShareType != Collection.Type && bFitsParentAndChildren && CanUseShareType(*Collection.Container, ShareType)
								&& CanChangeCollection(Collection);
						}),
						FIsActionChecked::CreateLambda([Collection, ShareType]() { return ShareType == Collection.Type; })),
					NAME_None,
					EUserInterfaceActionType::Check);
			}
			MenuBuilder.EndSection();
		}

		void ConfirmAndDestroyCollections(const TArray<FCollectionRef>& Collections)
		{
			const FText Prompt = Collections.Num() == 1
				? FText::Format(LOCTEXT("CollectionDestroyConfirm_Single", "Delete {0}?"), FText::FromName(Collections[0].Name))
				: FText::Format(LOCTEXT("CollectionDestroyConfirm_Multiple", "Delete {0} Collections?"), FText::AsNumber(Collections.Num()));
			if (FMessageDialog::Open(EAppMsgType::YesNo, Prompt) != EAppReturnType::Yes)
			{
				return;
			}
			for (const FCollectionRef& Collection : Collections)
			{
				FText Error;
				if (IsWritable(Collection) && !Collection.Container->DestroyCollection(Collection.Name, Collection.Type, &Error))
				{
					ShowError(Error);
				}
			}
		}

		void AddSaveSearchEntriesOfContainer(
			FMenuBuilder& MenuBuilder,
			const TSharedRef<ICollectionContainer>& Container,
			const FString& Query,
			const FNewCollectionCallback& OnNewCollectionPicked)
		{
			AddNewCollectionEntries(MenuBuilder, Container, ECollectionStorageMode::Dynamic, OnNewCollectionPicked, Query);
			TArray<FCollectionNameType> DynamicCollections = GetShownCollections(*Container);
			DynamicCollections.RemoveAll([&Container](const FCollectionNameType& Collection)
			{
				return !HasStorageMode(*Container, Collection, ECollectionStorageMode::Dynamic);
			});
			if (DynamicCollections.IsEmpty())
			{
				return;
			}
			MenuBuilder.BeginSection("OverwriteDynamicCollection", LOCTEXT("OverwriteDynamicCollectionMenuHeading", "Overwrite Dynamic Collection"));
			for (const FCollectionNameType& Collection : DynamicCollections)
			{
				MenuBuilder.AddMenuEntry(
					FText::FromName(Collection.Name),
					FText::Format(LOCTEXT("SaveDynamicCollection_OverwriteExistingCollectionToolTip", "Overwrite '{0}' with the current search query"), FText::FromName(Collection.Name)),
					FSlateIcon(FAppStyle::GetAppStyleSetName(), ECollectionShareType::GetIconStyleName(Collection.Type)),
					FUIAction(
						FExecuteAction::CreateLambda([Container, Collection, Query]()
						{
							FText Error;
							if (!Container->SetDynamicQueryText(Collection.Name, Collection.Type, Query, &Error))
							{
								ShowError(Error);
							}
						}),
						FCanExecuteAction::CreateLambda([Container, Collection, Query]()
						{
							return CanUseShareType(*Container, Collection.Type) && !Query.IsEmpty();
						})));
			}
			MenuBuilder.EndSection();
		}

		// Returns the containers of Manage Collections, as in FAssetContextMenu: visible, with a collection, and which the user can change
		TArray<TSharedPtr<ICollectionContainer>> GetManageableContainers()
		{
			TArray<TSharedPtr<ICollectionContainer>> Containers;
			FCollectionManagerModule::GetModule().Get().GetVisibleCollectionContainers(Containers);
			Containers.RemoveAll([](const TSharedPtr<ICollectionContainer>& Container)
			{
				return Container->IsReadOnly(ECollectionShareType::CST_All) || !Container->HasCollections();
			});
			return Containers;
		}

		// The same collections as FAssetContextMenu: no system collection, and only static ones
		bool IsManageableCollection(ICollectionContainer& Container, const FCollectionNameType& Collection)
		{
			return Collection.Type != ECollectionShareType::CST_System && HasStorageMode(Container, Collection, ECollectionStorageMode::Static);
		}

		// Reads every row of the collection, as IContentSource gives the rows of a collection and not the collections of a row
		ECheckBoxState ReadItemsCheckState(const UE::Editor::ContentBrowser::IContentSource& ContentSource, const FCollectionRef& Collection, TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows)
		{
			const TSet<UE::Editor::DataStorage::RowHandle> HeldRows(ContentSource.GetRowsInCollection(Collection));
			const int32 NumHeld = static_cast<int32>(Algo::CountIf(Rows, [&HeldRows](UE::Editor::DataStorage::RowHandle Row) { return HeldRows.Contains(Row); }));
			if (NumHeld > 0)
			{
				return NumHeld == Rows.Num() ? ECheckBoxState::Checked : ECheckBoxState::Undetermined;
			}
			// One item held by a child collection only shows as partly checked, as in FCollectionAssetManagement
			TArray<FCollectionNameType> Children;
			Collection.Container->GetChildCollections(Collection.Name, Collection.Type, Children);
			const bool bIsHeldByChild = Rows.Num() == 1 && !Children.IsEmpty()
				&& GetRows(ContentSource, Collection, ECollectionRecursionFlags::Children).Contains(Rows[0]);
			return bIsHeldByChild ? ECheckBoxState::Undetermined : ECheckBoxState::Unchecked;
		}

		// The check state of each collection of a container in the Manage Collections submenu, read when the submenu opens and after each
		// click, as a check box reads its state on each frame
		using FCheckStates = TMap<FCollectionNameType, ECheckBoxState>;

		// Returns the check state of each manageable collection of the container for the items of the given rows
		FCheckStates ReadCheckStates(const UE::Editor::ContentBrowser::IContentSource& ContentSource, const TSharedRef<ICollectionContainer>& Container, TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows)
		{
			FCheckStates CheckStates;
			TArray<FCollectionNameType> Collections;
			Container->GetCollections(Collections);
			for (const FCollectionNameType& Collection : Collections)
			{
				if (IsManageableCollection(*Container, Collection))
				{
					CheckStates.Add(Collection, ReadItemsCheckState(ContentSource, FCollectionRef(Container, Collection), Rows));
				}
			}
			return CheckStates;
		}

		// Shows the result of a change of the items of a collection, with the texts of FCollectionAssetManagement
		void ShowItemsChanged(const FCollectionNameType& Collection, int32 NumChanged, bool bIsAdded)
		{
			FFormatNamedArguments Args;
			Args.Add(TEXT("Number"), NumChanged);
			Args.Add(TEXT("CollectionName"), FText::FromName(Collection.Name));
			FNotificationInfo Info(bIsAdded
				? FText::Format(NSLOCTEXT("ContentBrowser", "CollectionAssetsAdded", "Added {Number} asset(s) to {CollectionName}"), Args)
				: FText::Format(NSLOCTEXT("ContentBrowser", "CollectionAssetsRemoved", "Removed {Number} asset(s) from {CollectionName}"), Args));
			Info.bFireAndForget = true;
			Info.bUseLargeFont = false;
			if (const TSharedPtr<SNotificationItem> Notification = FSlateNotificationManager::Get().AddNotification(Info))
			{
				Notification->SetCompletionState(SNotificationItem::CS_Success);
			}
		}

		void ToggleItems(
			const UE::Editor::ContentBrowser::IContentSource& ContentSource,
			const TSharedRef<ICollectionContainer>& Container,
			const FCollectionNameType& Collection,
			const TArray<UE::Editor::DataStorage::RowHandle>& Rows,
			FCheckStates& CheckStates)
		{
			// A checked collection holds every item, so a click removes them, as SCheckBox goes from checked to unchecked. A click on
			// another collection adds the items which it does not hold. The click follows the state which the check box shows, also when
			// another editor changed the collection while the menu is open
			const FCollectionRef CollectionRef(Container, Collection);
			const bool bAddsItems = CheckStates.FindRef(Collection) != ECheckBoxState::Checked;
			int32 NumChanged = 0;
			FText Error;
			const bool bIsChanged = bAddsItems
				? ContentSource.AddRowsToCollection(CollectionRef, Rows, &NumChanged, &Error)
				: ContentSource.RemoveRowsFromCollection(CollectionRef, Rows, &NumChanged, &Error);
			if (bIsChanged)
			{
				ShowItemsChanged(Collection, NumChanged, bAddsItems);
			}
			else
			{
				ShowError(Error);
			}
			// A click on the check box keeps the menu open, and the check boxes show the new states. The parents of the collection are
			// read again too, as an item held by a child shows partly checked in its parent
			CheckStates = ReadCheckStates(ContentSource, Container, Rows);
		}

		void AddManageCollectionEntries(
			FMenuBuilder& MenuBuilder,
			const TSharedRef<const UE::Editor::ContentBrowser::IContentSource>& ContentSource,
			const TSharedRef<ICollectionContainer>& Container,
			TArray<FCollectionNameType> Collections,
			const TSharedRef<FCheckStates>& CheckStates,
			const TArray<UE::Editor::DataStorage::RowHandle>& Rows)
		{
			Collections.RemoveAll([&Container](const FCollectionNameType& Collection)
			{
				return !IsManageableCollection(*Container, Collection);
			});
			Collections.Sort([](const FCollectionNameType& Left, const FCollectionNameType& Right)
			{
				return Left.Name.LexicalLess(Right.Name);
			});
			for (const FCollectionNameType& Collection : Collections)
			{
				const FUIAction Action(
					FExecuteAction::CreateLambda([ContentSource, Container, Collection, Rows, CheckStates]()
					{
						ToggleItems(*ContentSource, Container, Collection, Rows, *CheckStates);
					}),
					FCanExecuteAction::CreateLambda([Container, Collection]() { return CanUseShareType(*Container, Collection.Type); }),
					FGetActionCheckState::CreateLambda([CheckStates, Collection]() { return CheckStates->FindRef(Collection); }));
				const FSlateIcon Icon(FAppStyle::GetAppStyleSetName(), ECollectionShareType::GetIconStyleName(Collection.Type));
				TArray<FCollectionNameType> Children;
				Container->GetChildCollections(Collection.Name, Collection.Type, Children);
				// FAssetContextMenu shows an empty submenu for a collection whose children it hides
				const bool bHasShownChildren = Algo::AnyOf(Children, [&Container](const FCollectionNameType& Child)
				{
					return IsManageableCollection(*Container, Child);
				});
				if (!bHasShownChildren)
				{
					MenuBuilder.AddMenuEntry(FText::FromName(Collection.Name), FText::GetEmpty(), Icon, Action, NAME_None, EUserInterfaceActionType::ToggleButton);
					continue;
				}
				const FNewMenuDelegate MakeChildEntries = FNewMenuDelegate::CreateLambda([ContentSource, Container, Children, CheckStates, Rows](FMenuBuilder& SubMenu)
				{
					AddManageCollectionEntries(SubMenu, ContentSource, Container, Children, CheckStates, Rows);
				});
				// A disabled action also disables its submenu, so a collection which the user cannot change shows no check box, and its
				// children which the user can change stay in reach. FAssetContextMenu disables both
				if (!CanUseShareType(*Container, Collection.Type))
				{
					MenuBuilder.AddSubMenu(FText::FromName(Collection.Name), FText::GetEmpty(), MakeChildEntries, /*bInOpenSubMenuOnClick=*/ false, Icon);
					continue;
				}
				MenuBuilder.AddSubMenu(
					FText::FromName(Collection.Name),
					FText::GetEmpty(),
					MakeChildEntries,
					Action,
					NAME_None,
					EUserInterfaceActionType::ToggleButton,
					/*bInOpenSubMenuOnClick=*/ false,
					Icon);
			}
		}
	} // namespace Local

	void AddNewCollectionEntries(
		FMenuBuilder& MenuBuilder,
		const TSharedRef<ICollectionContainer>& Container,
		ECollectionStorageMode::Type StorageMode,
		FNewCollectionCallback OnNewCollectionPicked,
		const FString& DynamicQuery,
		const TOptional<FCollectionNameType>& ParentCollection)
	{
		ForceContainerStatusUpdate({ Container.ToSharedPtr() });
		// The same headings, labels and tooltips as the menus of SCollectionView
		const FText Heading = FText::Format(
			ParentCollection.IsSet() ? LOCTEXT("NewXChildCollectionMenuHeading", "New {0} Child Collection") : LOCTEXT("NewXCollectionMenuHeading", "New {0} Collection"),
			ECollectionStorageMode::ToText(StorageMode));
		struct FNewCollectionEntry
		{
			ECollectionShareType::Type ShareType;
			FText Label;
			FText ToolTip;
		};
		const FNewCollectionEntry Entries[] = {
			{ ECollectionShareType::CST_Shared, LOCTEXT("NewCollection_Shared", "Shared Collection"),
				LOCTEXT("NewCollection_SharedTooltip", "Create a collection that can be seen by anyone.") },
			{ ECollectionShareType::CST_Private, LOCTEXT("NewCollection_Private", "Private Collection"),
				LOCTEXT("NewCollection_PrivateTooltip", "Create a collection that can only be seen by you.") },
			{ ECollectionShareType::CST_Local, LOCTEXT("NewCollection_Local", "Local Collection"),
				LOCTEXT("NewCollection_LocalTooltip", "Create a collection that is not in revision control and can only be seen by you.") } };
		MenuBuilder.BeginSection("NewCollection", Heading);
		for (const FNewCollectionEntry& Entry : Entries)
		{
			const ECollectionShareType::Type ShareType = Entry.ShareType;
			MenuBuilder.AddMenuEntry(
				Entry.Label,
				Entry.ToolTip,
				FSlateIcon(FAppStyle::GetAppStyleSetName(), ECollectionShareType::GetIconStyleName(ShareType)),
				FUIAction(
					FExecuteAction::CreateLambda([Container, ShareType, StorageMode, DynamicQuery, ParentCollection, OnNewCollectionPicked]()
					{
						// The collection is created once the user names it, as in SCollectionView, so a cancel leaves no file in revision control
						FName DefaultName;
						Container->CreateUniqueCollectionName(TEXT("NewCollection"), ECollectionShareType::CST_All, DefaultName);
						if (OnNewCollectionPicked)
						{
							OnNewCollectionPicked(FNewCollection{
								.Container = Container,
								.ShareType = ShareType,
								.StorageMode = StorageMode,
								.DynamicQuery = DynamicQuery,
								.ParentCollection = ParentCollection,
								.DefaultName = DefaultName });
						}
					}),
					FCanExecuteAction::CreateLambda([Container, ShareType, StorageMode, DynamicQuery, ParentCollection]()
					{
						return CanUseShareType(*Container, ShareType)
							&& (!ParentCollection.IsSet() || ECollectionShareType::IsValidChildType(ParentCollection->Type, ShareType))
							&& (StorageMode == ECollectionStorageMode::Static || !DynamicQuery.IsEmpty());
					})));
		}
		MenuBuilder.EndSection();
	}

	void AddSaveSearchEntries(FMenuBuilder& MenuBuilder, const FString& Query, FNewCollectionCallback OnNewCollectionPicked)
	{
		TArray<TSharedPtr<ICollectionContainer>> Containers;
		FCollectionManagerModule::GetModule().Get().GetVisibleCollectionContainers(Containers);
		Containers.RemoveAll([](const TSharedPtr<ICollectionContainer>& Container)
		{
			return Container->IsReadOnly(ECollectionShareType::CST_All);
		});
		if (Containers.Num() <= 1)
		{
			if (!Containers.IsEmpty())
			{
				Local::AddSaveSearchEntriesOfContainer(MenuBuilder, Containers[0].ToSharedRef(), Query, OnNewCollectionPicked);
			}
			return;
		}
		// A submenu for each container, as in the save search menu of SContentBrowser
		MenuBuilder.BeginSection("CollectionContainers", LOCTEXT("ContentBrowserCollectionContainersMenuHeading", "Collection Containers"));
		for (const TSharedPtr<ICollectionContainer>& Container : Containers)
		{
			MenuBuilder.AddSubMenu(
				Container->GetCollectionSource()->GetTitle(),
				FText::GetEmpty(),
				FNewMenuDelegate::CreateLambda([Container = Container.ToSharedRef(), Query, OnNewCollectionPicked](FMenuBuilder& SubMenu)
				{
					Local::AddSaveSearchEntriesOfContainer(SubMenu, Container, Query, OnNewCollectionPicked);
				}));
		}
		MenuBuilder.EndSection();
	}

	bool CanManageCollections()
	{
		return !Local::GetManageableContainers().IsEmpty();
	}

	void AddManageCollectionsEntry(FMenuBuilder& MenuBuilder, const TSharedRef<const UE::Editor::ContentBrowser::IContentSource>& ContentSource, TConstArrayView<UE::Editor::DataStorage::RowHandle> InRows)
	{
		const TArray<TSharedPtr<ICollectionContainer>> Containers = Local::GetManageableContainers();
		if (Containers.IsEmpty() || InRows.IsEmpty())
		{
			return;
		}
		MenuBuilder.AddSubMenu(
			NSLOCTEXT("ContentBrowser", "ManageCollections", "Manage Collections"),
			FText::Format(NSLOCTEXT("ContentBrowser", "ManageCollections_ToolTip", "Manage the collections that the selected {0}|plural(one=item belongs, other=items belong) to."), InRows.Num()),
			FNewMenuDelegate::CreateLambda([ContentSource, Containers, Rows = TArray<UE::Editor::DataStorage::RowHandle>(InRows)](FMenuBuilder& SubMenu)
			{
				ForceContainerStatusUpdate(Containers);
				for (const TSharedPtr<ICollectionContainer>& Container : Containers)
				{
					const TSharedRef<Local::FCheckStates> CheckStates = MakeShared<Local::FCheckStates>(Local::ReadCheckStates(*ContentSource, Container.ToSharedRef(), Rows));
					// A section for each container, titled while there are several, as in FAssetContextMenu
					SubMenu.BeginSection(NAME_None, Containers.Num() > 1 ? Container->GetCollectionSource()->GetTitle() : FText::GetEmpty());
					TArray<FCollectionNameType> RootCollections;
					Container->GetRootCollections(RootCollections);
					Local::AddManageCollectionEntries(SubMenu, ContentSource, Container.ToSharedRef(), MoveTemp(RootCollections), CheckStates, Rows);
					SubMenu.EndSection();
				}
			}),
			/*bInOpenSubMenuOnClick=*/ false,
			FSlateIcon(FAppStyle::GetAppStyleSetName(), "ContentBrowser.Collections"));
	}

	TSharedRef<SWidget> MakeCollectionMenu(TConstArrayView<FCollectionRef> InCollections, TSharedRef<const FUICommandList> Commands, FNewCollectionCallback OnNewCollectionPicked)
	{
		const TArray<FCollectionRef> Collections(InCollections);
		FMenuBuilder MenuBuilder(/*bInShouldCloseWindowAfterMenuSelection=*/ true, Commands);
		if (Collections.IsEmpty())
		{
			return MenuBuilder.MakeWidget();
		}
		TArray<TSharedPtr<ICollectionContainer>> Containers;
		for (const FCollectionRef& Collection : Collections)
		{
			Containers.AddUnique(Collection.Container);
		}
		ForceContainerStatusUpdate(Containers);
		const FCollectionRef& First = Collections[0];
		const bool bIsSingleWritable = Collections.Num() == 1 && Local::IsWritable(First);
		// The same entries, labels and tooltips as the menu of SCollectionView
		MenuBuilder.BeginSection("CollectionOptions", LOCTEXT("CollectionListOptionsMenuHeading", "Collection Options"));
		MenuBuilder.AddSubMenu(
			LOCTEXT("NewChildCollection", "New..."),
			LOCTEXT("NewChildCollectionTooltip", "Create a child collection."),
			FNewMenuDelegate::CreateLambda([First, OnNewCollectionPicked = MoveTemp(OnNewCollectionPicked)](FMenuBuilder& SubMenu)
			{
				AddNewCollectionEntries(SubMenu, First.Container.ToSharedRef(), ECollectionStorageMode::Static, OnNewCollectionPicked, FString(), FCollectionNameType(First.Name, First.Type));
			}),
			FUIAction(
				FExecuteAction(),
				FCanExecuteAction::CreateLambda([bIsSingleWritable, First]()
				{
					return bIsSingleWritable && HasStorageMode(*First.Container, FCollectionNameType(First.Name, First.Type), ECollectionStorageMode::Static);
				})),
			NAME_None,
			EUserInterfaceActionType::Button);
		MenuBuilder.AddMenuEntry(FGenericCommands::Get().Rename, NAME_None, LOCTEXT("RenameCollection", "Rename"), LOCTEXT("RenameCollectionTooltip", "Rename this collection."));
		MenuBuilder.AddSubMenu(
			LOCTEXT("SetCollectionShareType", "Set Share Type"),
			LOCTEXT("SetCollectionShareTypeTooltip", "Change the share type of this collection."),
			FNewMenuDelegate::CreateLambda([First](FMenuBuilder& SubMenu) { Local::AddShareTypeEntries(SubMenu, First); }),
			FUIAction(FExecuteAction(), FCanExecuteAction::CreateLambda([bIsSingleWritable]() { return bIsSingleWritable; })),
			NAME_None,
			EUserInterfaceActionType::Button);
		Local::AddSetColorEntry(MenuBuilder, Collections);
		MenuBuilder.EndSection();

		bool bAnyHasLocalChanges = false;
		bool bAnyIsOutOfDate = false;
		bool bAnyUsesSourceControl = false;
		bool bAnyIsWritable = false;
		for (const FCollectionRef& Collection : Collections)
		{
			if (!Local::IsWritable(Collection))
			{
				continue;
			}
			const EStatus Status = GetStatus(Collection);
			bAnyHasLocalChanges |= Status == EStatus::HasLocalChanges;
			bAnyIsOutOfDate |= Status == EStatus::OutOfDate;
			bAnyUsesSourceControl |= Collection.Type != ECollectionShareType::CST_Local;
			bAnyIsWritable = true;
		}
		MenuBuilder.BeginSection("CollectionBulkOperations", LOCTEXT("CollectionListBulkOperationsMenuHeading", "Bulk Operations"));
		MenuBuilder.AddMenuEntry(
			LOCTEXT("SaveCollection", "Save"),
			LOCTEXT("SaveCollectionTooltip", "Save this collection."),
			FSlateIcon(),
			FUIAction(
				FExecuteAction::CreateLambda([Collections]()
				{
					for (const FCollectionRef& Collection : Collections)
					{
						FText Error;
						if (Local::IsWritable(Collection) && !Collection.Container->SaveCollection(Collection.Name, Collection.Type, &Error))
						{
							ShowError(Error);
						}
					}
				}),
				FCanExecuteAction::CreateLambda([bAnyHasLocalChanges]() { return bAnyHasLocalChanges; })));
		MenuBuilder.AddMenuEntry(
			LOCTEXT("DestroyCollection", "Delete"),
			LOCTEXT("DestroyCollectionTooltip", "Delete this collection."),
			FSlateIcon(),
			FUIAction(
				FExecuteAction::CreateLambda([Collections]() { Local::ConfirmAndDestroyCollections(Collections); }),
				// Deleting a shared or a private collection deletes its file in revision control, as in SCollectionView. The selection can
				// hold collections of several containers, so each container is tested
				FCanExecuteAction::CreateLambda([bAnyIsWritable, Collections]()
				{
					return bAnyIsWritable && Algo::AllOf(Collections, [](const FCollectionRef& Collection)
					{
						return !Local::IsWritable(Collection) || CanUseShareType(*Collection.Container, Collection.Type);
					});
				})));
		MenuBuilder.AddMenuEntry(
			LOCTEXT("UpdateCollection", "Update"),
			LOCTEXT("UpdateCollectionTooltip", "Update this collection to make sure it's using the latest version from revision control."),
			FSlateIcon(),
			FUIAction(
				FExecuteAction::CreateLambda([Collections]()
				{
					for (const FCollectionRef& Collection : Collections)
					{
						FText Error;
						if (Local::IsWritable(Collection) && !Collection.Container->UpdateCollection(Collection.Name, Collection.Type, &Error))
						{
							ShowError(Error);
						}
					}
				}),
				FCanExecuteAction::CreateLambda([bAnyIsOutOfDate]() { return bAnyIsOutOfDate; })));
		MenuBuilder.AddMenuEntry(
			LOCTEXT("RefreshCollection", "Refresh"),
			LOCTEXT("RefreshCollectionTooltip", "Refresh the revision control status of this collection."),
			FSlateIcon(),
			FUIAction(
				FExecuteAction::CreateLambda([Collections]()
				{
					// A collection reads its status from the revision control state of its file, so a forced update refreshes it. A state
					// which the cache has not read yet is not marked as revision controlled, so the update skips no file
					ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
					for (const FCollectionRef& Collection : Collections)
					{
						FCollectionStatusInfo StatusInfo;
						const bool bHasFile = Collection.Container->GetCollectionStatusInfo(Collection.Name, Collection.Type, StatusInfo)
							&& StatusInfo.bUseSCC && StatusInfo.SCCState.IsValid();
						if (bHasFile)
						{
							Provider.GetState(StatusInfo.SCCState->GetFilename(), EStateCacheUsage::ForceUpdate);
						}
					}
				}),
				FCanExecuteAction::CreateLambda([bAnyUsesSourceControl]() { return bAnyUsesSourceControl; })));
		MenuBuilder.EndSection();
		return MenuBuilder.MakeWidget();
	}
}

#undef LOCTEXT_NAMESPACE
