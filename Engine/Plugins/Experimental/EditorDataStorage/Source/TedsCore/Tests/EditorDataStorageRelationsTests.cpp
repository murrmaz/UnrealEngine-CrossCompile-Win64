// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Relations/EditorDataStorageRelationColumns.h"
#include "Elements/Framework/TypedElementTestColumns.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "Elements/Framework/TypedElementQueryBuilder.h"
#include "DataStorage/Features.h"
#include "Mass/TestableEnsures.h"

#if WITH_TESTS

#include "Containers/Ticker.h"
#include "HAL/IConsoleManager.h"
#include "Misc/AutomationTest.h"
#include "TickableEditorObject.h"

namespace UE::Editor::DataStorage::Tests
{
	//
	// Comprehensive Relations API tests — tests the non-hierarchy relation operations,
	// exclusivity, batch creation, destruction policies, and hierarchical queries.
	//
	BEGIN_DEFINE_SPEC(TedsRelationsAPITestFixture, "Editor.DataStorage.Relations", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
		const FName TestTableName = TEXT("TestTable_RelationsAPITestTable");
		ICoreProvider* TedsInterface = nullptr;
		TableHandle TestTable;
		TArray<RowHandle> Rows;
		TArray<QueryHandle> QueryHandles;
		TArray<RelationTypeHandle> RegisteredRelationTypes;
		FTSTicker::FDelegateHandle TickerHandle;
		// Relation types and their tables can't be unregistered, so a test that needs a genuinely new one suffixes its
		// name with this counter to stay meaningful when the spec runs more than once. Static so it survives the fixture
		// being torn down and recreated.
		static inline int32 UniqueNameCounter = 0;

		TableHandle RegisterTestTable() const
		{
			const TableHandle Table = TedsInterface->FindTable(TestTableName);
			if (Table != InvalidTableHandle)
			{
				return Table;
			}
			return TedsInterface->RegisterTable({ FTestColumnB::StaticStruct() }, TestTableName);
		}

		RowHandle CreateTestRow()
		{
			RowHandle Row = TedsInterface->AddRow(TestTable);
			Rows.Add(Row);
			return Row;
		}

		void WaitFrames(int32 FrameCount, TFunction<void()> Then)
		{
			TSharedRef<int32> FramesLeft = MakeShared<int32>(FrameCount);
			TickerHandle = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([FramesLeft, Then](float)
			{
				--(*FramesLeft);
				const bool bKeepTicking = *FramesLeft > 0;
				if (!bKeepTicking)
				{
					Then();
				}
				return bKeepTicking;
			}), 0.0f);
		}

		RelationTypeHandle RegisterSimpleRelation(const FName& Name, bool bExclusiveObject = false, EHierarchyMode HierarchyMode = EHierarchyMode::Disabled)
		{
			FRelationRegistrationParams Params;
			Params.Name = Name;
			Params.Traits.HierarchyMode = HierarchyMode;
			Params.Traits.Object.bExclusive = bExclusiveObject;
			RelationTypeHandle Handle = TedsInterface->RegisterRelationType(Params);
			RegisteredRelationTypes.Add(Handle);
			return Handle;
		}

		QueryHandle RegisterTestQuery(FQueryDescription&& Query)
		{
			QueryHandle Handle = TedsInterface->RegisterQuery(MoveTemp(Query));
			QueryHandles.Add(Handle);
			return Handle;
		}

		TArray<RowHandle> RunQueryCollectRows(QueryHandle Query)
		{
			TArray<RowHandle> CollectedRows;
			TedsInterface->RunQuery(Query, Queries::CreateDirectQueryCallbackBinding(
				[&CollectedRows](IDirectQueryContext& Context, const RowHandle*)
				{
					CollectedRows.Append(Context.GetRowHandles());
				}));
			return CollectedRows;
		}
	END_DEFINE_SPEC(TedsRelationsAPITestFixture)

	void TedsRelationsAPITestFixture::Define()
	{
		BeforeEach([this]()
		{
			TedsInterface = GetMutableDataStorageFeature<ICoreProvider>(StorageFeatureName);
			TestTable = RegisterTestTable();
		});

		// ===== Relation Type Registration =====

		Describe("Type Registration", [this]()
		{
			It("RegisterRelationType returns valid handle", [this]()
			{
				RelationTypeHandle Handle = RegisterSimpleRelation(TEXT("TestRel_Register"));
				TestTrue("Handle is valid", TedsInterface->IsValidRelationType(Handle));
			});

			It("FindRelationType returns registered type", [this]()
			{
				const FName RelName = TEXT("TestRel_Find");
				RegisterSimpleRelation(RelName);
				RelationTypeHandle Found = TedsInterface->FindRelationType(RelName);
				TestTrue("Found is valid", TedsInterface->IsValidRelationType(Found));
			});

			It("FindRelationType returns invalid for unknown name", [this]()
			{
				RelationTypeHandle Found = TedsInterface->FindRelationType(TEXT("NonExistentRelation_12345"));
				TestEqual("Not found", Found, InvalidRelationTypeHandle);
			});

			It("GetRelationTypeTraits returns correct traits", [this]()
			{
				FRelationRegistrationParams Params;
				Params.Name = TEXT("TestRel_Traits");
				Params.Traits.HierarchyMode = EHierarchyMode::IntervalEncoded;
				Params.Traits.Object.bExclusive = true;
				Params.Traits.Object.DestructionPolicy = FTedsRelationRoleTraits::EDestructionPolicy::CleanUp;
				RelationTypeHandle Handle = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Handle);

				const FTedsRelationTraits* Traits = TedsInterface->GetRelationTypeTraits(Handle);
				TestNotNull("Traits exist", Traits);
				if (Traits)
				{
					TestEqual("HierarchyMode is Versioned", Traits->HierarchyMode, EHierarchyMode::IntervalEncoded);
					TestTrue("Object is exclusive", Traits->Object.bExclusive);
				}
			});

			It("ListRelationTypes includes registered types", [this]()
			{
				const FName RelName = TEXT("TestRel_List");
				RelationTypeHandle Handle = RegisterSimpleRelation(RelName);

				bool bFound = false;
				TedsInterface->ListRelationTypes([&](RelationTypeHandle ListedHandle, const FName& ListedName)
				{
					if (ListedName == RelName)
					{
						bFound = true;
						TestEqual("Handle matches", ListedHandle, Handle);
					}
				});
				TestTrue("Type found in list", bFound);
			});

			It("Duplicate registration returns same handle", [this]()
			{
				const FName RelName = TEXT("TestRel_Duplicate");
				RelationTypeHandle First = RegisterSimpleRelation(RelName);
				RelationTypeHandle Second = RegisterSimpleRelation(RelName);
				TestEqual("Same handle returned", First, Second);
			});
		});

		// ===== Basic Relation CRUD =====

		Describe("Relation CRUD", [this]()
		{
			It("CreateRelation returns valid row", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_Create"));
				RowHandle A = CreateTestRow();
				RowHandle B = CreateTestRow();

				RowHandle RelRow = TedsInterface->CreateRelation(Type, A, B);
				TestNotEqual("Relation row is valid", RelRow, InvalidRowHandle);
			});

			It("HasRelation returns true after creation", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_Has"));
				RowHandle A = CreateTestRow();
				RowHandle B = CreateTestRow();

				TedsInterface->CreateRelation(Type, A, B);
				TestTrue("Relation exists", TedsInterface->HasRelation(Type, A, B));
			});

			It("HasRelation returns false for non-existent relation", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_HasNot"));
				RowHandle A = CreateTestRow();
				RowHandle B = CreateTestRow();

				TestFalse("No relation yet", TedsInterface->HasRelation(Type, A, B));
			});

			It("HasRelation is directional", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_Directional"));
				RowHandle A = CreateTestRow();
				RowHandle B = CreateTestRow();

				TedsInterface->CreateRelation(Type, A, B);
				TestTrue("A->B exists", TedsInterface->HasRelation(Type, A, B));
				TestFalse("B->A does not exist", TedsInterface->HasRelation(Type, B, A));
			});

			It("DestroyRelation removes the relation", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_Destroy"));
				RowHandle A = CreateTestRow();
				RowHandle B = CreateTestRow();

				TedsInterface->CreateRelation(Type, A, B);
				bool bDestroyed = TedsInterface->DestroyRelation(Type, A, B);
				TestTrue("Destroy returned true", bDestroyed);
				TestFalse("Relation no longer exists", TedsInterface->HasRelation(Type, A, B));
			});

			It("DestroyRelation returns false for non-existent", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_DestroyNone"));
				RowHandle A = CreateTestRow();
				RowHandle B = CreateTestRow();

				bool bDestroyed = TedsInterface->DestroyRelation(Type, A, B);
				TestFalse("Nothing to destroy", bDestroyed);
			});
		});

		// ===== Subject/Object Queries =====

		Describe("Subject and Object Queries", [this]()
		{
			It("GetRelationObjects returns objects for a subject", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_GetObj"));
				RowHandle Subject = CreateTestRow();
				RowHandle Object1 = CreateTestRow();
				RowHandle Object2 = CreateTestRow();

				TedsInterface->CreateRelation(Type, Subject, Object1);
				TedsInterface->CreateRelation(Type, Subject, Object2);

				TArray<RowHandle> Objects;
				TedsInterface->GetRelationObjects(Type, Subject, Objects);
				TestEqual("Two objects", Objects.Num(), 2);
				TestTrue("Contains Object1", Objects.Contains(Object1));
				TestTrue("Contains Object2", Objects.Contains(Object2));
			});

			It("GetRelationSubjects returns subjects for an object", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_GetSubj"));
				RowHandle Subject1 = CreateTestRow();
				RowHandle Subject2 = CreateTestRow();
				RowHandle Object = CreateTestRow();

				TedsInterface->CreateRelation(Type, Subject1, Object);
				TedsInterface->CreateRelation(Type, Subject2, Object);

				TArray<RowHandle> Subjects;
				TedsInterface->GetRelationSubjects(Type, Object, Subjects);
				TestEqual("Two subjects", Subjects.Num(), 2);
				TestTrue("Contains Subject1", Subjects.Contains(Subject1));
				TestTrue("Contains Subject2", Subjects.Contains(Subject2));
			});

			It("GetRelationObjects returns empty for row with no relations", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_NoObj"));
				RowHandle Row = CreateTestRow();

				TArray<RowHandle> Objects;
				TedsInterface->GetRelationObjects(Type, Row, Objects);
				TestEqual("No objects", Objects.Num(), 0);
			});

			It("Destroying a relation updates Subject/Object queries", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_DestroyUpdate"));
				RowHandle Subject = CreateTestRow();
				RowHandle Object1 = CreateTestRow();
				RowHandle Object2 = CreateTestRow();

				TedsInterface->CreateRelation(Type, Subject, Object1);
				TedsInterface->CreateRelation(Type, Subject, Object2);
				TedsInterface->DestroyRelation(Type, Subject, Object1);

				TArray<RowHandle> Objects;
				TedsInterface->GetRelationObjects(Type, Subject, Objects);
				TestEqual("One object remains", Objects.Num(), 1);
				TestTrue("Object2 remains", Objects.Contains(Object2));
			});
		});

		// ===== Exclusivity =====

		Describe("Exclusivity", [this]()
		{
			It("Exclusive Object rejects second relation with same subject", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_Exclusive"), /*bExclusiveObject=*/true);
				RowHandle Child = CreateTestRow();
				RowHandle Parent1 = CreateTestRow();
				RowHandle Parent2 = CreateTestRow();

				RowHandle Rel1 = TedsInterface->CreateRelation(Type, Child, Parent1);
				TestNotEqual("First relation created", Rel1, InvalidRowHandle);

				// Second relation with same subject should be rejected (exclusive Object means one parent per child).
				// Object exclusivity is enforced by Mass internally.
				RowHandle Rel2 = TedsInterface->CreateRelation(Type, Child, Parent2);
				TArray<RowHandle> Objects;
				TedsInterface->GetRelationObjects(Type, Child, Objects);
				TestTrue("Child has at most one parent", Objects.Num() == 1);
			});
		});

		// ===== Batch Creation =====

		Describe("Batch Operations", [this]()
		{
			It("BatchCreateRelations creates multiple relations", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_Batch"));
				RowHandle S1 = CreateTestRow();
				RowHandle S2 = CreateTestRow();
				RowHandle S3 = CreateTestRow();
				RowHandle O1 = CreateTestRow();
				RowHandle O2 = CreateTestRow();
				RowHandle O3 = CreateTestRow();

				TArray<RowHandle> Subjects = { S1, S2, S3 };
				TArray<RowHandle> Objects = { O1, O2, O3 };
				TArray<RowHandle> OutRelationRows;

				TedsInterface->BatchCreateRelations(Type, Subjects, Objects, &OutRelationRows);

				TestEqual("Three relation rows created", OutRelationRows.Num(), 3);
				TestTrue("S1->O1 exists", TedsInterface->HasRelation(Type, S1, O1));
				TestTrue("S2->O2 exists", TedsInterface->HasRelation(Type, S2, O2));
				TestTrue("S3->O3 exists", TedsInterface->HasRelation(Type, S3, O3));
			});

		});

		// ===== Multiple Relation Types =====

		Describe("Multiple Relation Types", [this]()
		{
			It("Same rows can participate in different relation types", [this]()
			{
				RelationTypeHandle TypeA = RegisterSimpleRelation(TEXT("TestRel_MultiA"));
				RelationTypeHandle TypeB = RegisterSimpleRelation(TEXT("TestRel_MultiB"));
				RowHandle Row1 = CreateTestRow();
				RowHandle Row2 = CreateTestRow();

				TedsInterface->CreateRelation(TypeA, Row1, Row2);
				TedsInterface->CreateRelation(TypeB, Row2, Row1);

				TestTrue("TypeA: Row1->Row2", TedsInterface->HasRelation(TypeA, Row1, Row2));
				TestFalse("TypeA: Row2->Row1 not present", TedsInterface->HasRelation(TypeA, Row2, Row1));
				TestTrue("TypeB: Row2->Row1", TedsInterface->HasRelation(TypeB, Row2, Row1));
				TestFalse("TypeB: Row1->Row2 not present", TedsInterface->HasRelation(TypeB, Row1, Row2));
			});

			It("Destroying one type doesn't affect other types", [this]()
			{
				RelationTypeHandle TypeA = RegisterSimpleRelation(TEXT("TestRel_IsoA"));
				RelationTypeHandle TypeB = RegisterSimpleRelation(TEXT("TestRel_IsoB"));
				RowHandle A = CreateTestRow();
				RowHandle B = CreateTestRow();

				TedsInterface->CreateRelation(TypeA, A, B);
				TedsInterface->CreateRelation(TypeB, A, B);

				TedsInterface->DestroyRelation(TypeA, A, B);
				TestFalse("TypeA destroyed", TedsInterface->HasRelation(TypeA, A, B));
				TestTrue("TypeB still exists", TedsInterface->HasRelation(TypeB, A, B));
			});
		});

		// ===== Destruction Policies =====

		Describe("Destruction Policies", [this]()
		{
			It("CleanUp: destroying Subject leaves Object alive", [this]()
			{
				// CleanUp is the default — only the relation row is removed
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_CleanupSubj"));
				RowHandle Subject = CreateTestRow();
				RowHandle Object = CreateTestRow();

				TedsInterface->CreateRelation(Type, Subject, Object);
				TedsInterface->RemoveRow(Subject);
				Rows.Remove(Subject);

				TestTrue("Object survives", TedsInterface->IsRowAssigned(Object));
				TestFalse("Relation is gone", TedsInterface->HasRelation(Type, Subject, Object));
			});

			It("CleanUp: destroying Object leaves Subject alive", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_CleanupObj"));
				RowHandle Subject = CreateTestRow();
				RowHandle Object = CreateTestRow();

				TedsInterface->CreateRelation(Type, Subject, Object);
				TedsInterface->RemoveRow(Object);
				Rows.Remove(Object);

				TestTrue("Subject survives", TedsInterface->IsRowAssigned(Subject));
				TestFalse("Relation is gone", TedsInterface->HasRelation(Type, Subject, Object));
			});

			It("Cascade on Object: relation is removed when Object is destroyed", [this]()
			{
				// Cascade destruction of the OTHER participant is deferred (processed next frame).
				// In this synchronous test we verify the relation is cleaned up and the cascade
				// policy is correctly configured.
				// TODO: verify cascaded participant (Subject) is destroyed after frame tick when test harness supports it.
				FRelationRegistrationParams Params;
				Params.Name = TEXT("TestRel_CascadeObj");
				Params.Traits.Object.DestructionPolicy = FTedsRelationRoleTraits::EDestructionPolicy::Cascade;
				RelationTypeHandle Type = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Type);

				RowHandle Subject = CreateTestRow();
				RowHandle Object = CreateTestRow();

				TedsInterface->CreateRelation(Type, Subject, Object);
				TestTrue("Relation exists before destroy", TedsInterface->HasRelation(Type, Subject, Object));

				TedsInterface->RemoveRow(Object);
				Rows.Remove(Object);

				// Relation is removed immediately
				TestFalse("Relation is gone", TedsInterface->HasRelation(Type, Subject, Object));

				// Verify the cascade policy was configured correctly
				const FTedsRelationTraits* Traits = TedsInterface->GetRelationTypeTraits(Type);
				TestNotNull("Traits exist", Traits);
				if (Traits)
				{
					TestEqual("Object policy is Cascade",
						static_cast<uint8>(Traits->Object.DestructionPolicy),
						static_cast<uint8>(FTedsRelationRoleTraits::EDestructionPolicy::Cascade));
				}
			});

			It("Cascade on Subject: relation is removed when Subject is destroyed", [this]()
			{
				// TODO: verify cascaded participant (Object) is destroyed after frame tick when test harness supports it.
				FRelationRegistrationParams Params;
				Params.Name = TEXT("TestRel_CascadeSubj");
				Params.Traits.Subject.DestructionPolicy = FTedsRelationRoleTraits::EDestructionPolicy::Cascade;
				RelationTypeHandle Type = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Type);

				RowHandle Subject = CreateTestRow();
				RowHandle Object = CreateTestRow();

				TedsInterface->CreateRelation(Type, Subject, Object);
				TedsInterface->RemoveRow(Subject);
				Rows.Remove(Subject);

				TestFalse("Relation is gone", TedsInterface->HasRelation(Type, Subject, Object));

				const FTedsRelationTraits* Traits = TedsInterface->GetRelationTypeTraits(Type);
				TestNotNull("Traits exist", Traits);
				if (Traits)
				{
					TestEqual("Subject policy is Cascade",
						static_cast<uint8>(Traits->Subject.DestructionPolicy),
						static_cast<uint8>(FTedsRelationRoleTraits::EDestructionPolicy::Cascade));
				}
			});

			It("Row in multiple relation types: each policy acts independently", [this]()
			{
				// Row participates in two relation types with different policies.
				// Destroying the Object of a CleanUp relation should NOT affect the
				// other relation.
				RelationTypeHandle CleanUpType = RegisterSimpleRelation(TEXT("TestRel_MultiPolicy_CU"));
				RelationTypeHandle OtherType = RegisterSimpleRelation(TEXT("TestRel_MultiPolicy_Other"));

				RowHandle Row = CreateTestRow();
				RowHandle CleanUpTarget = CreateTestRow();
				RowHandle OtherTarget = CreateTestRow();

				TedsInterface->CreateRelation(CleanUpType, Row, CleanUpTarget);
				TedsInterface->CreateRelation(OtherType, Row, OtherTarget);

				// Destroy CleanUpTarget — Row should survive, OtherType relation unaffected
				TedsInterface->RemoveRow(CleanUpTarget);
				Rows.Remove(CleanUpTarget);

				TestTrue("Row survives", TedsInterface->IsRowAssigned(Row));
				TestFalse("CleanUp relation gone", TedsInterface->HasRelation(CleanUpType, Row, CleanUpTarget));
				TestTrue("Other relation still exists", TedsInterface->HasRelation(OtherType, Row, OtherTarget));
			});

			It("Row in multiple relations of same type: destroying one Object leaves others", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_MultiSame"));
				RowHandle Subject = CreateTestRow();
				RowHandle Object1 = CreateTestRow();
				RowHandle Object2 = CreateTestRow();
				RowHandle Object3 = CreateTestRow();

				TedsInterface->CreateRelation(Type, Subject, Object1);
				TedsInterface->CreateRelation(Type, Subject, Object2);
				TedsInterface->CreateRelation(Type, Subject, Object3);

				// Destroy one object — Subject survives, other relations unaffected
				TedsInterface->RemoveRow(Object2);
				Rows.Remove(Object2);

				TestTrue("Subject survives", TedsInterface->IsRowAssigned(Subject));
				TestFalse("Relation to Object2 is gone", TedsInterface->HasRelation(Type, Subject, Object2));
				TestTrue("Relation to Object1 still exists", TedsInterface->HasRelation(Type, Subject, Object1));
				TestTrue("Relation to Object3 still exists", TedsInterface->HasRelation(Type, Subject, Object3));
			});

			It("DestroyRelation destroys a relation whose object row was removed under the Orphan policy", [this]()
			{
				FRelationRegistrationParams Params;
				Params.Name = TEXT("TestRel_OrphanDestroy");
				Params.Traits.Object.DestructionPolicy = FTedsRelationRoleTraits::EDestructionPolicy::Orphan;
				RelationTypeHandle Type = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Type);

				RowHandle Subject = CreateTestRow();
				RowHandle Object = CreateTestRow();
				const RowHandle RelationRow = TedsInterface->CreateRelation(Type, Subject, Object);
				TedsInterface->RemoveRow(Object);
				Rows.Remove(Object);

				TestTrue("The orphaned relation is destroyed", TedsInterface->DestroyRelation(Type, Subject, Object));
				TestFalse("Its relation row is gone", TedsInterface->IsRowAssigned(RelationRow));
			});

			It("A row that takes the place of an orphaned object row isn't found as its object and can be paired", [this]()
			{
				FRelationRegistrationParams Params;
				Params.Name = TEXT("TestRel_OrphanReused");
				Params.Traits.Object.DestructionPolicy = FTedsRelationRoleTraits::EDestructionPolicy::Orphan;
				RelationTypeHandle Type = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Type);

				RowHandle Subject = CreateTestRow();
				RowHandle Object = CreateTestRow();
				const RowHandle OrphanRow = TedsInterface->CreateRelation(Type, Subject, Object);
				TedsInterface->RemoveRow(Object);
				Rows.Remove(Object);
				// The low half of a row handle is its slot, which the next row takes.
				RowHandle Reused = CreateTestRow();
				TestEqual("The new row takes the removed row's slot", static_cast<uint32>(Reused.AsNumber()), static_cast<uint32>(Object.AsNumber()));

				TestEqual("The new row isn't found as the object", TedsInterface->FindRelation(Type, Subject, Reused), InvalidRowHandle);
				TedsInterface->ChangeColumns(Subject).AddZeroed(Queries::TRelation<Queries::ERelationMatch::SubjectOf>(Type, Reused)).Commit();
				const RowHandle NewRow = TedsInterface->FindRelation(Type, Subject, Reused);
				TestTrue("The pair with the new row is created", NewRow != InvalidRowHandle && NewRow != OrphanRow);
				TestTrue("The orphaned relation row is kept", TedsInterface->IsRowAssigned(OrphanRow));
			});

			It("Leaving every relation of a row also leaves the ones whose other row was removed under the Orphan policy", [this]()
			{
				FRelationRegistrationParams Params;
				Params.Name = TEXT("TestRel_OrphanLeaveAll");
				Params.Traits.Subject.DestructionPolicy = FTedsRelationRoleTraits::EDestructionPolicy::Orphan;
				Params.Traits.Object.DestructionPolicy = FTedsRelationRoleTraits::EDestructionPolicy::Orphan;
				RelationTypeHandle Type = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Type);

				RowHandle Row = CreateTestRow();
				RowHandle RemovedObject = CreateTestRow();
				RowHandle RemovedSubject = CreateTestRow();
				const RowHandle AsSubject = TedsInterface->CreateRelation(Type, Row, RemovedObject);
				const RowHandle AsObject = TedsInterface->CreateRelation(Type, RemovedSubject, Row);
				TestTrue("The relation row with the object is created", AsSubject != InvalidRowHandle);
				TestTrue("The relation row with the subject is created", AsObject != InvalidRowHandle);
				TedsInterface->RemoveRow(RemovedObject);
				Rows.Remove(RemovedObject);
				TedsInterface->RemoveRow(RemovedSubject);
				Rows.Remove(RemovedSubject);
				TestTrue("The relation row whose object was removed is orphaned", TedsInterface->IsRowAssigned(AsSubject));
				TestTrue("The relation row whose subject was removed is orphaned", TedsInterface->IsRowAssigned(AsObject));

				TedsInterface->ChangeColumns(Row).Remove(Queries::TRelation(Type)).Commit();
				TestFalse("The relation row whose object was removed is gone", TedsInterface->IsRowAssigned(AsSubject));
				TestFalse("The relation row whose subject was removed is gone", TedsInterface->IsRowAssigned(AsObject));
			});

			It("Cascade does not affect unrelated rows", [this]()
			{
				FRelationRegistrationParams Params;
				Params.Name = TEXT("TestRel_CascadeIso");
				Params.Traits.Object.DestructionPolicy = FTedsRelationRoleTraits::EDestructionPolicy::Cascade;
				RelationTypeHandle Type = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Type);

				RowHandle Subject = CreateTestRow();
				RowHandle Object = CreateTestRow();
				RowHandle Bystander = CreateTestRow();

				TedsInterface->CreateRelation(Type, Subject, Object);
				TedsInterface->RemoveRow(Object);
				Rows.Remove(Object);

				TestTrue("Bystander survives", TedsInterface->IsRowAssigned(Bystander));
			});
		});

		// ===== Relations in table composition =====

		Describe("Relations in table composition", [this]()
		{
			// Tables and relation types can't be unregistered, so each test registers its own under a unique name.
			auto MakeUniqueName = [this](const TCHAR* BaseName)
			{
				return FName(*FString::Printf(TEXT("%s_%d"), BaseName, ++UniqueNameCounter));
			};

			auto RegisterRelation = [this](const FName& Name, FTedsRelationRoleTraits::EDestructionPolicy Policy)
			{
				FRelationRegistrationParams Params;
				Params.Name = Name;
				Params.Traits.Subject.DestructionPolicy = Policy;
				Params.Traits.Object.DestructionPolicy = Policy;
				const RelationTypeHandle Handle = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Handle);
				return Handle;
			};

			auto CreateRowInTable = [this](TableHandle Table)
			{
				const RowHandle Row = TedsInterface->AddRow(Table);
				Rows.Add(Row);
				return Row;
			};

			It("Rows don't move when joining a relation listed by handle", [this, MakeUniqueName, RegisterRelation, CreateRowInTable]()
			{
				const RelationTypeHandle Type = RegisterRelation(
					MakeUniqueName(TEXT("TestRel_CompositionHandle")), FTedsRelationRoleTraits::EDestructionPolicy::CleanUp);
				const TableHandle Table = TedsInterface->RegisterTable<FTestColumnB>(
					MakeUniqueName(TEXT("TestTable_CompositionHandle")), { Queries::TRelation(Type) });
				const RowHandle Subject = CreateRowInTable(Table);
				const RowHandle Object = CreateRowInTable(Table);

				TedsInterface->CreateRelation(Type, Subject, Object);

				// A row that gains a column moves to a variant, which has its own table handle.
				TestEqual("Subject stays in its table", TedsInterface->FindTable(Subject), Table);
				TestEqual("Object stays in its table", TedsInterface->FindTable(Object), Table);
				TestTrue("Relation exists", TedsInterface->HasRelation(Type, Subject, Object));
			});

			It("Rows don't move when joining a relation listed by name", [this, MakeUniqueName, RegisterRelation, CreateRowInTable]()
			{
				const FName RelationName = MakeUniqueName(TEXT("TestRel_CompositionName"));
				const RelationTypeHandle Type = RegisterRelation(RelationName, FTedsRelationRoleTraits::EDestructionPolicy::CleanUp);
				const TableHandle Table = TedsInterface->RegisterTable<FTestColumnB>(
					MakeUniqueName(TEXT("TestTable_CompositionName")), { Queries::TRelation(RelationName) });
				const RowHandle Subject = CreateRowInTable(Table);
				const RowHandle Object = CreateRowInTable(Table);

				TedsInterface->CreateRelation(Type, Subject, Object);

				TestEqual("Subject stays in its table", TedsInterface->FindTable(Subject), Table);
				TestEqual("Object stays in its table", TedsInterface->FindTable(Object), Table);
			});

			It("Rows don't move when joining a relation listed by compile-time name",
				[this, MakeUniqueName, RegisterRelation, CreateRowInTable]()
			{
				// Registering an existing name returns the existing type, so a fixed name is safe across runs.
				const RelationTypeHandle Type = RegisterRelation(
					FName("TestRel_CompositionVariant"), FTedsRelationRoleTraits::EDestructionPolicy::CleanUp);
				const TableHandle Table = TedsInterface->RegisterTable<
					FTestColumnB, Queries::TRelation<Queries::ERelationMatch::IsIn, "TestRel_CompositionVariant">>(
					MakeUniqueName(TEXT("TestTable_CompositionVariant")));
				const RowHandle Subject = CreateRowInTable(Table);
				const RowHandle Object = CreateRowInTable(Table);

				TedsInterface->CreateRelation(Type, Subject, Object);

				TestEqual("Subject stays in its table", TedsInterface->FindTable(Subject), Table);
				TestEqual("Object stays in its table", TedsInterface->FindTable(Object), Table);
			});

			It("Compile-time and runtime relations mix with columns and options",
				[this, MakeUniqueName, RegisterRelation, CreateRowInTable]()
			{
				const RelationTypeHandle CompileTimeType = RegisterRelation(
					FName("TestRel_CompositionMixed"), FTedsRelationRoleTraits::EDestructionPolicy::CleanUp);
				const RelationTypeHandle RuntimeType = RegisterRelation(
					MakeUniqueName(TEXT("TestRel_CompositionMixedRuntime")), FTedsRelationRoleTraits::EDestructionPolicy::CleanUp);
				const TableHandle SourceTable =
					TedsInterface->RegisterTable<FTestColumnB>(MakeUniqueName(TEXT("TestTable_CompositionMixedSource")));
				const TableHandle Table = TedsInterface->RegisterTable<
					Queries::TRelation<Queries::ERelationMatch::IsIn, "TestRel_CompositionMixed">, FTestColumnA>(
					MakeUniqueName(TEXT("TestTable_CompositionMixed")), { Queries::TRelation(RuntimeType) },
					FTableRegistrationOptions{ .SourceTable = SourceTable });
				const RowHandle Subject = CreateRowInTable(Table);
				const RowHandle Object = CreateRowInTable(Table);

				TestTrue("Row has the listed column", TedsInterface->HasColumns<FTestColumnA>(Subject));
				TestTrue("Row has the source table's column", TedsInterface->HasColumns<FTestColumnB>(Subject));

				TedsInterface->CreateRelation(CompileTimeType, Subject, Object);
				TedsInterface->CreateRelation(RuntimeType, Subject, Object);

				TestEqual("Subject stays in its table", TedsInterface->FindTable(Subject), Table);
				TestEqual("Object stays in its table", TedsInterface->FindTable(Object), Table);
			});

			It("Row in a table without the relation moves when it joins", [this, MakeUniqueName, RegisterRelation]()
			{
				// Control for the tests above, showing FindTable does notice the move that listing the relation avoids.
				const RelationTypeHandle Type = RegisterRelation(
					MakeUniqueName(TEXT("TestRel_CompositionControl")), FTedsRelationRoleTraits::EDestructionPolicy::CleanUp);
				const RowHandle Subject = CreateTestRow();
				const RowHandle Object = CreateTestRow();

				TedsInterface->CreateRelation(Type, Subject, Object);

				TestNotEqual("Subject moved to a variant", TedsInterface->FindTable(Subject), TestTable);
				TestNotEqual("Object moved to a variant", TedsInterface->FindTable(Object), TestTable);
			});

			It("Columns, options and relations combine", [this, MakeUniqueName, RegisterRelation, CreateRowInTable]()
			{
				const RelationTypeHandle Type = RegisterRelation(
					MakeUniqueName(TEXT("TestRel_CompositionOptions")), FTedsRelationRoleTraits::EDestructionPolicy::CleanUp);
				const TableHandle SourceTable =
					TedsInterface->RegisterTable<FTestColumnB>(MakeUniqueName(TEXT("TestTable_CompositionSource")));
				const TableHandle Table = TedsInterface->RegisterTable<FTestColumnA>(MakeUniqueName(TEXT("TestTable_CompositionOptions")),
					{ Queries::TRelation(Type) }, FTableRegistrationOptions{ .SourceTable = SourceTable });
				const RowHandle Subject = CreateRowInTable(Table);
				const RowHandle Object = CreateRowInTable(Table);

				TestTrue("Row has the listed column", TedsInterface->HasColumns<FTestColumnA>(Subject));
				TestTrue("Row has the source table's column", TedsInterface->HasColumns<FTestColumnB>(Subject));

				TedsInterface->CreateRelation(Type, Subject, Object);

				TestEqual("Subject stays in its table", TedsInterface->FindTable(Subject), Table);
				TestEqual("Object stays in its table", TedsInterface->FindTable(Object), Table);
			});

			It("Derivative table keeps the relations of its source", [this, MakeUniqueName, RegisterRelation, CreateRowInTable]()
			{
				const RelationTypeHandle Type = RegisterRelation(
					MakeUniqueName(TEXT("TestRel_CompositionDerivative")), FTedsRelationRoleTraits::EDestructionPolicy::CleanUp);
				const TableHandle SourceTable = TedsInterface->RegisterTable<FTestColumnB>(
					MakeUniqueName(TEXT("TestTable_CompositionDerivativeSource")), { Queries::TRelation(Type) });
				const TableHandle DerivativeTable = TedsInterface->RegisterTable<FTestColumnA>(
					MakeUniqueName(TEXT("TestTable_CompositionDerivative")), FTableRegistrationOptions{ .SourceTable = SourceTable });
				const RowHandle Subject = CreateRowInTable(DerivativeTable);
				const RowHandle Object = CreateRowInTable(DerivativeTable);

				TedsInterface->CreateRelation(Type, Subject, Object);

				TestEqual("Subject stays in the derivative table", TedsInterface->FindTable(Subject), DerivativeTable);
				TestEqual("Object stays in the derivative table", TedsInterface->FindTable(Object), DerivativeTable);
			});

			It("Row that never joined reads as having no relation", [this, MakeUniqueName, RegisterRelation, CreateRowInTable]()
			{
				const RelationTypeHandle Type = RegisterRelation(
					MakeUniqueName(TEXT("TestRel_CompositionNeverJoined")), FTedsRelationRoleTraits::EDestructionPolicy::CleanUp);
				const TableHandle Table = TedsInterface->RegisterTable<FTestColumnB>(
					MakeUniqueName(TEXT("TestTable_CompositionNeverJoined")), { Queries::TRelation(Type) });
				const RowHandle Row = CreateRowInTable(Table);
				const RowHandle Other = CreateRowInTable(Table);

				TestFalse("No subjects", TedsInterface->HasRelationSubjects(Type, Row));
				TestFalse("No object", TedsInterface->HasRelationObject(Type, Row));
				TestFalse("No relation as subject", TedsInterface->HasRelation(Type, Row, Other));
				TestFalse("No relation as object", TedsInterface->HasRelation(Type, Other, Row));
			});

			It("CleanUp: removing a row that never joined is safe", [this, MakeUniqueName, RegisterRelation, CreateRowInTable]()
			{
				const RelationTypeHandle Type = RegisterRelation(
					MakeUniqueName(TEXT("TestRel_CompositionCleanUp")), FTedsRelationRoleTraits::EDestructionPolicy::CleanUp);
				const TableHandle Table = TedsInterface->RegisterTable<FTestColumnB>(
					MakeUniqueName(TEXT("TestTable_CompositionCleanUp")), { Queries::TRelation(Type) });
				const RowHandle Subject = CreateRowInTable(Table);
				const RowHandle Object = CreateRowInTable(Table);
				const RowHandle NeverJoined = CreateRowInTable(Table);

				// The destruction observers for a relation type only exist once it has an instance.
				TedsInterface->CreateRelation(Type, Subject, Object);

				TedsInterface->RemoveRow(NeverJoined);
				Rows.Remove(NeverJoined);

				TestFalse("Row is removed", TedsInterface->IsRowAssigned(NeverJoined));
				TestTrue("Relation between the other rows is untouched", TedsInterface->HasRelation(Type, Subject, Object));
			});

			It("Cascade: removing a row that never joined is safe", [this, MakeUniqueName, RegisterRelation, CreateRowInTable]()
			{
				const RelationTypeHandle Type = RegisterRelation(
					MakeUniqueName(TEXT("TestRel_CompositionCascade")), FTedsRelationRoleTraits::EDestructionPolicy::Cascade);
				const TableHandle Table = TedsInterface->RegisterTable<FTestColumnB>(
					MakeUniqueName(TEXT("TestTable_CompositionCascade")), { Queries::TRelation(Type) });
				const RowHandle Subject = CreateRowInTable(Table);
				const RowHandle Object = CreateRowInTable(Table);
				const RowHandle NeverJoined = CreateRowInTable(Table);

				TedsInterface->CreateRelation(Type, Subject, Object);

				TedsInterface->RemoveRow(NeverJoined);
				Rows.Remove(NeverJoined);

				TestFalse("Row is removed", TedsInterface->IsRowAssigned(NeverJoined));
				TestTrue("Subject survives", TedsInterface->IsRowAssigned(Subject));
				TestTrue("Object survives", TedsInterface->IsRowAssigned(Object));
				TestTrue("Relation between the other rows is untouched", TedsInterface->HasRelation(Type, Subject, Object));
			});

			It("CleanUp: removing a related row removes the relation", [this, MakeUniqueName, RegisterRelation, CreateRowInTable]()
			{
				const RelationTypeHandle Type = RegisterRelation(
					MakeUniqueName(TEXT("TestRel_CompositionCleanUpRelated")), FTedsRelationRoleTraits::EDestructionPolicy::CleanUp);
				const TableHandle Table = TedsInterface->RegisterTable<FTestColumnB>(
					MakeUniqueName(TEXT("TestTable_CompositionCleanUpRelated")), { Queries::TRelation(Type) });
				const RowHandle Subject = CreateRowInTable(Table);
				const RowHandle Object = CreateRowInTable(Table);

				TedsInterface->CreateRelation(Type, Subject, Object);
				TedsInterface->RemoveRow(Subject);
				Rows.Remove(Subject);

				TestTrue("Object survives", TedsInterface->IsRowAssigned(Object));
				TestFalse("Relation is removed", TedsInterface->HasRelation(Type, Subject, Object));
			});

			// These tests are primarily compile-time checks. The RegisterTable overloads that accept relations are templates, so a
			// supported way of calling them only gets compiled when something calls it. Each test calls one form, so a change that
			// breaks code that's expected to work fails to build here. The runtime checks only confirm the relations were applied.
			Describe("Registration forms", [this, MakeUniqueName, RegisterRelation, CreateRowInTable]()
			{
				// Compile-time names can't be made unique per run. That's fine, registering an existing name returns the existing type.
				using FFormsRelationA = Queries::TRelation<Queries::ERelationMatch::IsIn, "TestRel_FormsA">;
				using FFormsRelationB = Queries::TRelation<Queries::ERelationMatch::IsIn, "TestRel_FormsB">;

				auto RegisterCompileTimeRelations = [RegisterRelation]()
				{
					return TArray<RelationTypeHandle>
					{
						RegisterRelation(FName("TestRel_FormsA"), FTedsRelationRoleTraits::EDestructionPolicy::CleanUp),
						RegisterRelation(FName("TestRel_FormsB"), FTedsRelationRoleTraits::EDestructionPolicy::CleanUp)
					};
				};

				auto RegisterRuntimeRelation = [MakeUniqueName, RegisterRelation](const TCHAR* BaseName)
				{
					return RegisterRelation(MakeUniqueName(BaseName), FTedsRelationRoleTraits::EDestructionPolicy::CleanUp);
				};

				auto ExpectRowsStayWhenJoining = [this, CreateRowInTable](TableHandle Table, TConstArrayView<RelationTypeHandle> Types)
				{
					const RowHandle Subject = CreateRowInTable(Table);
					const RowHandle Object = CreateRowInTable(Table);
					for (const RelationTypeHandle Type : Types)
					{
						TedsInterface->CreateRelation(Type, Subject, Object);
						TestTrue("Relation exists", TedsInterface->HasRelation(Type, Subject, Object));
					}
					TestEqual("Subject stays in its table", TedsInterface->FindTable(Subject), Table);
					TestEqual("Object stays in its table", TedsInterface->FindTable(Object), Table);
				};

				It("One compile-time relation and nothing else",
					[this, MakeUniqueName, RegisterCompileTimeRelations, ExpectRowsStayWhenJoining]()
				{
					const TArray<RelationTypeHandle> Types = RegisterCompileTimeRelations();
					const TableHandle Table =
						TedsInterface->RegisterTable<FFormsRelationA>(MakeUniqueName(TEXT("TestTable_FormsOneRelation")));

					ExpectRowsStayWhenJoining(Table, { Types[0] });
				});

				It("Several compile-time relations and nothing else",
					[this, MakeUniqueName, RegisterCompileTimeRelations, ExpectRowsStayWhenJoining]()
				{
					const TArray<RelationTypeHandle> Types = RegisterCompileTimeRelations();
					const TableHandle Table = TedsInterface->RegisterTable<FFormsRelationA, FFormsRelationB>(
						MakeUniqueName(TEXT("TestTable_FormsRelations")));

					ExpectRowsStayWhenJoining(Table, Types);
				});

				It("Several compile-time relations interleaved with columns",
					[this, MakeUniqueName, RegisterCompileTimeRelations, ExpectRowsStayWhenJoining]()
				{
					const TArray<RelationTypeHandle> Types = RegisterCompileTimeRelations();
					const TableHandle Table = TedsInterface->RegisterTable<FFormsRelationA, FTestColumnA, FFormsRelationB, FTestColumnB>(
						MakeUniqueName(TEXT("TestTable_FormsInterleaved")));
					const RowHandle Row = TedsInterface->AddRow(Table);
					Rows.Add(Row);

					TestTrue("Row has both columns", TedsInterface->HasColumns<FTestColumnA, FTestColumnB>(Row));
					ExpectRowsStayWhenJoining(Table, Types);
				});

				It("Compile-time relations with options", [this, MakeUniqueName, RegisterCompileTimeRelations, ExpectRowsStayWhenJoining]()
				{
					const TArray<RelationTypeHandle> Types = RegisterCompileTimeRelations();
					const TableHandle SourceTable =
						TedsInterface->RegisterTable<FTestColumnB>(MakeUniqueName(TEXT("TestTable_FormsSource")));
					const TableHandle Table = TedsInterface->RegisterTable<FTestColumnA, FFormsRelationA>(
						MakeUniqueName(TEXT("TestTable_FormsOptions")), FTableRegistrationOptions{ .SourceTable = SourceTable });
					const RowHandle Row = TedsInterface->AddRow(Table);
					Rows.Add(Row);

					TestTrue("Row has the source table's column", TedsInterface->HasColumns<FTestColumnB>(Row));
					ExpectRowsStayWhenJoining(Table, { Types[0] });
				});

				It("Runtime relations and nothing else", [this, MakeUniqueName, RegisterRuntimeRelation, ExpectRowsStayWhenJoining]()
				{
					const RelationTypeHandle Type = RegisterRuntimeRelation(TEXT("TestRel_FormsRuntimeOnly"));
					const TableHandle Table = TedsInterface->RegisterTable(
						MakeUniqueName(TEXT("TestTable_FormsRuntimeOnly")), { Queries::TRelation(Type) });
					const TableHandle TableWithEmptyList = TedsInterface->RegisterTable<>(
						MakeUniqueName(TEXT("TestTable_FormsRuntimeOnlyEmptyList")), { Queries::TRelation(Type) });

					ExpectRowsStayWhenJoining(Table, { Type });
					ExpectRowsStayWhenJoining(TableWithEmptyList, { Type });
				});

				It("Several runtime relations by handle and by name", [this, MakeUniqueName, RegisterRelation, RegisterRuntimeRelation,
					ExpectRowsStayWhenJoining]()
				{
					const RelationTypeHandle ByHandle = RegisterRuntimeRelation(TEXT("TestRel_FormsByHandle"));
					const FName RelationName = MakeUniqueName(TEXT("TestRel_FormsByName"));
					const RelationTypeHandle ByName = RegisterRelation(RelationName, FTedsRelationRoleTraits::EDestructionPolicy::CleanUp);
					const TableHandle Table = TedsInterface->RegisterTable<FTestColumnB>(
						MakeUniqueName(TEXT("TestTable_FormsRuntimeMixed")),
						{ Queries::TRelation(ByHandle), Queries::TRelation(RelationName) });

					ExpectRowsStayWhenJoining(Table, { ByHandle, ByName });
				});

				It("Compile-time relations plus runtime relations",
					[this, MakeUniqueName, RegisterCompileTimeRelations, RegisterRuntimeRelation, ExpectRowsStayWhenJoining]()
				{
					const TArray<RelationTypeHandle> Types = RegisterCompileTimeRelations();
					const RelationTypeHandle Runtime = RegisterRuntimeRelation(TEXT("TestRel_FormsCompileAndRuntime"));
					const TableHandle Table = TedsInterface->RegisterTable<FFormsRelationA>(
						MakeUniqueName(TEXT("TestTable_FormsCompileAndRuntime")), { Queries::TRelation(Runtime) });

					ExpectRowsStayWhenJoining(Table, { Types[0], Runtime });
				});

				It("Columns, compile-time relations and runtime relations without options", [this, MakeUniqueName,
					RegisterCompileTimeRelations, RegisterRuntimeRelation, ExpectRowsStayWhenJoining]()
				{
					const TArray<RelationTypeHandle> Types = RegisterCompileTimeRelations();
					const RelationTypeHandle Runtime = RegisterRuntimeRelation(TEXT("TestRel_FormsAllNoOptions"));
					const TableHandle Table = TedsInterface->RegisterTable<FTestColumnB, FFormsRelationA>(
						MakeUniqueName(TEXT("TestTable_FormsAllNoOptions")), { Queries::TRelation(Runtime) });

					ExpectRowsStayWhenJoining(Table, { Types[0], Runtime });
				});

				It("Capability function with a column array", [this, MakeUniqueName, RegisterRuntimeRelation, ExpectRowsStayWhenJoining]()
				{
					const RelationTypeHandle Type = RegisterRuntimeRelation(TEXT("TestRel_FormsCapabilityColumns"));
					const UScriptStruct* Columns[] = { FTestColumnA::StaticStruct(), FTestColumnB::StaticStruct() };
					const TableHandle Table = TedsInterface->RegisterTable(TConstArrayView<const UScriptStruct*>(Columns),
						{ Queries::TRelation(Type) }, MakeUniqueName(TEXT("TestTable_FormsCapabilityColumns")),
						FTableRegistrationOptions{});
					const RowHandle Row = TedsInterface->AddRow(Table);
					Rows.Add(Row);

					TestTrue("Row has both columns", TedsInterface->HasColumns<FTestColumnA, FTestColumnB>(Row));
					ExpectRowsStayWhenJoining(Table, { Type });
				});

				It("Capability function with relations and no columns",
					[this, MakeUniqueName, RegisterRuntimeRelation, ExpectRowsStayWhenJoining]()
				{
					const RelationTypeHandle Type = RegisterRuntimeRelation(TEXT("TestRel_FormsCapabilityNoColumns"));
					const TableHandle Table = TedsInterface->RegisterTable(TConstArrayView<const UScriptStruct*>(),
						{ Queries::TRelation(Type) }, MakeUniqueName(TEXT("TestTable_FormsCapabilityNoColumns")),
						FTableRegistrationOptions{});

					ExpectRowsStayWhenJoining(Table, { Type });
				});

				It("The same relation listed more than once",
					[this, MakeUniqueName, RegisterCompileTimeRelations, ExpectRowsStayWhenJoining]()
				{
					const TArray<RelationTypeHandle> Types = RegisterCompileTimeRelations();
					const TableHandle Table = TedsInterface->RegisterTable<FFormsRelationA, FTestColumnB, FFormsRelationA>(
						MakeUniqueName(TEXT("TestTable_FormsDuplicates")),
						{ Queries::TRelation(Types[0]), Queries::TRelation(FName("TestRel_FormsA")) });

					ExpectRowsStayWhenJoining(Table, { Types[0] });
				});

				It("An unregistered relation type is left out", [this, MakeUniqueName]()
				{
					TableHandle Table = InvalidTableHandle;
					{
#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST
						AddExpectedMessage(TEXT("isn't registered"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
#endif
						UE::Mass::Test::FInProgressTestScope MassTestScope;
						Table = TedsInterface->RegisterTable<FTestColumnB>(MakeUniqueName(TEXT("TestTable_FormsUnregistered")),
							{ Queries::TRelation(MakeUniqueName(TEXT("TestRel_FormsUnregistered"))) });
					}
					const RowHandle Row = TedsInterface->AddRow(Table);
					Rows.Add(Row);

					TestNotEqual("Table is still registered", Table, InvalidTableHandle);
					TestTrue("Row has the listed column", TedsInterface->HasColumns<FTestColumnB>(Row));
				});
			});
		});

		// ===== Relations as columns in ChangeColumns =====

		Describe("Relations in ChangeColumns", [this]()
		{
			// Compile-time names can't be made unique per run. That's fine, registering an existing name returns the existing type.
			using FColumnsRelation = Queries::TRelation<Queries::ERelationMatch::IsIn, "TestRel_ChangeColumns">;
			using FSubjectOf = Queries::TRelation<Queries::ERelationMatch::SubjectOf>;
			using FObjectOf = Queries::TRelation<Queries::ERelationMatch::ObjectOf>;

			auto MakeUniqueName = [this](const TCHAR* BaseName)
			{
				return FName(*FString::Printf(TEXT("%s_%d"), BaseName, ++UniqueNameCounter));
			};

			auto RegisterRelation = [this](const FName& Name)
			{
				FRelationRegistrationParams Params;
				Params.Name = Name;
				const RelationTypeHandle Handle = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Handle);
				return Handle;
			};

			auto HasRelationColumn = [this](RowHandle Row, RelationTypeHandle Type)
			{
				const UScriptStruct* ColumnType = TedsInterface->GetRelationTag(Type);
				return ColumnType && TedsInterface->HasColumns(Row, TConstArrayView<const UScriptStruct*>(&ColumnType, 1));
			};

			// Registers a table of its own, so a processor can pick out the test's rows without matching rows of other tests.
			auto CreateRowsInOwnTable = [this, MakeUniqueName](int32 Count, const TCHAR* TableName)
			{
				const TableHandle Table = TedsInterface->RegisterTable<FTestColumnB, FTestTagColumnC>(MakeUniqueName(TableName));
				TArray<RowHandle> NewRows;
				for (int32 Index = 0; Index < Count; ++Index)
				{
					NewRows.Add(TedsInterface->AddRow(Table));
				}
				Rows.Append(NewRows);
				return NewRows;
			};

			// Calls Callback from a processor with each batch of rows from RowsToChange, giving every row to it once. Rows that take part
			// in different relations are in different tables, so they can arrive in separate batches.
			auto RunInProcessor = [this](const TCHAR* Name, const TArray<RowHandle>& RowsToChange,
				TFunction<void(IQueryContext&, FRowHandleArrayView)> Callback)
			{
				TSet<RowHandle> Done;
				const QueryHandle Query = TedsInterface->RegisterQuery(
					Queries::Select(Name,
						Queries::FProcessor(EQueryTickPhase::DuringPhysics, TedsInterface->GetQueryTickGroupName(EQueryTickGroups::Update)),
						[&RowsToChange, &Callback, &Done](IQueryContext& Context)
						{
							TArray<RowHandle> Matched;
							for (RowHandle Row : Context.GetRowHandles())
							{
								if (RowsToChange.Contains(Row) && !Done.Contains(Row))
								{
									Matched.Add(Row);
									Done.Add(Row);
								}
							}
							if (!Matched.IsEmpty())
							{
								Callback(Context, FRowHandleArrayView(Matched, FRowHandleArrayView::EFlags::None));
							}
						})
					.Where()
						.All<FTestTagColumnC>()
					.Compile());
				FTickableEditorObject::TickObjects(-1.f);
				TedsInterface->UnregisterQuery(Query);
				TestEqual("Processor ran on every row", Done.Num(), RowsToChange.Num());
			};

			It("AddZeroed with a compile-time relation moves the rows once so joining leaves them in place",
				[this, RegisterRelation, HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterRelation(FName("TestRel_ChangeColumns"));
				const RowHandle Subject = CreateTestRow();
				const RowHandle Object = CreateTestRow();

				TedsInterface->ChangeColumns(Subject).AddZeroed<FTestColumnA, FColumnsRelation>().Commit();
				TedsInterface->ChangeColumns(Object).AddZeroed<FColumnsRelation>().Commit();
				const TableHandle SubjectTable = TedsInterface->FindTable(Subject);
				const TableHandle ObjectTable = TedsInterface->FindTable(Object);

				TestNotEqual("Subject moved to a table with the relation column", SubjectTable, TestTable);
				TestNotEqual("Object moved to a table with the relation column", ObjectTable, TestTable);
				TestNotEqual("Subject's table is known", SubjectTable, InvalidTableHandle);
				TestNotEqual("Object's table is known", ObjectTable, InvalidTableHandle);
				TestTrue("Subject has the relation column", HasRelationColumn(Subject, Type));
				TestTrue("Object has the relation column", HasRelationColumn(Object, Type));
				TestTrue("Subject has the column added with it", TedsInterface->HasColumns<FTestColumnA>(Subject));
				TestFalse("Having the column isn't taking part", TedsInterface->HasRelationObject(Type, Subject));

				TedsInterface->ChangeColumns(Subject).AddZeroed(FSubjectOf(Type, Object)).Commit();

				TestTrue("Relation exists", TedsInterface->HasRelation(Type, Subject, Object));
				TestEqual("Subject stays in its table", TedsInterface->FindTable(Subject), SubjectTable);
				TestEqual("Object stays in its table", TedsInterface->FindTable(Object), ObjectTable);
			});

			It("AddZeroed with a relation by handle and by name", [this, MakeUniqueName, RegisterRelation, HasRelationColumn]()
			{
				const FName Name = MakeUniqueName(TEXT("TestRel_ColumnsRuntime"));
				const RelationTypeHandle Type = RegisterRelation(Name);
				const RowHandle ByHandle = CreateTestRow();
				const RowHandle ByName = CreateTestRow();

				TedsInterface->ChangeColumns(ByHandle).AddZeroed(Queries::TRelation(Type)).Commit();
				TedsInterface->ChangeColumns(ByName).AddZeroed(Queries::TRelation(Name)).AddZeroed<FTestColumnA>().Commit();

				TestTrue("Row added by handle has the column", HasRelationColumn(ByHandle, Type));
				TestTrue("Row added by name has the column", HasRelationColumn(ByName, Type));
				TestTrue("Row added by name has the other column", TedsInterface->HasColumns<FTestColumnA>(ByName));
			});

			It("AddZeroed with a relation on several rows", [this, MakeUniqueName, RegisterRelation, HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_ColumnsBatch")));
				const TArray<RowHandle> BatchRows = { CreateTestRow(), CreateTestRow(), CreateTestRow() };

				TedsInterface->ChangeColumns(FRowHandleArrayView(BatchRows, FRowHandleArrayView::EFlags::None))
					.AddZeroed(Queries::TRelation(Type))
					.Commit();

				for (RowHandle Row : BatchRows)
				{
					TestTrue("Row has the relation column", HasRelationColumn(Row, Type));
				}
			});

			It("Remove takes the row out of the relation and keeps the others", [this, MakeUniqueName, RegisterRelation, HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_ColumnsRemove")));
				const RowHandle Row = CreateTestRow();
				const RowHandle Object = CreateTestRow();
				const RowHandle Subject = CreateTestRow();
				const RowHandle Unrelated = CreateTestRow();
				TedsInterface->ChangeColumns(Row).AddZeroed(FSubjectOf(Type, Object)).Commit();
				TedsInterface->ChangeColumns(Subject).AddZeroed(FSubjectOf(Type, Row)).AddZeroed(FSubjectOf(Type, Unrelated)).Commit();

				TedsInterface->ChangeColumns(Row).Remove(Queries::TRelation(Type)).Commit();

				TestFalse("Row has no relation column", HasRelationColumn(Row, Type));
				TestEqual("Row is back in its table", TedsInterface->FindTable(Row), TestTable);
				TestFalse("Relation as subject is gone", TedsInterface->HasRelation(Type, Row, Object));
				TestFalse("Relation as object is gone", TedsInterface->HasRelation(Type, Subject, Row));
				TestTrue("Object is kept", TedsInterface->IsRowAssigned(Object));
				TestTrue("Subject is kept", TedsInterface->IsRowAssigned(Subject));
				TestTrue("Relation between other rows is kept", TedsInterface->HasRelation(Type, Subject, Unrelated));
			});

			It("Remove with a compile-time relation together with a column", [this, RegisterRelation, HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterRelation(FName("TestRel_ChangeColumns"));
				const RowHandle Row = CreateTestRow();
				const RowHandle Object = CreateTestRow();
				TedsInterface->ChangeColumns(Row).AddZeroed<FTestColumnA>().AddZeroed(FSubjectOf(Type, Object)).Commit();

				TedsInterface->ChangeColumns(Row).Remove<FColumnsRelation, FTestColumnA>().AddZeroed<FTestColumnC>().Commit();

				TestFalse("Row has no relation column", HasRelationColumn(Row, Type));
				TestFalse("Row has no removed column", TedsInterface->HasColumns<FTestColumnA>(Row));
				TestTrue("Row has the added column", TedsInterface->HasColumns<FTestColumnC>(Row));
				TestFalse("Relation is gone", TedsInterface->HasRelation(Type, Row, Object));
				TestTrue("Object is kept", TedsInterface->IsRowAssigned(Object));
			});

			It("Remove on several rows leaves the relations between them", [this, MakeUniqueName, RegisterRelation, HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_ColumnsRemoveBatch")));
				const TArray<RowHandle> BatchRows = { CreateTestRow(), CreateTestRow() };
				const RowHandle Object = CreateTestRow();
				TedsInterface->ChangeColumns(BatchRows[0]).AddZeroed(FSubjectOf(Type, BatchRows[1])).Commit();
				TedsInterface->ChangeColumns(BatchRows[1]).AddZeroed(FSubjectOf(Type, Object)).Commit();

				TedsInterface->ChangeColumns(FRowHandleArrayView(BatchRows, FRowHandleArrayView::EFlags::None))
					.Remove(Queries::TRelation(Type))
					.Commit();

				for (RowHandle Row : BatchRows)
				{
					TestFalse("Row has no relation column", HasRelationColumn(Row, Type));
				}
				TestFalse("Relation between the rows is gone", TedsInterface->HasRelation(Type, BatchRows[0], BatchRows[1]));
				TestFalse("Relation to the other row is gone", TedsInterface->HasRelation(Type, BatchRows[1], Object));
				TestTrue("Object is kept", TedsInterface->IsRowAssigned(Object));
			});

			It("Remove with an unregistered relation is a no-op", [this, MakeUniqueName]()
			{
				const FName Unregistered = MakeUniqueName(TEXT("TestRel_ColumnsUnregistered"));
				const RowHandle Row = CreateTestRow();
				TedsInterface->ChangeColumns(Row).AddZeroed<FTestColumnA>().Commit();
				const TableHandle Table = TedsInterface->FindTable(Row);

				TedsInterface->ChangeColumns(Row).Remove(Queries::TRelation(Unregistered)).Commit();

				TestTrue("Row is still assigned", TedsInterface->IsRowAssigned(Row));
				TestEqual("Row stays in its table", TedsInterface->FindTable(Row), Table);
				TestTrue("Row keeps its column", TedsInterface->HasColumns<FTestColumnA>(Row));

				TedsInterface->ChangeColumns(Row).Remove(Queries::TRelation(Unregistered)).Remove<FTestColumnA>().Commit();

				TestFalse("The column next to it is removed", TedsInterface->HasColumns<FTestColumnA>(Row));
				TestEqual("Row is back in its table", TedsInterface->FindTable(Row), TestTable);
			});

			It("Removing both roles keeps the relation column", [this, MakeUniqueName, RegisterRelation, HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_ColumnsLeave")));
				const RowHandle Row = CreateTestRow();
				const RowHandle Object = CreateTestRow();
				const RowHandle Subject = CreateTestRow();
				TedsInterface->ChangeColumns(Row).AddZeroed(FSubjectOf(Type, Object)).AddZeroed(FObjectOf(Type, Subject)).Commit();

				TedsInterface->ChangeColumns(Row)
					.Remove(Queries::TRelation<Queries::ERelationMatch::HasObjects>(Type))
					.Remove(Queries::TRelation<Queries::ERelationMatch::HasSubjects>(Type))
					.Commit();

				TestFalse("Relation as subject is gone", TedsInterface->HasRelation(Type, Row, Object));
				TestFalse("Relation as object is gone", TedsInterface->HasRelation(Type, Subject, Row));
				TestTrue("Row keeps the relation column", HasRelationColumn(Row, Type));
			});

			It("Builder scope accumulates relation adds and removes", [this, MakeUniqueName, RegisterRelation, HasRelationColumn]()
			{
				const RelationTypeHandle Added = RegisterRelation(MakeUniqueName(TEXT("TestRel_ColumnsScopeAdd")));
				const RelationTypeHandle Removed = RegisterRelation(MakeUniqueName(TEXT("TestRel_ColumnsScopeRemove")));
				const RowHandle Row = CreateTestRow();
				const RowHandle Object = CreateTestRow();
				TedsInterface->ChangeColumns(Row).AddZeroed(FSubjectOf(Removed, Object)).Commit();
				{
					Queries::FBuilderScope Scope = TedsInterface->CreateBuilderScope(Row);
					TedsInterface->ChangeColumns(Scope).AddZeroed(Queries::TRelation(Added)).Commit();
					TedsInterface->ChangeColumns(Scope).Remove(Queries::TRelation(Removed)).Commit();
				}

				TestTrue("Row has the added relation column", HasRelationColumn(Row, Added));
				TestFalse("Row has no removed relation column", HasRelationColumn(Row, Removed));
				TestFalse("Removed relation is gone", TedsInterface->HasRelation(Removed, Row, Object));
			});

			It("Staged scope applies relation adds and removes at the flush", [this, MakeUniqueName, RegisterRelation, HasRelationColumn]()
			{
				const RelationTypeHandle Added = RegisterRelation(MakeUniqueName(TEXT("TestRel_ColumnsStagedAdd")));
				const RelationTypeHandle Removed = RegisterRelation(MakeUniqueName(TEXT("TestRel_ColumnsStagedRemove")));
				const TArray<RowHandle> BatchRows = { CreateTestRow(), CreateTestRow() };
				const RowHandle Object = CreateTestRow();
				TedsInterface->ChangeColumns(FRowHandleArrayView(BatchRows, FRowHandleArrayView::EFlags::None))
					.AddZeroed(FSubjectOf(Removed, Object))
					.Commit();
				{
					Queries::FBatchBuilderScope Scope =
						TedsInterface->CreateStagedBuilderScope(FRowHandleArrayView(BatchRows, FRowHandleArrayView::EFlags::None));
					TedsInterface->ChangeColumns(Scope).AddZeroed(Queries::TRelation(Added)).Remove(Queries::TRelation(Removed)).Commit();
				}
				FTickableEditorObject::TickObjects(-1.f);

				for (RowHandle Row : BatchRows)
				{
					TestTrue("Row has the added relation column", HasRelationColumn(Row, Added));
					TestFalse("Row has no removed relation column", HasRelationColumn(Row, Removed));
					TestFalse("Removed relation is gone", TedsInterface->HasRelation(Removed, Row, Object));
				}
				TestTrue("Object is kept", TedsInterface->IsRowAssigned(Object));
			});

			It("Processor adds and removes relations as columns", [this, MakeUniqueName, RegisterRelation, HasRelationColumn,
				CreateRowsInOwnTable, RunInProcessor]()
			{
				const RelationTypeHandle Added = RegisterRelation(MakeUniqueName(TEXT("TestRel_ColumnsProcessorAdd")));
				const RelationTypeHandle Removed = RegisterRelation(MakeUniqueName(TEXT("TestRel_ColumnsProcessorRemove")));
				const TArray<RowHandle> ProcessorRows = CreateRowsInOwnTable(2, TEXT("TestTable_ColumnsProcessor"));
				const RowHandle Object = CreateTestRow();
				TedsInterface->ChangeColumns(ProcessorRows[0]).AddZeroed(FSubjectOf(Removed, Object)).Commit();

				RunInProcessor(TEXT("Test relations as columns from a processor"), ProcessorRows,
					[Added, Removed, RelatedRow = ProcessorRows[0]](IQueryContext& Context, FRowHandleArrayView Batch)
					{
						if (Batch.Contains(RelatedRow))
						{
							Context.ChangeColumns(RelatedRow).Remove(Queries::TRelation(Removed)).Commit();
						}
						Context.ChangeColumns(Batch).AddZeroed(Queries::TRelation(Added)).Commit();
					});

				TestFalse("Row has no removed relation column", HasRelationColumn(ProcessorRows[0], Removed));
				TestFalse("Removed relation is gone", TedsInterface->HasRelation(Removed, ProcessorRows[0], Object));
				TestTrue("Object is kept", TedsInterface->IsRowAssigned(Object));
				for (RowHandle Row : ProcessorRows)
				{
					TestTrue("Row has the added relation column", HasRelationColumn(Row, Added));
				}
			});

			It("Processor stages relation adds and removes", [this, MakeUniqueName, RegisterRelation, HasRelationColumn,
				CreateRowsInOwnTable, RunInProcessor]()
			{
				const RelationTypeHandle Added = RegisterRelation(MakeUniqueName(TEXT("TestRel_ColumnsProcessorStagedAdd")));
				const RelationTypeHandle Removed = RegisterRelation(MakeUniqueName(TEXT("TestRel_ColumnsProcessorStagedRemove")));
				const TArray<RowHandle> ProcessorRows = CreateRowsInOwnTable(2, TEXT("TestTable_ColumnsProcessorStaged"));
				const RowHandle Object = CreateTestRow();
				TedsInterface->ChangeColumns(FRowHandleArrayView(ProcessorRows, FRowHandleArrayView::EFlags::None))
					.AddZeroed(FSubjectOf(Removed, Object))
					.Commit();

				RunInProcessor(TEXT("Test staged relations as columns from a processor"), ProcessorRows,
					[Added, Removed](IQueryContext& Context, FRowHandleArrayView Batch)
					{
						for (RowHandle Row : Batch)
						{
							Queries::FBuilderScope Scope = Context.CreateStagedBuilderScope(Row);
							Context.ChangeColumns(Scope).AddZeroed(Queries::TRelation(Added)).Commit();
							Context.ChangeColumns(Scope).Remove(Queries::TRelation(Removed)).Commit();
						}
					});

				for (RowHandle Row : ProcessorRows)
				{
					TestTrue("Row has the added relation column", HasRelationColumn(Row, Added));
					TestFalse("Row has no removed relation column", HasRelationColumn(Row, Removed));
					TestFalse("Removed relation is gone", TedsInterface->HasRelation(Removed, Row, Object));
				}
				TestTrue("Object is kept", TedsInterface->IsRowAssigned(Object));
			});

			// ----- Relations to other rows -----

			using FPairRelation = Queries::TRelation<Queries::ERelationMatch::SubjectOf, "TestRel_ChangeColumns">;

			// Returns by value, so the data reaches AddData as a temporary that's gone by the time a scope applies it.
			auto MakeIntColumn = [](int32 Value)
			{
				return FTestColumnInt{ .TestInt = Value };
			};

			auto TestRelationRowInt = [this](RelationTypeHandle Type, RowHandle Subject, RowHandle Object, int32 Expected)
			{
				const RowHandle RelationRow = TedsInterface->FindRelation(Type, Subject, Object);
				const FTestColumnInt* Column =
					RelationRow != InvalidRowHandle ? TedsInterface->GetColumn<FTestColumnInt>(RelationRow) : nullptr;
				if (TestNotNull("Relation row has the data column", Column))
				{
					TestEqual("Relation row has the value", Column->TestInt, Expected);
				}
			};

			It("AddZeroed with SubjectOf relates every target row to the other row", [this, MakeUniqueName, RegisterRelation,
				HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_PairSubjectOf")));
				const TArray<RowHandle> Children = { CreateTestRow(), CreateTestRow() };
				const RowHandle Parent = CreateTestRow();

				TedsInterface->ChangeColumns(FRowHandleArrayView(Children, FRowHandleArrayView::EFlags::None))
					.AddZeroed(FSubjectOf(Type, Parent))
					.Commit();

				for (RowHandle Child : Children)
				{
					TestTrue("Relation exists", TedsInterface->HasRelation(Type, Child, Parent));
					TestTrue("Target row has the relation column", HasRelationColumn(Child, Type));
				}
				TestTrue("Other row has the relation column", HasRelationColumn(Parent, Type));
			});

			It("AddZeroed with ObjectOf by name makes the target rows the objects", [this, MakeUniqueName, RegisterRelation]()
			{
				const FName Name = MakeUniqueName(TEXT("TestRel_PairObjectOf"));
				const RelationTypeHandle Type = RegisterRelation(Name);
				const RowHandle Row = CreateTestRow();
				const RowHandle Subject = CreateTestRow();

				TedsInterface->ChangeColumns(Row).AddZeroed(FObjectOf(Name, Subject)).Commit();

				TestTrue("Relation exists with the target row as object", TedsInterface->HasRelation(Type, Subject, Row));
				TestFalse("Relation doesn't exist the other way around", TedsInterface->HasRelation(Type, Row, Subject));
			});

			It("AddZeroed with a compile-time SubjectOf", [this, RegisterRelation]()
			{
				const RelationTypeHandle Type = RegisterRelation(FName("TestRel_ChangeColumns"));
				const RowHandle Row = CreateTestRow();
				const RowHandle Object = CreateTestRow();

				TedsInterface->ChangeColumns(Row).AddZeroed(FPairRelation(Object)).Commit();

				TestTrue("Relation exists", TedsInterface->HasRelation(Type, Row, Object));
			});

			It("Several relations and columns in one ChangeColumns", [this, MakeUniqueName, RegisterRelation]()
			{
				const RelationTypeHandle First = RegisterRelation(MakeUniqueName(TEXT("TestRel_PairSeveralFirst")));
				const RelationTypeHandle Second = RegisterRelation(MakeUniqueName(TEXT("TestRel_PairSeveralSecond")));
				const RowHandle Row = CreateTestRow();
				const RowHandle Object = CreateTestRow();
				const RowHandle Subject = CreateTestRow();

				TedsInterface->ChangeColumns(Row)
					.AddZeroed(FSubjectOf(First, Object))
					.AddZeroed<FTestColumnA>()
					.AddZeroed(FObjectOf(Second, Subject))
					.Commit();

				TestTrue("First relation exists", TedsInterface->HasRelation(First, Row, Object));
				TestTrue("Second relation exists", TedsInterface->HasRelation(Second, Subject, Row));
				TestTrue("Column is added", TedsInterface->HasColumns<FTestColumnA>(Row));
			});

			It("Direct single-row AddColumns with relations moves data that can't be copied", [this, MakeUniqueName, RegisterRelation]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_MoveOnlyData")));
				const RowHandle Row = CreateTestRow();
				const RowHandle Object = CreateTestRow();

				// Only a move constructor, as a column that can't be copied would have.
				FTestColumnInt Value;
				Value.TestInt = 21;
				FColumnCreationInfo Info;
				Info.ColumnType = FTestColumnInt::StaticStruct();
				Info.ColumnData = &Value;
				Info.MoveConstructor = [](const UScriptStruct&, void* Destination, void* Source)
				{
					new(Destination) FTestColumnInt(MoveTemp(*static_cast<FTestColumnInt*>(Source)));
				};
				const UScriptStruct* RelationTag = TedsInterface->GetRelationTag(Type);
				const Queries::FRelationToCreate Relation
				{
					.RelationType = Type,
					.Match = Queries::ERelationMatch::SubjectOf,
					.OtherRow = Object
				};
				TedsInterface->AddColumns(Row, TArrayView<FColumnCreationInfo>(&Info, 1), MakeConstArrayView(&RelationTag, 1),
					MakeConstArrayView(&Relation, 1));

				TestTrue("Pair is created", TedsInterface->HasRelation(Type, Row, Object));
				const FTestColumnInt* Column = TedsInterface->GetColumn<FTestColumnInt>(Row);
				if (TestNotNull("Data column is added", Column))
				{
					TestEqual("Data column has the moved value", Column->TestInt, 21);
				}
			});

			It("Direct batch AddColumns with relations moves data that can't be copied into a row listed twice", [this, MakeUniqueName,
				RegisterRelation]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_MoveOnlyRepeatedRow")));
				const RowHandle Row = CreateTestRow();
				const RowHandle Object = CreateTestRow();
				const RowHandle BatchRows[] = { Row, Row };

				FTestColumnInt Value;
				Value.TestInt = 21;
				FColumnCreationInfo Info;
				Info.ColumnType = FTestColumnInt::StaticStruct();
				Info.ColumnData = &Value;
				Info.MoveConstructor = [](const UScriptStruct&, void* Destination, void* Source)
				{
					new(Destination) FTestColumnInt(MoveTemp(*static_cast<FTestColumnInt*>(Source)));
				};
				const UScriptStruct* RelationTag = TedsInterface->GetRelationTag(Type);
				const Queries::FRelationToCreate Relation
				{
					.RelationType = Type,
					.Match = Queries::ERelationMatch::SubjectOf,
					.OtherRow = Object
				};
				TedsInterface->AddColumns(FRowHandleArrayView(BatchRows, FRowHandleArrayView::EFlags::None),
					TArrayView<FColumnCreationInfo>(&Info, 1), MakeConstArrayView(&RelationTag, 1), MakeConstArrayView(&Relation, 1));

				TestTrue("Pair is created", TedsInterface->HasRelation(Type, Row, Object));
				const FTestColumnInt* Column = TedsInterface->GetColumn<FTestColumnInt>(Row);
				if (TestNotNull("Data column is added", Column))
				{
					TestEqual("Data column has the moved value", Column->TestInt, 21);
				}
			});

			It("Direct AddColumns with relations sharing relation row data gives the caller's data back", [this, MakeUniqueName,
				RegisterRelation, TestRelationRowInt]()
			{
				const RelationTypeHandle First = RegisterRelation(MakeUniqueName(TEXT("TestRel_SharedRowDataFirst")));
				const RelationTypeHandle Second = RegisterRelation(MakeUniqueName(TEXT("TestRel_SharedRowDataSecond")));
				const RowHandle Row = CreateTestRow();
				const RowHandle Object = CreateTestRow();

				FTestColumnInt Value;
				Value.TestInt = 7;
				FColumnCreationInfo Info;
				Info.ColumnType = FTestColumnInt::StaticStruct();
				Info.ColumnData = &Value;
				Info.CopyConstructor = [](const UScriptStruct&, void* Destination, void* Source)
				{
					new(Destination) FTestColumnInt(*static_cast<const FTestColumnInt*>(Source));
				};
				// Both relations read the same entry.
				const TArrayView<FColumnCreationInfo> RowData(&Info, 1);
				const UScriptStruct* RelationTags[] = { TedsInterface->GetRelationTag(First), TedsInterface->GetRelationTag(Second) };
				const Queries::FRelationToCreate Relations[] =
				{
					{
						.RelationType = First,
						.Match = Queries::ERelationMatch::SubjectOf,
						.OtherRow = Object,
						.RelationRowDataColumns = RowData
					},
					{
						.RelationType = Second,
						.Match = Queries::ERelationMatch::SubjectOf,
						.OtherRow = Object,
						.RelationRowDataColumns = RowData
					}
				};
				TedsInterface->AddColumns(Row, MakeConstArrayView(RelationTags), MakeConstArrayView(Relations));

				TestTrue("The entry points at the caller's value again", Info.ColumnData == &Value);
				TestFalse("The entry isn't left marked as secured", Info.bDataSecured);
				TestEqual("The caller's value is untouched", Value.TestInt, 7);
				TestRelationRowInt(First, Row, Object, 7);
				TestRelationRowInt(Second, Row, Object, 7);
			});

			It("OnRelationRow adds columns to the new relation rows", [this, MakeUniqueName, RegisterRelation, MakeIntColumn,
				TestRelationRowInt]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_PairRowColumns")));
				const TArray<RowHandle> Children = { CreateTestRow(), CreateTestRow() };
				const RowHandle Parent = CreateTestRow();

				TedsInterface->ChangeColumns(FRowHandleArrayView(Children, FRowHandleArrayView::EFlags::None))
					.AddZeroed(FSubjectOf(Type, Parent))
						.OnRelationRow()
							.AddData(MakeIntColumn(7))
							.AddZeroed<FTestTagColumnA>()
						.CommitRelationRow()
					.AddZeroed<FTestColumnA>()
					.Commit();

				for (RowHandle Child : Children)
				{
					TestRelationRowInt(Type, Child, Parent, 7);
					const RowHandle RelationRow = TedsInterface->FindRelation(Type, Child, Parent);
					TestTrue("Relation row has the tag", TedsInterface->HasColumns<FTestTagColumnA>(RelationRow));
					TestTrue("Target row has the column added after the clause", TedsInterface->HasColumns<FTestColumnA>(Child));
					TestFalse("Target row doesn't get the relation row's column", TedsInterface->HasColumns<FTestColumnInt>(Child));
				}
			});

			It("OnRelationRow adds columns to an existing relation row", [this, MakeUniqueName, RegisterRelation]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_PairExisting")));
				const RowHandle Row = CreateTestRow();
				const RowHandle Object = CreateTestRow();
				TedsInterface->ChangeColumns(Row).AddZeroed(FSubjectOf(Type, Object)).Commit();
				const RowHandle RelationRow = TedsInterface->FindRelation(Type, Row, Object);

				TedsInterface->ChangeColumns(Row).AddZeroed(FSubjectOf(Type, Object))
					.OnRelationRow().AddZeroed<FTestTagColumnA>().CommitRelationRow()
					.Commit();

				TestEqual("The existing pair is kept", TedsInterface->FindRelation(Type, Row, Object), RelationRow);
				TestTrue("Existing relation row has the tag", TedsInterface->HasColumns<FTestTagColumnA>(RelationRow));
			});

			It("Direct change moves a value out of a relation row it leaves", [this, MakeUniqueName, RegisterRelation, MakeIntColumn,
				TestRelationRowInt]()
			{
				const RelationTypeHandle LeftType = RegisterRelation(MakeUniqueName(TEXT("TestRel_MoveFromLeft")));
				const RelationTypeHandle CreatedType = RegisterRelation(MakeUniqueName(TEXT("TestRel_MoveToCreated")));
				const RowHandle Row = CreateTestRow();
				const RowHandle OtherRow = CreateTestRow();
				const RowHandle Object = CreateTestRow();
				TedsInterface->ChangeColumns(Row).AddZeroed(FSubjectOf(LeftType, Object))
					.OnRelationRow().AddData(MakeIntColumn(42)).CommitRelationRow()
					.Commit();
				// A second relation row in the same table takes the slot of the one that's destroyed, so reading the value after the leave
				// gives this one.
				TedsInterface->ChangeColumns(OtherRow).AddZeroed(FSubjectOf(LeftType, Object))
					.OnRelationRow().AddData(MakeIntColumn(7)).CommitRelationRow()
					.Commit();

				FTestColumnInt* LeftValue = TedsInterface->GetColumn<FTestColumnInt>(TedsInterface->FindRelation(LeftType, Row, Object));
				if (TestNotNull("Left relation row has the data column", LeftValue))
				{
					TedsInterface->ChangeColumns(Row)
						.Remove(Queries::TRelation(LeftType))
						.AddZeroed(FSubjectOf(CreatedType, Object))
							.OnRelationRow().AddData(MoveTemp(*LeftValue)).CommitRelationRow()
						.Commit();

					TestFalse("Left pair is gone", TedsInterface->HasRelation(LeftType, Row, Object));
					TestRelationRowInt(CreatedType, Row, Object, 42);
					TestRelationRowInt(LeftType, OtherRow, Object, 7);
				}
			});

			It("A pair for an exclusive slot replaces the pair that holds it", [this, MakeUniqueName]()
			{
				const RelationTypeHandle Type = RegisterSimpleRelation(MakeUniqueName(TEXT("TestRel_PairExclusive")), true);
				const RowHandle Child = CreateTestRow();
				const RowHandle OldParent = CreateTestRow();
				const RowHandle NewParent = CreateTestRow();
				TedsInterface->ChangeColumns(Child).AddZeroed(FSubjectOf(Type, OldParent)).Commit();

				TedsInterface->ChangeColumns(Child).AddZeroed(FSubjectOf(Type, NewParent)).Commit();

				TestFalse("Old pair is gone", TedsInterface->HasRelation(Type, Child, OldParent));
				TestTrue("New pair exists", TedsInterface->HasRelation(Type, Child, NewParent));
			});

			It("A pair of a row with itself is skipped", [this, MakeUniqueName, RegisterRelation, HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_PairSelf")));
				const RowHandle Row = CreateTestRow();
				{
#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST
					AddExpectedMessage(TEXT("row and itself"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
#endif
					UE::Mass::Test::FInProgressTestScope MassTestScope;
					TedsInterface->ChangeColumns(Row).AddZeroed(FSubjectOf(Type, Row)).Commit();
				}

				TestFalse("No relation with itself", TedsInterface->HasRelation(Type, Row, Row));
				TestTrue("Row still gets the relation column", HasRelationColumn(Row, Type));
			});

			It("Changed columns are stamped for relations added through ChangeColumns", [this, MakeUniqueName]()
			{
				FRelationRegistrationParams Params;
				Params.Name = MakeUniqueName(TEXT("TestRel_PairStamp"));
				Params.bEnableSubjectChangedColumn = true;
				Params.bEnableObjectChangedColumn = true;
				const RelationTypeHandle Type = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Type);
				const UScriptStruct* SubjectChanged = TedsInterface->GetRelationSubjectChangedColumn(Type);
				const UScriptStruct* ObjectChanged = TedsInterface->GetRelationObjectChangedColumn(Type);
				const TArray<RowHandle> Children = { CreateTestRow(), CreateTestRow() };
				const RowHandle Parent = CreateTestRow();

				TedsInterface->ChangeColumns(FRowHandleArrayView(Children, FRowHandleArrayView::EFlags::None))
					.AddZeroed(FSubjectOf(Type, Parent))
					.Commit();

				for (RowHandle Child : Children)
				{
					TestTrue("Subject is stamped",
						TedsInterface->HasColumns(Child, TConstArrayView<const UScriptStruct*>({ SubjectChanged })));
				}
				TestTrue("Object is stamped", TedsInterface->HasColumns(Parent, TConstArrayView<const UScriptStruct*>({ ObjectChanged })));
			});

			It("Changed column observers see the pairs added through ChangeColumns", [this, MakeUniqueName]()
			{
				FRelationRegistrationParams Params;
				Params.Name = MakeUniqueName(TEXT("TestRel_PairStampObserved"));
				Params.bEnableSubjectChangedColumn = true;
				Params.bEnableObjectChangedColumn = true;
				const RelationTypeHandle Type = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Type);
				const RowHandle Row = CreateTestRow();
				const RowHandle Object = CreateTestRow();
				const RowHandle Subject = CreateTestRow();

				// Each changed column's add observer records whether both of the row's pairs existed when the column was added to it.
				struct FObserved
				{
					int32 Calls = 0;
					bool bMissedPair = false;
				};
				const TSharedRef<FObserved> Observed = MakeShared<FObserved>();
				auto Observe = [this, Type, Row, Object, Subject, Observed](const TCHAR* Name, const UScriptStruct* Column)
				{
					RegisterTestQuery(
						Queries::Select(Name,
							Queries::FObserver(Queries::FObserver::EEvent::Add, Column),
							[this, Type, Row, Object, Subject, Observed](IQueryContext& Context, RowHandle Added)
							{
								if (Added == Row)
								{
									++Observed->Calls;
									Observed->bMissedPair |=
										!TedsInterface->HasRelation(Type, Row, Object) || !TedsInterface->HasRelation(Type, Subject, Row);
								}
							})
						.Compile());
				};
				Observe(TEXT("Test pair stamp observed as subject"), TedsInterface->GetRelationSubjectChangedColumn(Type));
				Observe(TEXT("Test pair stamp observed as object"), TedsInterface->GetRelationObjectChangedColumn(Type));

				TedsInterface->ChangeColumns(Row).AddZeroed(FSubjectOf(Type, Object)).AddZeroed(FObjectOf(Type, Subject)).Commit();

				TestEqual("Both changed column observers ran for the row", Observed->Calls, 2);
				TestFalse("No pair was missing when the observers ran", Observed->bMissedPair);
			});

			It("Remove with SubjectOf leaves only that pair and keeps the column", [this, MakeUniqueName, RegisterRelation,
				HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_RemovePair")));
				const RowHandle Row = CreateTestRow();
				const RowHandle RemovedObject = CreateTestRow();
				const RowHandle KeptObject = CreateTestRow();
				const RowHandle Subject = CreateTestRow();
				TedsInterface->ChangeColumns(Row)
					.AddZeroed(FSubjectOf(Type, RemovedObject))
					.AddZeroed(FSubjectOf(Type, KeptObject))
					.AddZeroed(FObjectOf(Type, Subject))
					.Commit();

				TedsInterface->ChangeColumns(Row).Remove(FSubjectOf(Type, RemovedObject)).Commit();

				TestFalse("The pair is gone", TedsInterface->HasRelation(Type, Row, RemovedObject));
				TestTrue("The other pair as subject is kept", TedsInterface->HasRelation(Type, Row, KeptObject));
				TestTrue("The pair as object is kept", TedsInterface->HasRelation(Type, Subject, Row));
				TestTrue("Row keeps the relation column", HasRelationColumn(Row, Type));
			});

			It("Remove with ObjectOf leaves only that pair", [this, MakeUniqueName, RegisterRelation]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_RemovePairObject")));
				const RowHandle Row = CreateTestRow();
				const RowHandle Object = CreateTestRow();
				const RowHandle Subject = CreateTestRow();
				TedsInterface->ChangeColumns(Row).AddZeroed(FSubjectOf(Type, Object)).AddZeroed(FObjectOf(Type, Subject)).Commit();

				TedsInterface->ChangeColumns(Row).Remove(FObjectOf(Type, Subject)).Commit();

				TestFalse("The pair is gone", TedsInterface->HasRelation(Type, Subject, Row));
				TestTrue("The pair as subject is kept", TedsInterface->HasRelation(Type, Row, Object));
			});

			It("Remove with HasObjects leaves the relations where the row is the subject", [this, MakeUniqueName, RegisterRelation,
				HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_RemoveHasObjects")));
				const TArray<RowHandle> BatchRows = { CreateTestRow(), CreateTestRow() };
				const RowHandle Object = CreateTestRow();
				const RowHandle Subject = CreateTestRow();
				TedsInterface->ChangeColumns(FRowHandleArrayView(BatchRows, FRowHandleArrayView::EFlags::None))
					.AddZeroed(FSubjectOf(Type, Object))
					.AddZeroed(FObjectOf(Type, Subject))
					.Commit();

				TedsInterface->ChangeColumns(FRowHandleArrayView(BatchRows, FRowHandleArrayView::EFlags::None))
					.Remove(Queries::TRelation<Queries::ERelationMatch::HasObjects>(Type))
					.Commit();

				for (RowHandle Row : BatchRows)
				{
					TestFalse("Relation as subject is gone", TedsInterface->HasRelation(Type, Row, Object));
					TestTrue("Relation as object is kept", TedsInterface->HasRelation(Type, Subject, Row));
					TestTrue("Row keeps the relation column", HasRelationColumn(Row, Type));
				}
			});

			It("Remove with a compile-time HasSubjects leaves the relations where the row is the object", [this, RegisterRelation]()
			{
				const RelationTypeHandle Type = RegisterRelation(FName("TestRel_ChangeColumns"));
				const RowHandle Row = CreateTestRow();
				const RowHandle Object = CreateTestRow();
				const RowHandle Subject = CreateTestRow();
				TedsInterface->ChangeColumns(Row).AddZeroed(FSubjectOf(Type, Object)).AddZeroed(FObjectOf(Type, Subject)).Commit();

				TedsInterface->ChangeColumns(Row)
					.Remove<Queries::TRelation<Queries::ERelationMatch::HasSubjects, "TestRel_ChangeColumns">>()
					.Commit();

				TestFalse("Relation as object is gone", TedsInterface->HasRelation(Type, Subject, Row));
				TestTrue("Relation as subject is kept", TedsInterface->HasRelation(Type, Row, Object));
			});

			It("Builder scope creates relations with relation row data", [this, MakeUniqueName, RegisterRelation, MakeIntColumn,
				TestRelationRowInt]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_PairScope")));
				const RowHandle Row = CreateTestRow();
				const RowHandle Object = CreateTestRow();
				{
					Queries::FBuilderScope Scope = TedsInterface->CreateBuilderScope(Row);
					TedsInterface->ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, Object))
						.OnRelationRow().AddData(MakeIntColumn(9)).CommitRelationRow()
						.Commit();
					TedsInterface->ChangeColumns(Scope).AddZeroed<FTestColumnA>().Commit();
				}

				TestTrue("Relation exists", TedsInterface->HasRelation(Type, Row, Object));
				TestRelationRowInt(Type, Row, Object, 9);
				TestTrue("Column from the other chain is added", TedsInterface->HasColumns<FTestColumnA>(Row));
			});

			It("Staged scope creates relations at the flush", [this, MakeUniqueName, RegisterRelation, HasRelationColumn, MakeIntColumn,
				TestRelationRowInt]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_PairStaged")));
				const TArray<RowHandle> Children = { CreateTestRow(), CreateTestRow() };
				const RowHandle Parent = CreateTestRow();
				{
					Queries::FBatchBuilderScope Scope =
						TedsInterface->CreateStagedBuilderScope(FRowHandleArrayView(Children, FRowHandleArrayView::EFlags::None));
					TedsInterface->ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, Parent))
						.OnRelationRow().AddData(MakeIntColumn(3)).CommitRelationRow()
						.Commit();
				}
				FTickableEditorObject::TickObjects(-1.f);

				for (RowHandle Child : Children)
				{
					TestTrue("Relation exists", TedsInterface->HasRelation(Type, Child, Parent));
					TestRelationRowInt(Type, Child, Parent, 3);
				}
				TestTrue("Other row has the relation column", HasRelationColumn(Parent, Type));
			});

			It("Staged scopes giving a pair relation row data apply it in the order they were staged", [this, MakeUniqueName, RegisterRelation,
				MakeIntColumn, TestRelationRowInt]()
			{
				// The row sorted first stages its own value before the shared one and the row sorted last after it. Applied in one batch with
				// the first row, the shared value would be overwritten by the last row's own value.
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_PairStagedDataOrder")));
				const RowHandle RowA = CreateTestRow();
				const RowHandle RowB = CreateTestRow();
				const TArray<RowHandle> Children = { FMath::Min(RowA, RowB), FMath::Max(RowA, RowB) };
				const RowHandle Parent = CreateTestRow();
				for (int32 Index = 0; Index < Children.Num(); ++Index)
				{
					Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Children[Index]);
					TedsInterface->ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, Parent))
						.OnRelationRow().AddData(MakeIntColumn(Index + 1)).CommitRelationRow()
						.Commit();
				}
				{
					Queries::FBatchBuilderScope Scope =
						TedsInterface->CreateStagedBuilderScope(FRowHandleArrayView(Children, FRowHandleArrayView::EFlags::None));
					TedsInterface->ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, Parent))
						.OnRelationRow().AddData(MakeIntColumn(3)).CommitRelationRow()
						.Commit();
				}
				FTickableEditorObject::TickObjects(-1.f);

				for (RowHandle Child : Children)
				{
					TestTrue("Relation exists", TedsInterface->HasRelation(Type, Child, Parent));
					TestRelationRowInt(Type, Child, Parent, 3);
				}
			});

			It("Processor creates relations with relation row data", [this, MakeUniqueName, RegisterRelation, HasRelationColumn,
				CreateRowsInOwnTable, RunInProcessor, MakeIntColumn, TestRelationRowInt]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_PairProcessor")));
				const TArray<RowHandle> ProcessorRows = CreateRowsInOwnTable(2, TEXT("TestTable_PairProcessor"));
				const RowHandle Parent = CreateTestRow();

				RunInProcessor(TEXT("Test relations to other rows from a processor"), ProcessorRows,
					[Type, Parent, MakeIntColumn](IQueryContext& Context, FRowHandleArrayView Batch)
					{
						Context.ChangeColumns(Batch).AddZeroed(FSubjectOf(Type, Parent))
							.OnRelationRow().AddData(MakeIntColumn(5)).CommitRelationRow()
							.Commit();
					});

				for (RowHandle Row : ProcessorRows)
				{
					TestTrue("Relation exists", TedsInterface->HasRelation(Type, Row, Parent));
					TestTrue("Target row has the relation column", HasRelationColumn(Row, Type));
					TestRelationRowInt(Type, Row, Parent, 5);
				}
				TestTrue("Other row has the relation column", HasRelationColumn(Parent, Type));
			});

			It("Processor stages relations to other rows", [this, MakeUniqueName, RegisterRelation, HasRelationColumn, CreateRowsInOwnTable,
				RunInProcessor, MakeIntColumn, TestRelationRowInt]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_PairProcessorStaged")));
				const TArray<RowHandle> ProcessorRows = CreateRowsInOwnTable(2, TEXT("TestTable_PairProcessorStaged"));
				const RowHandle Parent = CreateTestRow();
				const RowHandle Removed = CreateTestRow();
				TedsInterface->ChangeColumns(FRowHandleArrayView(ProcessorRows, FRowHandleArrayView::EFlags::None))
					.AddZeroed(FSubjectOf(Type, Removed))
					.Commit();

				RunInProcessor(TEXT("Test staged relations to other rows from a processor"), ProcessorRows,
					[Type, Parent, Removed, MakeIntColumn](IQueryContext& Context, FRowHandleArrayView Batch)
					{
						for (RowHandle Row : Batch)
						{
							Queries::FBuilderScope Scope = Context.CreateStagedBuilderScope(Row);
							Context.ChangeColumns(Scope).Remove(FSubjectOf(Type, Removed)).Commit();
							Context.ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, Parent)).OnRelationRow()
								.AddData(MakeIntColumn(static_cast<int32>(Row.AsNumber())))
								.CommitRelationRow().Commit();
						}
					});

				for (RowHandle Row : ProcessorRows)
				{
					TestFalse("Removed pair is gone", TedsInterface->HasRelation(Type, Row, Removed));
					TestTrue("Relation exists", TedsInterface->HasRelation(Type, Row, Parent));
					TestRelationRowInt(Type, Row, Parent, static_cast<int32>(Row.AsNumber()));
				}
				TestTrue("Other row has the relation column", HasRelationColumn(Parent, Type));
			});

			It("OnRelationRow on a batch reaches the new and the existing relation rows", [this, MakeUniqueName, RegisterRelation,
				MakeIntColumn, TestRelationRowInt]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_PairBatchExisting")));
				const TArray<RowHandle> Children = { CreateTestRow(), CreateTestRow() };
				const RowHandle Parent = CreateTestRow();
				TedsInterface->ChangeColumns(Children[0]).AddZeroed(FSubjectOf(Type, Parent)).Commit();
				const RowHandle ExistingRelationRow = TedsInterface->FindRelation(Type, Children[0], Parent);

				TedsInterface->ChangeColumns(FRowHandleArrayView(Children, FRowHandleArrayView::EFlags::None))
					.AddZeroed(FSubjectOf(Type, Parent)).OnRelationRow().AddData(MakeIntColumn(8)).CommitRelationRow()
					.Commit();

				TestEqual("The existing pair keeps its relation row",
					TedsInterface->FindRelation(Type, Children[0], Parent), ExistingRelationRow);
				TestTrue("New pair exists", TedsInterface->HasRelation(Type, Children[1], Parent));
				for (RowHandle Child : Children)
				{
					TestRelationRowInt(Type, Child, Parent, 8);
				}
			});

			It("Adding an unregistered relation type adds the other columns and no relation", [this, MakeUniqueName, MakeIntColumn]()
			{
				const FName Unregistered = MakeUniqueName(TEXT("TestRel_PairUnregistered"));
				const RowHandle Row = CreateTestRow();
				const RowHandle Object = CreateTestRow();
				{
					// The builder's ensure only reports the first time it fails, so its lines are allowed rather than required. Only its
					// headline names the expression, so an ensure on any other one still shows up.
					AddExpectedMessage(TEXT("A relation type that isn't registered was added"), ELogVerbosity::Warning,
						EAutomationExpectedMessageFlags::Contains, -1);
					AddExpectedMessage(TEXT("Ensure condition failed: ColumnType \\[File:"), ELogVerbosity::Warning,
						EAutomationExpectedMessageFlags::Contains, -1);
					AddExpectedMessage(TEXT("Handled ensure"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, -1);
					AddExpectedMessage(TEXT("Stack:"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, -1);
					AddExpectedMessage(TEXT("\\[Callstack\\]"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, -1);
					AddExpectedMessage(TEXT("^$"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, -1);
					TedsInterface->ChangeColumns(Row)
						.AddZeroed(FSubjectOf(Unregistered, Object)).OnRelationRow().AddData(MakeIntColumn(1)).CommitRelationRow()
						.AddZeroed<FTestColumnA>()
						.Commit();
				}

				TestEqual("The type is still unregistered", TedsInterface->FindRelationType(Unregistered), InvalidRelationTypeHandle);
				TestTrue("The column next to it is added", TedsInterface->HasColumns<FTestColumnA>(Row));
				TestFalse("Target row doesn't get the relation row's column", TedsInterface->HasColumns<FTestColumnInt>(Row));
				TestFalse("Other row doesn't get the relation row's column", TedsInterface->HasColumns<FTestColumnInt>(Object));
			});

			// ----- ObjectOf through every path -----

			It("Builder scope creates relations with ObjectOf", [this, MakeUniqueName, RegisterRelation, MakeIntColumn,
				TestRelationRowInt]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_ObjectOfScope")));
				const RowHandle Row = CreateTestRow();
				const RowHandle Subject = CreateTestRow();
				{
					Queries::FBuilderScope Scope = TedsInterface->CreateBuilderScope(Row);
					TedsInterface->ChangeColumns(Scope).AddZeroed(FObjectOf(Type, Subject)).OnRelationRow().AddData(MakeIntColumn(11))
						.CommitRelationRow().Commit();
					TedsInterface->ChangeColumns(Scope).AddZeroed<FTestColumnA>().Commit();
				}

				TestTrue("Relation exists with the target row as object", TedsInterface->HasRelation(Type, Subject, Row));
				TestFalse("Relation doesn't exist the other way around", TedsInterface->HasRelation(Type, Row, Subject));
				TestRelationRowInt(Type, Subject, Row, 11);
				TestTrue("Column from the other chain is added", TedsInterface->HasColumns<FTestColumnA>(Row));
			});

			It("Staged scope creates relations with ObjectOf at the flush", [this, MakeUniqueName, RegisterRelation, HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_ObjectOfStaged")));
				const TArray<RowHandle> Targets = { CreateTestRow(), CreateTestRow() };
				const RowHandle Subject = CreateTestRow();
				{
					Queries::FBatchBuilderScope Scope =
						TedsInterface->CreateStagedBuilderScope(FRowHandleArrayView(Targets, FRowHandleArrayView::EFlags::None));
					TedsInterface->ChangeColumns(Scope).AddZeroed(FObjectOf(Type, Subject)).Commit();
				}
				FTickableEditorObject::TickObjects(-1.f);

				for (RowHandle Target : Targets)
				{
					TestTrue("Relation exists with the target row as object", TedsInterface->HasRelation(Type, Subject, Target));
					TestTrue("Target row has the relation column", HasRelationColumn(Target, Type));
				}
				TestTrue("Other row has the relation column", HasRelationColumn(Subject, Type));
			});

			It("Processor creates relations with ObjectOf", [this, MakeUniqueName, RegisterRelation, HasRelationColumn,
				CreateRowsInOwnTable, RunInProcessor]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_ObjectOfProcessor")));
				const TArray<RowHandle> ProcessorRows = CreateRowsInOwnTable(2, TEXT("TestTable_ObjectOfProcessor"));
				const RowHandle Subject = CreateTestRow();

				RunInProcessor(TEXT("Test ObjectOf from a processor"), ProcessorRows,
					[Type, Subject](IQueryContext& Context, FRowHandleArrayView Batch)
					{
						Context.ChangeColumns(Batch).AddZeroed(FObjectOf(Type, Subject)).Commit();
					});

				for (RowHandle Row : ProcessorRows)
				{
					TestTrue("Relation exists with the target row as object", TedsInterface->HasRelation(Type, Subject, Row));
					TestTrue("Target row has the relation column", HasRelationColumn(Row, Type));
				}
				TestTrue("Other row has the relation column", HasRelationColumn(Subject, Type));
			});

			It("Processor stages relations with ObjectOf", [this, MakeUniqueName, RegisterRelation, HasRelationColumn,
				CreateRowsInOwnTable, RunInProcessor, MakeIntColumn, TestRelationRowInt]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_ObjectOfProcessorStaged")));
				const TArray<RowHandle> ProcessorRows = CreateRowsInOwnTable(2, TEXT("TestTable_ObjectOfProcessorStaged"));
				const RowHandle Subject = CreateTestRow();

				RunInProcessor(TEXT("Test staged ObjectOf from a processor"), ProcessorRows,
					[Type, Subject, MakeIntColumn](IQueryContext& Context, FRowHandleArrayView Batch)
					{
						for (RowHandle Row : Batch)
						{
							Queries::FBuilderScope Scope = Context.CreateStagedBuilderScope(Row);
							Context.ChangeColumns(Scope).AddZeroed(FObjectOf(Type, Subject)).OnRelationRow()
								.AddData(MakeIntColumn(static_cast<int32>(Row.AsNumber())))
								.CommitRelationRow().Commit();
						}
					});

				for (RowHandle Row : ProcessorRows)
				{
					TestTrue("Relation exists with the target row as object", TedsInterface->HasRelation(Type, Subject, Row));
					TestRelationRowInt(Type, Subject, Row, static_cast<int32>(Row.AsNumber()));
				}
				TestTrue("Other row has the relation column", HasRelationColumn(Subject, Type));
			});

			It("A row listed twice gets one pair", [this, MakeUniqueName, RegisterRelation, HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_RepeatedRow")));
				const RowHandle Row = CreateTestRow();
				const RowHandle Parent = CreateTestRow();
				const TArray<RowHandle> Targets = { Row, Row };

				TedsInterface->ChangeColumns(FRowHandleArrayView(Targets, FRowHandleArrayView::EFlags::None))
					.AddZeroed(FSubjectOf(Type, Parent))
					.Commit();

				TArray<RowHandle> Objects;
				TedsInterface->GetRelationObjects(Type, Row, Objects);
				TestEqual("Row has one object", Objects.Num(), 1);
				TestTrue("Pair exists", TedsInterface->HasRelation(Type, Row, Parent));
				TestTrue("Row has the relation column", HasRelationColumn(Row, Type));
			});

			// ----- Rows that can't take part -----

			It("A pair with InvalidRowHandle is skipped and the target rows still get the relation column", [this, MakeUniqueName,
				RegisterRelation, HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_SkipInvalid")));
				const TArray<RowHandle> Targets = { CreateTestRow(), CreateTestRow() };

				TedsInterface->ChangeColumns(FRowHandleArrayView(Targets, FRowHandleArrayView::EFlags::None))
					.AddZeroed(FSubjectOf(Type, InvalidRowHandle))
					.Commit();

				for (RowHandle Target : Targets)
				{
					TestFalse("No relation is created", TedsInterface->HasRelationObject(Type, Target));
					TestTrue("Target row has the relation column", HasRelationColumn(Target, Type));
				}
			});

			It("A pair with a reserved row is skipped and the target row still gets the relation column", [this, MakeUniqueName,
				RegisterRelation, HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_SkipReserved")));
				const RowHandle Row = CreateTestRow();
				const RowHandle Reserved = TedsInterface->ReserveRow();

				TedsInterface->ChangeColumns(Row).AddZeroed(FSubjectOf(Type, Reserved)).Commit();

				TestFalse("No relation is created", TedsInterface->HasRelationObject(Type, Row));
				TestTrue("Target row has the relation column", HasRelationColumn(Row, Type));

				// Materialize the reserved row so the fixture can clean it up with the other rows.
				TedsInterface->AddRow(Reserved, TestTable);
				Rows.Add(Reserved);
				TestFalse("Reserved row has no subject", TedsInterface->HasRelationSubjects(Type, Reserved));
			});

			It("A pair skipped for every target row doesn't give the other row the relation column", [this, MakeUniqueName,
				RegisterRelation, HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_SkipEveryTarget")));
				const RowHandle Reserved = TedsInterface->ReserveRow();
				const RowHandle Parent = CreateTestRow();

				TedsInterface->ChangeColumns(Reserved).AddZeroed(FSubjectOf(Type, Parent)).Commit();

				TestFalse("No relation is created", TedsInterface->HasRelationSubjects(Type, Parent));
				TestFalse("Other row has no relation column", HasRelationColumn(Parent, Type));

				// Materialize the reserved row so the fixture can clean it up with the other rows.
				TedsInterface->AddRow(Reserved, TestTable);
				Rows.Add(Reserved);
			});

			It("A pair with a removed row is skipped and the target row still gets the relation column", [this, MakeUniqueName,
				RegisterRelation, HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_SkipRemoved")));
				const RowHandle Row = CreateTestRow();
				const RowHandle Removed = TedsInterface->AddRow(TestTable);
				TedsInterface->RemoveRow(Removed);

				TedsInterface->ChangeColumns(Row).AddZeroed(FSubjectOf(Type, Removed)).Commit();

				TestFalse("No relation is created", TedsInterface->HasRelationObject(Type, Row));
				TestTrue("Target row has the relation column", HasRelationColumn(Row, Type));
			});

			It("A staged pair with a row removed before the flush is skipped", [this, MakeUniqueName, RegisterRelation,
				HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_SkipRemovedStaged")));
				const RowHandle Row = CreateTestRow();
				const RowHandle Removed = TedsInterface->AddRow(TestTable);
				{
					Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
					TedsInterface->ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, Removed)).Commit();
				}
				TedsInterface->RemoveRow(Removed);
				FTickableEditorObject::TickObjects(-1.f);

				TestFalse("No relation is created", TedsInterface->HasRelationObject(Type, Row));
				TestTrue("Target row has the relation column", HasRelationColumn(Row, Type));
			});

			It("A staged pair with a reserved row doesn't give that row the relation column", [this, MakeUniqueName, RegisterRelation,
				HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_SkipReservedStaged")));
				const RowHandle Row = CreateTestRow();
				const RowHandle Reserved = TedsInterface->ReserveRow();
				{
					Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
					TedsInterface->ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, Reserved)).Commit();
				}
				FTickableEditorObject::TickObjects(-1.f);

				// Materialize the reserved row after the flush, so anything queued for it lands, and the fixture can clean it up.
				TedsInterface->AddRow(Reserved, TestTable);
				Rows.Add(Reserved);
				FTickableEditorObject::TickObjects(-1.f);

				TestFalse("No relation is created", TedsInterface->HasRelationObject(Type, Row));
				TestTrue("Target row has the relation column", HasRelationColumn(Row, Type));
				TestFalse("Reserved row has no relation column", HasRelationColumn(Reserved, Type));
			});

			It("A direct change with a relation adds its data to a reserved row once the row is added", [this, MakeUniqueName,
				RegisterRelation]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_ReservedData")));
				const RowHandle Object = CreateTestRow();
				const RowHandle Reserved = TedsInterface->ReserveRow();
				// The value is secured for the relations and queued for the reserved row, so the command needs its own copy of it.
				TedsInterface->ChangeColumns(Reserved)
					.AddData(FTestColumnString{ .TestString = TEXT("Reserved") })
					.AddZeroed(FSubjectOf(Type, Object))
					.Commit();

				TedsInterface->AddRow(Reserved, TestTable);
				Rows.Add(Reserved);
				FTickableEditorObject::TickObjects(-1.f);

				const FTestColumnString* Column = TedsInterface->GetColumn<FTestColumnString>(Reserved);
				if (TestNotNull("Reserved row has the column", Column))
				{
					TestEqual("Reserved row has the value", Column->TestString, FString(TEXT("Reserved")));
				}
			});

			It("A pair with InvalidRowHandle on an exclusive type keeps the existing pair", [this, MakeUniqueName, HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterSimpleRelation(MakeUniqueName(TEXT("TestRel_SkipInvalidExclusive")), true);
				const RowHandle Child = CreateTestRow();
				const RowHandle Parent = CreateTestRow();
				TedsInterface->ChangeColumns(Child).AddZeroed(FSubjectOf(Type, Parent)).Commit();

				TedsInterface->ChangeColumns(Child).AddZeroed(FSubjectOf(Type, InvalidRowHandle)).Commit();

				TestTrue("Existing pair is kept", TedsInterface->HasRelation(Type, Child, Parent));
				TestTrue("Target row keeps the relation column", HasRelationColumn(Child, Type));
			});

			It("A staged pair with InvalidRowHandle on an exclusive type keeps the pair staged before it", [this, MakeUniqueName,
				HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterSimpleRelation(MakeUniqueName(TEXT("TestRel_SkipInvalidExclusiveStaged")), true);
				const RowHandle Child = CreateTestRow();
				const RowHandle Parent = CreateTestRow();
				{
					Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Child);
					TedsInterface->ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, Parent)).Commit();
				}
				{
					Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Child);
					TedsInterface->ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, InvalidRowHandle)).Commit();
				}
				FTickableEditorObject::TickObjects(-1.f);

				TestTrue("Pair staged first is created", TedsInterface->HasRelation(Type, Child, Parent));
				TestTrue("Target row has the relation column", HasRelationColumn(Child, Type));
			});

			It("The same pair staged twice on an exclusive type gets the relation row columns of both", [this, MakeUniqueName]()
			{
				const RelationTypeHandle Type = RegisterSimpleRelation(MakeUniqueName(TEXT("TestRel_SamePairStagedTwice")), true);
				const RowHandle Child = CreateTestRow();
				const RowHandle Parent = CreateTestRow();
				{
					Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Child);
					TedsInterface->ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, Parent))
						.OnRelationRow().AddZeroed<FTestTagColumnA>().CommitRelationRow()
						.Commit();
				}
				{
					Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Child);
					TedsInterface->ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, Parent))
						.OnRelationRow().AddZeroed<FTestColumnA>().CommitRelationRow()
						.Commit();
				}
				FTickableEditorObject::TickObjects(-1.f);

				const RowHandle RelationRow = TedsInterface->FindRelation(Type, Child, Parent);
				if (TestTrue("The pair is created", RelationRow != InvalidRowHandle))
				{
					TestTrue("Relation row has the column staged first", TedsInterface->HasColumns<FTestTagColumnA>(RelationRow));
					TestTrue("Relation row has the column staged second", TedsInterface->HasColumns<FTestColumnA>(RelationRow));
				}
			});

			It("Two parents staged for one row in a hierarchical type root it at the parent staged last", [this, MakeUniqueName]()
			{
				const RelationTypeHandle Type = RegisterSimpleRelation(MakeUniqueName(TEXT("TestRel_StagedParentsOrder")), false,
					EHierarchyMode::WalkOnly);
				const RowHandle RowA = CreateTestRow();
				const RowHandle RowB = CreateTestRow();
				// The parent staged first has the higher handle, which is the order the creations would otherwise be sorted in.
				const RowHandle FirstParent = RowA.AsNumber() > RowB.AsNumber() ? RowA : RowB;
				const RowHandle LastParent = FirstParent == RowA ? RowB : RowA;
				const RowHandle Child = CreateTestRow();
				{
					Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Child);
					TedsInterface->ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, FirstParent)).Commit();
				}
				{
					Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Child);
					TedsInterface->ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, LastParent)).Commit();
				}
				FTickableEditorObject::TickObjects(-1.f);

				TestTrue("Pair staged first is created", TedsInterface->HasRelation(Type, Child, FirstParent));
				TestTrue("Pair staged last is created", TedsInterface->HasRelation(Type, Child, LastParent));
				TestEqual("Child is rooted at the parent staged last", TedsInterface->GetHierarchyRoot(Type, Child), LastParent);
			});

			// ----- Processor and staged ordering -----

			It("Staged removal and staged pair on one row in the same phase leave the pair and the column", [this, MakeUniqueName,
				RegisterRelation, HasRelationColumn, CreateRowsInOwnTable, RunInProcessor]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_StagedLeaveAndJoin")));
				const TArray<RowHandle> ProcessorRows = CreateRowsInOwnTable(1, TEXT("TestTable_StagedLeaveAndJoin"));
				const RowHandle OldObject = CreateTestRow();
				const RowHandle NewObject = CreateTestRow();
				TedsInterface->ChangeColumns(ProcessorRows[0]).AddZeroed(FSubjectOf(Type, OldObject)).Commit();

				RunInProcessor(TEXT("Test staged removal and pair on one row"), ProcessorRows,
					[Type, NewObject](IQueryContext& Context, FRowHandleArrayView Batch)
					{
						for (RowHandle Row : Batch)
						{
							{
								Queries::FBuilderScope Scope = Context.CreateStagedBuilderScope(Row);
								Context.ChangeColumns(Scope).Remove(Queries::TRelation(Type)).Commit();
							}
							{
								Queries::FBuilderScope Scope = Context.CreateStagedBuilderScope(Row);
								Context.ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, NewObject)).Commit();
							}
						}
					});

				TestFalse("Old pair is gone", TedsInterface->HasRelation(Type, ProcessorRows[0], OldObject));
				TestTrue("New pair exists", TedsInterface->HasRelation(Type, ProcessorRows[0], NewObject));
				TestTrue("Row has the relation column", HasRelationColumn(ProcessorRows[0], Type));
			});

			It("Staged pair and staged removal of it on one row in the same phase leave no pair", [this, MakeUniqueName,
				RegisterRelation, HasRelationColumn, CreateRowsInOwnTable, RunInProcessor]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_StagedJoinAndLeave")));
				const TArray<RowHandle> ProcessorRows = CreateRowsInOwnTable(1, TEXT("TestTable_StagedJoinAndLeave"));
				const RowHandle Object = CreateTestRow();

				RunInProcessor(TEXT("Test staged pair and removal on one row"), ProcessorRows,
					[Type, Object](IQueryContext& Context, FRowHandleArrayView Batch)
					{
						for (RowHandle Row : Batch)
						{
							{
								Queries::FBuilderScope Scope = Context.CreateStagedBuilderScope(Row);
								Context.ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, Object)).Commit();
							}
							{
								Queries::FBuilderScope Scope = Context.CreateStagedBuilderScope(Row);
								Context.ChangeColumns(Scope).Remove(FSubjectOf(Type, Object)).Commit();
							}
						}
					});

				TestFalse("Pair doesn't exist", TedsInterface->HasRelation(Type, ProcessorRows[0], Object));
				TestFalse("Object has no subject", TedsInterface->HasRelationSubjects(Type, Object));
				// Leaving a pair keeps the relation's column, only removing with IsIn takes it off.
				TestTrue("Row keeps the relation column", HasRelationColumn(ProcessorRows[0], Type));
			});

			It("Staged leave keeps the pair another row staged to it earlier in the same phase", [this, MakeUniqueName, RegisterRelation,
				HasRelationColumn, CreateRowsInOwnTable, RunInProcessor]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_StagedLeaveKeepsOtherRow")));
				const TArray<RowHandle> ProcessorRows = CreateRowsInOwnTable(2, TEXT("TestTable_StagedLeaveKeepsOtherRow"));
				const RowHandle Parent = ProcessorRows[0];
				const RowHandle NewChild = ProcessorRows[1];
				const RowHandle OldChild = CreateTestRow();
				TedsInterface->ChangeColumns(OldChild).AddZeroed(FSubjectOf(Type, Parent)).Commit();

				// The pair above moves the parent to another table, so both changes are staged from the child's callback to keep them in
				// one callback and in this order.
				RunInProcessor(TEXT("Test staged leave after another row's staged pair"), { NewChild },
					[Type, Parent, NewChild](IQueryContext& Context, FRowHandleArrayView Batch)
					{
						if (Batch.Contains(NewChild))
						{
							{
								Queries::FBuilderScope Scope = Context.CreateStagedBuilderScope(NewChild);
								Context.ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, Parent)).Commit();
							}
							{
								Queries::FBuilderScope Scope = Context.CreateStagedBuilderScope(Parent);
								Context.ChangeColumns(Scope).Remove(Queries::TRelation(Type)).Commit();
							}
						}
					});

				TestTrue("Pair the other row staged is kept", TedsInterface->HasRelation(Type, NewChild, Parent));
				TestFalse("Pair from before the phase is left", TedsInterface->HasRelation(Type, OldChild, Parent));
				TestTrue("Parent has the relation column again", HasRelationColumn(Parent, Type));
			});

			It("Processor leaving the relation and then removing the row leaves no relation behind", [this, MakeUniqueName,
				CreateRowsInOwnTable, RunInProcessor]()
			{
				// Orphan keeps the pairs when a participant row is removed, so only the leave can clear them.
				FRelationRegistrationParams Params;
				Params.Name = MakeUniqueName(TEXT("TestRel_LeaveThenRemoveRow"));
				Params.Traits.Subject.DestructionPolicy = FTedsRelationRoleTraits::EDestructionPolicy::Orphan;
				Params.Traits.Object.DestructionPolicy = FTedsRelationRoleTraits::EDestructionPolicy::Orphan;
				const RelationTypeHandle Type = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Type);
				const TArray<RowHandle> ProcessorRows = CreateRowsInOwnTable(1, TEXT("TestTable_LeaveThenRemoveRow"));
				const RowHandle Removed = ProcessorRows[0];
				const RowHandle Object = CreateTestRow();
				const RowHandle Subject = CreateTestRow();
				TedsInterface->ChangeColumns(Removed).AddZeroed(FSubjectOf(Type, Object)).AddZeroed(FObjectOf(Type, Subject)).Commit();

				RunInProcessor(TEXT("Test leaving the relation and removing the row"), ProcessorRows,
					[Type](IQueryContext& Context, FRowHandleArrayView Batch)
					{
						for (RowHandle Row : Batch)
						{
							Context.ChangeColumns(Row).Remove(Queries::TRelation(Type)).Commit();
							Context.RemoveRow(Row);
						}
					});
				Rows.Remove(Removed);

				TestFalse("Row is removed", TedsInterface->IsRowAssigned(Removed));
				TestFalse("Object has no subject left", TedsInterface->HasRelationSubjects(Type, Object));
				TestFalse("Subject has no object left", TedsInterface->HasRelationObject(Type, Subject));
				TestTrue("Object is kept", TedsInterface->IsRowAssigned(Object));
				TestTrue("Subject is kept", TedsInterface->IsRowAssigned(Subject));
			});

			It("Processor changing a batch that repeats its row above the radix sort threshold creates the pair once", [this,
				MakeUniqueName, RegisterRelation, CreateRowsInOwnTable, RunInProcessor]()
			{
				// More rows than TEDS.Feature.RowSort.RadixSortThreshold, so deduplicating the batch takes the radix sort.
				const IConsoleVariable* RadixSortThreshold = IConsoleManager::Get().FindConsoleVariable(
					TEXT("TEDS.Feature.RowSort.RadixSortThreshold"));
				if (!TestNotNull("The radix sort threshold exists", RadixSortThreshold))
				{
					return;
				}
				const int32 AboveRadixSortThreshold = FMath::Max(300, RadixSortThreshold->GetInt() + 1);
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_RepeatedBatchRadix")));
				const TArray<RowHandle> ProcessorRows = CreateRowsInOwnTable(1, TEXT("TestTable_RepeatedBatchRadix"));
				const RowHandle Parent = CreateTestRow();

				RunInProcessor(TEXT("Test a repeated batch above the radix sort threshold"), ProcessorRows,
					[Type, Parent, AboveRadixSortThreshold](IQueryContext& Context, FRowHandleArrayView Batch)
					{
						TArray<RowHandle> Repeated;
						Repeated.Init(Batch[0], AboveRadixSortThreshold);
						Context.ChangeColumns(FRowHandleArrayView(Repeated.GetData(), Repeated.Num(), FRowHandleArrayView::EFlags::None))
							.AddZeroed(FSubjectOf(Type, Parent))
							.Commit();
					});

				TestTrue("Relation exists", TedsInterface->HasRelation(Type, ProcessorRows[0], Parent));
				TArray<RowHandle> Subjects;
				TedsInterface->GetRelationSubjects(Type, Parent, Subjects);
				TestEqual("Other row has the row as its only subject", Subjects.Num(), 1);
			});

			// More rows than TEDS.Feature.StagedColumnRegistry.BatchThreshold, so the flush moves them as one batch. Zero when the
			// threshold can't be found.
			auto GetAboveBatchThreshold = [this]() -> int32
			{
				const IConsoleVariable* BatchThreshold = IConsoleManager::Get().FindConsoleVariable(
					TEXT("TEDS.Feature.StagedColumnRegistry.BatchThreshold"));
				return TestNotNull("The batch threshold exists", BatchThreshold) ? FMath::Max(12, BatchThreshold->GetInt() + 1) : 0;
			};

			It("Processor stages pairs to one row for more rows than the batch threshold", [this, MakeUniqueName, RegisterRelation,
				HasRelationColumn, CreateRowsInOwnTable, RunInProcessor, GetAboveBatchThreshold]()
			{
				const int32 AboveBatchThreshold = GetAboveBatchThreshold();
				if (AboveBatchThreshold == 0)
				{
					return;
				}
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_StagedBatchPairs")));
				const TArray<RowHandle> ProcessorRows = CreateRowsInOwnTable(AboveBatchThreshold, TEXT("TestTable_StagedBatchPairs"));
				const RowHandle Parent = CreateTestRow();

				RunInProcessor(TEXT("Test staged pairs above the batch threshold"), ProcessorRows,
					[Type, Parent](IQueryContext& Context, FRowHandleArrayView Batch)
					{
						for (RowHandle Row : Batch)
						{
							Queries::FBuilderScope Scope = Context.CreateStagedBuilderScope(Row);
							Context.ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, Parent)).Commit();
						}
					});

				for (RowHandle Row : ProcessorRows)
				{
					TestTrue("Relation exists", TedsInterface->HasRelation(Type, Row, Parent));
					TestTrue("Target row has the relation column", HasRelationColumn(Row, Type));
				}
				TArray<RowHandle> Subjects;
				TedsInterface->GetRelationSubjects(Type, Parent, Subjects);
				TestEqual("Other row has every target row as subject", Subjects.Num(), ProcessorRows.Num());
			});

			It("Processor stages pairs with relation row data for more rows than the batch threshold", [this, MakeUniqueName,
				RegisterRelation, CreateRowsInOwnTable, RunInProcessor, MakeIntColumn, TestRelationRowInt, GetAboveBatchThreshold]()
			{
				const int32 AboveBatchThreshold = GetAboveBatchThreshold();
				if (AboveBatchThreshold == 0)
				{
					return;
				}
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_StagedBatchPairData")));
				const TArray<RowHandle> ProcessorRows = CreateRowsInOwnTable(AboveBatchThreshold, TEXT("TestTable_StagedBatchPairData"));
				const RowHandle Parent = CreateTestRow();

				RunInProcessor(TEXT("Test staged pairs with data above the batch threshold"), ProcessorRows,
					[Type, Parent, ProcessorRows, MakeIntColumn](IQueryContext& Context, FRowHandleArrayView Batch)
					{
						for (RowHandle Row : Batch)
						{
							Queries::FBuilderScope Scope = Context.CreateStagedBuilderScope(Row);
							Context.ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, Parent)).OnRelationRow()
								.AddData(MakeIntColumn(100 + ProcessorRows.IndexOfByKey(Row)))
								.CommitRelationRow().Commit();
						}
					});

				int32 Expected = 100;
				for (RowHandle Row : ProcessorRows)
				{
					TestRelationRowInt(Type, Row, Parent, Expected);
					++Expected;
				}
			});

			// ----- Relation row columns -----

			auto TestRelationRowColumns = [this, TestRelationRowInt](RelationTypeHandle Type, RowHandle Subject, RowHandle Object,
				int32 ExpectedInt, int32 ExpectedInt2, const TCHAR* ExpectedString)
			{
				TestRelationRowInt(Type, Subject, Object, ExpectedInt);
				const RowHandle RelationRow = TedsInterface->FindRelation(Type, Subject, Object);
				const FTestColumnInt2* Int2 =
					RelationRow != InvalidRowHandle ? TedsInterface->GetColumn<FTestColumnInt2>(RelationRow) : nullptr;
				if (TestNotNull("Relation row has the second data column", Int2))
				{
					TestEqual("Relation row has the second value", Int2->TestInt, ExpectedInt2);
				}
				const FTestColumnString* String =
					RelationRow != InvalidRowHandle ? TedsInterface->GetColumn<FTestColumnString>(RelationRow) : nullptr;
				if (TestNotNull("Relation row has the third data column", String))
				{
					TestEqual("Relation row has the third value", String->TestString, FString(ExpectedString));
				}
			};

			It("Several pairs in one chain keep their own relation row data", [this, MakeUniqueName, RegisterRelation, MakeIntColumn,
				TestRelationRowInt]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_RowDataChain")));
				const RowHandle Row = CreateTestRow();
				const TArray<RowHandle> Objects = { CreateTestRow(), CreateTestRow(), CreateTestRow() };
				const RowHandle Subject = CreateTestRow();

				TedsInterface->ChangeColumns(Row)
					.AddZeroed(FSubjectOf(Type, Objects[0])).OnRelationRow().AddData(MakeIntColumn(1)).CommitRelationRow()
					.AddZeroed(FSubjectOf(Type, Objects[1])).OnRelationRow().AddData(MakeIntColumn(2)).CommitRelationRow()
					.AddZeroed(FObjectOf(Type, Subject)).OnRelationRow().AddData(MakeIntColumn(3)).CommitRelationRow()
					.AddZeroed(FSubjectOf(Type, Objects[2])).OnRelationRow().AddData(MakeIntColumn(4)).CommitRelationRow()
					.Commit();

				TestRelationRowInt(Type, Row, Objects[0], 1);
				TestRelationRowInt(Type, Row, Objects[1], 2);
				TestRelationRowInt(Type, Subject, Row, 3);
				TestRelationRowInt(Type, Row, Objects[2], 4);
			});

			It("One pair keeps several relation row data columns", [this, MakeUniqueName, RegisterRelation, MakeIntColumn,
				TestRelationRowColumns]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_RowDataSeveral")));
				const RowHandle Row = CreateTestRow();
				const RowHandle Object = CreateTestRow();

				TedsInterface->ChangeColumns(Row)
					.AddZeroed(FSubjectOf(Type, Object))
						.OnRelationRow()
							.AddData(MakeIntColumn(4))
							.AddData(FTestColumnInt2{ .TestInt = 5 })
							.AddData(FTestColumnString{ .TestString = TEXT("Six") })
						.CommitRelationRow()
					.Commit();

				TestRelationRowColumns(Type, Row, Object, 4, 5, TEXT("Six"));
			});

			It("AddData twice with one column type in OnRelationRow keeps the second value", [this, MakeUniqueName, RegisterRelation,
				MakeIntColumn, TestRelationRowInt]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_RowDataReplaced")));
				const RowHandle Row = CreateTestRow();
				const RowHandle Object = CreateTestRow();

				TedsInterface->ChangeColumns(Row)
					.AddZeroed(FSubjectOf(Type, Object))
						.OnRelationRow()
							.AddData(MakeIntColumn(1))
							.AddData(MakeIntColumn(2))
						.CommitRelationRow()
					.Commit();

				TestRelationRowInt(Type, Row, Object, 2);
			});

			It("AddZeroed twice with one column type in OnRelationRow adds it to new and existing relation rows", [this, MakeUniqueName,
				RegisterRelation]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_RowZeroedTwice")));
				const RowHandle Row = CreateTestRow();
				const RowHandle NewObject = CreateTestRow();
				const RowHandle ExistingObject = CreateTestRow();
				TedsInterface->ChangeColumns(Row).AddZeroed(FSubjectOf(Type, ExistingObject)).Commit();
				const RowHandle ExistingRelationRow = TedsInterface->FindRelation(Type, Row, ExistingObject);

				TedsInterface->ChangeColumns(Row)
					.AddZeroed(FSubjectOf(Type, NewObject))
						.OnRelationRow()
							.AddZeroed<FTestTagColumnA>()
							.AddZeroed<FTestTagColumnA>()
						.CommitRelationRow()
					.AddZeroed(FSubjectOf(Type, ExistingObject))
						.OnRelationRow()
							.AddZeroed<FTestTagColumnA>()
							.AddZeroed<FTestTagColumnA>()
						.CommitRelationRow()
					.Commit();

				const RowHandle NewRelationRow = TedsInterface->FindRelation(Type, Row, NewObject);
				TestTrue("New pair is created", NewRelationRow != InvalidRowHandle);
				TestTrue("New relation row has the tag", TedsInterface->HasColumns<FTestTagColumnA>(NewRelationRow));
				TestEqual("Existing pair is kept", TedsInterface->FindRelation(Type, Row, ExistingObject), ExistingRelationRow);
				TestTrue("Existing relation row has the tag", TedsInterface->HasColumns<FTestTagColumnA>(ExistingRelationRow));
			});

			It("Builder scope keeps the relation row data of pairs spread over two chains", [this, MakeUniqueName, RegisterRelation,
				MakeIntColumn, TestRelationRowInt, TestRelationRowColumns]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_RowDataTwoChains")));
				const RowHandle Row = CreateTestRow();
				const TArray<RowHandle> Objects = { CreateTestRow(), CreateTestRow(), CreateTestRow() };
				{
					Queries::FBuilderScope Scope = TedsInterface->CreateBuilderScope(Row);
					TedsInterface->ChangeColumns(Scope)
						.AddZeroed(FSubjectOf(Type, Objects[0])).OnRelationRow().AddData(MakeIntColumn(1)).CommitRelationRow()
						.AddZeroed(FSubjectOf(Type, Objects[1])).OnRelationRow().AddData(MakeIntColumn(2)).CommitRelationRow()
						.Commit();
					TedsInterface->ChangeColumns(Scope)
						.AddZeroed(FSubjectOf(Type, Objects[2]))
							.OnRelationRow()
								.AddData(MakeIntColumn(3))
								.AddData(FTestColumnInt2{ .TestInt = 30 })
								.AddData(FTestColumnString{ .TestString = TEXT("Thirty") })
							.CommitRelationRow()
						.Commit();
				}

				TestRelationRowInt(Type, Row, Objects[0], 1);
				TestRelationRowInt(Type, Row, Objects[1], 2);
				TestRelationRowColumns(Type, Row, Objects[2], 3, 30, TEXT("Thirty"));
			});

			It("Builder scope moved before it applies keeps the relation row data", [this, MakeUniqueName, RegisterRelation,
				MakeIntColumn, TestRelationRowInt]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_RowDataMovedScope")));
				const RowHandle Row = CreateTestRow();
				const TArray<RowHandle> Objects = { CreateTestRow(), CreateTestRow() };
				{
					Queries::FBuilderScope Scope = TedsInterface->CreateBuilderScope(Row);
					TedsInterface->ChangeColumns(Scope)
						.AddZeroed(FSubjectOf(Type, Objects[0])).OnRelationRow().AddData(MakeIntColumn(1)).CommitRelationRow()
						.AddZeroed(FSubjectOf(Type, Objects[1])).OnRelationRow().AddData(MakeIntColumn(2)).CommitRelationRow()
						.Commit();
					Queries::FBuilderScope Moved = MoveTemp(Scope);
				}

				TestRelationRowInt(Type, Row, Objects[0], 1);
				TestRelationRowInt(Type, Row, Objects[1], 2);
			});

			It("Staged scope moved before it applies keeps the relation row data", [this, MakeUniqueName, RegisterRelation,
				MakeIntColumn, TestRelationRowInt]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_RowDataMovedStaged")));
				const RowHandle Row = CreateTestRow();
				const TArray<RowHandle> Objects = { CreateTestRow(), CreateTestRow() };
				{
					Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
					TedsInterface->ChangeColumns(Scope)
						.AddZeroed(FSubjectOf(Type, Objects[0])).OnRelationRow().AddData(MakeIntColumn(1)).CommitRelationRow()
						.AddZeroed(FSubjectOf(Type, Objects[1])).OnRelationRow().AddData(MakeIntColumn(2)).CommitRelationRow()
						.Commit();
					Queries::FBuilderScope Moved = MoveTemp(Scope);
				}
				FTickableEditorObject::TickObjects(-1.f);

				TestRelationRowInt(Type, Row, Objects[0], 1);
				TestRelationRowInt(Type, Row, Objects[1], 2);
			});

			// ----- Leave order -----

			enum class ELeaveForm
			{
				Chain,
				Scope,
				StagedScope
			};

			struct FLeaveOrderCase
			{
				ELeaveForm Form;
				bool bFromProcessor;
				const TCHAR* Name;
			};

			const TArray<FLeaveOrderCase> LeaveOrderCases =
			{
				{ ELeaveForm::Chain, false, TEXT("Direct chain") },
				{ ELeaveForm::Scope, false, TEXT("Direct builder scope") },
				{ ELeaveForm::StagedScope, false, TEXT("Direct staged scope") },
				{ ELeaveForm::Chain, true, TEXT("Processor chain") },
				{ ELeaveForm::Scope, true, TEXT("Processor builder scope") },
				{ ELeaveForm::StagedScope, true, TEXT("Processor staged scope") },
			};

			// Removes the relation's tag from Target with the case's form, through any context ChangeColumns accepts.
			auto RemoveRelationByForm = [](auto& Context, RowHandle Target, RelationTypeHandle Type, ELeaveForm Form)
			{
				switch (Form)
				{
				case ELeaveForm::Scope:
				{
					Queries::FBuilderScope Scope = Context.CreateBuilderScope(Target);
					Context.ChangeColumns(Scope).Remove(Queries::TRelation(Type)).Commit();
					break;
				}
				case ELeaveForm::StagedScope:
				{
					Queries::FBuilderScope Scope = Context.CreateStagedBuilderScope(Target);
					Context.ChangeColumns(Scope).Remove(Queries::TRelation(Type)).Commit();
					break;
				}
				default:
					Context.ChangeColumns(Target).Remove(Queries::TRelation(Type)).Commit();
					break;
				}
			};

			for (const FLeaveOrderCase& Case : LeaveOrderCases)
			{
				It(FString::Printf(TEXT("%s leaves the pairs before the relation's tag is removed"), Case.Name),
					[this, Case, MakeUniqueName, RegisterRelation, HasRelationColumn, CreateRowsInOwnTable, RunInProcessor,
					RemoveRelationByForm]()
				{
					const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_LeaveOrder")));
					const TArray<RowHandle> TargetRows = CreateRowsInOwnTable(1, TEXT("TestTable_LeaveOrder"));
					const RowHandle Row = TargetRows[0];
					const RowHandle Object = CreateTestRow();
					const RowHandle Subject = CreateTestRow();
					TedsInterface->ChangeColumns(Row).AddZeroed(FSubjectOf(Type, Object)).AddZeroed(FObjectOf(Type, Subject)).Commit();

					// The tag's remove observer records whether the row still had a pair when its tag was removed.
					struct FObserved
					{
						int32 Calls = 0;
						bool bHadPair = false;
					};
					const TSharedRef<FObserved> Observed = MakeShared<FObserved>();
					RegisterTestQuery(
						Queries::Select(*FString::Printf(TEXT("Test leave order %s"), Case.Name),
							Queries::FObserver(Queries::FObserver::EEvent::Remove, TedsInterface->GetRelationTag(Type)),
							[this, Type, Row, Object, Subject, Observed](IQueryContext& Context, RowHandle Removed)
							{
								if (Removed == Row)
								{
									++Observed->Calls;
									Observed->bHadPair |=
										TedsInterface->HasRelation(Type, Row, Object) || TedsInterface->HasRelation(Type, Subject, Row);
								}
							})
						.Compile());

					if (Case.bFromProcessor)
					{
						RunInProcessor(TEXT("Test leave order"), TargetRows,
							[Type, Form = Case.Form, RemoveRelationByForm](IQueryContext& Context, FRowHandleArrayView Batch)
							{
								for (RowHandle Target : Batch)
								{
									RemoveRelationByForm(Context, Target, Type, Form);
								}
							});
					}
					else
					{
						RemoveRelationByForm(*TedsInterface, Row, Type, Case.Form);
						FTickableEditorObject::TickObjects(-1.f);
					}

					TestEqual("Tag's remove observer ran once for the row", Observed->Calls, 1);
					TestFalse("Pairs were gone when the tag was removed", Observed->bHadPair);
					TestFalse("Pair as subject is gone", TedsInterface->HasRelation(Type, Row, Object));
					TestFalse("Pair as object is gone", TedsInterface->HasRelation(Type, Subject, Row));
					TestFalse("Row has no relation column", HasRelationColumn(Row, Type));
				});
			}

			// ----- Changed columns -----

			auto MakeStampedParams = [](const FName& Name)
			{
				FRelationRegistrationParams Params;
				Params.Name = Name;
				Params.bEnableSubjectChangedColumn = true;
				Params.bEnableObjectChangedColumn = true;
				return Params;
			};

			auto RegisterWithParams = [this](const FRelationRegistrationParams& Params)
			{
				const RelationTypeHandle Handle = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Handle);
				return Handle;
			};

			auto HasColumn = [this](RowHandle Row, const UScriptStruct* Column)
			{
				return Column && TedsInterface->HasColumns(Row, TConstArrayView<const UScriptStruct*>(&Column, 1));
			};

			// Takes the changed columns off a row to simulate frame rollover, so only the next change shows.
			auto ClearStamps = [this](RelationTypeHandle Type, RowHandle Row)
			{
				TedsInterface->ChangeColumns(Row)
					.Remove(TedsInterface->GetRelationSubjectChangedColumn(Type))
					.Remove(TedsInterface->GetRelationObjectChangedColumn(Type))
					.Commit();
			};

			// Collects the rows that carry Column at the end of each tick, before the changed columns are cleaned up.
			auto WatchColumn = [this](const UScriptStruct* Column)
			{
				TSharedRef<TSet<RowHandle>> Watched = MakeShared<TSet<RowHandle>>();
				if (!TestNotNull("The watched column exists", Column))
				{
					return Watched;
				}
				RegisterTestQuery(
					Queries::Select(*FString::Printf(TEXT("Test watch %s"), *Column->GetName()),
						Queries::FProcessor(EQueryTickPhase::FrameEnd, TedsInterface->GetQueryTickGroupName(EQueryTickGroups::Update)),
						[Watched](IQueryContext& Context)
						{
							Watched->Append(Context.GetRowHandles());
						})
					.Where()
						.All(Column)
					.Compile());
				return Watched;
			};

			struct FStampedPairs
			{
				RowHandle Object = InvalidRowHandle;
				RowHandle Subject = InvalidRowHandle;
			};

			// Makes Row the subject of a new row and the object of another, then clears the stamps this left.
			auto MakeStampedPairs = [this, ClearStamps](RelationTypeHandle Type, RowHandle Row)
			{
				const FStampedPairs Pairs{ .Object = CreateTestRow(), .Subject = CreateTestRow() };
				TedsInterface->ChangeColumns(Row)
					.AddZeroed(FSubjectOf(Type, Pairs.Object))
					.AddZeroed(FObjectOf(Type, Pairs.Subject))
					.Commit();
				ClearStamps(Type, Row);
				ClearStamps(Type, Pairs.Object);
				ClearStamps(Type, Pairs.Subject);
				return Pairs;
			};

			struct FRemovalCase
			{
				Queries::ERelationMatch Match;
				const TCHAR* Name;
			};

			const TArray<FRemovalCase> RemovalCases =
			{
				{ Queries::ERelationMatch::IsIn, TEXT("IsIn") },
				{ Queries::ERelationMatch::SubjectOf, TEXT("SubjectOf") },
				{ Queries::ERelationMatch::ObjectOf, TEXT("ObjectOf") },
				{ Queries::ERelationMatch::HasObjects, TEXT("HasObjects") },
				{ Queries::ERelationMatch::HasSubjects, TEXT("HasSubjects") },
			};

			// Leaves the relations of the pairs that the case selects, through any context and target ChangeColumns accepts.
			auto LeaveByCase = [](auto& Context, auto&& Target, RelationTypeHandle Type, const FStampedPairs& Pairs,
				const FRemovalCase& Case)
			{
				switch (Case.Match)
				{
				case Queries::ERelationMatch::SubjectOf:
					Context.ChangeColumns(Target).Remove(FSubjectOf(Type, Pairs.Object)).Commit();
					break;
				case Queries::ERelationMatch::ObjectOf:
					Context.ChangeColumns(Target).Remove(FObjectOf(Type, Pairs.Subject)).Commit();
					break;
				case Queries::ERelationMatch::HasObjects:
					Context.ChangeColumns(Target).Remove(Queries::TRelation<Queries::ERelationMatch::HasObjects>(Type)).Commit();
					break;
				case Queries::ERelationMatch::HasSubjects:
					Context.ChangeColumns(Target).Remove(Queries::TRelation<Queries::ERelationMatch::HasSubjects>(Type)).Commit();
					break;
				default:
					Context.ChangeColumns(Target).Remove(Queries::TRelation(Type)).Commit();
					break;
				}
			};

			auto TestRemovalStamps = [this](RelationTypeHandle Type, RowHandle Row, const FStampedPairs& Pairs, const FRemovalCase& Case,
				const TSet<RowHandle>& SubjectStamped, const TSet<RowHandle>& ObjectStamped)
			{
				const FString Prefix = FString(Case.Name) + TEXT(": ");
				const bool bLeavesAsSubject = Case.Match == Queries::ERelationMatch::IsIn
					|| Case.Match == Queries::ERelationMatch::SubjectOf
					|| Case.Match == Queries::ERelationMatch::HasObjects;
				const bool bLeavesAsObject = Case.Match == Queries::ERelationMatch::IsIn
					|| Case.Match == Queries::ERelationMatch::ObjectOf
					|| Case.Match == Queries::ERelationMatch::HasSubjects;
				if (bLeavesAsSubject)
				{
					TestFalse(Prefix + TEXT("pair as subject is gone"), TedsInterface->HasRelation(Type, Row, Pairs.Object));
					TestTrue(Prefix + TEXT("row is stamped as subject"), SubjectStamped.Contains(Row));
					TestTrue(Prefix + TEXT("its object is stamped"), ObjectStamped.Contains(Pairs.Object));
				}
				else
				{
					TestTrue(Prefix + TEXT("pair as subject is kept"), TedsInterface->HasRelation(Type, Row, Pairs.Object));
				}
				if (bLeavesAsObject)
				{
					TestFalse(Prefix + TEXT("pair as object is gone"), TedsInterface->HasRelation(Type, Pairs.Subject, Row));
					TestTrue(Prefix + TEXT("row is stamped as object"), ObjectStamped.Contains(Row));
					TestTrue(Prefix + TEXT("its subject is stamped"), SubjectStamped.Contains(Pairs.Subject));
				}
				else
				{
					TestTrue(Prefix + TEXT("pair as object is kept"), TedsInterface->HasRelation(Type, Pairs.Subject, Row));
				}
			};

			// Gathers which of Candidates carry Column right now.
			auto CollectStamped = [HasColumn](const UScriptStruct* Column, const TArray<RowHandle>& Candidates)
			{
				TSet<RowHandle> Stamped;
				for (RowHandle Candidate : Candidates)
				{
					if (HasColumn(Candidate, Column))
					{
						Stamped.Add(Candidate);
					}
				}
				return Stamped;
			};

			It("Changed columns are stamped for relations added with ObjectOf", [this, MakeUniqueName, MakeStampedParams,
				RegisterWithParams, HasColumn]()
			{
				const RelationTypeHandle Type = RegisterWithParams(MakeStampedParams(MakeUniqueName(TEXT("TestRel_StampObjectOf"))));
				const RowHandle Row = CreateTestRow();
				const RowHandle Subject = CreateTestRow();

				TedsInterface->ChangeColumns(Row).AddZeroed(FObjectOf(Type, Subject)).Commit();

				TestTrue("Subject is stamped", HasColumn(Subject, TedsInterface->GetRelationSubjectChangedColumn(Type)));
				TestTrue("Target row is stamped as object", HasColumn(Row, TedsInterface->GetRelationObjectChangedColumn(Type)));
			});

			It("Changed columns are stamped for relations a processor adds", [this, MakeUniqueName, MakeStampedParams,
				RegisterWithParams, WatchColumn, CreateRowsInOwnTable, RunInProcessor]()
			{
				const RelationTypeHandle Type = RegisterWithParams(MakeStampedParams(MakeUniqueName(TEXT("TestRel_StampProcessor"))));
				const TArray<RowHandle> ProcessorRows = CreateRowsInOwnTable(2, TEXT("TestTable_StampProcessor"));
				const RowHandle Parent = CreateTestRow();
				const TSharedRef<TSet<RowHandle>> SubjectStamped = WatchColumn(TedsInterface->GetRelationSubjectChangedColumn(Type));
				const TSharedRef<TSet<RowHandle>> ObjectStamped = WatchColumn(TedsInterface->GetRelationObjectChangedColumn(Type));

				RunInProcessor(TEXT("Test changed columns of relations added from a processor"), ProcessorRows,
					[Type, Parent](IQueryContext& Context, FRowHandleArrayView Batch)
					{
						Context.ChangeColumns(Batch).AddZeroed(FSubjectOf(Type, Parent)).Commit();
					});

				for (RowHandle Row : ProcessorRows)
				{
					TestTrue("Subject is stamped", SubjectStamped->Contains(Row));
				}
				TestTrue("Object is stamped", ObjectStamped->Contains(Parent));
			});

			It("Changed columns are stamped for relations a staged scope adds", [this, MakeUniqueName, MakeStampedParams,
				RegisterWithParams, WatchColumn]()
			{
				const RelationTypeHandle Type = RegisterWithParams(MakeStampedParams(MakeUniqueName(TEXT("TestRel_StampStaged"))));
				const TArray<RowHandle> Children = { CreateTestRow(), CreateTestRow() };
				const RowHandle Parent = CreateTestRow();
				const TSharedRef<TSet<RowHandle>> SubjectStamped = WatchColumn(TedsInterface->GetRelationSubjectChangedColumn(Type));
				const TSharedRef<TSet<RowHandle>> ObjectStamped = WatchColumn(TedsInterface->GetRelationObjectChangedColumn(Type));
				{
					Queries::FBatchBuilderScope Scope =
						TedsInterface->CreateStagedBuilderScope(FRowHandleArrayView(Children, FRowHandleArrayView::EFlags::None));
					TedsInterface->ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, Parent)).Commit();
				}
				FTickableEditorObject::TickObjects(-1.f);

				for (RowHandle Child : Children)
				{
					TestTrue("Subject is stamped", SubjectStamped->Contains(Child));
				}
				TestTrue("Object is stamped", ObjectStamped->Contains(Parent));
			});

			It("A new pair overrides a removal of its changed column in the same operation", [this, MakeUniqueName, MakeStampedParams,
				RegisterWithParams, WatchColumn]()
			{
				const RelationTypeHandle Type = RegisterWithParams(MakeStampedParams(MakeUniqueName(TEXT("TestRel_StampOverridesRemoval"))));
				const UScriptStruct* SubjectChanged = TedsInterface->GetRelationSubjectChangedColumn(Type);
				const RowHandle RemovedBefore = CreateTestRow();
				const RowHandle RemovedAfter = CreateTestRow();
				const RowHandle Staged = CreateTestRow();
				const RowHandle Object = CreateTestRow();
				const TSharedRef<TSet<RowHandle>> SubjectStamped = WatchColumn(SubjectChanged);

				TedsInterface->ChangeColumns(RemovedBefore).Remove(SubjectChanged).AddZeroed(FSubjectOf(Type, Object)).Commit();
				TedsInterface->ChangeColumns(RemovedAfter).AddZeroed(FSubjectOf(Type, Object)).Remove(SubjectChanged).Commit();
				{
					// Chains in one scope share its operation.
					Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Staged);
					TedsInterface->ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, Object)).Commit();
					TedsInterface->ChangeColumns(Scope).Remove(SubjectChanged).Commit();
				}
				FTickableEditorObject::TickObjects(-1.f);

				const RowHandle Subjects[] = { RemovedBefore, RemovedAfter, Staged };
				for (const RowHandle Subject : Subjects)
				{
					TestTrue("Pair exists", TedsInterface->HasRelation(Type, Subject, Object));
					TestTrue("Subject is stamped", SubjectStamped->Contains(Subject));
				}
			});

			for (const FRemovalCase& Case : RemovalCases)
			{
				It(FString::Printf(TEXT("Remove with %s stamps the changed columns of the pairs it leaves"), Case.Name),
					[this, Case, MakeUniqueName, MakeStampedParams, RegisterWithParams, MakeStampedPairs, LeaveByCase, TestRemovalStamps,
					CollectStamped]()
				{
					const RelationTypeHandle Type = RegisterWithParams(MakeStampedParams(MakeUniqueName(TEXT("TestRel_StampLeave"))));
					const RowHandle Row = CreateTestRow();
					const FStampedPairs Pairs = MakeStampedPairs(Type, Row);

					LeaveByCase(*TedsInterface, Row, Type, Pairs, Case);

					const TArray<RowHandle> Candidates = { Row, Pairs.Object, Pairs.Subject };
					TestRemovalStamps(Type, Row, Pairs, Case,
						CollectStamped(TedsInterface->GetRelationSubjectChangedColumn(Type), Candidates),
						CollectStamped(TedsInterface->GetRelationObjectChangedColumn(Type), Candidates));
				});
			}

			It("Processor stamps the changed columns of the pairs every form of Remove leaves", [this, MakeUniqueName, MakeStampedParams,
				RegisterWithParams, WatchColumn, MakeStampedPairs, RemovalCases, LeaveByCase, TestRemovalStamps, CreateRowsInOwnTable,
				RunInProcessor]()
			{
				const RelationTypeHandle Type =
					RegisterWithParams(MakeStampedParams(MakeUniqueName(TEXT("TestRel_StampLeaveProcessor"))));
				const TArray<RowHandle> ProcessorRows = CreateRowsInOwnTable(RemovalCases.Num(), TEXT("TestTable_StampLeaveProcessor"));
				TArray<FStampedPairs> Pairs;
				for (RowHandle Row : ProcessorRows)
				{
					Pairs.Add(MakeStampedPairs(Type, Row));
				}
				const TSharedRef<TSet<RowHandle>> SubjectStamped = WatchColumn(TedsInterface->GetRelationSubjectChangedColumn(Type));
				const TSharedRef<TSet<RowHandle>> ObjectStamped = WatchColumn(TedsInterface->GetRelationObjectChangedColumn(Type));

				RunInProcessor(TEXT("Test changed columns of relations left from a processor"), ProcessorRows,
					[Type, ProcessorRows, Pairs, RemovalCases, LeaveByCase](IQueryContext& Context, FRowHandleArrayView Batch)
					{
						for (RowHandle Row : Batch)
						{
							const int32 Index = ProcessorRows.IndexOfByKey(Row);
							LeaveByCase(Context, Row, Type, Pairs[Index], RemovalCases[Index]);
						}
					});

				for (int32 Index = 0; Index < ProcessorRows.Num(); ++Index)
				{
					TestRemovalStamps(Type, ProcessorRows[Index], Pairs[Index], RemovalCases[Index], *SubjectStamped, *ObjectStamped);
				}
			});

			It("Staged scopes stamp the changed columns of the pairs every form of Remove leaves", [this, MakeUniqueName,
				MakeStampedParams, RegisterWithParams, WatchColumn, MakeStampedPairs, RemovalCases, LeaveByCase, TestRemovalStamps]()
			{
				const RelationTypeHandle Type = RegisterWithParams(MakeStampedParams(MakeUniqueName(TEXT("TestRel_StampLeaveStaged"))));
				TArray<RowHandle> Targets;
				TArray<FStampedPairs> Pairs;
				for (int32 Index = 0; Index < RemovalCases.Num(); ++Index)
				{
					Targets.Add(CreateTestRow());
					Pairs.Add(MakeStampedPairs(Type, Targets.Last()));
				}
				const TSharedRef<TSet<RowHandle>> SubjectStamped = WatchColumn(TedsInterface->GetRelationSubjectChangedColumn(Type));
				const TSharedRef<TSet<RowHandle>> ObjectStamped = WatchColumn(TedsInterface->GetRelationObjectChangedColumn(Type));

				for (int32 Index = 0; Index < Targets.Num(); ++Index)
				{
					Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Targets[Index]);
					LeaveByCase(*TedsInterface, Scope, Type, Pairs[Index], RemovalCases[Index]);
				}
				FTickableEditorObject::TickObjects(-1.f);

				for (int32 Index = 0; Index < Targets.Num(); ++Index)
				{
					TestRemovalStamps(Type, Targets[Index], Pairs[Index], RemovalCases[Index], *SubjectStamped, *ObjectStamped);
				}
			});

			// Makes Row the subject of a new row and nothing else, then clears the stamps this left.
			auto MakeSubjectOnlyPair = [this, ClearStamps](RelationTypeHandle Type, RowHandle Row)
			{
				const RowHandle Object = CreateTestRow();
				TedsInterface->ChangeColumns(Row).AddZeroed(FSubjectOf(Type, Object)).Commit();
				ClearStamps(Type, Row);
				ClearStamps(Type, Object);
				return Object;
			};

			// Only IsIn leaves the row's pair. The others name a role the row has no pair in, or a pair that doesn't exist.
			const TArray<FRemovalCase> NoPairCases =
			{
				{ Queries::ERelationMatch::IsIn, TEXT("IsIn") },
				{ Queries::ERelationMatch::SubjectOf, TEXT("SubjectOf") },
				{ Queries::ERelationMatch::ObjectOf, TEXT("ObjectOf") },
				{ Queries::ERelationMatch::HasSubjects, TEXT("HasSubjects") },
			};

			// Checks that Row, the subject of Object and nothing else, and Object are only stamped for the pair Row left.
			auto TestNoPairStamps = [this](RelationTypeHandle Type, RowHandle Row, RowHandle Object, RowHandle Unrelated,
				const FRemovalCase& Case, const TSet<RowHandle>& SubjectStamped, const TSet<RowHandle>& ObjectStamped)
			{
				const FString Prefix = FString(Case.Name) + TEXT(": ");
				const bool bLeavesPair = Case.Match == Queries::ERelationMatch::IsIn;
				TestEqual(Prefix + TEXT("pair is only left by IsIn"), TedsInterface->HasRelation(Type, Row, Object), !bLeavesPair);
				TestEqual(Prefix + TEXT("row is only stamped as subject for the pair it left"), SubjectStamped.Contains(Row), bLeavesPair);
				TestFalse(Prefix + TEXT("row isn't stamped as object"), ObjectStamped.Contains(Row));
				TestEqual(Prefix + TEXT("object is only stamped as object for the pair the row left"), ObjectStamped.Contains(Object),
					bLeavesPair);
				TestFalse(Prefix + TEXT("object isn't stamped as subject"), SubjectStamped.Contains(Object));
				TestFalse(Prefix + TEXT("unrelated row isn't stamped"),
					SubjectStamped.Contains(Unrelated) || ObjectStamped.Contains(Unrelated));
			};

			for (const FRemovalCase& Case : NoPairCases)
			{
				It(FString::Printf(TEXT("Remove with %s only stamps the roles the row had a pair in"), Case.Name),
					[this, Case, MakeUniqueName, MakeStampedParams, RegisterWithParams, MakeSubjectOnlyPair, LeaveByCase, TestNoPairStamps,
					CollectStamped]()
				{
					const RelationTypeHandle Type = RegisterWithParams(MakeStampedParams(MakeUniqueName(TEXT("TestRel_StampNoPair"))));
					const RowHandle Row = CreateTestRow();
					const RowHandle Object = MakeSubjectOnlyPair(Type, Row);
					const RowHandle Unrelated = CreateTestRow();

					LeaveByCase(*TedsInterface, Row, Type, FStampedPairs{ .Object = Unrelated, .Subject = Unrelated }, Case);

					const TArray<RowHandle> Candidates = { Row, Object, Unrelated };
					TestNoPairStamps(Type, Row, Object, Unrelated, Case,
						CollectStamped(TedsInterface->GetRelationSubjectChangedColumn(Type), Candidates),
						CollectStamped(TedsInterface->GetRelationObjectChangedColumn(Type), Candidates));
				});
			}

			It("Remove on a batch only stamps the rows that had a pair", [this, MakeUniqueName, MakeStampedParams, RegisterWithParams,
				MakeSubjectOnlyPair, HasColumn]()
			{
				const RelationTypeHandle Type = RegisterWithParams(MakeStampedParams(MakeUniqueName(TEXT("TestRel_StampNoPairBatch"))));
				const TArray<RowHandle> BatchRows = { CreateTestRow(), CreateTestRow() };
				MakeSubjectOnlyPair(Type, BatchRows[0]);
				TedsInterface->ChangeColumns(BatchRows[1]).AddZeroed(Queries::TRelation(Type)).Commit();

				TedsInterface->ChangeColumns(FRowHandleArrayView(BatchRows, FRowHandleArrayView::EFlags::None))
					.Remove(Queries::TRelation(Type))
					.Commit();

				const UScriptStruct* SubjectChanged = TedsInterface->GetRelationSubjectChangedColumn(Type);
				const UScriptStruct* ObjectChanged = TedsInterface->GetRelationObjectChangedColumn(Type);
				TestTrue("Row with a pair is stamped as subject", HasColumn(BatchRows[0], SubjectChanged));
				TestFalse("Row with a pair isn't stamped as object", HasColumn(BatchRows[0], ObjectChanged));
				TestFalse("Row without a pair isn't stamped",
					HasColumn(BatchRows[1], SubjectChanged) || HasColumn(BatchRows[1], ObjectChanged));
			});

			It("Removing a changed column in the change that leaves a pair keeps it on the rows that left one", [this, MakeUniqueName,
				MakeStampedParams, RegisterWithParams, MakeSubjectOnlyPair, HasColumn]()
			{
				const RelationTypeHandle Type = RegisterWithParams(MakeStampedParams(MakeUniqueName(TEXT("TestRel_StampAndRemove"))));
				const UScriptStruct* SubjectChanged = TedsInterface->GetRelationSubjectChangedColumn(Type);

				// Every row of the change leaves a pair.
				const RowHandle Single = CreateTestRow();
				const RowHandle SingleObject = MakeSubjectOnlyPair(Type, Single);
				TedsInterface->ChangeColumns(Single).Remove(FSubjectOf(Type, SingleObject)).Remove(SubjectChanged).Commit();
				TestTrue("A row that left a pair is stamped", HasColumn(Single, SubjectChanged));

				// Only one row of the change leaves a pair, and the other one has the changed column already.
				const TArray<RowHandle> BatchRows = { CreateTestRow(), CreateTestRow() };
				MakeSubjectOnlyPair(Type, BatchRows[0]);
				TedsInterface->AddColumns(BatchRows[1], MakeConstArrayView(&SubjectChanged, 1));
				TedsInterface->ChangeColumns(FRowHandleArrayView(BatchRows, FRowHandleArrayView::EFlags::None))
					.Remove(Queries::TRelation(Type))
					.Remove(SubjectChanged)
					.Commit();
				TestTrue("The batch row that left a pair is stamped", HasColumn(BatchRows[0], SubjectChanged));
				TestFalse("The other batch row loses the column", HasColumn(BatchRows[1], SubjectChanged));
			});

			It("A staged scope removing a changed column in the change that leaves a pair keeps it on the row", [this, MakeUniqueName,
				MakeStampedParams, RegisterWithParams, MakeSubjectOnlyPair, WatchColumn]()
			{
				const RelationTypeHandle Type = RegisterWithParams(MakeStampedParams(MakeUniqueName(TEXT("TestRel_StampAndRemoveStaged"))));
				const UScriptStruct* SubjectChanged = TedsInterface->GetRelationSubjectChangedColumn(Type);
				const RowHandle Row = CreateTestRow();
				const RowHandle Object = MakeSubjectOnlyPair(Type, Row);
				const TSharedRef<TSet<RowHandle>> SubjectStamped = WatchColumn(SubjectChanged);

				{
					Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
					TedsInterface->ChangeColumns(Scope).Remove(FSubjectOf(Type, Object)).Remove(SubjectChanged).Commit();
				}
				FTickableEditorObject::TickObjects(-1.f);

				TestTrue("The row that left a pair is stamped", SubjectStamped->Contains(Row));
			});

			It("Processor only stamps the roles the rows had a pair in", [this, MakeUniqueName, MakeStampedParams, RegisterWithParams,
				WatchColumn, MakeSubjectOnlyPair, NoPairCases, LeaveByCase, TestNoPairStamps, CreateRowsInOwnTable, RunInProcessor]()
			{
				const RelationTypeHandle Type =
					RegisterWithParams(MakeStampedParams(MakeUniqueName(TEXT("TestRel_StampNoPairProcessor"))));
				const TArray<RowHandle> ProcessorRows = CreateRowsInOwnTable(NoPairCases.Num(), TEXT("TestTable_StampNoPairProcessor"));
				TArray<RowHandle> Objects;
				for (RowHandle Row : ProcessorRows)
				{
					Objects.Add(MakeSubjectOnlyPair(Type, Row));
				}
				const RowHandle Unrelated = CreateTestRow();
				const TSharedRef<TSet<RowHandle>> SubjectStamped = WatchColumn(TedsInterface->GetRelationSubjectChangedColumn(Type));
				const TSharedRef<TSet<RowHandle>> ObjectStamped = WatchColumn(TedsInterface->GetRelationObjectChangedColumn(Type));

				RunInProcessor(TEXT("Test changed columns of roles without a pair left from a processor"), ProcessorRows,
					[Type, ProcessorRows, Unrelated, NoPairCases, LeaveByCase](IQueryContext& Context, FRowHandleArrayView Batch)
					{
						for (RowHandle Row : Batch)
						{
							const int32 Index = ProcessorRows.IndexOfByKey(Row);
							LeaveByCase(Context, Row, Type, FStampedPairs{ .Object = Unrelated, .Subject = Unrelated }, NoPairCases[Index]);
						}
					});

				for (int32 Index = 0; Index < ProcessorRows.Num(); ++Index)
				{
					TestNoPairStamps(Type, ProcessorRows[Index], Objects[Index], Unrelated, NoPairCases[Index], *SubjectStamped,
						*ObjectStamped);
				}
			});

			It("Staged scopes only stamp the roles the rows had a pair in", [this, MakeUniqueName, MakeStampedParams, RegisterWithParams,
				WatchColumn, MakeSubjectOnlyPair, NoPairCases, LeaveByCase, TestNoPairStamps]()
			{
				const RelationTypeHandle Type = RegisterWithParams(MakeStampedParams(MakeUniqueName(TEXT("TestRel_StampNoPairStaged"))));
				TArray<RowHandle> Targets;
				TArray<RowHandle> Objects;
				for (int32 Index = 0; Index < NoPairCases.Num(); ++Index)
				{
					Targets.Add(CreateTestRow());
					Objects.Add(MakeSubjectOnlyPair(Type, Targets.Last()));
				}
				const RowHandle Unrelated = CreateTestRow();
				const TSharedRef<TSet<RowHandle>> SubjectStamped = WatchColumn(TedsInterface->GetRelationSubjectChangedColumn(Type));
				const TSharedRef<TSet<RowHandle>> ObjectStamped = WatchColumn(TedsInterface->GetRelationObjectChangedColumn(Type));

				for (int32 Index = 0; Index < Targets.Num(); ++Index)
				{
					Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Targets[Index]);
					LeaveByCase(*TedsInterface, Scope, Type, FStampedPairs{ .Object = Unrelated, .Subject = Unrelated },
						NoPairCases[Index]);
				}
				FTickableEditorObject::TickObjects(-1.f);

				for (int32 Index = 0; Index < Targets.Num(); ++Index)
				{
					TestNoPairStamps(Type, Targets[Index], Objects[Index], Unrelated, NoPairCases[Index], *SubjectStamped, *ObjectStamped);
				}
			});

			It("Direct ChangeColumns stamps a row that has the relation's tag when it creates pairs", [this, MakeUniqueName,
				MakeStampedParams, RegisterWithParams, HasColumn, ClearStamps]()
			{
				const RelationTypeHandle Type = RegisterWithParams(MakeStampedParams(MakeUniqueName(TEXT("TestRel_StampDirectCreate"))));
				const RowHandle Row = CreateTestRow();
				const RowHandle Parent = CreateTestRow();
				const RowHandle Child = CreateTestRow();
				TedsInterface->ChangeColumns(Row).AddZeroed(Queries::TRelation(Type)).Commit();
				ClearStamps(Type, Row);

				TedsInterface->ChangeColumns(Row)
					.AddZeroed(FSubjectOf(Type, Parent))
					.AddZeroed(FObjectOf(Type, Child))
					.Commit();

				TestTrue("Pair as subject is created", TedsInterface->HasRelation(Type, Row, Parent));
				TestTrue("Pair as object is created", TedsInterface->HasRelation(Type, Child, Row));
				TestTrue("Row is stamped as subject", HasColumn(Row, TedsInterface->GetRelationSubjectChangedColumn(Type)));
				TestTrue("Row is stamped as object", HasColumn(Row, TedsInterface->GetRelationObjectChangedColumn(Type)));
			});

			It("Processor ChangeColumns stamps rows that have the relation's tag when it creates pairs", [this, MakeUniqueName,
				MakeStampedParams, RegisterWithParams, WatchColumn, ClearStamps, CreateRowsInOwnTable, RunInProcessor]()
			{
				const RelationTypeHandle Type =
					RegisterWithParams(MakeStampedParams(MakeUniqueName(TEXT("TestRel_StampProcessorCreate"))));
				const TArray<RowHandle> ProcessorRows = CreateRowsInOwnTable(2, TEXT("TestTable_StampProcessorCreate"));
				const RowHandle Parent = CreateTestRow();
				for (RowHandle Row : ProcessorRows)
				{
					TedsInterface->ChangeColumns(Row).AddZeroed(Queries::TRelation(Type)).Commit();
					ClearStamps(Type, Row);
				}
				const TSharedRef<TSet<RowHandle>> SubjectStamped = WatchColumn(TedsInterface->GetRelationSubjectChangedColumn(Type));

				RunInProcessor(TEXT("Test changed columns of relations a processor creates for rows with the tag"), ProcessorRows,
					[Type, Parent](IQueryContext& Context, FRowHandleArrayView Batch)
					{
						Context.ChangeColumns(Batch).AddZeroed(FSubjectOf(Type, Parent)).Commit();
					});

				for (RowHandle Row : ProcessorRows)
				{
					TestTrue("Pair is created", TedsInterface->HasRelation(Type, Row, Parent));
					TestTrue("Row is stamped as subject", SubjectStamped->Contains(Row));
				}
			});

			It("A staged pair exists when the observer of the other row's changed column runs", [this, MakeUniqueName,
				MakeStampedParams, RegisterWithParams]()
			{
				const RelationTypeHandle Type = RegisterWithParams(MakeStampedParams(MakeUniqueName(TEXT("TestRel_StagedStampObserver"))));
				const RowHandle Row = CreateTestRow();
				const RowHandle Parent = CreateTestRow();

				// The add observer of the parent's changed column records whether the pair existed when it ran.
				struct FObserved
				{
					int32 Calls = 0;
					bool bHadPair = false;
				};
				const TSharedRef<FObserved> Observed = MakeShared<FObserved>();
				RegisterTestQuery(
					Queries::Select(TEXT("Test staged pair exists for the changed column observer"),
						Queries::FObserver(Queries::FObserver::EEvent::Add, TedsInterface->GetRelationObjectChangedColumn(Type)),
						[this, Type, Row, Parent, Observed](IQueryContext& Context, RowHandle Added)
						{
							if (Added == Parent)
							{
								++Observed->Calls;
								Observed->bHadPair |= TedsInterface->HasRelation(Type, Row, Parent);
							}
						})
					.Compile());

				{
					Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
					TedsInterface->ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, Parent)).Commit();
				}
				FTickableEditorObject::TickObjects(-1.f);

				TestEqual("Observer runs once", Observed->Calls, 1);
				TestTrue("Pair exists when the observer runs", Observed->bHadPair);
			});

			It("A pair staged while a staged leave destroys a relation row exists when its changed column observer runs", [this,
				MakeUniqueName, MakeStampedParams, RegisterWithParams]()
			{
				const RelationTypeHandle Type = RegisterWithParams(MakeStampedParams(MakeUniqueName(TEXT("TestRel_StagedFromLeave"))));
				const RowHandle Row = CreateTestRow();
				const RowHandle OldParent = CreateTestRow();
				const RowHandle Other = CreateTestRow();
				const RowHandle NewParent = CreateTestRow();
				TedsInterface->ChangeColumns(Row)
					.AddZeroed(FSubjectOf(Type, OldParent))
						.OnRelationRow()
							.AddZeroed<FTestTagColumnA>()
						.CommitRelationRow()
					.Commit();
				const RowHandle RelationRow = TedsInterface->FindRelation(Type, Row, OldParent);

				// Destroying the relation row stages a pair for another row.
				RegisterTestQuery(
					Queries::Select(TEXT("Test stage a pair when a relation row goes"),
						Queries::FObserver(Queries::FObserver::EEvent::Remove, FTestTagColumnA::StaticStruct()),
						[Type, RelationRow, Other, NewParent](IQueryContext& Context, RowHandle Removed)
						{
							if (Removed == RelationRow)
							{
								Queries::FBuilderScope Scope = Context.CreateStagedBuilderScope(Other);
								Context.ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, NewParent)).Commit();
							}
						})
					.Compile());

				// The add observer of the other row's changed column records whether its pair existed when it ran.
				struct FObserved
				{
					int32 Calls = 0;
					bool bHadPair = false;
				};
				const TSharedRef<FObserved> Observed = MakeShared<FObserved>();
				RegisterTestQuery(
					Queries::Select(TEXT("Test pair staged from a leave exists for the changed column observer"),
						Queries::FObserver(Queries::FObserver::EEvent::Add, TedsInterface->GetRelationSubjectChangedColumn(Type)),
						[this, Type, Other, NewParent, Observed](IQueryContext& Context, RowHandle Added)
						{
							if (Added == Other)
							{
								++Observed->Calls;
								Observed->bHadPair |= TedsInterface->HasRelation(Type, Other, NewParent);
							}
						})
					.Compile());

				{
					Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
					TedsInterface->ChangeColumns(Scope).Remove(FSubjectOf(Type, OldParent)).Commit();
				}
				FTickableEditorObject::TickObjects(-1.f);

				TestTrue("The staged pair is created", TedsInterface->HasRelation(Type, Other, NewParent));
				TestEqual("Observer runs once", Observed->Calls, 1);
				TestTrue("Pair exists when the observer runs", Observed->bHadPair);
			});

			It("A leave staged while a staged leave destroys a relation row cancels a pair staged before it", [this, MakeUniqueName,
				MakeStampedParams, RegisterWithParams, HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterWithParams(MakeStampedParams(MakeUniqueName(TEXT("TestRel_LeaveFromLeave"))));
				const RowHandle Row = CreateTestRow();
				const RowHandle OldParent = CreateTestRow();
				const RowHandle Other = CreateTestRow();
				const RowHandle NewParent = CreateTestRow();
				TedsInterface->ChangeColumns(Row)
					.AddZeroed(FSubjectOf(Type, OldParent))
						.OnRelationRow()
							.AddZeroed<FTestTagColumnA>()
						.CommitRelationRow()
					.Commit();
				const RowHandle RelationRow = TedsInterface->FindRelation(Type, Row, OldParent);

				// Destroying the relation row stages a leave for the pair the other row staged in the same flush.
				RegisterTestQuery(
					Queries::Select(TEXT("Test stage a leave when a relation row goes"),
						Queries::FObserver(Queries::FObserver::EEvent::Remove, FTestTagColumnA::StaticStruct()),
						[Type, RelationRow, Other, NewParent](IQueryContext& Context, RowHandle Removed)
						{
							if (Removed == RelationRow)
							{
								Queries::FBuilderScope Scope = Context.CreateStagedBuilderScope(Other);
								Context.ChangeColumns(Scope).Remove(FSubjectOf(Type, NewParent)).Commit();
							}
						})
					.Compile());

				{
					Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Row);
					TedsInterface->ChangeColumns(Scope).Remove(FSubjectOf(Type, OldParent)).Commit();
				}
				{
					Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Other);
					TedsInterface->ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, NewParent)).Commit();
				}
				FTickableEditorObject::TickObjects(-1.f);

				TestFalse("The row left its old parent", TedsInterface->HasRelation(Type, Row, OldParent));
				TestFalse("The later leave cancels the staged pair", TedsInterface->HasRelation(Type, Other, NewParent));
				TestFalse("The new parent doesn't get the tag without a pair", HasRelationColumn(NewParent, Type));
			});

			It("A pair from a processor exists when the observer of the other row's changed column runs", [this, MakeUniqueName,
				MakeStampedParams, RegisterWithParams, CreateRowsInOwnTable, RunInProcessor]()
			{
				const RelationTypeHandle Type =
					RegisterWithParams(MakeStampedParams(MakeUniqueName(TEXT("TestRel_ProcessorStampObserver"))));
				const TArray<RowHandle> ProcessorRows = CreateRowsInOwnTable(1, TEXT("TestTable_ProcessorStampObserver"));
				const RowHandle Row = ProcessorRows[0];
				const RowHandle Parent = CreateTestRow();

				// The add observer of the parent's changed column records whether the pair existed when it ran.
				struct FObserved
				{
					int32 Calls = 0;
					bool bHadPair = false;
				};
				const TSharedRef<FObserved> Observed = MakeShared<FObserved>();
				RegisterTestQuery(
					Queries::Select(TEXT("Test processor pair exists for the changed column observer"),
						Queries::FObserver(Queries::FObserver::EEvent::Add, TedsInterface->GetRelationObjectChangedColumn(Type)),
						[this, Type, Row, Parent, Observed](IQueryContext& Context, RowHandle Added)
						{
							if (Added == Parent)
							{
								++Observed->Calls;
								Observed->bHadPair |= TedsInterface->HasRelation(Type, Row, Parent);
							}
						})
					.Compile());

				RunInProcessor(TEXT("Test processor pair for the changed column observer"), ProcessorRows,
					[Type, Parent](IQueryContext& Context, FRowHandleArrayView Batch)
					{
						Context.ChangeColumns(Batch).AddZeroed(FSubjectOf(Type, Parent)).Commit();
					});

				TestEqual("Observer runs once", Observed->Calls, 1);
				TestTrue("Pair exists when the observer runs", Observed->bHadPair);
			});

			It("A change an observer stages during a direct relation call is applied when the call returns", [this, MakeUniqueName,
				MakeStampedParams, RegisterWithParams]()
			{
				const RelationTypeHandle Type = RegisterWithParams(MakeStampedParams(MakeUniqueName(TEXT("TestRel_DirectCallFlush"))));

				// The add observer of the objects' changed column stages a column on them, which the next flush applies.
				RegisterTestQuery(
					Queries::Select(TEXT("Test direct relation call stages from the changed column observer"),
						Queries::FObserver(Queries::FObserver::EEvent::Add, TedsInterface->GetRelationObjectChangedColumn(Type)),
						[](IQueryContext& Context, RowHandle Added)
						{
							Queries::FBuilderScope Scope = Context.CreateStagedBuilderScope(Added);
							Context.ChangeColumns(Scope).AddZeroed<FTestColumnA>().Commit();
						})
					.Compile());

				const RowHandle Object = CreateTestRow();
				TedsInterface->CreateRelation(Type, CreateTestRow(), Object);
				TestTrue("CreateRelation applied the staged change", TedsInterface->HasColumns<FTestColumnA>(Object));

				const RowHandle BatchObject = CreateTestRow();
				const RowHandle Subjects[] = { CreateTestRow(), CreateTestRow() };
				const RowHandle Objects[] = { BatchObject, BatchObject };
				TedsInterface->BatchCreateRelations(Type, Subjects, Objects, nullptr);
				TestTrue("BatchCreateRelations applied the staged change", TedsInterface->HasColumns<FTestColumnA>(BatchObject));
			});

			// ----- Exclusive replacement -----

			It("A pair for an exclusive object slot stamps the object that loses it", [this, MakeUniqueName, MakeStampedParams,
				RegisterWithParams, HasColumn, ClearStamps]()
			{
				FRelationRegistrationParams Params = MakeStampedParams(MakeUniqueName(TEXT("TestRel_ReplaceObject")));
				Params.Traits.Object.bExclusive = true;
				const RelationTypeHandle Type = RegisterWithParams(Params);
				const RowHandle Child = CreateTestRow();
				const RowHandle OldParent = CreateTestRow();
				const RowHandle NewParent = CreateTestRow();
				TedsInterface->ChangeColumns(Child).AddZeroed(FSubjectOf(Type, OldParent)).Commit();
				ClearStamps(Type, Child);
				ClearStamps(Type, OldParent);

				TedsInterface->ChangeColumns(Child).AddZeroed(FSubjectOf(Type, NewParent)).Commit();

				TestFalse("Old pair is gone", TedsInterface->HasRelation(Type, Child, OldParent));
				TestTrue("New pair exists", TedsInterface->HasRelation(Type, Child, NewParent));
				TestTrue("Old object is stamped", HasColumn(OldParent, TedsInterface->GetRelationObjectChangedColumn(Type)));
				TestTrue("New object is stamped", HasColumn(NewParent, TedsInterface->GetRelationObjectChangedColumn(Type)));
				TestTrue("Subject is stamped", HasColumn(Child, TedsInterface->GetRelationSubjectChangedColumn(Type)));
			});

			It("A pair for an exclusive subject slot stamps the subject that loses it", [this, MakeUniqueName, MakeStampedParams,
				RegisterWithParams, HasColumn, ClearStamps]()
			{
				FRelationRegistrationParams Params = MakeStampedParams(MakeUniqueName(TEXT("TestRel_ReplaceSubject")));
				Params.Traits.Subject.bExclusive = true;
				const RelationTypeHandle Type = RegisterWithParams(Params);
				const RowHandle OldSubject = CreateTestRow();
				const RowHandle NewSubject = CreateTestRow();
				const RowHandle Object = CreateTestRow();
				TedsInterface->ChangeColumns(OldSubject).AddZeroed(FSubjectOf(Type, Object)).Commit();
				ClearStamps(Type, OldSubject);
				ClearStamps(Type, Object);

				TedsInterface->ChangeColumns(NewSubject).AddZeroed(FSubjectOf(Type, Object)).Commit();

				TestFalse("Old pair is gone", TedsInterface->HasRelation(Type, OldSubject, Object));
				TestTrue("New pair exists", TedsInterface->HasRelation(Type, NewSubject, Object));
				TestTrue("Old subject is stamped", HasColumn(OldSubject, TedsInterface->GetRelationSubjectChangedColumn(Type)));
				TestTrue("New subject is stamped", HasColumn(NewSubject, TedsInterface->GetRelationSubjectChangedColumn(Type)));
				TestTrue("Object is stamped", HasColumn(Object, TedsInterface->GetRelationObjectChangedColumn(Type)));
			});

			It("A pair for an exclusive object slot doesn't stamp the row that took an orphaned object's slot", [this, MakeUniqueName,
				MakeStampedParams, RegisterWithParams, HasColumn]()
			{
				FRelationRegistrationParams Params = MakeStampedParams(MakeUniqueName(TEXT("TestRel_ReplaceOrphanedObject")));
				Params.Traits.Object.bExclusive = true;
				Params.Traits.Object.DestructionPolicy = FTedsRelationRoleTraits::EDestructionPolicy::Orphan;
				const RelationTypeHandle Type = RegisterWithParams(Params);
				const RowHandle Child = CreateTestRow();
				const RowHandle OldParent = CreateTestRow();
				TedsInterface->ChangeColumns(Child).AddZeroed(FSubjectOf(Type, OldParent)).Commit();
				TedsInterface->RemoveRow(OldParent);
				Rows.Remove(OldParent);
				// The low half of a row handle is its slot, which the next row takes.
				const RowHandle Reused = CreateTestRow();
				TestEqual("The new row takes the removed row's slot", static_cast<uint32>(Reused.AsNumber()), static_cast<uint32>(OldParent.AsNumber()));
				const RowHandle NewParent = CreateTestRow();

				TedsInterface->ChangeColumns(Child).AddZeroed(FSubjectOf(Type, NewParent)).Commit();

				TestTrue("New pair exists", TedsInterface->HasRelation(Type, Child, NewParent));
				TestFalse("The row in the removed object's slot isn't stamped", HasColumn(Reused, TedsInterface->GetRelationObjectChangedColumn(Type)));
			});

			It("A pair for an exclusive subject slot doesn't stamp the row that took an orphaned subject's slot", [this, MakeUniqueName,
				MakeStampedParams, RegisterWithParams, HasColumn]()
			{
				FRelationRegistrationParams Params = MakeStampedParams(MakeUniqueName(TEXT("TestRel_ReplaceOrphanedSubject")));
				Params.Traits.Subject.bExclusive = true;
				Params.Traits.Subject.DestructionPolicy = FTedsRelationRoleTraits::EDestructionPolicy::Orphan;
				const RelationTypeHandle Type = RegisterWithParams(Params);
				const RowHandle OldSubject = CreateTestRow();
				const RowHandle Object = CreateTestRow();
				TedsInterface->ChangeColumns(OldSubject).AddZeroed(FSubjectOf(Type, Object)).Commit();
				TedsInterface->RemoveRow(OldSubject);
				Rows.Remove(OldSubject);
				const RowHandle Reused = CreateTestRow();
				TestEqual("The new row takes the removed row's slot", static_cast<uint32>(Reused.AsNumber()), static_cast<uint32>(OldSubject.AsNumber()));
				const RowHandle NewSubject = CreateTestRow();

				TedsInterface->ChangeColumns(NewSubject).AddZeroed(FSubjectOf(Type, Object)).Commit();

				TestTrue("New pair exists", TedsInterface->HasRelation(Type, NewSubject, Object));
				TestFalse("The row in the removed subject's slot isn't stamped", HasColumn(Reused, TedsInterface->GetRelationSubjectChangedColumn(Type)));
			});

			It("A batch rejected for an exclusive subject keeps the old pair and creates nothing", [this, MakeUniqueName,
				MakeStampedParams, RegisterWithParams]()
			{
				FRelationRegistrationParams Params = MakeStampedParams(MakeUniqueName(TEXT("TestRel_ReplaceRejected")));
				Params.Traits.Subject.bExclusive = true;
				const RelationTypeHandle Type = RegisterWithParams(Params);
				const RowHandle OldSubject = CreateTestRow();
				const RowHandle Object = CreateTestRow();
				const TArray<RowHandle> NewSubjects = { CreateTestRow(), CreateTestRow() };
				TedsInterface->ChangeColumns(OldSubject).AddZeroed(FSubjectOf(Type, Object)).Commit();
				{
#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST
					AddExpectedMessage(
						TEXT("The same Object cannot take part in several pairs of one batch while the Subject role is exclusive"),
						ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
#endif
					UE::Mass::Test::FInProgressTestScope MassTestScope;
					TedsInterface->ChangeColumns(FRowHandleArrayView(NewSubjects, FRowHandleArrayView::EFlags::None))
						.AddZeroed(FSubjectOf(Type, Object))
						.Commit();
				}

				TestTrue("Old pair is kept", TedsInterface->HasRelation(Type, OldSubject, Object));
				TestEqual("Object keeps its subject", TedsInterface->GetRelationSubject(Type, Object), OldSubject);
				for (RowHandle NewSubject : NewSubjects)
				{
					TestFalse("No new pair is created", TedsInterface->HasRelation(Type, NewSubject, Object));
				}
			});

			It("Staged pairs from several rows for one exclusive subject slot give it to one of them", [this, MakeUniqueName,
				MakeStampedParams, RegisterWithParams, WatchColumn]()
			{
				FRelationRegistrationParams Params = MakeStampedParams(MakeUniqueName(TEXT("TestRel_StagedExclusiveSubject")));
				Params.Traits.Subject.bExclusive = true;
				const RelationTypeHandle Type = RegisterWithParams(Params);
				const TArray<RowHandle> Subjects = { CreateTestRow(), CreateTestRow() };
				const RowHandle Object = CreateTestRow();
				const TSharedRef<TSet<RowHandle>> SubjectStamped = WatchColumn(TedsInterface->GetRelationSubjectChangedColumn(Type));
				for (const RowHandle Subject : Subjects)
				{
					Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Subject);
					TedsInterface->ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, Object)).Commit();
				}
				FTickableEditorObject::TickObjects(-1.f);

				TArray<RowHandle> ObjectSubjects;
				TedsInterface->GetRelationSubjects(Type, Object, ObjectSubjects);
				TestEqual("Object has one subject", ObjectSubjects.Num(), 1);
				TestTrue("The subject is one of the rows", ObjectSubjects.Num() == 1 && Subjects.Contains(ObjectSubjects[0]));
				for (const RowHandle Subject : Subjects)
				{
					TestTrue("Subject is stamped", SubjectStamped->Contains(Subject));
					TArray<RowHandle> SubjectObjects;
					TedsInterface->GetRelationObjects(Type, Subject, SubjectObjects);
					TestEqual("Only the subject in the slot has the object", SubjectObjects.Num(),
						ObjectSubjects.Contains(Subject) ? 1 : 0);
				}
			});

			It("Staged pair data for rows competing for one exclusive subject slot reaches the row that takes it", [this, MakeUniqueName,
				MakeStampedParams, RegisterWithParams]()
			{
				FRelationRegistrationParams Params = MakeStampedParams(MakeUniqueName(TEXT("TestRel_StagedExclusiveData")));
				Params.Traits.Subject.bExclusive = true;
				const RelationTypeHandle Type = RegisterWithParams(Params);
				const TArray<RowHandle> Subjects = { CreateTestRow(), CreateTestRow() };
				const RowHandle Object = CreateTestRow();
				// Competing rows are created in row order, so the first one has the slot already and the second one takes it.
				const RowHandle Holder = Subjects[0] < Subjects[1] ? Subjects[0] : Subjects[1];
				const RowHandle Taker = Subjects[0] < Subjects[1] ? Subjects[1] : Subjects[0];
				TedsInterface->ChangeColumns(Holder).AddZeroed(FSubjectOf(Type, Object)).Commit();
				{
					Queries::FBatchBuilderScope Scope =
						TedsInterface->CreateStagedBuilderScope(FRowHandleArrayView(Subjects, FRowHandleArrayView::EFlags::None));
					TedsInterface->ChangeColumns(Scope)
						.AddZeroed(FSubjectOf(Type, Object))
							.OnRelationRow().AddData(FTestColumnString{ .TestString = TEXT("Shared") }).CommitRelationRow()
						.Commit();
				}
				FTickableEditorObject::TickObjects(-1.f);

				TestEqual("The second row has the slot", TedsInterface->GetRelationSubject(Type, Object), Taker);
				const RowHandle RelationRow = TedsInterface->FindRelation(Type, Taker, Object);
				const FTestColumnString* String =
					RelationRow != InvalidRowHandle ? TedsInterface->GetColumn<FTestColumnString>(RelationRow) : nullptr;
				if (TestNotNull("Relation row has the data column", String))
				{
					TestEqual("Relation row has the value", String->TestString, FString(TEXT("Shared")));
				}
			});

			It("Staged pairs from several parents of one child in a hierarchy give the child each parent", [this, MakeUniqueName]()
			{
				const RelationTypeHandle Type =
					RegisterSimpleRelation(MakeUniqueName(TEXT("TestRel_StagedSeveralParents")), false, EHierarchyMode::WalkOnly);
				const TArray<RowHandle> Parents = { CreateTestRow(), CreateTestRow() };
				const RowHandle Child = CreateTestRow();
				for (const RowHandle Parent : Parents)
				{
					Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Parent);
					TedsInterface->ChangeColumns(Scope).AddZeroed(FObjectOf(Type, Child)).Commit();
				}
				FTickableEditorObject::TickObjects(-1.f);

				TArray<RowHandle> ChildParents;
				TedsInterface->GetRelationObjects(Type, Child, ChildParents);
				TestEqual("Child has both parents", ChildParents.Num(), 2);
				for (const RowHandle Parent : Parents)
				{
					TestTrue("Parent is one of the child's parents", ChildParents.Contains(Parent));
				}
			});

			// ----- Hierarchies -----

			auto RegisterHierarchy = [this](const FName& Name, EHierarchyMode Mode)
			{
				FRelationRegistrationParams Params;
				Params.Name = Name;
				Params.Traits.HierarchyMode = Mode;
				Params.Traits.Object.bExclusive = true;
				const RelationTypeHandle Handle = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Handle);
				return Handle;
			};

			auto TestTwoLevels = [this](RelationTypeHandle Type, RowHandle Root, RowHandle Mid, const TArray<RowHandle>& Leaves)
			{
				TestEqual("Middle row is at depth 1", TedsInterface->GetHierarchyDepth(Type, Mid), 1);
				for (RowHandle Leaf : Leaves)
				{
					TestEqual("Leaf's parent is the middle row", TedsInterface->GetRelationObject(Type, Leaf), Mid);
					TestTrue("Leaf descends from the middle row", TedsInterface->IsDescendantOf(Type, Leaf, Mid));
					TestTrue("Leaf descends from the root", TedsInterface->IsDescendantOf(Type, Leaf, Root));
					TestFalse("Root doesn't descend from the leaf", TedsInterface->IsDescendantOf(Type, Root, Leaf));
					TestEqual("Leaf is at depth 2", TedsInterface->GetHierarchyDepth(Type, Leaf), 2);
					TestEqual("Leaf's root is the root", TedsInterface->GetHierarchyRoot(Type, Leaf), Root);
				}
				TArray<RowHandle> Descendants;
				TedsInterface->GetDescendants(Type, Root, Descendants);
				TestEqual("Root has every row below it as descendant", Descendants.Num(), Leaves.Num() + 1);
				TestTrue("Root's descendants include the middle row", Descendants.Contains(Mid));
				for (RowHandle Leaf : Leaves)
				{
					TestTrue("Root's descendants include the leaf", Descendants.Contains(Leaf));
				}
			};

			for (const EHierarchyMode Mode : { EHierarchyMode::IntervalEncoded, EHierarchyMode::WalkOnly })
			{
				const TCHAR* ModeName = Mode == EHierarchyMode::IntervalEncoded ? TEXT("IntervalEncoded") : TEXT("WalkOnly");

				It(FString::Printf(TEXT("%s hierarchy answers the reads for children added directly"), ModeName),
					[this, Mode, MakeUniqueName, RegisterHierarchy, TestTwoLevels]()
				{
					const RelationTypeHandle Type = RegisterHierarchy(MakeUniqueName(TEXT("TestRel_HierDirect")), Mode);
					const RowHandle Root = CreateTestRow();
					const RowHandle Mid = CreateTestRow();
					const TArray<RowHandle> Leaves = { CreateTestRow(), CreateTestRow() };

					TedsInterface->ChangeColumns(Mid).AddZeroed(FSubjectOf(Type, Root)).Commit();
					TedsInterface->ChangeColumns(FRowHandleArrayView(Leaves, FRowHandleArrayView::EFlags::None))
						.AddZeroed(FSubjectOf(Type, Mid))
						.Commit();

					TestTwoLevels(Type, Root, Mid, Leaves);
				});

				It(FString::Printf(TEXT("%s hierarchy answers the reads for children a processor adds"), ModeName),
					[this, Mode, MakeUniqueName, RegisterHierarchy, TestTwoLevels, CreateRowsInOwnTable, RunInProcessor]()
				{
					const RelationTypeHandle Type = RegisterHierarchy(MakeUniqueName(TEXT("TestRel_HierProcessor")), Mode);
					const RowHandle Root = CreateTestRow();
					const RowHandle Mid = CreateTestRow();
					const TArray<RowHandle> Leaves = CreateRowsInOwnTable(2, TEXT("TestTable_HierProcessor"));
					TedsInterface->ChangeColumns(Mid).AddZeroed(FSubjectOf(Type, Root)).Commit();

					RunInProcessor(TEXT("Test hierarchy children from a processor"), Leaves,
						[Type, Mid](IQueryContext& Context, FRowHandleArrayView Batch)
						{
							Context.ChangeColumns(Batch).AddZeroed(FSubjectOf(Type, Mid)).Commit();
						});

					TestTwoLevels(Type, Root, Mid, Leaves);
				});

				It(FString::Printf(TEXT("%s hierarchy answers the reads for children a staged scope adds"), ModeName),
					[this, Mode, MakeUniqueName, RegisterHierarchy, TestTwoLevels]()
				{
					const RelationTypeHandle Type = RegisterHierarchy(MakeUniqueName(TEXT("TestRel_HierStaged")), Mode);
					const RowHandle Root = CreateTestRow();
					const RowHandle Mid = CreateTestRow();
					const TArray<RowHandle> Leaves = { CreateTestRow(), CreateTestRow() };
					TedsInterface->ChangeColumns(Mid).AddZeroed(FSubjectOf(Type, Root)).Commit();
					{
						Queries::FBatchBuilderScope Scope =
							TedsInterface->CreateStagedBuilderScope(FRowHandleArrayView(Leaves, FRowHandleArrayView::EFlags::None));
						TedsInterface->ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, Mid)).Commit();
					}
					FTickableEditorObject::TickObjects(-1.f);

					TestTwoLevels(Type, Root, Mid, Leaves);
				});

				It(FString::Printf(TEXT("%s hierarchy moves the subtree when a pair replaces the parent"), ModeName),
					[this, Mode, MakeUniqueName, RegisterHierarchy]()
				{
					const RelationTypeHandle Type = RegisterHierarchy(MakeUniqueName(TEXT("TestRel_HierReplace")), Mode);
					const RowHandle OldRoot = CreateTestRow();
					const RowHandle NewRoot = CreateTestRow();
					const RowHandle Mid = CreateTestRow();
					const RowHandle Leaf = CreateTestRow();
					TedsInterface->ChangeColumns(Mid).AddZeroed(FSubjectOf(Type, OldRoot)).Commit();
					TedsInterface->ChangeColumns(Leaf).AddZeroed(FSubjectOf(Type, Mid)).Commit();

					TedsInterface->ChangeColumns(Mid).AddZeroed(FSubjectOf(Type, NewRoot)).Commit();

					TestFalse("Old pair is gone", TedsInterface->HasRelation(Type, Mid, OldRoot));
					TestEqual("Middle row's parent is the new root", TedsInterface->GetRelationObject(Type, Mid), NewRoot);
					TestTrue("Leaf descends from the new root", TedsInterface->IsDescendantOf(Type, Leaf, NewRoot));
					TestFalse("Leaf no longer descends from the old root", TedsInterface->IsDescendantOf(Type, Leaf, OldRoot));
					TestEqual("Leaf is still at depth 2", TedsInterface->GetHierarchyDepth(Type, Leaf), 2);
					TestEqual("Leaf's root is the new root", TedsInterface->GetHierarchyRoot(Type, Leaf), NewRoot);
				});

				It(FString::Printf(TEXT("%s hierarchy follows a row that leaves the relation and joins a new parent"), ModeName),
					[this, Mode, MakeUniqueName, RegisterHierarchy]()
				{
					const RelationTypeHandle Type = RegisterHierarchy(MakeUniqueName(TEXT("TestRel_HierLeaveJoin")), Mode);
					const RowHandle OldRoot = CreateTestRow();
					const RowHandle Mid = CreateTestRow();
					const RowHandle Leaf = CreateTestRow();
					const RowHandle NewRoot = CreateTestRow();
					TedsInterface->ChangeColumns(Mid).AddZeroed(FSubjectOf(Type, OldRoot)).Commit();
					TedsInterface->ChangeColumns(Leaf).AddZeroed(FSubjectOf(Type, Mid)).Commit();

					TedsInterface->ChangeColumns(Leaf).Remove(Queries::TRelation(Type)).Commit();
					TedsInterface->ChangeColumns(Leaf).AddZeroed(FSubjectOf(Type, NewRoot)).Commit();

					TestEqual("Leaf's parent is the new root", TedsInterface->GetRelationObject(Type, Leaf), NewRoot);
					TestFalse("Old parent has no children left", TedsInterface->HasRelationSubjects(Type, Mid));
					TestTrue("Leaf descends from the new root", TedsInterface->IsDescendantOf(Type, Leaf, NewRoot));
					TestFalse("Leaf no longer descends from the old root", TedsInterface->IsDescendantOf(Type, Leaf, OldRoot));
					TestEqual("Leaf is at depth 1", TedsInterface->GetHierarchyDepth(Type, Leaf), 1);
					TestEqual("Leaf's root is the new root", TedsInterface->GetHierarchyRoot(Type, Leaf), NewRoot);
				});
			}

			// A ChangeColumns chain leaves the relations, changes the target rows' own columns and creates the relations as one operation.
			// From the direct API it's applied before ChangeColumns returns, and from a processor when the phase is flushed. These check
			// that the parts of a chain combine.

			It("Leaving a pair without changing any column is applied before ChangeColumns returns", [this, MakeUniqueName, RegisterRelation,
				HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_ChainLeaveOnly")));
				const RowHandle Subject = CreateTestRow();
				const RowHandle Left = CreateTestRow();
				const RowHandle Kept = CreateTestRow();
				TedsInterface->ChangeColumns(Subject).AddZeroed(FSubjectOf(Type, Left)).AddZeroed(FSubjectOf(Type, Kept)).Commit();

				TedsInterface->ChangeColumns(Subject).Remove(FSubjectOf(Type, Left)).Commit();

				TestFalse("Left pair is gone", TedsInterface->HasRelation(Type, Subject, Left));
				TestTrue("Other pair is kept", TedsInterface->HasRelation(Type, Subject, Kept));
				TestTrue("Subject keeps the relation column", HasRelationColumn(Subject, Type));
			});

			It("Columns, data and a relation in one chain are all applied before ChangeColumns returns", [this, MakeUniqueName,
				RegisterRelation, HasRelationColumn, MakeIntColumn, TestRelationRowInt]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_ChainWithColumns")));
				const RowHandle Subject = CreateTestRow();
				const RowHandle Object = CreateTestRow();

				TedsInterface->ChangeColumns(Subject)
					.AddData(MakeIntColumn(3))
					.AddZeroed<FTestColumnA>()
					.AddZeroed(FSubjectOf(Type, Object))
						.OnRelationRow().AddData(MakeIntColumn(7)).CommitRelationRow()
					.Commit();

				TestTrue("Relation exists", TedsInterface->HasRelation(Type, Subject, Object));
				TestTrue("Subject has the relation column", HasRelationColumn(Subject, Type));
				TestTrue("Object has the relation column", HasRelationColumn(Object, Type));
				TestTrue("Subject has the zero-initialized column", TedsInterface->HasColumns<FTestColumnA>(Subject));
				const FTestColumnInt* Data = TedsInterface->GetColumn<FTestColumnInt>(Subject);
				if (TestNotNull("Subject has the data column", Data))
				{
					TestEqual("Subject's data column has the value", Data->TestInt, 3);
				}
				TestRelationRowInt(Type, Subject, Object, 7);
			});

			It("Leaving one pair and joining another in one chain keeps only the new pair", [this, MakeUniqueName, RegisterRelation,
				HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_ChainLeaveAndJoin")));
				const RowHandle Subject = CreateTestRow();
				const RowHandle OldObject = CreateTestRow();
				const RowHandle NewObject = CreateTestRow();
				TedsInterface->ChangeColumns(Subject).AddZeroed(FSubjectOf(Type, OldObject)).Commit();

				TedsInterface->ChangeColumns(Subject).Remove(FSubjectOf(Type, OldObject)).AddZeroed(FSubjectOf(Type, NewObject)).Commit();

				TestFalse("Old pair is gone", TedsInterface->HasRelation(Type, Subject, OldObject));
				TestTrue("New pair exists", TedsInterface->HasRelation(Type, Subject, NewObject));
				TestTrue("Subject has the relation column", HasRelationColumn(Subject, Type));
				TestTrue("New object has the relation column", HasRelationColumn(NewObject, Type));
			});

			It("Leaving every pair of a type and joining a new one in one operation keeps only the new pair", [this, MakeUniqueName,
				RegisterRelation, HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_ChainLeaveAllAndJoin")));
				const RowHandle RemoveFirst = CreateTestRow();
				const RowHandle AddFirst = CreateTestRow();
				const RowHandle Staged = CreateTestRow();
				const RowHandle OldObject = CreateTestRow();
				const RowHandle NewObject = CreateTestRow();
				const RowHandle Subjects[] = { RemoveFirst, AddFirst, Staged };
				for (const RowHandle Subject : Subjects)
				{
					TedsInterface->ChangeColumns(Subject).AddZeroed(FSubjectOf(Type, OldObject)).Commit();
				}

				TedsInterface->ChangeColumns(RemoveFirst).Remove(Queries::TRelation(Type)).AddZeroed(FSubjectOf(Type, NewObject)).Commit();
				TedsInterface->ChangeColumns(AddFirst).AddZeroed(FSubjectOf(Type, NewObject)).Remove(Queries::TRelation(Type)).Commit();
				{
					// Chains in one scope share its operation.
					Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Staged);
					TedsInterface->ChangeColumns(Scope).Remove(Queries::TRelation(Type)).Commit();
					TedsInterface->ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, NewObject)).Commit();
				}
				FTickableEditorObject::TickObjects(-1.f);

				for (const RowHandle Subject : Subjects)
				{
					TestFalse("Old pair is gone", TedsInterface->HasRelation(Type, Subject, OldObject));
					TestTrue("New pair exists", TedsInterface->HasRelation(Type, Subject, NewObject));
					TestTrue("Subject has the relation column", HasRelationColumn(Subject, Type));
				}
			});

			It("Leaving every pair of a type twice and joining a new one in one operation keeps only the new pair", [this, MakeUniqueName,
				RegisterRelation, HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_ChainLeaveAllTwiceAndJoin")));
				const RowHandle Chained = CreateTestRow();
				const RowHandle Staged = CreateTestRow();
				const RowHandle OldObject = CreateTestRow();
				const RowHandle NewObject = CreateTestRow();
				const RowHandle Subjects[] = { Chained, Staged };
				for (const RowHandle Subject : Subjects)
				{
					TedsInterface->ChangeColumns(Subject).AddZeroed(FSubjectOf(Type, OldObject)).Commit();
				}

				TedsInterface->ChangeColumns(Chained).Remove(Queries::TRelation(Type)).Remove(Queries::TRelation(Type))
					.AddZeroed(FSubjectOf(Type, NewObject)).Commit();
				{
					// Chains in one scope share its operation.
					Queries::FBuilderScope Scope = TedsInterface->CreateStagedBuilderScope(Staged);
					TedsInterface->ChangeColumns(Scope).Remove(Queries::TRelation(Type)).Commit();
					TedsInterface->ChangeColumns(Scope).Remove(Queries::TRelation(Type)).Commit();
					TedsInterface->ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, NewObject)).Commit();
				}
				FTickableEditorObject::TickObjects(-1.f);

				for (const RowHandle Subject : Subjects)
				{
					TestFalse("Old pair is gone", TedsInterface->HasRelation(Type, Subject, OldObject));
					TestTrue("New pair exists", TedsInterface->HasRelation(Type, Subject, NewObject));
					TestTrue("Subject has the relation column", HasRelationColumn(Subject, Type));
				}
			});

			It("Joining a pair to one of the target rows relates the other target rows to it", [this, MakeUniqueName, RegisterRelation,
				HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_ChainOtherRowIsTarget")));
				const RowHandle First = CreateTestRow();
				const RowHandle Second = CreateTestRow();
				const RowHandle Target = CreateTestRow();
				const TArray<RowHandle> Batch = { First, Second, Target };

				{
#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST
					AddExpectedMessage(TEXT("row and itself"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
#endif
					UE::Mass::Test::FInProgressTestScope MassTestScope;
					TedsInterface->ChangeColumns(FRowHandleArrayView(Batch, FRowHandleArrayView::EFlags::None))
						.AddZeroed(FSubjectOf(Type, Target))
						.Commit();
				}

				TestTrue("First is related to the target", TedsInterface->HasRelation(Type, First, Target));
				TestTrue("Second is related to the target", TedsInterface->HasRelation(Type, Second, Target));
				TestFalse("The target isn't related to itself", TedsInterface->HasRelation(Type, Target, Target));
				for (const RowHandle Row : Batch)
				{
					TestTrue("Row has the relation column", HasRelationColumn(Row, Type));
				}
			});

			It("A row joining a pair that is also the other row of another pair in one chain", [this, MakeUniqueName, RegisterRelation,
				HasRelationColumn]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_ChainThroughMiddle")));
				const RowHandle Child = CreateTestRow();
				const RowHandle Middle = CreateTestRow();
				const RowHandle Root = CreateTestRow();

				TedsInterface->ChangeColumns(Middle).AddZeroed(FSubjectOf(Type, Root)).AddZeroed(FObjectOf(Type, Child)).Commit();

				TestTrue("Middle is related to the root", TedsInterface->HasRelation(Type, Middle, Root));
				TestTrue("Child is related to the middle", TedsInterface->HasRelation(Type, Child, Middle));
				TestTrue("Child has the relation column", HasRelationColumn(Child, Type));
				TestTrue("Middle has the relation column", HasRelationColumn(Middle, Type));
				TestTrue("Root has the relation column", HasRelationColumn(Root, Type));
			});

			It("Processor changes columns and relations of a row in one chain", [this, MakeUniqueName, RegisterRelation, HasRelationColumn,
				CreateRowsInOwnTable, RunInProcessor, MakeIntColumn, TestRelationRowInt]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_ChainProcessorColumns")));
				const TArray<RowHandle> ProcessorRows = CreateRowsInOwnTable(2, TEXT("TestTable_ChainProcessorColumns"));
				const RowHandle Parent = CreateTestRow();

				RunInProcessor(TEXT("Test columns and relations in one chain from a processor"), ProcessorRows,
					[Type, Parent, MakeIntColumn](IQueryContext& Context, FRowHandleArrayView Batch)
					{
						Context.ChangeColumns(Batch)
							.AddData(MakeIntColumn(4))
							.AddZeroed(FSubjectOf(Type, Parent))
								.OnRelationRow().AddData(MakeIntColumn(8)).CommitRelationRow()
							.Commit();
					});

				for (const RowHandle Row : ProcessorRows)
				{
					TestTrue("Relation exists", TedsInterface->HasRelation(Type, Row, Parent));
					TestTrue("Target row has the relation column", HasRelationColumn(Row, Type));
					const FTestColumnInt* Data = TedsInterface->GetColumn<FTestColumnInt>(Row);
					if (TestNotNull("Target row has the data column", Data))
					{
						TestEqual("Target row's data column has the value", Data->TestInt, 4);
					}
					TestRelationRowInt(Type, Row, Parent, 8);
				}
				TestTrue("Other row has the relation column", HasRelationColumn(Parent, Type));
			});

			It("Processor chain and staged scope relating rows to one other row in the same phase", [this, MakeUniqueName, RegisterRelation,
				HasRelationColumn, CreateRowsInOwnTable, RunInProcessor]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_ChainAndStagedProcessor")));
				const TArray<RowHandle> ProcessorRows = CreateRowsInOwnTable(2, TEXT("TestTable_ChainAndStagedProcessor"));
				const RowHandle Parent = CreateTestRow();
				const RowHandle ChainRow = ProcessorRows[0];

				RunInProcessor(TEXT("Test a chain and a staged scope relating to one row"), ProcessorRows,
					[Type, Parent, ChainRow](IQueryContext& Context, FRowHandleArrayView Batch)
					{
						for (const RowHandle Row : Batch)
						{
							if (Row == ChainRow)
							{
								Context.ChangeColumns(Row).AddZeroed(FSubjectOf(Type, Parent)).Commit();
							}
							else
							{
								Queries::FBuilderScope Scope = Context.CreateStagedBuilderScope(Row);
								Context.ChangeColumns(Scope).AddZeroed(FSubjectOf(Type, Parent)).Commit();
							}
						}
					});

				for (const RowHandle Row : ProcessorRows)
				{
					TestTrue("Relation exists", TedsInterface->HasRelation(Type, Row, Parent));
					TestTrue("Target row has the relation column", HasRelationColumn(Row, Type));
				}
				TArray<RowHandle> Subjects;
				TedsInterface->GetRelationSubjects(Type, Parent, Subjects);
				TestEqual("Other row has both subjects", Subjects.Num(), 2);
				TestTrue("Other row has the relation column", HasRelationColumn(Parent, Type));
			});

			It("Processor leaving a pair without changing any column", [this, MakeUniqueName, RegisterRelation, HasRelationColumn,
				CreateRowsInOwnTable, RunInProcessor]()
			{
				const RelationTypeHandle Type = RegisterRelation(MakeUniqueName(TEXT("TestRel_ChainProcessorLeaveOnly")));
				const TArray<RowHandle> ProcessorRows = CreateRowsInOwnTable(2, TEXT("TestTable_ChainProcessorLeaveOnly"));
				const RowHandle Left = CreateTestRow();
				const RowHandle Kept = CreateTestRow();
				TedsInterface->ChangeColumns(FRowHandleArrayView(ProcessorRows, FRowHandleArrayView::EFlags::None))
					.AddZeroed(FSubjectOf(Type, Left))
					.AddZeroed(FSubjectOf(Type, Kept))
					.Commit();

				RunInProcessor(TEXT("Test leaving a pair from a processor"), ProcessorRows,
					[Type, Left](IQueryContext& Context, FRowHandleArrayView Batch)
					{
						Context.ChangeColumns(Batch).Remove(FSubjectOf(Type, Left)).Commit();
					});

				for (const RowHandle Row : ProcessorRows)
				{
					TestFalse("Left pair is gone", TedsInterface->HasRelation(Type, Row, Left));
					TestTrue("Other pair is kept", TedsInterface->HasRelation(Type, Row, Kept));
					TestTrue("Row keeps the relation column", HasRelationColumn(Row, Type));
				}
			});
		});

		// ===== Hierarchical Relations =====

		Describe("Hierarchical Relations", [this]()
		{
			It("GetRelationObject returns the object of a hierarchical relation", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_HierParent"), /*bExclusiveObject=*/true, EHierarchyMode::IntervalEncoded);
				RowHandle Child = CreateTestRow();
				RowHandle Parent = CreateTestRow();

				TedsInterface->CreateRelation(Type, Child, Parent);
				RowHandle Result = TedsInterface->GetRelationObject(Type, Child);
				TestEqual("Parent matches", Result, Parent);
			});

			It("GetRelationSubjects returns direct children of a hierarchical relation", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_HierChildren"), /*bExclusiveObject=*/true, EHierarchyMode::IntervalEncoded);
				RowHandle Parent = CreateTestRow();
				RowHandle Child1 = CreateTestRow();
				RowHandle Child2 = CreateTestRow();

				TedsInterface->CreateRelation(Type, Child1, Parent);
				TedsInterface->CreateRelation(Type, Child2, Parent);

				TArray<RowHandle> Children;
				TedsInterface->GetRelationSubjects(Type, Parent, Children);
				TestEqual("Two children", Children.Num(), 2);
				TestTrue("Contains Child1", Children.Contains(Child1));
				TestTrue("Contains Child2", Children.Contains(Child2));
			});

			It("IsDescendantOf returns true for direct child", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_IsDesc1"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle Child = CreateTestRow();

				TedsInterface->CreateRelation(Type, Child, Root);
				TestTrue("Child is descendant of Root", TedsInterface->IsDescendantOf(Type, Child, Root));
				TestFalse("Root is not descendant of Child", TedsInterface->IsDescendantOf(Type, Root, Child));
			});

			It("IsDescendantOf returns true for indirect descendant", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_IsDesc2"), true, EHierarchyMode::IntervalEncoded);
				RowHandle A = CreateTestRow();
				RowHandle B = CreateTestRow();
				RowHandle C = CreateTestRow();

				TedsInterface->CreateRelation(Type, B, A); // B is child of A
				TedsInterface->CreateRelation(Type, C, B); // C is child of B

				TestTrue("C is descendant of A", TedsInterface->IsDescendantOf(Type, C, A));
				TestTrue("C is descendant of B", TedsInterface->IsDescendantOf(Type, C, B));
				TestTrue("B is descendant of A", TedsInterface->IsDescendantOf(Type, B, A));
				TestFalse("A is not descendant of C", TedsInterface->IsDescendantOf(Type, A, C));
			});

			It("IsDescendantOf returns false for self (default)", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_IsDescSelf"), true, EHierarchyMode::IntervalEncoded);
				RowHandle A = CreateTestRow();
				TestFalse("Not descendant of self by default", TedsInterface->IsDescendantOf(Type, A, A));
				TestFalse("Not descendant of self explicit false", TedsInterface->IsDescendantOf(Type, A, A, /*bIncludeSelf=*/false));
			});

			It("IsDescendantOf bIncludeSelf=true: row is treated as its own descendant", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_IsDescSelfTrue"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle Child = CreateTestRow();
				TedsInterface->CreateRelation(Type, Child, Root);

				// Self-test: each row is its own descendant with bIncludeSelf
				TestTrue("Root is descendant of itself with bIncludeSelf", TedsInterface->IsDescendantOf(Type, Root, Root, /*bIncludeSelf=*/true));
				TestTrue("Child is descendant of itself with bIncludeSelf", TedsInterface->IsDescendantOf(Type, Child, Child, /*bIncludeSelf=*/true));

				// Normal descendant still works
				TestTrue("Child is still descendant of Root", TedsInterface->IsDescendantOf(Type, Child, Root, /*bIncludeSelf=*/true));

				// bIncludeSelf does not make unrelated rows pass
				RowHandle Unrelated = CreateTestRow();
				TestFalse("Unrelated not descendant of Root even with bIncludeSelf", TedsInterface->IsDescendantOf(Type, Unrelated, Root, /*bIncludeSelf=*/true));
			});

			It("IsAncestorOf bIncludeSelf=true: row is treated as its own ancestor", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_IsAncSelfTrue"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle Child = CreateTestRow();
				TedsInterface->CreateRelation(Type, Child, Root);

				TestTrue("Root is ancestor of itself with bIncludeSelf", TedsInterface->IsAncestorOf(Type, Root, Root, /*bIncludeSelf=*/true));
				TestFalse("Root is not ancestor of itself without bIncludeSelf", TedsInterface->IsAncestorOf(Type, Root, Root));
				TestTrue("Root is still ancestor of Child", TedsInterface->IsAncestorOf(Type, Root, Child, /*bIncludeSelf=*/true));
			});

			It("IsDescendantOf returns false for unrelated rows", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_IsDescUnrel"), true, EHierarchyMode::IntervalEncoded);
				RowHandle A = CreateTestRow();
				RowHandle B = CreateTestRow();
				RowHandle C = CreateTestRow();

				TedsInterface->CreateRelation(Type, B, A); // B is child of A, C is unrelated
				TestFalse("C is not descendant of A", TedsInterface->IsDescendantOf(Type, C, A));
			});

			It("GetHierarchyRoot returns root of tree", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_Root"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle Mid = CreateTestRow();
				RowHandle Leaf = CreateTestRow();

				TedsInterface->CreateRelation(Type, Mid, Root);
				TedsInterface->CreateRelation(Type, Leaf, Mid);

				TestEqual("Root of Root is Root", TedsInterface->GetHierarchyRoot(Type, Root), Root);
				TestEqual("Root of Mid is Root", TedsInterface->GetHierarchyRoot(Type, Mid), Root);
				TestEqual("Root of Leaf is Root", TedsInterface->GetHierarchyRoot(Type, Leaf), Root);
			});

			It("GetHierarchyDepth returns correct depths", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_Depth"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle Mid = CreateTestRow();
				RowHandle Leaf = CreateTestRow();

				TedsInterface->CreateRelation(Type, Mid, Root);
				TedsInterface->CreateRelation(Type, Leaf, Mid);

				TestEqual("Root depth is 0", TedsInterface->GetHierarchyDepth(Type, Root), 0);
				TestEqual("Mid depth is 1", TedsInterface->GetHierarchyDepth(Type, Mid), 1);
				TestEqual("Leaf depth is 2", TedsInterface->GetHierarchyDepth(Type, Leaf), 2);
			});

			It("GetDescendants returns all descendants", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_Desc"), true, EHierarchyMode::IntervalEncoded);
				RowHandle A = CreateTestRow();
				RowHandle B = CreateTestRow();
				RowHandle C = CreateTestRow();
				RowHandle D = CreateTestRow();

				TedsInterface->CreateRelation(Type, B, A);
				TedsInterface->CreateRelation(Type, C, A);
				TedsInterface->CreateRelation(Type, D, C);

				TArray<RowHandle> Descendants;
				TedsInterface->GetDescendants(Type, A, Descendants);
				TestEqual("Three descendants", Descendants.Num(), 3);
				TestTrue("Contains B", Descendants.Contains(B));
				TestTrue("Contains C", Descendants.Contains(C));
				TestTrue("Contains D", Descendants.Contains(D));

				TArray<RowHandle> CDescendants;
				TedsInterface->GetDescendants(Type, C, CDescendants);
				TestEqual("One descendant of C", CDescendants.Num(), 1);
				TestTrue("Contains D", CDescendants.Contains(D));
			});

			It("GetAncestors returns path to root", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_Anc"), true, EHierarchyMode::IntervalEncoded);
				RowHandle A = CreateTestRow();
				RowHandle B = CreateTestRow();
				RowHandle C = CreateTestRow();

				TedsInterface->CreateRelation(Type, B, A);
				TedsInterface->CreateRelation(Type, C, B);

				TArray<RowHandle> Ancestors;
				TedsInterface->GetAncestors(Type, C, Ancestors);
				TestEqual("Two ancestors", Ancestors.Num(), 2);
				TestEqual("First ancestor is B (parent)", Ancestors[0], B);
				TestEqual("Second ancestor is A (root)", Ancestors[1], A);
			});

			It("TraverseDescendants visits all nodes in pre-order", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_Traverse"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle Child1 = CreateTestRow();
				RowHandle Child2 = CreateTestRow();
				RowHandle GrandChild = CreateTestRow();

				TedsInterface->CreateRelation(Type, Child1, Root);
				TedsInterface->CreateRelation(Type, Child2, Root);
				TedsInterface->CreateRelation(Type, GrandChild, Child1);

				TArray<RowHandle> Visited;
				TedsInterface->TraverseDescendants(Type, Root,
					[&Visited](RowHandle Current, RowHandle Parent, int32 Depth)
					{
						Visited.Add(Current);
					}, ICoreProvider::ETraversalOrder::PreOrder);

				TestEqual("Three descendants visited", Visited.Num(), 3);
				TestTrue("Contains Child1", Visited.Contains(Child1));
				TestTrue("Contains Child2", Visited.Contains(Child2));
				TestTrue("Contains GrandChild", Visited.Contains(GrandChild));
			});

			It("TraverseDescendants respects MaxDepth", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_MaxDepth"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle Child = CreateTestRow();
				RowHandle GrandChild = CreateTestRow();
				RowHandle GreatGrandChild = CreateTestRow();

				TedsInterface->CreateRelation(Type, Child, Root);
				TedsInterface->CreateRelation(Type, GrandChild, Child);
				TedsInterface->CreateRelation(Type, GreatGrandChild, GrandChild);

				TArray<RowHandle> Visited;
				TedsInterface->TraverseDescendants(Type, Root,
					[&Visited](RowHandle Current, RowHandle Parent, int32 Depth)
					{
						Visited.Add(Current);
					}, ICoreProvider::ETraversalOrder::PreOrder, /*MaxDepth=*/1);

				TestEqual("Only direct children visited", Visited.Num(), 1);
				TestTrue("Contains Child", Visited.Contains(Child));
				TestFalse("Does not contain GrandChild", Visited.Contains(GrandChild));
			});
		});

		// ===== Query Condition Filtering (Phase 4) =====

		Describe("Query Conditions", [this]()
		{
			It("IsSubjectOf filters to only rows that are subjects", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_QIsSubj"));
				RowHandle Subject1 = CreateTestRow();
				RowHandle Subject2 = CreateTestRow();
				RowHandle Object = CreateTestRow();
				RowHandle Unrelated = CreateTestRow();

				TedsInterface->CreateRelation(Type, Subject1, Object);
				TedsInterface->CreateRelation(Type, Subject2, Object);

				using namespace Queries;
				QueryHandle Query = RegisterTestQuery(
					Select()
					.Where()
						.All<FTestColumnB>()
						.IsSubjectOf(Type)
					.Compile());

				TArray<RowHandle> Results = RunQueryCollectRows(Query);
				TestTrue("Contains Subject1", Results.Contains(Subject1));
				TestTrue("Contains Subject2", Results.Contains(Subject2));
				TestFalse("Does not contain Object", Results.Contains(Object));
				TestFalse("Does not contain Unrelated", Results.Contains(Unrelated));
			});

			It("Relation table is queryable by name before any instance exists", [this]()
			{
				using namespace Queries;

				// Implementation: RegisterRelationType claims the table, so a query can reference the relation by name at
				// startup rather than only after the first instance has created the archetype. The name is unique per run
				// because a relation registered by an earlier run would already have instances.
				const FName RelationName = FName(*FString::Printf(TEXT("TestRel_TableByName_%d"), ++UniqueNameCounter));
				RelationTypeHandle Type = RegisterSimpleRelation(RelationName);
				const FName RelationTableName = FName(*FString::Printf(TEXT("TedsRelation_%s"), *RelationName.ToString()));

				const TableHandle RelationTable = TedsInterface->FindTable(RelationTableName);
				TestNotEqual("Relation table resolves by name without any instance", RelationTable, InvalidTableHandle);

				QueryHandle Query = RegisterTestQuery(Select().From(RelationTableName).Compile());
				TestNotEqual("Query on the relation table registers", Query, InvalidQueryHandle);

				// The claimed table's composition matches what Mass builds for a relation entity, so the row belongs to it
				// rather than to a separate archetype. A non-hierarchical relation adds no metadata column to move it.
				RowHandle Subject = CreateTestRow();
				RowHandle Object = CreateTestRow();
				RowHandle Unrelated = CreateTestRow();
				RowHandle Relation = TedsInterface->CreateRelation(Type, Subject, Object);
				TestEqual("Relation row belongs to the claimed table", TedsInterface->FindTable(Relation), RelationTable);

				TArray<RowHandle> Results = RunQueryCollectRows(Query);
				TestTrue("Query returns the relation row", Results.Contains(Relation));
				// A row that takes part in no relation must not appear, otherwise the positive checks would still pass if
				// the scope tag never reached the query and it matched everything.
				TestFalse("Query does not return an unrelated row", Results.Contains(Unrelated));
				TestFalse("An unrelated row does not match the relation table",
					TedsInterface->IsInTable(Unrelated, RelationTable));

				// The capability path resolves the row's own table and checks its composition, so it's independent of the
				// query path above and needs asserting separately.
				TestTrue("IsInTable matches the relation row by name", TedsInterface->IsInTable(Relation, RelationTableName));
				TestTrue("IsDerivedFromTable matches the relation row by name",
					TedsInterface->IsDerivedFromTable(Relation, RelationTableName));
				TestTrue("IsInTable matches the relation row by handle", TedsInterface->IsInTable(Relation, RelationTable));
				// Mass adds the relation tag to participant rows as well, since a null role Element falls back to the
				// relation tag, so participants match the relation table too. Asserted so this shows up if Mass changes.
				TestTrue("A participant row also matches the relation table", TedsInterface->IsInTable(Subject, RelationTable));

				// A hierarchical relation gains a metadata column on creation, so its row lands in a variant of the claimed
				// table rather than in the table itself. Both are still reachable through the relation tag.
				const FName HierarchicalName = FName(*FString::Printf(TEXT("TestRel_TableByNameHier_%d"), ++UniqueNameCounter));
				RelationTypeHandle HierType = RegisterSimpleRelation(HierarchicalName, true, EHierarchyMode::IntervalEncoded);
				const FName HierTableName = FName(*FString::Printf(TEXT("TedsRelation_%s"), *HierarchicalName.ToString()));
				const TableHandle HierTable = TedsInterface->FindTable(HierTableName);

				RowHandle HierRelation = TedsInterface->CreateRelation(HierType, CreateTestRow(), CreateTestRow());
				TestNotEqual("Hierarchical relation row moved to a variant", TedsInterface->FindTable(HierRelation), HierTable);
				TestTrue("Hierarchical relation row still matches its relation table",
					TedsInterface->IsInTable(HierRelation, HierTableName));
			});

			It("IsObjectOf filters to only rows that are objects", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_QIsObj"));
				RowHandle Subject = CreateTestRow();
				RowHandle Object1 = CreateTestRow();
				RowHandle Object2 = CreateTestRow();
				RowHandle Unrelated = CreateTestRow();

				TedsInterface->CreateRelation(Type, Subject, Object1);
				TedsInterface->CreateRelation(Type, Subject, Object2);

				using namespace Queries;
				QueryHandle Query = RegisterTestQuery(
					Select()
					.Where()
						.All<FTestColumnB>()
						.IsObjectOf(Type)
					.Compile());

				TArray<RowHandle> Results = RunQueryCollectRows(Query);
				TestTrue("Contains Object1", Results.Contains(Object1));
				TestTrue("Contains Object2", Results.Contains(Object2));
				TestFalse("Does not contain Subject", Results.Contains(Subject));
				TestFalse("Does not contain Unrelated", Results.Contains(Unrelated));
			});

			It("IsSubjectOf with specific target filters precisely", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_QIsSubjTarget"));
				RowHandle S1 = CreateTestRow();
				RowHandle S2 = CreateTestRow();
				RowHandle O1 = CreateTestRow();
				RowHandle O2 = CreateTestRow();

				TedsInterface->CreateRelation(Type, S1, O1);
				TedsInterface->CreateRelation(Type, S2, O2);

				using namespace Queries;
				QueryHandle Query = RegisterTestQuery(
					Select()
					.Where()
						.All<FTestColumnB>()
						.IsSubjectOf(Type, O1)
					.Compile());

				TArray<RowHandle> Results = RunQueryCollectRows(Query);
				TestTrue("Contains S1 (subject of O1)", Results.Contains(S1));
				TestFalse("Does not contain S2 (subject of O2, not O1)", Results.Contains(S2));
			});

			It("IsDescendantOf filters to descendants only", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_QIsDesc"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle Child1 = CreateTestRow();
				RowHandle Child2 = CreateTestRow();
				RowHandle GrandChild = CreateTestRow();
				RowHandle Unrelated = CreateTestRow();

				TedsInterface->CreateRelation(Type, Child1, Root);
				TedsInterface->CreateRelation(Type, Child2, Root);
				TedsInterface->CreateRelation(Type, GrandChild, Child1);

				using namespace Queries;
				QueryHandle Query = RegisterTestQuery(
					Select()
					.Where()
						.All<FTestColumnB>()
						.IsDescendantOf(Type, Root)
					.Compile());

				TArray<RowHandle> Results = RunQueryCollectRows(Query);
				TestTrue("Contains Child1", Results.Contains(Child1));
				TestTrue("Contains Child2", Results.Contains(Child2));
				TestTrue("Contains GrandChild", Results.Contains(GrandChild));
				TestFalse("Does not contain Root", Results.Contains(Root));
				TestFalse("Does not contain Unrelated", Results.Contains(Unrelated));
			});

			It("IsDescendantOf with bIncludeSelf includes the reference row", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_QIsDescSelf"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle Child = CreateTestRow();

				TedsInterface->CreateRelation(Type, Child, Root);

				using namespace Queries;
				QueryHandle Query = RegisterTestQuery(
					Select()
					.Where()
						.All<FTestColumnB>()
						.IsDescendantOf(Type, Root, /*bIncludeSelf=*/true)
					.Compile());

				TArray<RowHandle> Results = RunQueryCollectRows(Query);
				TestTrue("Contains Child", Results.Contains(Child));
				TestTrue("Contains Root (bIncludeSelf)", Results.Contains(Root));
			});

			It("IsAncestorOf filters to ancestors only", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_QIsAnc"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle Mid = CreateTestRow();
				RowHandle Leaf = CreateTestRow();
				RowHandle Unrelated = CreateTestRow();

				TedsInterface->CreateRelation(Type, Mid, Root);
				TedsInterface->CreateRelation(Type, Leaf, Mid);

				using namespace Queries;
				QueryHandle Query = RegisterTestQuery(
					Select()
					.Where()
						.All<FTestColumnB>()
						.IsAncestorOf(Type, Leaf)
					.Compile());

				TArray<RowHandle> Results = RunQueryCollectRows(Query);
				TestTrue("Contains Mid (parent of Leaf)", Results.Contains(Mid));
				TestTrue("Contains Root (grandparent of Leaf)", Results.Contains(Root));
				TestFalse("Does not contain Leaf itself", Results.Contains(Leaf));
				TestFalse("Does not contain Unrelated", Results.Contains(Unrelated));
			});

			It("Query with no conditions returns all matching rows", [this]()
			{
				// Baseline: verify that a query without relation conditions
				// returns all rows (i.e., no accidental filtering)
				RowHandle R1 = CreateTestRow();
				RowHandle R2 = CreateTestRow();
				RowHandle R3 = CreateTestRow();

				using namespace Queries;
				QueryHandle Query = RegisterTestQuery(
					Select()
					.Where()
						.All<FTestColumnB>()
					.Compile());

				TArray<RowHandle> Results = RunQueryCollectRows(Query);
				// All test rows have FTestColumnB since they're in TestTable
				TestTrue("Contains R1", Results.Contains(R1));
				TestTrue("Contains R2", Results.Contains(R2));
				TestTrue("Contains R3", Results.Contains(R3));
			});
		});

		// ===== T1: HasRelationObject / HasRelationSubject =====

		Describe("HasRelation helpers", [this]()
		{
			It("HasRelationObject returns false before creation, true after", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_HasObj"));
				RowHandle Subject = CreateTestRow();
				RowHandle Object = CreateTestRow();

				TestFalse("No object before creation", TedsInterface->HasRelationObject(Type, Subject));
				TedsInterface->CreateRelation(Type, Subject, Object);
				TestTrue("Has object after creation", TedsInterface->HasRelationObject(Type, Subject));
			});

			It("HasRelationSubject returns false before creation, true after", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_HasSubj"));
				RowHandle Subject = CreateTestRow();
				RowHandle Object = CreateTestRow();

				TestFalse("No subject before creation", TedsInterface->HasRelationSubject(Type, Object));
				TedsInterface->CreateRelation(Type, Subject, Object);
				TestTrue("Has subject after creation", TedsInterface->HasRelationSubject(Type, Object));
			});
		});

		// ===== T2: Post-order traversal =====

		Describe("Hierarchical Relations post-order", [this]()
		{
			It("TraverseDescendants visits all nodes in post-order", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_PostOrder"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle Child = CreateTestRow();
				RowHandle GrandChild = CreateTestRow();

				TedsInterface->CreateRelation(Type, Child, Root);
				TedsInterface->CreateRelation(Type, GrandChild, Child);

				TArray<RowHandle> Visited;
				TedsInterface->TraverseDescendants(Type, Root,
					[&Visited](RowHandle Current, RowHandle Parent, int32 Depth)
					{
						Visited.Add(Current);
					}, ICoreProvider::ETraversalOrder::PostOrder);

				TestEqual("Two descendants visited", Visited.Num(), 2);
				// Post-order: GrandChild before Child
				TestEqual("GrandChild visited first (deepest)", Visited[0], GrandChild);
				TestEqual("Child visited second", Visited[1], Child);
			});
		});

		// ===== T3: GetRelationObject for parentless row =====

		Describe("Hierarchical Relations parentless row", [this]()
		{
			It("GetRelationObject returns InvalidRowHandle for row with no parent", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_NoParent"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Orphan = CreateTestRow();

				RowHandle Result = TedsInterface->GetRelationObject(Type, Orphan);
				TestEqual("No parent returns InvalidRowHandle", Result, InvalidRowHandle);
			});
		});

		// ===== T4: HasRelation after DestroyRelation =====

		Describe("HasRelation after destroy", [this]()
		{
			It("HasRelation returns false after relation is destroyed", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_PostDestroy"));
				RowHandle Subject = CreateTestRow();
				RowHandle Object = CreateTestRow();

				TedsInterface->CreateRelation(Type, Subject, Object);
				TestTrue("Relation exists after creation", TedsInterface->HasRelation(Type, Subject, Object));

				TedsInterface->DestroyRelation(Type, Subject, Object);
				TestFalse("Relation gone after destroy", TedsInterface->HasRelation(Type, Subject, Object));
			});
		});

		// ===== T5: GetAncestors for root node =====

		Describe("GetAncestors edge cases", [this]()
		{
			It("GetAncestors returns empty for root node", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_AncRoot"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();

				TArray<RowHandle> Ancestors;
				TedsInterface->GetAncestors(Type, Root, Ancestors);
				TestEqual("Root has no ancestors", Ancestors.Num(), 0);
			});
		});

		// ===== T6: TraverseDescendants MaxDepth=0 =====

		Describe("TraverseDescendants MaxDepth edge cases", [this]()
		{
			It("TraverseDescendants with MaxDepth=0 visits no nodes", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_MD0"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle Child = CreateTestRow();

				TedsInterface->CreateRelation(Type, Child, Root);

				TArray<RowHandle> Visited;
				TedsInterface->TraverseDescendants(Type, Root,
					[&Visited](RowHandle Current, RowHandle Parent, int32 Depth)
					{
						Visited.Add(Current);
					}, ICoreProvider::ETraversalOrder::PreOrder, /*MaxDepth=*/0);

				TestEqual("No descendants visited at MaxDepth=0", Visited.Num(), 0);
			});
		});

		// ===== T7: Interval encoding containment property =====

		Describe("Interval encoding", [this]()
		{
			It("Parent interval contains child intervals after SetParentRow", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_Interval"), true, EHierarchyMode::IntervalEncoded);
				RowHandle A = CreateTestRow();
				RowHandle B = CreateTestRow();
				RowHandle C = CreateTestRow();

				// Build A -> B -> C
				RowHandle RelRowAB = TedsInterface->CreateRelation(Type, B, A);
				RowHandle RelRowBC = TedsInterface->CreateRelation(Type, C, B);

				TestTrue("Relation row AB is valid", TedsInterface->IsRowAvailable(RelRowAB));
				TestTrue("Relation row BC is valid", TedsInterface->IsRowAvailable(RelRowBC));

				const FIntervalEncodedHierarchyMetadata* MetaAB = static_cast<const FIntervalEncodedHierarchyMetadata*>(
					TedsInterface->GetColumnData(RelRowAB, FIntervalEncodedHierarchyMetadata::StaticStruct()));
				const FIntervalEncodedHierarchyMetadata* MetaBC = static_cast<const FIntervalEncodedHierarchyMetadata*>(
					TedsInterface->GetColumnData(RelRowBC, FIntervalEncodedHierarchyMetadata::StaticStruct()));

				if (TestNotNull("MetaAB exists", MetaAB) && TestNotNull("MetaBC exists", MetaBC))
				{
					TestTrue("Intervals are assigned (non-zero)", MetaAB->IntervalLeft != 0 || MetaAB->IntervalRight != 0);
					// Containment: parent AB interval contains child BC interval
					TestTrue("BC.Left > AB.Left", MetaBC->IntervalLeft > MetaAB->IntervalLeft);
					TestTrue("BC.Right < AB.Right", MetaBC->IntervalRight < MetaAB->IntervalRight);
				}
			});

			It("IsDescendantOf ignores rows of another tree with the same shape", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_IntervalTwoTrees"), true, EHierarchyMode::IntervalEncoded);
				RowHandle RootA = CreateTestRow();
				RowHandle MiddleA = CreateTestRow();
				RowHandle LeafA = CreateTestRow();
				RowHandle RootB = CreateTestRow();
				RowHandle MiddleB = CreateTestRow();
				RowHandle LeafB = CreateTestRow();

				RowHandle RelationRowMiddleA = TedsInterface->CreateRelation(Type, MiddleA, RootA);
				TedsInterface->CreateRelation(Type, LeafA, MiddleA);
				TedsInterface->CreateRelation(Type, MiddleB, RootB);
				RowHandle RelationRowLeafB = TedsInterface->CreateRelation(Type, LeafB, MiddleB);

				// Each root reserves its own range, so trees of the same shape don't receive the same intervals.
				const FIntervalEncodedHierarchyMetadata* MetadataMiddleA =
					TedsInterface->GetColumn<FIntervalEncodedHierarchyMetadata>(RelationRowMiddleA);
				const FIntervalEncodedHierarchyMetadata* MetadataLeafB =
					TedsInterface->GetColumn<FIntervalEncodedHierarchyMetadata>(RelationRowLeafB);
				if (TestNotNull("MetadataMiddleA exists", MetadataMiddleA) && TestNotNull("MetadataLeafB exists", MetadataLeafB))
				{
					const bool bLeafBBeforeMiddleA = MetadataLeafB->IntervalRight < MetadataMiddleA->IntervalLeft;
					const bool bLeafBAfterMiddleA = MetadataLeafB->IntervalLeft > MetadataMiddleA->IntervalRight;
					TestTrue("LeafB's interval lies outside MiddleA's interval", bLeafBBeforeMiddleA || bLeafBAfterMiddleA);
				}

				TestTrue("LeafA is descendant of MiddleA", TedsInterface->IsDescendantOf(Type, LeafA, MiddleA));
				TestTrue("LeafB is descendant of MiddleB", TedsInterface->IsDescendantOf(Type, LeafB, MiddleB));
				TestFalse("LeafB is not descendant of MiddleA", TedsInterface->IsDescendantOf(Type, LeafB, MiddleA));
				TestFalse("LeafA is not descendant of MiddleB", TedsInterface->IsDescendantOf(Type, LeafA, MiddleB));
			});

			It("IsDescendantOf and IsAncestorOf query conditions ignore rows of another tree with the same shape", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_QIntervalTwoTrees"), true, EHierarchyMode::IntervalEncoded);
				RowHandle RootA = CreateTestRow();
				RowHandle MiddleA = CreateTestRow();
				RowHandle LeafA = CreateTestRow();
				RowHandle RootB = CreateTestRow();
				RowHandle MiddleB = CreateTestRow();
				RowHandle LeafB = CreateTestRow();

				TedsInterface->CreateRelation(Type, MiddleA, RootA);
				TedsInterface->CreateRelation(Type, LeafA, MiddleA);
				TedsInterface->CreateRelation(Type, MiddleB, RootB);
				TedsInterface->CreateRelation(Type, LeafB, MiddleB);

				using namespace Queries;
				QueryHandle Query = RegisterTestQuery(
					Select()
					.Where()
						.All<FTestColumnB>()
						.IsDescendantOf(Type, MiddleA)
					.Compile());

				TArray<RowHandle> Results = RunQueryCollectRows(Query);
				TestTrue("Contains LeafA", Results.Contains(LeafA));
				TestFalse("Does not contain LeafB", Results.Contains(LeafB));
				TestFalse("Does not contain MiddleB", Results.Contains(MiddleB));
				TestFalse("Does not contain RootB", Results.Contains(RootB));

				QueryHandle AncestorQuery = RegisterTestQuery(
					Select()
					.Where()
						.All<FTestColumnB>()
						.IsAncestorOf(Type, LeafA)
					.Compile());

				TArray<RowHandle> AncestorResults = RunQueryCollectRows(AncestorQuery);
				TestTrue("Ancestors contain MiddleA", AncestorResults.Contains(MiddleA));
				TestTrue("Ancestors contain RootA", AncestorResults.Contains(RootA));
				TestFalse("Ancestors do not contain MiddleB", AncestorResults.Contains(MiddleB));
				TestFalse("Ancestors do not contain RootB", AncestorResults.Contains(RootB));
			});

			LatentIt("IsDescendantOf follows a subtree moved to another tree after rebalancing", EAsyncExecution::TaskGraphMainTick,
				[this](const FDoneDelegate Done)
			{
				RelationTypeHandle Type =
					RegisterSimpleRelation(TEXT("TestRel_IntervalMovedSubtree"), true, EHierarchyMode::IntervalEncoded);
				RowHandle RootA = CreateTestRow();
				RowHandle MiddleA = CreateTestRow();
				RowHandle LeafA = CreateTestRow();
				RowHandle MovedA = CreateTestRow();
				RowHandle MovedLeaf = CreateTestRow();
				RowHandle RootB = CreateTestRow();
				RowHandle MiddleB = CreateTestRow();
				RowHandle LeafB = CreateTestRow();

				TedsInterface->CreateRelation(Type, MiddleA, RootA);
				TedsInterface->CreateRelation(Type, LeafA, MiddleA);
				TedsInterface->CreateRelation(Type, MovedA, MiddleA);
				RowHandle RelationRowMovedLeaf = TedsInterface->CreateRelation(Type, MovedLeaf, MovedA);
				TedsInterface->CreateRelation(Type, MiddleB, RootB);
				TedsInterface->CreateRelation(Type, LeafB, MiddleB);

				// Moving a row with children queues the type for a rebalance at the end of the frame.
				TedsInterface->DestroyRelation(Type, MovedA, MiddleA);
				TedsInterface->CreateRelation(Type, MovedA, MiddleB);

				WaitFrames(2, [this, Type, MiddleA, MiddleB, RootB, MovedLeaf, RelationRowMovedLeaf, Done]()
				{
					TestFalse("MovedLeaf is not descendant of MiddleA", TedsInterface->IsDescendantOf(Type, MovedLeaf, MiddleA));
					TestTrue("MovedLeaf is descendant of MiddleB", TedsInterface->IsDescendantOf(Type, MovedLeaf, MiddleB));

					const FIntervalEncodedHierarchyMetadata* Metadata =
						TedsInterface->GetColumn<FIntervalEncodedHierarchyMetadata>(RelationRowMovedLeaf);
					if (TestNotNull("MovedLeaf metadata exists", Metadata))
					{
						TestEqual("MovedLeaf's root is RootB", Metadata->Root, RootB);
					}
					Done.Execute();
				});
			});

			It("IsDescendantOf excludes rows of a subtree detached from its parent", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_IntervalDetached"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle Middle = CreateTestRow();
				RowHandle Detached = CreateTestRow();
				RowHandle DetachedLeaf = CreateTestRow();

				TedsInterface->CreateRelation(Type, Middle, Root);
				TedsInterface->CreateRelation(Type, Detached, Middle);
				TedsInterface->CreateRelation(Type, DetachedLeaf, Detached);
				TestTrue("DetachedLeaf is descendant of Middle before detaching",
					TedsInterface->IsDescendantOf(Type, DetachedLeaf, Middle));

				// Detaching renumbers the subtree, so DetachedLeaf no longer falls inside Middle's interval.
				TedsInterface->DestroyRelation(Type, Detached, Middle);

				TestFalse("DetachedLeaf is not descendant of Middle", TedsInterface->IsDescendantOf(Type, DetachedLeaf, Middle));
				TestTrue("DetachedLeaf is descendant of Detached", TedsInterface->IsDescendantOf(Type, DetachedLeaf, Detached));
			});

			It("A subtree detached from its parent reports its depth below the detached row", [this]()
			{
				RelationTypeHandle Type =
					RegisterSimpleRelation(TEXT("TestRel_IntervalDetachedDepth"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle Middle = CreateTestRow();
				RowHandle Detached = CreateTestRow();
				RowHandle DetachedLeaf = CreateTestRow();

				TedsInterface->CreateRelation(Type, Middle, Root);
				TedsInterface->CreateRelation(Type, Detached, Middle);
				TedsInterface->CreateRelation(Type, DetachedLeaf, Detached);
				TestEqual("DetachedLeaf's depth is 3 before detaching", TedsInterface->GetHierarchyDepth(Type, DetachedLeaf), 3);

				TedsInterface->DestroyRelation(Type, Detached, Middle);

				TestEqual("DetachedLeaf's depth is 1", TedsInterface->GetHierarchyDepth(Type, DetachedLeaf), 1);
			});

			It("A row created under a moved subtree before the rebalance is a descendant of the moved row", [this]()
			{
				RelationTypeHandle Type =
					RegisterSimpleRelation(TEXT("TestRel_IntervalCreateUnderMoved"), true, EHierarchyMode::IntervalEncoded);
				RowHandle OldRoot = CreateTestRow();
				RowHandle OldParent = CreateTestRow();
				RowHandle Moved = CreateTestRow();
				RowHandle MovedChild = CreateTestRow();
				RowHandle NewRoot = CreateTestRow();
				RowHandle NewParent = CreateTestRow();
				RowHandle NewLeaf = CreateTestRow();

				TedsInterface->CreateRelation(Type, OldParent, OldRoot);
				TedsInterface->CreateRelation(Type, Moved, OldParent);
				TedsInterface->CreateRelation(Type, MovedChild, Moved);
				TedsInterface->CreateRelation(Type, NewParent, NewRoot);

				// Moving a row with children leaves MovedChild's interval stale until the rebalance at the end of the frame.
				TedsInterface->DestroyRelation(Type, Moved, OldParent);
				TedsInterface->CreateRelation(Type, Moved, NewParent);
				TedsInterface->CreateRelation(Type, NewLeaf, MovedChild);

				TestTrue("NewLeaf is descendant of Moved", TedsInterface->IsDescendantOf(Type, NewLeaf, Moved));
				TestTrue("NewLeaf is descendant of NewParent", TedsInterface->IsDescendantOf(Type, NewLeaf, NewParent));
			});

			LatentIt("IsDescendantOf excludes rows of a detached subtree after the frame ends", EAsyncExecution::TaskGraphMainTick,
				[this](const FDoneDelegate Done)
			{
				RelationTypeHandle Type =
					RegisterSimpleRelation(TEXT("TestRel_IntervalDetachLatent"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle Middle = CreateTestRow();
				RowHandle Detached = CreateTestRow();
				RowHandle DetachedLeaf = CreateTestRow();

				TedsInterface->CreateRelation(Type, Middle, Root);
				TedsInterface->CreateRelation(Type, Detached, Middle);
				RowHandle RelationRowDetachedLeaf = TedsInterface->CreateRelation(Type, DetachedLeaf, Detached);

				// Detaching a row with children renumbers its subtree, which has to hold up past the end of the frame.
				TedsInterface->DestroyRelation(Type, Detached, Middle);

				WaitFrames(2, [this, Type, Middle, Detached, DetachedLeaf, RelationRowDetachedLeaf, Done]()
				{
					TestFalse("DetachedLeaf is not descendant of Middle", TedsInterface->IsDescendantOf(Type, DetachedLeaf, Middle));
					TestTrue("DetachedLeaf is descendant of Detached", TedsInterface->IsDescendantOf(Type, DetachedLeaf, Detached));

					// The detached subtree is numbered as a tree of its own.
					const FIntervalEncodedHierarchyMetadata* Metadata =
						TedsInterface->GetColumn<FIntervalEncodedHierarchyMetadata>(RelationRowDetachedLeaf);
					if (TestNotNull("DetachedLeaf metadata exists", Metadata))
					{
						TestEqual("DetachedLeaf's root is Detached", Metadata->Root, Detached);
					}
					Done.Execute();
				});
			});

			LatentIt("Detaching a subtree leaves the intervals of other trees unchanged", EAsyncExecution::TaskGraphMainTick,
				[this](const FDoneDelegate Done)
			{
				RelationTypeHandle Type =
					RegisterSimpleRelation(TEXT("TestRel_IntervalDetachLocal"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle Middle = CreateTestRow();
				RowHandle Detached = CreateTestRow();
				RowHandle DetachedLeaf = CreateTestRow();
				RowHandle OtherRoot = CreateTestRow();
				RowHandle Other = CreateTestRow();

				TedsInterface->CreateRelation(Type, Middle, Root);
				TedsInterface->CreateRelation(Type, Detached, Middle);
				TedsInterface->CreateRelation(Type, DetachedLeaf, Detached);
				RowHandle RelationRowOther = TedsInterface->CreateRelation(Type, Other, OtherRoot);

				const FIntervalEncodedHierarchyMetadata* OtherMetadata =
					TedsInterface->GetColumn<FIntervalEncodedHierarchyMetadata>(RelationRowOther);
				if (!TestNotNull("Other metadata exists", OtherMetadata))
				{
					Done.Execute();
					return;
				}
				const int64 OtherLeft = OtherMetadata->IntervalLeft;
				const int64 OtherRight = OtherMetadata->IntervalRight;

				// Only the detached subtree needs new intervals, so the tree under OtherRoot keeps its own.
				TestTrue("Relation is destroyed", TedsInterface->DestroyRelation(Type, Detached, Middle));

				WaitFrames(2, [this, RelationRowOther, OtherLeft, OtherRight, Done]()
				{
					const FIntervalEncodedHierarchyMetadata* Metadata =
						TedsInterface->GetColumn<FIntervalEncodedHierarchyMetadata>(RelationRowOther);
					if (TestNotNull("Other metadata exists after the detach", Metadata))
					{
						TestEqual("Other's left interval is unchanged", Metadata->IntervalLeft, OtherLeft);
						TestEqual("Other's right interval is unchanged", Metadata->IntervalRight, OtherRight);
					}
					Done.Execute();
				});
			});

			It("IsDescendantOf excludes rows of a subtree orphaned by removing its parent row", [this]()
			{
				// CleanUp is the default policy, so removing Parent only destroys the relation rows it takes part in.
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_IntervalOrphan"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle Top = CreateTestRow();
				RowHandle Parent = CreateTestRow();
				RowHandle Orphan = CreateTestRow();
				RowHandle OrphanLeaf = CreateTestRow();

				TedsInterface->CreateRelation(Type, Top, Root);
				TedsInterface->CreateRelation(Type, Parent, Top);
				TedsInterface->CreateRelation(Type, Orphan, Parent);
				TedsInterface->CreateRelation(Type, OrphanLeaf, Orphan);
				TestTrue("OrphanLeaf is descendant of Top before removing Parent", TedsInterface->IsDescendantOf(Type, OrphanLeaf, Top));

				// Removing Parent detaches Orphan, so OrphanLeaf no longer falls inside Top's interval.
				TedsInterface->RemoveRow(Parent);
				Rows.Remove(Parent);

				TestFalse("Orphan has no parent", TedsInterface->HasRelationObject(Type, Orphan));
				TestFalse("OrphanLeaf is not descendant of Top", TedsInterface->IsDescendantOf(Type, OrphanLeaf, Top));
				TestTrue("OrphanLeaf is descendant of Orphan", TedsInterface->IsDescendantOf(Type, OrphanLeaf, Orphan));
			});

			It("Removing a parent detaches its child when the child's relation row takes part in another hierarchy", [this]()
			{
				// Outer is registered first, so a lookup that stops at the first matching tag picks it over Inner.
				RelationTypeHandle Outer =
					RegisterSimpleRelation(TEXT("TestRel_IntervalSharedTagOuter"), true, EHierarchyMode::IntervalEncoded);
				RelationTypeHandle Inner =
					RegisterSimpleRelation(TEXT("TestRel_IntervalSharedTagInner"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Parent = CreateTestRow();
				RowHandle Child = CreateTestRow();
				RowHandle Leaf = CreateTestRow();
				RowHandle OuterObject = CreateTestRow();

				RowHandle RelationRowChild = TedsInterface->CreateRelation(Inner, Child, Parent);
				TedsInterface->CreateRelation(Inner, Leaf, Child);
				// Taking part in Outer gives Child's relation row the Outer tag next to its own Inner tag.
				TedsInterface->CreateRelation(Outer, RelationRowChild, OuterObject);
				TestEqual("Leaf's depth is 2 before removing Parent", TedsInterface->GetHierarchyDepth(Inner, Leaf), 2);

				TedsInterface->RemoveRow(Parent);
				Rows.Remove(Parent);

				TestFalse("Child has no parent", TedsInterface->HasRelationObject(Inner, Child));
				TestEqual("Leaf's depth is 1", TedsInterface->GetHierarchyDepth(Inner, Leaf), 1);
				TestEqual("Leaf's root is Child", TedsInterface->GetHierarchyRoot(Inner, Leaf), Child);
			});

			It("DestroyRelation with an object that isn't the parent leaves the hierarchy unchanged", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_IntervalWrongObj"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle Parent = CreateTestRow();
				RowHandle Child = CreateTestRow();
				RowHandle Leaf = CreateTestRow();
				RowHandle Unrelated = CreateTestRow();

				TedsInterface->CreateRelation(Type, Parent, Root);
				TedsInterface->CreateRelation(Type, Child, Parent);
				TedsInterface->CreateRelation(Type, Leaf, Child);

				TestFalse("Nothing is destroyed", TedsInterface->DestroyRelation(Type, Child, Unrelated));

				TestTrue("Child keeps its parent", TedsInterface->HasRelation(Type, Child, Parent));
				TestTrue("Child is descendant of Parent", TedsInterface->IsDescendantOf(Type, Child, Parent));
				TestTrue("Leaf is descendant of Parent", TedsInterface->IsDescendantOf(Type, Leaf, Parent));
				TestTrue("Leaf is descendant of Root", TedsInterface->IsDescendantOf(Type, Leaf, Root));
			});

			It("Detaching a subtree in which a row has two parents succeeds", [this]()
			{
				RelationTypeHandle Type =
					RegisterSimpleRelation(TEXT("TestRel_IntervalTwoParents"), false, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle Detached = CreateTestRow();
				RowHandle ParentA = CreateTestRow();
				RowHandle ParentB = CreateTestRow();
				RowHandle SharedChild = CreateTestRow();

				TedsInterface->CreateRelation(Type, Detached, Root);
				TedsInterface->CreateRelation(Type, ParentA, Detached);
				TedsInterface->CreateRelation(Type, ParentB, Detached);
				TedsInterface->CreateRelation(Type, SharedChild, ParentA);
				TedsInterface->CreateRelation(Type, SharedChild, ParentB);
				TestTrue("SharedChild has both parents",
					TedsInterface->HasRelation(Type, SharedChild, ParentA) && TedsInterface->HasRelation(Type, SharedChild, ParentB));

				TestTrue("Relation is destroyed", TedsInterface->DestroyRelation(Type, Detached, Root));

				TestTrue("SharedChild is descendant of Detached", TedsInterface->IsDescendantOf(Type, SharedChild, Detached));
				TestFalse("SharedChild is not descendant of Root", TedsInterface->IsDescendantOf(Type, SharedChild, Root));
			});

			It("Registering a hierarchical relation type again leaves its interval version alone", [this]()
			{
				RelationTypeHandle Type =
					RegisterSimpleRelation(TEXT("TestRel_IntervalReregister"), true, EHierarchyMode::IntervalEncoded);
				RowHandle OldRoot = CreateTestRow();
				RowHandle OldParent = CreateTestRow();
				RowHandle Moved = CreateTestRow();
				RowHandle MovedLeaf = CreateTestRow();
				RowHandle NewRoot = CreateTestRow();
				RowHandle NewParent = CreateTestRow();

				TedsInterface->CreateRelation(Type, OldParent, OldRoot);
				TedsInterface->CreateRelation(Type, Moved, OldParent);
				TedsInterface->CreateRelation(Type, MovedLeaf, Moved);
				TedsInterface->CreateRelation(Type, NewParent, NewRoot);

				// Moving a row with children bumps the version, so MovedLeaf walks the parent chain until the next rebalance.
				TedsInterface->DestroyRelation(Type, Moved, OldParent);
				TedsInterface->CreateRelation(Type, Moved, NewParent);
				TestTrue("MovedLeaf is descendant of NewParent before registering again",
					TedsInterface->IsDescendantOf(Type, MovedLeaf, NewParent));

				TestEqual("Registering again returns the same handle",
					RegisterSimpleRelation(TEXT("TestRel_IntervalReregister"), true, EHierarchyMode::IntervalEncoded), Type);

				TestTrue("MovedLeaf is descendant of NewParent after registering again",
					TedsInterface->IsDescendantOf(Type, MovedLeaf, NewParent));
			});

			LatentIt("Rebalancing an interval encoded type in which a row has two parents succeeds", EAsyncExecution::TaskGraphMainTick,
				[this](const FDoneDelegate Done)
			{
				RelationTypeHandle Type =
					RegisterSimpleRelation(TEXT("TestRel_IntervalTwoParentsRebalance"), false, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle ParentA = CreateTestRow();
				RowHandle ParentB = CreateTestRow();
				RowHandle SharedChild = CreateTestRow();

				TedsInterface->CreateRelation(Type, SharedChild, ParentA);
				TedsInterface->CreateRelation(Type, SharedChild, ParentB);
				TedsInterface->CreateRelation(Type, ParentB, Root);
				// ParentA already has a child, so giving it a parent marks the type for rebalance at the end of the frame.
				TedsInterface->CreateRelation(Type, ParentA, Root);

				WaitFrames(2, [this, Type, Root, SharedChild, Done]()
				{
					TestTrue("SharedChild is descendant of Root", TedsInterface->IsDescendantOf(Type, SharedChild, Root));
					Done.Execute();
				});
			});
		});

		// ===== SetRelation deferred API =====

		Describe("SetRelation", [this]()
		{
			It("Basic set parent from processor: creates the relation after the query", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_SRP_Basic"), /*bExclusiveObject=*/true, EHierarchyMode::IntervalEncoded);
				RowHandle RowA = CreateTestRow();
				RowHandle RowB = CreateTestRow();

				// Initially no relation
				TestFalse("No relation before query", TedsInterface->HasRelation(Type, RowA, RowB));

				using namespace Queries;
				QueryHandle Query = RegisterTestQuery(
					Select()
					.Where()
						.All<FTestColumnB>()
					.Compile());

				TedsInterface->RunQuery(Query, CreateDirectQueryCallbackBinding(
					[&](IDirectQueryContext& Context, const RowHandle* RowHandles)
					{
						for (uint32 i = 0; i < Context.GetRowCount(); ++i)
						{
							if (RowHandles[i] == RowA)
							{
								Context.SetRelation(Type, RowA, RowB);
							}
						}
					}));

				TestTrue("Relation created after query", TedsInterface->HasRelation(Type, RowA, RowB));
			});

			It("Reparent: existing parent is removed and new one is created", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_SRP_Reparent"), /*bExclusiveObject=*/true, EHierarchyMode::IntervalEncoded);
				RowHandle RowA = CreateTestRow();
				RowHandle RowB = CreateTestRow();
				RowHandle RowC = CreateTestRow();

				// A's initial parent is B
				TedsInterface->CreateRelation(Type, RowA, RowB);
				TestTrue("Initial A->B relation", TedsInterface->HasRelation(Type, RowA, RowB));

				using namespace Queries;
				QueryHandle Query = RegisterTestQuery(
					Select()
					.Where()
						.All<FTestColumnB>()
					.Compile());

				TedsInterface->RunQuery(Query, CreateDirectQueryCallbackBinding(
					[&](IDirectQueryContext& Context, const RowHandle* RowHandles)
					{
						for (uint32 i = 0; i < Context.GetRowCount(); ++i)
						{
							if (RowHandles[i] == RowA)
							{
								Context.SetRelation(Type, RowA, RowC);
							}
						}
					}));

				TestTrue("A->C relation created", TedsInterface->HasRelation(Type, RowA, RowC));
				TestFalse("A->B relation removed", TedsInterface->HasRelation(Type, RowA, RowB));
			});

			It("Unparent: passing InvalidRowHandle removes the existing relation without creating a new one", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_SRP_Unparent"), /*bExclusiveObject=*/true, EHierarchyMode::IntervalEncoded);
				RowHandle RowA = CreateTestRow();
				RowHandle RowB = CreateTestRow();

				TedsInterface->CreateRelation(Type, RowA, RowB);
				TestTrue("Initial A->B relation", TedsInterface->HasRelation(Type, RowA, RowB));

				using namespace Queries;
				QueryHandle Query = RegisterTestQuery(
					Select()
					.Where()
						.All<FTestColumnB>()
					.Compile());

				TedsInterface->RunQuery(Query, CreateDirectQueryCallbackBinding(
					[&](IDirectQueryContext& Context, const RowHandle* RowHandles)
					{
						for (uint32 i = 0; i < Context.GetRowCount(); ++i)
						{
							if (RowHandles[i] == RowA)
							{
								Context.SetRelation(Type, RowA, InvalidRowHandle);
							}
						}
					}));

				TestFalse("A->B relation removed", TedsInterface->HasRelation(Type, RowA, RowB));
				TestEqual("A has no parent", TedsInterface->GetRelationObject(Type, RowA), InvalidRowHandle);
			});

			It("Invalid target is a no-op: no crash and no relation created", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_SRP_InvalidTarget"), /*bExclusiveObject=*/true, EHierarchyMode::IntervalEncoded);
				RowHandle SomeRow = CreateTestRow();

				using namespace Queries;
				QueryHandle Query = RegisterTestQuery(
					Select()
					.Where()
						.All<FTestColumnB>()
					.Compile());

				// Should not crash
				TedsInterface->RunQuery(Query, CreateDirectQueryCallbackBinding(
					[&](IDirectQueryContext& Context, const RowHandle*)
					{
						Context.SetRelation(Type, InvalidRowHandle, SomeRow);
					}));

				// No relation was created with SomeRow as the object
				TArray<RowHandle> Subjects;
				TedsInterface->GetRelationSubjects(Type, SomeRow, Subjects);
				TestEqual("No relation created for invalid target", Subjects.Num(), 0);
			});
		});

		// ===== SetRelations deferred API =====

		Describe("SetRelations", [this]()
		{
			It("Reconcile from processor: keeps matching relations, destroys stale ones and creates missing ones", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_SRS_Reconcile"));
				RowHandle Subject = CreateTestRow();
				RowHandle Kept = CreateTestRow();
				RowHandle Stale = CreateTestRow();
				RowHandle Added = CreateTestRow();

				const RowHandle KeptEdge = TedsInterface->CreateRelation(Type, Subject, Kept);
				TedsInterface->CreateRelation(Type, Subject, Stale);

				using namespace Queries;
				QueryHandle Query = RegisterTestQuery(
					Select()
					.Where()
						.All<FTestColumnB>()
					.Compile());

				TedsInterface->RunQuery(Query, CreateDirectQueryCallbackBinding(
					[Type, Subject, Kept, Added](IDirectQueryContext& Context, const RowHandle* RowHandles)
					{
						for (uint32 i = 0; i < Context.GetRowCount(); ++i)
						{
							if (RowHandles[i] == Subject)
							{
								Context.SetRelations(Type, Subject, FRowHandleArrayView({ Kept, Added }, FRowHandleArrayView::EFlags::None));
							}
						}
					}));

				TestEqual("Matching relation keeps its row", TedsInterface->FindRelation(Type, Subject, Kept), KeptEdge);
				TestFalse("Stale relation destroyed", TedsInterface->HasRelation(Type, Subject, Stale));
				TestTrue("Missing relation created", TedsInterface->HasRelation(Type, Subject, Added));
			});

			It("Empty object set removes every relation of the subject", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_SRS_Clear"));
				RowHandle Subject = CreateTestRow();
				RowHandle First = CreateTestRow();
				RowHandle Second = CreateTestRow();

				TedsInterface->CreateRelation(Type, Subject, First);
				TedsInterface->CreateRelation(Type, Subject, Second);
				TestTrue("Subject starts with objects", TedsInterface->HasRelationObject(Type, Subject));

				using namespace Queries;
				QueryHandle Query = RegisterTestQuery(
					Select()
					.Where()
						.All<FTestColumnB>()
					.Compile());

				TedsInterface->RunQuery(Query, CreateDirectQueryCallbackBinding(
					[Type, Subject](IDirectQueryContext& Context, const RowHandle* RowHandles)
					{
						for (uint32 i = 0; i < Context.GetRowCount(); ++i)
						{
							if (RowHandles[i] == Subject)
							{
								Context.SetRelations(Type, Subject, FRowHandleArrayView());
							}
						}
					}));

				TestFalse("Subject has no objects left", TedsInterface->HasRelationObject(Type, Subject));
			});

			It("Duplicates, the subject itself and reserved rows are skipped", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_SRS_Skip"));
				RowHandle Subject = CreateTestRow();
				RowHandle Object = CreateTestRow();
				RowHandle Reserved = TedsInterface->ReserveRow();

				using namespace Queries;
				QueryHandle Query = RegisterTestQuery(
					Select()
					.Where()
						.All<FTestColumnB>()
					.Compile());

				TedsInterface->RunQuery(Query, CreateDirectQueryCallbackBinding(
					[Type, Subject, Object, Reserved](IDirectQueryContext& Context, const RowHandle* RowHandles)
					{
						for (uint32 i = 0; i < Context.GetRowCount(); ++i)
						{
							if (RowHandles[i] == Subject)
							{
								Context.SetRelations(Type, Subject, FRowHandleArrayView({ Object, Object, Subject, Reserved }, FRowHandleArrayView::EFlags::None));
							}
						}
					}));

				TArray<RowHandle> Objects;
				TedsInterface->GetRelationObjects(Type, Subject, Objects);
				TestEqual("Only the assigned object is related, once", Objects.Num(), 1);
				TestTrue("Assigned object is related", TedsInterface->HasRelation(Type, Subject, Object));

				// Materialize the reserved row so the fixture can clean it up with the other rows.
				TedsInterface->AddRow(Reserved, TestTable);
				Rows.Add(Reserved);
			});

			It("Invalid subject is a no-op: no crash and no relation created", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_SRS_InvalidSubject"));
				RowHandle Object = CreateTestRow();

				using namespace Queries;
				QueryHandle Query = RegisterTestQuery(
					Select()
					.Where()
						.All<FTestColumnB>()
					.Compile());

				TedsInterface->RunQuery(Query, CreateDirectQueryCallbackBinding(
					[Type, Object](IDirectQueryContext& Context, const RowHandle*)
					{
						Context.SetRelations(Type, InvalidRowHandle, FRowHandleArrayView({ Object }, FRowHandleArrayView::EFlags::None));
					}));

				TestFalse("No relation created for invalid subject", TedsInterface->HasRelationSubject(Type, Object));
			});
		});

		// ===== EHierarchyMode =====

		Describe("HierarchyMode", [this]()
		{
			using namespace UE::Editor::DataStorage;

			// Helper: register a hierarchy type with the given mode
			auto MakeHierarchyType = [this](EHierarchyMode Mode, const FName& Name) -> RelationTypeHandle
			{
				FRelationRegistrationParams Params;
				Params.Name = Name;
				Params.Traits.HierarchyMode = Mode;
				Params.Traits.Object.bExclusive = true;
				RelationTypeHandle Handle = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Handle);
				return Handle;
			};

			// ----- WalkOnly -----

			Describe("WalkOnly", [this, MakeHierarchyType]()
			{
				It("IsDescendantOf true for direct child", [this, MakeHierarchyType]()
				{
					RelationTypeHandle Type = MakeHierarchyType(EHierarchyMode::WalkOnly, TEXT("TestRel_WO_Direct"));
					RowHandle Parent = CreateTestRow();
					RowHandle Child  = CreateTestRow();

					TedsInterface->CreateRelation(Type, Child, Parent);
					TestTrue("direct child is descendant", TedsInterface->IsDescendantOf(Type, Child, Parent));
				});

				It("IsDescendantOf true at depth 3", [this, MakeHierarchyType]()
				{
					RelationTypeHandle Type = MakeHierarchyType(EHierarchyMode::WalkOnly, TEXT("TestRel_WO_Depth3"));
					RowHandle Root = CreateTestRow();
					RowHandle A    = CreateTestRow();
					RowHandle B    = CreateTestRow();
					RowHandle C    = CreateTestRow();

					TedsInterface->CreateRelation(Type, A, Root);
					TedsInterface->CreateRelation(Type, B, A);
					TedsInterface->CreateRelation(Type, C, B);

					TestTrue("depth-3 descendant", TedsInterface->IsDescendantOf(Type, C, Root));
					TestFalse("root is not descendant of itself", TedsInterface->IsDescendantOf(Type, Root, Root));
				});

				It("IsDescendantOf false for sibling", [this, MakeHierarchyType]()
				{
					RelationTypeHandle Type = MakeHierarchyType(EHierarchyMode::WalkOnly, TEXT("TestRel_WO_Sibling"));
					RowHandle Root = CreateTestRow();
					RowHandle A    = CreateTestRow();
					RowHandle B    = CreateTestRow();

					TedsInterface->CreateRelation(Type, A, Root);
					TedsInterface->CreateRelation(Type, B, Root);

					TestFalse("sibling is not descendant", TedsInterface->IsDescendantOf(Type, A, B));
				});

				It("Non-leaf reparent is correct immediately (WalkOnly always walks)", [this, MakeHierarchyType]()
				{
					RelationTypeHandle Type = MakeHierarchyType(EHierarchyMode::WalkOnly, TEXT("TestRel_WO_Reparent"));
					RowHandle Root    = CreateTestRow();
					RowHandle NewRoot = CreateTestRow();
					RowHandle A       = CreateTestRow();
					RowHandle B       = CreateTestRow();
					RowHandle C       = CreateTestRow();

					TedsInterface->CreateRelation(Type, A, Root);
					TedsInterface->CreateRelation(Type, B, A);
					TedsInterface->CreateRelation(Type, C, B);

					// Reparent A under NewRoot (A already has children B, C).
					// Destroy the old parent relation first — CreateRelation does not auto-remove it.
					TedsInterface->DestroyRelation(Type, A, Root);
					TedsInterface->CreateRelation(Type, A, NewRoot);

					// WalkOnly always walks the chain — result is immediately correct
					TestTrue("depth-3 after reparent, same frame", TedsInterface->IsDescendantOf(Type, C, NewRoot));
				});

				It("GetHierarchyDepth returns correct depth", [this, MakeHierarchyType]()
				{
					RelationTypeHandle Type = MakeHierarchyType(EHierarchyMode::WalkOnly, TEXT("TestRel_WO_HDepth"));
					RowHandle Root = CreateTestRow();
					RowHandle A    = CreateTestRow();
					RowHandle B    = CreateTestRow();

					TedsInterface->CreateRelation(Type, A, Root);
					TedsInterface->CreateRelation(Type, B, A);

					TestEqual("depth of direct child", TedsInterface->GetHierarchyDepth(Type, A), 1);
					TestEqual("depth of grandchild",   TedsInterface->GetHierarchyDepth(Type, B), 2);
				});

				It("GetHierarchyRoot returns root of tree", [this, MakeHierarchyType]()
				{
					RelationTypeHandle Type = MakeHierarchyType(EHierarchyMode::WalkOnly, TEXT("TestRel_WO_HRoot"));
					RowHandle Root = CreateTestRow();
					RowHandle A    = CreateTestRow();
					RowHandle B    = CreateTestRow();

					TedsInterface->CreateRelation(Type, A, Root);
					TedsInterface->CreateRelation(Type, B, A);

					TestEqual("root of grandchild", TedsInterface->GetHierarchyRoot(Type, B), Root);
				});
			});

			// ----- Versioned -----

			Describe("IntervalEncoded", [this, MakeHierarchyType]()
			{
				It("IsDescendantOf true for direct child", [this, MakeHierarchyType]()
				{
					RelationTypeHandle Type = MakeHierarchyType(EHierarchyMode::IntervalEncoded, TEXT("TestRel_VER_Direct"));
					RowHandle Parent = CreateTestRow();
					RowHandle Child  = CreateTestRow();

					TedsInterface->CreateRelation(Type, Child, Parent);
					TestTrue("direct child is descendant", TedsInterface->IsDescendantOf(Type, Child, Parent));
				});

				It("IsDescendantOf true at depth 3", [this, MakeHierarchyType]()
				{
					RelationTypeHandle Type = MakeHierarchyType(EHierarchyMode::IntervalEncoded, TEXT("TestRel_VER_Depth3"));
					RowHandle Root = CreateTestRow();
					RowHandle A    = CreateTestRow();
					RowHandle B    = CreateTestRow();
					RowHandle C    = CreateTestRow();

					TedsInterface->CreateRelation(Type, A, Root);
					TedsInterface->CreateRelation(Type, B, A);
					TedsInterface->CreateRelation(Type, C, B);

					TestTrue("depth-3 descendant", TedsInterface->IsDescendantOf(Type, C, Root));
					TestFalse("root is not descendant of itself", TedsInterface->IsDescendantOf(Type, Root, Root));
				});

				It("IsDescendantOf false for sibling", [this, MakeHierarchyType]()
				{
					RelationTypeHandle Type = MakeHierarchyType(EHierarchyMode::IntervalEncoded, TEXT("TestRel_VER_Sibling"));
					RowHandle Root = CreateTestRow();
					RowHandle A    = CreateTestRow();
					RowHandle B    = CreateTestRow();

					TedsInterface->CreateRelation(Type, A, Root);
					TedsInterface->CreateRelation(Type, B, Root);

					TestFalse("sibling is not descendant", TedsInterface->IsDescendantOf(Type, A, B));
				});

				It("Fresh leaf insertion: IntervalLeft and IntervalVersion are non-zero", [this, MakeHierarchyType]()
				{
					RelationTypeHandle Type = MakeHierarchyType(EHierarchyMode::IntervalEncoded, TEXT("TestRel_VER_Fresh"));
					RowHandle Root  = CreateTestRow();
					RowHandle Child = CreateTestRow();

					RowHandle RelRow = TedsInterface->CreateRelation(Type, Child, Root);
					TestNotEqual("Relation row is valid", RelRow, InvalidRowHandle);

					const FIntervalEncodedHierarchyMetadata* Meta = static_cast<const FIntervalEncodedHierarchyMetadata*>(
						TedsInterface->GetColumnData(RelRow, FIntervalEncodedHierarchyMetadata::StaticStruct()));

					if (TestNotNull("Metadata exists", Meta))
					{
						TestTrue("IntervalLeft is non-zero",    Meta->IntervalLeft    != 0);
						TestTrue("IntervalVersion is non-zero", Meta->IntervalVersion != 0);
					}
				});

				It("Non-leaf reparent: correct result same frame (version fallback)", [this, MakeHierarchyType]()
				{
					RelationTypeHandle Type = MakeHierarchyType(EHierarchyMode::IntervalEncoded, TEXT("TestRel_VER_Reparent"));
					RowHandle Root    = CreateTestRow();
					RowHandle NewRoot = CreateTestRow();
					RowHandle A       = CreateTestRow();
					RowHandle B       = CreateTestRow();
					RowHandle C       = CreateTestRow();

					TedsInterface->CreateRelation(Type, A, Root);
					TedsInterface->CreateRelation(Type, B, A);
					TedsInterface->CreateRelation(Type, C, B);

					// Reparent A under NewRoot (non-leaf move — A has children).
					// Destroy the old parent relation first — CreateRelation does not auto-remove it.
					TedsInterface->DestroyRelation(Type, A, Root);
					TedsInterface->CreateRelation(Type, A, NewRoot);

					// Versioned mode falls back to parent-chain walk when version stamp is stale
					TestTrue("non-leaf reparent correct same frame",          TedsInterface->IsDescendantOf(Type, C, NewRoot));
					TestFalse("C not descendant of old Root after reparent", TedsInterface->IsDescendantOf(Type, C, Root));
				});

				It("Version isolation: TypeA reparent does not affect TypeB", [this, MakeHierarchyType]()
				{
					RelationTypeHandle TypeA = MakeHierarchyType(EHierarchyMode::IntervalEncoded, TEXT("TestRel_VER_IsoA"));
					RelationTypeHandle TypeB = MakeHierarchyType(EHierarchyMode::IntervalEncoded, TEXT("TestRel_VER_IsoB"));

					RowHandle RootA    = CreateTestRow();
					RowHandle NewRootA = CreateTestRow();
					RowHandle A1       = CreateTestRow();
					RowHandle A2       = CreateTestRow();

					RowHandle ParentB  = CreateTestRow();
					RowHandle ChildB   = CreateTestRow();

					// Build simple hierarchy in TypeA
					TedsInterface->CreateRelation(TypeA, A1, RootA);
					TedsInterface->CreateRelation(TypeA, A2, A1);

					// Build simple hierarchy in TypeB
					TedsInterface->CreateRelation(TypeB, ChildB, ParentB);

					// Non-leaf reparent in TypeA: destroy old relation first (CreateRelation does not auto-remove it)
					TedsInterface->DestroyRelation(TypeA, A1, RootA);
					TedsInterface->CreateRelation(TypeA, A1, NewRootA);

					// TypeB query must be unaffected
					TestTrue("TypeB query still works after TypeA mutation", TedsInterface->IsDescendantOf(TypeB, ChildB, ParentB));
				});

				It("GetHierarchyDepth and GetHierarchyRoot work in Versioned mode", [this, MakeHierarchyType]()
				{
					RelationTypeHandle Type = MakeHierarchyType(EHierarchyMode::IntervalEncoded, TEXT("TestRel_VER_DepthRoot"));
					RowHandle Root = CreateTestRow();
					RowHandle A    = CreateTestRow();
					RowHandle B    = CreateTestRow();

					TedsInterface->CreateRelation(Type, A, Root);
					TedsInterface->CreateRelation(Type, B, A);

					TestEqual("depth of direct child", TedsInterface->GetHierarchyDepth(Type, A), 1);
					TestEqual("depth of grandchild",   TedsInterface->GetHierarchyDepth(Type, B), 2);
					TestEqual("root of grandchild",    TedsInterface->GetHierarchyRoot(Type, B), Root);
				});
			});

			// ----- CrossMode -----

			Describe("CrossMode", [this, MakeHierarchyType]()
			{
				It("Two types with different modes operate independently", [this, MakeHierarchyType]()
				{
					RelationTypeHandle TypeWalk = MakeHierarchyType(EHierarchyMode::WalkOnly,  TEXT("TestRel_CM_Walk"));
					RelationTypeHandle TypeVers = MakeHierarchyType(EHierarchyMode::IntervalEncoded, TEXT("TestRel_CM_Vers"));

					RowHandle Root1 = CreateTestRow();
					RowHandle A1    = CreateTestRow();
					RowHandle Root2 = CreateTestRow();
					RowHandle A2    = CreateTestRow();

					TedsInterface->CreateRelation(TypeWalk, A1, Root1);
					TedsInterface->CreateRelation(TypeVers, A2, Root2);

					TestTrue("WalkOnly type works",                        TedsInterface->IsDescendantOf(TypeWalk, A1, Root1));
					TestTrue("Versioned type works",                       TedsInterface->IsDescendantOf(TypeVers, A2, Root2));
					TestFalse("cross-type: A1 not descendant in Versioned type", TedsInterface->IsDescendantOf(TypeVers, A1, Root2));
				});

				It("Disabled mode: IsDescendantOf walks the object edges", [this, MakeHierarchyType]()
				{
					RelationTypeHandle TypeDisabled = MakeHierarchyType(EHierarchyMode::Disabled, TEXT("TestRel_CM_Disabled"));
					RowHandle Root   = CreateTestRow();
					RowHandle Parent = CreateTestRow();
					RowHandle Child  = CreateTestRow();

					TedsInterface->CreateRelation(TypeDisabled, Parent, Root);
					TedsInterface->CreateRelation(TypeDisabled, Child, Parent);

					TestTrue("direct child is descendant", TedsInterface->IsDescendantOf(TypeDisabled, Child, Parent));
					TestTrue("grandchild is descendant", TedsInterface->IsDescendantOf(TypeDisabled, Child, Root));
					TestFalse("parent is not descendant of child", TedsInterface->IsDescendantOf(TypeDisabled, Parent, Child));
				});
			});
		});

		// ===== FQueryExpression: combined column + relation conditions =====

		Describe("FQueryExpression", [this]()
		{
			It("Column && relation predicate: only rows with column AND relation pass", [this]()
			{
				// A (root, no FTestColumnB), B (child of A, has FTestColumnB),
				// C (grandchild, has FTestColumnB), D (unrelated, has FTestColumnB)
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_Expr_Basic"), true, EHierarchyMode::WalkOnly);
				RowHandle A = CreateTestRow();
				RowHandle B = CreateTestRow();
				RowHandle C = CreateTestRow();
				RowHandle D = CreateTestRow();

				// Remove FTestColumnB from A so it fails the column condition
				TedsInterface->RemoveColumns<FTestColumnB>(A);

				TedsInterface->CreateRelation(Type, B, A);
				TedsInterface->CreateRelation(Type, C, B);
				// D has no relation to A at all

				using namespace Queries;
				QueryHandle Query = RegisterTestQuery(
					Select()
					.Where(TColumn<FTestColumnB>() && IsDescendantOf(Type, A))
					.Compile());

				TArray<RowHandle> Results = RunQueryCollectRows(Query);
				TestTrue("B returned (has column + is descendant)", Results.Contains(B));
				TestTrue("C returned (has column + transitive descendant)", Results.Contains(C));
				TestFalse("A excluded (no column)", Results.Contains(A));
				TestFalse("D excluded (has column, not a descendant of A)", Results.Contains(D));
			});

			It("Column && IsSubjectOf: only subjects with the column pass", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_Expr_Subj"));
				RowHandle Subject = CreateTestRow();
				RowHandle Object   = CreateTestRow();
				RowHandle Unrelated = CreateTestRow();

				// Remove column from Object so it fails column condition
				TedsInterface->RemoveColumns<FTestColumnB>(Object);

				TedsInterface->CreateRelation(Type, Subject, Object);

				using namespace Queries;
				QueryHandle Query = RegisterTestQuery(
					Select()
					.Where(TColumn<FTestColumnB>() && IsSubjectOf(Type))
					.Compile());

				TArray<RowHandle> Results = RunQueryCollectRows(Query);
				TestTrue("Subject returned (has column + is subject)", Results.Contains(Subject));
				TestFalse("Object excluded (no column)", Results.Contains(Object));
				TestFalse("Unrelated excluded (has column, not a subject)", Results.Contains(Unrelated));
			});



			It("Two relation predicates &&-ed: both conditions must hold", [this]()
			{
				RelationTypeHandle TypeA = RegisterSimpleRelation(TEXT("TestRel_Expr_AndA"));
				RelationTypeHandle TypeB = RegisterSimpleRelation(TEXT("TestRel_Expr_AndB"));
				RowHandle ObjA    = CreateTestRow();
				RowHandle ObjB    = CreateTestRow();
				RowHandle SubjA   = CreateTestRow();   // subject of A only
				RowHandle SubjB   = CreateTestRow();   // subject of B only
				RowHandle SubjAB  = CreateTestRow();   // subject of both
				RowHandle Neither = CreateTestRow();

				TedsInterface->CreateRelation(TypeA, SubjA,  ObjA);
				TedsInterface->CreateRelation(TypeB, SubjB,  ObjB);
				TedsInterface->CreateRelation(TypeA, SubjAB, ObjA);
				TedsInterface->CreateRelation(TypeB, SubjAB, ObjB);

				using namespace Queries;
				QueryHandle Query = RegisterTestQuery(
					Select()
					.Where(TColumn<FTestColumnB>() && IsSubjectOf(TypeA) && IsSubjectOf(TypeB))
					.Compile());

				TArray<RowHandle> Results = RunQueryCollectRows(Query);
				TestFalse("SubjA excluded (only subject of A)", Results.Contains(SubjA));
				TestFalse("SubjB excluded (only subject of B)", Results.Contains(SubjB));
				TestTrue("SubjAB returned (subject of both)", Results.Contains(SubjAB));
				TestFalse("Neither excluded", Results.Contains(Neither));
			});
		});

		// ===================================================================
		// Relation Changed Columns (new feature)
		// ===================================================================

		Describe("Relation Changed Columns", [this]()
		{
			It("GetRelationSubjectChangedColumn returns nullptr when not enabled", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_NoSubjChanged"));
				TestNull("No column when disabled", TedsInterface->GetRelationSubjectChangedColumn(Type));
			});

			It("GetRelationObjectChangedColumn returns nullptr when not enabled", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_NoObjChanged"));
				TestNull("No column when disabled", TedsInterface->GetRelationObjectChangedColumn(Type));
			});

			It("GetRelationSubjectChangedColumn returns non-null when enabled", [this]()
			{
				FRelationRegistrationParams Params;
				Params.Name = TEXT("TestRel_SubjChangedEnabled");
				Params.bEnableSubjectChangedColumn = true;
				RelationTypeHandle Type = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Type);

				const UScriptStruct* Col = TedsInterface->GetRelationSubjectChangedColumn(Type);
				TestNotNull("Column exists", Col);
			});

			It("GetRelationObjectChangedColumn returns non-null when enabled", [this]()
			{
				FRelationRegistrationParams Params;
				Params.Name = TEXT("TestRel_ObjChangedEnabled");
				Params.bEnableObjectChangedColumn = true;
				RelationTypeHandle Type = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Type);

				const UScriptStruct* Col = TedsInterface->GetRelationObjectChangedColumn(Type);
				TestNotNull("Column exists", Col);
			});

			It("GetRelationSubjectChangedColumn returns nullptr for InvalidRelationTypeHandle", [this]()
			{
				TestNull("Null for invalid handle",
					TedsInterface->GetRelationSubjectChangedColumn(InvalidRelationTypeHandle));
			});

			It("GetRelationObjectChangedColumn returns nullptr for InvalidRelationTypeHandle", [this]()
			{
				TestNull("Null for invalid handle",
					TedsInterface->GetRelationObjectChangedColumn(InvalidRelationTypeHandle));
			});

			It("SubjectChangedColumn is stamped on Subject after CreateRelation", [this]()
			{
				FRelationRegistrationParams Params;
				Params.Name = TEXT("TestRel_StampSubjCreate");
				Params.bEnableSubjectChangedColumn = true;
				RelationTypeHandle Type = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Type);

				const UScriptStruct* Col = TedsInterface->GetRelationSubjectChangedColumn(Type);
				RowHandle Subject = CreateTestRow();
				RowHandle Object = CreateTestRow();

				TestFalse("Column absent before", TedsInterface->HasColumns(Subject, TConstArrayView<const UScriptStruct*>({Col})));
				TedsInterface->CreateRelation(Type, Subject, Object);
				TestTrue("Column stamped on Subject", TedsInterface->HasColumns(Subject, TConstArrayView<const UScriptStruct*>({Col})));
				TestFalse("Column NOT stamped on Object", TedsInterface->HasColumns(Object, TConstArrayView<const UScriptStruct*>({Col})));
			});

			It("ObjectChangedColumn is stamped on Object after CreateRelation", [this]()
			{
				FRelationRegistrationParams Params;
				Params.Name = TEXT("TestRel_StampObjCreate");
				Params.bEnableObjectChangedColumn = true;
				RelationTypeHandle Type = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Type);

				const UScriptStruct* Col = TedsInterface->GetRelationObjectChangedColumn(Type);
				RowHandle Subject = CreateTestRow();
				RowHandle Object = CreateTestRow();

				TedsInterface->CreateRelation(Type, Subject, Object);
				TestTrue("Column stamped on Object", TedsInterface->HasColumns(Object, TConstArrayView<const UScriptStruct*>({Col})));
				TestFalse("Column NOT stamped on Subject", TedsInterface->HasColumns(Subject, TConstArrayView<const UScriptStruct*>({Col})));
			});

			It("SubjectChangedColumn is stamped on Subject after DestroyRelation", [this]()
			{
				FRelationRegistrationParams Params;
				Params.Name = TEXT("TestRel_StampSubjDestroy");
				Params.bEnableSubjectChangedColumn = true;
				RelationTypeHandle Type = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Type);

				const UScriptStruct* Col = TedsInterface->GetRelationSubjectChangedColumn(Type);
				RowHandle Subject = CreateTestRow();
				RowHandle Object = CreateTestRow();

				TedsInterface->CreateRelation(Type, Subject, Object);
				// Remove the column manually to simulate frame rollover
				TedsInterface->RemoveColumns(Subject, {Col});

				TestFalse("Column absent before destroy", TedsInterface->HasColumns(Subject, TConstArrayView<const UScriptStruct*>({Col})));
				TedsInterface->DestroyRelation(Type, Subject, Object);
				TestTrue("Column restamped after destroy", TedsInterface->HasColumns(Subject, TConstArrayView<const UScriptStruct*>({Col})));
			});

			It("Changed columns are stamped when several rows are related at once", [this]()
			{
				FRelationRegistrationParams Params;
				Params.Name = FName(*FString::Printf(TEXT("TestRel_StampBatchCreate_%d"), ++UniqueNameCounter));
				Params.bEnableSubjectChangedColumn = true;
				Params.bEnableObjectChangedColumn = true;
				RelationTypeHandle Type = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Type);

				const UScriptStruct* SubjectCol = TedsInterface->GetRelationSubjectChangedColumn(Type);
				const UScriptStruct* ObjectCol = TedsInterface->GetRelationObjectChangedColumn(Type);
				// ChangeColumns on a batch view adds the subjects' changed column in its own column change.
				const TArray<RowHandle> Subjects = { CreateTestRow(), CreateTestRow() };
				const RowHandle Object = CreateTestRow();

				TedsInterface->ChangeColumns(FRowHandleArrayView(Subjects, FRowHandleArrayView::EFlags::None))
					.AddZeroed(Queries::TRelation<Queries::ERelationMatch::SubjectOf>(Type, Object))
					.Commit();

				// BatchCreateRelations stamps the participants itself.
				const TArray<RowHandle> DirectSubjects = { CreateTestRow(), CreateTestRow() };
				const RowHandle DirectObject = CreateTestRow();
				TedsInterface->BatchCreateRelations(Type, DirectSubjects, MakeConstArrayView(&DirectObject, 1), nullptr);

				for (RowHandle Subject : Subjects)
				{
					TestTrue("ChangeColumns: pair exists", TedsInterface->HasRelation(Type, Subject, Object));
					TestTrue("ChangeColumns: subject is stamped",
						TedsInterface->HasColumns(Subject, TConstArrayView<const UScriptStruct*>({SubjectCol})));
				}
				TestTrue("ChangeColumns: object is stamped",
					TedsInterface->HasColumns(Object, TConstArrayView<const UScriptStruct*>({ObjectCol})));
				for (RowHandle Subject : DirectSubjects)
				{
					TestTrue("BatchCreateRelations: pair exists", TedsInterface->HasRelation(Type, Subject, DirectObject));
					TestTrue("BatchCreateRelations: subject is stamped",
						TedsInterface->HasColumns(Subject, TConstArrayView<const UScriptStruct*>({SubjectCol})));
				}
				TestTrue("BatchCreateRelations: object is stamped",
					TedsInterface->HasColumns(DirectObject, TConstArrayView<const UScriptStruct*>({ObjectCol})));
			});

			It("Changed columns are stamped on the pair a new exclusive pair replaces", [this]()
			{
				FRelationRegistrationParams Params;
				Params.Name = FName(*FString::Printf(TEXT("TestRel_StampBatchReplace_%d"), ++UniqueNameCounter));
				Params.bEnableObjectChangedColumn = true;
				Params.Traits.Object.bExclusive = true;
				RelationTypeHandle Type = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Type);

				const UScriptStruct* Col = TedsInterface->GetRelationObjectChangedColumn(Type);
				const RowHandle Subject = CreateTestRow();
				const RowHandle OldObject = CreateTestRow();
				const RowHandle NewObject = CreateTestRow();
				TedsInterface->ChangeColumns(Subject)
					.AddZeroed(Queries::TRelation<Queries::ERelationMatch::SubjectOf>(Type, OldObject))
					.Commit();
				// Remove the column manually to simulate frame rollover
				TedsInterface->ChangeColumns(OldObject).Remove(Col).Commit();

				TedsInterface->ChangeColumns(Subject)
					.AddZeroed(Queries::TRelation<Queries::ERelationMatch::SubjectOf>(Type, NewObject))
					.Commit();

				TestFalse("Old pair is gone", TedsInterface->HasRelation(Type, Subject, OldObject));
				TestTrue("Old object is stamped", TedsInterface->HasColumns(OldObject, TConstArrayView<const UScriptStruct*>({Col})));
				TestTrue("New object is stamped", TedsInterface->HasColumns(NewObject, TConstArrayView<const UScriptStruct*>({Col})));
			});

			It("ObjectChangedColumn is stamped on Object after DestroyRelation", [this]()
			{
				FRelationRegistrationParams Params;
				Params.Name = TEXT("TestRel_StampObjDestroy");
				Params.bEnableObjectChangedColumn = true;
				RelationTypeHandle Type = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Type);

				const UScriptStruct* Col = TedsInterface->GetRelationObjectChangedColumn(Type);
				RowHandle Subject = CreateTestRow();
				RowHandle Object = CreateTestRow();

				TedsInterface->CreateRelation(Type, Subject, Object);
				TedsInterface->RemoveColumns(Object, {Col});

				TedsInterface->DestroyRelation(Type, Subject, Object);
				TestTrue("Column restamped on Object after destroy", TedsInterface->HasColumns(Object, TConstArrayView<const UScriptStruct*>({Col})));
			});

			It("No column stamped when bEnableSubjectChangedColumn is false", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_NoStampSubj"));
				RowHandle Subject = CreateTestRow();
				RowHandle Object = CreateTestRow();

				TedsInterface->CreateRelation(Type, Subject, Object);

				// No changed column registered so nothing to check -- verify no crashes
				TestNull("No subject changed column", TedsInterface->GetRelationSubjectChangedColumn(Type));
			});

			It("Both Subject and Object columns can be enabled simultaneously", [this]()
			{
				FRelationRegistrationParams Params;
				Params.Name = TEXT("TestRel_BothChanged");
				Params.bEnableSubjectChangedColumn = true;
				Params.bEnableObjectChangedColumn = true;
				RelationTypeHandle Type = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Type);

				const UScriptStruct* SubjCol = TedsInterface->GetRelationSubjectChangedColumn(Type);
				const UScriptStruct* ObjCol = TedsInterface->GetRelationObjectChangedColumn(Type);
				RowHandle Subject = CreateTestRow();
				RowHandle Object = CreateTestRow();

				TedsInterface->CreateRelation(Type, Subject, Object);
				TestTrue("Subject column stamped", TedsInterface->HasColumns(Subject, TConstArrayView<const UScriptStruct*>({SubjCol})));
				TestTrue("Object column stamped", TedsInterface->HasColumns(Object, TConstArrayView<const UScriptStruct*>({ObjCol})));
				TestNotEqual("Subject and Object columns are distinct", SubjCol, ObjCol);
			});

			It("Hierarchy backend GetParentChangedColumnType returns non-null when bEnableParentChangedColumn=true", [this]()
			{
				FHierarchyRegistrationParams HierarchyParams;
				HierarchyParams.Name = TEXT("TestHier_ParentChangedRelations");
				HierarchyParams.bEnableParentChangedColumn = true;
				HierarchyParams.Backend = FHierarchyRegistrationParams::EBackend::Relations;
				FHierarchyHandle Handle = TedsInterface->RegisterHierarchy(HierarchyParams);

				const UScriptStruct* ParentChangedCol = TedsInterface->GetParentChangedColumnType(Handle);
				TestNotNull("ParentChangedColumn exists for Relations backend", ParentChangedCol);
			});

			It("Hierarchy backend ParentChangedColumn == SubjectChangedColumn on underlying relation type", [this]()
			{
				FHierarchyRegistrationParams HierarchyParams;
				HierarchyParams.Name = TEXT("TestHier_ParentChangedStamp");
				HierarchyParams.bEnableParentChangedColumn = true;
				HierarchyParams.Backend = FHierarchyRegistrationParams::EBackend::Relations;
				FHierarchyHandle Handle = TedsInterface->RegisterHierarchy(HierarchyParams);

				const UScriptStruct* ParentChangedCol = TedsInterface->GetParentChangedColumnType(Handle);
				if (!TestNotNull("ParentChangedColumn must exist", ParentChangedCol))
				{
					return;
				}

				// The underlying relation type shares the hierarchy's name.
				// The ParentChangedColumn for the Relations backend must equal
				// the SubjectChangedColumn on that relation type.
				const RelationTypeHandle HierarchyRelationType = TedsInterface->FindRelationType(HierarchyParams.Name);
				if (!TestNotEqual("Hierarchy relation type found",
					HierarchyRelationType, InvalidRelationTypeHandle))
				{
					return;
				}

				const UScriptStruct* SubjectChangedCol =
					TedsInterface->GetRelationSubjectChangedColumn(HierarchyRelationType);

				TestEqual("ParentChangedColumn == SubjectChangedColumn", ParentChangedCol, SubjectChangedCol);

				// CreateRelation(HierarchyRelationType, Child, Parent) stamps SubjectChangedColumn on Child.
				RowHandle Parent = CreateTestRow();
				RowHandle Child = CreateTestRow();
				TedsInterface->CreateRelation(HierarchyRelationType, Child, Parent);

				TestTrue("ParentChanged column stamped on child after relation creation",
					TedsInterface->HasColumns(Child, TConstArrayView<const UScriptStruct*>({ParentChangedCol})));
			});
		});

		Describe("GetRelationSubject (singular)", [this]()
		{
			It("returns the single subject for an exclusive-subject relation", [this]()
			{
				FRelationRegistrationParams Params;
				Params.Name = TEXT("TestRel_GetSubjSingular");
				Params.Traits.Subject.bExclusive = true;
				RelationTypeHandle Type = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Type);

				RowHandle Subject = CreateTestRow();
				RowHandle Object = CreateTestRow();

				TedsInterface->CreateRelation(Type, Subject, Object);
				RowHandle Result = TedsInterface->GetRelationSubject(Type, Object);
				TestEqual("Subject matches", Result, Subject);
			});

			It("returns InvalidRowHandle when object has no subject", [this]()
			{
				FRelationRegistrationParams Params;
				Params.Name = TEXT("TestRel_GetSubjSingularNone");
				Params.Traits.Subject.bExclusive = true;
				RelationTypeHandle Type = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Type);

				RowHandle Orphan = CreateTestRow();
				RowHandle Result = TedsInterface->GetRelationSubject(Type, Orphan);
				TestEqual("No subject returns InvalidRowHandle", Result, InvalidRowHandle);
			});
		});

		Describe("HasRelationSubjects (plural)", [this]()
		{
			It("returns false when object has no subjects", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_HasSubjsNone"));
				RowHandle Row = CreateTestRow();
				TestFalse("No subjects", TedsInterface->HasRelationSubjects(Type, Row));
			});

			It("returns true when object has at least one subject", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_HasSubjsYes"));
				RowHandle Subject = CreateTestRow();
				RowHandle Object = CreateTestRow();
				TedsInterface->CreateRelation(Type, Subject, Object);
				TestTrue("Has subjects", TedsInterface->HasRelationSubjects(Type, Object));
			});

			It("returns false after all subjects are destroyed", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_HasSubjsAfterDestroy"));
				RowHandle Subject = CreateTestRow();
				RowHandle Object = CreateTestRow();
				TedsInterface->CreateRelation(Type, Subject, Object);
				TedsInterface->DestroyRelation(Type, Subject, Object);
				TestFalse("No subjects after destroy", TedsInterface->HasRelationSubjects(Type, Object));
			});
		});

		Describe("ForEachRelationObject", [this]()
		{
			It("visits each object for a subject", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_ForEachObj"));
				RowHandle Subject = CreateTestRow();
				RowHandle Object1 = CreateTestRow();
				RowHandle Object2 = CreateTestRow();
				TedsInterface->CreateRelation(Type, Subject, Object1);
				TedsInterface->CreateRelation(Type, Subject, Object2);

				TArray<RowHandle> Visited;
				TedsInterface->ForEachRelationObject(Type, Subject,
					[&Visited](RowHandle Object) { Visited.Add(Object); });

				TestEqual("Two objects visited", Visited.Num(), 2);
				TestTrue("Contains Object1", Visited.Contains(Object1));
				TestTrue("Contains Object2", Visited.Contains(Object2));
			});

			It("visits nothing when subject has no relations", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_ForEachObjEmpty"));
				RowHandle Subject = CreateTestRow();
				int32 Count = 0;
				TedsInterface->ForEachRelationObject(Type, Subject,
					[&Count](RowHandle) { Count++; });
				TestEqual("No objects visited", Count, 0);
			});
		});

		Describe("ForEachRelationSubject", [this]()
		{
			It("visits each subject for an object", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_ForEachSubj"));
				RowHandle Subject1 = CreateTestRow();
				RowHandle Subject2 = CreateTestRow();
				RowHandle Object = CreateTestRow();
				TedsInterface->CreateRelation(Type, Subject1, Object);
				TedsInterface->CreateRelation(Type, Subject2, Object);

				TArray<RowHandle> Visited;
				TedsInterface->ForEachRelationSubject(Type, Object,
					[&Visited](RowHandle Subject) { Visited.Add(Subject); });

				TestEqual("Two subjects visited", Visited.Num(), 2);
				TestTrue("Contains Subject1", Visited.Contains(Subject1));
				TestTrue("Contains Subject2", Visited.Contains(Subject2));
			});

			It("visits nothing when object has no relations", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_ForEachSubjEmpty"));
				RowHandle Object = CreateTestRow();
				int32 Count = 0;
				TedsInterface->ForEachRelationSubject(Type, Object,
					[&Count](RowHandle) { Count++; });
				TestEqual("No subjects visited", Count, 0);
			});
		});

		Describe("TraverseAncestors", [this]()
		{
			It("visits ancestors from parent to root", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_TravAnc"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle Mid = CreateTestRow();
				RowHandle Leaf = CreateTestRow();
				TedsInterface->CreateRelation(Type, Mid, Root);
				TedsInterface->CreateRelation(Type, Leaf, Mid);

				TArray<RowHandle> Visited;
				TArray<int32> Depths;
				TedsInterface->TraverseAncestors(Type, Leaf,
					[&Visited, &Depths](RowHandle Ancestor, int32 Depth) -> bool
					{
						Visited.Add(Ancestor);
						Depths.Add(Depth);
						return true;
					});

				TestEqual("Two ancestors visited", Visited.Num(), 2);
				TestEqual("First ancestor is Mid", Visited[0], Mid);
				TestEqual("Second ancestor is Root", Visited[1], Root);
			});

			It("visits nothing for a root node", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_TravAncRoot"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				int32 Count = 0;
				TedsInterface->TraverseAncestors(Type, Root,
					[&Count](RowHandle, int32) -> bool { Count++; return true; });
				TestEqual("No ancestors for root", Count, 0);
			});

			It("supports early termination", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_TravAncEarly"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle Mid = CreateTestRow();
				RowHandle Leaf = CreateTestRow();
				TedsInterface->CreateRelation(Type, Mid, Root);
				TedsInterface->CreateRelation(Type, Leaf, Mid);

				TArray<RowHandle> Visited;
				TedsInterface->TraverseAncestors(Type, Leaf,
					[&Visited](RowHandle Ancestor, int32) -> bool
					{
						Visited.Add(Ancestor);
						return false; // stop after first
					});

				TestEqual("Only one ancestor visited (early termination)", Visited.Num(), 1);
				TestEqual("First ancestor is Mid", Visited[0], Mid);
			});
		});

		Describe("ComputeDescendantCount", [this]()
		{
			It("returns correct count for a tree", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_DescCount"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle A = CreateTestRow();
				RowHandle B = CreateTestRow();
				RowHandle C = CreateTestRow();
				TedsInterface->CreateRelation(Type, A, Root);
				TedsInterface->CreateRelation(Type, B, Root);
				TedsInterface->CreateRelation(Type, C, A);

				TestEqual("Root has 3 descendants", TedsInterface->ComputeDescendantCount(Type, Root), 3);
				TestEqual("A has 1 descendant", TedsInterface->ComputeDescendantCount(Type, A), 1);
				TestEqual("B has 0 descendants", TedsInterface->ComputeDescendantCount(Type, B), 0);
			});

			It("returns 0 for a leaf node", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_DescCountLeaf"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle Leaf = CreateTestRow();
				TedsInterface->CreateRelation(Type, Leaf, Root);
				TestEqual("Leaf has 0 descendants", TedsInterface->ComputeDescendantCount(Type, Leaf), 0);
			});

			It("returns 0 for an isolated node", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_DescCountIsolated"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Isolated = CreateTestRow();
				TestEqual("Isolated node has 0 descendants", TedsInterface->ComputeDescendantCount(Type, Isolated), 0);
			});
		});

		// ===================================================================
		// Descendant walks on many-to-many relation types
		// ===================================================================

		Describe("Many-to-many descendant walks", [this]()
		{
			struct FDiamond
			{
				RelationTypeHandle Type;
				RowHandle Root;
				RowHandle Left;
				RowHandle Right;
				RowHandle Leaf;
			};

			// Leaf is reachable from Root through both Left and Right.
			auto MakeDiamond = [this](const FName& Name) -> FDiamond
			{
				FDiamond Diamond;
				Diamond.Type = RegisterSimpleRelation(Name);
				Diamond.Root = CreateTestRow();
				Diamond.Left = CreateTestRow();
				Diamond.Right = CreateTestRow();
				Diamond.Leaf = CreateTestRow();
				TedsInterface->CreateRelation(Diamond.Type, Diamond.Left, Diamond.Root);
				TedsInterface->CreateRelation(Diamond.Type, Diamond.Right, Diamond.Root);
				TedsInterface->CreateRelation(Diamond.Type, Diamond.Leaf, Diamond.Left);
				TedsInterface->CreateRelation(Diamond.Type, Diamond.Leaf, Diamond.Right);
				return Diamond;
			};

			It("TraverseDescendants visits a shared descendant once in pre-order", [this, MakeDiamond]()
			{
				const FDiamond Diamond = MakeDiamond(TEXT("TestRel_DiamondPre"));

				TArray<RowHandle> Visited;
				TedsInterface->TraverseDescendants(Diamond.Type, Diamond.Root,
					[&Visited](RowHandle Current, RowHandle, int32)
					{
						Visited.Add(Current);
					}, ICoreProvider::ETraversalOrder::PreOrder);

				TestEqual("Three unique descendants visited", Visited.Num(), 3);
				TestTrue("Contains Left", Visited.Contains(Diamond.Left));
				TestTrue("Contains Right", Visited.Contains(Diamond.Right));
				TestTrue("Contains Leaf", Visited.Contains(Diamond.Leaf));
			});

			It("TraverseDescendants visits a shared descendant once in post-order, before both parents", [this, MakeDiamond]()
			{
				const FDiamond Diamond = MakeDiamond(TEXT("TestRel_DiamondPost"));

				TArray<RowHandle> Visited;
				TedsInterface->TraverseDescendants(Diamond.Type, Diamond.Root,
					[&Visited](RowHandle Current, RowHandle, int32)
					{
						Visited.Add(Current);
					}, ICoreProvider::ETraversalOrder::PostOrder);

				TestEqual("Three unique descendants visited", Visited.Num(), 3);
				TestEqual("Leaf visited first", Visited.IndexOfByKey(Diamond.Leaf), 0);
				TestTrue("Contains Left", Visited.Contains(Diamond.Left));
				TestTrue("Contains Right", Visited.Contains(Diamond.Right));
			});

			It("GetDescendants reports a shared descendant once", [this, MakeDiamond]()
			{
				const FDiamond Diamond = MakeDiamond(TEXT("TestRel_DiamondGet"));

				TArray<RowHandle> Descendants;
				TedsInterface->GetDescendants(Diamond.Type, Diamond.Root, Descendants);

				TestEqual("Three unique descendants", Descendants.Num(), 3);
				TestTrue("Contains Leaf", Descendants.Contains(Diamond.Leaf));
			});

			It("ComputeDescendantCount counts a shared descendant once", [this, MakeDiamond]()
			{
				const FDiamond Diamond = MakeDiamond(TEXT("TestRel_DiamondCount"));
				TestEqual("Three unique descendants", TedsInterface->ComputeDescendantCount(Diamond.Type, Diamond.Root), 3);
			});

			It("TraverseDescendants on a cycle visits each row once and stops", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_Cycle"));
				RowHandle A = CreateTestRow();
				RowHandle B = CreateTestRow();
				TedsInterface->CreateRelation(Type, B, A);
				TedsInterface->CreateRelation(Type, A, B);

				TArray<RowHandle> Visited;
				TedsInterface->TraverseDescendants(Type, A,
					[&Visited](RowHandle Current, RowHandle, int32)
					{
						Visited.Add(Current);
					});

				TestEqual("Only the other row is visited", Visited.Num(), 1);
				TestTrue("Contains B", Visited.Contains(B));
			});

			It("IsDescendantOf follows every object through a diamond", [this, MakeDiamond]()
			{
				const FDiamond Diamond = MakeDiamond(TEXT("TestRel_DiamondIsDescendant"));

				TestTrue("Leaf is descendant of Root", TedsInterface->IsDescendantOf(Diamond.Type, Diamond.Leaf, Diamond.Root));
				TestTrue("Leaf is descendant of Left", TedsInterface->IsDescendantOf(Diamond.Type, Diamond.Leaf, Diamond.Left));
				TestTrue("Leaf is descendant of Right", TedsInterface->IsDescendantOf(Diamond.Type, Diamond.Leaf, Diamond.Right));
				TestTrue("Root is ancestor of Leaf", TedsInterface->IsAncestorOf(Diamond.Type, Diamond.Root, Diamond.Leaf));
				TestFalse("Left is not descendant of Right", TedsInterface->IsDescendantOf(Diamond.Type, Diamond.Left, Diamond.Right));
				TestFalse("Root is not descendant of Leaf", TedsInterface->IsDescendantOf(Diamond.Type, Diamond.Root, Diamond.Leaf));
			});

			It("IsDescendantOf on a cycle stops once every row is visited", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_CycleIsDescendant"));
				RowHandle A = CreateTestRow();
				RowHandle B = CreateTestRow();
				RowHandle Unrelated = CreateTestRow();
				TedsInterface->CreateRelation(Type, B, A);
				TedsInterface->CreateRelation(Type, A, B);

				TestTrue("B is descendant of A", TedsInterface->IsDescendantOf(Type, B, A));
				TestTrue("A is descendant of B", TedsInterface->IsDescendantOf(Type, A, B));
				TestFalse("Unrelated is never reached", TedsInterface->IsDescendantOf(Type, A, Unrelated));
			});

			It("IsDescendantOf query predicate on a cycle stops once every row is visited", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_CycleQuery"));
				RowHandle A = CreateTestRow();
				RowHandle B = CreateTestRow();
				RowHandle Unrelated = CreateTestRow();
				TedsInterface->CreateRelation(Type, B, A);
				TedsInterface->CreateRelation(Type, A, B);

				using namespace Queries;
				QueryHandle ReachableQuery = RegisterTestQuery(
					Select()
					.Where(TColumn<FTestColumnB>() && IsDescendantOf(Type, A))
					.Compile());

				TArray<RowHandle> Reachable = RunQueryCollectRows(ReachableQuery);
				TestTrue("B returned", Reachable.Contains(B));
				TestFalse("A excluded", Reachable.Contains(A));
				TestFalse("Unrelated excluded", Reachable.Contains(Unrelated));

				// Every row in the cycle has to be walked to the end before the predicate can reject it.
				QueryHandle UnreachableQuery = RegisterTestQuery(
					Select()
					.Where(TColumn<FTestColumnB>() && IsDescendantOf(Type, Unrelated))
					.Compile());

				TArray<RowHandle> Unreachable = RunQueryCollectRows(UnreachableQuery);
				TestFalse("A never reaches Unrelated", Unreachable.Contains(A));
				TestFalse("B never reaches Unrelated", Unreachable.Contains(B));
			});

			It("IsDescendantOf ignores intervals on a non-exclusive IntervalEncoded diamond", [this]()
			{
				// Intervals keep one parent per row, so Leaf's interval only nests inside one of Left or Right.
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_DiamondInterval"), /*bExclusiveObject=*/false, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle Left = CreateTestRow();
				RowHandle Right = CreateTestRow();
				RowHandle Leaf = CreateTestRow();
				TedsInterface->CreateRelation(Type, Left, Root);
				TedsInterface->CreateRelation(Type, Right, Root);
				TedsInterface->CreateRelation(Type, Leaf, Left);
				TedsInterface->CreateRelation(Type, Leaf, Right);

				TestTrue("Leaf is descendant of Left", TedsInterface->IsDescendantOf(Type, Leaf, Left));
				TestTrue("Leaf is descendant of Right", TedsInterface->IsDescendantOf(Type, Leaf, Right));
				TestTrue("Leaf is descendant of Root", TedsInterface->IsDescendantOf(Type, Leaf, Root));
				TestFalse("Left is not descendant of Right", TedsInterface->IsDescendantOf(Type, Left, Right));

				using namespace Queries;
				QueryHandle LeftQuery = RegisterTestQuery(
					Select()
					.Where(TColumn<FTestColumnB>() && IsDescendantOf(Type, Left))
					.Compile());
				QueryHandle RightQuery = RegisterTestQuery(
					Select()
					.Where(TColumn<FTestColumnB>() && IsDescendantOf(Type, Right))
					.Compile());

				TestTrue("query: Leaf is descendant of Left", RunQueryCollectRows(LeftQuery).Contains(Leaf));
				TestTrue("query: Leaf is descendant of Right", RunQueryCollectRows(RightQuery).Contains(Leaf));
			});

			It("IsDescendantOf query predicate follows every object through a diamond", [this, MakeDiamond]()
			{
				const FDiamond Diamond = MakeDiamond(TEXT("TestRel_DiamondQuery"));
				RowHandle Unrelated = CreateTestRow();

				using namespace Queries;
				QueryHandle Query = RegisterTestQuery(
					Select()
					.Where(TColumn<FTestColumnB>() && IsDescendantOf(Diamond.Type, Diamond.Root))
					.Compile());

				TArray<RowHandle> Results = RunQueryCollectRows(Query);
				TestTrue("Left returned", Results.Contains(Diamond.Left));
				TestTrue("Right returned", Results.Contains(Diamond.Right));
				TestTrue("Leaf returned", Results.Contains(Diamond.Leaf));
				TestFalse("Root excluded", Results.Contains(Diamond.Root));
				TestFalse("Unrelated excluded", Results.Contains(Unrelated));
			});

			It("IsAncestorOf query predicate follows every object through a diamond", [this, MakeDiamond]()
			{
				const FDiamond Diamond = MakeDiamond(TEXT("TestRel_DiamondAncestorQuery"));
				RowHandle Unrelated = CreateTestRow();

				using namespace Queries;
				QueryHandle Query = RegisterTestQuery(
					Select()
					.Where(TColumn<FTestColumnB>() && IsAncestorOf(Diamond.Type, Diamond.Leaf))
					.Compile());

				TArray<RowHandle> Results = RunQueryCollectRows(Query);
				TestTrue("Root returned", Results.Contains(Diamond.Root));
				TestTrue("Left returned", Results.Contains(Diamond.Left));
				TestTrue("Right returned", Results.Contains(Diamond.Right));
				TestFalse("Leaf excluded", Results.Contains(Diamond.Leaf));
				TestFalse("Unrelated excluded", Results.Contains(Unrelated));
			});

			It("A row that loses one of two parents keeps its root and depth", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_LoseOneParent"), false, EHierarchyMode::WalkOnly);
				RowHandle Root = CreateTestRow();
				RowHandle ParentA = CreateTestRow();
				RowHandle ParentB = CreateTestRow();
				RowHandle Destroyed = CreateTestRow();
				RowHandle Removed = CreateTestRow();

				// The relation created last holds a row's hierarchy metadata, so each row starts out mapped to its ParentB relation.
				TedsInterface->CreateRelation(Type, ParentA, Root);
				TedsInterface->CreateRelation(Type, Destroyed, ParentA);
				TedsInterface->CreateRelation(Type, Destroyed, ParentB);
				TedsInterface->CreateRelation(Type, Removed, ParentA);
				TedsInterface->CreateRelation(Type, Removed, ParentB);

				TestTrue("Relation is destroyed", TedsInterface->DestroyRelation(Type, Destroyed, ParentB));
				TestEqual("Destroyed's root is Root", TedsInterface->GetHierarchyRoot(Type, Destroyed), Root);
				TestEqual("Destroyed's depth is 2", TedsInterface->GetHierarchyDepth(Type, Destroyed), 2);

				// Removing ParentB removes its relation rows without going through DestroyRelation.
				TedsInterface->RemoveRow(ParentB);
				Rows.Remove(ParentB);
				TestEqual("Removed's root is Root", TedsInterface->GetHierarchyRoot(Type, Removed), Root);
				TestEqual("Removed's depth is 2", TedsInterface->GetHierarchyDepth(Type, Removed), 2);
			});

			It("Descendants of a row that loses one of two parents take the root of the parent it keeps", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_KeepParentDescendants"), false, EHierarchyMode::WalkOnly);
				RowHandle RootA = CreateTestRow();
				RowHandle RootB = CreateTestRow();
				RowHandle Mid = CreateTestRow();
				RowHandle Leaf = CreateTestRow();

				// The relation created last holds a row's hierarchy metadata, so Mid and Leaf are rooted at RootB.
				TedsInterface->CreateRelation(Type, Mid, RootA);
				TedsInterface->CreateRelation(Type, Leaf, Mid);
				TedsInterface->CreateRelation(Type, Mid, RootB);
				TestEqual("Leaf's root starts as RootB", TedsInterface->GetHierarchyRoot(Type, Leaf), RootB);

				TestTrue("Relation is destroyed", TedsInterface->DestroyRelation(Type, Mid, RootB));
				TestEqual("Leaf's root is RootA", TedsInterface->GetHierarchyRoot(Type, Leaf), RootA);
				TestEqual("Leaf's depth is 2", TedsInterface->GetHierarchyDepth(Type, Leaf), 2);
			});

			It("A row that loses one of two parents takes the current root and depth of the parent it keeps", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_KeepMovedParent"), false, EHierarchyMode::WalkOnly);
				RowHandle Root = CreateTestRow();
				RowHandle ParentA = CreateTestRow();
				RowHandle ParentB = CreateTestRow();
				RowHandle Mid = CreateTestRow();
				RowHandle Leaf = CreateTestRow();

				// The relation created last holds a row's hierarchy metadata, so Mid's ParentB relation holds it when ParentA moves below
				// Root, and its ParentA relation keeps ParentA as its root.
				TedsInterface->CreateRelation(Type, Mid, ParentA);
				TedsInterface->CreateRelation(Type, Mid, ParentB);
				TedsInterface->CreateRelation(Type, Leaf, Mid);
				TedsInterface->CreateRelation(Type, ParentA, Root);

				TestTrue("Relation is destroyed", TedsInterface->DestroyRelation(Type, Mid, ParentB));
				TestEqual("Mid's root is Root", TedsInterface->GetHierarchyRoot(Type, Mid), Root);
				TestEqual("Mid's depth is 2", TedsInterface->GetHierarchyDepth(Type, Mid), 2);
				TestEqual("Leaf's root is Root", TedsInterface->GetHierarchyRoot(Type, Leaf), Root);
				TestEqual("Leaf's depth is 3", TedsInterface->GetHierarchyDepth(Type, Leaf), 3);
			});

			It("A row that loses a parent other than the one holding its hierarchy metadata keeps its root", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_LoseUnmappedParent"), false, EHierarchyMode::WalkOnly);
				RowHandle RootA = CreateTestRow();
				RowHandle RootB = CreateTestRow();
				RowHandle RootC = CreateTestRow();
				RowHandle Mid = CreateTestRow();
				RowHandle Leaf = CreateTestRow();

				// The relation created last holds a row's hierarchy metadata, so Mid and Leaf are rooted at RootC. Losing the first parent
				// doesn't keep the order of the remaining ones.
				TedsInterface->CreateRelation(Type, Mid, RootA);
				TedsInterface->CreateRelation(Type, Mid, RootB);
				TedsInterface->CreateRelation(Type, Leaf, Mid);
				TedsInterface->CreateRelation(Type, Mid, RootC);
				TestEqual("Leaf's root starts as RootC", TedsInterface->GetHierarchyRoot(Type, Leaf), RootC);

				TestTrue("Relation is destroyed", TedsInterface->DestroyRelation(Type, Mid, RootA));
				TestEqual("Mid's root is still RootC", TedsInterface->GetHierarchyRoot(Type, Mid), RootC);
				TestEqual("Leaf's root is still RootC", TedsInterface->GetHierarchyRoot(Type, Leaf), RootC);
			});

			It("Descendants of a row that loses its parent take it as their root", [this]()
			{
				const TPair<const TCHAR*, EHierarchyMode> Modes[] =
				{
					{ TEXT("TestRel_DetachDescendantsWalkOnly"), EHierarchyMode::WalkOnly },
					{ TEXT("TestRel_DetachDescendantsIntervals"), EHierarchyMode::IntervalEncoded }
				};
				for (const TPair<const TCHAR*, EHierarchyMode>& Mode : Modes)
				{
					RelationTypeHandle Type = RegisterSimpleRelation(Mode.Key, true, Mode.Value);
					RowHandle Root = CreateTestRow();
					RowHandle Mid = CreateTestRow();
					RowHandle Leaf = CreateTestRow();
					TedsInterface->CreateRelation(Type, Mid, Root);
					TedsInterface->CreateRelation(Type, Leaf, Mid);

					TestTrue("Relation is destroyed", TedsInterface->DestroyRelation(Type, Mid, Root));
					TestEqual("Leaf's root is Mid", TedsInterface->GetHierarchyRoot(Type, Leaf), Mid);
					TestEqual("Leaf's depth is 1", TedsInterface->GetHierarchyDepth(Type, Leaf), 1);
				}
			});
		});

		// ===================================================================
		// Invalid RelationTypeHandle robustness
		// ===================================================================

		Describe("Invalid RelationTypeHandle robustness", [this]()
		{
			It("IsValidRelationType returns false for InvalidRelationTypeHandle", [this]()
			{
				TestFalse("Invalid handle is not valid", TedsInterface->IsValidRelationType(InvalidRelationTypeHandle));
			});

			It("GetRelationTypeTraits returns nullptr for InvalidRelationTypeHandle", [this]()
			{
				TestNull("Null traits for invalid handle",
					TedsInterface->GetRelationTypeTraits(InvalidRelationTypeHandle));
			});

			It("HasRelation does not crash with InvalidRelationTypeHandle", [this]()
			{
				RowHandle A = CreateTestRow();
				RowHandle B = CreateTestRow();
				TestFalse("HasRelation returns false", TedsInterface->HasRelation(InvalidRelationTypeHandle, A, B));
			});

			It("CreateRelation returns InvalidRowHandle for InvalidRelationTypeHandle", [this]()
			{
				RowHandle A = CreateTestRow();
				RowHandle B = CreateTestRow();
				TestEqual("Returns InvalidRowHandle",
					TedsInterface->CreateRelation(InvalidRelationTypeHandle, A, B), InvalidRowHandle);
			});

			It("DestroyRelation returns false for InvalidRelationTypeHandle", [this]()
			{
				RowHandle A = CreateTestRow();
				RowHandle B = CreateTestRow();
				TestFalse("Returns false", TedsInterface->DestroyRelation(InvalidRelationTypeHandle, A, B));
			});

			It("GetRelationObjects returns empty for InvalidRelationTypeHandle", [this]()
			{
				RowHandle Row = CreateTestRow();
				TArray<RowHandle> Objects;
				TedsInterface->GetRelationObjects(InvalidRelationTypeHandle, Row, Objects);
				TestEqual("Empty objects", Objects.Num(), 0);
			});

			It("GetRelationSubjects returns empty for InvalidRelationTypeHandle", [this]()
			{
				RowHandle Row = CreateTestRow();
				TArray<RowHandle> Subjects;
				TedsInterface->GetRelationSubjects(InvalidRelationTypeHandle, Row, Subjects);
				TestEqual("Empty subjects", Subjects.Num(), 0);
			});

			It("GetRelationObject returns InvalidRowHandle for InvalidRelationTypeHandle", [this]()
			{
				RowHandle Row = CreateTestRow();
				TestEqual("Returns InvalidRowHandle",
					TedsInterface->GetRelationObject(InvalidRelationTypeHandle, Row), InvalidRowHandle);
			});

			It("GetRelationSubject returns InvalidRowHandle for InvalidRelationTypeHandle", [this]()
			{
				RowHandle Row = CreateTestRow();
				TestEqual("Returns InvalidRowHandle",
					TedsInterface->GetRelationSubject(InvalidRelationTypeHandle, Row), InvalidRowHandle);
			});

			It("HasRelationObject returns false for InvalidRelationTypeHandle", [this]()
			{
				RowHandle Row = CreateTestRow();
				TestFalse("Returns false", TedsInterface->HasRelationObject(InvalidRelationTypeHandle, Row));
			});

			It("HasRelationSubject returns false for InvalidRelationTypeHandle", [this]()
			{
				RowHandle Row = CreateTestRow();
				TestFalse("Returns false", TedsInterface->HasRelationSubject(InvalidRelationTypeHandle, Row));
			});

			It("HasRelationSubjects returns false for InvalidRelationTypeHandle", [this]()
			{
				RowHandle Row = CreateTestRow();
				TestFalse("Returns false", TedsInterface->HasRelationSubjects(InvalidRelationTypeHandle, Row));
			});

			It("ForEachRelationObject visits nothing for InvalidRelationTypeHandle", [this]()
			{
				RowHandle Row = CreateTestRow();
				int32 Count = 0;
				TedsInterface->ForEachRelationObject(InvalidRelationTypeHandle, Row,
					[&Count](RowHandle) { Count++; });
				TestEqual("Nothing visited", Count, 0);
			});

			It("ForEachRelationSubject visits nothing for InvalidRelationTypeHandle", [this]()
			{
				RowHandle Row = CreateTestRow();
				int32 Count = 0;
				TedsInterface->ForEachRelationSubject(InvalidRelationTypeHandle, Row,
					[&Count](RowHandle) { Count++; });
				TestEqual("Nothing visited", Count, 0);
			});

			It("IsDescendantOf returns false for InvalidRelationTypeHandle", [this]()
			{
				RowHandle A = CreateTestRow();
				RowHandle B = CreateTestRow();
				TestFalse("Returns false", TedsInterface->IsDescendantOf(InvalidRelationTypeHandle, A, B));
			});

			It("GetDescendants returns empty for InvalidRelationTypeHandle", [this]()
			{
				RowHandle Row = CreateTestRow();
				TArray<RowHandle> Descendants;
				TedsInterface->GetDescendants(InvalidRelationTypeHandle, Row, Descendants);
				TestEqual("Empty descendants", Descendants.Num(), 0);
			});

			It("GetAncestors returns empty for InvalidRelationTypeHandle", [this]()
			{
				RowHandle Row = CreateTestRow();
				TArray<RowHandle> Ancestors;
				TedsInterface->GetAncestors(InvalidRelationTypeHandle, Row, Ancestors);
				TestEqual("Empty ancestors", Ancestors.Num(), 0);
			});

			It("TraverseDescendants visits nothing for InvalidRelationTypeHandle", [this]()
			{
				RowHandle Row = CreateTestRow();
				int32 Count = 0;
				TedsInterface->TraverseDescendants(InvalidRelationTypeHandle, Row,
					[&Count](RowHandle, RowHandle, int32) { Count++; });
				TestEqual("Nothing visited", Count, 0);
			});

			It("TraverseAncestors visits nothing for InvalidRelationTypeHandle", [this]()
			{
				RowHandle Row = CreateTestRow();
				int32 Count = 0;
				TedsInterface->TraverseAncestors(InvalidRelationTypeHandle, Row,
					[&Count](RowHandle, int32) -> bool { Count++; return true; });
				TestEqual("Nothing visited", Count, 0);
			});

			It("ComputeDescendantCount returns 0 for InvalidRelationTypeHandle", [this]()
			{
				RowHandle Row = CreateTestRow();
				TestEqual("0 descendants", TedsInterface->ComputeDescendantCount(InvalidRelationTypeHandle, Row), 0);
			});

			It("BatchCreateRelations is a no-op for InvalidRelationTypeHandle", [this]()
			{
				RowHandle A = CreateTestRow();
				RowHandle B = CreateTestRow();
				TArray<RowHandle> Subjects = {A};
				TArray<RowHandle> Objects = {B};
				TArray<RowHandle> OutRows;
				TedsInterface->BatchCreateRelations(InvalidRelationTypeHandle, Subjects, Objects, &OutRows);
				TestEqual("No rows created", OutRows.Num(), 0);
			});
		});

		// ===================================================================
		// InvalidRowHandle robustness
		// ===================================================================

		Describe("InvalidRowHandle robustness", [this]()
		{
			It("CreateRelation with InvalidRowHandle Subject returns InvalidRowHandle", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_InvSubj"));
				RowHandle Object = CreateTestRow();
				TestEqual("Returns InvalidRowHandle",
					TedsInterface->CreateRelation(Type, InvalidRowHandle, Object), InvalidRowHandle);
			});

			It("CreateRelation with InvalidRowHandle Object returns InvalidRowHandle", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_InvObj"));
				RowHandle Subject = CreateTestRow();
				TestEqual("Returns InvalidRowHandle",
					TedsInterface->CreateRelation(Type, Subject, InvalidRowHandle), InvalidRowHandle);
			});

			It("HasRelation with InvalidRowHandle Subject returns false", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_HasInvSubj"));
				RowHandle Object = CreateTestRow();
				TestFalse("Returns false", TedsInterface->HasRelation(Type, InvalidRowHandle, Object));
			});

			It("HasRelation with InvalidRowHandle Object returns false", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_HasInvObj"));
				RowHandle Subject = CreateTestRow();
				TestFalse("Returns false", TedsInterface->HasRelation(Type, Subject, InvalidRowHandle));
			});

			It("DestroyRelation with InvalidRowHandle returns false", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_DestroyInv"));
				TestFalse("Returns false",
					TedsInterface->DestroyRelation(Type, InvalidRowHandle, InvalidRowHandle));
			});

			It("GetRelationObjects with InvalidRowHandle Subject returns empty", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_GetObjInv"));
				TArray<RowHandle> Objects;
				TedsInterface->GetRelationObjects(Type, InvalidRowHandle, Objects);
				TestEqual("No objects", Objects.Num(), 0);
			});

			It("GetRelationSubjects with InvalidRowHandle Object returns empty", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_GetSubjInv"));
				TArray<RowHandle> Subjects;
				TedsInterface->GetRelationSubjects(Type, InvalidRowHandle, Subjects);
				TestEqual("No subjects", Subjects.Num(), 0);
			});

			It("GetRelationObject with InvalidRowHandle returns InvalidRowHandle", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_GetObjSInv"), true, EHierarchyMode::IntervalEncoded);
				TestEqual("Returns InvalidRowHandle",
					TedsInterface->GetRelationObject(Type, InvalidRowHandle), InvalidRowHandle);
			});

			It("GetRelationSubject with InvalidRowHandle returns InvalidRowHandle", [this]()
			{
				FRelationRegistrationParams Params;
				Params.Name = TEXT("TestRel_GetSubjSInv");
				Params.Traits.Subject.bExclusive = true;
				RelationTypeHandle Type = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Type);
				TestEqual("Returns InvalidRowHandle",
					TedsInterface->GetRelationSubject(Type, InvalidRowHandle), InvalidRowHandle);
			});

			It("HasRelationObject with InvalidRowHandle returns false", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_HasObjInv"));
				TestFalse("Returns false", TedsInterface->HasRelationObject(Type, InvalidRowHandle));
			});

			It("HasRelationSubject with InvalidRowHandle returns false", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_HasSubjInv"));
				TestFalse("Returns false", TedsInterface->HasRelationSubject(Type, InvalidRowHandle));
			});

			It("HasRelationSubjects with InvalidRowHandle returns false", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_HasSubjsInv"));
				TestFalse("Returns false", TedsInterface->HasRelationSubjects(Type, InvalidRowHandle));
			});

			It("ForEachRelationObject with InvalidRowHandle visits nothing", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_FEObjInv"));
				int32 Count = 0;
				TedsInterface->ForEachRelationObject(Type, InvalidRowHandle,
					[&Count](RowHandle) { Count++; });
				TestEqual("Nothing visited", Count, 0);
			});

			It("ForEachRelationSubject with InvalidRowHandle visits nothing", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_FESubjInv"));
				int32 Count = 0;
				TedsInterface->ForEachRelationSubject(Type, InvalidRowHandle,
					[&Count](RowHandle) { Count++; });
				TestEqual("Nothing visited", Count, 0);
			});

			It("IsDescendantOf with InvalidRowHandle Descendant returns false", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_IsDescInvDesc"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Valid = CreateTestRow();
				TestFalse("Returns false", TedsInterface->IsDescendantOf(Type, InvalidRowHandle, Valid));
			});

			It("IsDescendantOf with InvalidRowHandle Ancestor returns false", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_IsDescInvAnc"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Valid = CreateTestRow();
				TestFalse("Returns false", TedsInterface->IsDescendantOf(Type, Valid, InvalidRowHandle));
			});

			It("GetDescendants with InvalidRowHandle returns empty", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_DescInv"), true, EHierarchyMode::IntervalEncoded);
				TArray<RowHandle> Descendants;
				TedsInterface->GetDescendants(Type, InvalidRowHandle, Descendants);
				TestEqual("Empty", Descendants.Num(), 0);
			});

			It("GetAncestors with InvalidRowHandle returns empty", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_AncInv"), true, EHierarchyMode::IntervalEncoded);
				TArray<RowHandle> Ancestors;
				TedsInterface->GetAncestors(Type, InvalidRowHandle, Ancestors);
				TestEqual("Empty", Ancestors.Num(), 0);
			});

			It("TraverseDescendants with InvalidRowHandle visits nothing", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_TravDescInv"), true, EHierarchyMode::IntervalEncoded);
				int32 Count = 0;
				TedsInterface->TraverseDescendants(Type, InvalidRowHandle,
					[&Count](RowHandle, RowHandle, int32) { Count++; });
				TestEqual("Nothing visited", Count, 0);
			});

			It("TraverseAncestors with InvalidRowHandle visits nothing", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_TravAncInv"), true, EHierarchyMode::IntervalEncoded);
				int32 Count = 0;
				TedsInterface->TraverseAncestors(Type, InvalidRowHandle,
					[&Count](RowHandle, int32) -> bool { Count++; return true; });
				TestEqual("Nothing visited", Count, 0);
			});

			It("ComputeDescendantCount with InvalidRowHandle returns 0", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_CountInv"), true, EHierarchyMode::IntervalEncoded);
				TestEqual("Returns 0", TedsInterface->ComputeDescendantCount(Type, InvalidRowHandle), 0);
			});
		});

		// ===================================================================
		// Boundary and edge cases
		// ===================================================================

		Describe("BatchCreateRelations edge cases", [this]()
		{
			It("BatchCreateRelations with empty arrays is a no-op", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_BatchEmpty"));
				TArray<RowHandle> Subjects;
				TArray<RowHandle> Objects;
				TArray<RowHandle> OutRows;
				TedsInterface->BatchCreateRelations(Type, Subjects, Objects, &OutRows);
				TestEqual("No rows created", OutRows.Num(), 0);
			});

			It("BatchCreateRelations creates one relation per Subject-Object pair", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_BatchPairs"));
				RowHandle S1 = CreateTestRow();
				RowHandle S2 = CreateTestRow();
				RowHandle O1 = CreateTestRow();
				RowHandle O2 = CreateTestRow();

				TArray<RowHandle> Subjects = {S1, S2};
				TArray<RowHandle> Objects  = {O1, O2};
				TArray<RowHandle> OutRows;
				TedsInterface->BatchCreateRelations(Type, Subjects, Objects, &OutRows);

				TestEqual("Two relation rows created", OutRows.Num(), 2);
				TestTrue("S1->O1 exists", TedsInterface->HasRelation(Type, S1, O1));
				TestTrue("S2->O2 exists", TedsInterface->HasRelation(Type, S2, O2));
			});

			It("BatchCreateRelations with nullptr OutRelationRows does not crash", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_BatchNullOut"));
				RowHandle S = CreateTestRow();
				RowHandle O = CreateTestRow();
				TArray<RowHandle> Subjects = {S};
				TArray<RowHandle> Objects = {O};
				TedsInterface->BatchCreateRelations(Type, Subjects, Objects, nullptr);
				TestTrue("Relation created", TedsInterface->HasRelation(Type, S, O));
			});

			It("BatchCreateRelations initializes hierarchy metadata for the surviving pairs when a pair is rejected", [this]()
			{
				// Mass compacts rejected pairs in place, so the returned relation rows line up with the input arrays
				// as they read back after the call; hierarchy metadata has to be initialized against that order.
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_BatchRejectedPair"), /*bExclusiveObject=*/true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle A = CreateTestRow();
				RowHandle B = CreateTestRow();
				RowHandle C = CreateTestRow();

				TestNotEqual("A->Root pre-created", TedsInterface->CreateRelation(Type, A, Root), InvalidRowHandle);

				TArray<RowHandle> Subjects = {A, B, C};
				TArray<RowHandle> Objects = {Root, Root, Root};
				TArray<RowHandle> OutRows;
				{
#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST
					AddExpectedMessage(TEXT("Relation between the two entities already exists"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
#endif
					UE::Mass::Test::FInProgressTestScope MassTestScope;
					TedsInterface->BatchCreateRelations(Type, Subjects, Objects, &OutRows);
				}

				TestEqual("Two relation rows for the surviving pairs", OutRows.Num(), 2);
				TestTrue("B->Root exists", TedsInterface->HasRelation(Type, B, Root));
				TestTrue("C->Root exists", TedsInterface->HasRelation(Type, C, Root));
				TestTrue("B is descendant of Root", TedsInterface->IsDescendantOf(Type, B, Root));
				TestTrue("C is descendant of Root", TedsInterface->IsDescendantOf(Type, C, Root));
			});

			It("BatchCreateRelations broadcast Object keeps hierarchy metadata aligned when a pair is rejected", [this]()
			{
				// A single-element Object side is shared by every pair and never reordered, while the Subject side
				// still compacts around the rejected pair.
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_BatchBroadcastObject"), /*bExclusiveObject=*/true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle A = CreateTestRow();
				RowHandle B = CreateTestRow();
				RowHandle C = CreateTestRow();

				TestNotEqual("A->Root pre-created", TedsInterface->CreateRelation(Type, A, Root), InvalidRowHandle);

				TArray<RowHandle> Subjects = {A, B, C};
				TArray<RowHandle> Objects = {Root};
				TArray<RowHandle> OutRows;
				{
#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST
					AddExpectedMessage(TEXT("Relation between the two entities already exists"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
#endif
					UE::Mass::Test::FInProgressTestScope MassTestScope;
					TedsInterface->BatchCreateRelations(Type, Subjects, Objects, &OutRows);
				}

				TestEqual("Two relation rows for the surviving pairs", OutRows.Num(), 2);
				TestTrue("B->Root exists", TedsInterface->HasRelation(Type, B, Root));
				TestTrue("C->Root exists", TedsInterface->HasRelation(Type, C, Root));
				TestTrue("B is descendant of Root", TedsInterface->IsDescendantOf(Type, B, Root));
				TestTrue("C is descendant of Root", TedsInterface->IsDescendantOf(Type, C, Root));
			});

			It("BatchCreateRelations relates one Subject to several Objects of a hierarchical type with non-exclusive roles", [this]()
			{
				RelationTypeHandle Type =
					RegisterSimpleRelation(TEXT("TestRel_BatchTwoParents"), /*bExclusiveObject=*/false, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle ParentA = CreateTestRow();
				RowHandle ParentB = CreateTestRow();
				RowHandle Child = CreateTestRow();

				TedsInterface->CreateRelation(Type, ParentA, Root);
				TedsInterface->CreateRelation(Type, ParentB, Root);

				TArray<RowHandle> Subjects = {Child, Child};
				TArray<RowHandle> Objects = {ParentA, ParentB};
				TArray<RowHandle> OutRows;
				TedsInterface->BatchCreateRelations(Type, Subjects, Objects, &OutRows);

				TestEqual("Two relation rows created", OutRows.Num(), 2);
				TArray<RowHandle> ChildObjects;
				TedsInterface->GetRelationObjects(Type, Child, ChildObjects);
				TestEqual("Child has two Objects", ChildObjects.Num(), 2);
				TestTrue("Child has ParentA", ChildObjects.Contains(ParentA));
				TestTrue("Child has ParentB", ChildObjects.Contains(ParentB));
				TestEqual("Child depth is 2", TedsInterface->GetHierarchyDepth(Type, Child), 2);
				TestTrue("Child is descendant of Root", TedsInterface->IsDescendantOf(Type, Child, Root));
			});

			It("BatchCreateRelations refuses a pair listed twice on a hierarchical type with non-exclusive roles", [this]()
			{
				// Neither role is exclusive, so Mass' repeated-pair check is the only one standing between the batch
				// and two relation rows for a single edge.
				RelationTypeHandle Type =
					RegisterSimpleRelation(TEXT("TestRel_BatchDuplicatePair"), /*bExclusiveObject=*/false, EHierarchyMode::IntervalEncoded);
				RowHandle Parent = CreateTestRow();
				RowHandle Child = CreateTestRow();

				TArray<RowHandle> Subjects = {Child, Child};
				TArray<RowHandle> Objects = {Parent, Parent};
				TArray<RowHandle> OutRows;
				{
#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST
					AddExpectedMessage(TEXT("pair cannot be listed twice in one batch of a hierarchical relation"), ELogVerbosity::Warning,
						EAutomationExpectedMessageFlags::Contains, 1);
#endif
					UE::Mass::Test::FInProgressTestScope MassTestScope;
					TedsInterface->BatchCreateRelations(Type, Subjects, Objects, &OutRows);
				}

				TestEqual("No relation rows created", OutRows.Num(), 0);
				TestFalse("Child->Parent does not exist", TedsInterface->HasRelation(Type, Child, Parent));
				TArray<RowHandle> ChildObjects;
				TedsInterface->GetRelationObjects(Type, Child, ChildObjects);
				TestEqual("Child has no Objects", ChildObjects.Num(), 0);
				TestFalse("Child is not a descendant of Parent", TedsInterface->IsDescendantOf(Type, Child, Parent));

				// The refused batch leaves nothing behind that would get in the way of relating the same pair once.
				TestNotEqual("Child->Parent created", TedsInterface->CreateRelation(Type, Child, Parent), InvalidRowHandle);
				TestTrue("Relation is destroyed", TedsInterface->DestroyRelation(Type, Child, Parent));
				TestFalse("Child->Parent is gone after one destroy", TedsInterface->HasRelation(Type, Child, Parent));
			});

			It("BatchCreateRelations keeps the hierarchy metadata of pairs that swap exclusive slots", [this]()
			{
				// With both roles exclusive, A->Y replaces A->X and B->Y, and B->X replaces B->Y and A->X.
				FRelationRegistrationParams Params;
				Params.Name = TEXT("TestRel_BatchSwapExclusive");
				Params.Traits.HierarchyMode = EHierarchyMode::IntervalEncoded;
				Params.Traits.Subject.bExclusive = true;
				Params.Traits.Object.bExclusive = true;
				const RelationTypeHandle Type = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Type);
				const RowHandle A = CreateTestRow();
				const RowHandle B = CreateTestRow();
				const RowHandle X = CreateTestRow();
				const RowHandle Y = CreateTestRow();
				TestNotEqual("A->X pre-created", TedsInterface->CreateRelation(Type, A, X), InvalidRowHandle);
				TestNotEqual("B->Y pre-created", TedsInterface->CreateRelation(Type, B, Y), InvalidRowHandle);

				const TArray<RowHandle> Subjects = { A, B };
				const TArray<RowHandle> Objects = { Y, X };
				TedsInterface->BatchCreateRelations(Type, Subjects, Objects, nullptr);

				TestTrue("A->Y exists", TedsInterface->HasRelation(Type, A, Y));
				TestTrue("B->X exists", TedsInterface->HasRelation(Type, B, X));
				TestFalse("A->X is gone", TedsInterface->HasRelation(Type, A, X));
				TestFalse("B->Y is gone", TedsInterface->HasRelation(Type, B, Y));
				TestTrue("A is descendant of Y", TedsInterface->IsDescendantOf(Type, A, Y));
				TestTrue("B is descendant of X", TedsInterface->IsDescendantOf(Type, B, X));

				// X and Y are roots without relation rows, so the checks above walk the pairs. The metadata of the new relation rows
				// has to be set up for the pair that ended up in the slot.
				const TPair<RowHandle, RowHandle> SwappedPairs[] = { { A, Y }, { B, X } };
				for (const TPair<RowHandle, RowHandle>& Pair : SwappedPairs)
				{
					const RowHandle RelationRow = TedsInterface->FindRelation(Type, Pair.Key, Pair.Value);
					const FIntervalEncodedHierarchyMetadata* Metadata = TedsInterface->GetColumn<FIntervalEncodedHierarchyMetadata>(RelationRow);
					if (TestNotNull("Relation row has hierarchy metadata", Metadata))
					{
						TestEqual("Root is the new object", Metadata->Root, Pair.Value);
						TestEqual("Depth is one below the root", Metadata->Depth, 1);
						TestTrue("Interval is assigned", Metadata->IntervalLeft != 0 || Metadata->IntervalRight != 0);
					}
				}
			});
		});

		Describe("Exclusivity -- bExclusiveSubject", [this]()
		{
			It("Exclusive Subject rejects second Subject for same Object", [this]()
			{
				FRelationRegistrationParams Params;
				Params.Name = TEXT("TestRel_ExclSubj");
				Params.Traits.Subject.bExclusive = true;
				RelationTypeHandle Type = TedsInterface->RegisterRelationType(Params);
				RegisteredRelationTypes.Add(Type);

				RowHandle Subject1 = CreateTestRow();
				RowHandle Subject2 = CreateTestRow();
				RowHandle Object = CreateTestRow();

				RowHandle Rel1 = TedsInterface->CreateRelation(Type, Subject1, Object);
				TestNotEqual("First relation created", Rel1, InvalidRowHandle);

				// Second relation with same Object should be rejected:
				// Subject.bExclusive means an Object may have at most one Subject.
				RowHandle Rel2 = TedsInterface->CreateRelation(Type, Subject2, Object);
				TArray<RowHandle> Subjects;
				TedsInterface->GetRelationSubjects(Type, Object, Subjects);
				TestEqual("Object has at most one subject", Subjects.Num(), 1);
			});
		});

		Describe("GetRelationSubjects empty case", [this]()
		{
			It("GetRelationSubjects returns empty for row with no subjects", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_GetSubjEmpty"));
				RowHandle Row = CreateTestRow();
				TArray<RowHandle> Subjects;
				TedsInterface->GetRelationSubjects(Type, Row, Subjects);
				TestEqual("No subjects", Subjects.Num(), 0);
			});
		});

		Describe("Hierarchy leaf and isolated node edge cases", [this]()
		{
			It("GetDescendants returns empty for a leaf node", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_DescLeaf"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle Leaf = CreateTestRow();
				TedsInterface->CreateRelation(Type, Leaf, Root);
				TArray<RowHandle> Descendants;
				TedsInterface->GetDescendants(Type, Leaf, Descendants);
				TestEqual("Leaf has no descendants", Descendants.Num(), 0);
			});

			It("GetHierarchyRoot on an isolated node returns itself", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_RootIsolated"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Isolated = CreateTestRow();
				TestEqual("Isolated node is its own root",
					TedsInterface->GetHierarchyRoot(Type, Isolated), Isolated);
			});

			It("GetHierarchyDepth on an isolated node returns 0", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_DepthIsolated"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Isolated = CreateTestRow();
				TestEqual("Isolated node depth is 0",
					TedsInterface->GetHierarchyDepth(Type, Isolated), 0);
			});

			It("TraverseDescendants on a leaf visits nothing", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_TravLeaf"), true, EHierarchyMode::IntervalEncoded);
				RowHandle Root = CreateTestRow();
				RowHandle Leaf = CreateTestRow();
				TedsInterface->CreateRelation(Type, Leaf, Root);
				int32 Count = 0;
				TedsInterface->TraverseDescendants(Type, Leaf,
					[&Count](RowHandle, RowHandle, int32) { Count++; });
				TestEqual("Leaf has no descendants to traverse", Count, 0);
			});
		});

		// ===================================================================
		// HasRelation guard: unassigned (removed) rows
		// ===================================================================

		Describe("HasRelation.InvalidRows", [this]()
		{
			// These tests exercise the IsRowAssigned guard added to HasRelation.
			// A removed row retains a structurally well-formed handle whose
			// serial number no longer matches, so IsRowAssigned returns false.
			// The guard must catch this before asking Mass's RelationManager,
			// which otherwise treats the recycled entity handle as valid.

			It("HasRelation returns false when Subject row has been removed", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_HasRelGuard_RemovedSubj"));
				RowHandle Object = CreateTestRow();

				// Create a row, then immediately remove it so IsRowAssigned returns false.
				RowHandle RemovedSubject = TedsInterface->AddRow(TestTable);
				TedsInterface->RemoveRow(RemovedSubject);

				TestFalse("Removed Subject returns false",
					TedsInterface->HasRelation(Type, RemovedSubject, Object));
			});

			It("HasRelation returns false when Object row has been removed", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_HasRelGuard_RemovedObj"));
				RowHandle Subject = CreateTestRow();

				RowHandle RemovedObject = TedsInterface->AddRow(TestTable);
				TedsInterface->RemoveRow(RemovedObject);

				TestFalse("Removed Object returns false",
					TedsInterface->HasRelation(Type, Subject, RemovedObject));
			});

			It("HasRelation returns false when both rows have been removed", [this]()
			{
				RelationTypeHandle Type = RegisterSimpleRelation(TEXT("TestRel_HasRelGuard_BothRemoved"));

				RowHandle RemovedSubject = TedsInterface->AddRow(TestTable);
				TedsInterface->RemoveRow(RemovedSubject);

				RowHandle RemovedObject = TedsInterface->AddRow(TestTable);
				TedsInterface->RemoveRow(RemovedObject);

				TestFalse("Both removed returns false",
					TedsInterface->HasRelation(Type, RemovedSubject, RemovedObject));
			});
		});

		AfterEach([this]()
		{
			FTSTicker::RemoveTicker(TickerHandle);
			TickerHandle.Reset();

			for (RowHandle Row : Rows)
			{
				TedsInterface->RemoveRow(Row);
			}
			Rows.Empty(Rows.Num());

			for (QueryHandle QH : QueryHandles)
			{
				TedsInterface->UnregisterQuery(QH);
			}
			QueryHandles.Empty(QueryHandles.Num());

			RegisteredRelationTypes.Empty();
			TedsInterface = nullptr;
		});
	}
}

#endif // WITH_TESTS
