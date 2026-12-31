// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/BitArray.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "Containers/StringView.h"
#include "Containers/UnrealString.h"
#include "Math/NumericLimits.h"
#include "DataStorage/Handles.h"
#include "Elements/Framework/TypedElementRowHandleArray.h"
#include "Misc/Timespan.h"
#include "Tasks/Task.h"
#include "TedsQueryStackInterfaces.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"
#include "Templates/Tuple.h"
#include "UObject/NameTypes.h"

class FTextFilterExpressionEvaluator;

namespace UE::Editor::DataStorage
{
	class ICoreProvider;
}

namespace TedsContentBrowser::Private
{
	/**
	 * Tracks the open quote of a search text. The search quotes a text with '"' or '\'', as FTextFilterExpressionEvaluator, so an
	 * apostrophe also opens a quoted text. A quote after an odd number of backslashes is a part of the quoted text, as in the evaluator
	 */
	struct FSearchQuoteReader
	{
		// The quote character of the quoted text after the last character read, or 0 outside quotes
		TCHAR OpenQuote = 0;
		// The number of backslashes in quotes just before the next character
		int32 NumBackslashes = 0;

		void Read(TCHAR Character)
		{
			if (OpenQuote == 0)
			{
				if (Character == TEXT('"') || Character == TEXT('\''))
				{
					OpenQuote = Character;
					NumBackslashes = 0;
				}
				return;
			}
			if (Character == OpenQuote && NumBackslashes % 2 == 0)
			{
				OpenQuote = 0;
			}
			NumBackslashes = Character == TEXT('\\') ? NumBackslashes + 1 : 0;
		}
	};

	/** The text of a row which a search text tests, copied on the game thread so that a worker thread can test it */
	struct FRowSearchText
	{
		FString Name;

		// Empty while the search text tests no path
		FString Path;

		// The text of each column which the search text names, such as "Type" in "Type=class", by the name of the column. Two
		// columns with one name give two entries
		TArray<TPair<FName, FString>> ColumnTexts;

		// The words of a search of plain words which the folders above the row match, one bit for each word of GetPlainWords. Set
		// instead of Path, so the test reads the name only
		TOptional<uint32> FolderWordMask;
	};

	/** A search text in the syntax of the search of SAssetView, which tests the copied text of a row on any thread */
	class FRowTextSearch final
	{
	public:
		/**
		 * Compile SearchText. A word with no key also tests the path of a row if bInSearchesPaths is true, as in SAssetView. A search text
		 * which IsReadableSearchText refuses matches no row
		 */
		FRowTextSearch(const FString& InSearchText, bool bInSearchesPaths);

		/**
		 * Returns true if the evaluator of a search can read SearchText: at most MaxSearchLength characters, no word of NAME_SIZE
		 * characters or more, as the evaluator makes an FName of a key, and brackets at most MaxSearchBracketDepth deep
		 */
		static bool IsReadableSearchText(FStringView SearchText);

		/** Returns true if RowText matches the search text. Safe on any thread */
		bool Matches(const FRowSearchText& RowText) const;

		/** Returns true if a word with no key tests the path of a row */
		bool SearchesPaths() const;

		/** Returns true if the search text can test the column named Key, such as "Type" in "Type=class" */
		bool CanTestColumn(FName Key) const;

		/**
		 * The words of a search text of words only, at most 32 with no operator, quote, key, wildcard or '/', which a row matches when
		 * each is in its name or its path. Then the words which the path of a folder matches hold for all the rows of the folder. Empty
		 * for another search text
		 */
		TConstArrayView<FString> GetPlainWords() const;

		/**
		 * Splits Text at its spaces into OutWords, and returns true if each is a plain word, which the text filter of SAssetView matches
		 * as a part of a text: no operator, quote, key, wildcard, '/', "..." anchor, other white space, or leading number, which the
		 * filter reads as a token of its own
		 */
		static bool SplitPlainWords(const FString& Text, TArray<FString>& OutWords);

		/** Returns the bits of the words of GetPlainWords which are in Text */
		uint32 FindPlainWords(FStringView Text) const;

	public:
		/**
		 * The most characters of a search text which IsReadableSearchText accepts, far more than a typed search. The evaluator tests each
		 * word of a search on each row, so the cost of a search on a large list grows with its length, and the limit keeps a pasted search
		 * of many words joined by OR to a few hundred words. It also compiles each bracket in a call of its own, which reserves room for
		 * each word after it, so the memory of a search grows with its depth times its length
		 */
		static constexpr int32 MaxSearchLength = 2 * 1024;

		/** The most brackets in brackets of a search text which IsReadableSearchText accepts. A typed search never nests close to it */
		static constexpr int32 MaxSearchBracketDepth = 32;

	private:
		// False for a search text past the limits of IsReadableSearchText, which matches no row
		bool bIsSearchTextReadable = false;

		TSharedRef<const FTextFilterExpressionEvaluator> Evaluator;

		TArray<FString> PlainWords;

		FString SearchText;

		bool bSearchesPaths = false;
	};

	/**
	 * Keeps the rows of its parent which pass a search, over several updates, as SAssetView filters its items
	 * (FAssetViewItemCollection). Each update reads the text of the next rows on the game thread within its allotted time, and tests
	 * the copies with the search text on worker threads. The rows show as their results come, in the order of the parent. A row keeps
	 * its result while it stays in the parent, until RetestRows
	 */
	class FRowSearchNode final : public UE::Editor::DataStorage::QueryStack::IRowNode
	{
	public:
		/**
		 * Search the rows of InParent with InTextSearch, on the text which InReadRowText reads for it, and with InRowTest on the game
		 * thread, such as the badges of the search box. InTextSearch and InRowTest can be null, not both. Each new revision of InParent
		 * walks all its rows, so InParent needs a new revision only when its rows change, as FChangedRowsNode gives
		 */
		FRowSearchNode(
			TSharedPtr<IRowNode> InParent,
			const UE::Editor::DataStorage::ICoreProvider& InStorage,
			TSharedPtr<const FRowTextSearch> InTextSearch,
			TFunction<FRowSearchText(UE::Editor::DataStorage::RowHandle Row)> InReadRowText,
			TFunction<bool(UE::Editor::DataStorage::RowHandle Row)> InRowTest);

		/**
		 * Tests again each row of ChangedItems, or each row of the parent when ChangedItems is empty, which has a result or a pending
		 * test. A row keeps its last result until its new result comes
		 */
		void RetestRows(TConstArrayView<UE::Editor::DataStorage::RowHandle> ChangedItems);

		/**
		 * Reads the text of the rows on worker threads, while the game thread waits, as the text test, so a search of millions of rows
		 * takes a few frames. ReadRowText must then only read TEDS, after InPrepareRows, which the game thread calls first for each
		 * chunk of rows, such as to cache the paths of their folders
		 */
		void ReadRowTextInParallel(TFunction<void(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows)> InPrepareRows, bool bInTestsRowsInParallel);

		/**
		 * Tests each row which passes the search with InPostTest too, on the game thread, such as the filters of the view which cost
		 * more than the search. The search keeps the result, so the test runs once for each matched row, and again with RetestRows
		 */
		void SetPostTest(TFunction<bool(UE::Editor::DataStorage::RowHandle Row)> InPostTest);

		/** Returns true while a row of the parent waits for its result */
		bool IsSearching() const;

		/** Returns the fraction of the rows of the parent with a result */
		float GetProgress() const;

		// IRowNode
		virtual RevisionId GetRevision() const override;
		virtual void VisitParents(ParentListCallback Callback) override;
		virtual UE::Editor::DataStorage::FRowHandleArrayView GetRows() const override;
		virtual UE::Editor::DataStorage::FRowHandleArray& GetMutableRows() override;
		// ~IRowNode

	protected:
		// IRowNode
		virtual void Update(FTimespan AllottedTime) override;
		// ~IRowNode

	private:
		/** The rows of one task of the text test, the id of the test of each row, and the task, which returns the result of each row */
		struct FTextTestBatch
		{
			TArray<UE::Editor::DataStorage::RowHandle> TestedRows;
			TArray<uint32> TestIds;
			UE::Tasks::TTask<TBitArray<>> Task;
		};

		/** Queue each row of the parent with no result or a result to test again, in the order of the parent, and drop the results of the other rows */
		void QueueParentRows();

		/** Add Row to the end of QueuedRows unless it is there */
		void QueueRow(UE::Editor::DataStorage::RowHandle Row);

		/** Test the queued rows until EndSeconds, and start a task for the text test of the rows which pass RowTest. Returns the number of rows which show or hide */
		int32 TestQueuedRows(double EndSeconds);

		/** TestQueuedRows with ReadRowTextInParallel: the text of each chunk is read and tested on worker threads, and the results come at once */
		int32 TestQueuedRowsInParallel(double EndSeconds);

		/** Take the results of the finished tasks, except a result which a later test of its row replaces. Returns the number of rows which show or hide */
		int32 MergeFinishedBatches();

		/** Keep the result of Row. Returns true if the row shows or hides because of it */
		bool SetResult(UE::Editor::DataStorage::RowHandle Row, bool bPasses);

		/** Set Rows to the rows of the parent which passed, in their order */
		void PublishRows();

		// The time of an update with no allotted time. A search of all the levels can test millions of rows on the game thread, so it
		// takes most of a frame, as the 15 ms of SAssetView
		static constexpr double MaxUpdateSeconds = 0.015;

		// The time of an update with no allotted time which tests the rows on all the worker threads. SAssetView tests its text on worker
		// threads across whole frames, and the game thread here waits for the workers, so the update takes more of the frame
		static constexpr double MaxParallelUpdateSeconds = 0.030;

		// The shortest time between two publishes of a search which has not ended
		static constexpr double MinPublishIntervalSeconds = 0.5;

		// The most passed rows of a search which has not ended which it publishes, as for a retest. The rows past it come when the search
		// ends
		static constexpr int32 MaxPublishedRowsWhileSearching = 100 * 1024;

		// The fewest rows which one worker thread tests
		static constexpr int32 MinRowsPerThread = 256;

		TSharedPtr<IRowNode> Parent;

		const UE::Editor::DataStorage::ICoreProvider& Storage;

		TSharedPtr<const FRowTextSearch> TextSearch;

		TFunction<FRowSearchText(UE::Editor::DataStorage::RowHandle Row)> ReadRowText;

		TFunction<bool(UE::Editor::DataStorage::RowHandle Row)> RowTest;

		// Set by SetPostTest
		TFunction<bool(UE::Editor::DataStorage::RowHandle Row)> PostTest;

		// Set by ReadRowTextInParallel
		TFunction<void(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows)> PrepareRows;

		// True if RowTest runs on worker threads with the text test
		bool bTestsRowsInParallel = false;

		// The result of each tested row of the parent: true for a row which passes
		TMap<UE::Editor::DataStorage::RowHandle, bool> Results;

		// The rows with a result which RetestRows asked to test again
		TSet<UE::Editor::DataStorage::RowHandle> RowsToRetest;

		// The rows which wait for their test, in the order of the parent, then the rows of RetestRows. The rows before NextQueuedRow are tested
		TArray<UE::Editor::DataStorage::RowHandle> QueuedRows;
		TSet<UE::Editor::DataStorage::RowHandle> QueuedRowSet;
		int32 NextQueuedRow = 0;

		// The id of the last test of each row which waits for the result of a task of Batches
		TMap<UE::Editor::DataStorage::RowHandle, uint32> PendingTestIds;

		// The id of the last test which a task started
		uint32 LastTestId = 0;

		// The tasks of the text test, in the order of their start
		TArray<FTextTestBatch> Batches;

		UE::Editor::DataStorage::FRowHandleArray Rows;

		// The rows of the parent at its last revision which QueueParentRows queued
		UE::Editor::DataStorage::FRowHandleArray LastParentRows;

		// True while each row which passes goes after the published rows: from a QueueParentRows with no result, until a row hides,
		// RetestRows or the next QueueParentRows. PublishRows then adds AppendedRows instead of walking the parent
		bool bPublishesByAppending = false;
		bool bClearsRowsOnAppend = false;
		TArray<UE::Editor::DataStorage::RowHandle> AppendedRows;

		// The rows which showed or hid since the last PublishRows
		int32 UnpublishedChangeCount = 0;

		// The rows of Results which pass
		int32 NumPassedRows = 0;
		double LastPublishSeconds = 0.0;

		RevisionId ParentRevision = TNumericLimits<RevisionId>::Max();

		RevisionId Revision = UninitializedRevisionId;
	};
} // namespace TedsContentBrowser::Private
