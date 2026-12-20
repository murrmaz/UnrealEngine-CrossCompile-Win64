// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/Build.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "ContentSources/IContentSource.h"
#include "IContentBrowserSingleton.h"
#include "Misc/AutomationTest.h"
#include "Palettes/ContentSourcePalettes.h"
#include "Editor/EditorFeatures.h"
#include "Palettes/PalettePlaceMenu.h"
#include "ToolMenus.h"

namespace TedsContentBrowser::Private::Palettes::Tests
{
	/** The names of the content sources of the bar, in its order */
	static TArray<FName> GetBarNames()
	{
		TArray<FName> Names;
		IContentBrowserSingleton::Get().ForEachContentSourceFactory([&Names](const FName& Name, const IContentBrowserSingleton::FContentSourceFactory&)
		{
			Names.Add(Name);
		});
		return Names;
	}

	static const FName VerseSource(TEXT("VerseContentSource"));
}

BEGIN_DEFINE_SPEC(FContentSourcePaletteSpec, "VEI.TedsContentBrowser.Palettes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	// The settings of the user before each test, put back after it
	TArray<FContentSourcePalette> SavedPalettes;
	TArray<FName> SavedHidden;
	TMap<FName, FContentSourcePaletteRecent> SavedRecent;
END_DEFINE_SPEC(FContentSourcePaletteSpec)

void FContentSourcePaletteSpec::Define()
{
	using namespace TedsContentBrowser::Private::Palettes;
	using namespace TedsContentBrowser::Private::Palettes::Tests;

	BeforeEach([this]()
	{
		UContentSourcePaletteSettings* Settings = UContentSourcePaletteSettings::Get();
		SavedPalettes = Settings->Palettes;
		SavedHidden = Settings->HiddenPalettes;
		SavedRecent = Settings->Recent;
	});

	AfterEach([this]()
	{
		UContentSourcePaletteSettings* Settings = UContentSourcePaletteSettings::Get();
		Settings->Palettes = SavedPalettes;
		Settings->HiddenPalettes = SavedHidden;
		Settings->Recent = SavedRecent;
		Settings->SaveConfig();
		SyncWithSettings();
	});

	It("saves a search as a palette after the other entries of the bar", [this]()
	{
		const TArray<FName> BarBefore = GetBarNames();
		if (!BarBefore.Contains(VerseSource))
		{
			AddInfo(TEXT("SKIPPED: needs the Verse Content Browser."));
			return;
		}
		const FName Id = CreatePalette(VerseSource, TEXT("Test lights"), { TEXT("component:light_component") }, FString(), {});
		const TArray<FName> Bar = GetBarNames();
		const int32 PaletteIndex = Bar.IndexOfByKey(GetContentSourceName(Id));
		TestTrue(TEXT("The palette is in the bar"), PaletteIndex != INDEX_NONE);
		TestTrue(TEXT("After the Verse source"), PaletteIndex > Bar.IndexOfByKey(VerseSource));
		TestEqual(TEXT("Last"), PaletteIndex, Bar.Num() - 1);
		const TOptional<FPaletteContents> Contents = GetContents(Id);
		if (TestTrue(TEXT("Has contents"), Contents.IsSet()))
		{
			TestEqual(TEXT("The saved badge"), Contents->SearchQueries, TArray<FString>({ TEXT("component:light_component") }));
			TestFalse(TEXT("A search lists no picked items"), Contents->PathKeys.IsSet());
		}
	});

	It("saves the pills of a search with their state", [this]()
	{
		FNavigableContentViewSearchPill On;
		On.Queries = { TEXT("component:light_component"), TEXT("not(<specifier>:abstract)") };
		On.bIsActive = true;
		FNavigableContentViewSearchPill Off;
		Off.Queries = { TEXT("kind:class") };
		const FName Id = CreatePalette(VerseSource, TEXT("Pills"), {}, FString(), {}, { On, Off });
		const TOptional<FPaletteContents> Contents = GetContents(Id);
		if (TestTrue(TEXT("Has contents"), Contents.IsSet()))
		{
			TestTrue(TEXT("The saved pills"), Contents->SearchPills == TArray<FNavigableContentViewSearchPill>({ On, Off }));
			TestFalse(TEXT("A search of pills lists no picked items"), Contents->PathKeys.IsSet());
		}
	});

	It("tells the path queries, which a palette keeps as badges", [this]()
	{
		TestTrue(TEXT("A path"), IsPathQuery(TEXT("path:/UnrealEngine.com/BasicShapes")));
		TestTrue(TEXT("A hidden path"), IsPathQuery(TEXT("not(path:/Game)")));
		TestTrue(TEXT("Another case and sign"), IsPathQuery(TEXT("Path!=/Game")));
		TestFalse(TEXT("Another key"), IsPathQuery(TEXT("component:mesh_component")));
		TestFalse(TEXT("A key which starts with path"), IsPathQuery(TEXT("paths:/Game")));
		TestFalse(TEXT("A word"), IsPathQuery(TEXT("path")));
	});

	It("moves a custom palette up and down in the bar", [this]()
	{
		if (!GetBarNames().Contains(VerseSource))
		{
			AddInfo(TEXT("SKIPPED: needs the Verse Content Browser."));
			return;
		}
		const FName First = CreatePalette(VerseSource, TEXT("First"), { TEXT("kind:class") }, FString(), {});
		const FName Second = CreatePalette(VerseSource, TEXT("Second"), { TEXT("kind:module") }, FString(), {});
		auto BarIndex = [](FName Id) { return GetBarNames().IndexOfByKey(GetContentSourceName(Id)); };
		TestTrue(TEXT("Created in order"), BarIndex(First) < BarIndex(Second));
		TestFalse(TEXT("The last cannot move down"), CanMovePalette(Second, 1));
		TestTrue(TEXT("Moved up"), MovePalette(Second, -1));
		TestTrue(TEXT("Second is before First"), BarIndex(Second) < BarIndex(First));
		TestTrue(TEXT("Moved back down"), MovePalette(Second, 1));
		TestTrue(TEXT("Back in order"), BarIndex(First) < BarIndex(Second));
		TestFalse(TEXT("A built-in does not move"), CanMovePalette(FName(TEXT("VerseContentSource.Recent")), -1));
	});

	It("lists the picked items of a palette in their order", [this]()
	{
		const FName Id = CreatePalette(VerseSource, TEXT("Picked"), {}, FString(), { TEXT("/A.com/M/b"), TEXT("/A.com/M/a") });
		AddToPalette(Id, { TEXT("/A.com/M/a"), TEXT("/A.com/M/c") });
		const TOptional<FPaletteContents> Contents = GetContents(Id);
		if (TestTrue(TEXT("Has picked items"), Contents.IsSet() && Contents->PathKeys.IsSet()))
		{
			TestEqual(TEXT("Each item once, new ones last"), Contents->PathKeys.GetValue(), TArray<FString>({ TEXT("/A.com/M/b"), TEXT("/A.com/M/a"), TEXT("/A.com/M/c") }));
		}
		RemoveFromPalette(Id, { TEXT("/A.com/M/b") });
		TestEqual(TEXT("Removed"), GetContents(Id)->PathKeys.GetValue(), TArray<FString>({ TEXT("/A.com/M/a"), TEXT("/A.com/M/c") }));
		RemoveFromPalette(Id, { TEXT("/A.com/M/a"), TEXT("/A.com/M/c") });
		const TOptional<FPaletteContents> Emptied = GetContents(Id);
		TestTrue(TEXT("An emptied palette lists no item, not the whole source"), Emptied.IsSet() && Emptied->PathKeys.IsSet() && Emptied->PathKeys->IsEmpty());
		TestTrue(TEXT("Offered by Add to Palette"), GetPickedPalettes(VerseSource).ContainsByPredicate([Id](const FContentSourcePalette& Palette) { return Palette.Id == Id; }));
	});

	It("moves the picked and recent items of a renamed folder", [this]()
	{
		const FName Id = CreatePalette(VerseSource, TEXT("Renamed"), {}, FString(), { TEXT("/A.com/Old/x"), TEXT("/A.com/Other/y") });
		AddRecent(VerseSource, { TEXT("/A.com/Old/x") });
		RenamePathKeys(VerseSource, TEXT("/A.com/Old/"), TEXT("/A.com/New/"));
		const TArray<FString> Moved = GetContents(Id)->PathKeys.GetValue();
		// Path keys match case-sensitively, which TestEqual of strings does not check
		TestTrue(TEXT("The picked item moved"), Moved.Num() == 2 && Moved[0].Equals(TEXT("/A.com/New/x"), ESearchCase::CaseSensitive) && Moved[1].Equals(TEXT("/A.com/Other/y"), ESearchCase::CaseSensitive));
		const TArray<FString> MovedRecent = UContentSourcePaletteSettings::Get()->Recent.FindRef(VerseSource).PathKeys;
		TestTrue(TEXT("The recent item moved"), !MovedRecent.IsEmpty() && MovedRecent[0].Equals(TEXT("/A.com/New/x"), ESearchCase::CaseSensitive));
		AddToPalette(Id, { TEXT("/A.com/Gone/x") });
		RenamePathKeys(VerseSource, TEXT("/A.com/Gone/"), TEXT("/A.com/New/"));
		TestEqual(TEXT("A key renamed onto one the palette has is kept once"), GetContents(Id)->PathKeys->Num(), 2);
	});

	It("keeps the latest placed items first, at most 20", [this]()
	{
		UContentSourcePaletteSettings::Get()->Recent.Remove(VerseSource);
		for (int32 Index = 0; Index < 25; ++Index)
		{
			AddRecent(VerseSource, { FString::Printf(TEXT("/A.com/M/i%d"), Index) });
		}
		AddRecent(VerseSource, { TEXT("/A.com/M/i10") });
		const TArray<FString>& Recent = UContentSourcePaletteSettings::Get()->Recent.FindRef(VerseSource).PathKeys;
		if (!TestEqual(TEXT("At most 20"), Recent.Num(), 20))
		{
			return;
		}
		TestEqual(TEXT("The latest first"), Recent[0], FString(TEXT("/A.com/M/i10")));
		TestEqual(TEXT("Then the one before"), Recent[1], FString(TEXT("/A.com/M/i24")));
		RemoveRecent(VerseSource, { TEXT("/A.com/M/i10") });
		const TArray<FString> AfterRemove = UContentSourcePaletteSettings::Get()->Recent.FindRef(VerseSource).PathKeys;
		TestTrue(TEXT("Removed"), !AfterRemove.IsEmpty() && AfterRemove[0] == TEXT("/A.com/M/i24"));
	});

	It("hides and shows the built-in palettes", [this]()
	{
		if (!GetBarNames().Contains(VerseSource) || !GetContents(FName(TEXT("VerseContentSource.Recent"))).IsSet())
		{
			AddInfo(TEXT("SKIPPED: needs the Verse Content Browser and its palette config."));
			return;
		}
		const FName RecentName = GetContentSourceName(FName(TEXT("VerseContentSource.Recent")));
		SetBuiltInHidden(VerseSource, EPaletteKind::Recent, /*bHidden*/ false);
		TestTrue(TEXT("Recent is in the bar"), GetBarNames().Contains(RecentName));
		SetBuiltInHidden(VerseSource, EPaletteKind::Recent, /*bHidden*/ true);
		TestFalse(TEXT("Hidden"), GetBarNames().Contains(RecentName));
		TestFalse(TEXT("Not shown"), IsBuiltInShown(VerseSource, EPaletteKind::Recent));
		SetBuiltInHidden(VerseSource, EPaletteKind::Recent, /*bHidden*/ false);
		const TArray<FName> Bar = GetBarNames();
		TestTrue(TEXT("Back"), Bar.Contains(RecentName));
		TestTrue(TEXT("After its base source"), Bar.IndexOfByKey(RecentName) > Bar.IndexOfByKey(VerseSource));
	});

	It("lists the items of a search palette and of a picked palette for the +Add menu", [this]()
	{
		if (!GetBarNames().Contains(VerseSource))
		{
			AddInfo(TEXT("SKIPPED: needs the Verse Content Browser."));
			return;
		}
		const FName SearchId = CreatePalette(VerseSource, TEXT("Lights"), { TEXT("component:light_component") }, FString(), {});
		bool bHasMore = false;
		const TArray<FPaletteItem> Items = GetPaletteItems(SearchId, 1000, bHasMore);
		if (!TestTrue(TEXT("The search lists lights"), Items.Num() >= 2))
		{
			return;
		}
		TestFalse(TEXT("All of them"), bHasMore);
		for (int32 Index = 0; Index < Items.Num(); ++Index)
		{
			TestFalse(TEXT("Each has a path key"), Items[Index].PathKey.IsEmpty());
			TestFalse(TEXT("Each has a name"), Items[Index].Name.IsEmpty());
			if (Index > 0)
			{
				TestTrue(TEXT("Sorted by name"), Items[Index - 1].Name.Compare(Items[Index].Name, ESearchCase::IgnoreCase) <= 0);
			}
		}
		const TArray<FPaletteItem> First = GetPaletteItems(SearchId, 1, bHasMore);
		TestEqual(TEXT("At most MaxItems"), First.Num(), 1);
		TestTrue(TEXT("Tells there are more"), bHasMore);

		const FName PickedId = CreatePalette(VerseSource, TEXT("Picked lights"), {}, FString(), { Items[1].PathKey, Items[0].PathKey });
		const TArray<FPaletteItem> Picked = GetPaletteItems(PickedId, 1000, bHasMore);
		if (TestEqual(TEXT("The picked items"), Picked.Num(), 2))
		{
			TestEqual(TEXT("In the order of the palette"), Picked[0].PathKey, Items[1].PathKey);
			TestEqual(TEXT("Then the other"), Picked[1].PathKey, Items[0].PathKey);
		}
	});

	It("adds the palettes to the level editor +Add menu without actor authoring", [this]()
	{
		UToolMenu* Menu = UToolMenus::Get()->FindMenu(TEXT("LevelEditor.LevelEditorToolBar.AddQuickMenu"));
		const bool bHasPalettes = Menu && Menu->FindSection(TEXT("ContentSourcePalettes"));
		const bool bHasCategories = Menu && Menu->FindSection(TEXT("CreateAllCategories"));
		TestEqual(TEXT("The palettes section without actor authoring"), bHasPalettes, !UE::Editor::Features::IsActorAuthoringEnabled());
		TestEqual(TEXT("The categories with actor authoring"), bHasCategories, UE::Editor::Features::IsActorAuthoringEnabled());
	});
}

#endif
