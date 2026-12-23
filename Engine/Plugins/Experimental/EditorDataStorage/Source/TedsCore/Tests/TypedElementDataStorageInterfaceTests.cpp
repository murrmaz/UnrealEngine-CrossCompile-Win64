// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.


#if WITH_TESTS
#include "Async/Mutex.h"
#include "Async/UniqueLock.h"
#include "Containers/ArrayView.h"
#include "Containers/Set.h"
#include "DataStorage/Features.h"
#include "Elements/Framework/TypedElementQueryBuilder.h"
#include "Elements/Framework/TypedElementTestColumns.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformTLS.h"
#include "Misc/AutomationTest.h"

#include <limits>

#if WITH_EDITOR
#include "TickableEditorObject.h"
#endif

namespace UE::Editor::DataStorage::Tests
{
	TableHandle RegisterTestTableA(ICoreProvider* TedsInterface)
	{
		// RegisterTable is not idempotent, so this utility function makes it so
	
		const FName TestTableAName = TEXT("TestTableA");
		TableHandle Table = TedsInterface->FindTable(TestTableAName);
		if (Table != InvalidTableHandle)
		{
			return Table;
		}
	
		return TedsInterface->RegisterTable(
		{
			FTestColumnA::StaticStruct(),
			FTestColumnB::StaticStruct(),
			FTestTagColumnA::StaticStruct(),
			FTestTagColumnB::StaticStruct()
		},
		TEXT("TestTableA"));
	}

	// Small chunks spread a modest number of rows over many chunks, so per-chunk processors have work for several threads.
	TableHandle RegisterSmallChunkTestTable(ICoreProvider* TedsInterface)
	{
		const FName TableName = TEXT("TestTableSmallChunks");
		TableHandle Table = TedsInterface->FindTable(TableName);
		if (Table == InvalidTableHandle)
		{
			Table = TedsInterface->RegisterTable({ FTestColumnA::StaticStruct(), FTestTagColumnB::StaticStruct() }, TableName,
				FTableRegistrationOptions{ .MemorySize = 4 * 1024 });
		}
		return Table;
	}

	bool IsEmptyQueryDescription(const FQueryDescription& QueryDescription)
	{
		return
			QueryDescription.Callback.MonitoredType == nullptr &&
			QueryDescription.SelectionTypes.IsEmpty() &&
			QueryDescription.SelectionAccessTypes.IsEmpty() &&
			QueryDescription.SelectionMetaData.IsEmpty() &&
			QueryDescription.ConditionTypes.IsEmpty() &&
			QueryDescription.ConditionOperators.IsEmpty() &&
			QueryDescription.DependencyTypes.IsEmpty() &&
			QueryDescription.DependencyFlags.IsEmpty() &&
			QueryDescription.CachedDependencies.IsEmpty() &&
			QueryDescription.Subqueries.IsEmpty();
	}

	void IncrementThing(int64* QueryCallCountPtr)
	{
		++(*QueryCallCountPtr);
	}

	// AddData only takes rvalues. An expression that doesn't compile only reads as false inside a template, hence the concepts.
	template<typename BuilderType, typename... ValueTypes>
	concept TCanAddData = requires(BuilderType&& Builder, ValueTypes&&... Values)
	{
		Forward<BuilderType>(Builder).AddData(Forward<ValueTypes>(Values)...);
	};

	template<TVariantName Id, typename BuilderType, typename ValueType>
	concept TCanAddNamedData = requires(BuilderType&& Builder, ValueType&& Value)
	{
		Forward<BuilderType>(Builder).template AddData<Id>(Forward<ValueType>(Value));
	};

	using FTestRowBuilder = decltype(std::declval<ICoreProvider&>().ChangeColumns(RowHandle{}));
	inline constexpr TVariantName TestNamedDataId{"DynData_RvalueOnly"};

	static_assert(TCanAddData<FTestRowBuilder, FTestColumnString>, "AddData should take an rvalue");
	static_assert(!TCanAddData<FTestRowBuilder, FTestColumnString&>, "AddData should reject an lvalue");
	static_assert(!TCanAddData<FTestRowBuilder, const FTestColumnString&>, "AddData should reject a const lvalue");
	static_assert(TCanAddNamedData<TestNamedDataId, FTestRowBuilder, FTestColumnDynamicData>, "AddData<Id> should take an rvalue");
	static_assert(!TCanAddNamedData<TestNamedDataId, FTestRowBuilder, FTestColumnDynamicData&>, "AddData<Id> should reject an lvalue");
	static_assert(TCanAddData<FTestRowBuilder, const FName&, FTestColumnDynamicData>, "AddData with an identifier should take an rvalue");
	static_assert(!TCanAddData<FTestRowBuilder, const FName&, const FTestColumnDynamicData&>,
		"AddData with an identifier should reject an lvalue");
	static_assert(TCanAddData<FTestRowBuilder, const UScriptStruct*, FTestColumnDynamicData>,
		"AddData with a column type should take an rvalue");
	static_assert(!TCanAddData<FTestRowBuilder, const UScriptStruct*, FTestColumnDynamicData&>,
		"AddData with a column type should reject an lvalue");

	// Temporary wrapper to only register a single observer
	// There is no way to unregister an observer at this time
	template<typename ColumnType>
	void RegisterTestObserver(
		FName ObserverName,
		ICoreProvider* TedsInterface, Queries::FObserver::EEvent EventType, int64* QueryCallCountPtr, QueryHandle* QueryHandleInOut)
	{
		using namespace UE::Editor::DataStorage::Queries;
		FQueryDescription QueryDescription = TedsInterface->GetQueryDescription(*QueryHandleInOut);

		// Check if it is empty... If not then we need to register
		// This is for an idempotent API to the test harness				
		if (IsEmptyQueryDescription(QueryDescription))
		{
			*QueryHandleInOut = TedsInterface->RegisterQuery(
				Select(
					ObserverName,
					FObserver(EventType, ColumnType::StaticStruct()),
					[QueryCallCountPtr](IQueryContext& Context, RowHandle Row)
					{
						++(*QueryCallCountPtr);
					})
				.Compile());
		}
	}

	BEGIN_DEFINE_SPEC(EditorDataStorageTestsFixture, "Editor.DataStorage.Core", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
		ICoreProvider* TedsInterface = nullptr;
		TableHandle TestTableHandleA = InvalidTableHandle;

		TArray<RowHandle> CreatedRows;

		QueryHandle DataColumnA_AddObserverHandle = InvalidQueryHandle;
		QueryHandle DataColumnC_AddObserverHandle = InvalidQueryHandle;
		QueryHandle DataColumnB_RemoveObserverHandle = InvalidQueryHandle;
		QueryHandle TagColumnA_AddObserverHandle = InvalidQueryHandle;
		QueryHandle TagColumnC_AddObserverHandle = InvalidQueryHandle;
		QueryHandle TagColumnB_RemoveObserverHandle = InvalidQueryHandle;
		QueryHandle StagedObserverTimingHandle = InvalidQueryHandle;
		QueryHandle DeferredObserverValueHandle = InvalidQueryHandle;

		// Reset by the staged observer timing test before each run, since the observer outlives it.
		int32 StagedObserverTimingFewestRowsTagged = 0;

		// Set by the deferred observer value test before each run, for the same reason.
		RowHandle DeferredObserverWatchedRow = InvalidRowHandle;
		int32 DeferredObserverSeenValue = 0;

		// Set by the staged remove observer test before each run, for the same reason.
		QueryHandle StagedRemoveObserverHandle = InvalidQueryHandle;
		RowHandle StagedRemoveObserverWatchedRow = InvalidRowHandle;
		RowHandle StagedRemoveObserverTargetRow = InvalidRowHandle;

		// Non-zero to catch problems in test where the difference is not being used
		// Avoids need to reset this to 0 for each test
		int64 DataColumnA_AddObserverCallCount = 10;
		int64 DataColumnC_AddObserverCallCount = 10;
		int64 DataColumnB_RemoveObserverCallCount = 10;
		int64 TagColumnA_AddObserverCallCount = 10;
		int64 TagColumnC_AddObserverCallCount = 10;
		int64 TagColumnB_RemoveObserverCallCount = 10;

		void CreateTestRows(int32 Count)
		{
			CreatedRows.Reserve(Count);
			for (int32 Index = 0; Index < Count; ++Index)
			{
				RowHandle RowHandle = TedsInterface->AddRow(TestTableHandleA);
				TestFalse("Expect valid row handle", RowHandle == InvalidRowHandle);
				CreatedRows.Add(RowHandle);
			}
		}

		void CleanupTestRows()
		{
			for (RowHandle RowHandle : CreatedRows)
			{
				TestTrue("Expected row to have been available", TedsInterface->IsRowAvailable(RowHandle));
				TestTrue("Expected row to have been assigned to a table", TedsInterface->IsRowAssigned(RowHandle));
				TedsInterface->RemoveRow(RowHandle);
				TestFalse("Expected row to have been unassigned a table", TedsInterface->IsRowAssigned(RowHandle));
				TestFalse("Expected row to be not available", TedsInterface->IsRowAvailable(RowHandle));
			}
			CreatedRows.Empty();
		}

#if WITH_EDITOR
		void TestDeferredModifications(const int32 NumberOfTestRows)
		{
			const RowHandle AddedRowHandle = TedsInterface->AddRow(TestTableHandleA);
			TArray<RowHandle> AddedRowHandles;
			AddedRowHandles.Reserve(NumberOfTestRows);
			TedsInterface->BatchAddRow(TestTableHandleA, NumberOfTestRows, [&AddedRowHandles](RowHandle Row)
				{
					AddedRowHandles.Add(Row);
				});


			TArray<RowHandle> RowHandlesAddedByQuery;
			RowHandlesAddedByQuery.Reserve(NumberOfTestRows);
			RowHandle RowHandleAddedByQuery;

			FName TestIdentifier(TEXT("TestIdentifier"));

			// We need to uncomment the part of the test that create and check the dynamic column description once the race condition has been fixed

			using namespace Queries;
			QueryHandle Query = TedsInterface->RegisterQuery(
				Select(
					TEXT("Test deferred modifications query"),
					FProcessor(EQueryTickPhase::DuringPhysics, TedsInterface->GetQueryTickGroupName(EQueryTickGroups::Update)),
					[this, NumberOfTestRows, AddedRowHandle, &AddedRowHandles, &RowHandlesAddedByQuery, &RowHandleAddedByQuery, TestIdentifier](IQueryContext& Context, const RowHandle* Rows, const FTestColumnA* ColumnA, const FTestColumnB* ColumnB)
					{
						const int32 NumberOfRows = Context.GetRowCount();

						TArrayView<const RowHandle> InRowsArrayView(Rows, NumberOfRows);

						FDynamicColumnDescription DynamicColumnDescription;
						DynamicColumnDescription.Identifier = TestIdentifier;
						DynamicColumnDescription.TemplateType = FTestColumnDynamic::StaticStruct();
						//Context.AddColumns(InRowsArrayView, TArrayView<FDynamicColumnDescription>(&DynamicColumnDescription, 1));
						Context.RemoveColumns<FTestColumnB, FTestTagColumnB>(InRowsArrayView);

						for (int32 Count = 0; Count < NumberOfTestRows; ++Count)
						{
							RowHandlesAddedByQuery.Add(Context.AddRow(TestTableHandleA));
						}

						Context.AddColumns<FTestColumnC, FTestTagColumnC>(RowHandlesAddedByQuery);

						RowHandleAddedByQuery = Context.AddRow(TestTableHandleA);
						Context.AddColumns<FTestColumnC, FTestTagColumnC>(RowHandleAddedByQuery);
						FTestColumnInt IntColumn;
						IntColumn.TestInt = NumberOfTestRows;
						Context.AddColumn<FTestColumnInt>(RowHandleAddedByQuery, MoveTemp(IntColumn));
						Context.RemoveColumns<FTestTagColumnB>(RowHandleAddedByQuery);
						//Context.AddColumn<FTestColumnDynamic>(RowHandleAddedByQuery, TestIdentifier);

						Context.RemoveRow(AddedRowHandle);
						Context.RemoveRows(AddedRowHandles);
					})
				.Where(TColumn<FTestTagColumnA>() && TColumn<FTestTagColumnB>())
				.Compile());

			// Tick Mass
			FTickableEditorObject::TickObjects(-1.f);


			for (const RowHandle& Row : CreatedRows)
			{
				//TestNotNull(TEXT("CreatedRows have the dynamic column"), TedsInterface->GetColumn<FTestColumnDynamic>(Row, TestIdentifier));
				TestFalse(TEXT("CreatedRows don't have a FTestColumnB and FTestTagColumnB"), TedsInterface->HasColumns<FTestColumnB, FTestTagColumnB>(Row));
			}

			TestFalse(TEXT("The AddedRowHandle should be removed"), TedsInterface->IsRowAssigned(AddedRowHandle));
			for (const RowHandle& Row : AddedRowHandles)
			{
				TestFalse(TEXT("The AddedRowHandles should be removed"), TedsInterface->IsRowAssigned(Row));
			}

			TestTrue(TEXT("The RowHandleAddedByQuery should be assigned"), TedsInterface->IsRowAssigned(RowHandleAddedByQuery));
			TestTrue(TEXT("The RowHandleAddedByQuery should have a column FTestColumnC and a Tag ColumnC"), TedsInterface->HasColumns<FTestColumnC, FTestTagColumnC>(RowHandleAddedByQuery));
			TestFalse(TEXT("The RowHandleAddedByQuery shouldn't have the tag FTestTagColumnB"), TedsInterface->HasColumns<FTestTagColumnB>(RowHandleAddedByQuery));
			//TestNotNull(TEXT("The RowHandleAddedByQuery should have the dynamic column"), TedsInterface->GetColumn<FTestColumnDynamic>(RowHandleAddedByQuery, TestIdentifier));
			{
				const FTestColumnInt* IntColumn = TedsInterface->GetColumn<FTestColumnInt>(RowHandleAddedByQuery);
				if (TestNotNull(TEXT("The RowHandleAddedByQuery should have a FTestColumnInt"), IntColumn))
				{
					TestEqual(TEXT("The RowHandleAddedByQuery FTestColumnInt should have the expected value"), IntColumn->TestInt, NumberOfTestRows);
				}
			}

			for (const RowHandle& Row : RowHandlesAddedByQuery)
			{
				if (TestTrue(TEXT("Check that the RowHandlesAddedByQuery are assigned"), TedsInterface->IsRowAssigned(Row)))
				{
					TestTrue(TEXT("Check that the RowHandlesAddedByQuery have a FTestColumnC and FTestTagColumnC"), TedsInterface->HasColumns<FTestColumnC, FTestTagColumnC>(Row));
				}
			}

			TedsInterface->RemoveRow(RowHandleAddedByQuery);
			TedsInterface->BatchRemoveRows(RowHandlesAddedByQuery);
			TedsInterface->UnregisterQuery(Query);
		}

		// Pins TEDS.Feature.StagedColumnRegistry.BatchThreshold for the scope, so a test that needs one side of the
		// threshold keeps exercising that side if the default is retuned.
		struct FScopedBatchThreshold
		{
			explicit FScopedBatchThreshold(const int32 Threshold)
				: CVar(IConsoleManager::Get().FindConsoleVariable(TEXT("TEDS.Feature.StagedColumnRegistry.BatchThreshold")))
			{
				checkf(CVar, TEXT("TEDS.Feature.StagedColumnRegistry.BatchThreshold was not found."));
				Previous = CVar->GetInt();
				CVar->SetWithCurrentPriority(Threshold);
			}

			~FScopedBatchThreshold()
			{
				CVar->SetWithCurrentPriority(Previous);
			}

			IConsoleVariable* CVar = nullptr;
			int32 Previous = 0;
		};

		// A processor that removes FTestColumnB from the rows it matches, so the removal goes through the deferred command path.
		void TestDeferredRemoveNotifiesObserver()
		{
			using namespace Queries;
			const int64 PreviousRemoveCallCount = DataColumnB_RemoveObserverCallCount;
			int32 RowsRemovedFrom = 0;
			QueryHandle Query = TedsInterface->RegisterQuery(
				Select(
					TEXT("Test deferred RemoveColumns observer notification"),
					FProcessor(EQueryTickPhase::DuringPhysics, TedsInterface->GetQueryTickGroupName(EQueryTickGroups::Update)),
					[&RowsRemovedFrom](IQueryContext& Context, const RowHandle* Rows, const FTestColumnB* ColumnB)
					{
						TConstArrayView<RowHandle> InRows(Rows, Context.GetRowCount());
						Context.RemoveColumns<FTestColumnB>(InRows);
						RowsRemovedFrom += InRows.Num();
					})
				.Where(TColumn<FTestTagColumnA>() && TColumn<FTestTagColumnB>())
				.Compile());

			// Tick Mass
			FTickableEditorObject::TickObjects(-1.f);

			TestTrue(TEXT("The processor should have removed the column from the created rows"), RowsRemovedFrom >= CreatedRows.Num());
			for (const RowHandle& Row : CreatedRows)
			{
				TestFalse(TEXT("CreatedRows no longer have FTestColumnB"), TedsInterface->HasColumns<FTestColumnB>(Row));
			}
			TestEqual(TEXT("The FTestColumnB Remove observer should have run once per row the column was removed from"),
				DataColumnB_RemoveObserverCallCount, PreviousRemoveCallCount + RowsRemovedFrom);

			TedsInterface->UnregisterQuery(Query);
		}

		// Records how a query callback was invoked so a per-batch binding can be told apart from a per-row one.
		struct FCallbackInvocations
		{
			int32 Count = 0;
			TMap<RowHandle, int32> TimesSeenPerRow;
			bool bRowCountMatchedHandles = true;

			void Record(IQueryContext& Context)
			{
				++Count;
				TConstArrayView<RowHandle> Rows = Context.GetRowHandles();
				bRowCountMatchedHandles &= static_cast<int32>(Context.GetRowCount()) == Rows.Num();
				for (RowHandle Row : Rows)
				{
					++TimesSeenPerRow.FindOrAdd(Row);
				}
			}
		};

		// Callback is taken as a template parameter because its signature is what selects the binding under test.
		template<typename CallbackType>
		void TestBatchCallbackBinding(FName QueryName, CallbackType&& Callback, const FCallbackInvocations& Invocations)
		{
			using namespace Queries;

			QueryHandle Query = TedsInterface->RegisterQuery(
				Select(
					QueryName,
					FProcessor(EQueryTickPhase::DuringPhysics, TedsInterface->GetQueryTickGroupName(EQueryTickGroups::Update)),
					Forward<CallbackType>(Callback))
				.ReadOnly<FTestColumnA>()
				.Where(TColumn<FTestTagColumnA>() && TColumn<FTestTagColumnB>())
				.Compile());

			// Tick Mass
			FTickableEditorObject::TickObjects(-1.f);

			TestTrue("Expect the callback to have been invoked", Invocations.Count > 0);
			TestTrue("Expect GetRowCount to match the number of row handles", Invocations.bRowCountMatchedHandles);
			// A per-row binding calls back once for every matched row while still reporting the whole batch,
			// so both of the checks below fail if the callback stops being bound per batch.
			TestTrue("Expect fewer invocations than rows, otherwise the callback is bound per row",
				Invocations.Count < CreatedRows.Num());
			for (RowHandle Row : CreatedRows)
			{
				const int32* TimesSeen = Invocations.TimesSeenPerRow.Find(Row);
				if (TestNotNull(TEXT("Expect the callback to have been given the created row"), TimesSeen))
				{
					TestEqual("Expect the created row to be handed to the callback exactly once", *TimesSeen, 1);
				}
			}

			TedsInterface->UnregisterQuery(Query);
		}

		// Stages one scope per row, which takes several of the staged registry's fixed-size record blocks.
		void TestStagedScopesAcrossRecordBlocks(const int32 Threshold)
		{
			using namespace Queries;
			constexpr int32 RowCount = 500;
			FScopedBatchThreshold ThresholdScope(Threshold);
			CreateTestRows(RowCount);

			int32 Index = 0;
			for (RowHandle Row : CreatedRows)
			{
				FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
				TedsInterface->ChangeColumns(Scope).AddData(FTestColumnInt{ .TestInt = Index }).AddZeroed<FTestTagColumnC>().Commit();
				++Index;
			}

			FTickableEditorObject::TickObjects(-1.f);

			Index = 0;
			for (RowHandle Row : CreatedRows)
			{
				TestTrue(*FString::Printf(TEXT("StagedScope/blocks: row %d should have FTestTagColumnC"), Index),
					TedsInterface->HasColumns<FTestTagColumnC>(Row));
				const FTestColumnInt* ColumnData = TedsInterface->GetColumn<FTestColumnInt>(Row);
				if (TestNotNull(*FString::Printf(TEXT("StagedScope/blocks: row %d should have FTestColumnInt"), Index), ColumnData))
				{
					TestEqual(*FString::Printf(TEXT("StagedScope/blocks: row %d should hold its own value"), Index),
						ColumnData->TestInt, Index);
				}
				++Index;
			}
		}

		// Stages from a processor that runs per chunk on worker threads. Every chunk also stages onto SharedRow if it's set. Records
		// from several threads are only merged when the chunks actually run on more than one worker, so the test warns when they don't.
		void TestStagingFromThreadedChunks(const RowHandle SharedRow)
		{
			using namespace Queries;
			constexpr int32 RowCount = 2048;
			TArray<RowHandle> ChunkRows;
			ChunkRows.Reserve(RowCount);
			TedsInterface->BatchAddRow(RegisterSmallChunkTestTable(TedsInterface), RowCount, [&ChunkRows](RowHandle Row)
				{
					ChunkRows.Add(Row);
				});
			CreatedRows.Append(ChunkRows);

			UE::FMutex ThreadIdsLock;
			TSet<uint32> ThreadIds;
			QueryHandle ProcessorHandle = TedsInterface->RegisterQuery(
				Select(
					TEXT("Staged scope from threaded chunks"),
					FProcessor(EQueryTickPhase::DuringPhysics, TedsInterface->GetQueryTickGroupName(EQueryTickGroups::Update))
						.SetExecutionMode(EExecutionMode::ThreadedChunks),
					[SharedRow, &ThreadIdsLock, &ThreadIds](IQueryContext& Context)
					{
						{
							UE::TUniqueLock Lock(ThreadIdsLock);
							ThreadIds.Add(FPlatformTLS::GetCurrentThreadId());
						}
						for (RowHandle Row : Context.GetRowHandles())
						{
							FBuilderScope Scope = Context.CreateStagedBuilderScope(Row);
							Context.ChangeColumns(Scope)
								.AddData(FTestColumnString{ .TestString = TEXT("threaded") })
								.AddZeroed<FTestTagColumnC>()
								.Commit();
						}
						if (SharedRow != InvalidRowHandle)
						{
							FBuilderScope Scope = Context.CreateStagedBuilderScope(SharedRow);
							Context.ChangeColumns(Scope)
								.AddData(FTestColumnInt{ .TestInt = static_cast<int32>(Context.GetRowCount()) })
								.AddZeroed<FTestTagColumnC>()
								.Commit();
						}
					})
				.Where()
					.All<FTestTagColumnB>()
					.None<FTestTagColumnA, FTestTagColumnC>()
				.Compile());

			FTickableEditorObject::TickObjects(-1.f);
			TedsInterface->UnregisterQuery(ProcessorHandle);

			if (ThreadIds.Num() < 2)
			{
				AddWarning(TEXT("StagedScope/threaded: every chunk ran on one thread, so records from several threads weren't merged."));
			}

			int32 Index = 0;
			for (RowHandle Row : ChunkRows)
			{
				TestTrue(*FString::Printf(TEXT("StagedScope/threaded: row %d should have FTestTagColumnC"), Index),
					TedsInterface->HasColumns<FTestTagColumnC>(Row));
				const FTestColumnString* ColumnData = TedsInterface->GetColumn<FTestColumnString>(Row);
				if (TestNotNull(*FString::Printf(TEXT("StagedScope/threaded: row %d should have FTestColumnString"), Index), ColumnData))
				{
					TestEqual(*FString::Printf(TEXT("StagedScope/threaded: row %d should have 'threaded'"), Index),
						ColumnData->TestString, FString(TEXT("threaded")));
				}
				++Index;
			}

			if (SharedRow != InvalidRowHandle)
			{
				TestTrue(TEXT("StagedScope/threaded: the shared row should have FTestTagColumnC"),
					TedsInterface->HasColumns<FTestTagColumnC>(SharedRow));
				const FTestColumnInt* SharedData = TedsInterface->GetColumn<FTestColumnInt>(SharedRow);
				if (TestNotNull(TEXT("StagedScope/threaded: the shared row should have FTestColumnInt"), SharedData))
				{
					// Each chunk stages its own row count, so the value has to be one of those.
					TestTrue(TEXT("StagedScope/threaded: the shared row should hold a value staged by one of the chunks"),
						SharedData->TestInt > 0 && SharedData->TestInt <= RowCount);
				}
			}
		}

		// A remove observer that stages during a flush, which has to have its ops applied by the next pass of the same flush.
		void TestRemoveObserverStagingDuringFlush(const int32 Threshold)
		{
			using namespace Queries;
			FScopedBatchThreshold ThresholdScope(Threshold);
			CreateTestRows(2);
			StagedRemoveObserverWatchedRow = CreatedRows[0];
			StagedRemoveObserverTargetRow = CreatedRows[1];

			// Observers cannot be unregistered, so registration is idempotent across runs.
			if (IsEmptyQueryDescription(TedsInterface->GetQueryDescription(StagedRemoveObserverHandle)))
			{
				RowHandle* WatchedRow = &StagedRemoveObserverWatchedRow;
				RowHandle* TargetRow = &StagedRemoveObserverTargetRow;
				StagedRemoveObserverHandle = TedsInterface->RegisterQuery(
					Select(
						TEXT("Staged scope from a remove observer"),
						FObserver(FObserver::EEvent::Remove, FTestColumnInt2::StaticStruct()),
						[WatchedRow, TargetRow](IQueryContext& Context, RowHandle Row)
						{
							if (Row == *WatchedRow)
							{
								FBuilderScope Scope = Context.CreateStagedBuilderScope(*TargetRow);
								Context.ChangeColumns(Scope).AddZeroed<FTestTagColumnC>().Commit();
							}
						})
					.Compile());
			}

			TedsInterface->ChangeColumns(StagedRemoveObserverWatchedRow).AddZeroed<FTestColumnInt2>().Commit();
			{
				FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(StagedRemoveObserverWatchedRow);
				TedsInterface->ChangeColumns(Scope).Remove<FTestColumnInt2>().Commit();
			}
			// Flushes the staged registry. The removal fires the observer mid-flush, and its staged op has to
			// survive into the next pass of the same drain rather than being merged into the set being flushed.
			CreatedRows.Add(TedsInterface->AddRow(TestTableHandleA));

			TestFalse(TEXT("StagedScope/remove observer: the staged removal should have been applied"),
				TedsInterface->HasColumns<FTestColumnInt2>(StagedRemoveObserverWatchedRow));
			TestTrue(TEXT("StagedScope/remove observer: the observer's staged column should land in the same flush"),
				TedsInterface->HasColumns<FTestTagColumnC>(StagedRemoveObserverTargetRow));
		}
#endif // WITH_EDITOR

	END_DEFINE_SPEC(EditorDataStorageTestsFixture)

	void EditorDataStorageTestsFixture::Define()
	{
		BeforeEach([this]()
		{
			TedsInterface = GetMutableDataStorageFeature<ICoreProvider>(StorageFeatureName);
			TestTrue("", TedsInterface != nullptr);
		});

		Describe("", [this]()
		{
			BeforeEach([this]()
			{
				TestTrue("Test requires valid TEDS Interface", TedsInterface != nullptr);
			});
		
			Describe("", [this]()
			{
				Describe("RegisterTable(TConstArrayView<const UScriptStruct*>, const FName)", [this]()
				{
					It("should register a table and provide a valid handle", [this]()
					{
						// Note, this test doesn't really do anything a second time.
						// The test fixture depends on global state which currently cannot be cleaned
						// up.
						TableHandle Handle = RegisterTestTableA(TedsInterface);
						TestNotEqual("Expecting valid table handle", Handle, InvalidTableHandle);
					});
				});
			});

			Describe("", [this]()
			{
				BeforeEach([this]()
				{
					TestTableHandleA = RegisterTestTableA(TedsInterface);
				});
			
				AfterEach([this]()
				{
					CleanupTestRows();
				});
			
				Describe("AddRow(TableHandle)", [this]()
				{
					for (int32 RowCount = 1; RowCount <= 2; ++RowCount)
					{
						It(FString::Printf(TEXT("should should be able to create %d rows when called %d times"), RowCount, RowCount), [this, RowCount]()
						{
							for (int32 CreatedRowIndex = 0; CreatedRowIndex < RowCount; ++CreatedRowIndex)
							{
								RowHandle RowHandle = TedsInterface->AddRow(TestTableHandleA);
								CreatedRows.Add(RowHandle);
								TestNotEqual("Expecting valid row", RowHandle, InvalidRowHandle);
							}
						});
					}
				});

				Describe("BatchAddRow(TableHandle, int32, EditorDataStorageCreationCallbackRef)", [this]()
				{
					for (int32 RowCount = 1; RowCount <= 2; ++RowCount)
					{
						It(FString::Printf(TEXT("should should be able to create %d rows when called once"), RowCount), [this, RowCount]()
						{
							auto RowInitializeCallback = [this](RowHandle RowHandle)
							{
								CreatedRows.Add(RowHandle);
								TestNotEqual("Expecting valid row", RowHandle, InvalidRowHandle);
							};
										
							TestTrue(TEXT("Expect BatchAddRow to succeed"), TedsInterface->BatchAddRow(TestTableHandleA, RowCount, RowInitializeCallback));
										
							TestEqual("Unexpected number of created rows", CreatedRows.Num(), RowCount);
						});
					}
				});

		
				Describe("", [this]()
				{
					/**
					 * Prerequisites for this batch of tests are:
					 * - A test table is registered
					 * - An add and remove observer is registered for FTestInt64Column
					 */
					BeforeEach([this]()
					{
						using namespace Queries;

						TestTableHandleA = RegisterTestTableA(TedsInterface);
						TestNotEqual("Expecting valid table handle", TestTableHandleA, InvalidTableHandle);

						RegisterTestObserver<FTestColumnA>(
							TEXT("Increment CallCount when FTestColumnA added"),
							TedsInterface,
							FObserver::EEvent::Add,
							&DataColumnA_AddObserverCallCount,
							&DataColumnA_AddObserverHandle);
						TestTrue("Expect valid query observer handle", DataColumnA_AddObserverHandle != InvalidQueryHandle);
					
						RegisterTestObserver<FTestColumnC>(
							TEXT("Increment CallCount when FTestColumnC added"),
							TedsInterface,
							FObserver::EEvent::Add,
							&DataColumnC_AddObserverCallCount,
							&DataColumnC_AddObserverHandle);
						TestTrue("Expect valid query observer handle", DataColumnC_AddObserverHandle != InvalidQueryHandle);

						RegisterTestObserver<FTestColumnB>(
							TEXT("Increment CallCount when FTestColumnB removed"),
							TedsInterface,
							FObserver::EEvent::Remove,
							&DataColumnB_RemoveObserverCallCount,
							&DataColumnB_RemoveObserverHandle);
						TestTrue("Expect valid query observer handle", DataColumnB_RemoveObserverHandle != InvalidQueryHandle);

						RegisterTestObserver<FTestTagColumnA>(
							TEXT("Increment CallCount when FTestColumnA added"),
							TedsInterface,
							FObserver::EEvent::Add,
							&TagColumnA_AddObserverCallCount,
							&TagColumnA_AddObserverHandle);
						TestTrue("Expect valid query observer handle", TagColumnA_AddObserverHandle != InvalidQueryHandle);
											
						RegisterTestObserver<FTestTagColumnC>(
							TEXT("Increment CallCount when FTestTagColumnC added"),
							TedsInterface,
							FObserver::EEvent::Add,
							&TagColumnC_AddObserverCallCount, 
							&TagColumnC_AddObserverHandle);
						TestTrue("Expect valid query observer handle", TagColumnC_AddObserverHandle != InvalidQueryHandle);

						RegisterTestObserver<FTestTagColumnB>(
							TEXT("Increment CallCount when FTestTagColumnB removed"),
							TedsInterface, FObserver::EEvent::Remove,
							&TagColumnB_RemoveObserverCallCount,
							&TagColumnB_RemoveObserverHandle);
						TestTrue("Expect valid query observer handle", TagColumnB_RemoveObserverHandle != InvalidQueryHandle);					
					});
				
					AfterEach([this]()
					{
						CleanupTestRows();
					});

					Describe("AddRow(TableHandle)", [this]()
					{
						for (int32 RowCount = 1; RowCount <= 2; ++RowCount)
						{
							It(FString::Printf(TEXT("should invoke Add observer %d times when called with table containing data column %d times"), RowCount, RowCount), [this, RowCount]()
							{
								int64 PreviousQueryCallCount = DataColumnA_AddObserverCallCount;
							
								for (int32 CreatedRowIndex = 0; CreatedRowIndex < RowCount; ++CreatedRowIndex)
								{
									RowHandle RowHandle = TedsInterface->AddRow(TestTableHandleA);
									CreatedRows.Add(RowHandle);
								}

								TestEqual(TEXT("Expect observer to be called correct number of times"), DataColumnA_AddObserverCallCount, PreviousQueryCallCount + RowCount);
							});
						}
					});

					Describe("BatchAddRow(TableHandle, int32, EditorDataStorageCreationCallbackRef)", [this]()
					{
						for (int32 RowCount = 1; RowCount <= 2; ++RowCount)
						{
							It(FString::Printf(TEXT("should invoke Add observer %d times when called with table containing data column"), RowCount), [this, RowCount]()
							{
								int64 PreviousQueryCallCount = DataColumnA_AddObserverCallCount;
							
								auto RowInitializeCallback = [this](RowHandle RowHandle)
								{
									CreatedRows.Add(RowHandle);
								};
															
								TestTrue(TEXT("Expect BatchAddRow to succeed"), TedsInterface->BatchAddRow(TestTableHandleA, RowCount, RowInitializeCallback));
							
								TestEqual(TEXT("Expect observer to be called correct number of times"), DataColumnA_AddObserverCallCount, PreviousQueryCallCount + RowCount);
							});
						}
					});

					Describe("RegisterQuery", [this]()
					{
						It("QueryCondition", [this]()
						{
							using namespace Queries;
							auto Query = TedsInterface->RegisterQuery(
								Select()
								.ReadOnly<FTestColumnD>()
								.Where((TColumn<FTestColumnA>() && TColumn<FTestColumnB>()) || TColumn<FTestColumnC>())
								.Compile());

							if(!TestNotEqual(TEXT("Expect RegisterQuery to provide a valid query handle"), Query, InvalidQueryHandle))
							{
								return;
							}

							// Should not match
							{
								// Expected to have FTestColumnA && FTestColumnB but not FTestColumnD
								RowHandle Handle = TedsInterface->AddRow(TestTableHandleA);
								CreatedRows.Add(Handle);
							}

							// Should match
							{
								// Expected to have FTestColumnA && FTestColumnB
								RowHandle Handle = TedsInterface->AddRow(TestTableHandleA);
								CreatedRows.Add(Handle);
								TedsInterface->AddColumn<FTestColumnD>(Handle, FTestColumnD{});
							}

							// Should not match
							{
								// Expected to have FTestColumnA only
								RowHandle Handle = TedsInterface->AddRow(TestTableHandleA);
								CreatedRows.Add(Handle);
								TedsInterface->RemoveColumn<FTestColumnB>(Handle);
								TedsInterface->AddColumn<FTestColumnD>(Handle, FTestColumnD{});
							}

							// Should match
							{
								// Expected to have FTestColumnC only
								RowHandle Handle = TedsInterface->AddRow(TestTableHandleA);
								CreatedRows.Add(Handle);
								TedsInterface->RemoveColumn<FTestColumnA>(Handle);
								TedsInterface->RemoveColumn<FTestColumnB>(Handle);
								TedsInterface->AddColumn<FTestColumnC>(Handle, FTestColumnC{});
								TedsInterface->AddColumn<FTestColumnD>(Handle, FTestColumnD{});
							}

							FQueryResult Result = TedsInterface->RunQuery(
								Query,
								CreateDirectQueryCallbackBinding([](IDirectQueryContext& Context, const RowHandle* RowHandles, const FTestColumnD* DColumns)
							{
									
							}));

							TestEqual(TEXT("Expect number of rows matched equal to created rows"), Result.Count, 2);

							TedsInterface->UnregisterQuery(Query);
						});
					});

					Describe("", [this]()
					{
						BeforeEach([this]()
						{
							CreateTestRows(1);
						});

						Describe("RemoveRow(TableHandle)", [this]()
						{
							It("should remove row when called", [this]()
							{
								RowHandle Row = CreatedRows[0];
								TestTrue("Row is available", TedsInterface->IsRowAvailable(Row));

								TedsInterface->RemoveRow(Row);
							

								TestFalse("Row is not available", TedsInterface->IsRowAvailable(Row));

								CreatedRows.RemoveAt(0);
							});
						
							It("should call observer of removed data column when called on row that has the column", [this]()
							{
								int64 PreviousQueryCallCount = DataColumnB_RemoveObserverCallCount;
							
								RowHandle Row = CreatedRows[0];
								TedsInterface->RemoveRow(Row);

								TestEqual("Expected observer called", DataColumnB_RemoveObserverCallCount, PreviousQueryCallCount + 1);

								CreatedRows.RemoveAt(0);
							});
						
							It("should call observer of removed tag column when called on row that has the column", [this]()
							{
								int64 PreviousQueryCallCount = TagColumnB_RemoveObserverCallCount;
							
								RowHandle Row = CreatedRows[0];
								TedsInterface->RemoveRow(Row);
							
								TestEqual("Expected observer called", TagColumnB_RemoveObserverCallCount, PreviousQueryCallCount + 1);

								CreatedRows.RemoveAt(0);
							});
						});
					
						Describe("AddColumn(RowHandle, const UScriptStruct*)", [this]()
						{					
							It("should add data column when called", [this]()
							{
								RowHandle Row = CreatedRows[0];
								TestFalse("Expect row to not have column about to be added",
									TedsInterface->HasColumns(Row, MakeArrayView({FTestColumnC::StaticStruct()})));

								TedsInterface->AddColumn(Row, FTestColumnC::StaticStruct());

								TestTrue("Expect row to have column added",
									TedsInterface->HasColumns(Row, MakeArrayView({FTestColumnC::StaticStruct()})));

							});

							It("should invoke registered observer when called with data column", [this]()
							{
								int64 PreviousQueryCallCount = DataColumnC_AddObserverCallCount;
								RowHandle Row = CreatedRows[0];
								TedsInterface->AddColumn(Row, FTestColumnC::StaticStruct());

								TestEqual("Expect observer to have been called one time", DataColumnC_AddObserverCallCount, PreviousQueryCallCount + 1);
							});

							It("should add tag column when called", [this]()
							{
								RowHandle Row = CreatedRows[0];
								TestFalse("Expect row to not have column about to be added",
									TedsInterface->HasColumns(Row, MakeArrayView({FTestTagColumnC::StaticStruct()})));

								TedsInterface->AddColumn(Row, FTestTagColumnC::StaticStruct());

								TestTrue("Expect row to have column added",
									TedsInterface->HasColumns(Row, MakeArrayView({FTestTagColumnC::StaticStruct()})));

							});

							It("should invoke registered observer when called with tag column", [this]()
							{
								int64 PreviousQueryCallCount = TagColumnC_AddObserverCallCount;
								RowHandle Row = CreatedRows[0];
								TedsInterface->AddColumn(Row, FTestTagColumnC::StaticStruct());

								TestEqual("Expect observer to have been called one time", TagColumnC_AddObserverCallCount, PreviousQueryCallCount + 1);
							});
						});
					
						Describe("RemoveColumn(RowHandle, TConstArrayView<const UScriptStruct*>)", [this]()
						{
							It("should remove a single column when called", [this]()
							{
								RowHandle Row = CreatedRows[0];
								TestTrue("Expected to have column about to be removed",
									TedsInterface->HasColumns(Row, MakeArrayView({FTestColumnB::StaticStruct()})));
							
								TedsInterface->RemoveColumn(Row, FTestColumnB::StaticStruct());

								TestFalse("Expected to no longer have removed column",
									TedsInterface->HasColumns(Row, MakeArrayView({FTestColumnB::StaticStruct()})));
							});

							It("should invoke registered data column observer when called", [this]()
							{
								int64 PreviousQueryCallCount = DataColumnB_RemoveObserverCallCount;
								RowHandle Row = CreatedRows[0];
							
								TedsInterface->RemoveColumn(Row, FTestColumnB::StaticStruct());
							
								TestEqual("Expect observer to have been called one time", DataColumnB_RemoveObserverCallCount, PreviousQueryCallCount + 1);
							});

							It("should remove a single tag column when called", [this]()
							{
								RowHandle Row = CreatedRows[0];
								TestTrue("Expected to have column about to be removed",
									TedsInterface->HasColumns(Row, MakeArrayView({FTestTagColumnB::StaticStruct()})));
													
								TedsInterface->RemoveColumn(Row, FTestTagColumnB::StaticStruct());

								TestFalse("Expected to no longer have removed column",
									TedsInterface->HasColumns(Row, MakeArrayView({FTestTagColumnB::StaticStruct()})));
							});

							It("should invoke registered tag column observer when called", [this]()
							{
								int64 PreviousQueryCallCount = TagColumnB_RemoveObserverCallCount;
								RowHandle Row = CreatedRows[0];
							
								TedsInterface->RemoveColumn(Row, FTestTagColumnB::StaticStruct());
							
								TestEqual("Expect observer to have been called one time", TagColumnB_RemoveObserverCallCount, PreviousQueryCallCount + 1);
							});
						});

						Describe("AddColumns(RowHandle, TConstArrayView<const UScriptStruct*>)", [this]()
						{
							It("should add a single column when called with single data column", [this]()
							{
								TArray<const UScriptStruct*> Columns = {FTestColumnC::StaticStruct(), FTestColumnD::StaticStruct()};
							
								RowHandle Row = CreatedRows[0];
								TestFalse("Expected to not have column about to be added",
									TedsInterface->HasColumns(Row, Columns));

								TedsInterface->AddColumns(Row, Columns);

								TestTrue("Expected to have column about to be added", 
								TedsInterface->HasColumns(Row, Columns));
							});

							It("should add multiple column when called with multiple data columns", [this]()
							{
								TArray<const UScriptStruct*> Columns = {FTestColumnC::StaticStruct(), FTestColumnD::StaticStruct()};
							
								RowHandle Row = CreatedRows[0];
								TestFalse("Expected to not have column about to be added", 
								TedsInterface->HasColumns(Row, Columns));

								TedsInterface->AddColumns(Row, Columns);

								TestTrue("Expected to have column about to be added",
									TedsInterface->HasColumns(Row, Columns));
							});

							It("should invoke registered data column observer when called", [this]()
							{
								TArray<const UScriptStruct*> Columns = {FTestColumnC::StaticStruct()};
							
								int64 PreviousQueryCallCount = DataColumnC_AddObserverCallCount;
								RowHandle Row = CreatedRows[0];
							
								TedsInterface->AddColumns(Row, Columns);

								TestEqual("Expect observer to have been called one time", DataColumnC_AddObserverCallCount, PreviousQueryCallCount + 1);
							});

							It("should add a single column when called with single tag column", [this]()
							{
								TArray<const UScriptStruct*> Columns = {FTestTagColumnC::StaticStruct(), FTestTagColumnD::StaticStruct()};
													
								RowHandle Row = CreatedRows[0];
								TestFalse("Expected to not have column about to be added",
									TedsInterface->HasColumns(Row, Columns));

								TedsInterface->AddColumns(Row, Columns);

								TestTrue("Expected to have column about to be added", 
								TedsInterface->HasColumns(Row, Columns));
							});

							It("should add multiple column when called with multiple tag columns", [this]()
							{
								TArray<const UScriptStruct*> Columns = {FTestTagColumnC::StaticStruct(), FTestTagColumnD::StaticStruct()};
													
								RowHandle Row = CreatedRows[0];
								TestFalse("Expected to not have column about to be added", 
								TedsInterface->HasColumns(Row, Columns));

								TedsInterface->AddColumns(Row, Columns);

								TestTrue("Expected to have column about to be added",
									TedsInterface->HasColumns(Row, Columns));
							});

							It("should invoke registered tag column added observer when called", [this]()
							{
								TArray<const UScriptStruct*> Columns = {FTestTagColumnC::StaticStruct()};
													
								int64 PreviousQueryCallCount = TagColumnC_AddObserverCallCount;
								RowHandle Row = CreatedRows[0];
								TedsInterface->AddColumns(Row, Columns);

								TestEqual("Expect observer to have been called one time", TagColumnC_AddObserverCallCount, PreviousQueryCallCount + 1);
							});
						});

						Describe("RemoveColumns(RowHandle, TConstArrayView<const UScriptStruct*>)", [this]()
						{
							It("should remove a single column when RemoveColumns called with single column", [this]()
							{
								TArray<const UScriptStruct*> Columns = {FTestColumnB::StaticStruct()};
							
								RowHandle Row = CreatedRows[0];
								TestTrue("Expected to not column about to be removed",
									TedsInterface->HasColumns(Row, Columns));

								TedsInterface->RemoveColumns(Row, Columns);

								TestFalse("Expected to not have column that was removed", 
								TedsInterface->HasColumns(Row, MakeArrayView({FTestColumnB::StaticStruct()})));
							});

							It("should remove all columns when RemoveColumns called with multiple columns", [this]()
							{
								TArray<const UScriptStruct*> Columns = {FTestColumnA::StaticStruct(), FTestColumnB::StaticStruct()};
							
								RowHandle Row = CreatedRows[0];
								TestTrue("Expected to have columns about to be removed", 
								TedsInterface->HasColumns(Row, Columns));

								TedsInterface->RemoveColumns(Row, Columns);

								TestFalse("Expected to have column about to be added",
									TedsInterface->HasColumns(Row, Columns));
							});

							It("should invoke registered observer when RemoveColumns called", [this]()
							{
								TArray<const UScriptStruct*> Columns = {FTestColumnB::StaticStruct()};

								int64 PreviousQueryCallCount = DataColumnB_RemoveObserverCallCount;
								RowHandle Row = CreatedRows[0];
								TedsInterface->RemoveColumns(Row, Columns);

								TestEqual("Expect observer to have been called one time", DataColumnB_RemoveObserverCallCount, PreviousQueryCallCount + 1);
							});
						});

						Describe("AddRemoveColumns(RowHandle, TConstArrayView<const UScriptStruct*>, TConstArrayView<const UScriptStruct*>)", [this]()
						{
							It("should add a data column and remove a data column in a single call", [this]()
							{
								TArray<const UScriptStruct*> ColumnsToAdd = {FTestColumnC::StaticStruct()};
								TArray<const UScriptStruct*> ColumnsToRemove = {FTestColumnB::StaticStruct()};
								RowHandle Row = CreatedRows[0];

								TestFalse("Row should not have column to be added",
									TedsInterface->HasColumns(Row, MakeArrayView({FTestColumnC::StaticStruct()})));
								TestTrue("Row should have column to be removed",
									TedsInterface->HasColumns(Row, MakeArrayView({FTestColumnB::StaticStruct()})));

								TedsInterface->AddRemoveColumns(Row, ColumnsToAdd, ColumnsToRemove);

								TestTrue("Row should now have added column",
									TedsInterface->HasColumns(Row, MakeArrayView({FTestColumnC::StaticStruct()})));
								TestFalse("Row should no longer have removed column",
									TedsInterface->HasColumns(Row, MakeArrayView({FTestColumnB::StaticStruct()})));
							});

							It("should add a tag column and remove a tag column in a single call", [this]()
							{
								TArray<const UScriptStruct*> ColumnsToAdd = {FTestTagColumnC::StaticStruct()};
								TArray<const UScriptStruct*> ColumnsToRemove = {FTestTagColumnB::StaticStruct()};
								RowHandle Row = CreatedRows[0];

								TestFalse("Row should not have tag column to be added",
									TedsInterface->HasColumns(Row, MakeArrayView({FTestTagColumnC::StaticStruct()})));
								TestTrue("Row should have tag column to be removed",
									TedsInterface->HasColumns(Row, MakeArrayView({FTestTagColumnB::StaticStruct()})));

								TedsInterface->AddRemoveColumns(Row, ColumnsToAdd, ColumnsToRemove);

								TestTrue("Row should now have added tag column",
									TedsInterface->HasColumns(Row, MakeArrayView({FTestTagColumnC::StaticStruct()})));
								TestFalse("Row should no longer have removed tag column",
									TedsInterface->HasColumns(Row, MakeArrayView({FTestTagColumnB::StaticStruct()})));
							});

							It("should add a data column and remove a tag column in a single call", [this]()
							{
								TArray<const UScriptStruct*> ColumnsToAdd = {FTestColumnC::StaticStruct()};
								TArray<const UScriptStruct*> ColumnsToRemove = {FTestTagColumnB::StaticStruct()};
								RowHandle Row = CreatedRows[0];

								TedsInterface->AddRemoveColumns(Row, ColumnsToAdd, ColumnsToRemove);

								TestTrue("Row should now have added data column",
									TedsInterface->HasColumns(Row, MakeArrayView({FTestColumnC::StaticStruct()})));
								TestFalse("Row should no longer have removed tag column",
									TedsInterface->HasColumns(Row, MakeArrayView({FTestTagColumnB::StaticStruct()})));
							});

							It("should invoke add observer for the added column", [this]()
							{
								int64 PreviousAddCount = DataColumnC_AddObserverCallCount;
								TArray<const UScriptStruct*> ColumnsToAdd = {FTestColumnC::StaticStruct()};
								TArray<const UScriptStruct*> ColumnsToRemove = {};
								RowHandle Row = CreatedRows[0];

								TedsInterface->AddRemoveColumns(Row, ColumnsToAdd, ColumnsToRemove);

								TestEqual("Add observer should fire once", DataColumnC_AddObserverCallCount, PreviousAddCount + 1);
							});

							It("should invoke remove observer for the removed column", [this]()
							{
								int64 PreviousRemoveCount = DataColumnB_RemoveObserverCallCount;
								TArray<const UScriptStruct*> ColumnsToAdd = {};
								TArray<const UScriptStruct*> ColumnsToRemove = {FTestColumnB::StaticStruct()};
								RowHandle Row = CreatedRows[0];

								TedsInterface->AddRemoveColumns(Row, ColumnsToAdd, ColumnsToRemove);

								TestEqual("Remove observer should fire once", DataColumnB_RemoveObserverCallCount, PreviousRemoveCount + 1);
							});
						});
					});

					Describe("BatchAddRemoveColumns(TConstArrayView<RowHandle>, TConstArrayView<const UScriptStruct*>, TConstArrayView<const UScriptStruct*>)", [this]()
					{
						BeforeEach([this]()
						{
							CreateTestRows(2);
						});

						It("should add and remove columns on all provided rows", [this]()
						{
							TArray<const UScriptStruct*> ColumnsToAdd = {FTestColumnC::StaticStruct()};
							TArray<const UScriptStruct*> ColumnsToRemove = {FTestColumnB::StaticStruct()};

							TedsInterface->BatchAddRemoveColumns(CreatedRows, ColumnsToAdd, ColumnsToRemove);

							for (RowHandle Row : CreatedRows)
							{
								TestTrue("Each row should have the added column",
									TedsInterface->HasColumns(Row, MakeArrayView({FTestColumnC::StaticStruct()})));
								TestFalse("Each row should not have the removed column",
									TedsInterface->HasColumns(Row, MakeArrayView({FTestColumnB::StaticStruct()})));
							}
						});

						It("should invoke add observer once per row", [this]()
						{
							int64 PreviousAddCount = DataColumnC_AddObserverCallCount;
							TArray<const UScriptStruct*> ColumnsToAdd = {FTestColumnC::StaticStruct()};
							TArray<const UScriptStruct*> ColumnsToRemove = {};

							TedsInterface->BatchAddRemoveColumns(CreatedRows, ColumnsToAdd, ColumnsToRemove);

							TestEqual("Add observer should fire once per row",
								DataColumnC_AddObserverCallCount, PreviousAddCount + (int64)CreatedRows.Num());
						});

						It("should invoke remove observer once per row", [this]()
						{
							int64 PreviousRemoveCount = DataColumnB_RemoveObserverCallCount;
							TArray<const UScriptStruct*> ColumnsToAdd = {};
							TArray<const UScriptStruct*> ColumnsToRemove = {FTestColumnB::StaticStruct()};

							TedsInterface->BatchAddRemoveColumns(CreatedRows, ColumnsToAdd, ColumnsToRemove);

							TestEqual("Remove observer should fire once per row",
								DataColumnB_RemoveObserverCallCount, PreviousRemoveCount + (int64)CreatedRows.Num());
						});
					});

					Describe("AddColumns(FRowHandleArrayView, TConstArrayView<const UScriptStruct*>)", [this]()
					{
						BeforeEach([this]()
						{
							CreateTestRows(2);
						});

						It("should add zero-initialized columns to all active rows", [this]()
						{
							TArray<const UScriptStruct*> ColumnsToAdd = {FTestColumnC::StaticStruct()};
							TedsInterface->AddColumns(FRowHandleArrayView(CreatedRows, FRowHandleArrayView::EFlags::None), ColumnsToAdd);

							for (RowHandle Row : CreatedRows)
							{
								TestTrue("Each row should have the added column",
									TedsInterface->HasColumns(Row, MakeArrayView({FTestColumnC::StaticStruct()})));
							}
						});

						It("should invoke add observer once per active row", [this]()
						{
							int64 PreviousAddCount = DataColumnC_AddObserverCallCount;
							TArray<const UScriptStruct*> ColumnsToAdd = {FTestColumnC::StaticStruct()};
							TedsInterface->AddColumns(FRowHandleArrayView(CreatedRows, FRowHandleArrayView::EFlags::None), ColumnsToAdd);

							TestEqual("Add observer should fire once per row",
								DataColumnC_AddObserverCallCount, PreviousAddCount + (int64)CreatedRows.Num());
						});

#if WITH_EDITOR
						It("should apply zero-initialized columns to all reserved rows after materialization and tick", [this]()
						{
							TArray<RowHandle> ReservedRows;
							TedsInterface->BatchReserveRows(2, [&ReservedRows](RowHandle Row)
							{
								ReservedRows.Add(Row);
							});
							CreatedRows.Append(ReservedRows);

							TArray<const UScriptStruct*> ColumnsToAdd = {FTestColumnC::StaticStruct()};
							TedsInterface->AddColumns(FRowHandleArrayView(ReservedRows, FRowHandleArrayView::EFlags::None), ColumnsToAdd);

							for (RowHandle Reserved : ReservedRows)
							{
								TedsInterface->AddRow(Reserved, TestTableHandleA);
							}

							FTickableEditorObject::TickObjects(-1.f);

							for (RowHandle Reserved : ReservedRows)
							{
								TestTrue("Added column should be present on all reserved rows after tick",
									TedsInterface->HasColumns(Reserved, MakeArrayView({FTestColumnC::StaticStruct()})));
							}
						});

						It("should immediately apply to active rows and defer for reserved rows in a mixed batch", [this]()
						{
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);

							TArray<RowHandle> MixedRows = {CreatedRows[0], Reserved};
							TArray<const UScriptStruct*> ColumnsToAdd = {FTestColumnC::StaticStruct()};
							TedsInterface->AddColumns(FRowHandleArrayView(MixedRows, FRowHandleArrayView::EFlags::None), ColumnsToAdd);

							TestTrue("Active row should immediately have the added column",
								TedsInterface->HasColumns(CreatedRows[0], MakeArrayView({FTestColumnC::StaticStruct()})));

							TedsInterface->AddRow(Reserved, TestTableHandleA);
							FTickableEditorObject::TickObjects(-1.f);

							TestTrue("Reserved row should have the added column after tick",
								TedsInterface->HasColumns(Reserved, MakeArrayView({FTestColumnC::StaticStruct()})));
						});
#endif // WITH_EDITOR
					});

					Describe("RemoveColumns(FRowHandleArrayView, TConstArrayView<const UScriptStruct*>)", [this]()
					{
						BeforeEach([this]()
						{
							CreateTestRows(2);
						});

						It("should remove a column from all active rows", [this]()
						{
							TArray<const UScriptStruct*> ColumnsToRemove = {FTestColumnB::StaticStruct()};
							TedsInterface->RemoveColumns(FRowHandleArrayView(CreatedRows, FRowHandleArrayView::EFlags::None), ColumnsToRemove);

							for (RowHandle Row : CreatedRows)
							{
								TestFalse("Each row should not have the removed column",
									TedsInterface->HasColumns(Row, MakeArrayView({FTestColumnB::StaticStruct()})));
							}
						});

						It("should invoke remove observer once per active row", [this]()
						{
							int64 PreviousRemoveCount = DataColumnB_RemoveObserverCallCount;
							TArray<const UScriptStruct*> ColumnsToRemove = {FTestColumnB::StaticStruct()};
							TedsInterface->RemoveColumns(FRowHandleArrayView(CreatedRows, FRowHandleArrayView::EFlags::None), ColumnsToRemove);

							TestEqual("Remove observer should fire once per row",
								DataColumnB_RemoveObserverCallCount, PreviousRemoveCount + (int64)CreatedRows.Num());
						});

#if WITH_EDITOR
						It("should apply to all reserved rows after materialization and tick", [this]()
						{
							TArray<RowHandle> ReservedRows;
							TedsInterface->BatchReserveRows(2, [&ReservedRows](RowHandle Row)
							{
								ReservedRows.Add(Row);
							});
							CreatedRows.Append(ReservedRows);

							TArray<const UScriptStruct*> ColumnsToRemove = {FTestColumnB::StaticStruct()};
							TedsInterface->RemoveColumns(FRowHandleArrayView(ReservedRows, FRowHandleArrayView::EFlags::None), ColumnsToRemove);

							for (RowHandle Reserved : ReservedRows)
							{
								TedsInterface->AddRow(Reserved, TestTableHandleA);
							}

							FTickableEditorObject::TickObjects(-1.f);

							for (RowHandle Reserved : ReservedRows)
							{
								TestFalse("Removed column should not be present on any reserved row after tick",
									TedsInterface->HasColumns(Reserved, MakeArrayView({FTestColumnB::StaticStruct()})));
								TestTrue("Other table columns should still be present",
									TedsInterface->HasColumns(Reserved, MakeArrayView({FTestColumnA::StaticStruct()})));
							}
						});

						It("should immediately apply to active rows and defer for reserved rows in a mixed batch", [this]()
						{
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);

							TArray<RowHandle> MixedRows = {CreatedRows[0], Reserved};
							TArray<const UScriptStruct*> ColumnsToRemove = {FTestColumnB::StaticStruct()};
							TedsInterface->RemoveColumns(FRowHandleArrayView(MixedRows, FRowHandleArrayView::EFlags::None), ColumnsToRemove);

							TestFalse("Active row should immediately have the column removed",
								TedsInterface->HasColumns(CreatedRows[0], MakeArrayView({FTestColumnB::StaticStruct()})));

							TedsInterface->AddRow(Reserved, TestTableHandleA);
							FTickableEditorObject::TickObjects(-1.f);

							TestFalse("Reserved row should not have the removed column after tick",
								TedsInterface->HasColumns(Reserved, MakeArrayView({FTestColumnB::StaticStruct()})));
						});
#endif // WITH_EDITOR
					});

					Describe("Custom-initialized column operations (FColumnCreationInfo path)", [this]()
					{
						BeforeEach([this]()
						{
							CreateTestRows(1);
						});

						It("Active: should set the column to the provided value", [this]()
						{
							using namespace Queries;
							RowHandle Row = CreatedRows[0];
							int32 ObservedValue = -1;

							QueryHandle ObserverHandle = TedsInterface->RegisterQuery(
								Select(
									TEXT("Verify FTestColumnInt is initialized when observer fires"),
									FObserver::OnAdd<FTestColumnInt>(),
									[&ObservedValue](IQueryContext&, const FTestColumnInt& TestColumn)
									{
										ObservedValue = TestColumn.TestInt;
									})
								.Compile());

							TedsInterface->ChangeColumns(Row).AddData(FTestColumnInt{ .TestInt = 42 }).Commit();

							TedsInterface->UnregisterQuery(ObserverHandle);

							const FTestColumnInt* ColumnData = TedsInterface->GetColumn<FTestColumnInt>(Row);
							if (TestNotNull(TEXT("Column should be present after ChangeColumns AddData"), ColumnData))
							{
								TestEqual(TEXT("Column should have the initialized value"), ColumnData->TestInt, 42);
							}
							TestEqual(TEXT("Observer should see the initialized value, not zero"), ObservedValue, 42);
						});
#if WITH_EDITOR
						It("Deferred: should set the column to the provided value", [this]()
						{
							using namespace Queries;
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);
							int32 ObservedValue = -1;

							QueryHandle ObserverHandle = TedsInterface->RegisterQuery(
								Select(
									TEXT("Verify FTestColumnInt is initialized when deferred observer fires"),
									FObserver::OnAdd<FTestColumnInt>(),
									[&ObservedValue](IQueryContext&, const FTestColumnInt& TestColumn)
									{
										ObservedValue = TestColumn.TestInt;
									})
								.Compile());

							TedsInterface->ChangeColumns(Reserved).AddData(FTestColumnInt{ .TestInt = 42 }).Commit();

							TedsInterface->AddRow(Reserved, TestTableHandleA);

							TestNull(TEXT("Column should not be present before tick"),
								TedsInterface->GetColumn<FTestColumnInt>(Reserved));

							FTickableEditorObject::TickObjects(-1.f);

							TedsInterface->UnregisterQuery(ObserverHandle);

							const FTestColumnInt* ColumnData = TedsInterface->GetColumn<FTestColumnInt>(Reserved);
							if (TestNotNull(TEXT("Column should be present after tick"), ColumnData))
							{
								TestEqual(TEXT("Column should have the initialized value after tick"), ColumnData->TestInt, 42);
							}
							TestEqual(TEXT("Deferred observer should see the initialized value, not zero"), ObservedValue, 42);
						});
#endif // WITH_EDITOR

						It("Active: should set the string column to the provided value", [this]()
						{
							RowHandle Row = CreatedRows[0];

							TedsInterface->ChangeColumns(Row).AddData(FTestColumnString{ .TestString = TEXT("hello") }).Commit();

							const FTestColumnString* ColumnData = TedsInterface->GetColumn<FTestColumnString>(Row);
							if (TestNotNull(TEXT("String column should be present after ChangeColumns AddData"), ColumnData))
							{
								TestEqual(TEXT("String column should have the initialized value"),
									ColumnData->TestString, FString(TEXT("hello")));
							}
						});
#if WITH_EDITOR
						It("Deferred: should set the string column to the provided value", [this]()
						{
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);

							TedsInterface->ChangeColumns(Reserved).AddData(FTestColumnString{ .TestString = TEXT("hello") }).Commit();

							TedsInterface->AddRow(Reserved, TestTableHandleA);

							TestNull(TEXT("String column should not be present before tick"),
								TedsInterface->GetColumn<FTestColumnString>(Reserved));

							FTickableEditorObject::TickObjects(-1.f);

							const FTestColumnString* ColumnData = TedsInterface->GetColumn<FTestColumnString>(Reserved);
							if (TestNotNull(TEXT("String column should be present after tick"), ColumnData))
							{
								TestEqual(TEXT("String column should have the initialized value after tick"),
									ColumnData->TestString, FString(TEXT("hello")));
							}
						});
#endif // WITH_EDITOR

						It("Active: should set the column when mixed with zero-initialized columns", [this]()
						{
							using namespace Queries;
							RowHandle Row = CreatedRows[0];
							int32 ObservedValue = -1;

							QueryHandle ObserverHandle = TedsInterface->RegisterQuery(
								Select(
									TEXT("Verify FTestColumnInt is initialized when observer fires alongside tag"),
									FObserver::OnAdd<FTestColumnInt>(),
									[&ObservedValue](IQueryContext&, const FTestColumnInt& TestColumn)
									{
										ObservedValue = TestColumn.TestInt;
									})
								.Compile());

							TedsInterface->ChangeColumns(Row).AddData(FTestColumnInt{ .TestInt = 77 }).AddZeroed<FTestTagColumnC>().Commit();

							TedsInterface->UnregisterQuery(ObserverHandle);

							const FTestColumnInt* ColumnData = TedsInterface->GetColumn<FTestColumnInt>(Row);
							if (TestNotNull(TEXT("Data column should be present"), ColumnData))
							{
								TestEqual(TEXT("Data column should have the initialized value"), ColumnData->TestInt, 77);
							}
							TestTrue(TEXT("Zero-initialized tag column should also be present"),
								TedsInterface->HasColumns(Row, MakeArrayView({FTestTagColumnC::StaticStruct()})));
							TestEqual(TEXT("Observer should see initialized value when fired alongside tag column"), ObservedValue, 77);
						});
#if WITH_EDITOR
						It("Deferred: should set the column when mixed with zero-initialized columns", [this]()
						{
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);

							TedsInterface->ChangeColumns(Reserved).AddData(FTestColumnInt{ .TestInt = 77 }).AddZeroed<FTestTagColumnC>().Commit();

							TedsInterface->AddRow(Reserved, TestTableHandleA);

							FTickableEditorObject::TickObjects(-1.f);

							const FTestColumnInt* ColumnData = TedsInterface->GetColumn<FTestColumnInt>(Reserved);
							if (TestNotNull(TEXT("FTestColumnInt should be present after tick"), ColumnData))
							{
								TestEqual(TEXT("FTestColumnInt should have the initialized value after tick"), ColumnData->TestInt, 77);
							}
							TestTrue(TEXT("Zero-initialized FTestTagColumnC should be present after tick"),
								TedsInterface->HasColumns<FTestTagColumnC>(Reserved));
						});
#endif // WITH_EDITOR

						It("Active: should set multiple data columns to their provided values", [this]()
						{
							RowHandle Row = CreatedRows[0];

							TedsInterface->ChangeColumns(Row)
								.AddData(FTestColumnInt{ .TestInt = 42 })
								.AddData(FTestColumnString{ .TestString = TEXT("hello") })
								.Commit();

							const FTestColumnInt* IntColumn = TedsInterface->GetColumn<FTestColumnInt>(Row);
							if (TestNotNull(TEXT("FTestColumnInt should be present"), IntColumn))
							{
								TestEqual(TEXT("FTestColumnInt should have the initialized value"), IntColumn->TestInt, 42);
							}
							const FTestColumnString* StringColumn = TedsInterface->GetColumn<FTestColumnString>(Row);
							if (TestNotNull(TEXT("FTestColumnString should be present"), StringColumn))
							{
								TestEqual(TEXT("FTestColumnString should have the initialized value"),
									StringColumn->TestString, FString(TEXT("hello")));
							}
						});
#if WITH_EDITOR
						It("Deferred: should set multiple data columns to their provided values", [this]()
						{
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);

							TedsInterface->ChangeColumns(Reserved)
								.AddData(FTestColumnInt{ .TestInt = 42 })
								.AddData(FTestColumnString{ .TestString = TEXT("hello") })
								.Commit();

							TedsInterface->AddRow(Reserved, TestTableHandleA);

							FTickableEditorObject::TickObjects(-1.f);

							const FTestColumnInt* IntColumn = TedsInterface->GetColumn<FTestColumnInt>(Reserved);
							if (TestNotNull(TEXT("FTestColumnInt should be present after tick"), IntColumn))
							{
								TestEqual(TEXT("FTestColumnInt should have the initialized value after tick"), IntColumn->TestInt, 42);
							}
							const FTestColumnString* StringColumn = TedsInterface->GetColumn<FTestColumnString>(Reserved);
							if (TestNotNull(TEXT("FTestColumnString should be present after tick"), StringColumn))
							{
								TestEqual(TEXT("FTestColumnString should have the initialized value after tick"),
									StringColumn->TestString, FString(TEXT("hello")));
							}
						});
#endif // WITH_EDITOR

						It("Active: should add a custom-initialized column and remove another in one call", [this]()
						{
							RowHandle Row = CreatedRows[0];

							TestTrue(TEXT("FTestColumnB should be present before AddRemoveColumns"),
								TedsInterface->HasColumns<FTestColumnB>(Row));

							FTestColumnInt TestData;
							TestData.TestInt = 55;
							FColumnCreationInfo Info;
							Info.ColumnType = FTestColumnInt::StaticStruct();
							Info.ColumnData = &TestData;
							Info.MoveConstructor = [](const UScriptStruct&, void* Destination, void* Source)
							{
								new(Destination) FTestColumnInt(MoveTemp(*static_cast<FTestColumnInt*>(Source)));
							};
							TArray<const UScriptStruct*> ColumnsToRemove = {FTestColumnB::StaticStruct()};
							TedsInterface->AddRemoveColumns(Row, TArrayView<FColumnCreationInfo>(&Info, 1), ColumnsToRemove);

							const FTestColumnInt* IntColumn = TedsInterface->GetColumn<FTestColumnInt>(Row);
							if (TestNotNull(TEXT("FTestColumnInt should be present after AddRemoveColumns"), IntColumn))
							{
								TestEqual(TEXT("FTestColumnInt should have the initialized value"), IntColumn->TestInt, 55);
							}
							TestFalse(TEXT("FTestColumnB should have been removed"),
								TedsInterface->HasColumns<FTestColumnB>(Row));
						});
#if WITH_EDITOR
						It("Deferred: should add a custom-initialized column and remove another in one call", [this]()
						{
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);

							FTestColumnInt TestData;
							TestData.TestInt = 55;
							FColumnCreationInfo Info;
							Info.ColumnType = FTestColumnInt::StaticStruct();
							Info.ColumnData = &TestData;
							Info.MoveConstructor = [](const UScriptStruct&, void* Destination, void* Source)
							{
								new(Destination) FTestColumnInt(MoveTemp(*static_cast<FTestColumnInt*>(Source)));
							};
							Info.CopyConstructor = [](const UScriptStruct&, void* Destination, void* Source)
							{
								new(Destination) FTestColumnInt(*static_cast<const FTestColumnInt*>(Source));
							};
							TArray<const UScriptStruct*> ColumnsToRemove = {FTestColumnB::StaticStruct()};
							TedsInterface->AddRemoveColumns(Reserved, TArrayView<FColumnCreationInfo>(&Info, 1), ColumnsToRemove);

							TedsInterface->AddRow(Reserved, TestTableHandleA);

							TestTrue(TEXT("FTestColumnB should be present after materialization but before tick"),
								TedsInterface->HasColumns<FTestColumnB>(Reserved));

							FTickableEditorObject::TickObjects(-1.f);

							const FTestColumnInt* IntColumn = TedsInterface->GetColumn<FTestColumnInt>(Reserved);
							if (TestNotNull(TEXT("FTestColumnInt should be present after tick"), IntColumn))
							{
								TestEqual(TEXT("FTestColumnInt should have the initialized value after tick"), IntColumn->TestInt, 55);
							}
							TestFalse(TEXT("FTestColumnB should have been removed after tick"),
								TedsInterface->HasColumns<FTestColumnB>(Reserved));
						});
#endif // WITH_EDITOR

						It("Active: should add data and zero-initialized columns while removing another", [this]()
						{
							RowHandle Row = CreatedRows[0];

							TestTrue(TEXT("FTestColumnB should be present before AddRemoveColumns"),
								TedsInterface->HasColumns<FTestColumnB>(Row));

							FTestColumnInt TestData;
							TestData.TestInt = 88;
							FColumnCreationInfo Info;
							Info.ColumnType = FTestColumnInt::StaticStruct();
							Info.ColumnData = &TestData;
							Info.MoveConstructor = [](const UScriptStruct&, void* Destination, void* Source)
							{
								new(Destination) FTestColumnInt(MoveTemp(*static_cast<FTestColumnInt*>(Source)));
							};
							TArray<const UScriptStruct*> ZeroInitToAdd = {FTestTagColumnC::StaticStruct()};
							TArray<const UScriptStruct*> ColumnsToRemove = {FTestColumnB::StaticStruct()};
							TedsInterface->AddRemoveColumns(Row,
								TArrayView<FColumnCreationInfo>(&Info, 1), ZeroInitToAdd, ColumnsToRemove);

							const FTestColumnInt* IntColumn = TedsInterface->GetColumn<FTestColumnInt>(Row);
							if (TestNotNull(TEXT("FTestColumnInt should be present"), IntColumn))
							{
								TestEqual(TEXT("FTestColumnInt should have the initialized value"), IntColumn->TestInt, 88);
							}
							TestTrue(TEXT("Zero-initialized FTestTagColumnC should be present"),
								TedsInterface->HasColumns(Row, MakeArrayView({FTestTagColumnC::StaticStruct()})));
							TestFalse(TEXT("FTestColumnB should have been removed"),
								TedsInterface->HasColumns(Row, MakeArrayView({FTestColumnB::StaticStruct()})));
						});
#if WITH_EDITOR
						It("Deferred: should add data and zero-initialized columns while removing another", [this]()
						{
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);

							FTestColumnInt TestData;
							TestData.TestInt = 88;
							FColumnCreationInfo Info;
							Info.ColumnType = FTestColumnInt::StaticStruct();
							Info.ColumnData = &TestData;
							Info.MoveConstructor = [](const UScriptStruct&, void* Destination, void* Source)
							{
								new(Destination) FTestColumnInt(MoveTemp(*static_cast<FTestColumnInt*>(Source)));
							};
							Info.CopyConstructor = [](const UScriptStruct&, void* Destination, void* Source)
							{
								new(Destination) FTestColumnInt(*static_cast<const FTestColumnInt*>(Source));
							};
							TArray<const UScriptStruct*> ZeroInitToAdd = {FTestTagColumnC::StaticStruct()};
							TArray<const UScriptStruct*> ColumnsToRemove = {FTestColumnB::StaticStruct()};
							TedsInterface->AddRemoveColumns(Reserved,
								TArrayView<FColumnCreationInfo>(&Info, 1), ZeroInitToAdd, ColumnsToRemove);

							TedsInterface->AddRow(Reserved, TestTableHandleA);

							TestTrue(TEXT("FTestColumnB should be present after materialization but before tick"),
								TedsInterface->HasColumns<FTestColumnB>(Reserved));

							FTickableEditorObject::TickObjects(-1.f);

							const FTestColumnInt* IntColumn = TedsInterface->GetColumn<FTestColumnInt>(Reserved);
							if (TestNotNull(TEXT("FTestColumnInt should be present after tick"), IntColumn))
							{
								TestEqual(TEXT("FTestColumnInt should have the initialized value after tick"), IntColumn->TestInt, 88);
							}
							TestTrue(TEXT("Zero-initialized FTestTagColumnC should be present after tick"),
								TedsInterface->HasColumns<FTestTagColumnC>(Reserved));
							TestFalse(TEXT("FTestColumnB should have been removed after tick"),
								TedsInterface->HasColumns<FTestColumnB>(Reserved));
						});

						It("Active: should set the column when adding to multiple rows", [this]()
						{
							RowHandle Row2 = TedsInterface->AddRow(TestTableHandleA);
							CreatedRows.Add(Row2);

							TArray<RowHandle> Rows = {CreatedRows[0], Row2};
							TedsInterface->ChangeColumns(FRowHandleArrayView(Rows, FRowHandleArrayView::EFlags::None))
								.AddData(FTestColumnInt{ .TestInt = 77 })
								.Commit();

							for (RowHandle Row : Rows)
							{
								const FTestColumnInt* ColumnData = TedsInterface->GetColumn<FTestColumnInt>(Row);
								if (TestNotNull(TEXT("FTestColumnInt should be present on all rows"), ColumnData))
								{
									TestEqual(TEXT("FTestColumnInt should have the initialized value on all rows"), ColumnData->TestInt, 77);
								}
							}
						});

						It("Deferred: should set the column when adding to multiple reserved rows", [this]()
						{
							TArray<RowHandle> ReservedRows;
							TedsInterface->BatchReserveRows(2, [&ReservedRows](RowHandle Row)
							{
								ReservedRows.Add(Row);
							});
							CreatedRows.Append(ReservedRows);

							TedsInterface->ChangeColumns(FRowHandleArrayView(ReservedRows, FRowHandleArrayView::EFlags::None))
								.AddData(FTestColumnInt{ .TestInt = 77 })
								.Commit();

							for (RowHandle Reserved : ReservedRows)
							{
								TedsInterface->AddRow(Reserved, TestTableHandleA);
							}

							FTickableEditorObject::TickObjects(-1.f);

							for (RowHandle Reserved : ReservedRows)
							{
								const FTestColumnInt* ColumnData = TedsInterface->GetColumn<FTestColumnInt>(Reserved);
								if (TestNotNull(TEXT("FTestColumnInt should be present on all rows after tick"), ColumnData))
								{
									TestEqual(TEXT("FTestColumnInt should have the initialized value on all rows"), ColumnData->TestInt, 77);
								}
							}
						});
#endif // WITH_EDITOR

						It("Active: should set the string column when adding to multiple rows", [this]()
						{
							CreatedRows.Add(TedsInterface->AddRow(TestTableHandleA));

							TedsInterface->ChangeColumns(FRowHandleArrayView(CreatedRows, FRowHandleArrayView::EFlags::None))
								.AddData(FTestColumnString{ .TestString = TEXT("hello") })
								.Commit();

							for (RowHandle Row : CreatedRows)
							{
								const FTestColumnString* ColumnData = TedsInterface->GetColumn<FTestColumnString>(Row);
								if (TestNotNull(TEXT("FTestColumnString should be present on all rows"), ColumnData))
								{
									TestEqual(TEXT("FTestColumnString should have the initialized value on all rows"),
										ColumnData->TestString, FString(TEXT("hello")));
								}
							}
						});

						It("Active: multi-row add skips a non-fragment entry without shifting the remaining columns", [this]()
						{
							CreatedRows.Add(TedsInterface->AddRow(TestTableHandleA));

							FTestColumnString Value{ .TestString = TEXT("hello") };
							// A tag ahead of the data column: the tag has no fragment memory, so it is skipped while
							// initializing. The data column must still be paired with its own source for rows two onward.
							FColumnCreationInfo DataColumns[] =
							{
								FColumnCreationInfo
								{
									.ColumnType = FTestTagColumnC::StaticStruct()
								},
								FColumnCreationInfo
								{
									.ColumnType = FTestColumnString::StaticStruct(),
									.ColumnData = &Value,
									.CopyConstructor = [](const UScriptStruct&, void* Destination, void* Source)
									{
										new(Destination) FTestColumnString(*static_cast<const FTestColumnString*>(Source));
									}
								}
							};

							TedsInterface->AddColumns(
								FRowHandleArrayView(CreatedRows, FRowHandleArrayView::EFlags::None), MakeArrayView(DataColumns));

							for (RowHandle Row : CreatedRows)
							{
								TestTrue(TEXT("The tag entry should still be added to every row"),
									TedsInterface->HasColumns<FTestTagColumnC>(Row));
								const FTestColumnString* ColumnData = TedsInterface->GetColumn<FTestColumnString>(Row);
								if (TestNotNull(TEXT("The data column should be present on every row"), ColumnData))
								{
									TestEqual(TEXT("The data column should carry its own value, not another column's"),
										ColumnData->TestString, FString(TEXT("hello")));
								}
							}
						});
#if WITH_EDITOR
						It("Deferred: should set the string column when adding to multiple reserved rows", [this]()
						{
							TArray<RowHandle> ReservedRows;
							TedsInterface->BatchReserveRows(2, [&ReservedRows](RowHandle Row)
							{
								ReservedRows.Add(Row);
							});
							CreatedRows.Append(ReservedRows);

							TedsInterface->ChangeColumns(FRowHandleArrayView(ReservedRows, FRowHandleArrayView::EFlags::None))
								.AddData(FTestColumnString{ .TestString = TEXT("hello") })
								.Commit();

							for (RowHandle Reserved : ReservedRows)
							{
								TedsInterface->AddRow(Reserved, TestTableHandleA);
							}

							FTickableEditorObject::TickObjects(-1.f);

							for (RowHandle Reserved : ReservedRows)
							{
								const FTestColumnString* ColumnData = TedsInterface->GetColumn<FTestColumnString>(Reserved);
								if (TestNotNull(TEXT("FTestColumnString should be present on all rows after tick"), ColumnData))
								{
									TestEqual(TEXT("FTestColumnString should have the initialized value on all rows"),
										ColumnData->TestString, FString(TEXT("hello")));
								}
							}
						});

						// A batch spanning active and reserved rows hands the same column data to two consumers,
						// the immediate path and the deferred command, so neither may take ownership of it.
						It("Mixed batch: should set the string column on both the active and the reserved row", [this]()
						{
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);

							TArray<RowHandle> MixedRows = {CreatedRows[0], Reserved};
							TedsInterface->ChangeColumns(FRowHandleArrayView(MixedRows, FRowHandleArrayView::EFlags::None))
								.AddData(FTestColumnString{ .TestString = TEXT("hello") })
								.Commit();

							const FTestColumnString* ActiveColumn = TedsInterface->GetColumn<FTestColumnString>(CreatedRows[0]);
							if (TestNotNull(TEXT("Mixed batch: active row should have the string column"), ActiveColumn))
							{
								TestEqual(TEXT("Mixed batch: active row should have the initialized value"),
									ActiveColumn->TestString, FString(TEXT("hello")));
							}

							TedsInterface->AddRow(Reserved, TestTableHandleA);
							FTickableEditorObject::TickObjects(-1.f);

							const FTestColumnString* ReservedColumn = TedsInterface->GetColumn<FTestColumnString>(Reserved);
							if (TestNotNull(TEXT("Mixed batch: reserved row should have the string column after tick"), ReservedColumn))
							{
								TestEqual(TEXT("Mixed batch: reserved row should not read data moved out from under it"),
									ReservedColumn->TestString, FString(TEXT("hello")));
							}
						});

						It("Mixed batch: should apply zero-initialized columns to the reserved row alongside data", [this]()
						{
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);

							TArray<RowHandle> MixedRows = {CreatedRows[0], Reserved};
							TedsInterface->ChangeColumns(FRowHandleArrayView(MixedRows, FRowHandleArrayView::EFlags::None))
								.AddData(FTestColumnInt{ .TestInt = 77 })
								.AddZeroed<FTestTagColumnC>()
								.Commit();

							TestTrue(TEXT("Mixed batch: active row should have the zero-initialized tag"),
								TedsInterface->HasColumns<FTestTagColumnC>(CreatedRows[0]));

							TedsInterface->AddRow(Reserved, TestTableHandleA);
							FTickableEditorObject::TickObjects(-1.f);

							TestTrue(TEXT("Mixed batch: reserved row should have the zero-initialized tag after tick"),
								TedsInterface->HasColumns<FTestTagColumnC>(Reserved));
							const FTestColumnInt* ReservedColumn = TedsInterface->GetColumn<FTestColumnInt>(Reserved);
							if (TestNotNull(TEXT("Mixed batch: reserved row should have the data column after tick"), ReservedColumn))
							{
								TestEqual(TEXT("Mixed batch: reserved row should have the initialized value"), ReservedColumn->TestInt, 77);
							}
						});

						It("Mixed batch: should apply removals to the reserved row alongside data", [this]()
						{
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);

							TArray<RowHandle> MixedRows = {CreatedRows[0], Reserved};
							TedsInterface->ChangeColumns(FRowHandleArrayView(MixedRows, FRowHandleArrayView::EFlags::None))
								.AddData(FTestColumnInt{ .TestInt = 77 })
								.Remove<FTestColumnB>()
								.Commit();

							TestFalse(TEXT("Mixed batch: active row should have the column removed"),
								TedsInterface->HasColumns<FTestColumnB>(CreatedRows[0]));

							TedsInterface->AddRow(Reserved, TestTableHandleA);
							FTickableEditorObject::TickObjects(-1.f);

							TestFalse(TEXT("Mixed batch: reserved row should have the column removed after tick"),
								TedsInterface->HasColumns<FTestColumnB>(Reserved));
						});

						It("Mixed batch: should apply data, zero-initialized columns and removals to the reserved row", [this]()
						{
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);

							TArray<RowHandle> MixedRows = {CreatedRows[0], Reserved};
							TedsInterface->ChangeColumns(FRowHandleArrayView(MixedRows, FRowHandleArrayView::EFlags::None))
								.AddData(FTestColumnString{ .TestString = TEXT("hello") })
								.AddZeroed<FTestTagColumnC>()
								.Remove<FTestColumnB>()
								.Commit();

							TestTrue(TEXT("Mixed batch: active row should have the zero-initialized tag"),
								TedsInterface->HasColumns<FTestTagColumnC>(CreatedRows[0]));
							TestFalse(TEXT("Mixed batch: active row should have the column removed"),
								TedsInterface->HasColumns<FTestColumnB>(CreatedRows[0]));

							TedsInterface->AddRow(Reserved, TestTableHandleA);
							FTickableEditorObject::TickObjects(-1.f);

							TestTrue(TEXT("Mixed batch: reserved row should have the zero-initialized tag after tick"),
								TedsInterface->HasColumns<FTestTagColumnC>(Reserved));
							TestFalse(TEXT("Mixed batch: reserved row should have the column removed after tick"),
								TedsInterface->HasColumns<FTestColumnB>(Reserved));
							const FTestColumnString* ReservedColumn = TedsInterface->GetColumn<FTestColumnString>(Reserved);
							if (TestNotNull(TEXT("Mixed batch: reserved row should have the string column after tick"), ReservedColumn))
							{
								TestEqual(TEXT("Mixed batch: reserved row should have the initialized value"),
									ReservedColumn->TestString, FString(TEXT("hello")));
							}
						});

						It("Mixed batch: should apply zero-initialized columns to the reserved row without any data column", [this]()
						{
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);

							TArray<RowHandle> MixedRows = {CreatedRows[0], Reserved};
							TArray<const UScriptStruct*> ZeroInitToAdd = {FTestTagColumnC::StaticStruct()};
							TedsInterface->AddColumns(FRowHandleArrayView(MixedRows, FRowHandleArrayView::EFlags::None),
								TArrayView<FColumnCreationInfo>(), ZeroInitToAdd);

							TestTrue(TEXT("Mixed batch: active row should have the zero-initialized tag"),
								TedsInterface->HasColumns<FTestTagColumnC>(CreatedRows[0]));

							TedsInterface->AddRow(Reserved, TestTableHandleA);
							FTickableEditorObject::TickObjects(-1.f);

							TestTrue(TEXT("Mixed batch: reserved row should have the zero-initialized tag after tick"),
								TedsInterface->HasColumns<FTestTagColumnC>(Reserved));
						});

						// The scope secures its data into the scratch buffer before dispatch, so both consumers
						// share one allocation rather than reading the caller's temporary.
						It("Mixed batch: scope should set the string column on both the active and the reserved row", [this]()
						{
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);

							TArray<RowHandle> MixedRows = {CreatedRows[0], Reserved};
							{
								FRowHandleArrayView BatchView(MixedRows, FRowHandleArrayView::EFlags::None);
								Queries::FBatchBuilderScope BatchScope = TedsInterface->CreateBuilderScope(BatchView);
								TedsInterface->ChangeColumns(BatchScope)
									.AddData(FTestColumnString{ .TestString = TEXT("hello") })
									.Commit();
							}

							const FTestColumnString* ActiveColumn = TedsInterface->GetColumn<FTestColumnString>(CreatedRows[0]);
							if (TestNotNull(TEXT("Mixed batch scope: active row should have the string column"), ActiveColumn))
							{
								TestEqual(TEXT("Mixed batch scope: active row should have the initialized value"),
									ActiveColumn->TestString, FString(TEXT("hello")));
							}

							TedsInterface->AddRow(Reserved, TestTableHandleA);
							FTickableEditorObject::TickObjects(-1.f);

							const FTestColumnString* ReservedColumn = TedsInterface->GetColumn<FTestColumnString>(Reserved);
							if (TestNotNull(TEXT("Mixed batch scope: reserved row should have the string column after tick"), ReservedColumn))
							{
								TestEqual(TEXT("Mixed batch scope: reserved row should read intact shared scratch data"),
									ReservedColumn->TestString, FString(TEXT("hello")));
							}
						});
#endif // WITH_EDITOR

						It("Add over an existing column destroys the value it replaces", [this]()
						{
							RowHandle Row = CreatedRows[0];
							TedsInterface->ChangeColumns(Row).AddData(FTestColumnDestructionCounter{}).Commit();

							TSharedRef<int32> DestructionCount = MakeShared<int32>(0);
							FTestColumnDestructionCounter* Resident = TedsInterface->GetColumn<FTestColumnDestructionCounter>(Row);
							if (TestNotNull(TEXT("Counter column should be present after the first add"), Resident))
							{
								Resident->DestructionCount = DestructionCount;

								TedsInterface->ChangeColumns(Row).AddData(FTestColumnDestructionCounter{}).Commit();

								TestEqual(TEXT("A replaced resident value should be destroyed exactly once"), *DestructionCount, 1);
							}
						});

						It("Add over an existing column destroys the value it replaces alongside a removal", [this]()
						{
							RowHandle Row = CreatedRows[0];
							TedsInterface->ChangeColumns(Row).AddData(FTestColumnDestructionCounter{}).Commit();

							TSharedRef<int32> DestructionCount = MakeShared<int32>(0);
							FTestColumnDestructionCounter* Resident = TedsInterface->GetColumn<FTestColumnDestructionCounter>(Row);
							if (TestNotNull(TEXT("Counter column should be present after the first add"), Resident))
							{
								// The removal migrates the row, which carries the counter pointer across with the value.
								Resident->DestructionCount = DestructionCount;

								TedsInterface->ChangeColumns(Row)
									.AddData(FTestColumnDestructionCounter{})
									.Remove<FTestColumnB>()
									.Commit();

								TestEqual(TEXT("The add-remove path should destroy a replaced resident value once"), *DestructionCount, 1);
							}
						});

						It("Add over existing columns destroys the replaced value on every row of a batch", [this]()
						{
							RowHandle SecondRow = TedsInterface->AddRow(TestTableHandleA);
							CreatedRows.Add(SecondRow);
							TArray<RowHandle> Rows = {CreatedRows[0], SecondRow};

							TedsInterface->ChangeColumns(FRowHandleArrayView(Rows, FRowHandleArrayView::EFlags::None))
								.AddData(FTestColumnDestructionCounter{})
								.Commit();

							TSharedRef<int32> FirstDestructionCount = MakeShared<int32>(0);
							TSharedRef<int32> SecondDestructionCount = MakeShared<int32>(0);
							FTestColumnDestructionCounter* FirstResident = TedsInterface->GetColumn<FTestColumnDestructionCounter>(Rows[0]);
							FTestColumnDestructionCounter* SecondResident = TedsInterface->GetColumn<FTestColumnDestructionCounter>(Rows[1]);
							if (TestNotNull(TEXT("Counter column should be present on the first row"), FirstResident) &&
								TestNotNull(TEXT("Counter column should be present on the second row"), SecondResident))
							{
								FirstResident->DestructionCount = FirstDestructionCount;
								SecondResident->DestructionCount = SecondDestructionCount;

								TedsInterface->ChangeColumns(FRowHandleArrayView(Rows, FRowHandleArrayView::EFlags::None))
									.AddData(FTestColumnDestructionCounter{})
									.Commit();

								TestEqual(TEXT("The batch's first row should destroy its resident value once"), *FirstDestructionCount, 1);
								TestEqual(TEXT("A copy-range row should destroy its resident value once"), *SecondDestructionCount, 1);
							}
						});

						It("Scope add over an existing column destroys the value it replaces", [this]()
						{
							RowHandle Row = CreatedRows[0];
							TedsInterface->ChangeColumns(Row).AddData(FTestColumnDestructionCounter{}).Commit();

							TSharedRef<int32> DestructionCount = MakeShared<int32>(0);
							FTestColumnDestructionCounter* Resident = TedsInterface->GetColumn<FTestColumnDestructionCounter>(Row);
							if (TestNotNull(TEXT("Counter column should be present after the first add"), Resident))
							{
								Resident->DestructionCount = DestructionCount;

								TArray<RowHandle> Rows = {Row};
								{
									FRowHandleArrayView BatchView(Rows, FRowHandleArrayView::EFlags::None);
									Queries::FBatchBuilderScope BatchScope = TedsInterface->CreateBuilderScope(BatchView);
									TedsInterface->ChangeColumns(BatchScope).AddData(FTestColumnDestructionCounter{}).Commit();
								}

								TestEqual(TEXT("The scope dispatch should destroy a replaced resident value once"), *DestructionCount, 1);
							}
						});
#if WITH_EDITOR
						It("Staged scope add over an existing column destroys the value it replaces, per-row flush", [this]()
						{
							RowHandle Row = CreatedRows[0];
							TedsInterface->ChangeColumns(Row).AddData(FTestColumnDestructionCounter{}).Commit();

							TSharedRef<int32> DestructionCount = MakeShared<int32>(0);
							FTestColumnDestructionCounter* Resident = TedsInterface->GetColumn<FTestColumnDestructionCounter>(Row);
							if (TestNotNull(TEXT("Counter column should be present after the first add"), Resident))
							{
								Resident->DestructionCount = DestructionCount;

								TArray<RowHandle> Rows = {Row};
								{
									FRowHandleArrayView BatchView(Rows, FRowHandleArrayView::EFlags::None);
									Queries::FBatchBuilderScope BatchScope = TedsInterface->CreateStagedBuilderScope(BatchView);
									TedsInterface->ChangeColumns(BatchScope).AddData(FTestColumnDestructionCounter{}).Commit();
								}
								FTickableEditorObject::TickObjects(-1.f);

								TestEqual(TEXT("The per-row staged flush should destroy a replaced resident value once"),
									*DestructionCount, 1);
							}
						});

						It("Staged scope add over an existing column destroys the value it replaces, batch flush", [this]()
						{
							FScopedBatchThreshold Threshold(1);
							RowHandle Row = CreatedRows[0];
							TedsInterface->ChangeColumns(Row).AddData(FTestColumnDestructionCounter{}).Commit();

							TSharedRef<int32> DestructionCount = MakeShared<int32>(0);
							FTestColumnDestructionCounter* Resident = TedsInterface->GetColumn<FTestColumnDestructionCounter>(Row);
							if (TestNotNull(TEXT("Counter column should be present after the first add"), Resident))
							{
								Resident->DestructionCount = DestructionCount;

								TArray<RowHandle> Rows = {Row};
								{
									FRowHandleArrayView BatchView(Rows, FRowHandleArrayView::EFlags::None);
									Queries::FBatchBuilderScope BatchScope = TedsInterface->CreateStagedBuilderScope(BatchView);
									TedsInterface->ChangeColumns(BatchScope).AddData(FTestColumnDestructionCounter{}).Commit();
								}
								FTickableEditorObject::TickObjects(-1.f);

								TestEqual(TEXT("The batch staged flush should destroy a replaced resident value once"),
									*DestructionCount, 1);
							}
						});
#endif // WITH_EDITOR

						It("Add over an existing column leaves the replacing value in place", [this]()
						{
							RowHandle Row = CreatedRows[0];
							TedsInterface->ChangeColumns(Row).AddData(FTestColumnString{ .TestString = TEXT("first") }).Commit();
							TedsInterface->ChangeColumns(Row).AddData(FTestColumnString{ .TestString = TEXT("second") }).Commit();

							const FTestColumnString* ColumnData = TedsInterface->GetColumn<FTestColumnString>(Row);
							if (TestNotNull(TEXT("String column should still be present after being replaced"), ColumnData))
							{
								TestEqual(TEXT("The replacing value should win"), ColumnData->TestString, FString(TEXT("second")));
							}
						});

						It("AddColumnData over an existing column leaves the replacing value in place", [this]()
						{
							RowHandle Row = CreatedRows[0];
							for (const TCHAR* Value : { TEXT("first"), TEXT("second") })
							{
								TedsInterface->AddColumnData(Row, FTestColumnString::StaticStruct(),
									[Value](void* Column, const UScriptStruct&)
									{
										new(Column) FTestColumnString{ .TestString = Value };
									},
									[](const UScriptStruct&, void* Destination, void* Source)
									{
										new(Destination) FTestColumnString(MoveTemp(*static_cast<FTestColumnString*>(Source)));
									});
							}

							const FTestColumnString* ColumnData = TedsInterface->GetColumn<FTestColumnString>(Row);
							if (TestNotNull(TEXT("String column should still be present after being replaced"), ColumnData))
							{
								TestEqual(TEXT("The replacing value should win"), ColumnData->TestString, FString(TEXT("second")));
							}
						});

						It("Active: observer should see initialized value for all rows in multi-row AddColumns", [this]()
						{
							using namespace Queries;
							CreatedRows.Add(TedsInterface->AddRow(TestTableHandleA));

							TArray<int32> ObservedValues;
							QueryHandle ObserverHandle = TedsInterface->RegisterQuery(
								Select(
									TEXT("Verify FTestColumnInt is initialized when observer fires on multi-row add"),
									FObserver::OnAdd<FTestColumnInt>(),
									[&ObservedValues](IQueryContext&, const FTestColumnInt& TestColumn)
									{
										ObservedValues.Add(TestColumn.TestInt);
									})
								.Compile());

							TedsInterface->ChangeColumns(FRowHandleArrayView(CreatedRows, FRowHandleArrayView::EFlags::None))
								.AddData(FTestColumnInt{ .TestInt = 77 })
								.Commit();

							TedsInterface->UnregisterQuery(ObserverHandle);

							TestEqual(TEXT("Observer should fire once per row"), ObservedValues.Num(), CreatedRows.Num());
							for (int32 ObservedValue : ObservedValues)
							{
								TestEqual(TEXT("Observer should see the initialized value, not zero"), ObservedValue, 77);
							}
						});
#if WITH_EDITOR
						It("Deferred: observer should see initialized value for all rows in multi-row AddColumns", [this]()
						{
							using namespace Queries;
							TArray<RowHandle> ReservedRows;
							TedsInterface->BatchReserveRows(2, [&ReservedRows](RowHandle Row)
							{
								ReservedRows.Add(Row);
							});
							CreatedRows.Append(ReservedRows);

							TArray<int32> ObservedValues;
							QueryHandle ObserverHandle = TedsInterface->RegisterQuery(
								Select(
									TEXT("Verify FTestColumnInt is initialized when deferred observer fires on multi-row add"),
									FObserver::OnAdd<FTestColumnInt>(),
									[&ObservedValues](IQueryContext&, const FTestColumnInt& TestColumn)
									{
										ObservedValues.Add(TestColumn.TestInt);
									})
								.Compile());

							TedsInterface->ChangeColumns(FRowHandleArrayView(ReservedRows, FRowHandleArrayView::EFlags::None))
								.AddData(FTestColumnInt{ .TestInt = 77 })
								.Commit();

							for (RowHandle Reserved : ReservedRows)
							{
								TedsInterface->AddRow(Reserved, TestTableHandleA);
							}

							FTickableEditorObject::TickObjects(-1.f);

							TedsInterface->UnregisterQuery(ObserverHandle);

							TestEqual(TEXT("Observer should fire once per row after tick"), ObservedValues.Num(), ReservedRows.Num());
							for (int32 ObservedValue : ObservedValues)
							{
								TestEqual(TEXT("Deferred observer should see the initialized value, not zero"), ObservedValue, 77);
							}
						});
#endif // WITH_EDITOR

						It("Active: observer should see initialized value when using AddRemoveColumns with data", [this]()
						{
							using namespace Queries;
							RowHandle Row = CreatedRows[0];
							int32 ObservedValue = -1;

							QueryHandle ObserverHandle = TedsInterface->RegisterQuery(
								Select(
									TEXT("Verify FTestColumnInt is initialized when observer fires on AddRemoveColumns"),
									FObserver::OnAdd<FTestColumnInt>(),
									[&ObservedValue](IQueryContext&, const FTestColumnInt& TestColumn)
									{
										ObservedValue = TestColumn.TestInt;
									})
								.Compile());

							FTestColumnInt TestData{ .TestInt = 55 };
							FColumnCreationInfo Info;
							Info.ColumnType = FTestColumnInt::StaticStruct();
							Info.ColumnData = &TestData;
							Info.MoveConstructor = [](const UScriptStruct&, void* Destination, void* Source)
							{
								new(Destination) FTestColumnInt(MoveTemp(*static_cast<FTestColumnInt*>(Source)));
							};
							TArray<const UScriptStruct*> ColumnsToRemove = { FTestColumnB::StaticStruct() };
							TedsInterface->AddRemoveColumns(Row, TArrayView<FColumnCreationInfo>(&Info, 1), ColumnsToRemove);

							TedsInterface->UnregisterQuery(ObserverHandle);

							TestEqual(TEXT("Observer should see the initialized value, not zero"), ObservedValue, 55);
						});
#if WITH_EDITOR
						It("Deferred: observer should see initialized value when using AddRemoveColumns with data", [this]()
						{
							using namespace Queries;
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);
							int32 ObservedValue = -1;

							QueryHandle ObserverHandle = TedsInterface->RegisterQuery(
								Select(
									TEXT("Verify FTestColumnInt is initialized when deferred observer fires on AddRemoveColumns"),
									FObserver::OnAdd<FTestColumnInt>(),
									[&ObservedValue](IQueryContext&, const FTestColumnInt& TestColumn)
									{
										ObservedValue = TestColumn.TestInt;
									})
								.Compile());

							FTestColumnInt TestData{ .TestInt = 55 };
							FColumnCreationInfo Info;
							Info.ColumnType = FTestColumnInt::StaticStruct();
							Info.ColumnData = &TestData;
							Info.MoveConstructor = [](const UScriptStruct&, void* Destination, void* Source)
							{
								new(Destination) FTestColumnInt(MoveTemp(*static_cast<FTestColumnInt*>(Source)));
							};
							Info.CopyConstructor = [](const UScriptStruct&, void* Destination, void* Source)
							{
								new(Destination) FTestColumnInt(*static_cast<const FTestColumnInt*>(Source));
							};
							TArray<const UScriptStruct*> ColumnsToRemove = { FTestColumnB::StaticStruct() };
							TedsInterface->AddRemoveColumns(Reserved, TArrayView<FColumnCreationInfo>(&Info, 1), ColumnsToRemove);

							TedsInterface->AddRow(Reserved, TestTableHandleA);

							FTickableEditorObject::TickObjects(-1.f);

							TedsInterface->UnregisterQuery(ObserverHandle);

							TestEqual(TEXT("Deferred observer should see the initialized value, not zero"), ObservedValue, 55);
						});
#endif // WITH_EDITOR
					});

					Describe("ChangeColumns fluent builder", [this]()
					{
						BeforeEach([this]()
						{
							CreateTestRows(1);
						});

						It("AddZeroed with a tag column adds the column", [this]()
						{
							RowHandle Row = CreatedRows[0];
							TestFalse(TEXT("Tag should be absent before ChangeColumns"), TedsInterface->HasColumns<FTestTagColumnC>(Row));

							TedsInterface->ChangeColumns(Row).AddZeroed<FTestTagColumnC>().Commit();

							TestTrue(TEXT("Tag should be present after AddZeroed"),
								TedsInterface->HasColumns<FTestTagColumnC>(Row));
						});

						It("AddZeroed with a data column zero-initializes it", [this]()
						{
							RowHandle Row = CreatedRows[0];

							TedsInterface->ChangeColumns(Row).AddZeroed<FTestColumnInt>().Commit();

							const FTestColumnInt* ColumnData = TedsInterface->GetColumn<FTestColumnInt>(Row);
							if (TestNotNull(TEXT("Column should be present after AddZeroed"), ColumnData))
							{
								TestEqual(TEXT("Column should be zero-initialized"), ColumnData->TestInt, 0);
							}
						});

						It("AddData initializes the column from the provided value", [this]()
						{
							RowHandle Row = CreatedRows[0];

							TedsInterface->ChangeColumns(Row).AddData(FTestColumnInt{.TestInt = 42}).Commit();

							const FTestColumnInt* ColumnData = TedsInterface->GetColumn<FTestColumnInt>(Row);
							if (TestNotNull(TEXT("Column should be present after AddData"), ColumnData))
							{
								TestEqual(TEXT("Column should have the provided value"), ColumnData->TestInt, 42);
							}
						});

						It("Remove removes an existing column", [this]()
						{
							RowHandle Row = CreatedRows[0];
							TestTrue(TEXT("FTestColumnA should be present before Remove"), TedsInterface->HasColumns<FTestColumnA>(Row));

							TedsInterface->ChangeColumns(Row).Remove<FTestColumnA>().Commit();

							TestFalse(TEXT("FTestColumnA should be absent after Remove"), TedsInterface->HasColumns<FTestColumnA>(Row));
						});

						It("Mixed AddZeroed and Remove in one chain applies both operations", [this]()
						{
							RowHandle Row = CreatedRows[0];
							TestTrue(TEXT("FTestTagColumnA should be present before operation"),
								TedsInterface->HasColumns<FTestTagColumnA>(Row));
							TestFalse(TEXT("FTestTagColumnC should be absent before operation"),
								TedsInterface->HasColumns<FTestTagColumnC>(Row));

							TedsInterface->ChangeColumns(Row)
								.AddZeroed<FTestTagColumnC>()
								.Remove<FTestTagColumnA>()
								.Commit();

							TestFalse(TEXT("FTestTagColumnA should be absent after Remove"),
								TedsInterface->HasColumns<FTestTagColumnA>(Row));
							TestTrue(TEXT("FTestTagColumnC should be present after AddZeroed"),
								TedsInterface->HasColumns<FTestTagColumnC>(Row));
						});

						It("Multiple Add calls in one chain are all applied", [this]()
						{
							RowHandle Row = CreatedRows[0];

							TedsInterface->ChangeColumns(Row)
								.AddZeroed<FTestTagColumnC>()
								.AddData(FTestColumnInt{.TestInt = 99})
								.Commit();

							TestTrue(TEXT("FTestTagColumnC should be present"),
								TedsInterface->HasColumns<FTestTagColumnC>(Row));
							const FTestColumnInt* ColumnData = TedsInterface->GetColumn<FTestColumnInt>(Row);
							if (TestNotNull(TEXT("FTestColumnInt should be present"), ColumnData))
							{
								TestEqual(TEXT("FTestColumnInt should have the provided value"), ColumnData->TestInt, 99);
							}
						});

						It("Batch ChangeColumns adds a column to all rows in the view", [this]()
						{
							RowHandle SecondRow = TedsInterface->AddRow(TestTableHandleA);
							CreatedRows.Add(SecondRow);

							FRowHandleArrayView BatchView(CreatedRows, FRowHandleArrayView::EFlags::None);

							TedsInterface->ChangeColumns(BatchView).AddZeroed<FTestTagColumnC>().Commit();

							for (RowHandle Row : CreatedRows)
							{
								TestTrue(TEXT("FTestTagColumnC should be present on every row in the batch"),
									TedsInterface->HasColumns<FTestTagColumnC>(Row));
							}
						});

						It("AddZeroed with a dynamic column and runtime identifier generates and adds the column", [this]()
						{
							RowHandle Row = CreatedRows[0];
							const FName Identifier("DynZero_Runtime");

							TedsInterface->ChangeColumns(Row).AddZeroed<FTestColumnDynamic>(Identifier).Commit();

							const UScriptStruct* GeneratedType = TedsInterface->FindDynamicColumnType(
								*FTestColumnDynamic::StaticStruct(), Identifier);
							if (TestNotNull(TEXT("Dynamic column type should have been generated"), GeneratedType))
							{
								TestTrue(TEXT("Dynamic column should be present on row"),
									TedsInterface->HasColumns(Row, TConstArrayView<const UScriptStruct*>({GeneratedType})));
							}
						});

						It("AddZeroed with a dynamic column and compile-time identifier generates and adds the column", [this]()
						{
							RowHandle Row = CreatedRows[0];
							static constexpr TVariantName Id{"DynZero_CompileTime"};

							TedsInterface->ChangeColumns(Row).AddZeroed<FTestColumnDynamic, Id>().Commit();

							const UScriptStruct* GeneratedType = TedsInterface->FindDynamicColumnType(
								*FTestColumnDynamic::StaticStruct(), FName(Id.GetName()));
							if (TestNotNull(TEXT("Dynamic column type should have been generated"), GeneratedType))
							{
								TestTrue(TEXT("Dynamic column should be present on row"),
									TedsInterface->HasColumns(Row, TConstArrayView<const UScriptStruct*>({GeneratedType})));
							}
						});

						It("AddData with a dynamic data column and runtime identifier initializes it from the provided value", [this]()
						{
							RowHandle Row = CreatedRows[0];
							const FName Identifier("DynData_Runtime");

							TedsInterface->ChangeColumns(Row)
								.AddData(Identifier, FTestColumnDynamicData{.TestInt = 55})
								.Commit();

							const UScriptStruct* GeneratedType = TedsInterface->FindDynamicColumnType(
								*FTestColumnDynamicData::StaticStruct(), Identifier);
							if (TestNotNull(TEXT("Dynamic data column type should have been generated"), GeneratedType))
							{
								TestTrue(TEXT("Dynamic data column should be present on row"),
									TedsInterface->HasColumns(Row, TConstArrayView<const UScriptStruct*>({GeneratedType})));
								const FTestColumnDynamicData* ColumnData = reinterpret_cast<const FTestColumnDynamicData*>(
									TedsInterface->GetColumnData(Row, GeneratedType));
								if (TestNotNull(TEXT("Column data should be accessible"), ColumnData))
								{
									TestEqual(TEXT("Column should have the provided value"), ColumnData->TestInt, 55);
								}
							}
						});

						It("AddData with a dynamic data column and compile-time identifier initializes it from the provided value", [this]()
						{
							RowHandle Row = CreatedRows[0];
							static constexpr TVariantName Id{"DynData_CompileTime"};

							TedsInterface->ChangeColumns(Row)
								.AddData<Id>(FTestColumnDynamicData{.TestInt = 99})
								.Commit();

							const UScriptStruct* GeneratedType = TedsInterface->FindDynamicColumnType(
								*FTestColumnDynamicData::StaticStruct(), FName(Id.GetName()));
							if (TestNotNull(TEXT("Dynamic data column type should have been generated"), GeneratedType))
							{
								TestTrue(TEXT("Dynamic data column should be present on row"),
									TedsInterface->HasColumns(Row, TConstArrayView<const UScriptStruct*>({GeneratedType})));
								const FTestColumnDynamicData* ColumnData = reinterpret_cast<const FTestColumnDynamicData*>(
									TedsInterface->GetColumnData(Row, GeneratedType));
								if (TestNotNull(TEXT("Column data should be accessible"), ColumnData))
								{
									TestEqual(TEXT("Column should have the provided value"), ColumnData->TestInt, 99);
								}
							}
						});

						It("AddData on a scope keeps a copy of a value past the end of the chain", [this]()
						{
							RowHandle Row = CreatedRows[0];
							FTestColumnString Value{ .TestString = TEXT("before") };
							{
								Queries::FBuilderScope Scope = TedsInterface->CreateBuilderScope(Row);
								TedsInterface->ChangeColumns(Scope).AddData(MoveTemp(Value)).Commit();
								// Value outlives the chain and changes before the scope dispatches, so a scope that held on to its
								// address rather than securing it would apply the changed value.
								Value.TestString = TEXT("after");
							}

							const FTestColumnString* ColumnData = TedsInterface->GetColumn<FTestColumnString>(Row);
							if (TestNotNull(TEXT("String column should be present"), ColumnData))
							{
								TestEqual(TEXT("The row should hold the value as it was when chained"),
									ColumnData->TestString, FString(TEXT("before")));
							}
						});

					});

					Describe("CreateBuilderScope", [this]()
					{
						BeforeEach([this]()
						{
							CreateTestRows(1);
						});

						It("AddZeroed dispatches to the row when the scope destructs", [this]()
						{
							RowHandle Row = CreatedRows[0];
							TestFalse(TEXT("Scope/AddZeroed: tag should be absent before scope"),
								TedsInterface->HasColumns<FTestTagColumnC>(Row));

							{
								Queries::FBuilderScope Scope = TedsInterface->CreateBuilderScope(Row);
								TedsInterface->ChangeColumns(Scope).AddZeroed<FTestTagColumnC>().Commit();
							}

							TestTrue(TEXT("Scope/AddZeroed: tag should be present after scope destructs"),
								TedsInterface->HasColumns<FTestTagColumnC>(Row));
						});

						It("multiple chains on the same scope dispatch as one operation when the scope destructs", [this]()
						{
							RowHandle Row = CreatedRows[0];

							{
								Queries::FBuilderScope Scope = TedsInterface->CreateBuilderScope(Row);
								TedsInterface->ChangeColumns(Scope).AddZeroed<FTestTagColumnC>().Commit();
								TedsInterface->ChangeColumns(Scope).AddData(FTestColumnInt{.TestInt = 77}).Commit();
							}

							TestTrue(TEXT("Scope/multi: tag should be present after scope destructs"),
								TedsInterface->HasColumns<FTestTagColumnC>(Row));
							const FTestColumnInt* ColumnData = TedsInterface->GetColumn<FTestColumnInt>(Row);
							if (TestNotNull(TEXT("Scope/multi: int column should be present"), ColumnData))
							{
								TestEqual(TEXT("Scope/multi: int column should have the provided value"),
									ColumnData->TestInt, 77);
							}
						});

						It("Remove and AddZeroed via scope dispatch together as one operation", [this]()
						{
							RowHandle Row = CreatedRows[0];
							TestTrue(TEXT("Scope/mixed: FTestTagColumnA should be present before scope"),
								TedsInterface->HasColumns<FTestTagColumnA>(Row));

							{
								Queries::FBuilderScope Scope = TedsInterface->CreateBuilderScope(Row);
								TedsInterface->ChangeColumns(Scope).Remove<FTestTagColumnA>().Commit();
								TedsInterface->ChangeColumns(Scope).AddZeroed<FTestTagColumnC>().Commit();
							}

							TestFalse(TEXT("Scope/mixed: FTestTagColumnA should be absent after scope destructs"),
								TedsInterface->HasColumns<FTestTagColumnA>(Row));
							TestTrue(TEXT("Scope/mixed: FTestTagColumnC should be present after scope destructs"),
								TedsInterface->HasColumns<FTestTagColumnC>(Row));
						});

						It("FBatchBuilderScope AddZeroed applies to all rows when the scope destructs", [this]()
						{
							RowHandle SecondRow = TedsInterface->AddRow(TestTableHandleA);
							CreatedRows.Add(SecondRow);
							FRowHandleArrayView BatchView(CreatedRows, FRowHandleArrayView::EFlags::None);

							{
								Queries::FBatchBuilderScope BatchScope = TedsInterface->CreateBuilderScope(BatchView);
								TedsInterface->ChangeColumns(BatchScope).AddZeroed<FTestTagColumnC>().Commit();
							}

							for (RowHandle Row : CreatedRows)
							{
								TestTrue(TEXT("Scope/batch: FTestTagColumnC should be present on every row in the batch"),
									TedsInterface->HasColumns<FTestTagColumnC>(Row));
							}
						});

						It("AddData alone initializes column from the provided value", [this]()
						{
							RowHandle Row = CreatedRows[0];

							{
								Queries::FBuilderScope Scope = TedsInterface->CreateBuilderScope(Row);
								TedsInterface->ChangeColumns(Scope).AddData(FTestColumnInt{.TestInt = 33}).Commit();
							}

							const FTestColumnInt* ColumnData = TedsInterface->GetColumn<FTestColumnInt>(Row);
							if (TestNotNull(TEXT("Scope/adddata: column should be present after scope destructs"), ColumnData))
							{
								TestEqual(TEXT("Scope/adddata: value should match"), ColumnData->TestInt, 33);
							}
						});

						It("rvalue temporary data is preserved when scope outlives the Commit statement", [this]()
						{
							// Verifies that SecureFn copies rvalue temporary data to stable storage before
							// the temporary is destroyed at the statement boundary, so the scope can
							// dispatch it correctly when it destructs later in the block.
							RowHandle Row = CreatedRows[0];

							{
								Queries::FBuilderScope Scope = TedsInterface->CreateBuilderScope(Row);
								// The FTestColumnString temporary is destroyed at the ; below, freeing its string buffer.
								TedsInterface->ChangeColumns(Scope).AddData(FTestColumnString{.TestString = TEXT("scope rvalue")}).Commit();
								// Scope destructs here, so dispatch must read from secured scratch rather than the dead temporary.
							}

							const FTestColumnString* ColumnData = TedsInterface->GetColumn<FTestColumnString>(Row);
							if (TestNotNull(TEXT("Scope/rvalue: column should be present after scope destructs"), ColumnData))
							{
								TestEqual(TEXT("Scope/rvalue: value should survive the temporary's destruction"),
									ColumnData->TestString, FString(TEXT("scope rvalue")));
							}
						});

						It("duplicate AddData in a single chain uses the last value", [this]()
						{
							RowHandle Row = CreatedRows[0];

							TedsInterface->ChangeColumns(Row)
								.AddData(FTestColumnInt{.TestInt = 1})
								.AddData(FTestColumnInt{.TestInt = 99})
								.Commit();

							const FTestColumnInt* ColumnData = TedsInterface->GetColumn<FTestColumnInt>(Row);
							if (TestNotNull(TEXT("Column should be present after duplicate AddData"), ColumnData))
							{
								TestEqual(TEXT("Last AddData value should win"), ColumnData->TestInt, 99);
							}
						});

						It("duplicate AddData across scope commits uses the last value", [this]()
						{
							RowHandle Row = CreatedRows[0];

							{
								Queries::FBuilderScope Scope = TedsInterface->CreateBuilderScope(Row);
								TedsInterface->ChangeColumns(Scope).AddData(FTestColumnInt{.TestInt = 1}).Commit();
								TedsInterface->ChangeColumns(Scope).AddData(FTestColumnInt{.TestInt = 99}).Commit();
							}

							const FTestColumnInt* ColumnData = TedsInterface->GetColumn<FTestColumnInt>(Row);
							if (TestNotNull(TEXT("Column should be present after scope/duplicate AddData"), ColumnData))
							{
								TestEqual(TEXT("Last scope commit value should win"), ColumnData->TestInt, 99);
							}
						});

#if WITH_EDITOR
						It("AddData on a reserved row is applied after materialization and tick", [this]()
						{
							// Exercises the CopyDataColumnsToScratch path with bDataSecured=true entries:
							// SecureFn secures the data at Commit time, then the deferred-row dispatch
							// passes already-secured FColumnCreationInfo to CopyDataColumnsToScratch.
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);

							{
								Queries::FBuilderScope Scope = TedsInterface->CreateBuilderScope(Reserved);
								TedsInterface->ChangeColumns(Scope)
									.AddData(FTestColumnString{.TestString = TEXT("scope deferred")})
									.Commit();
							}

							TedsInterface->AddRow(Reserved, TestTableHandleA);
							FTickableEditorObject::TickObjects(-1.f);

							const FTestColumnString* ColumnData = TedsInterface->GetColumn<FTestColumnString>(Reserved);
							if (TestNotNull(TEXT("Scope/deferred: column should be present after materialization"), ColumnData))
							{
								TestEqual(TEXT("Scope/deferred: value should survive the deferred path"),
									ColumnData->TestString, FString(TEXT("scope deferred")));
							}
						});
#endif // WITH_EDITOR
					});

					Describe("ChangeColumns runtime-typed overloads", [this]()
					{
						BeforeEach([this]()
						{
							CreateTestRows(1);
						});

						It("AddZeroed and Remove with a runtime tag type add and remove the tag", [this]()
						{
							RowHandle Row = CreatedRows[0];
							const UScriptStruct* TagType = FTestTagColumnC::StaticStruct();

							TedsInterface->ChangeColumns(Row).AddZeroed(TagType).Commit();
							TestTrue(TEXT("Runtime/tag: tag should be present after AddZeroed"),
								TedsInterface->HasColumns<FTestTagColumnC>(Row));

							TedsInterface->ChangeColumns(Row).Remove(TagType).Commit();
							TestFalse(TEXT("Runtime/tag: tag should be absent after Remove"),
								TedsInterface->HasColumns<FTestTagColumnC>(Row));
						});

						It("AddZeroed and Remove with a dynamic column type add and remove the generated column", [this]()
						{
							RowHandle Row = CreatedRows[0];
							const UScriptStruct* GeneratedType = TedsInterface->GenerateDynamicColumnType(
								*FTestColumnDynamic::StaticStruct(), FName("RuntimeTyped_Zeroed"));
							if (TestNotNull(TEXT("Runtime/dynamic: dynamic column type should have been generated"), GeneratedType))
							{
								TedsInterface->ChangeColumns(Row).AddZeroed(GeneratedType).Commit();
								TestTrue(TEXT("Runtime/dynamic: generated column should be present after AddZeroed"),
									TedsInterface->HasColumns(Row, TConstArrayView<const UScriptStruct*>({GeneratedType})));

								TedsInterface->ChangeColumns(Row).Remove(GeneratedType).Commit();
								TestFalse(TEXT("Runtime/dynamic: generated column should be absent after Remove"),
									TedsInterface->HasColumns(Row, TConstArrayView<const UScriptStruct*>({GeneratedType})));
							}
						});

						It("AddData with a dynamic column type records that type rather than the template", [this]()
						{
							RowHandle Row = CreatedRows[0];
							const UScriptStruct* GeneratedType = TedsInterface->GenerateDynamicColumnType(
								*FTestColumnDynamicData::StaticStruct(), FName("RuntimeTyped_Data"));
							if (TestNotNull(TEXT("Runtime/data: dynamic column type should have been generated"), GeneratedType))
							{
								TedsInterface->ChangeColumns(Row).AddData(GeneratedType, FTestColumnDynamicData{.TestInt = 31}).Commit();

								const FTestColumnDynamicData* ColumnData =
									static_cast<const FTestColumnDynamicData*>(TedsInterface->GetColumnData(Row, GeneratedType));
								if (TestNotNull(TEXT("Runtime/data: generated column should be present"), ColumnData))
								{
									TestEqual(TEXT("Runtime/data: generated column should hold the value"), ColumnData->TestInt, 31);
								}
								const UScriptStruct* TemplateType = FTestColumnDynamicData::StaticStruct();
								TestFalse(TEXT("Runtime/data: the template should not have been added"),
									TedsInterface->HasColumns(Row, TConstArrayView<const UScriptStruct*>({TemplateType})));
							}
						});

						It("AddStructData copies the value and leaves the source untouched", [this]()
						{
							RowHandle Row = CreatedRows[0];
							FTestColumnString Value{ .TestString = TEXT("untyped") };

							TedsInterface->ChangeColumns(Row).AddStructData(FTestColumnString::StaticStruct(), &Value).Commit();

							const FTestColumnString* ColumnData = TedsInterface->GetColumn<FTestColumnString>(Row);
							if (TestNotNull(TEXT("Runtime/struct: string column should be present"), ColumnData))
							{
								TestEqual(TEXT("Runtime/struct: the row should hold a copy of the value"),
									ColumnData->TestString, FString(TEXT("untyped")));
							}
							TestEqual(TEXT("Runtime/struct: the source should be unchanged"), Value.TestString, FString(TEXT("untyped")));
						});

						It("AddStructData over an existing column destroys the value it replaces", [this]()
						{
							RowHandle Row = CreatedRows[0];
							TedsInterface->ChangeColumns(Row).AddData(FTestColumnDestructionCounter{}).Commit();

							TSharedRef<int32> DestructionCount = MakeShared<int32>(0);
							FTestColumnDestructionCounter* Resident = TedsInterface->GetColumn<FTestColumnDestructionCounter>(Row);
							if (TestNotNull(TEXT("Runtime/struct: counter column should be present after the first add"), Resident))
							{
								Resident->DestructionCount = DestructionCount;

								const FTestColumnDestructionCounter Replacement;
								TedsInterface->ChangeColumns(Row)
									.AddStructData(FTestColumnDestructionCounter::StaticStruct(), &Replacement)
									.Commit();

								TestEqual(TEXT("Runtime/struct: a replaced resident value should be destroyed exactly once"),
									*DestructionCount, 1);
							}
						});

						It("Scope applies runtime-typed AddZeroed, AddData and Remove as one operation", [this]()
						{
							RowHandle Row = CreatedRows[0];
							const UScriptStruct* GeneratedType = TedsInterface->GenerateDynamicColumnType(
								*FTestColumnDynamicData::StaticStruct(), FName("RuntimeTyped_ScopeData"));
							if (TestNotNull(TEXT("Runtime/scope: dynamic column type should have been generated"), GeneratedType))
							{
								{
									Queries::FBuilderScope Scope = TedsInterface->CreateBuilderScope(Row);
									TedsInterface->ChangeColumns(Scope)
										.AddZeroed(FTestTagColumnC::StaticStruct())
										.Remove(FTestTagColumnA::StaticStruct())
										.Commit();
									TedsInterface->ChangeColumns(Scope).AddData(GeneratedType, FTestColumnDynamicData{.TestInt = 32}).Commit();
								}

								TestTrue(TEXT("Runtime/scope: added tag should be present"),
									TedsInterface->HasColumns<FTestTagColumnC>(Row));
								TestFalse(TEXT("Runtime/scope: removed tag should be absent"),
									TedsInterface->HasColumns<FTestTagColumnA>(Row));
								const FTestColumnDynamicData* ColumnData =
									static_cast<const FTestColumnDynamicData*>(TedsInterface->GetColumnData(Row, GeneratedType));
								if (TestNotNull(TEXT("Runtime/scope: generated column should be present"), ColumnData))
								{
									TestEqual(TEXT("Runtime/scope: generated column should hold the value"), ColumnData->TestInt, 32);
								}
							}
						});

						It("Scope copies the AddStructData source at the end of the chain", [this]()
						{
							RowHandle Row = CreatedRows[0];
							FTestColumnString Value{ .TestString = TEXT("before") };
							{
								Queries::FBuilderScope Scope = TedsInterface->CreateBuilderScope(Row);
								TedsInterface->ChangeColumns(Scope).AddStructData(FTestColumnString::StaticStruct(), &Value).Commit();
								// Changed after the chain but before the scope dispatches, so a scope holding on to the
								// caller's address rather than a copy would apply this value instead.
								Value.TestString = TEXT("after");
							}

							const FTestColumnString* ColumnData = TedsInterface->GetColumn<FTestColumnString>(Row);
							if (TestNotNull(TEXT("Runtime/scope-struct: string column should be present"), ColumnData))
							{
								TestEqual(TEXT("Runtime/scope-struct: the row should hold the value as it was when chained"),
									ColumnData->TestString, FString(TEXT("before")));
							}
						});

#if WITH_EDITOR
						It("Staged scope applies runtime-typed AddZeroed, AddData and AddStructData on flush", [this]()
						{
							RowHandle Row = CreatedRows[0];
							const UScriptStruct* ZeroedType = TedsInterface->GenerateDynamicColumnType(
								*FTestColumnDynamic::StaticStruct(), FName("RuntimeTyped_StagedZeroed"));
							const UScriptStruct* DataType = TedsInterface->GenerateDynamicColumnType(
								*FTestColumnDynamicData::StaticStruct(), FName("RuntimeTyped_StagedData"));
							if (TestNotNull(TEXT("Runtime/staged: zeroed column type should have been generated"), ZeroedType) &&
								TestNotNull(TEXT("Runtime/staged: data column type should have been generated"), DataType))
							{
								{
									// Destroyed before the flush, so the staged scope has to have taken a copy.
									FTestColumnString StringValue{ .TestString = TEXT("staged") };
									Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
									TedsInterface->ChangeColumns(Scope)
										.AddZeroed(ZeroedType)
										.AddData(DataType, FTestColumnDynamicData{.TestInt = 33})
										.AddStructData(FTestColumnString::StaticStruct(), &StringValue)
										.Commit();
								}

								FTickableEditorObject::TickObjects(-1.f);

								TestTrue(TEXT("Runtime/staged: zeroed generated column should be present"),
									TedsInterface->HasColumns(Row, TConstArrayView<const UScriptStruct*>({ZeroedType})));
								const FTestColumnDynamicData* DynamicData =
									static_cast<const FTestColumnDynamicData*>(TedsInterface->GetColumnData(Row, DataType));
								if (TestNotNull(TEXT("Runtime/staged: generated data column should be present"), DynamicData))
								{
									TestEqual(TEXT("Runtime/staged: generated data column should hold the value"),
										DynamicData->TestInt, 33);
								}
								const FTestColumnString* StringData = TedsInterface->GetColumn<FTestColumnString>(Row);
								if (TestNotNull(TEXT("Runtime/staged: string column should be present"), StringData))
								{
									TestEqual(TEXT("Runtime/staged: string column should hold the copied value"),
										StringData->TestString, FString(TEXT("staged")));
								}
							}
						});

						It("Staged scope applies runtime-typed Remove on flush", [this]()
						{
							RowHandle Row = CreatedRows[0];
							{
								Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
								TedsInterface->ChangeColumns(Scope).Remove(FTestTagColumnA::StaticStruct()).Commit();
							}

							FTickableEditorObject::TickObjects(-1.f);

							TestFalse(TEXT("Runtime/staged: removed tag should be absent after flush"),
								TedsInterface->HasColumns<FTestTagColumnA>(Row));
						});
#endif // WITH_EDITOR
					});

#if WITH_EDITOR
					Describe("Direct API deferred column operations on reserved rows", [this]()
					{
						It("AddColumns should apply to reserved row after materialization and tick", [this]()
						{
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);

							TArray<const UScriptStruct*> ColumnsToAdd = {FTestColumnC::StaticStruct()};
							TedsInterface->AddColumns(Reserved, ColumnsToAdd);

							TedsInterface->AddRow(Reserved, TestTableHandleA);

							TestFalse("Column should not be present before tick",
								TedsInterface->HasColumns(Reserved, MakeArrayView({FTestColumnC::StaticStruct()})));

							FTickableEditorObject::TickObjects(-1.f);

							TestTrue("Column should be present after tick",
								TedsInterface->HasColumns(Reserved, MakeArrayView({FTestColumnC::StaticStruct()})));
						});

						It("RemoveColumns should apply to reserved row after materialization and tick", [this]()
						{
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);

							TArray<const UScriptStruct*> ColumnsToRemove = {FTestColumnB::StaticStruct()};
							TedsInterface->RemoveColumns(Reserved, ColumnsToRemove);

							TedsInterface->AddRow(Reserved, TestTableHandleA);

							FTickableEditorObject::TickObjects(-1.f);

							TestFalse("Removed column should not be present after tick",
								TedsInterface->HasColumns(Reserved, MakeArrayView({FTestColumnB::StaticStruct()})));
							TestTrue("Other table columns should still be present",
								TedsInterface->HasColumns(Reserved, MakeArrayView({FTestColumnA::StaticStruct()})));
						});

						It("AddRemoveColumns should apply to reserved row after materialization and tick", [this]()
						{
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);

							TArray<const UScriptStruct*> ColumnsToAdd = {FTestColumnC::StaticStruct()};
							TArray<const UScriptStruct*> ColumnsToRemove = {FTestColumnB::StaticStruct()};
							TedsInterface->AddRemoveColumns(Reserved, ColumnsToAdd, ColumnsToRemove);

							TedsInterface->AddRow(Reserved, TestTableHandleA);

							FTickableEditorObject::TickObjects(-1.f);

							TestTrue("Added column should be present after tick",
								TedsInterface->HasColumns(Reserved, MakeArrayView({FTestColumnC::StaticStruct()})));
							TestFalse("Removed column should not be present after tick",
								TedsInterface->HasColumns(Reserved, MakeArrayView({FTestColumnB::StaticStruct()})));
						});

						It("BatchAddRemoveColumns should apply to all reserved rows after materialization and tick", [this]()
						{
							TArray<RowHandle> ReservedRows;
							TedsInterface->BatchReserveRows(2, [&ReservedRows](RowHandle Row)
							{
								ReservedRows.Add(Row);
							});
							CreatedRows.Append(ReservedRows);

							TArray<const UScriptStruct*> ColumnsToAdd = {FTestColumnC::StaticStruct()};
							TArray<const UScriptStruct*> ColumnsToRemove = {FTestColumnB::StaticStruct()};
							TedsInterface->BatchAddRemoveColumns(ReservedRows, ColumnsToAdd, ColumnsToRemove);

							for (RowHandle Reserved : ReservedRows)
							{
								TedsInterface->AddRow(Reserved, TestTableHandleA);
							}

							FTickableEditorObject::TickObjects(-1.f);

							for (RowHandle Reserved : ReservedRows)
							{
								TestTrue("Added column should be present on all rows after tick",
									TedsInterface->HasColumns(Reserved, MakeArrayView({FTestColumnC::StaticStruct()})));
								TestFalse("Removed column should not be present on any row after tick",
									TedsInterface->HasColumns(Reserved, MakeArrayView({FTestColumnB::StaticStruct()})));
							}
						});

						It("AddRemoveColumns should immediately apply to active rows and defer for reserved rows in a mixed batch", [this]()
						{
							RowHandle ActiveRow = TedsInterface->AddRow(TestTableHandleA);
							CreatedRows.Add(ActiveRow);

							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);

							TArray<RowHandle> MixedRows = {ActiveRow, Reserved};
							TArray<const UScriptStruct*> ColumnsToAdd = {FTestColumnC::StaticStruct()};
							TArray<const UScriptStruct*> ColumnsToRemove = {FTestColumnB::StaticStruct()};
							TedsInterface->AddRemoveColumns(
								FRowHandleArrayView(MixedRows, FRowHandleArrayView::EFlags::None),
								ColumnsToAdd, ColumnsToRemove);

							TestTrue("Active row should immediately have the added column",
								TedsInterface->HasColumns(ActiveRow, MakeArrayView({FTestColumnC::StaticStruct()})));
							TestFalse("Active row should immediately have the column removed",
								TedsInterface->HasColumns(ActiveRow, MakeArrayView({FTestColumnB::StaticStruct()})));

							TedsInterface->AddRow(Reserved, TestTableHandleA);
							FTickableEditorObject::TickObjects(-1.f);

							TestTrue("Reserved row should have the added column after tick",
								TedsInterface->HasColumns(Reserved, MakeArrayView({FTestColumnC::StaticStruct()})));
							TestFalse("Reserved row should not have the removed column after tick",
								TedsInterface->HasColumns(Reserved, MakeArrayView({FTestColumnB::StaticStruct()})));
						});

						It("AddColumns with custom value should apply to reserved row after materialization and tick", [this]()
						{
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);

							TedsInterface->ChangeColumns(Reserved).AddData(FTestColumnInt{ .TestInt = 99 }).Commit();

							TedsInterface->AddRow(Reserved, TestTableHandleA);

							TestNull(TEXT("Column should not be present before tick"),
								TedsInterface->GetColumn<FTestColumnInt>(Reserved));

							FTickableEditorObject::TickObjects(-1.f);

							const FTestColumnInt* ColumnData = TedsInterface->GetColumn<FTestColumnInt>(Reserved);
							if (TestNotNull(TEXT("Column should be present after tick"), ColumnData))
							{
								TestEqual(TEXT("Column should have the initialized value after tick"), ColumnData->TestInt, 99);
							}
						});

						// The queued-column map is only consulted while a row is still reserved, so these assert
						// before AddRow rather than after it.
						It("queued data column is visible on a reserved row before materialization", [this]()
						{
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);

							TedsInterface->ChangeColumns(Reserved).AddData(FTestColumnInt{ .TestInt = 42 }).Commit();

							TestTrue(TEXT("Reserved row should report the queued column"),
								TedsInterface->HasColumns(Reserved, MakeArrayView({FTestColumnInt::StaticStruct()})));
							const FTestColumnInt* ColumnData = TedsInterface->GetColumn<FTestColumnInt>(Reserved);
							if (TestNotNull(TEXT("Reserved row should hand back the queued value"), ColumnData))
							{
								TestEqual(TEXT("Queued value should be readable before materialization"), ColumnData->TestInt, 42);
							}

							// CleanupTestRows requires every tracked row to end up assigned to a table.
							TedsInterface->AddRow(Reserved, TestTableHandleA);
							FTickableEditorObject::TickObjects(-1.f);
						});

						It("queued data column is visible on every reserved row of a batch before materialization", [this]()
						{
							TArray<RowHandle> ReservedRows;
							TedsInterface->BatchReserveRows(2, [&ReservedRows](RowHandle Row)
							{
								ReservedRows.Add(Row);
							});
							CreatedRows.Append(ReservedRows);

							TedsInterface->ChangeColumns(FRowHandleArrayView(ReservedRows, FRowHandleArrayView::EFlags::None))
								.AddData(FTestColumnInt{ .TestInt = 77 })
								.Commit();

							for (RowHandle Row : ReservedRows)
							{
								TestTrue(TEXT("Every reserved row in the batch should report the queued column"),
									TedsInterface->HasColumns(Row, MakeArrayView({FTestColumnInt::StaticStruct()})));
								const FTestColumnInt* ColumnData = TedsInterface->GetColumn<FTestColumnInt>(Row);
								if (TestNotNull(TEXT("Every reserved row should hand back the queued value"), ColumnData))
								{
									TestEqual(TEXT("Queued value should be readable on every row"), ColumnData->TestInt, 77);
								}
							}

							// CleanupTestRows requires every tracked row to end up assigned to a table.
							for (RowHandle Row : ReservedRows)
							{
								TedsInterface->AddRow(Row, TestTableHandleA);
							}
							FTickableEditorObject::TickObjects(-1.f);
						});

						It("queued zero-initialized column is visible alongside data on a reserved batch", [this]()
						{
							TArray<RowHandle> ReservedRows;
							TedsInterface->BatchReserveRows(2, [&ReservedRows](RowHandle Row)
							{
								ReservedRows.Add(Row);
							});
							CreatedRows.Append(ReservedRows);

							TedsInterface->ChangeColumns(FRowHandleArrayView(ReservedRows, FRowHandleArrayView::EFlags::None))
								.AddData(FTestColumnInt{ .TestInt = 88 })
								.AddZeroed<FTestTagColumnC>()
								.Commit();

							for (RowHandle Row : ReservedRows)
							{
								TestTrue(TEXT("Reserved row should report the zero-initialized column"),
									TedsInterface->HasColumns(Row, MakeArrayView({FTestTagColumnC::StaticStruct()})));
								TestTrue(TEXT("Reserved row should report the data column"),
									TedsInterface->HasColumns(Row, MakeArrayView({FTestColumnInt::StaticStruct()})));
								TestNull(TEXT("A zero-initialized column has no queued value to hand back"),
									TedsInterface->GetColumn<FTestColumnInt2>(Row));
							}

							// CleanupTestRows requires every tracked row to end up assigned to a table.
							for (RowHandle Row : ReservedRows)
							{
								TedsInterface->AddRow(Row, TestTableHandleA);
							}
							FTickableEditorObject::TickObjects(-1.f);
						});

						It("queued column removed in a later batch stops being visible on a reserved row", [this]()
						{
							TArray<RowHandle> ReservedRows;
							TedsInterface->BatchReserveRows(2, [&ReservedRows](RowHandle Row)
							{
								ReservedRows.Add(Row);
							});
							CreatedRows.Append(ReservedRows);
							FRowHandleArrayView BatchView(ReservedRows, FRowHandleArrayView::EFlags::None);

							TedsInterface->ChangeColumns(BatchView).AddZeroed<FTestTagColumnC>().Commit();
							for (RowHandle Row : ReservedRows)
							{
								TestTrue(TEXT("Reserved row should report the first queued column"),
									TedsInterface->HasColumns(Row, MakeArrayView({FTestTagColumnC::StaticStruct()})));
							}

							// Carries a data column so this routes through the add-remove-with-data queue path.
							TedsInterface->ChangeColumns(BatchView)
								.AddData(FTestColumnInt{ .TestInt = 99 })
								.Remove<FTestTagColumnC>()
								.Commit();

							for (RowHandle Row : ReservedRows)
							{
								TestFalse(TEXT("Removed column should no longer be visible on the reserved row"),
									TedsInterface->HasColumns(Row, MakeArrayView({FTestTagColumnC::StaticStruct()})));
								TestTrue(TEXT("The newly queued data column should be visible"),
									TedsInterface->HasColumns(Row, MakeArrayView({FTestColumnInt::StaticStruct()})));
							}

							// CleanupTestRows requires every tracked row to end up assigned to a table.
							for (RowHandle Row : ReservedRows)
							{
								TedsInterface->AddRow(Row, TestTableHandleA);
							}
							FTickableEditorObject::TickObjects(-1.f);
						});

						It("queued value replaces a column that was queued earlier without one", [this]()
						{
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);

							TArray<const UScriptStruct*> ColumnsToAdd = {FTestColumnInt::StaticStruct()};
							TedsInterface->AddColumns(Reserved, ColumnsToAdd);
							TedsInterface->ChangeColumns(Reserved).AddData(FTestColumnInt{ .TestInt = 55 }).Commit();

							const FTestColumnInt* Queued = TedsInterface->GetColumn<FTestColumnInt>(Reserved);
							if (TestNotNull(TEXT("Reserved row should hand back the queued value"), Queued))
							{
								TestEqual(TEXT("Queued value should replace the valueless column"), Queued->TestInt, 55);
							}

							TedsInterface->AddRow(Reserved, TestTableHandleA);
							FTickableEditorObject::TickObjects(-1.f);

							const FTestColumnInt* Applied = TedsInterface->GetColumn<FTestColumnInt>(Reserved);
							if (TestNotNull(TEXT("Column should be present after tick"), Applied))
							{
								TestEqual(TEXT("Queued value should survive the flush"), Applied->TestInt, 55);
							}
						});

						It("column queued without a value does not replace a queued value", [this]()
						{
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);

							TedsInterface->ChangeColumns(Reserved).AddData(FTestColumnInt{ .TestInt = 66 }).Commit();
							TArray<const UScriptStruct*> ColumnsToAdd = {FTestColumnInt::StaticStruct()};
							TedsInterface->AddColumns(Reserved, ColumnsToAdd);

							const FTestColumnInt* Queued = TedsInterface->GetColumn<FTestColumnInt>(Reserved);
							if (TestNotNull(TEXT("Reserved row should hand back the queued value"), Queued))
							{
								TestEqual(TEXT("Queued value should survive the later valueless add"), Queued->TestInt, 66);
							}

							TedsInterface->AddRow(Reserved, TestTableHandleA);
							FTickableEditorObject::TickObjects(-1.f);
						});

						It("writing a queued value on one row of a batch leaves its siblings untouched", [this]()
						{
							TArray<RowHandle> ReservedRows;
							TedsInterface->BatchReserveRows(2, [&ReservedRows](RowHandle Row)
							{
								ReservedRows.Add(Row);
							});
							CreatedRows.Append(ReservedRows);

							TedsInterface->ChangeColumns(FRowHandleArrayView(ReservedRows, FRowHandleArrayView::EFlags::None))
								.AddData(FTestColumnInt{ .TestInt = 10 })
								.Commit();

							if (FTestColumnInt* FirstQueued = TedsInterface->GetColumn<FTestColumnInt>(ReservedRows[0]))
							{
								FirstQueued->TestInt = 20;
							}

							const FTestColumnInt* SecondQueued = TedsInterface->GetColumn<FTestColumnInt>(ReservedRows[1]);
							if (TestNotNull(TEXT("The second row should still hand back a queued value"), SecondQueued))
							{
								TestEqual(TEXT("Writing the first row's queued value should not reach the second"),
									SecondQueued->TestInt, 10);
							}

							for (RowHandle Row : ReservedRows)
							{
								TedsInterface->AddRow(Row, TestTableHandleA);
							}
							FTickableEditorObject::TickObjects(-1.f);

							const FTestColumnInt* FirstApplied = TedsInterface->GetColumn<FTestColumnInt>(ReservedRows[0]);
							if (TestNotNull(TEXT("The first row should have the column after tick"), FirstApplied))
							{
								TestEqual(TEXT("The first row should keep the value written to it"), FirstApplied->TestInt, 20);
							}

							const FTestColumnInt* SecondApplied = TedsInterface->GetColumn<FTestColumnInt>(ReservedRows[1]);
							if (TestNotNull(TEXT("The second row should have the column after tick"), SecondApplied))
							{
								TestEqual(TEXT("The second row should keep the batch value"), SecondApplied->TestInt, 10);
							}
						});

						It("an observer sees the value written to a queued column rather than the batch value", [this]()
						{
							using namespace Queries;

							// Observers cannot be unregistered, so registration is idempotent across runs.
							if (IsEmptyQueryDescription(TedsInterface->GetQueryDescription(DeferredObserverValueHandle)))
							{
								ICoreProvider* Storage = TedsInterface;
								RowHandle* WatchedRow = &DeferredObserverWatchedRow;
								int32* SeenPtr = &DeferredObserverSeenValue;
								DeferredObserverValueHandle = TedsInterface->RegisterQuery(
									Select(
										TEXT("Deferred column observer value"),
										FObserver(FObserver::EEvent::Add, FTestColumnInt2::StaticStruct()),
										[Storage, WatchedRow, SeenPtr](IQueryContext& Context, RowHandle Row)
										{
											if (Row == *WatchedRow)
											{
												if (const FTestColumnInt2* Column = Storage->GetColumn<FTestColumnInt2>(Row))
												{
													*SeenPtr = Column->TestInt;
												}
											}
										})
									.Compile());
							}

							TArray<RowHandle> ReservedRows;
							TedsInterface->BatchReserveRows(2, [&ReservedRows](RowHandle Row)
							{
								ReservedRows.Add(Row);
							});
							CreatedRows.Append(ReservedRows);
							DeferredObserverWatchedRow = ReservedRows[0];
							DeferredObserverSeenValue = 0;

							TedsInterface->ChangeColumns(FRowHandleArrayView(ReservedRows, FRowHandleArrayView::EFlags::None))
								.AddData(FTestColumnInt2{ .TestInt = 10 })
								.Commit();

							if (FTestColumnInt2* Queued = TedsInterface->GetColumn<FTestColumnInt2>(ReservedRows[0]))
							{
								Queued->TestInt = 20;
							}

							for (RowHandle Row : ReservedRows)
							{
								TedsInterface->AddRow(Row, TestTableHandleA);
							}
							FTickableEditorObject::TickObjects(-1.f);

							// One observer lock over the whole flush, so the notification runs after the follow-up command
							// wrote this row's own value rather than between the two commands.
							TestEqual(TEXT("The observer should see the value written to the queued column"),
								DeferredObserverSeenValue, 20);
						});

						It("AddColumnData value is readable on a reserved row before and after materialization", [this]()
						{
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);

							TedsInterface->AddColumnData(Reserved, FTestColumnString::StaticStruct(),
								[](void* Column, const UScriptStruct&)
								{
									new(Column) FTestColumnString{ .TestString = TEXT("hello") };
								},
								[](const UScriptStruct&, void* Destination, void* Source)
								{
									new(Destination) FTestColumnString(MoveTemp(*static_cast<FTestColumnString*>(Source)));
								});

							const FTestColumnString* Queued = TedsInterface->GetColumn<FTestColumnString>(Reserved);
							if (TestNotNull(TEXT("Reserved row should hand back the queued value"), Queued))
							{
								TestEqual(TEXT("Queued value should be readable before materialization"),
									Queued->TestString, FString(TEXT("hello")));
							}

							TedsInterface->AddRow(Reserved, TestTableHandleA);
							FTickableEditorObject::TickObjects(-1.f);

							const FTestColumnString* Applied = TedsInterface->GetColumn<FTestColumnString>(Reserved);
							if (TestNotNull(TEXT("Column should be present after tick"), Applied))
							{
								TestEqual(TEXT("Queued value should survive the flush"), Applied->TestString, FString(TEXT("hello")));
							}
						});

						// A staged scope on a directly reserved row is flushed by the next outermost direct call. The row is still
						// reserved at that point, so its ops go to the deferred command buffer like a direct column operation would.
						It("staged data and zero-initialized columns on a reserved row apply after materialization, per-row flush", [this]()
						{
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);
							{
								Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Reserved);
								TedsInterface->ChangeColumns(Scope)
									.AddData(FTestColumnString{ .TestString = TEXT("staged reserved") })
									.AddZeroed<FTestTagColumnC>()
									.Commit();
							}
							CreatedRows.Add(TedsInterface->AddRow(TestTableHandleA));

							TestTrue(TEXT("The flush should have queued the data column for the reserved row"),
								TedsInterface->HasColumns(Reserved, MakeArrayView({FTestColumnString::StaticStruct()})));

							TedsInterface->AddRow(Reserved, TestTableHandleA);
							FTickableEditorObject::TickObjects(-1.f);

							const FTestColumnString* ColumnData = TedsInterface->GetColumn<FTestColumnString>(Reserved);
							if (TestNotNull(TEXT("Data column should be present after tick"), ColumnData))
							{
								TestEqual(TEXT("Data column should hold the staged value"),
									ColumnData->TestString, FString(TEXT("staged reserved")));
							}
							TestTrue(TEXT("Zero-initialized column should be present after tick"),
								TedsInterface->HasColumns(Reserved, MakeArrayView({FTestTagColumnC::StaticStruct()})));
						});

						It("staged column changes without data on a reserved row apply after materialization, per-row flush", [this]()
						{
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);
							{
								Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Reserved);
								TedsInterface->ChangeColumns(Scope).AddZeroed<FTestTagColumnC>().Remove<FTestColumnB>().Commit();
							}
							CreatedRows.Add(TedsInterface->AddRow(TestTableHandleA));

							TestTrue(TEXT("The flush should have queued the added column for the reserved row"),
								TedsInterface->HasColumns(Reserved, MakeArrayView({FTestTagColumnC::StaticStruct()})));

							TedsInterface->AddRow(Reserved, TestTableHandleA);
							FTickableEditorObject::TickObjects(-1.f);

							TestTrue(TEXT("Added column should be present after tick"),
								TedsInterface->HasColumns(Reserved, MakeArrayView({FTestTagColumnC::StaticStruct()})));
							TestFalse(TEXT("Removed column should not be present after tick"),
								TedsInterface->HasColumns(Reserved, MakeArrayView({FTestColumnB::StaticStruct()})));
						});

						It("staged data and removed columns on a reserved row apply after materialization, batch flush", [this]()
						{
							FScopedBatchThreshold Threshold(1);
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);
							{
								Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Reserved);
								TedsInterface->ChangeColumns(Scope)
									.AddData(FTestColumnString{ .TestString = TEXT("staged reserved") })
									.Remove<FTestColumnB>()
									.Commit();
							}
							CreatedRows.Add(TedsInterface->AddRow(TestTableHandleA));

							TestTrue(TEXT("The flush should have queued the data column for the reserved row"),
								TedsInterface->HasColumns(Reserved, MakeArrayView({FTestColumnString::StaticStruct()})));

							TedsInterface->AddRow(Reserved, TestTableHandleA);
							FTickableEditorObject::TickObjects(-1.f);

							const FTestColumnString* ColumnData = TedsInterface->GetColumn<FTestColumnString>(Reserved);
							if (TestNotNull(TEXT("Data column should be present after tick"), ColumnData))
							{
								TestEqual(TEXT("Data column should hold the staged value"),
									ColumnData->TestString, FString(TEXT("staged reserved")));
							}
							TestFalse(TEXT("Removed column should not be present after tick"),
								TedsInterface->HasColumns(Reserved, MakeArrayView({FTestColumnB::StaticStruct()})));
						});
					});

					Describe("Processor batch column operations", [this]()
					{
						It("should apply zero-initialized columns when the batch add carries no data columns", [this]()
						{
							using namespace Queries;
							CreateTestRows(2);

							QueryHandle ProcessorHandle = TedsInterface->RegisterQuery(
								Select(
									TEXT("Batch add: zero-initialized columns only"),
									FProcessor(EQueryTickPhase::DuringPhysics,
										TedsInterface->GetQueryTickGroupName(EQueryTickGroups::Update)),
									[](IQueryContext& Context)
									{
										Context.AddColumns(
											FRowHandleArrayView(Context.GetRowHandles(), FRowHandleArrayView::EFlags::IsUnique),
											TArrayView<FColumnCreationInfo>(),
											MakeArrayView({ FTestTagColumnC::StaticStruct() }));
									})
								.Where()
									.All<FTestTagColumnA>()
									.None<FTestTagColumnC>()
								.Compile());

							FTickableEditorObject::TickObjects(-1.f);
							TedsInterface->UnregisterQuery(ProcessorHandle);

							for (RowHandle Row : CreatedRows)
							{
								TestTrue(TEXT("Batch add without data columns should still apply the zero-initialized column"),
									TedsInterface->HasColumns<FTestTagColumnC>(Row));
							}
						});

						// A processor changing a directly reserved row gets the same treatment as a direct call: the change is
						// queued until the row is added rather than applied, dropped or asserted on.
						It("should queue changes to a reserved row until the row is added, single row", [this]()
						{
							using namespace Queries;
							CreateTestRows(1);
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);

							bool bChanged = false;
							QueryHandle ProcessorHandle = TedsInterface->RegisterQuery(
								Select(
									TEXT("Processor change on a reserved row"),
									FProcessor(EQueryTickPhase::DuringPhysics,
										TedsInterface->GetQueryTickGroupName(EQueryTickGroups::Update)),
									[Reserved, &bChanged](IQueryContext& Context)
									{
										if (!bChanged)
										{
											bChanged = true;
											Context.ChangeColumns(Reserved)
												.AddData(FTestColumnString{ .TestString = TEXT("processor reserved") })
												.AddZeroed<FTestTagColumnC>()
												.Commit();
										}
									})
								.Where()
									.All<FTestTagColumnA>()
								.Compile());

							FTickableEditorObject::TickObjects(-1.f);
							TedsInterface->UnregisterQuery(ProcessorHandle);

							TestTrue(TEXT("The processor should have run"), bChanged);
							TestTrue(TEXT("The data column should be queued for the reserved row"),
								TedsInterface->HasColumns(Reserved, MakeArrayView({FTestColumnString::StaticStruct()})));

							TedsInterface->AddRow(Reserved, TestTableHandleA);
							FTickableEditorObject::TickObjects(-1.f);

							const FTestColumnString* ColumnData = TedsInterface->GetColumn<FTestColumnString>(Reserved);
							if (TestNotNull(TEXT("The data column should be present once the row is added"), ColumnData))
							{
								TestEqual(TEXT("The data column should hold the processor's value"),
									ColumnData->TestString, FString(TEXT("processor reserved")));
							}
							TestTrue(TEXT("The zero-initialized column should be present once the row is added"),
								TedsInterface->HasColumns<FTestTagColumnC>(Reserved));
						});

						It("should apply changes to active rows and queue them for reserved rows in a mixed batch", [this]()
						{
							using namespace Queries;
							CreateTestRows(1);
							RowHandle Active = CreatedRows[0];
							RowHandle Reserved = TedsInterface->ReserveRow();
							CreatedRows.Add(Reserved);
							TArray<RowHandle> MixedRows = {Active, Reserved};

							bool bChanged = false;
							QueryHandle ProcessorHandle = TedsInterface->RegisterQuery(
								Select(
									TEXT("Processor change on a mixed batch"),
									FProcessor(EQueryTickPhase::DuringPhysics,
										TedsInterface->GetQueryTickGroupName(EQueryTickGroups::Update)),
									[&MixedRows, &bChanged](IQueryContext& Context)
									{
										if (!bChanged)
										{
											bChanged = true;
											Context.ChangeColumns(FRowHandleArrayView(MixedRows, FRowHandleArrayView::EFlags::None))
												.AddData(FTestColumnString{ .TestString = TEXT("processor batch") })
												.Remove<FTestColumnB>()
												.Commit();
										}
									})
								.Where()
									.All<FTestTagColumnA>()
								.Compile());

							FTickableEditorObject::TickObjects(-1.f);
							TedsInterface->UnregisterQuery(ProcessorHandle);

							TestTrue(TEXT("The processor should have run"), bChanged);
							const FTestColumnString* ActiveData = TedsInterface->GetColumn<FTestColumnString>(Active);
							if (TestNotNull(TEXT("The active row should have the data column after the phase"), ActiveData))
							{
								TestEqual(TEXT("The active row should hold the processor's value"),
									ActiveData->TestString, FString(TEXT("processor batch")));
							}
							TestTrue(TEXT("The data column should be queued for the reserved row"),
								TedsInterface->HasColumns(Reserved, MakeArrayView({FTestColumnString::StaticStruct()})));

							TedsInterface->AddRow(Reserved, TestTableHandleA);
							FTickableEditorObject::TickObjects(-1.f);

							const FTestColumnString* ReservedData = TedsInterface->GetColumn<FTestColumnString>(Reserved);
							if (TestNotNull(TEXT("The reserved row should have the data column once added"), ReservedData))
							{
								TestEqual(TEXT("The reserved row should hold the processor's value"),
									ReservedData->TestString, FString(TEXT("processor batch")));
							}
							TestFalse(TEXT("The removed column should be absent from the reserved row once added"),
								TedsInterface->HasColumns<FTestColumnB>(Reserved));
						});
					});

					Describe("CreateStagedBuilderScope", [this]()
					{
						It("column added via processor CreateStagedBuilderScope is applied on phase flush", [this]()
						{
							using namespace Queries;
							CreateTestRows(1);
							RowHandle Row = CreatedRows[0];

							QueryHandle ProcessorHandle = TedsInterface->RegisterQuery(
								Select(
									TEXT("Phase scope test: AddZeroed via processor"),
									FProcessor(EQueryTickPhase::DuringPhysics,
										TedsInterface->GetQueryTickGroupName(EQueryTickGroups::Update)),
									[](IQueryContext& Context, RowHandle Row)
									{
										FBuilderScope Scope = Context.CreateStagedBuilderScope(Row);
										Context.ChangeColumns(Scope).AddZeroed<FTestTagColumnC>().Commit();
									})
								.Where()
								.All<FTestTagColumnA>()
								.None<FTestTagColumnC>()
								.Compile());

							TestFalse(TEXT("StagedScope/basic: tag should be absent before tick"),
								TedsInterface->HasColumns<FTestTagColumnC>(Row));

							FTickableEditorObject::TickObjects(-1.f);
							TedsInterface->UnregisterQuery(ProcessorHandle);

							TestTrue(TEXT("StagedScope/basic: tag should be present after phase flush"),
								TedsInterface->HasColumns<FTestTagColumnC>(Row));
						});

						It("two CreateStagedBuilderScope calls for the same row both apply on flush", [this]()
						{
							using namespace Queries;
							CreateTestRows(1);
							RowHandle Row = CreatedRows[0];

							{
								FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
								TedsInterface->ChangeColumns(Scope).AddZeroed<FTestTagColumnC>().Commit();
							}
							{
								FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
								TedsInterface->ChangeColumns(Scope).AddData(FTestColumnInt{.TestInt = 42}).Commit();
							}

							FTickableEditorObject::TickObjects(-1.f);

							TestTrue(TEXT("StagedScope/merge: zero-init tag should be present"),
								TedsInterface->HasColumns<FTestTagColumnC>(Row));
							const FTestColumnInt* ColumnData = TedsInterface->GetColumn<FTestColumnInt>(Row);
							if (TestNotNull(TEXT("StagedScope/merge: data column should be present"), ColumnData))
							{
								TestEqual(TEXT("StagedScope/merge: data column should have the initialized value"),
									ColumnData->TestInt, 42);
							}
						});

						It("duplicate AddData in a single staged scope uses the last value", [this]()
						{
							using namespace Queries;
							CreateTestRows(1);
							RowHandle Row = CreatedRows[0];

							{
								FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
								TedsInterface->ChangeColumns(Scope).AddData(FTestColumnInt{.TestInt = 1}).Commit();
								TedsInterface->ChangeColumns(Scope).AddData(FTestColumnInt{.TestInt = 99}).Commit();
							}

							FTickableEditorObject::TickObjects(-1.f);

							const FTestColumnInt* ColumnData = TedsInterface->GetColumn<FTestColumnInt>(Row);
							if (TestNotNull(TEXT("StagedScope/dup: column should be present after flush"), ColumnData))
							{
								TestEqual(TEXT("StagedScope/dup: last staged value should win"), ColumnData->TestInt, 99);
							}
						});

						It("duplicate AddData across two staged scopes for the same row uses the last value", [this]()
						{
							using namespace Queries;
							CreateTestRows(1);
							RowHandle Row = CreatedRows[0];

							{
								FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
								TedsInterface->ChangeColumns(Scope).AddData(FTestColumnInt{.TestInt = 1}).Commit();
							}
							{
								FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
								TedsInterface->ChangeColumns(Scope).AddData(FTestColumnInt{.TestInt = 99}).Commit();
							}

							FTickableEditorObject::TickObjects(-1.f);

							const FTestColumnInt* ColumnData = TedsInterface->GetColumn<FTestColumnInt>(Row);
							if (TestNotNull(TEXT("StagedScope/dup-merge: column should be present after flush"), ColumnData))
							{
								TestEqual(TEXT("StagedScope/dup-merge: last merged value should win"), ColumnData->TestInt, 99);
							}
						});

						It("rows with identical ops all receive the change; rows with different ops are isolated", [this]()
						{
							using namespace Queries;
							CreateTestRows(3);

							for (int32 i = 0; i < 2; ++i)
							{
								FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(CreatedRows[i]);
								TedsInterface->ChangeColumns(Scope).AddZeroed<FTestTagColumnC>().Commit();
							}
							{
								FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(CreatedRows[2]);
								TedsInterface->ChangeColumns(Scope).AddZeroed<FTestTagColumnD>().Commit();
							}

							FTickableEditorObject::TickObjects(-1.f);

							TestTrue(TEXT("StagedScope/group: row 0 should have FTestTagColumnC"),
								TedsInterface->HasColumns<FTestTagColumnC>(CreatedRows[0]));
							TestTrue(TEXT("StagedScope/group: row 1 should have FTestTagColumnC"),
								TedsInterface->HasColumns<FTestTagColumnC>(CreatedRows[1]));
							TestFalse(TEXT("StagedScope/group: row 2 should NOT have FTestTagColumnC"),
								TedsInterface->HasColumns<FTestTagColumnC>(CreatedRows[2]));
							TestFalse(TEXT("StagedScope/group: row 0 should NOT have FTestTagColumnD"),
								TedsInterface->HasColumns<FTestTagColumnD>(CreatedRows[0]));
							TestTrue(TEXT("StagedScope/group: row 2 should have FTestTagColumnD"),
								TedsInterface->HasColumns<FTestTagColumnD>(CreatedRows[2]));
						});

						It("data column initialized via phase scope has the correct value after flush", [this]()
						{
							using namespace Queries;
							CreateTestRows(1);
							RowHandle Row = CreatedRows[0];

							{
								FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
								TedsInterface->ChangeColumns(Scope).AddData(FTestColumnInt{.TestInt = 77}).Commit();
							}

							FTickableEditorObject::TickObjects(-1.f);

							const FTestColumnInt* ColumnData = TedsInterface->GetColumn<FTestColumnInt>(Row);
							if (TestNotNull(TEXT("StagedScope/datainit: column should be present after flush"), ColumnData))
							{
								TestEqual(TEXT("StagedScope/datainit: column should have the value set via phase scope"),
									ColumnData->TestInt, 77);
							}
						});

						It("column removed via a staged scope is gone after the flush", [this]()
						{
							using namespace Queries;
							CreateTestRows(3);

							for (RowHandle Row : CreatedRows)
							{
								TedsInterface->ChangeColumns(Row).AddZeroed<FTestTagColumnC>().Commit();
							}

							for (RowHandle Row : CreatedRows)
							{
								FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
								TedsInterface->ChangeColumns(Scope).Remove<FTestTagColumnC>().Commit();
							}

							for (RowHandle Row : CreatedRows)
							{
								TestTrue(TEXT("StagedScope/remove: tag should still be present before the flush"),
									TedsInterface->HasColumns<FTestTagColumnC>(Row));
							}

							FTickableEditorObject::TickObjects(-1.f);

							for (RowHandle Row : CreatedRows)
							{
								TestFalse(TEXT("StagedScope/remove: tag should be gone after the flush"),
									TedsInterface->HasColumns<FTestTagColumnC>(Row));
							}
						});

						It("staged scope adding a data column while removing another applies both on flush", [this]()
						{
							using namespace Queries;
							CreateTestRows(3);

							for (RowHandle Row : CreatedRows)
							{
								TedsInterface->ChangeColumns(Row).AddZeroed<FTestTagColumnC>().Commit();
							}

							for (RowHandle Row : CreatedRows)
							{
								FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
								TedsInterface->ChangeColumns(Scope)
									.AddData(FTestColumnInt{ .TestInt = 55 })
									.Remove<FTestTagColumnC>()
									.Commit();
							}

							FTickableEditorObject::TickObjects(-1.f);

							for (RowHandle Row : CreatedRows)
							{
								TestFalse(TEXT("StagedScope/data+remove: removed tag should be gone"),
									TedsInterface->HasColumns<FTestTagColumnC>(Row));
								const FTestColumnInt* ColumnData = TedsInterface->GetColumn<FTestColumnInt>(Row);
								if (TestNotNull(TEXT("StagedScope/data+remove: data column should be present"), ColumnData))
								{
									TestEqual(TEXT("StagedScope/data+remove: data column should have the initialized value"),
										ColumnData->TestInt, 55);
								}
							}
						});

						It("staged scope adding a zero-initialized column while removing another applies both on flush", [this]()
						{
							using namespace Queries;
							CreateTestRows(3);

							for (RowHandle Row : CreatedRows)
							{
								TedsInterface->ChangeColumns(Row).AddZeroed<FTestTagColumnC>().Commit();
							}

							for (RowHandle Row : CreatedRows)
							{
								FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
								TedsInterface->ChangeColumns(Scope)
									.AddZeroed<FTestTagColumnD>()
									.Remove<FTestTagColumnC>()
									.Commit();
							}

							FTickableEditorObject::TickObjects(-1.f);

							for (RowHandle Row : CreatedRows)
							{
								TestFalse(TEXT("StagedScope/zeroinit+remove: removed tag should be gone"),
									TedsInterface->HasColumns<FTestTagColumnC>(Row));
								TestTrue(TEXT("StagedScope/zeroinit+remove: added tag should be present"),
									TedsInterface->HasColumns<FTestTagColumnD>(Row));
							}
						});

						It("staged ops on a row created in the same callback survive the flush", [this]()
						{
							using namespace Queries;
							CreateTestRows(1);

							RowHandle StagedNewRow = InvalidRowHandle;
							RowHandle* StagedNewRowPtr = &StagedNewRow;
							TableHandle TargetTable = TestTableHandleA;

							QueryHandle ProcessorHandle = TedsInterface->RegisterQuery(
								Select(
									TEXT("Staged scope on a freshly created row"),
									FProcessor(EQueryTickPhase::DuringPhysics,
										TedsInterface->GetQueryTickGroupName(EQueryTickGroups::Update)),
									[StagedNewRowPtr, TargetTable](IQueryContext& Context, RowHandle Row)
									{
										// The row is reserved until the Mass command buffer flushes, so this only
										// works if that happens before the staged registry is flushed.
										if (*StagedNewRowPtr == InvalidRowHandle)
										{
											*StagedNewRowPtr = Context.AddRow(TargetTable);
											FBuilderScope Scope = Context.CreateStagedBuilderScope(*StagedNewRowPtr);
											Context.ChangeColumns(Scope).AddZeroed<FTestTagColumnD>().Commit();
										}
									})
								.Where()
									.All<FTestTagColumnA>()
									.None<FTestTagColumnD>()
								.Compile());

							FTickableEditorObject::TickObjects(-1.f);
							TedsInterface->UnregisterQuery(ProcessorHandle);

							if (TestNotEqual(TEXT("StagedScope/new row: the processor should have created a row"),
								StagedNewRow, InvalidRowHandle))
							{
								CreatedRows.Add(StagedNewRow);
								TestTrue(TEXT("StagedScope/new row: the staged column should be applied to it"),
									TedsInterface->HasColumns<FTestTagColumnD>(StagedNewRow));
							}
						});

						It("staged ops on a row created by an observer outside a phase survive the flush", [this]()
						{
							using namespace Queries;

							RowHandle StagedNewRow = InvalidRowHandle;
							RowHandle* StagedNewRowPtr = &StagedNewRow;
							TableHandle TargetTable = TestTableHandleA;

							QueryHandle ObserverHandle = TedsInterface->RegisterQuery(
								Select(
									TEXT("Staged scope on a row created by an observer"),
									FObserver::OnAdd<FTestTagColumnA>(),
									[StagedNewRowPtr, TargetTable](IQueryContext& Context, RowHandle Row)
									{
										// Outside a phase the row is built from the entity manager's own command buffer rather
										// than the shared one, so this only works if that buffer is flushed before the staged
										// registry as well.
										if (*StagedNewRowPtr == InvalidRowHandle)
										{
											*StagedNewRowPtr = Context.AddRow(TargetTable);
											FBuilderScope Scope = Context.CreateStagedBuilderScope(*StagedNewRowPtr);
											Context.ChangeColumns(Scope).AddData(FTestColumnInt{ .TestInt = 42 }).Commit();
										}
									})
								.Compile());

							// Adding a row through the direct API outside a tick delivers the observer right away. The tick then
							// processes changes queued for reserved rows, which drops the staged column if the row wasn't built in time.
							CreateTestRows(1);
							FTickableEditorObject::TickObjects(-1.f);
							TedsInterface->UnregisterQuery(ObserverHandle);

							if (TestNotEqual(TEXT("StagedScope/observer row: the observer should have created a row"),
								StagedNewRow, InvalidRowHandle))
							{
								CreatedRows.Add(StagedNewRow);
								const FTestColumnInt* Column = TedsInterface->GetColumn<FTestColumnInt>(StagedNewRow);
								if (TestNotNull(TEXT("StagedScope/observer row: the staged column should be applied to it"), Column))
								{
									TestEqual(TEXT("StagedScope/observer row: the staged column should hold its value"),
										Column->TestInt, 42);
								}
							}
						});

						It("staged flush changes every row before any observer runs", [this]()
						{
							using namespace Queries;
							CreateTestRows(3);

							StagedObserverTimingFewestRowsTagged = std::numeric_limits<int32>::max();

							// Observers cannot be unregistered, so registration is idempotent across runs.
							if (IsEmptyQueryDescription(TedsInterface->GetQueryDescription(StagedObserverTimingHandle)))
							{
								ICoreProvider* Storage = TedsInterface;
								TArray<RowHandle>* WatchedRows = &CreatedRows;
								int32* FewestPtr = &StagedObserverTimingFewestRowsTagged;
								StagedObserverTimingHandle = TedsInterface->RegisterQuery(
									Select(
										TEXT("Staged scope observer delivery"),
										FObserver(FObserver::EEvent::Add, FTestTagColumnD::StaticStruct()),
										[Storage, WatchedRows, FewestPtr](IQueryContext& Context, RowHandle Row)
										{
											int32 TaggedRows = 0;
											for (RowHandle Watched : *WatchedRows)
											{
												if (Storage->HasColumns<FTestTagColumnD>(Watched))
												{
													++TaggedRows;
												}
											}
											*FewestPtr = FMath::Min(*FewestPtr, TaggedRows);
										})
									.Compile());
							}

							for (RowHandle Row : CreatedRows)
							{
								FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
								TedsInterface->ChangeColumns(Scope).AddZeroed<FTestTagColumnD>().Commit();
							}

							FTickableEditorObject::TickObjects(-1.f);

							// One observer lock over the whole flush means every row is changed before the first
							// notification runs, so even the earliest observer sees all three rows tagged. Locking
							// per row would have the first see one and the second see two.
							TestEqual(TEXT("StagedScope/observers: the first notification should already see every staged row changed"),
								StagedObserverTimingFewestRowsTagged, 3);
						});

						It("a remove observer staging during a flush has its ops applied by the same flush, per-row flush", [this]()
						{
							TestRemoveObserverStagingDuringFlush(8);
						});

						It("a remove observer staging during a flush has its ops applied by the same flush, batch flush", [this]()
						{
							TestRemoveObserverStagingDuringFlush(1);
						});

						It("second flush carries no stale state from the first flush", [this]()
						{
							using namespace Queries;
							CreateTestRows(2);
							RowHandle Row0 = CreatedRows[0];
							RowHandle Row1 = CreatedRows[1];

							// First flush: add FTestTagColumnC to row 0 only
							{
								FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row0);
								TedsInterface->ChangeColumns(Scope).AddZeroed<FTestTagColumnC>().Commit();
							}
							FTickableEditorObject::TickObjects(-1.f);

							TestTrue(TEXT("StagedScope/reuse: row 0 should have FTestTagColumnC after first flush"),
								TedsInterface->HasColumns<FTestTagColumnC>(Row0));
							TestFalse(TEXT("StagedScope/reuse: row 1 should NOT have FTestTagColumnC after first flush"),
								TedsInterface->HasColumns<FTestTagColumnC>(Row1));

							// Second flush: add FTestTagColumnD to row 1 only. The row 0 entry slot is reused
							{
								FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row1);
								TedsInterface->ChangeColumns(Scope).AddZeroed<FTestTagColumnD>().Commit();
							}
							FTickableEditorObject::TickObjects(-1.f);

							TestTrue(TEXT("StagedScope/reuse: row 0 should still have FTestTagColumnC"),
								TedsInterface->HasColumns<FTestTagColumnC>(Row0));
							TestFalse(TEXT("StagedScope/reuse: row 0 should NOT have FTestTagColumnD (no stale state)"),
								TedsInterface->HasColumns<FTestTagColumnD>(Row0));
							TestTrue(TEXT("StagedScope/reuse: row 1 should have FTestTagColumnD"),
								TedsInterface->HasColumns<FTestTagColumnD>(Row1));
							TestFalse(TEXT("StagedScope/reuse: row 1 should NOT have FTestTagColumnC (no bleedover)"),
								TedsInterface->HasColumns<FTestTagColumnC>(Row1));
						});

						It("rvalue temporary data is preserved when scope outlives the Commit statement", [this]()
						{
							// Mirrors the CreateBuilderScope rvalue test but exercises the staged path:
							// SecureFn must copy the temporary before it dies at ;, so FlushAll can read
							// the correct value from the scratch buffer.
							using namespace Queries;
							CreateTestRows(1);
							RowHandle Row = CreatedRows.Last();

							{
								FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
								TedsInterface->ChangeColumns(Scope).AddData(FTestColumnString{.TestString = TEXT("staged rvalue")}).Commit();
							}

							FTickableEditorObject::TickObjects(-1.f);

							const FTestColumnString* ColumnData = TedsInterface->GetColumn<FTestColumnString>(Row);
							if (TestNotNull(TEXT("StagedScope/rvalue: column should be present after flush"), ColumnData))
							{
								TestEqual(TEXT("StagedScope/rvalue: value should survive the temporary's destruction"),
									ColumnData->TestString, FString(TEXT("staged rvalue")));
							}
						});

						It("per-row path and batch path produce identical column composition for all rows", [this]()
						{
							using namespace Queries;

							FScopedBatchThreshold ThresholdScope(8);

							auto RunAndVerify = [this](int32 RowCount, const TCHAR* Label)
							{
								TArray<RowHandle> Rows;
								Rows.Reserve(RowCount);
								for (int32 i = 0; i < RowCount; ++i)
								{
									RowHandle Row = TedsInterface->AddRow(TestTableHandleA);
									CreatedRows.Add(Row);
									Rows.Add(Row);
								}

								for (RowHandle Row : Rows)
								{
									FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
									TedsInterface->ChangeColumns(Scope).AddZeroed<FTestTagColumnC>().Commit();
								}

								FTickableEditorObject::TickObjects(-1.f);

								for (RowHandle Row : Rows)
								{
									TestTrue(
										FString::Printf(TEXT("StagedScope/threshold %s: FTestTagColumnC should be present"), Label),
										TedsInterface->HasColumns<FTestTagColumnC>(Row));
								}

								// Remove the tag so rows are clean before the next sub-test
								for (RowHandle Row : Rows)
								{
									TedsInterface->RemoveColumn<FTestTagColumnC>(Row);
								}
							};

							RunAndVerify(3,  TEXT("per-row (3 rows, threshold 8)"));   // below the pinned threshold
							RunAndVerify(10, TEXT("batch (10 rows, threshold 8)"));    // above the pinned threshold
						});

						It("batch scope AddData initializes string column to the same value on every row", [this]()
						{
							// Every row in a batch scope shares one secured value. If the flush moved from it instead of copying,
							// the first row would deplete the shared string and the rest would get an empty one.
							using namespace Queries;
							CreateTestRows(3);
							FRowHandleArrayView BatchView(CreatedRows, FRowHandleArrayView::EFlags::None);

							{
								FBatchBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(BatchView);
								TedsInterface->ChangeColumns(Scope).AddData(FTestColumnString{.TestString = TEXT("hello")}).Commit();
							}

							FTickableEditorObject::TickObjects(-1.f);

							for (int32 i = 0; i < CreatedRows.Num(); ++i)
							{
								const FTestColumnString* ColumnData = TedsInterface->GetColumn<FTestColumnString>(CreatedRows[i]);
								if (TestNotNull(*FString::Printf(TEXT("StagedScope/batch-data: row %d string column should be present"), i), ColumnData))
								{
									TestEqual(*FString::Printf(TEXT("StagedScope/batch-data: row %d should have 'hello', not moved-from empty"), i),
										ColumnData->TestString, FString(TEXT("hello")));
								}
							}
						});

						It("batch scope AddData initializes string column to the same value on every row, parallel flush", [this]()
						{
							// Enough rows for FlushAll's ParallelFor to split the entries across tasks, which all copy from one
							// shared secured source.
							using namespace Queries;
							FScopedBatchThreshold ThresholdScope(8);
							CreateTestRows(256);
							FRowHandleArrayView BatchView(CreatedRows, FRowHandleArrayView::EFlags::None);

							{
								FBatchBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(BatchView);
								TedsInterface->ChangeColumns(Scope).AddData(FTestColumnString{.TestString = TEXT("hello")}).Commit();
							}

							FTickableEditorObject::TickObjects(-1.f);

							for (int32 Index = 0; Index < CreatedRows.Num(); ++Index)
							{
								const FTestColumnString* ColumnData = TedsInterface->GetColumn<FTestColumnString>(CreatedRows[Index]);
								if (TestNotNull(
									*FString::Printf(TEXT("StagedScope/batch-data-parallel: row %d string column should be present"), Index),
									ColumnData))
								{
									TestEqual(*FString::Printf(TEXT("StagedScope/batch-data-parallel: row %d should have 'hello'"), Index),
										ColumnData->TestString, FString(TEXT("hello")));
								}
							}
						});

						It("scopes spanning several record blocks all apply, per-row flush", [this]()
						{
							TestStagedScopesAcrossRecordBlocks(1000);
						});

						It("scopes spanning several record blocks all apply, batch flush", [this]()
						{
							TestStagedScopesAcrossRecordBlocks(8);
						});

						It("scopes staged from threaded chunks all apply", [this]()
						{
							TestStagingFromThreadedChunks(InvalidRowHandle);
						});

						It("scopes staged onto one row from threaded chunks merge into that row", [this]()
						{
							CreateTestRows(1);
							TestStagingFromThreadedChunks(CreatedRows[0]);
						});

						It("a batch scope listing a row twice applies its ops to that row once", [this]()
						{
							using namespace Queries;
							FScopedBatchThreshold ThresholdScope(1);
							CreateTestRows(2);
							TArray<RowHandle> Rows = { CreatedRows[0], CreatedRows[1], CreatedRows[0] };
							FRowHandleArrayView BatchView(Rows, FRowHandleArrayView::EFlags::None);
							TSharedRef<int32> DestructionCount = MakeShared<int32>(0);

							{
								FBatchBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(BatchView);
								TedsInterface->ChangeColumns(Scope)
									.AddData(FTestColumnString{ .TestString = TEXT("duplicate") })
									.AddData(FTestColumnDestructionCounter{ .DestructionCount = DestructionCount })
									.AddZeroed<FTestTagColumnC>()
									.Commit();
							}
							// Staging may destroy temporary copies, so only destructions during the flush count.
							const int32 DestructionCountBeforeFlush = *DestructionCount;

							FTickableEditorObject::TickObjects(-1.f);

							// A second apply to the listed-twice row would destroy the copy the first one wrote.
							TestEqual(TEXT("StagedScope/batch-dup: the flush should not destroy a copy of the staged value"),
								*DestructionCount, DestructionCountBeforeFlush);
							for (RowHandle Row : CreatedRows)
							{
								TestTrue(TEXT("StagedScope/batch-dup: row should have FTestTagColumnC"),
									TedsInterface->HasColumns<FTestTagColumnC>(Row));
								const FTestColumnString* ColumnData = TedsInterface->GetColumn<FTestColumnString>(Row);
								if (TestNotNull(TEXT("StagedScope/batch-dup: row should have FTestColumnString"), ColumnData))
								{
									TestEqual(TEXT("StagedScope/batch-dup: row should have 'duplicate'"),
										ColumnData->TestString, FString(TEXT("duplicate")));
								}
							}
						});

						It("a batch scope and a single-row scope on the same row both apply", [this]()
						{
							using namespace Queries;

							auto RunAndVerify = [this](const int32 Threshold, const TCHAR* Label)
							{
								FScopedBatchThreshold ThresholdScope(Threshold);
								TArray<RowHandle> Rows;
								for (int32 Index = 0; Index < 3; ++Index)
								{
									Rows.Add(TedsInterface->AddRow(TestTableHandleA));
								}
								CreatedRows.Append(Rows);
								FRowHandleArrayView BatchView(Rows, FRowHandleArrayView::EFlags::None);

								{
									FBatchBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(BatchView);
									TedsInterface->ChangeColumns(Scope).AddZeroed<FTestTagColumnC>().Commit();
								}
								{
									FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Rows[1]);
									TedsInterface->ChangeColumns(Scope).AddData(FTestColumnInt{ .TestInt = 5 }).Commit();
								}

								FTickableEditorObject::TickObjects(-1.f);

								for (RowHandle Row : Rows)
								{
									TestTrue(FString::Printf(TEXT("StagedScope/mixed-records %s: row should have FTestTagColumnC"), Label),
										TedsInterface->HasColumns<FTestTagColumnC>(Row));
								}
								const FTestColumnInt* ColumnData = TedsInterface->GetColumn<FTestColumnInt>(Rows[1]);
								if (TestNotNull(FString::Printf(TEXT("StagedScope/mixed-records %s: row 1 should have the column"), Label),
									ColumnData))
								{
									TestEqual(FString::Printf(TEXT("StagedScope/mixed-records %s: row 1 should hold its value"), Label),
										ColumnData->TestInt, 5);
								}
								TestFalse(FString::Printf(TEXT("StagedScope/mixed-records %s: row 0 should not have FTestColumnInt"), Label),
									TedsInterface->HasColumns<FTestColumnInt>(Rows[0]));
							};

							RunAndVerify(8, TEXT("per-row"));
							RunAndVerify(1, TEXT("batch"));
						});

						It("a batch scope over no rows stages nothing", [this]()
						{
							using namespace Queries;
							CreateTestRows(1);
							RowHandle Row = CreatedRows[0];

							{
								FBatchBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(FRowHandleArrayView());
								TedsInterface->ChangeColumns(Scope).AddZeroed<FTestTagColumnC>().Commit();
							}
							{
								FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
								TedsInterface->ChangeColumns(Scope).AddZeroed<FTestTagColumnD>().Commit();
							}

							FTickableEditorObject::TickObjects(-1.f);

							TestTrue(TEXT("StagedScope/empty-batch: the single-row scope should apply"),
								TedsInterface->HasColumns<FTestTagColumnD>(Row));
							TestFalse(TEXT("StagedScope/empty-batch: the empty batch scope should apply to no row"),
								TedsInterface->HasColumns<FTestTagColumnC>(Row));
						});

						It("staged ops on reserved and active rows together apply to both, batch flush", [this]()
						{
							using namespace Queries;
							FScopedBatchThreshold ThresholdScope(1);
							CreateTestRows(3);
							TArray<RowHandle> ReservedRows;
							for (int32 Index = 0; Index < 2; ++Index)
							{
								ReservedRows.Add(TedsInterface->ReserveRow());
							}
							CreatedRows.Append(ReservedRows);
							const TArray<RowHandle> StagedRows = CreatedRows;

							for (RowHandle Row : StagedRows)
							{
								FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
								TedsInterface->ChangeColumns(Scope)
									.AddData(FTestColumnString{ .TestString = TEXT("mixed") })
									.AddZeroed<FTestTagColumnC>()
									.Commit();
							}
							// Flushes the staged registry while the reserved rows are still reserved.
							CreatedRows.Add(TedsInterface->AddRow(TestTableHandleA));

							for (RowHandle Reserved : ReservedRows)
							{
								TedsInterface->AddRow(Reserved, TestTableHandleA);
							}
							FTickableEditorObject::TickObjects(-1.f);

							for (RowHandle Row : StagedRows)
							{
								TestTrue(TEXT("StagedScope/mixed-reserved: row should have FTestTagColumnC"),
									TedsInterface->HasColumns<FTestTagColumnC>(Row));
								const FTestColumnString* ColumnData = TedsInterface->GetColumn<FTestColumnString>(Row);
								if (TestNotNull(TEXT("StagedScope/mixed-reserved: row should have FTestColumnString"), ColumnData))
								{
									TestEqual(TEXT("StagedScope/mixed-reserved: row should hold the staged value"),
										ColumnData->TestString, FString(TEXT("mixed")));
								}
							}
						});

						It("a column added by one staged scope and removed by another is absent after the flush", [this]()
						{
							using namespace Queries;

							auto RunAndVerify = [this](const int32 Threshold, const TCHAR* Label)
							{
								FScopedBatchThreshold ThresholdScope(Threshold);
								RowHandle Row = TedsInterface->AddRow(TestTableHandleA);
								CreatedRows.Add(Row);

								// FTestColumnE has no observers in this suite. Mass reports an element as added even when the same
								// change removes it, so an observer reading it would find nothing.
								{
									FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
									TedsInterface->ChangeColumns(Scope)
										.AddData(FTestColumnInt{ .TestInt = 3 })
										.AddZeroed<FTestColumnE>()
										.Commit();
								}
								{
									FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
									TedsInterface->ChangeColumns(Scope).Remove<FTestColumnInt, FTestColumnE>().Commit();
								}

								FTickableEditorObject::TickObjects(-1.f);

								TestFalse(FString::Printf(TEXT("StagedScope/add+remove %s: removed data column should be absent"), Label),
									TedsInterface->HasColumns<FTestColumnInt>(Row));
								TestFalse(FString::Printf(TEXT("StagedScope/add+remove %s: removed zeroed column should be absent"), Label),
									TedsInterface->HasColumns<FTestColumnE>(Row));
							};

							RunAndVerify(8, TEXT("per-row"));
							RunAndVerify(1, TEXT("batch"));
						});
					});

					Describe("", [this]()
						{
							constexpr int32 NumberOfTestRows = 4;

							BeforeEach([this]()
								{
									CreateTestRows(NumberOfTestRows);
								});

							It("Processor Deferred Commands", [this]()
								{
									TestDeferredModifications(NumberOfTestRows);
								});

							It("Processor deferred RemoveColumns notifies the Remove observer", [this]()
								{
									TestDeferredRemoveNotifiesObserver();
								});

							It("should bind a callback taking only a context per batch", [this]()
								{
									FCallbackInvocations Invocations;
									TestBatchCallbackBinding(TEXT("Test context only callback binding"),
										[&Invocations](IQueryContext& Context)
										{
											Invocations.Record(Context);
										},
										Invocations);
								});

							It("should bind a callback taking a row handle pointer per batch", [this]()
								{
									FCallbackInvocations Invocations;
									TestBatchCallbackBinding(TEXT("Test row handle pointer callback binding"),
										[&Invocations](IQueryContext& Context, const RowHandle*)
										{
											Invocations.Record(Context);
										},
										Invocations);
								});
						});
#endif // WITH_EDITOR

				});

			});
		});
	}
} // namespace UE::Editor::DataStorage::Tests

#endif