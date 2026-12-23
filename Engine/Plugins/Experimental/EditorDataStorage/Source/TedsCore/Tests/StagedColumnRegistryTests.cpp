// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_TESTS

#include "Async/Async.h"
#include "DataStorage/Features.h"
#include "Elements/Framework/ColumnOperationBuilder.h"
#include "Elements/Framework/TypedElementTestColumns.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "HAL/IConsoleManager.h"
#include "HAL/Thread.h"
#include "Misc/AutomationTest.h"
#include "Queries/QueryContextCapabilities/ColumnOperations.h"
#include "Queries/StagedColumnRegistry.h"
#include "TypedElementDatabase.h"
#include "TypedElementDatabaseEnvironment.h"
#include "TypedElementDatabaseScratchBuffer.h"

namespace UE::Editor::DataStorage::Tests
{
	static TableHandle RegisterStagedColumnRegistryTestTable(ICoreProvider* TedsInterface)
	{
		const FName TableName = TEXT("StagedColumnRegistryTestTable");
		TableHandle Table = TedsInterface->FindTable(TableName);
		if (Table == InvalidTableHandle)
		{
			Table = TedsInterface->RegisterTable({ FTestColumnA::StaticStruct(), FTestTagColumnA::StaticStruct() }, TableName);
		}
		return Table;
	}

	static void StageTag(Queries::FStagedColumnRegistry& Registry, FScratchBuffer& Scratch, RowHandle Row, const UScriptStruct* Tag)
	{
		Queries::FColumnOperationState Ops;
		Ops.ZeroInitColumns.Add(Tag);
		Ops.OperationFlags = Queries::EColumnOperationFlags::HasZeroInit;
		Registry.Stage(Scratch, Row, Ops);
	}

	static void StageZeroed(
		Queries::FStagedColumnRegistry& Registry, FScratchBuffer& Scratch, RowHandle Row, TConstArrayView<const UScriptStruct*> Columns)
	{
		Queries::FColumnOperationState Ops;
		Ops.ZeroInitColumns.Append(Columns.GetData(), Columns.Num());
		Ops.OperationFlags = Queries::EColumnOperationFlags::HasZeroInit;
		Registry.Stage(Scratch, Row, Ops);
	}

	static void StageAddAndRemove(Queries::FStagedColumnRegistry& Registry, FScratchBuffer& Scratch, RowHandle Row,
		const UScriptStruct* Column, const UScriptStruct* RemovedColumn)
	{
		Queries::FColumnOperationState Ops;
		Ops.ZeroInitColumns.Add(Column);
		Ops.RemoveColumns.Add(RemovedColumn);
		Ops.OperationFlags = Queries::EColumnOperationFlags::HasZeroInit | Queries::EColumnOperationFlags::HasRemoves;
		Registry.Stage(Scratch, Row, Ops);
	}

	static void StageRemove(Queries::FStagedColumnRegistry& Registry, FScratchBuffer& Scratch, RowHandle Row, const UScriptStruct* Column)
	{
		Queries::FColumnOperationState Ops;
		Ops.RemoveColumns.Add(Column);
		Ops.OperationFlags = Queries::EColumnOperationFlags::HasRemoves;
		Registry.Stage(Scratch, Row, Ops);
	}

	static void StageInt(Queries::FStagedColumnRegistry& Registry, FScratchBuffer& Scratch, RowHandle Row, int32 Value)
	{
		FTestColumnInt Column{ .TestInt = Value };
		Queries::FColumnOperationState Ops;
		Ops.DataColumns.Add(FColumnCreationInfo
			{
				.ColumnType = FTestColumnInt::StaticStruct(),
				.ColumnData = &Column,
				.CopyConstructor = [](const UScriptStruct&, void* Destination, void* Source)
				{
					new(Destination) FTestColumnInt(*static_cast<const FTestColumnInt*>(Source));
				}
			});
		Ops.OperationFlags = Queries::EColumnOperationFlags::HasData;
		Queries::SecureDataColumnsToScratch(Scratch, Ops.DataColumns);
		Registry.Stage(Scratch, Row, Ops);
	}

	static void StageZeroedAndInt(
		Queries::FStagedColumnRegistry& Registry, FScratchBuffer& Scratch, RowHandle Row, const UScriptStruct* Column, int32 Value)
	{
		FTestColumnInt IntColumn{ .TestInt = Value };
		Queries::FColumnOperationState Ops;
		Ops.DataColumns.Add(FColumnCreationInfo
			{
				.ColumnType = FTestColumnInt::StaticStruct(),
				.ColumnData = &IntColumn,
				.CopyConstructor = [](const UScriptStruct&, void* Destination, void* Source)
				{
					new(Destination) FTestColumnInt(*static_cast<const FTestColumnInt*>(Source));
				}
			});
		Ops.ZeroInitColumns.Add(Column);
		Ops.OperationFlags = Queries::EColumnOperationFlags::HasData | Queries::EColumnOperationFlags::HasZeroInit;
		Queries::SecureDataColumnsToScratch(Scratch, Ops.DataColumns);
		Registry.Stage(Scratch, Row, Ops);
	}

	struct FScopedRadixSortThreshold
	{
		explicit FScopedRadixSortThreshold(const int32 Threshold)
			: CVar(IConsoleManager::Get().FindConsoleVariable(TEXT("TEDS.Feature.RowSort.RadixSortThreshold")))
		{
			checkf(CVar, TEXT("TEDS.Feature.RowSort.RadixSortThreshold was not found."));
			Previous = CVar->GetInt();
			CVar->SetWithCurrentPriority(Threshold);
		}

		~FScopedRadixSortThreshold()
		{
			CVar->SetWithCurrentPriority(Previous);
		}

		IConsoleVariable* CVar = nullptr;
		int32 Previous = 0;
	};

	// Each test builds its own registry and scratch buffer and flushes them into the live storage, so the registry's lifetime and
	// thread handling can be checked without going through the environment's own registry.
	BEGIN_DEFINE_SPEC(EditorDataStorageStagedColumnRegistryFixture, "Editor.DataStorage.StagedColumnRegistry",
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
		ICoreProvider* TedsInterface = nullptr;
		FEnvironment* Environment = nullptr;
		TableHandle Table = InvalidTableHandle;
		TArray<RowHandle> CreatedRows;

		RowHandle CreateRow()
		{
			RowHandle Row = TedsInterface->AddRow(Table);
			CreatedRows.Add(Row);
			return Row;
		}

		void Flush(Queries::FStagedColumnRegistry& Registry, FScratchBuffer& Scratch)
		{
			Registry.FlushAll(*Environment, Scratch);
		}

		// Stages two values for one row on the game thread with FillerRecords records for another row in between, then checks the
		// second value wins.
		void TestLastValueWins(const int32 FillerRecords, const int32 RadixSortThreshold, const TCHAR* Label)
		{
			FScopedRadixSortThreshold ThresholdScope(RadixSortThreshold);
			FScratchBuffer Scratch;
			Queries::FStagedColumnRegistry Registry;
			const RowHandle Row = CreateRow();
			const RowHandle FillerRow = CreateRow();

			StageInt(Registry, Scratch, Row, 1);
			for (int32 Index = 0; Index < FillerRecords; ++Index)
			{
				StageTag(Registry, Scratch, FillerRow, FTestTagColumnC::StaticStruct());
			}
			StageInt(Registry, Scratch, Row, 99);
			Flush(Registry, Scratch);

			const FTestColumnInt* Column = TedsInterface->GetColumn<FTestColumnInt>(Row);
			if (TestNotNull(FString::Printf(TEXT("%s: the row should have the column"), Label), Column))
			{
				TestEqual(FString::Printf(TEXT("%s: the last staged value should win"), Label), Column->TestInt, 99);
			}
		}
	END_DEFINE_SPEC(EditorDataStorageStagedColumnRegistryFixture)

	void EditorDataStorageStagedColumnRegistryFixture::Define()
	{
		BeforeEach([this]()
		{
			TedsInterface = GetMutableDataStorageFeature<ICoreProvider>(StorageFeatureName);
			if (TestNotNull(TEXT("Test requires a valid TEDS interface"), TedsInterface))
			{
				Environment = &static_cast<UEditorDataStorage*>(TedsInterface)->GetEnvironment();
				Table = RegisterStagedColumnRegistryTestTable(TedsInterface);
			}
		});

		AfterEach([this]()
		{
			for (RowHandle Row : CreatedRows)
			{
				TedsInterface->RemoveRow(Row);
			}
			CreatedRows.Empty();
		});

		It("applies records staged by a thread that exited before the flush", [this]()
		{
			FScratchBuffer Scratch;
			Queries::FStagedColumnRegistry Registry;
			const RowHandle Row = CreateRow();

			FThread StagingThread(TEXT("StagedColumnRegistryTest"), [&Registry, &Scratch, Row]()
				{
					StageTag(Registry, Scratch, Row, FTestTagColumnC::StaticStruct());
				});
			StagingThread.Join();

			Flush(Registry, Scratch);

			TestTrue(TEXT("The exited thread's staged tag should be applied"), TedsInterface->HasColumns<FTestTagColumnC>(Row));
		});

		It("keeps the records of two registries staged from the same thread apart", [this]()
		{
			FScratchBuffer Scratch;
			Queries::FStagedColumnRegistry First;
			Queries::FStagedColumnRegistry Second;
			const RowHandle Row = CreateRow();

			StageTag(First, Scratch, Row, FTestTagColumnC::StaticStruct());
			StageTag(Second, Scratch, Row, FTestTagColumnD::StaticStruct());

			Flush(First, Scratch);
			TestTrue(TEXT("Flushing the first registry should apply its tag"), TedsInterface->HasColumns<FTestTagColumnC>(Row));
			TestFalse(TEXT("Flushing the first registry should not apply the second's tag"),
				TedsInterface->HasColumns<FTestTagColumnD>(Row));
			TestFalse(TEXT("The second registry should still hold its record"), Second.IsEmpty());

			Flush(Second, Scratch);
			TestTrue(TEXT("Flushing the second registry should apply its tag"), TedsInterface->HasColumns<FTestTagColumnD>(Row));
		});

		It("can be destroyed with records still staged from several threads", [this]()
		{
			FScratchBuffer Scratch;
			const RowHandle Row = CreateRow();
			Queries::FStagedColumnRegistry Registry;
			StageTag(Registry, Scratch, Row, FTestTagColumnC::StaticStruct());
			Async(EAsyncExecution::Thread, [&Registry, &Scratch, Row]()
				{
					StageTag(Registry, Scratch, Row, FTestTagColumnD::StaticStruct());
				}).Wait();

			TestFalse(TEXT("The registry should hold records when it's destroyed"), Registry.IsEmpty());
		});

		It("reports whether anything is staged", [this]()
		{
			FScratchBuffer Scratch;
			Queries::FStagedColumnRegistry Registry;
			const RowHandle Row = CreateRow();
			TestTrue(TEXT("A new registry should be empty"), Registry.IsEmpty());

			StageTag(Registry, Scratch, Row, FTestTagColumnC::StaticStruct());
			TestFalse(TEXT("The registry should not be empty after staging on the game thread"), Registry.IsEmpty());
			Flush(Registry, Scratch);
			TestTrue(TEXT("The registry should be empty after the first flush"), Registry.IsEmpty());

			Async(EAsyncExecution::Thread, [&Registry, &Scratch, Row]()
				{
					StageTag(Registry, Scratch, Row, FTestTagColumnD::StaticStruct());
				}).Wait();
			TestFalse(TEXT("The registry should not be empty after staging on another thread"), Registry.IsEmpty());
			Flush(Registry, Scratch);
			TestTrue(TEXT("The registry should be empty after the second flush"), Registry.IsEmpty());
		});

		It("applies records staged into the block kept from the previous flush and after the blocks are released", [this]()
		{
			FScratchBuffer Scratch;
			Queries::FStagedColumnRegistry Registry;
			const RowHandle Row = CreateRow();

			StageTag(Registry, Scratch, Row, FTestTagColumnC::StaticStruct());
			Flush(Registry, Scratch);
			TestTrue(TEXT("The first flush should apply its tag"), TedsInterface->HasColumns<FTestTagColumnC>(Row));

			StageTag(Registry, Scratch, Row, FTestTagColumnD::StaticStruct());
			Flush(Registry, Scratch);
			TestTrue(TEXT("A record staged into the kept block should be applied"), TedsInterface->HasColumns<FTestTagColumnD>(Row));

			Registry.ReleaseBlocks();
			// Three rotations recycle the memory the released block came from.
			for (int32 Rotation = 0; Rotation < 3; ++Rotation)
			{
				Scratch.BatchDelete();
			}
			StageRemove(Registry, Scratch, Row, FTestTagColumnC::StaticStruct());
			Flush(Registry, Scratch);
			TestFalse(TEXT("A record staged after the blocks were released should be applied"),
				TedsInterface->HasColumns<FTestTagColumnC>(Row));
		});

		It("keeps the last value staged on one thread when both records share a record block", [this]()
		{
			TestLastValueWins(0, 1, TEXT("radix sort"));
			TestLastValueWins(0, 1000, TEXT("stable sort"));
		});

		It("keeps the last value staged on one thread when the two records straddle a record block", [this]()
		{
			// More records than one block holds, so the two values land in different blocks.
			TestLastValueWins(300, 1, TEXT("radix sort"));
			TestLastValueWins(300, 1000, TEXT("stable sort"));
		});

		It("shares the bits of a column set that repeats after a different one", [this]()
		{
			FScratchBuffer Scratch;
			Queries::FStagedColumnRegistry Registry;
			const RowHandle First = CreateRow();
			const RowHandle Middle = CreateRow();
			const RowHandle Last = CreateRow();

			// Records are visited newest first and the middle record breaks the run, so the first record has to find the last one's set
			// through the lookup.
			StageTag(Registry, Scratch, First, FTestTagColumnC::StaticStruct());
			StageTag(Registry, Scratch, Middle, FTestTagColumnD::StaticStruct());
			StageTag(Registry, Scratch, Last, FTestTagColumnC::StaticStruct());
			Flush(Registry, Scratch);

			TestTrue(TEXT("The first row should have the repeated tag"), TedsInterface->HasColumns<FTestTagColumnC>(First));
			TestFalse(TEXT("The first row should not have the middle tag"), TedsInterface->HasColumns<FTestTagColumnD>(First));
			TestTrue(TEXT("The middle row should have its own tag"), TedsInterface->HasColumns<FTestTagColumnD>(Middle));
			TestFalse(TEXT("The middle row should not have the repeated tag"), TedsInterface->HasColumns<FTestTagColumnC>(Middle));
			TestTrue(TEXT("The last row should have the repeated tag"), TedsInterface->HasColumns<FTestTagColumnC>(Last));
			TestFalse(TEXT("The last row should not have the middle tag"), TedsInterface->HasColumns<FTestTagColumnD>(Last));
		});

		It("keeps records that differ only in their removed columns apart", [this]()
		{
			FScratchBuffer Scratch;
			Queries::FStagedColumnRegistry Registry;
			const RowHandle Rows[] = { CreateRow(), CreateRow(), CreateRow(), CreateRow(), CreateRow() };
			// Every row starts with FTestTagColumnA. Records are visited newest first, so both the run of equal columns and the
			// lookup see removed columns that match and removed columns that don't.
			const bool bRemoves[] = { false, true, false, true, true };
			constexpr int32 NumRows = UE_ARRAY_COUNT(Rows);
			for (int32 Index = 0; Index < NumRows; ++Index)
			{
				if (bRemoves[Index])
				{
					StageAddAndRemove(Registry, Scratch, Rows[Index], FTestTagColumnC::StaticStruct(), FTestTagColumnA::StaticStruct());
				}
				else
				{
					StageTag(Registry, Scratch, Rows[Index], FTestTagColumnC::StaticStruct());
				}
			}
			Flush(Registry, Scratch);

			for (int32 Index = 0; Index < NumRows; ++Index)
			{
				TestTrue(FString::Printf(TEXT("Row %d should have the added tag"), Index),
					TedsInterface->HasColumns<FTestTagColumnC>(Rows[Index]));
				TestEqual(FString::Printf(TEXT("Row %d should %s its starting tag"), Index, bRemoves[Index] ? TEXT("lose") : TEXT("keep")),
					TedsInterface->HasColumns<FTestTagColumnA>(Rows[Index]), !bRemoves[Index]);
			}
		});

		It("keeps records that differ only in their data columns apart", [this]()
		{
			FScratchBuffer Scratch;
			Queries::FStagedColumnRegistry Registry;
			const RowHandle First = CreateRow();
			const RowHandle Middle = CreateRow();
			const RowHandle Last = CreateRow();

			// Records are visited newest first, so the middle record is compared with the last one's run and the first record
			// has to find the last one's set through the lookup, both differing only in the data column.
			StageTag(Registry, Scratch, First, FTestTagColumnC::StaticStruct());
			StageZeroedAndInt(Registry, Scratch, Middle, FTestTagColumnC::StaticStruct(), 42);
			StageTag(Registry, Scratch, Last, FTestTagColumnC::StaticStruct());
			Flush(Registry, Scratch);

			TestTrue(TEXT("The first row should have the tag"), TedsInterface->HasColumns<FTestTagColumnC>(First));
			TestFalse(TEXT("The first row should not have the data column"), TedsInterface->HasColumns<FTestColumnInt>(First));
			TestTrue(TEXT("The middle row should have the tag"), TedsInterface->HasColumns<FTestTagColumnC>(Middle));
			const FTestColumnInt* Column = TedsInterface->GetColumn<FTestColumnInt>(Middle);
			if (TestNotNull(TEXT("The middle row should have the data column"), Column))
			{
				TestEqual(TEXT("The middle row should have the staged value"), Column->TestInt, 42);
			}
			TestTrue(TEXT("The last row should have the tag"), TedsInterface->HasColumns<FTestTagColumnC>(Last));
			TestFalse(TEXT("The last row should not have the data column"), TedsInterface->HasColumns<FTestColumnInt>(Last));
		});

		It("applies many distinct column sets, each staged twice", [this]()
		{
			FScratchBuffer Scratch;
			Queries::FStagedColumnRegistry Registry;
			const UScriptStruct* const Columns[] =
			{
				FTestColumnB::StaticStruct(),
				FTestColumnC::StaticStruct(),
				FTestColumnD::StaticStruct(),
				FTestColumnE::StaticStruct(),
				FTestColumnF::StaticStruct()
			};
			constexpr int32 NumColumns = UE_ARRAY_COUNT(Columns);
			// Every non-empty subset of the columns is a distinct set, more than the column sets keep inline.
			constexpr int32 NumSets = (1 << NumColumns) - 1;

			// Each set is staged twice and never twice in a row, so one of its records finds it through the lookup after the column
			// sets have grown past their inline size.
			TArray<TPair<RowHandle, int32>> StagedRows;
			for (int32 Pass = 0; Pass < 2; ++Pass)
			{
				for (int32 Mask = 1; Mask <= NumSets; ++Mask)
				{
					TArray<const UScriptStruct*, TInlineAllocator<NumColumns>> Set;
					for (int32 ColumnIndex = 0; ColumnIndex < NumColumns; ++ColumnIndex)
					{
						if (Mask & (1 << ColumnIndex))
						{
							Set.Add(Columns[ColumnIndex]);
						}
					}
					const RowHandle Row = CreateRow();
					StageZeroed(Registry, Scratch, Row, Set);
					StagedRows.Emplace(Row, Mask);
				}
			}
			Flush(Registry, Scratch);

			for (const TPair<RowHandle, int32>& Staged : StagedRows)
			{
				for (int32 ColumnIndex = 0; ColumnIndex < NumColumns; ++ColumnIndex)
				{
					const bool bExpected = (Staged.Value & (1 << ColumnIndex)) != 0;
					const bool bHasColumn =
						TedsInterface->HasColumns(Staged.Key, TConstArrayView<const UScriptStruct*>(&Columns[ColumnIndex], 1));
					TestEqual(FString::Printf(TEXT("Set %d should %s %s"), Staged.Value, bExpected ? TEXT("have") : TEXT("not have"),
						*Columns[ColumnIndex]->GetName()), bHasColumn, bExpected);
				}
			}
		});
	}
} // namespace UE::Editor::DataStorage::Tests

#endif // WITH_TESTS
