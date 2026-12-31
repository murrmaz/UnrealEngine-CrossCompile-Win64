// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Algo/Compare.h"
#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "DataStorage/Handles.h"
#include "Internationalization/Text.h"
#include "Templates/SharedPointer.h"
#include "Types/SlateEnums.h"
#include "Widgets/DeclarativeSyntaxSupport.h"
#include "Widgets/SCompoundWidget.h"

class SNavigableContentView;

namespace TedsContentBrowser::Private
{
	class SContentSourceNavigationBar;
	struct FNavigationBarComboOption;

	/**
	 * The navigation bar of SNavigableContentView, above the search panel: the breadcrumb of the current folder, which a text box
	 * with its path replaces on a click on its empty part, Ctrl+L or F4, as the navigation bar of SContentBrowser
	 */
	class SContentSourceNavigationBarPanel final : public SCompoundWidget
	{
	public:
		SLATE_BEGIN_ARGS(SContentSourceNavigationBarPanel) {}
		SLATE_END_ARGS()

		void Construct(const FArguments& InArgs, const TSharedRef<SNavigableContentView>& InView);

	private:
		// The row, the label and the path of a crumb, and the locations and the names of the entries of the menu of its arrow
		struct FCrumb
		{
			UE::Editor::DataStorage::RowHandle Row = UE::Editor::DataStorage::InvalidRowHandle;
			FText Label;
			FString Path;
			TArray<UE::Editor::DataStorage::RowHandle> ChildLocations;
			TArray<FString> ChildNames;

			// Returns true if both crumbs show the same label, path and menu entries. A location replaced by a row of the same name shows
			// the same, and the entries of an open menu go to the location of their path
			bool ShowsSameAs(const FCrumb& Other) const
			{
				return Label.EqualTo(Other.Label) && Path.Equals(Other.Path, ESearchCase::CaseSensitive)
					&& Algo::Compare(ChildNames, Other.ChildNames, [](const FString& A, const FString& B) { return A.Equals(B, ESearchCase::CaseSensitive); });
			}
		};

		// Returns true if one of ChangedItems, the rows of OnItemsChanged of the view, can change a crumb of Crumbs or the menu of its arrow
		bool CanChangeCrumbs(TConstArrayView<UE::Editor::DataStorage::RowHandle> ChangedItems) const;

		// Returns the paths of GetChildLocations of the path before the last '/' of Text which start with Text
		TArray<FNavigationBarComboOption> GetPathSuggestions(const FString& Text) const;

		// Returns the paths of the folders of the navigation history, the latest first, for the drop-down of the navigation bar
		TArray<FNavigationBarComboOption> GetRecentPaths() const;

		// Returns the menu of the arrow after the crumb at Path, with GetChildLocations of the row at Path
		TSharedRef<SWidget> MakeCrumbMenu(const FString& Path) const;

		// Rebuilds the breadcrumb from the current path of the view, one crumb per row, when a crumb differs from Crumbs
		void RebuildBreadcrumbs();

		void StartEditingPath();

		TWeakPtr<SNavigableContentView> View;

		TSharedPtr<SContentSourceNavigationBar> NavigationBar;

		// The crumbs of NavigationBar
		TArray<FCrumb> Crumbs;
	};
}

template <>
struct TWidgetTypeTraits<TedsContentBrowser::Private::SContentSourceNavigationBarPanel>
{
	static constexpr bool SupportsInvalidation() { return true; }
};
