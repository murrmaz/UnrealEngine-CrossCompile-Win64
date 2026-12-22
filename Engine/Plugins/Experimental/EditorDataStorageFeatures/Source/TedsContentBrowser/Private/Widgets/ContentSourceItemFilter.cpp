// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ContentSourceItemFilter.h"

#include "Elements/Framework/TypedElementQueryBuilder.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "Elements/Framework/TypedElementQueryContext.h"
#include "SContentSourceSearchBox.h"

namespace TedsContentBrowser::Private
{
	FContentSourceItemFilter::FContentSourceItemFilter(
		const FString& Query,
		UE::Editor::ContentBrowser::FSearchFilter InSearchFilter,
		const UE::Editor::DataStorage::ICoreProvider& InStorage)
		: FTedsFilterBase(
			// One name for every badge, as an FName stays until the editor closes, and a user can type any value
			"ContentSourceSearchBadge",
			FText::FromString(Query),
			InSearchFilter.ToolTip,
			NAME_None,
			nullptr,
			// FTedsFilterBase needs a query function, and only FTedsFilter::ActiveStateChanged runs one. The view tests a badge with
			// PassesFilter and GetConditions
			UE::Editor::DataStorage::Queries::BuildConstQueryFunction<bool>(
				[](UE::Editor::DataStorage::Queries::TConstQueryContext<UE::Editor::DataStorage::Queries::CurrentRowInfo>)
				{
					return true;
				}))
		, SearchFilter(MoveTemp(InSearchFilter))
		, Storage(InStorage)
	{
		checkf(SearchFilter.PassesFilter || (SearchFilter.Conditions.IsSet() && SearchFilter.Conditions->IsCompiled()), TEXT("A search filter needs a PassesFilter test or compiled Conditions."));
	}

	FLinearColor FContentSourceItemFilter::GetColor() const
	{
		return SearchFilter.Color.Get(DefaultSearchBadgeColor);
	}

	void FContentSourceItemFilter::ActiveStateChanged(bool bActive)
	{
	}

	bool FContentSourceItemFilter::PassesFilter(UE::Editor::DataStorage::RowHandle Row) const
	{
		return SearchFilter.Conditions.IsSet() ? Storage.MatchesColumns(Row, *SearchFilter.Conditions) : SearchFilter.PassesFilter(Row);
	}

	const UE::Editor::DataStorage::Queries::FConditions* FContentSourceItemFilter::GetConditions() const
	{
		return SearchFilter.Conditions.GetPtrOrNull();
	}
}
