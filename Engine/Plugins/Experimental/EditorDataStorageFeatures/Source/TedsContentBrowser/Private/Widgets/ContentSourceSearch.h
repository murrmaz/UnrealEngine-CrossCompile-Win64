// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/StringView.h"
#include "Containers/UnrealString.h"
#include "ContentSources/IContentSource.h"
#include "DataStorage/Handles.h"
#include "Delegates/Delegate.h"
#include "Internationalization/Text.h"
#include "Misc/Optional.h"
#include "Templates/SharedPointer.h"
#include "UObject/NameTypes.h"

class SWidget;

namespace UE::Editor::DataStorage
{
	class ICoreProvider;
}

namespace TedsContentBrowser::Private
{
	class FContentSourceItemFilter;
	struct FSearchSuggestion;

	/** A query of a badge of the search box of SNavigableContentView, such as "type:mesh" or "not(type:mesh)" */
	struct FSearchBadgeQuery
	{
		// The key and the value of the query, such as "type" and "mesh"
		FString Key;
		FString Value;

		// True for a query in "not(...)" or with "!:" or "!=", which hides the rows of its filter instead of showing them
		bool bHidesRows = false;

		// False for a badge turned off by the user, which filters no row
		bool bIsActive = true;

		// The filter of the badge, made from the FSearchFilter of the content source. Null in a suggestion
		TSharedPtr<const FContentSourceItemFilter> Filter;

		// Returns the text of the badge, such as "type:mesh" or "not(type:mesh)"
		FString ToString() const;

		// Returns the text of the query with no "not(...)", such as "type:mesh"
		FString GetQueryText() const;
	};

	/**
	 * A pill which the user builds from queries, such as "access:public" and "type:mesh", and turns on and off as one filter. Its
	 * queries combine as the badges do: the same key OR, different keys AND, and "not(...)" hides
	 */
	struct FSearchPill
	{
		// Unique in its search, so menus keep their pill through edits
		int32 Id = INDEX_NONE;

		// The label, which MakeSearchPillName makes from the queries
		FString Name;

		TArray<FSearchBadgeQuery> Queries;
		bool bIsActive = false;

		// Returns the text of each query, such as "type:mesh" or "not(type:mesh)"
		TArray<FString> GetQueryTexts() const;
	};

	/** A pill as the view saves it */
	struct FSearchPillDesc
	{
		TArray<FString> Queries;
		bool bIsActive = false;
	};

	/** A query key which the content source suggests, such as "type", with the values which it suggests for the key */
	struct FQueryKeySuggestions
	{
		FString Key;
		TArray<FString> Values;
	};

	/** A word of the search box split at its first ':' or '=', such as "type:mesh" or "Type!=class" */
	struct FQueryWordParts
	{
		FStringView Key;

		// Empty while the user still types it. With no "+" or "-" mark, so "Type=+mesh" gives "mesh"
		FStringView Value;

		// True for the signs "!:" and "!=". The "-" mark of the value flips it, so "Type=-mesh" gives true and "Type!=-mesh" false
		bool bNotEqual = false;
	};

	/**
	 * The filters of the badges of the search box, which the query stack of the table viewer tests on each row. A copy of the
	 * badge filters, so a later change of the badges leaves the earlier query stacks as they are
	 */
	struct FSearchBadgeFilters
	{
		// The filters of the badges which show their rows, one group for each query key
		TArray<TArray<TSharedRef<const FContentSourceItemFilter>>> ShowingFiltersByKey;

		// The filters of the badges which hide their rows
		TArray<TSharedRef<const FContentSourceItemFilter>> HidingFilters;

		// The compiled conditions which the view adds to its query: those of each key whose showing badges all have Conditions.
		// ShowingFiltersByKey leaves out the filters of these keys
		TOptional<UE::Editor::DataStorage::Queries::FConditions> QueryConditions;

		// The filters of one active pill, grouped as those of the badges
		struct FPillFilters
		{
			TArray<TArray<TSharedRef<const FContentSourceItemFilter>>> ShowingFiltersByKey;
			TArray<TSharedRef<const FContentSourceItemFilter>> HidingFilters;
		};

		// The filters of the active pills, which always test each row
		TArray<FPillFilters> PillFilters;

		// The rule between active pills: false shows the rows of any of them, true only the rows of all of them
		static constexpr bool bActivePillsMatchAll = false;

		// Returns true if Row matches one filter of each group of ShowingFiltersByKey and no filter of HidingFilters, as the
		// filters of one kind in the Content Browser show the rows of any of them, and passes the active pills as
		// bActivePillsMatchAll tells. QueryConditions are not tested
		bool PassesFilters(UE::Editor::DataStorage::RowHandle Row) const;

		// Returns true if Row passes the active pills, or if no pill is active
		bool PassesPills(UE::Editor::DataStorage::RowHandle Row) const;

		// Returns true if PassesFilters tests a filter
		bool HasRowFilters() const;

		// Returns true if PassesFilters can run on worker threads
		bool CanTestOnAnyThread() const;
	};

	/**
	 * The search of SNavigableContentView: the search text, in the syntax of the search of SAssetView, and the badges of the queries
	 * of the content source, such as "type:mesh"
	 */
	class FContentSourceSearch final : public TSharedFromThis<FContentSourceSearch>
	{
	public:
		FContentSourceSearch(
			TSharedRef<UE::Editor::ContentBrowser::IContentSource> InContentSource,
			UE::Editor::DataStorage::ICoreProvider& InStorage);

		/** Returns the text of the search box without its badges, which filters the rows */
		const FText& GetSearchText() const;

		/** Returns true while the user types the search text, false once the user commits it */
		bool IsTyping() const
		{
			return bIsTyping;
		}

		/**
		 * Sets the search text, while the user types it. Each word which is a query of the content source and which a space follows,
		 * such as "type:mesh", becomes a badge, and leaves the search text. Returns the text which stays in the search box
		 */
		FString SetSearchText(const FText& InSearchText);

		/**
		 * Sets the search text which the user commits, and turns each word of it which is a query of the content source into a badge.
		 * Returns the text which stays in the search box
		 */
		FString CommitSearchText(const FText& InSearchText);

		/**
		 * Returns the search text which filters the rows. While the user types, it leaves out the last word when the word starts a query of
		 * the content source, such as "type:"
		 */
		FString GetFilteringSearchText() const;

		/**
		 * Returns the error of the search text, such as for "Name=", as SContentBrowser::SetSearchBoxText shows it, or for a search text
		 * past the limits of FRowTextSearch::IsReadableSearchText. Empty for a valid search
		 */
		FText GetSearchError() const;

		TConstArrayView<FSearchBadgeQuery> GetSearchBadges() const;

		/**
		 * Adds a badge for Query, a query such as "type:mesh" or "not(type:mesh)", which filters the rows. A query of a badge replaces
		 * the badge. Returns false for a text which is not a query of the content source
		 */
		bool AddSearchBadge(FStringView Query);

		void RemoveSearchBadge(int32 BadgeIndex);

		/** Turns the badge at BadgeIndex from one which shows its rows into one which hides them, and back */
		void InvertSearchBadge(int32 BadgeIndex);

		/** Turns the badge at BadgeIndex off, so it filters no row, and back on */
		void ToggleSearchBadge(int32 BadgeIndex);

		/** Turns off each badge which hides Row. The badges stay in the search box */
		void TurnOffSearchBadgesHidingRow(UE::Editor::DataStorage::RowHandle Row);

		/**
		 * Returns true if a badge which is on shows its rows, which lists the rows of all the levels below the current folders, as a
		 * search does
		 */
		bool HasShowingSearchBadge() const;

		/**
		 * Returns the filters of the badges which are on, for the query stack of the table viewer which runs Query. Without
		 * bFilterInQuery, every badge tests each row, for rows which come from no query
		 */
		FSearchBadgeFilters MakeSearchBadgeFilters(const UE::Editor::DataStorage::FQueryDescription& Query, bool bFilterInQuery = true) const;

		/** Returns the text of each badge, in their order, which the view saves */
		TArray<FString> GetSearchBadgeQueries() const;

		/** Returns the text of each badge which is off, in their order, which the view saves */
		TArray<FString> GetInactiveSearchBadgeQueries() const;

		/**
		 * Replace the badges with a badge for each of Queries, the texts of GetSearchBadgeQueries, turned off for each text of
		 * InactiveQueries. A query which the content source no longer knows is dropped
		 */
		void SetSearchBadges(TConstArrayView<FString> Queries, TConstArrayView<FString> InactiveQueries);

		/**
		 * Returns the suggestions of the search box for the last word of Text, the search text: the query keys which start with the
		 * word, then the keys and values which contain it, or the values of its key once it holds a ':' or a '=', each with the sign
		 * of its badge. A word in quotes gets none
		 */
		TArray<FSearchSuggestion> GetSearchSuggestions(const FString& Text) const;

		/** Returns true if the content source suggests a query key */
		bool HasQueryKeys() const;

		/**
		 * Read the query keys of the content source again, with the values of each key in alphabetical order. The search keeps them
		 * until the next call, because a content source can scan its rows to make them
		 */
		void UpdateQueryKeys();

		/** Returns the query keys of the last UpdateQueryKeys */
		TConstArrayView<FQueryKeySuggestions> GetQueryKeys() const;

		/** Returns the filter menu of the content source over another list of queries than the badges, such as the pinned filters */
		TSharedRef<SWidget> MakeFilterMenu(TFunction<TArray<FString>()> GetQueries, TFunction<void(TConstArrayView<FString>)> SetQueries);

		/**
		 * Returns the query of Query with no "not(...)", such as "type:mesh", or unset for a text which is not a query of the content
		 * source. bOutHidesRows tells whether Query hides its rows
		 */
		TOptional<FString> GetQueryText(FStringView Query, bool* bOutHidesRows = nullptr) const;

		/** Returns the index of the badge of Query in GetSearchBadges, which shows or hides its rows, on or off, or INDEX_NONE */
		int32 FindSearchBadge(FStringView Query) const;

		/** Returns the text of each badge which is on, in their order */
		TArray<FString> GetActiveSearchBadgeQueries() const;

		/**
		 * Replace the badges which are on with a badge for each of Queries, such as "type:mesh" or "not(type:mesh)". A badge which is off
		 * stays, unless Queries holds its query. A badge which stays keeps its place
		 */
		void SetActiveSearchBadges(TConstArrayView<FString> Queries);

		TConstArrayView<FSearchPill> GetSearchPills() const;

		/** Returns the pill of PillId, or null */
		const FSearchPill* FindSearchPill(int32 PillId) const;

		/**
		 * Adds a pill of Queries, such as "type:mesh" or "not(type:mesh)", turned on. Returns its id, or INDEX_NONE when no query is
		 * one of the content source
		 */
		int32 AddSearchPill(TConstArrayView<FString> Queries);

		/** Replaces the queries of the pill. A pill with no query left is removed */
		void EditSearchPill(int32 PillId, TConstArrayView<FString> Queries);

		void RemoveSearchPill(int32 PillId);

		/** Turns the pill on or off */
		void ToggleSearchPill(int32 PillId);

		/** Turns the pill on and the other pills off */
		void ShowOnlySearchPill(int32 PillId);

		/** Returns the label of a pill of Queries in Verse syntax, such as "class<public> mesh" */
		FString MakeSearchPillName(TConstArrayView<FString> Queries) const;

		/**
		 * Returns the given queries, such as "type:mesh" or "not(type:mesh)", as one search text which matches the rows of their badges:
		 * the queries of one key which show their rows join with OR in brackets, such as "(type:mesh OR type:material)", and a value with a
		 * space goes in quotes
		 */
		FString JoinSearchBadgeQueries(TConstArrayView<FString> Queries) const;

		/** Returns each pill, in their order, which the view saves */
		TArray<FSearchPillDesc> GetSearchPillDescs() const;

		/** Replaces the pills. A query which the content source no longer knows is dropped, and a pill with no query left */
		void SetSearchPills(TConstArrayView<FSearchPillDesc> Pills);

		/** Returns a text for each active pill, which changes with its queries, so the view can tell when the filters change */
		TArray<FString> GetActiveSearchPillKeys() const;

		/** Broadcasts after the search text changes */
		FSimpleMulticastDelegate OnSearchTextChanged;

		/** Broadcasts after a badge is added, removed, inverted or turned off or on, and after any change of the pills */
		FSimpleMulticastDelegate OnSearchBadgesChanged;

	private:
		/** Sets the search text, as the user types it or commits it, and returns the text which stays in the search box */
		FString UpdateSearchText(const FText& InSearchText, bool bInIsTyping);

		/**
		 * Turns each word of Text which is a query of the content source into a badge, and returns the other words. Only a word which
		 * a space follows counts while bInIsTyping, so the last word can still change. A word in quotes stays a word
		 */
		FString TakeSearchBadges(const FString& Text, bool bInIsTyping);

		/**
		 * Returns the query of Text, such as "type:mesh", "type=mesh" or "not(type:mesh)", with the filter of the content source for
		 * it. Unset for a text which is not a query of the content source
		 */
		TOptional<FSearchBadgeQuery> ParseSearchBadge(FStringView Text) const;

		/** Adds Badge, or replaces the badge of the same query, so a typed "not(type:mesh)" turns the badge of "type:mesh" into a hiding one */
		void AddOrReplaceSearchBadge(FSearchBadgeQuery Badge);

		/** Returns the index of the badge of the query Key:Value in SearchBadges, which shows or hides its rows, or INDEX_NONE */
		int32 IndexOfSearchBadge(FStringView Key, FStringView Value) const;

		/**
		 * Returns true if the user can still complete Word into a query of the content source: "not(" with no ")" yet, a query key
		 * and a sign followed by the start of a listed value or by a value which makes a badge, or the start of a query key which is
		 * not a valid search
		 */
		bool IsQueryStart(FStringView Word) const;

		/**
		 * Returns the parts of the given word at its first ':' or '=', or unset for a word with no sign, with no key, or with a value with
		 * the "..." mark and no "+" mark. ":", "=" and "==" are the same sign, as in the Content Browser
		 */
		TOptional<FQueryWordParts> SplitQueryWord(FStringView Word) const;

		TSharedRef<UE::Editor::ContentBrowser::IContentSource> ContentSource;

		// The storage of the rows, which compiles and tests the conditions of the badges
		UE::Editor::DataStorage::ICoreProvider& Storage;

		// The query keys of the content source at the last UpdateQueryKeys, with the values of each key in alphabetical order
		TArray<FQueryKeySuggestions> QueryKeys;

		FText SearchText;

		// True while the user types SearchText, false once the user commits it
		bool bIsTyping = false;

		// The queries of the badges of the search box, in their order
		TArray<FSearchBadgeQuery> SearchBadges;

		/** Returns the badge queries of Queries which the content source knows, each once */
		TArray<FSearchBadgeQuery> ParsePillQueries(TConstArrayView<FString> Queries) const;

		FSearchPill* FindSearchPillMutable(int32 PillId);

		TArray<FSearchPill> SearchPills;
		int32 NextPillId = 0;
	};
}
