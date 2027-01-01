// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ContentSourcePalettes.h"
#include "PalettePlaceMenu.h"

#include "ContentSources/ContentSourcesBarMenuContext.h"
#include "Framework/Application/SlateApplication.h"
#include "IContentBrowserSingleton.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/CoreDelegates.h"
#include "Misc/Guid.h"
#include "Modules/ModuleManager.h"
#include "Styling/AppStyle.h"
#include "Styling/SlateStyleRegistry.h"
#include "DataStorage/Features.h"
#include "DataStorage/MapKey.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "TedsAssetDataColumns.h"
#include "ToolMenus.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Layout/SWrapBox.h"
#include "Widgets/Colors/SColorPicker.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SWindow.h"
#include "Widgets/Text/STextBlock.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(ContentSourcePalettes)

#define LOCTEXT_NAMESPACE "ContentSourcePalettes"

UContentSourcePaletteSettings* UContentSourcePaletteSettings::Get()
{
	return GetMutableDefault<UContentSourcePaletteSettings>();
}

namespace TedsContentBrowser::Private::Palettes
{
	using UE::Editor::ContentBrowser::IContentSource;

	namespace Local
	{
		const TCHAR* const ConfigSection = TEXT("ContentSourcePalettes");
		const FString NamePrefix(TEXT("Palette."));
		const FName DefaultIcon("PlacementBrowser.Icons.All");

		// After every other content source of the bar
		constexpr int32 FirstSortOrder = 1000;

		constexpr int32 MaxRecentItems = 20;

		/** A palette given to each user once, from the config */
		struct FDefaultPalette
		{
			FContentSourcePalette Palette;
		};

		struct FRegistry
		{
			// The content sources with the built-in palettes, from the config
			TArray<FName> BuiltInSources;
			TArray<FDefaultPalette> Defaults;
			// What each registered palette was registered with, so a change registers it again
			TMap<FName, FString> Registered;
			TMap<const IContentSource*, FPaletteContentSource*> LiveSources;
			FOnPaletteContentsChanged ContentsChanged;
			TMap<FName, FUnsavedPaletteSearch> UnsavedSearches;
			FDelegateHandle FactoriesChangedHandle;
			bool bIsSyncing = false;
			bool bIsStarted = false;
		};

		FRegistry& GetRegistry()
		{
			static FRegistry Registry;
			return Registry;
		}

		FName MakeBuiltInId(FName BaseSource, EPaletteKind Kind)
		{
			return FName(BaseSource.ToString() + TEXT(".Recent"));
		}

		const FContentSourcePalette* FindPalette(FName PaletteId)
		{
			return UContentSourcePaletteSettings::Get()->Palettes.FindByPredicate([PaletteId](const FContentSourcePalette& Palette)
			{
				return Palette.Id == PaletteId;
			});
		}

		/** Whether the palette lists its picked items, which an emptied palette of picked items still does */
		bool ListsPickedItems(const FContentSourcePalette& Palette)
		{
			return !Palette.PathKeys.IsEmpty() || (Palette.SearchQueries.IsEmpty() && Palette.SearchText.IsEmpty() && Palette.SearchPills.IsEmpty());
		}

		FContentSourcePalette* FindMutablePalette(FName PaletteId)
		{
			return const_cast<FContentSourcePalette*>(FindPalette(PaletteId));
		}

		/** The built-in palette of a palette id, as BaseSource and Kind. False for a custom palette */
		bool ParseBuiltInId(FName PaletteId, FName& OutBaseSource, EPaletteKind& OutKind)
		{
			for (const FName BaseSource : GetRegistry().BuiltInSources)
			{
				if (MakeBuiltInId(BaseSource, EPaletteKind::Recent) == PaletteId)
				{
					OutBaseSource = BaseSource;
					OutKind = EPaletteKind::Recent;
					return true;
				}
			}
			return false;
		}

		void SaveSettings()
		{
			UContentSourcePaletteSettings::Get()->SaveConfig();
		}

		bool IsFactoryRegistered(FName ContentSourceName)
		{
			bool bIsRegistered = false;
			IContentBrowserSingleton::Get().ForEachContentSourceFactory([ContentSourceName, &bIsRegistered](const FName& Name, const IContentBrowserSingleton::FContentSourceFactory&)
			{
				bIsRegistered |= Name == ContentSourceName;
			});
			return bIsRegistered;
		}

		/** Shows nothing, for a palette whose base content source left the bar before the palette */
		class FEmptyContentSource final : public IContentSource
		{
		public:
			explicit FEmptyContentSource(FName InName) : Name(InName) {}
			virtual FName GetName() override { return Name; }
			virtual FText GetDisplayName() override { return FText::FromName(Name); }
			virtual FSlateIcon GetIcon() override { return FSlateIcon(); }
			virtual void GetAssetViewInitParams(UE::Editor::ContentBrowser::FTableViewerInitParams&) override {}
		private:
			FName Name;
		};

		TSharedRef<IContentSource> MakeBaseSource(FName BaseSource)
		{
			TSharedPtr<IContentSource> Made;
			IContentBrowserSingleton::Get().ForEachContentSourceFactory([BaseSource, &Made](const FName& Name, const IContentBrowserSingleton::FContentSourceFactory& Factory)
			{
				if (!Made && Name == BaseSource && Factory.IsBound())
				{
					Made = Factory.Execute();
				}
			});
			return Made ? Made.ToSharedRef() : MakeShared<FEmptyContentSource>(BaseSource);
		}

		/** Splits a list of badge queries written with spaces, such as "component:mesh_component path:/UnrealEngine.com/BasicShapes" */
		TArray<FString> SplitQueries(const FString& Text)
		{
			TArray<FString> Queries;
			Text.ParseIntoArrayWS(Queries);
			return Queries;
		}

		void ReadConfig()
		{
			FRegistry& Registry = GetRegistry();
			Registry.BuiltInSources.Reset();
			Registry.Defaults.Reset();
			if (!GConfig)
			{
				return;
			}
			TArray<FString> BuiltInSources;
			GConfig->GetArray(ConfigSection, TEXT("BuiltInSources"), BuiltInSources, GEditorIni);
			for (const FString& Source : BuiltInSources)
			{
				Registry.BuiltInSources.AddUnique(FName(*Source));
			}
			TArray<FString> Entries;
			GConfig->GetArray(ConfigSection, TEXT("Defaults"), Entries, GEditorIni);
			for (const FString& Entry : Entries)
			{
				FDefaultPalette Default;
				FString Id, Icon, Source, Search, Items;
				if (!FParse::Value(*Entry, TEXT("Id="), Id) || !FParse::Value(*Entry, TEXT("Source="), Source))
				{
					continue;
				}
				Default.Palette.Id = FName(*Id);
				Default.Palette.BaseSource = FName(*Source);
				if (!FParse::Value(*Entry, TEXT("Label="), Default.Palette.DisplayName))
				{
					Default.Palette.DisplayName = Id;
				}
				if (FParse::Value(*Entry, TEXT("Icon="), Icon))
				{
					Default.Palette.Icon = FName(*Icon);
				}
				// The paths of Search are badges, as they tell where to look, and its other queries make one pill, turned on
				TArray<FString> Queries = FParse::Value(*Entry, TEXT("Search="), Search) ? SplitQueries(Search) : TArray<FString>();
				for (int32 Index = Queries.Num() - 1; Index >= 0; --Index)
				{
					if (IsPathQuery(Queries[Index]))
					{
						Default.Palette.SearchQueries.Insert(Queries[Index], 0);
						Queries.RemoveAt(Index);
					}
				}
				if (!Queries.IsEmpty())
				{
					FNavigableContentViewSearchPill& Pill = Default.Palette.SearchPills.AddDefaulted_GetRef();
					Pill.Queries = MoveTemp(Queries);
					Pill.bIsActive = true;
				}
				if (FParse::Value(*Entry, TEXT("Items="), Items))
				{
					Items.ParseIntoArray(Default.Palette.PathKeys, TEXT(";"));
				}
				Registry.Defaults.Add(MoveTemp(Default));
			}
		}

		/** Gives the user each default palette not given before. Returns true if it added one */
		bool SeedDefaults(bool bRestoreDeleted)
		{
			UContentSourcePaletteSettings* Settings = UContentSourcePaletteSettings::Get();
			bool bIsChanged = false;
			// Recent starts hidden, once, so the user can show it for good
			for (const FName BaseSource : GetRegistry().BuiltInSources)
			{
				const FName RecentId = MakeBuiltInId(BaseSource, EPaletteKind::Recent);
				if (!Settings->SeededDefaults.Contains(RecentId))
				{
					Settings->SeededDefaults.Add(RecentId);
					Settings->HiddenPalettes.AddUnique(RecentId);
					bIsChanged = true;
				}
			}
			for (const FDefaultPalette& Default : GetRegistry().Defaults)
			{
				const bool bIsSeeded = Settings->SeededDefaults.Contains(Default.Palette.Id);
				if (FContentSourcePalette* Seeded = FindMutablePalette(Default.Palette.Id))
				{
					// An unchanged default follows its config, such as a new label
					if (!Seeded->bEdited && (Seeded->DisplayName != Default.Palette.DisplayName || Seeded->Icon != Default.Palette.Icon
						|| Seeded->SearchQueries != Default.Palette.SearchQueries || Seeded->SearchText != Default.Palette.SearchText
						|| Seeded->SearchPills != Default.Palette.SearchPills))
					{
						Seeded->DisplayName = Default.Palette.DisplayName;
						Seeded->Icon = Default.Palette.Icon;
						Seeded->SearchQueries = Default.Palette.SearchQueries;
						Seeded->SearchText = Default.Palette.SearchText;
						Seeded->SearchPills = Default.Palette.SearchPills;
						bIsChanged = true;
					}
				}
				else if (!bIsSeeded || bRestoreDeleted)
				{
					Settings->Palettes.Add(Default.Palette);
					bIsChanged = true;
				}
				if (!bIsSeeded)
				{
					Settings->SeededDefaults.Add(Default.Palette.Id);
					bIsChanged = true;
				}
			}
			if (bIsChanged)
			{
				SaveSettings();
			}
			return bIsChanged;
		}

		bool HasMissingDefault()
		{
			return GetRegistry().Defaults.ContainsByPredicate([](const FDefaultPalette& Default) { return !FindPalette(Default.Palette.Id); });
		}

		struct FDesiredPalette
		{
			FName PaletteId;
			EPaletteKind Kind;
			FName BaseSource;
			FString Signature;
		};

		/** Registers the palettes whose base content source is in the bar, and unregisters the others */
		void SyncRegistrations()
		{
			FRegistry& Registry = GetRegistry();
			if (Registry.bIsSyncing || !Registry.bIsStarted)
			{
				return;
			}
			TGuardValue<bool> SyncGuard(Registry.bIsSyncing, true);
			const UContentSourcePaletteSettings* Settings = UContentSourcePaletteSettings::Get();

			TArray<FDesiredPalette> Desired;
			for (const FName BaseSource : Registry.BuiltInSources)
			{
				if (!IsFactoryRegistered(BaseSource))
				{
					continue;
				}
				const FName Id = MakeBuiltInId(BaseSource, EPaletteKind::Recent);
				if (!Settings->HiddenPalettes.Contains(Id))
				{
					Desired.Add({ .PaletteId = Id, .Kind = EPaletteKind::Recent, .BaseSource = BaseSource });
				}
			}
			for (const FContentSourcePalette& Palette : Settings->Palettes)
			{
				if (IsFactoryRegistered(Palette.BaseSource))
				{
					Desired.Add({ .PaletteId = Palette.Id, .Kind = EPaletteKind::Custom, .BaseSource = Palette.BaseSource,
						.Signature = Palette.DisplayName + TEXT("|") + Palette.Icon.ToString() });
				}
			}

			TSet<FName> DesiredNames;
			for (int32 Index = 0; Index < Desired.Num(); ++Index)
			{
				FDesiredPalette& Palette = Desired[Index];
				// A picked icon changes the button too
				const FName* PickedIcon = Settings->PaletteIcons.Find(Palette.PaletteId);
				Palette.Signature += FString::Printf(TEXT("|%s|%d"), PickedIcon ? *PickedIcon->ToString() : TEXT(""), Index);
				DesiredNames.Add(GetContentSourceName(Palette.PaletteId));
			}
			for (auto It = Registry.Registered.CreateIterator(); It; ++It)
			{
				if (!DesiredNames.Contains(It.Key()))
				{
					IContentBrowserSingleton::Get().UnregisterContentSourceFactory(It.Key());
					It.RemoveCurrent();
				}
			}
			for (int32 Index = 0; Index < Desired.Num(); ++Index)
			{
				const FDesiredPalette& Palette = Desired[Index];
				const FName Name = GetContentSourceName(Palette.PaletteId);
				if (const FString* Signature = Registry.Registered.Find(Name); Signature && *Signature == Palette.Signature)
				{
					continue;
				}
				Registry.Registered.Add(Name, Palette.Signature);
				IContentBrowserSingleton::Get().RegisterContentSourceFactory(Name, IContentBrowserSingleton::FContentSourceFactory::CreateLambda(
					[PaletteId = Palette.PaletteId, Kind = Palette.Kind, BaseSource = Palette.BaseSource]() -> TSharedRef<IContentSource>
					{
						return MakeShared<FPaletteContentSource>(PaletteId, Kind, MakeBaseSource(BaseSource));
					}),
					FirstSortOrder + Index);
			}
		}

		void NotifyContentsChanged(FName PaletteId)
		{
			GetRegistry().ContentsChanged.Broadcast(PaletteId);
		}

		void SetPaletteColor(FName PaletteId, TOptional<FLinearColor> Color)
		{
			TMap<FName, FLinearColor>& Colors = UContentSourcePaletteSettings::Get()->PaletteColors;
			if (Color.IsSet())
			{
				Colors.Add(PaletteId, Color.GetValue());
			}
			else
			{
				Colors.Remove(PaletteId);
			}
			SaveSettings();
		}

		void PickPaletteColor(FName PaletteId)
		{
			const FLinearColor* Current = UContentSourcePaletteSettings::Get()->PaletteColors.Find(PaletteId);
			FColorPickerArgs PickerArgs;
			PickerArgs.bIsModal = true;
			PickerArgs.ParentWidget = FSlateApplication::Get().GetActiveTopLevelRegularWindow();
			PickerArgs.InitialColor = Current ? *Current : FLinearColor::White;
			PickerArgs.OnColorCommitted = FOnLinearColorValueChanged::CreateLambda([PaletteId](FLinearColor Color)
			{
				SetPaletteColor(PaletteId, Color);
			});
			OpenColorPicker(PickerArgs);
		}

		/** The icon of a brush name, "Style:Brush" for a brush of another style than AppStyle */
		FSlateIcon MakePaletteIcon(FName Icon)
		{
			FString StyleName;
			FString BrushName;
			if (Icon.ToString().Split(TEXT(":"), &StyleName, &BrushName))
			{
				return FSlateIcon(FName(StyleName), FName(BrushName));
			}
			return FSlateIcon(FAppStyle::GetAppStyleSetName(), Icon);
		}

		/** The brush of an icon, or null when its style is not loaded or has no such brush */
		const FSlateBrush* FindIconBrush(const FSlateIcon& Icon)
		{
			const ISlateStyle* Style = FSlateStyleRegistry::FindSlateStyle(Icon.GetStyleSetName());
			return Style ? Style->GetOptionalBrush(Icon.GetStyleName(), nullptr, nullptr) : nullptr;
		}

		// The icons offered for a palette, of those which the styles have
		const FName PaletteIconChoices[] = {
			"PlacementBrowser.Icons.All", "PlacementBrowser.Icons.Basic", "PlacementBrowser.Icons.Lights", "PlacementBrowser.Icons.Cinematics",
			"ClassIcon.CameraComponent", "PlacementBrowser.Icons.Shapes", "PlacementBrowser.Icons.VisualEffects", "PlacementBrowser.Icons.BSP",
			"PlacementBrowser.Icons.Volumes", "PlacementBrowser.Icons.Testing", "PlacementBrowser.Icons.Recent", "Icons.Star",
			"ClassIcon.StaticMeshComponent", "ClassIcon.SkeletalMeshComponent", "ClassIcon.PointLight", "ClassIcon.AudioComponent",
			"ClassIcon.Material", "ClassIcon.Texture2D", "EntityEditorStyle:ClassIcon.EntityPrefab", "ClassIcon.Character" };

		void SetPaletteIcon(FName PaletteId, FName Icon)
		{
			TMap<FName, FName>& Icons = UContentSourcePaletteSettings::Get()->PaletteIcons;
			if (Icon.IsNone())
			{
				Icons.Remove(PaletteId);
			}
			else
			{
				Icons.Add(PaletteId, Icon);
			}
			SaveSettings();
			SyncRegistrations();
		}

		void MakeChangeIconMenu(UToolMenu* Menu, FName PaletteId)
		{
			FToolMenuSection& Section = Menu->AddSection("ChangeIcon");
			if (UContentSourcePaletteSettings::Get()->PaletteIcons.Contains(PaletteId))
			{
				Section.AddMenuEntry("ResetIcon", LOCTEXT("ResetIcon", "Reset Icon"), LOCTEXT("ResetIconToolTip", "Gives the palette its first icon back."),
					FSlateIcon(), FUIAction(FExecuteAction::CreateLambda([PaletteId]()
					{
						SetPaletteIcon(PaletteId, NAME_None);
					})));
			}
			TSharedRef<SWrapBox> Icons = SNew(SWrapBox).PreferredSize(6 * 32.f);
			for (const FName Icon : PaletteIconChoices)
			{
				const FSlateBrush* Brush = FindIconBrush(MakePaletteIcon(Icon));
				if (!Brush)
				{
					continue;
				}
				Icons->AddSlot()
				[
					SNew(SButton)
					.ButtonStyle(FAppStyle::Get(), "SimpleButton")
					.ContentPadding(FMargin(6.f))
					.ToolTipText(FText::FromName(Icon))
					.OnClicked_Lambda([PaletteId, Icon]()
					{
						SetPaletteIcon(PaletteId, Icon);
						FSlateApplication::Get().DismissAllMenus();
						return FReply::Handled();
					})
					[
						SNew(SImage)
						.Image(Brush)
						.DesiredSizeOverride(FVector2D(20.f, 20.f))
						.ColorAndOpacity(FSlateColor::UseForeground())
					]
				];
			}
			Section.AddEntry(FToolMenuEntry::InitWidget("Icons", Icons, FText::GetEmpty(), /*bNoIndent*/ true));
		}

		void ExtendBarMenu()
		{
			UToolMenu* Menu = UToolMenus::Get()->ExtendMenu(UE::Editor::ContentBrowser::ContentSourcesBarContextMenuName);
			Menu->AddDynamicSection("Palettes", FNewToolMenuDelegate::CreateLambda([](UToolMenu* InMenu)
			{
				const UContentSourcesBarMenuContext* Context = InMenu->FindContext<UContentSourcesBarMenuContext>();
				if (!Context)
				{
					return;
				}
				FToolMenuSection& Section = InMenu->AddSection("PaletteActions", LOCTEXT("PalettesSection", "Palettes"));
				const TSharedPtr<IContentSource> ContentSource = Context->ContentSource.Pin();
				if (const FPaletteContentSource* Palette = FPaletteContentSource::Find(ContentSource.Get()))
				{
					const FName PaletteId = Palette->GetPaletteId();
					Section.AddMenuEntry("SetPaletteColor", LOCTEXT("SetPaletteColor", "Set Color..."), LOCTEXT("SetPaletteColorToolTip", "Sets the color which marks the palette in the bar."),
						FSlateIcon(FAppStyle::GetAppStyleSetName(), "Icons.Color"),
						FUIAction(FExecuteAction::CreateLambda([PaletteId]()
						{
							PickPaletteColor(PaletteId);
						})));
					if (UContentSourcePaletteSettings::Get()->PaletteColors.Contains(PaletteId))
					{
						Section.AddMenuEntry("ClearPaletteColor", LOCTEXT("ClearPaletteColor", "Clear Color"), LOCTEXT("ClearPaletteColorToolTip", "Removes the color of the palette."),
							FSlateIcon(), FUIAction(FExecuteAction::CreateLambda([PaletteId]()
							{
								SetPaletteColor(PaletteId, {});
							})));
					}
					Section.AddSubMenu("ChangePaletteIcon", LOCTEXT("ChangePaletteIcon", "Change Icon"), LOCTEXT("ChangePaletteIconToolTip", "Picks the icon of the palette in the bar."),
						FNewToolMenuDelegate::CreateLambda([PaletteId](UToolMenu* SubMenu)
						{
							MakeChangeIconMenu(SubMenu, PaletteId);
						}),
						/*bInOpenSubMenuOnClick*/ false, FSlateIcon(FAppStyle::GetAppStyleSetName(), "PlacementBrowser.Icons.All"));
					if (Palette->GetKind() == EPaletteKind::Custom)
					{
						if (FindUnsavedSearch(PaletteId))
						{
							Section.AddMenuEntry("SavePalette", LOCTEXT("SavePalette", "Save"), LOCTEXT("SavePaletteToolTip", "Saves the search of the palette."),
								FSlateIcon(FAppStyle::GetAppStyleSetName(), "Icons.Save"),
								FUIAction(
									FExecuteAction::CreateLambda([PaletteId]() { SaveUnsavedSearch(PaletteId); }),
									FCanExecuteAction::CreateLambda([PaletteId]() { return CanSaveUnsavedSearch(PaletteId); })));
							Section.AddMenuEntry("RevertPalette", LOCTEXT("RevertPalette", "Revert"), LOCTEXT("RevertPaletteToolTip", "Drops the changes to the search of the palette."),
								FSlateIcon(FAppStyle::GetAppStyleSetName(), "Icons.Refresh"),
								FUIAction(FExecuteAction::CreateLambda([PaletteId]() { RevertUnsavedSearch(PaletteId); })));
						}
						Section.AddMenuEntry("RenamePalette", LOCTEXT("RenamePalette", "Rename..."), LOCTEXT("RenamePaletteToolTip", "Renames the palette."),
							FSlateIcon(FAppStyle::GetAppStyleSetName(), "GenericCommands.Rename"),
							FUIAction(FExecuteAction::CreateLambda([PaletteId]()
							{
								const FContentSourcePalette* Found = FindPalette(PaletteId);
								FString NewName;
								if (Found && PromptForName(LOCTEXT("RenamePaletteTitle", "Rename Palette"), FText::FromString(Found->DisplayName), NewName))
								{
									FindMutablePalette(PaletteId)->DisplayName = NewName;
									FindMutablePalette(PaletteId)->bEdited = true;
									SaveSettings();
									SyncRegistrations();
								}
							})));
						Section.AddMenuEntry("MovePaletteUp", LOCTEXT("MovePaletteUp", "Move Up"), LOCTEXT("MovePaletteUpToolTip", "Moves the palette up in the bar."),
							FSlateIcon(FAppStyle::GetAppStyleSetName(), "Icons.ChevronUp"),
							FUIAction(
								FExecuteAction::CreateLambda([PaletteId]() { MovePalette(PaletteId, -1); }),
								FCanExecuteAction::CreateLambda([PaletteId]() { return CanMovePalette(PaletteId, -1); })));
						Section.AddMenuEntry("MovePaletteDown", LOCTEXT("MovePaletteDown", "Move Down"), LOCTEXT("MovePaletteDownToolTip", "Moves the palette down in the bar."),
							FSlateIcon(FAppStyle::GetAppStyleSetName(), "Icons.ChevronDown"),
							FUIAction(
								FExecuteAction::CreateLambda([PaletteId]() { MovePalette(PaletteId, 1); }),
								FCanExecuteAction::CreateLambda([PaletteId]() { return CanMovePalette(PaletteId, 1); })));
						Section.AddMenuEntry("DeletePalette", LOCTEXT("DeletePalette", "Delete"), LOCTEXT("DeletePaletteToolTip", "Deletes the palette. The items stay where they are."),
							FSlateIcon(FAppStyle::GetAppStyleSetName(), "Icons.Delete"),
							FUIAction(FExecuteAction::CreateLambda([PaletteId]()
							{
								TArray<FContentSourcePalette>& Palettes = UContentSourcePaletteSettings::Get()->Palettes;
								Palettes.RemoveAll([PaletteId](const FContentSourcePalette& Candidate) { return Candidate.Id == PaletteId; });
								GetRegistry().UnsavedSearches.Remove(PaletteId);
								SaveSettings();
								SyncRegistrations();
							})));
					}
					else
					{
						Section.AddMenuEntry("HidePalette", LOCTEXT("HidePalette", "Hide"), LOCTEXT("HidePaletteToolTip", "Hides this built-in palette. Show it again from this menu."),
							FSlateIcon(FAppStyle::GetAppStyleSetName(), "Icons.Hidden"),
							FUIAction(FExecuteAction::CreateLambda([BaseSource = Palette->GetBaseSourceName(), Kind = Palette->GetKind()]()
							{
								SetBuiltInHidden(BaseSource, Kind, /*bHidden*/ true);
							})));
					}
				}
				for (const FName HiddenId : UContentSourcePaletteSettings::Get()->HiddenPalettes)
				{
					FName BaseSource;
					EPaletteKind Kind = EPaletteKind::Recent;
					if (!ParseBuiltInId(HiddenId, BaseSource, Kind))
					{
						continue;
					}
					Section.AddMenuEntry(FName(TEXT("Show.") + HiddenId.ToString()), LOCTEXT("ShowRecent", "Show Recent"), FText(),
						FSlateIcon(FAppStyle::GetAppStyleSetName(), "Icons.Visible"),
						FUIAction(FExecuteAction::CreateLambda([BaseSource, Kind]()
						{
							SetBuiltInHidden(BaseSource, Kind, /*bHidden*/ false);
						})));
				}
				if (HasMissingDefault())
				{
					Section.AddMenuEntry("RestoreDefaultPalettes", LOCTEXT("RestoreDefaultPalettes", "Restore Default Palettes"),
						LOCTEXT("RestoreDefaultPalettesToolTip", "Adds back the default palettes which were deleted."),
						FSlateIcon(FAppStyle::GetAppStyleSetName(), "Icons.Refresh"),
						FUIAction(FExecuteAction::CreateLambda([]()
						{
							SeedDefaults(/*bRestoreDeleted*/ true);
							SyncRegistrations();
						})));
				}
			}));
		}
	} // namespace Local

	FPaletteContentSource::FPaletteContentSource(FName InPaletteId, EPaletteKind InKind, TSharedRef<IContentSource> InBaseSource)
		: PaletteId(InPaletteId)
		, Kind(InKind)
		, BaseSourceName(InBaseSource->GetName())
		, BaseSource(MoveTemp(InBaseSource))
	{
		Local::GetRegistry().LiveSources.Add(this, this);
		// The view of a palette updates on the changes of the rows of the base content source
		BaseSource->OnItemsChanged().AddLambda([this](TConstArrayView<UE::Editor::DataStorage::RowHandle> ChangedItems)
		{
			OnItemsChanged().Broadcast(ChangedItems);
		});
	}

	FPaletteContentSource::~FPaletteContentSource()
	{
		Local::GetRegistry().LiveSources.Remove(this);
	}

	FPaletteContentSource* FPaletteContentSource::Find(const IContentSource* ContentSource)
	{
		return Local::GetRegistry().LiveSources.FindRef(ContentSource);
	}

	FName FPaletteContentSource::GetName()
	{
		return GetContentSourceName(PaletteId);
	}

	TOptional<FLinearColor> FPaletteContentSource::GetSourceBarColor() const
	{
		const FLinearColor* Color = UContentSourcePaletteSettings::Get()->PaletteColors.Find(PaletteId);
		return Color ? *Color : TOptional<FLinearColor>();
	}

	FText FPaletteContentSource::GetDisplayName()
	{
		const FText Name = GetPaletteName(PaletteId);
		return Kind == EPaletteKind::Custom && FindUnsavedSearch(PaletteId) ? FText::Format(LOCTEXT("UnsavedPaletteName", "{0}*"), Name) : Name;
	}

	FSlateIcon FPaletteContentSource::GetIcon()
	{
		FName Icon = Local::DefaultIcon;
		if (const FName* PickedIcon = UContentSourcePaletteSettings::Get()->PaletteIcons.Find(PaletteId))
		{
			Icon = *PickedIcon;
		}
		else if (Kind == EPaletteKind::Recent)
		{
			Icon = "Icons.Recent";
		}
		else if (const FContentSourcePalette* Palette = Local::FindPalette(PaletteId); Palette && !Palette->Icon.IsNone())
		{
			Icon = Palette->Icon;
		}
		return Local::MakePaletteIcon(Icon);
	}

	void FPaletteContentSource::GetAssetViewInitParams(UE::Editor::ContentBrowser::FTableViewerInitParams& OutInitParams)
	{
		// The view keeps the hierarchy for the paths of the rows, and shows no tree for a palette
		BaseSource->GetAssetViewInitParams(OutInitParams);
	}

	void FPaletteContentSource::OnContentSourceEnabled()
	{
		BaseSource->OnContentSourceEnabled();
	}

	void FPaletteContentSource::OnContentSourceDisabled()
	{
		BaseSource->OnContentSourceDisabled();
	}

	bool FPaletteContentSource::OnItemDoubleClicked(UE::Editor::DataStorage::RowHandle Row)
	{
		return BaseSource->OnItemDoubleClicked(Row);
	}

	bool FPaletteContentSource::FillItemContextMenu(FMenuBuilder& MenuBuilder, TConstArrayView<UE::Editor::DataStorage::RowHandle> SelectedRows)
	{
		return BaseSource->FillItemContextMenu(MenuBuilder, SelectedRows);
	}

	bool FPaletteContentSource::GetDragAssetData(UE::Editor::DataStorage::RowHandle Row, FAssetData& OutAssetData) const
	{
		return BaseSource->GetDragAssetData(Row, OutAssetData);
	}

	bool FPaletteContentSource::CanRenameItem(UE::Editor::DataStorage::RowHandle InRow, const FString* InNewName, FText* OutError) const
	{
		return BaseSource->CanRenameItem(InRow, InNewName, OutError);
	}

	TSharedRef<UE::Editor::ContentBrowser::FItemEditResult> FPaletteContentSource::RenameItem(UE::Editor::DataStorage::RowHandle InRow, const FString& InNewName) const
	{
		return BaseSource->RenameItem(InRow, InNewName);
	}

	bool FPaletteContentSource::CanDuplicateItem(UE::Editor::DataStorage::RowHandle InRow, const FString* InNewName, FText* OutError) const
	{
		return BaseSource->CanDuplicateItem(InRow, InNewName, OutError);
	}

	TSharedRef<UE::Editor::ContentBrowser::FItemEditResult> FPaletteContentSource::BulkDuplicateItems(TConstArrayView<UE::Editor::DataStorage::RowHandle> InRows, TConstArrayView<FString> InNewNames) const
	{
		return BaseSource->BulkDuplicateItems(InRows, InNewNames);
	}

	bool FPaletteContentSource::CanDeleteItem(UE::Editor::DataStorage::RowHandle InRow, FText* OutError) const
	{
		return BaseSource->CanDeleteItem(InRow, OutError);
	}

	TSharedRef<UE::Editor::ContentBrowser::FItemEditResult> FPaletteContentSource::BulkDeleteItems(TConstArrayView<UE::Editor::DataStorage::RowHandle> InRows) const
	{
		return BaseSource->BulkDeleteItems(InRows);
	}

	bool FPaletteContentSource::CanMoveItem(UE::Editor::DataStorage::RowHandle InRow, UE::Editor::DataStorage::RowHandle InTargetLocation, FText* OutError) const
	{
		return BaseSource->CanMoveItem(InRow, InTargetLocation, OutError);
	}

	TSharedRef<UE::Editor::ContentBrowser::FItemEditResult> FPaletteContentSource::BulkMoveItems(TConstArrayView<UE::Editor::DataStorage::RowHandle> InRows, UE::Editor::DataStorage::RowHandle InTargetLocation) const
	{
		return BaseSource->BulkMoveItems(InRows, InTargetLocation);
	}

	bool FPaletteContentSource::CanCopyItem(UE::Editor::DataStorage::RowHandle InRow, UE::Editor::DataStorage::RowHandle InTargetLocation, FText* OutError) const
	{
		return BaseSource->CanCopyItem(InRow, InTargetLocation, OutError);
	}

	TSharedRef<UE::Editor::ContentBrowser::FItemEditResult> FPaletteContentSource::BulkCopyItems(TConstArrayView<UE::Editor::DataStorage::RowHandle> InRows, UE::Editor::DataStorage::RowHandle InTargetLocation) const
	{
		return BaseSource->BulkCopyItems(InRows, InTargetLocation);
	}

	TArray<FString> FPaletteContentSource::GetQuerySuggestions(FStringView Key) const
	{
		return BaseSource->GetQuerySuggestions(Key);
	}

	TSharedPtr<SWidget> FPaletteContentSource::MakeFilterMenu(TFunction<TArray<FString>()> GetSearchBadges, TFunction<void(TConstArrayView<FString> Badges)> SetSearchBadges) const
	{
		return BaseSource->MakeFilterMenu(MoveTemp(GetSearchBadges), MoveTemp(SetSearchBadges));
	}

	TOptional<UE::Editor::ContentBrowser::FSearchFilter> FPaletteContentSource::MakeSearchFilter(FStringView Key, FStringView Value) const
	{
		return BaseSource->MakeSearchFilter(Key, Value);
	}

	void Startup()
	{
		Local::FRegistry& Registry = Local::GetRegistry();
		Local::ReadConfig();
		Local::SeedDefaults(/*bRestoreDeleted*/ false);
		Registry.bIsStarted = true;
		Registry.FactoriesChangedHandle = IContentBrowserSingleton::Get().OnContentSourceFactoriesChanged().AddLambda([]()
		{
			Local::SyncRegistrations();
		});
		Local::ExtendBarMenu();
		RegisterPlaceMenu();
		Local::SyncRegistrations();
	}

	void Shutdown()
	{
		Local::FRegistry& Registry = Local::GetRegistry();
		if (!Registry.bIsStarted)
		{
			return;
		}
		Registry.bIsStarted = false;
		if (FModuleManager::Get().IsModuleLoaded(TEXT("ContentBrowser")))
		{
			IContentBrowserSingleton* ContentBrowser = &IContentBrowserSingleton::Get();
			ContentBrowser->OnContentSourceFactoriesChanged().Remove(Registry.FactoriesChangedHandle);
			for (const TPair<FName, FString>& Registered : Registry.Registered)
			{
				ContentBrowser->UnregisterContentSourceFactory(Registered.Key);
			}
		}
		Registry.Registered.Reset();
		if (UToolMenus* ToolMenus = UToolMenus::TryGet())
		{
			if (UToolMenu* Menu = ToolMenus->ExtendMenu(UE::Editor::ContentBrowser::ContentSourcesBarContextMenuName))
			{
				Menu->RemoveSection("Palettes");
			}
		}
		UnregisterPlaceMenu();
	}

	FName GetContentSourceName(FName PaletteId)
	{
		return FName(Local::NamePrefix + PaletteId.ToString());
	}

	FText GetPaletteName(FName PaletteId)
	{
		FName BaseSource;
		EPaletteKind Kind = EPaletteKind::Recent;
		if (Local::ParseBuiltInId(PaletteId, BaseSource, Kind) && Kind == EPaletteKind::Recent)
		{
			return LOCTEXT("RecentPalette", "Recent");
		}
		const FContentSourcePalette* Palette = Local::FindPalette(PaletteId);
		return Palette ? FText::FromString(Palette->DisplayName) : FText::FromName(PaletteId);
	}

	TOptional<FPaletteContents> GetContents(FName PaletteId)
	{
		FName BaseSource;
		EPaletteKind Kind = EPaletteKind::Recent;
		if (Local::ParseBuiltInId(PaletteId, BaseSource, Kind))
		{
			FPaletteContents Contents{ .Kind = Kind };
			if (Kind == EPaletteKind::Recent)
			{
				const FContentSourcePaletteRecent* Recent = UContentSourcePaletteSettings::Get()->Recent.Find(BaseSource);
				Contents.PathKeys = Recent ? Recent->PathKeys : TArray<FString>();
			}
			// The view reads the favorites of the base content source itself
			return Contents;
		}
		const FContentSourcePalette* Palette = Local::FindPalette(PaletteId);
		if (!Palette)
		{
			return {};
		}
		FPaletteContents Contents{ .Kind = EPaletteKind::Custom, .SearchQueries = Palette->SearchQueries, .SearchText = Palette->SearchText,
			.SearchPills = Palette->SearchPills };
		if (Local::ListsPickedItems(*Palette))
		{
			Contents.PathKeys = Palette->PathKeys;
		}
		return Contents;
	}

	FOnPaletteContentsChanged& OnPaletteContentsChanged()
	{
		return Local::GetRegistry().ContentsChanged;
	}

	const FUnsavedPaletteSearch* FindUnsavedSearch(FName PaletteId)
	{
		return Local::GetRegistry().UnsavedSearches.Find(PaletteId);
	}

	void SetUnsavedSearch(FName PaletteId, TOptional<FUnsavedPaletteSearch> Search)
	{
		if (Search.IsSet())
		{
			Local::GetRegistry().UnsavedSearches.Add(PaletteId, MoveTemp(Search.GetValue()));
		}
		else
		{
			Local::GetRegistry().UnsavedSearches.Remove(PaletteId);
		}
	}

	bool CanSaveUnsavedSearch(FName PaletteId)
	{
		// A palette with no search lists picked items, so an emptied search is not saved
		const FUnsavedPaletteSearch* Search = FindUnsavedSearch(PaletteId);
		return Search && (!Search->SearchText.IsEmpty()
			|| Search->SearchQueries.ContainsByPredicate([Search](const FString& Query) { return !Search->InactiveSearchQueries.Contains(Query); })
			|| Search->SearchPills.ContainsByPredicate([](const FNavigableContentViewSearchPill& Pill) { return Pill.bIsActive; }));
	}

	void SaveUnsavedSearch(FName PaletteId)
	{
		FUnsavedPaletteSearch Search;
		if (!CanSaveUnsavedSearch(PaletteId) || !Local::GetRegistry().UnsavedSearches.RemoveAndCopyValue(PaletteId, Search))
		{
			return;
		}
		if (FContentSourcePalette* Palette = Local::FindMutablePalette(PaletteId))
		{
			Search.SearchQueries.RemoveAll([&Search](const FString& Query) { return Search.InactiveSearchQueries.Contains(Query); });
			Palette->SearchQueries = MoveTemp(Search.SearchQueries);
			Palette->SearchText = MoveTemp(Search.SearchText);
			// The pills keep their state, as the user turns them on and off
			Palette->SearchPills = MoveTemp(Search.SearchPills);
			Palette->bEdited = true;
			Local::SaveSettings();
		}
		Local::NotifyContentsChanged(PaletteId);
	}

	void RevertUnsavedSearch(FName PaletteId)
	{
		if (Local::GetRegistry().UnsavedSearches.Remove(PaletteId) > 0)
		{
			Local::NotifyContentsChanged(PaletteId);
		}
	}

	bool IsBuiltInShown(FName BaseSource, EPaletteKind Kind)
	{
		return Local::GetRegistry().BuiltInSources.Contains(BaseSource)
			&& !UContentSourcePaletteSettings::Get()->HiddenPalettes.Contains(Local::MakeBuiltInId(BaseSource, Kind));
	}

	void SetBuiltInHidden(FName BaseSource, EPaletteKind Kind, bool bHidden)
	{
		TArray<FName>& Hidden = UContentSourcePaletteSettings::Get()->HiddenPalettes;
		const FName Id = Local::MakeBuiltInId(BaseSource, Kind);
		if (bHidden)
		{
			Hidden.AddUnique(Id);
		}
		else
		{
			Hidden.Remove(Id);
		}
		Local::SaveSettings();
		Local::SyncRegistrations();
	}

	void SyncWithSettings()
	{
		Local::SyncRegistrations();
	}

	bool IsPathQuery(FStringView Query)
	{
		Query.RemovePrefix(Query.StartsWith(TEXTVIEW("not("), ESearchCase::IgnoreCase) ? 4 : 0);
		int32 KeyLen = 0;
		while (KeyLen < Query.Len() && Query[KeyLen] != TEXT(':') && Query[KeyLen] != TEXT('=') && Query[KeyLen] != TEXT('!'))
		{
			++KeyLen;
		}
		return KeyLen < Query.Len() && Query.Left(KeyLen).Equals(TEXTVIEW("path"), ESearchCase::IgnoreCase);
	}

	FName CreatePalette(FName BaseSource, const FString& DisplayName, TArray<FString> SearchQueries, FString SearchText, TArray<FString> PathKeys,
		TArray<FNavigableContentViewSearchPill> SearchPills)
	{
		const FName Id(*FString::Printf(TEXT("User_%s"), *FGuid::NewGuid().ToString(EGuidFormats::Short)));
		UContentSourcePaletteSettings::Get()->Palettes.Add({
			.Id = Id,
			.DisplayName = DisplayName,
			.BaseSource = BaseSource,
			.SearchQueries = MoveTemp(SearchQueries),
			.SearchText = MoveTemp(SearchText),
			.SearchPills = MoveTemp(SearchPills),
			.PathKeys = MoveTemp(PathKeys) });
		Local::SaveSettings();
		Local::SyncRegistrations();
		return Id;
	}

	TArray<FContentSourcePalette> GetPickedPalettes(FName BaseSource)
	{
		TArray<FContentSourcePalette> Picked;
		for (const FContentSourcePalette& Palette : UContentSourcePaletteSettings::Get()->Palettes)
		{
			if (Palette.BaseSource == BaseSource && Local::ListsPickedItems(Palette))
			{
				Picked.Add(Palette);
			}
		}
		return Picked;
	}

	void AddToPalette(FName PaletteId, TConstArrayView<FString> PathKeys)
	{
		if (FContentSourcePalette* Palette = Local::FindMutablePalette(PaletteId))
		{
			Palette->bEdited = true;
			for (const FString& PathKey : PathKeys)
			{
				if (!Palette->PathKeys.ContainsByPredicate([&PathKey](const FString& Key) { return Key.Equals(PathKey, ESearchCase::CaseSensitive); }))
				{
					Palette->PathKeys.Add(PathKey);
				}
			}
			Local::SaveSettings();
			Local::NotifyContentsChanged(PaletteId);
		}
	}

	namespace Local
	{
		/** The index in Palettes of the custom palette in the bar next to PaletteId in Direction, or INDEX_NONE */
		int32 FindMoveTarget(FName PaletteId, int32 Direction, int32& OutIndex)
		{
			const TArray<FContentSourcePalette>& Palettes = UContentSourcePaletteSettings::Get()->Palettes;
			OutIndex = Palettes.IndexOfByPredicate([PaletteId](const FContentSourcePalette& Palette) { return Palette.Id == PaletteId; });
			if (OutIndex == INDEX_NONE || (Direction != -1 && Direction != 1))
			{
				return INDEX_NONE;
			}
			// A palette whose base source is not in the bar is not shown, so the move skips it
			for (int32 Index = OutIndex + Direction; Palettes.IsValidIndex(Index); Index += Direction)
			{
				if (IsFactoryRegistered(GetContentSourceName(Palettes[Index].Id)))
				{
					return Index;
				}
			}
			return INDEX_NONE;
		}
	}

	bool CanMovePalette(FName PaletteId, int32 Direction)
	{
		int32 Index = INDEX_NONE;
		return Local::FindMoveTarget(PaletteId, Direction, Index) != INDEX_NONE;
	}

	bool MovePalette(FName PaletteId, int32 Direction)
	{
		int32 Index = INDEX_NONE;
		const int32 Target = Local::FindMoveTarget(PaletteId, Direction, Index);
		if (Target == INDEX_NONE)
		{
			return false;
		}
		TArray<FContentSourcePalette>& Palettes = UContentSourcePaletteSettings::Get()->Palettes;
		FContentSourcePalette Moved = MoveTemp(Palettes[Index]);
		Palettes.RemoveAt(Index);
		Palettes.Insert(MoveTemp(Moved), Target);
		Local::SaveSettings();
		Local::SyncRegistrations();
		return true;
	}

	void RemoveFromPalette(FName PaletteId, TConstArrayView<FString> PathKeys)
	{
		if (FContentSourcePalette* Palette = Local::FindMutablePalette(PaletteId))
		{
			Palette->bEdited = true;
			Palette->PathKeys.RemoveAll([PathKeys](const FString& Key)
			{
				return PathKeys.ContainsByPredicate([&Key](const FString& Removed) { return Key.Equals(Removed, ESearchCase::CaseSensitive); });
			});
			Local::SaveSettings();
			Local::NotifyContentsChanged(PaletteId);
		}
	}

	void AddRecent(FName BaseSource, TConstArrayView<FString> PathKeys)
	{
		TArray<FString>& Recent = UContentSourcePaletteSettings::Get()->Recent.FindOrAdd(BaseSource).PathKeys;
		for (int32 Index = PathKeys.Num() - 1; Index >= 0; --Index)
		{
			const FString& PathKey = PathKeys[Index];
			Recent.RemoveAll([&PathKey](const FString& Key) { return Key.Equals(PathKey, ESearchCase::CaseSensitive); });
			Recent.Insert(PathKey, 0);
		}
		if (Recent.Num() > Local::MaxRecentItems)
		{
			Recent.SetNum(Local::MaxRecentItems);
		}
		Local::SaveSettings();
		Local::NotifyContentsChanged(Local::MakeBuiltInId(BaseSource, EPaletteKind::Recent));
	}

	void RemoveRecent(FName BaseSource, TConstArrayView<FString> PathKeys)
	{
		if (FContentSourcePaletteRecent* Recent = UContentSourcePaletteSettings::Get()->Recent.Find(BaseSource))
		{
			Recent->PathKeys.RemoveAll([PathKeys](const FString& Key)
			{
				return PathKeys.ContainsByPredicate([&Key](const FString& Removed) { return Key.Equals(Removed, ESearchCase::CaseSensitive); });
			});
			Local::SaveSettings();
			Local::NotifyContentsChanged(Local::MakeBuiltInId(BaseSource, EPaletteKind::Recent));
		}
	}

	void RenamePathKeys(FName BaseSource, FStringView OldPathKey, FStringView NewPathKey)
	{
		const bool bIsFolder = OldPathKey.EndsWith(TEXT('/'));
		auto Rename = [OldPathKey, NewPathKey, bIsFolder](TArray<FString>& PathKeys)
		{
			bool bIsChanged = false;
			for (FString& PathKey : PathKeys)
			{
				const bool bIsBelow = bIsFolder
					? FStringView(PathKey).StartsWith(OldPathKey, ESearchCase::CaseSensitive)
					: FStringView(PathKey).Equals(OldPathKey, ESearchCase::CaseSensitive);
				if (bIsBelow)
				{
					PathKey = FString(NewPathKey) + PathKey.RightChop(OldPathKey.Len());
					bIsChanged = true;
				}
			}
			// A key can move onto one the list has, as a rename onto the path of a deleted item. The first stays
			if (bIsChanged)
			{
				TSet<FString> Seen;
				PathKeys.RemoveAll([&Seen](const FString& PathKey)
				{
					bool bIsAlreadyInSet = false;
					Seen.Add(PathKey, &bIsAlreadyInSet);
					return bIsAlreadyInSet;
				});
			}
			return bIsChanged;
		};
		UContentSourcePaletteSettings* Settings = UContentSourcePaletteSettings::Get();
		TArray<FName> Changed;
		for (FContentSourcePalette& Palette : Settings->Palettes)
		{
			if (Palette.BaseSource == BaseSource && Rename(Palette.PathKeys))
			{
				Changed.Add(Palette.Id);
			}
		}
		if (FContentSourcePaletteRecent* Recent = Settings->Recent.Find(BaseSource); Recent && Rename(Recent->PathKeys))
		{
			Changed.Add(Local::MakeBuiltInId(BaseSource, EPaletteKind::Recent));
		}
		if (!Changed.IsEmpty())
		{
			Local::SaveSettings();
			for (const FName Id : Changed)
			{
				Local::NotifyContentsChanged(Id);
			}
		}
	}

	bool PromptForName(const FText& Title, const FText& InitialName, FString& OutName)
	{
		if (!FSlateApplication::IsInitialized())
		{
			return false;
		}
		bool bAccepted = false;
		TSharedPtr<SEditableTextBox> TextBox;
		const TSharedRef<SWindow> Window = SNew(SWindow)
			.Title(Title)
			.SizingRule(ESizingRule::Autosized)
			.SupportsMinimize(false)
			.SupportsMaximize(false);
		auto Accept = [&bAccepted, &TextBox, &Window]()
		{
			bAccepted = !TextBox->GetText().IsEmptyOrWhitespace();
			if (bAccepted)
			{
				Window->RequestDestroyWindow();
			}
		};
		Window->SetContent(
			SNew(SBorder)
			.BorderImage(FAppStyle::GetBrush("Brushes.Panel"))
			.Padding(12.f)
			[
				SNew(SVerticalBox)
				+ SVerticalBox::Slot()
				.AutoHeight()
				[
					SNew(SBox)
					.MinDesiredWidth(320.f)
					[
						SAssignNew(TextBox, SEditableTextBox)
						.Text(InitialName)
						.SelectAllTextWhenFocused(true)
						.OnTextCommitted_Lambda([&Accept](const FText&, ETextCommit::Type CommitType)
						{
							if (CommitType == ETextCommit::OnEnter)
							{
								Accept();
							}
						})
					]
				]
				+ SVerticalBox::Slot()
				.AutoHeight()
				.HAlign(HAlign_Right)
				.Padding(0.f, 12.f, 0.f, 0.f)
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot()
					.AutoWidth()
					[
						SNew(SButton)
						.ButtonStyle(&FAppStyle::Get().GetWidgetStyle<FButtonStyle>("PrimaryButton"))
						.Text(LOCTEXT("PromptOk", "OK"))
						.OnClicked_Lambda([&Accept]()
						{
							Accept();
							return FReply::Handled();
						})
					]
					+ SHorizontalBox::Slot()
					.AutoWidth()
					.Padding(8.f, 0.f, 0.f, 0.f)
					[
						SNew(SButton)
						.Text(LOCTEXT("PromptCancel", "Cancel"))
						.OnClicked_Lambda([&Window]()
						{
							Window->RequestDestroyWindow();
							return FReply::Handled();
						})
					]
				]
			]);
		Window->SetWidgetToFocusOnActivate(TextBox);
		FSlateApplication::Get().AddModalWindow(Window, FSlateApplication::Get().GetActiveTopLevelRegularWindow());
		if (bAccepted)
		{
			OutName = TextBox->GetText().ToString().TrimStartAndEnd();
		}
		return bAccepted;
	}
}

namespace TedsContentBrowser::Private
{
	FScopedAssetRows::FScopedAssetRows(TConstArrayView<FAssetData> Assets)
	{
		using namespace UE::Editor::DataStorage;

		ICoreProvider* Storage = GetMutableDataStorageFeature<ICoreProvider>(StorageFeatureName);
		if (!Storage)
		{
			return;
		}
		static const FName TableName(TEXT("ContentSourceDrag_ClassAssetTable"));
		for (const FAssetData& Asset : Assets)
		{
			const FSoftObjectPath Path = Asset.GetSoftObjectPath();
			if (Storage->LookupMappedRow(UE::Editor::AssetData::MappingDomain, FMapKeyView(FMapKey(Path))) != InvalidRowHandle)
			{
				continue;
			}
			TableHandle Table = Storage->FindTable(TableName);
			if (Table == InvalidTableHandle)
			{
				Table = Storage->RegisterTable<FAssetDataColumn_Experimental, FAssetClassColumn>(TableName);
			}
			const RowHandle Row = Storage->AddRow(Table);
			Storage->AddColumn(Row, FAssetDataColumn_Experimental{ .AssetData = Asset });
			Storage->AddColumn(Row, FAssetClassColumn{ .ClassPath = Asset.AssetClassPath });
			Storage->MapRow(UE::Editor::AssetData::MappingDomain, FMapKey(Path), Row);
			AddedRows.Emplace(Path, Row);
		}
	}

	FScopedAssetRows::~FScopedAssetRows()
	{
		using namespace UE::Editor::DataStorage;

		ICoreProvider* Storage = AddedRows.IsEmpty() ? nullptr : GetMutableDataStorageFeature<ICoreProvider>(StorageFeatureName);
		if (!Storage)
		{
			return;
		}
		TArray<RowHandle> Rows;
		for (const TPair<FSoftObjectPath, RowHandle>& Added : AddedRows)
		{
			Storage->RemoveRowMapping(UE::Editor::AssetData::MappingDomain, FMapKeyView(FMapKey(Added.Key)));
			Rows.Add(Added.Value);
		}
		Storage->BatchRemoveRows(Rows);
	}

	TSharedRef<FContentSourceAssetDragDropOp> FContentSourceAssetDragDropOp::New(TArray<FAssetData> Assets, FName BaseSource, TArray<FString> PathKeys,
		FContentSourceDraggedRows DraggedRows)
	{
		TSharedRef<FContentSourceAssetDragDropOp> Operation = MakeShared<FContentSourceAssetDragDropOp>();
		Operation->BaseSource = BaseSource;
		Operation->PathKeys = MoveTemp(PathKeys);
		Operation->DraggedRows = MoveTemp(DraggedRows);
		// The drop operations of the viewports read the dragged asset from its TEDS asset row, which a class has not
		Operation->AddedAssetRows = MakeUnique<FScopedAssetRows>(Assets);
		Operation->Init(MoveTemp(Assets), TArray<FString>(), TScriptInterface<IAssetFactoryInterface>());
		Operation->Construct();
		return Operation;
	}

	FContentSourceAssetDragDropOp::~FContentSourceAssetDragDropOp() = default;

	void FContentSourceAssetDragDropOp::OnDrop(bool bDropWasHandled, const FPointerEvent& MouseEvent)
	{
		FAssetDragDropOp::OnDrop(bDropWasHandled, MouseEvent);
		if (bDropWasHandled && !PathKeys.IsEmpty())
		{
			Palettes::AddRecent(BaseSource, PathKeys);
		}
	}

	bool FContentSourceAssetDragDropOp::HasFolders() const
	{
		return !DraggedRows.LocationNames.IsEmpty() || FAssetDragDropOp::HasFolders();
	}

	int32 FContentSourceAssetDragDropOp::GetTotalCount() const
	{
		// The count holds the rows with no asset, which a level viewport does not place, as FAssetDragDropOp::GetTotalCount holds the folders
		return FAssetDragDropOp::GetTotalCount() + DraggedRows.LocationNames.Num() + DraggedRows.ItemNames.Num();
	}

	FText FContentSourceAssetDragDropOp::GetFirstItemText() const
	{
		if (HasAssets())
		{
			return FAssetDragDropOp::GetFirstItemText();
		}
		if (!DraggedRows.LocationNames.IsEmpty())
		{
			return DraggedRows.LocationNames[0];
		}
		return DraggedRows.ItemNames.IsEmpty() ? FAssetDragDropOp::GetFirstItemText() : DraggedRows.ItemNames[0];
	}

	TSharedRef<FContentSourceRowDragDropOp> FContentSourceRowDragDropOp::New(FName BaseSource, FContentSourceDraggedRows DraggedRows)
	{
		TSharedRef<FContentSourceRowDragDropOp> Operation = MakeShared<FContentSourceRowDragDropOp>();
		Operation->BaseSource = BaseSource;
		Operation->DraggedRows = MoveTemp(DraggedRows);
		// The text names a location before an item, as FContentSourceAssetDragDropOp::GetFirstItemText does
		TArray<FText> Names = Operation->DraggedRows.LocationNames;
		Names.Append(Operation->DraggedRows.ItemNames);
		if (Names.Num() > 1)
		{
			Operation->CurrentHoverText = FText::Format(LOCTEXT("ContentSourceRowDragText_Fmt", "{0} and {1} more"), Names[0], Names.Num() - 1);
		}
		else if (Names.Num() == 1)
		{
			Operation->CurrentHoverText = Names[0];
		}
		Operation->SetupDefaults();
		Operation->Construct();
		return Operation;
	}

	TSharedRef<FDragDropOperation> MakeContentSourceDragDropOp(TArray<FAssetData> Assets, FName BaseSource, TArray<FString> PathKeys,
		FContentSourceDraggedRows DraggedRows)
	{
		if (Assets.IsEmpty())
		{
			return FContentSourceRowDragDropOp::New(BaseSource, MoveTemp(DraggedRows));
		}
		return FContentSourceAssetDragDropOp::New(MoveTemp(Assets), BaseSource, MoveTemp(PathKeys), MoveTemp(DraggedRows));
	}
}

#undef LOCTEXT_NAMESPACE
