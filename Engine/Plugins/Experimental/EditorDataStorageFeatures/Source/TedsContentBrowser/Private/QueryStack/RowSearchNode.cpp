// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "QueryStack/RowSearchNode.h"

#include "Algo/AnyOf.h"
#include "Algo/NoneOf.h"
#include "Async/ParallelFor.h"
#include "ContentSources/IContentSource.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "HAL/PlatformTime.h"
#include "Internationalization/Text.h"
#include "Misc/TextFilterExpressionEvaluator.h"
#include "Misc/TextFilterUtils.h"
#include "Misc/StringBuilder.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "String/Find.h"
#include "String/ParseTokens.h"

namespace TedsContentBrowser::Private
{
	// The copied text of one row, which the evaluator of a search text tests
	class FRowSearchContext final : public ITextFilterExpressionContext
	{
	public:
		FRowSearchContext(const FRowSearchText& InRowText, bool bInSearchesPaths)
			: RowText(InRowText)
			, UpperPath(bInSearchesPaths ? InRowText.Path.ToUpper() : FString())
			, bSearchesPaths(bInSearchesPaths)
		{
		}

		// A word without a key tests the name, and also the path and each of its folder names with the Search Path setting of the
		// Content Browser, as in SAssetView, so "+Props" finds the items in the folder Props
		virtual bool TestBasicStringExpression(const FTextFilterString& InValue, const ETextFilterTextComparisonMode InTextComparisonMode) const override
		{
			if (TextFilterUtils::TestBasicStringExpression(FTextFilterString(RowText.Name), InValue, InTextComparisonMode))
			{
				return true;
			}
			// CompareFStringView reads the data pointer of the view, which is null for an empty path
			if (!bSearchesPaths || UpperPath.IsEmpty())
			{
				return false;
			}
			if (InValue.CompareFStringView(UpperPath, InTextComparisonMode))
			{
				return true;
			}
			bool bMatchesFolderName = false;
			UE::String::ParseTokens(UpperPath, TEXTVIEW("/"), [&bMatchesFolderName, &InValue, InTextComparisonMode](FStringView FolderName)
			{
				// A copy, because CompareFStringView reads a view to the end of its string, which would compare the rest of the path. An
				// empty copy has no data, which CompareFStringView reads, so the empty name before the first '/' is skipped
				bMatchesFolderName = bMatchesFolderName || (!FolderName.IsEmpty() && InValue.CompareFStringView(FString(FolderName), InTextComparisonMode));
			});
			return bMatchesFolderName;
		}

		// A key tests the column with this name, as in "Type=class" or "Name!=a AND Path=/b"
		virtual bool TestComplexExpression(const FName& InKey, const FTextFilterString& InValue, const ETextFilterComparisonOperation InComparisonOperation, const ETextFilterTextComparisonMode InTextComparisonMode) const override
		{
			static const FName NameKey(TEXT("Name"));
			static const FName PathKey(TEXT("Path"));
			TArray<const FString*, TInlineAllocator<1>> Texts;
			for (const TPair<FName, FString>& ColumnText : RowText.ColumnTexts)
			{
				if (ColumnText.Key == InKey)
				{
					Texts.Add(&ColumnText.Value);
				}
			}
			// The Name key tests the name of the row also when its name column has another title, as SAssetView tests the asset name
			if (Texts.IsEmpty() && InKey == NameKey)
			{
				Texts.Add(&RowText.Name);
			}
			if (Texts.IsEmpty())
			{
				return false;
			}
			// The Name and the Path keys test a text as a word does, with = and != only, as FAssetTextFilter, so "Name=2" finds "123".
			// The other keys compare two numbers as numbers
			const bool bTestsAsWord = InKey == NameKey || InKey == PathKey;
			if (bTestsAsWord && InComparisonOperation != ETextFilterComparisonOperation::Equal && InComparisonOperation != ETextFilterComparisonOperation::NotEqual)
			{
				return false;
			}
			auto PassesTest = [bTestsAsWord, &InValue, InTextComparisonMode](const FString* Text, ETextFilterComparisonOperation ComparisonOperation)
			{
				return bTestsAsWord
					? TextFilterUtils::TestBasicStringExpression(FTextFilterString(*Text), InValue, InTextComparisonMode)
					: TextFilterUtils::TestComplexExpression(FTextFilterString(*Text), InValue, ComparisonOperation, InTextComparisonMode);
			};
			// Two columns with one display name share the key. != passes when no column of the key equals the value, and the other
			// operations pass when one column passes
			if (InComparisonOperation == ETextFilterComparisonOperation::NotEqual)
			{
				return !Algo::AnyOf(Texts, [&PassesTest](const FString* Text)
				{
					return PassesTest(Text, ETextFilterComparisonOperation::Equal);
				});
			}
			return Algo::AnyOf(Texts, [&PassesTest, InComparisonOperation](const FString* Text)
			{
				return PassesTest(Text, InComparisonOperation);
			});
		}

	private:
		const FRowSearchText& RowText;

		// The path of RowText in upper case, as CompareFStringView compares the search text in upper case with a text in upper case
		FString UpperPath;

		bool bSearchesPaths = false;
	};

	// Returns a new evaluator of SearchText, in the search syntax of SAssetView (FAssetTextFilter)
	static TSharedRef<const FTextFilterExpressionEvaluator> MakeSearchEvaluator(const FString& SearchText)
	{
		const TSharedRef<FTextFilterExpressionEvaluator> Evaluator = MakeShared<FTextFilterExpressionEvaluator>(ETextFilterExpressionEvaluatorMode::Complex);
		Evaluator->SetFilterText(FText::FromString(SearchText));
		return Evaluator;
	}

	FRowTextSearch::FRowTextSearch(const FString& InSearchText, bool bInSearchesPaths)
		: bIsSearchTextReadable(IsReadableSearchText(InSearchText))
		, Evaluator(MakeSearchEvaluator(bIsSearchTextReadable ? InSearchText : FString()))
		, SearchText(InSearchText)
		, bSearchesPaths(bInSearchesPaths)
	{
		// A word is a part of the name or of the path, so a search of words only splits between the folders and the name
		if (!bIsSearchTextReadable || !SplitPlainWords(InSearchText, PlainWords) || PlainWords.Num() > 32)
		{
			PlainWords.Reset();
		}
	}

	bool FRowTextSearch::IsReadableSearchText(FStringView SearchText)
	{
		if (SearchText.Len() > MaxSearchLength)
		{
			return false;
		}
		// The characters which end a word of ETextFilterExpressionEvaluatorMode::Complex, in TextFilterExpressionEvaluator.cpp. A word
		// here can be longer than a word of the evaluator, such as "1st", which the evaluator reads as a number and a word, so no long
		// word of the evaluator goes unseen. The check then refuses a word of NAME_SIZE characters which starts with a number, which
		// the evaluator could read, in place of a copy of the number reader of the evaluator
		constexpr FStringView WordEndCharacters = TEXTVIEW("()=:<>!&| ");
		FSearchQuoteReader Quotes;
		int32 WordStart = 0;
		int32 BracketDepth = 0;
		for (int32 Index = 0; Index < SearchText.Len(); ++Index)
		{
			const TCHAR Character = SearchText[Index];
			const bool bIsOutOfQuotes = Quotes.OpenQuote == 0;
			Quotes.Read(Character);
			if (bIsOutOfQuotes && Character == TEXT('('))
			{
				++BracketDepth;
				if (BracketDepth > MaxSearchBracketDepth)
				{
					return false;
				}
			}
			else if (bIsOutOfQuotes && Character == TEXT(')') && BracketDepth > 0)
			{
				--BracketDepth;
			}
			// The evaluator skips a tab before a word, as a space, and keeps a tab after the start of a word in the word
			int32 CharIndex = INDEX_NONE;
			if (bIsOutOfQuotes && (WordEndCharacters.FindChar(Character, CharIndex) || (Index == WordStart && FChar::IsWhitespace(Character))))
			{
				WordStart = Index + 1;
			}
			else if (Index + 1 - WordStart >= NAME_SIZE)
			{
				return false;
			}
		}
		return true;
	}

	bool FRowTextSearch::SplitPlainWords(const FString& Text, TArray<FString>& OutWords)
	{
		// The filter breaks the text at spaces only, reads a number at the start of a word as a token, and "..." as an anchor
		Text.ParseIntoArray(OutWords, TEXT(" "));
		return !OutWords.IsEmpty() && Algo::NoneOf(OutWords, [](const FString& Word)
		{
			return Word.Equals(TEXT("AND"), ESearchCase::IgnoreCase) || Word.Equals(TEXT("OR"), ESearchCase::IgnoreCase)
				|| Word.Equals(TEXT("NOT"), ESearchCase::IgnoreCase) || Word.StartsWith(TEXT("-")) || Word.StartsWith(TEXT("+"))
				|| Word.StartsWith(TEXT("!")) || Word.Contains(TEXT("...")) || FChar::IsDigit(Word[0]) || Word[0] == TEXT('.') || Word[0] == TEXT(',')
				|| Algo::AnyOf(Word, [](TCHAR Char) { return FChar::IsWhitespace(Char) || FCString::Strchr(TEXT("\"'()=:<>|&*?/"), Char) != nullptr; });
		});
	}

	TConstArrayView<FString> FRowTextSearch::GetPlainWords() const
	{
		return PlainWords;
	}

	uint32 FRowTextSearch::FindPlainWords(FStringView Text) const
	{
		uint32 Mask = 0;
		for (int32 Index = 0; Index < PlainWords.Num(); ++Index)
		{
			if (UE::String::FindFirst(Text, PlainWords[Index], ESearchCase::IgnoreCase) != INDEX_NONE)
			{
				Mask |= 1u << Index;
			}
		}
		return Mask;
	}

	bool FRowTextSearch::Matches(const FRowSearchText& RowText) const
	{
		// As TestTextFilter, which matches no row for a search text it cannot compile
		if (!bIsSearchTextReadable)
		{
			return false;
		}
		// The folders matched some words, and the name must match the others
		if (RowText.FolderWordMask.IsSet())
		{
			const uint32 AllWords = PlainWords.Num() == 32 ? ~0u : (1u << PlainWords.Num()) - 1;
			return (RowText.FolderWordMask.GetValue() | FindPlainWords(RowText.Name)) == AllWords;
		}
		// TestTextFilter only reads the evaluator, so the threads of a search share one, as the text filter tasks of SAssetView do
		return Evaluator->TestTextFilter(FRowSearchContext(RowText, bSearchesPaths));
	}

	bool FRowTextSearch::SearchesPaths() const
	{
		return bSearchesPaths;
	}

	bool FRowTextSearch::CanTestColumn(FName Key) const
	{
		// The caller skips the columns which the search text does not name. It asks for each column of each row, so the key goes in a
		// builder on the stack
		TStringBuilder<64> KeyText;
		Key.ToString(KeyText);
		return UE::String::FindFirst(SearchText, KeyText.ToView(), ESearchCase::IgnoreCase) != INDEX_NONE;
	}

	FRowSearchNode::FRowSearchNode(
		TSharedPtr<IRowNode> InParent,
		const UE::Editor::DataStorage::ICoreProvider& InStorage,
		TSharedPtr<const FRowTextSearch> InTextSearch,
		TFunction<FRowSearchText(UE::Editor::DataStorage::RowHandle Row)> InReadRowText,
		TFunction<bool(UE::Editor::DataStorage::RowHandle Row)> InRowTest)
		: Parent(MoveTemp(InParent))
		, Storage(InStorage)
		, TextSearch(MoveTemp(InTextSearch))
		, ReadRowText(MoveTemp(InReadRowText))
		, RowTest(MoveTemp(InRowTest))
	{
		checkf(TextSearch || RowTest, TEXT("FRowSearchNode needs a text search or a row test."));
		checkf(!TextSearch || ReadRowText, TEXT("FRowSearchNode reads the text of each row for its text search, so ReadRowText must be set."));
	}

	void FRowSearchNode::RetestRows(TConstArrayView<UE::Editor::DataStorage::RowHandle> ChangedItems)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE_STR("[TedsContentBrowser] FRowSearchNode::RetestRows");
		// A retested row comes back after the rows of the parent, so the rows are published in the order of the parent again
		bPublishesByAppending = false;
		// Removes the tested rows, so QueuedRows holds only rows which wait
		QueuedRows.RemoveAt(0, NextQueuedRow);
		NextQueuedRow = 0;
		const UE::Editor::DataStorage::FRowHandleArrayView ParentRows = Parent->GetRows();
		auto Retest = [this](UE::Editor::DataStorage::RowHandle Row)
		{
			// The task of a row tests the text from before the change, so its result is dropped
			const bool bWasInTask = PendingTestIds.Remove(Row) > 0;
			if (Results.Contains(Row) || bWasInTask)
			{
				RowsToRetest.Add(Row);
				QueueRow(Row);
				// The filters after the search can hide the row for the change, with no change of its result here
				++UnpublishedChangeCount;
			}
		};
		if (ChangedItems.IsEmpty())
		{
			for (const UE::Editor::DataStorage::RowHandle Row : ParentRows)
			{
				Retest(Row);
			}
		}
		else
		{
			for (const UE::Editor::DataStorage::RowHandle Row : ChangedItems)
			{
				Retest(Row);
			}
		}
	}

	void FRowSearchNode::ReadRowTextInParallel(TFunction<void(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows)> InPrepareRows, bool bInTestsRowsInParallel)
	{
		PrepareRows = MoveTemp(InPrepareRows);
		bTestsRowsInParallel = bInTestsRowsInParallel && RowTest;
	}

	int32 FRowSearchNode::TestQueuedRowsInParallel(double EndSeconds)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE_STR("[TedsContentBrowser] FRowSearchNode::TestQueuedRowsInParallel");
		// The rows of one ParallelFor: enough to spread over all the workers, few enough to end close to EndSeconds
		constexpr int32 ChunkSize = 64 * 1024;

		int32 ChangeCount = 0;
		TArray<UE::Editor::DataStorage::RowHandle> Chunk;
		Chunk.Reserve(ChunkSize);
		while (NextQueuedRow < QueuedRows.Num() && FPlatformTime::Seconds() < EndSeconds)
		{
			Chunk.Reset();
			TRACE_CPUPROFILER_EVENT_SCOPE_STR("[TedsContentBrowser] SearchChunk");
			// With no retest and no pending task, the rows of the chunk are the next queued rows, which the workers check
			const bool bTakesQueuedRows = QueuedRowSet.IsEmpty() && RowsToRetest.IsEmpty() && PendingTestIds.IsEmpty()
				&& (!RowTest || bTestsRowsInParallel);
			if (bTakesQueuedRows)
			{
				const int32 NumRows = FMath::Min(ChunkSize, QueuedRows.Num() - NextQueuedRow);
				Chunk.Append(MakeArrayView(QueuedRows).Slice(NextQueuedRow, NumRows));
				NextQueuedRow += NumRows;
			}
			// A row test can reject most rows, which add none to the chunk, so the time is checked as the rows go too
			while (!bTakesQueuedRows && NextQueuedRow < QueuedRows.Num() && Chunk.Num() < ChunkSize
				&& (NextQueuedRow % 1024 != 0 || FPlatformTime::Seconds() < EndSeconds))
			{
				const UE::Editor::DataStorage::RowHandle Row = QueuedRows[NextQueuedRow];
				++NextQueuedRow;
				// These are usually empty during a search of all the rows, so the hash of each row is skipped
				if (!QueuedRowSet.IsEmpty())
				{
					QueuedRowSet.Remove(Row);
				}
				if (!RowsToRetest.IsEmpty())
				{
					RowsToRetest.Remove(Row);
				}
				// The result replaces the pending task of the row, which tested an older text
				if (!PendingTestIds.IsEmpty())
				{
					PendingTestIds.Remove(Row);
				}
				if (!Storage.IsRowAvailable(Row) || (RowTest && !bTestsRowsInParallel && !RowTest(Row)))
				{
					ChangeCount += SetResult(Row, false) ? 1 : 0;
					continue;
				}
				Chunk.Add(Row);
			}
			if (Chunk.IsEmpty())
			{
				continue;
			}
			{
				TRACE_CPUPROFILER_EVENT_SCOPE_STR("[TedsContentBrowser] PrepareRows");
				PrepareRows(Chunk);
			}
			TBitArray<> Passes(false, Chunk.Num());
			{
				TRACE_CPUPROFILER_EVENT_SCOPE_STR("[TedsContentBrowser] ReadAndTestChunk");
				ParallelFor(TEXT("NavigableContentViewSearchRead"), Chunk.Num(), MinRowsPerThread, [this, &Chunk, &Passes](int32 Index)
				{
					const UE::Editor::DataStorage::RowHandle Row = Chunk[Index];
					if (Storage.IsRowAvailable(Row) && (!bTestsRowsInParallel || RowTest(Row)) && (!TextSearch || TextSearch->Matches(ReadRowText(Row))))
					{
						Passes[Index].AtomicSet(true);
					}
				});
			}
			TRACE_CPUPROFILER_EVENT_SCOPE_STR("[TedsContentBrowser] ApplyChunkResults");
			for (int32 Index = 0; Index < Chunk.Num(); ++Index)
			{
				const UE::Editor::DataStorage::RowHandle Row = Chunk[Index];
				ChangeCount += SetResult(Row, Passes[Index] && (!PostTest || PostTest(Row))) ? 1 : 0;
			}
		}
		if (NextQueuedRow == QueuedRows.Num())
		{
			QueuedRows.Reset();
			NextQueuedRow = 0;
		}
		return ChangeCount;
	}

	void FRowSearchNode::SetPostTest(TFunction<bool(UE::Editor::DataStorage::RowHandle Row)> InPostTest)
	{
		PostTest = MoveTemp(InPostTest);
	}

	bool FRowSearchNode::IsSearching() const
	{
		return NextQueuedRow < QueuedRows.Num() || !Batches.IsEmpty();
	}

	float FRowSearchNode::GetProgress() const
	{
		const int32 RowCount = Parent->GetRows().Num();
		if (RowCount == 0)
		{
			return 1.f;
		}
		const int32 WaitingRowCount = QueuedRows.Num() - NextQueuedRow + PendingTestIds.Num();
		return FMath::Clamp(1.f - static_cast<float>(WaitingRowCount) / static_cast<float>(RowCount), 0.f, 1.f);
	}

	FRowSearchNode::RevisionId FRowSearchNode::GetRevision() const
	{
		return Revision;
	}

	void FRowSearchNode::VisitParents(ParentListCallback Callback)
	{
		Callback(Parent);
	}

	UE::Editor::DataStorage::FRowHandleArrayView FRowSearchNode::GetRows() const
	{
		return Rows.GetRows();
	}

	UE::Editor::DataStorage::FRowHandleArray& FRowSearchNode::GetMutableRows()
	{
		return Rows;
	}

	void FRowSearchNode::Update(FTimespan AllottedTime)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE_STR("[TedsContentBrowser] FRowSearchNode::Update");
		const bool bTestsInParallel = PrepareRows && (TextSearch || bTestsRowsInParallel);
		const double UpdateSeconds = AllottedTime != UnlimitedTime ? AllottedTime.GetTotalSeconds()
			: bTestsInParallel ? MaxParallelUpdateSeconds : MaxUpdateSeconds;
		const double EndSeconds = FPlatformTime::Seconds() + UpdateSeconds;
		bool bParentRowsChanged = false;
		if (Parent->GetRevision() != ParentRevision)
		{
			ParentRevision = Parent->GetRevision();
			// A parent can give the same rows a new revision, such as the rows of all the levels for a change of a table of their query.
			// Queuing the rows walks each row of the parent, which can be millions, so the same rows keep their results and queue. The
			// revision still changes, so the filters below see a new tag of a row
			const UE::Editor::DataStorage::FRowHandleArrayView ParentRows = Parent->GetRows();
			const UE::Editor::DataStorage::FRowHandleArrayView LastRows = LastParentRows.GetRows();
			const bool bAreRowsIdentical = Revision != UninitializedRevisionId
				&& ParentRows.Num() == LastRows.Num()
				&& FMemory::Memcmp(ParentRows.GetData(), LastRows.GetData(), ParentRows.Num() * sizeof(UE::Editor::DataStorage::RowHandle)) == 0;
			if (!bAreRowsIdentical)
			{
				LastParentRows = UE::Editor::DataStorage::FRowHandleArray(ParentRows);
				QueueParentRows();
				bParentRowsChanged = true;
			}
			else
			{
				++Revision;
			}
		}
		UnpublishedChangeCount += MergeFinishedBatches();
		UnpublishedChangeCount += bTestsInParallel ? TestQueuedRowsInParallel(EndSeconds) : TestQueuedRows(EndSeconds);
		// During a search, publishes each time the unpublished changes reach the number of shown rows, so the walks of the parent rows
		// and the restarts of the sorts below stay few
		// A publish restarts the filters and the sort after the search, which can take a second for millions of rows, so a search
		// publishes at most every MinPublishIntervalSeconds until it ends
		const bool bIsSearching = IsSearching();
		// Past MaxPublishedRowsWhileSearching, the sort after the search, which starts again for each publish, would sort millions of rows
		// many times, so the rest comes at the end
		const bool bHasEnoughChanges = UnpublishedChangeCount > 0
			&& (!bIsSearching || (UnpublishedChangeCount >= FMath::Max(Rows.Num(), 1)
				&& NumPassedRows < MaxPublishedRowsWhileSearching
				&& FPlatformTime::Seconds() - LastPublishSeconds >= MinPublishIntervalSeconds));
		if (bParentRowsChanged || bHasEnoughChanges)
		{
			PublishRows();
		}
	}

	void FRowSearchNode::QueueParentRows()
	{
		TRACE_CPUPROFILER_EVENT_SCOPE_STR("[TedsContentBrowser] FRowSearchNode::QueueParentRows");
		const UE::Editor::DataStorage::FRowHandleArrayView ParentRows = Parent->GetRows();
		// With no result yet, the rows are tested in the order of the parent, so each row which passes goes after the rows before it
		bPublishesByAppending = Results.IsEmpty() && PendingTestIds.IsEmpty();
		bClearsRowsOnAppend = bPublishesByAppending;
		AppendedRows.Reset();
		TMap<UE::Editor::DataStorage::RowHandle, bool> ParentResults;
		ParentResults.Reserve(ParentRows.Num());
		TSet<UE::Editor::DataStorage::RowHandle> ParentRowsToRetest;
		// A row which leaves the parent drops the result of its task too, as the row can come back with another text
		TMap<UE::Editor::DataStorage::RowHandle, uint32> ParentPendingTestIds;
		QueuedRows.Reset();
		QueuedRowSet.Reset();
		NextQueuedRow = 0;
		for (const UE::Editor::DataStorage::RowHandle Row : ParentRows)
		{
			const bool* Result = Results.Find(Row);
			if (Result)
			{
				ParentResults.Add(Row, *Result);
			}
			const bool bIsRetested = RowsToRetest.Contains(Row);
			if (bIsRetested)
			{
				ParentRowsToRetest.Add(Row);
			}
			const uint32* PendingTestId = PendingTestIds.Find(Row);
			if (PendingTestId)
			{
				ParentPendingTestIds.Add(Row, *PendingTestId);
			}
			// The rows of the parent are unique, so they skip QueuedRowSet, which can hold millions. A row which RetestRows queues
			// again while it waits is tested twice
			if ((!Result && !PendingTestId) || bIsRetested)
			{
				QueuedRows.Add(Row);
			}
		}
		Results = MoveTemp(ParentResults);
		NumPassedRows = 0;
		for (const TPair<UE::Editor::DataStorage::RowHandle, bool>& Result : Results)
		{
			NumPassedRows += Result.Value ? 1 : 0;
		}
		RowsToRetest = MoveTemp(ParentRowsToRetest);
		PendingTestIds = MoveTemp(ParentPendingTestIds);
	}

	void FRowSearchNode::QueueRow(UE::Editor::DataStorage::RowHandle Row)
	{
		bool bIsQueued = false;
		QueuedRowSet.Add(Row, &bIsQueued);
		if (!bIsQueued)
		{
			QueuedRows.Add(Row);
		}
	}

	int32 FRowSearchNode::TestQueuedRows(double EndSeconds)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE_STR("[TedsContentBrowser] FRowSearchNode::TestQueuedRows");
		// The time is read once for this many rows, so the reads of the clock stay a small part of the update
		constexpr int32 RowsPerTimeCheck = 16;

		int32 ChangeCount = 0;
		TArray<UE::Editor::DataStorage::RowHandle> BatchRows;
		TArray<uint32> BatchTestIds;
		TArray<FRowSearchText> BatchTexts;
		int32 TestedRowCount = 0;
		while (NextQueuedRow < QueuedRows.Num())
		{
			if (TestedRowCount % RowsPerTimeCheck == 0 && TestedRowCount > 0 && FPlatformTime::Seconds() >= EndSeconds)
			{
				break;
			}
			++TestedRowCount;
			const UE::Editor::DataStorage::RowHandle Row = QueuedRows[NextQueuedRow];
			++NextQueuedRow;
			QueuedRowSet.Remove(Row);
			RowsToRetest.Remove(Row);
			// A row can be gone or fail RowTest by now, such as after a compile. Its result replaces the pending task, which tested an
			// older text
			bool bPassesRowTest = true;
			{
				TRACE_CPUPROFILER_EVENT_SCOPE_STR("[TedsContentBrowser] RowTest");
				bPassesRowTest = Storage.IsRowAvailable(Row) && (!RowTest || RowTest(Row));
			}
			if (!bPassesRowTest)
			{
				PendingTestIds.Remove(Row);
				ChangeCount += SetResult(Row, false) ? 1 : 0;
				continue;
			}
			if (!TextSearch)
			{
				PendingTestIds.Remove(Row);
				ChangeCount += SetResult(Row, !PostTest || PostTest(Row)) ? 1 : 0;
				continue;
			}
			// The worker threads read only the copy, as TEDS can move the columns of a row between two frames
			++LastTestId;
			PendingTestIds.Add(Row, LastTestId);
			BatchRows.Add(Row);
			BatchTestIds.Add(LastTestId);
			TRACE_CPUPROFILER_EVENT_SCOPE_STR("[TedsContentBrowser] ReadRowText");
			BatchTexts.Add(ReadRowText(Row));
		}
		if (NextQueuedRow == QueuedRows.Num())
		{
			QueuedRows.Reset();
			NextQueuedRow = 0;
		}
		if (!BatchRows.IsEmpty())
		{
			FTextTestBatch& Batch = Batches.AddDefaulted_GetRef();
			Batch.TestedRows = MoveTemp(BatchRows);
			Batch.TestIds = MoveTemp(BatchTestIds);
			// The task holds its own search and texts, so it needs nothing of this node, which can go before the task ends
			Batch.Task = UE::Tasks::Launch(UE_SOURCE_LOCATION,
				[Search = TextSearch.ToSharedRef(), Texts = MoveTemp(BatchTexts)]()
				{
					TBitArray<> Passes(false, Texts.Num());
					ParallelFor(TEXT("NavigableContentViewSearch"), Texts.Num(), MinRowsPerThread, [&Search, &Texts, &Passes](int32 Index)
					{
						if (Search->Matches(Texts[Index]))
						{
							Passes[Index].AtomicSet(true);
						}
					});
					return Passes;
				});
		}
		return ChangeCount;
	}

	int32 FRowSearchNode::MergeFinishedBatches()
	{
		int32 ChangeCount = 0;
		int32 FinishedCount = 0;
		while (FinishedCount < Batches.Num() && Batches[FinishedCount].Task.IsCompleted())
		{
			FTextTestBatch& Batch = Batches[FinishedCount];
			const TBitArray<>& Passes = Batch.Task.GetResult();
			for (int32 Index = 0; Index < Batch.TestedRows.Num(); ++Index)
			{
				// A later test of the row, in a later task or on the game thread, holds a newer text
				const UE::Editor::DataStorage::RowHandle Row = Batch.TestedRows[Index];
				if (const uint32* TestId = PendingTestIds.Find(Row); TestId && *TestId == Batch.TestIds[Index])
				{
					PendingTestIds.Remove(Row);
					ChangeCount += SetResult(Row, Passes[Index] && (!PostTest || PostTest(Row))) ? 1 : 0;
				}
			}
			++FinishedCount;
		}
		Batches.RemoveAt(0, FinishedCount);
		return ChangeCount;
	}

	bool FRowSearchNode::SetResult(UE::Editor::DataStorage::RowHandle Row, bool bPasses)
	{
		// One hash of the row, as a search sets the result of millions of rows. A new row was not shown
		bool& Result = Results.FindOrAdd(Row, false);
		const bool bWasShown = Result;
		Result = bPasses;
		NumPassedRows += (bPasses ? 1 : 0) - (bWasShown ? 1 : 0);
		if (bPublishesByAppending)
		{
			if (bPasses && !bWasShown)
			{
				AppendedRows.Add(Row);
			}
			else if (bWasShown && !bPasses)
			{
				bPublishesByAppending = false;
			}
		}
		return bWasShown != bPasses;
	}

	void FRowSearchNode::PublishRows()
	{
		TRACE_CPUPROFILER_EVENT_SCOPE_STR("[TedsContentBrowser] FRowSearchNode::PublishRows");
		const UE::Editor::DataStorage::FRowHandleArrayView ParentRows = Parent->GetRows();
		const UE::Editor::DataStorage::FRowHandleArray::EFlags AddFlags = ParentRows.IsUnique()
			? UE::Editor::DataStorage::FRowHandleArray::EFlags::IsUnique
			: UE::Editor::DataStorage::FRowHandleArray::EFlags::None;
		// The walk of the parent finds the passed rows among millions, while the rows of a search which runs in the order of the
		// parent only add to the end
		if (bPublishesByAppending)
		{
			// The rows of an earlier parent go
			if (bClearsRowsOnAppend)
			{
				Rows.Reset();
				bClearsRowsOnAppend = false;
			}
			for (const UE::Editor::DataStorage::RowHandle Row : AppendedRows)
			{
				Rows.Add(Row, AddFlags);
			}
			AppendedRows.Reset();
			UnpublishedChangeCount = 0;
			LastPublishSeconds = FPlatformTime::Seconds();
			++Revision;
			return;
		}
		AppendedRows.Reset();
		Rows.Reset();
		for (const UE::Editor::DataStorage::RowHandle Row : ParentRows)
		{
			if (const bool* Result = Results.Find(Row); Result && *Result)
			{
				Rows.Add(Row, AddFlags);
			}
		}
		UnpublishedChangeCount = 0;
		LastPublishSeconds = FPlatformTime::Seconds();
		++Revision;
	}
} // namespace TedsContentBrowser::Private
