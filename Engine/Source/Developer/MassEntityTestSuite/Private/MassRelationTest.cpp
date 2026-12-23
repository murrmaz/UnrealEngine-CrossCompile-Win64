// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AITestsCommon.h"
#include "HAL/PlatformTLS.h"
#include "Mass/Debugger.h"
#include "Mass/EntityBuilder.h"
#include "Mass/RelationManager.h"
#include "MassEntityTestTypes.h"
#include "Tests/EnsureScope.h"
#include "UObject/ObjectHandleTracking.h"
#include "UObject/UObjectArray.h"

#define LOCTEXT_NAMESPACE "MassTest"

UE_DISABLE_OPTIMIZATION_SHIP

namespace UE::Mass::Test::Relations
{
	using namespace UE::Mass;

	struct FRelationTestBase : FEntityTestBase
	{
		UScriptStruct* MyRelationType = nullptr;
		const FRelationTypeTraits* RelationTraits = nullptr;
		FTypeHandle RelationTypeHandle;
		FRelationManager* RelationshipManagerPtr = nullptr;

		static TNotNull<UScriptStruct*> MakeRelationType(FName TypeName)
		{
			UScriptStruct* NewStruct = NewObject<UScriptStruct>(GetTransientPackageAsObject(), FName(*FString::Printf(TEXT("Relation_%s"), *TypeName.ToString())), RF_Public);
			NewStruct->SetSuperStruct(FMassRelation::StaticStruct());
			// Nothing links a fabricated struct for us: this computes size and alignment and marks the C++ struct
			// ops as resolved, which UScriptStruct's accessors assert on.
			NewStruct->StaticLink(/*bRelinkExistingProperties=*/true);

			return NewStruct;
		}

		template<UE::Mass::CElement TBase>
		static TNotNull<UScriptStruct*> MakeElementType(FName TypeName)
		{	
			UScriptStruct* NewStruct = NewObject<UScriptStruct>(GetTransientPackageAsObject(), FName(*FString::Printf(TEXT("%s"), *TypeName.ToString())), RF_Public);
			NewStruct->SetSuperStruct(TBase::StaticStruct());
			NewStruct->StaticLink(/*bRelinkExistingProperties=*/true);
			return NewStruct;
		}

		static FRelationTypeTraits CreateRelationTypeDescription(const FName FragmentName)
		{
			UScriptStruct* FragmentType = MakeRelationType(FragmentName);
			return CreateRelationTypeDescription(FragmentType);
		}

		static FRelationTypeTraits CreateRelationTypeDescription(TNotNull<UScriptStruct*> RelationType)
		{
			FRelationTypeTraits RelationTraits(RelationType);
			RelationTraits.RoleTraits[static_cast<uint8>(ERelationRole::Object)].DestructionPolicy = ERemovalPolicy::Destroy;
			RelationTraits.RoleTraits[static_cast<uint8>(ERelationRole::Object)].bExclusive = true;
			RelationTraits.RoleTraits[static_cast<uint8>(ERelationRole::Subject)].DestructionPolicy = ERemovalPolicy::CleanUp;
			RelationTraits.RoleTraits[static_cast<uint8>(ERelationRole::Subject)].bExclusive = false;
			RelationTraits.bHierarchical = true;
			return RelationTraits;
		}

		virtual bool SetUp() override
		{
			if (FEntityTestBase::SetUp())
			{
				MyRelationType = MakeRelationType("MyChildOfRelation");
				FRelationTypeTraits TempRelationTraits = CreateRelationTypeDescription("MyChildOfRelation");
				TweakRelation(TempRelationTraits);
				RelationTypeHandle = EntityManager->GetTypeManager().RegisterType(MoveTemp(TempRelationTraits));
				RelationTraits = &EntityManager->GetTypeManager().GetRelationTypeChecked(RelationTypeHandle);
				RelationshipManagerPtr = &EntityManager->GetRelationManager();
			}
			return RelationTypeHandle.IsValid();
		}

		virtual void TweakRelation(FRelationTypeTraits& TempRelationTraits)
		{
		}

		FMassEntityHandle GetRelationSubject(const FMassEntityHandle ObjectEntity) const 
		{
			check(RelationshipManagerPtr);
			TArray<FMassEntityHandle> Subjects = RelationshipManagerPtr->GetRelationSubjects(RelationTypeHandle, ObjectEntity);
			return Subjects.Num() ? Subjects[0] : FMassEntityHandle();
		}

		FMassEntityHandle GetRelationObject(const FMassEntityHandle SubjectEntity) const
		{
			check(RelationshipManagerPtr);
			TArray<FMassEntityHandle> Objects = RelationshipManagerPtr->GetRelationObjects(RelationTypeHandle, SubjectEntity);
			return Objects.Num() ? Objects[0] : FMassEntityHandle();
		}
	};

	struct FSingleRelationCreation : FRelationTestBase
	{
		FMassArchetypeHandle OriginalArchetype;
		TArray<FMassEntityHandle> CreatedEntities;

		virtual bool SetUp() override
		{
			FRelationTestBase::SetUp();
			OriginalArchetype = IntsArchetype;
			EntityManager->BatchCreateEntities(OriginalArchetype, 2, CreatedEntities);
			return true;
		}

		virtual bool InstantTest() override
		{
			const FMassEntityHandle ChildEntity = CreatedEntities[0];
			const FMassEntityHandle ParentEntity = CreatedEntities[1];

			FMassEntityHandle CreatedRelationEntity = RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, ChildEntity, ParentEntity);
			EntityManager->FlushCommands();

			AITEST_TRUE("Valid relation entity has been created", CreatedRelationEntity.IsValid());

			TArray<FMassEntityHandle> TestedEntities = RelationshipManagerPtr->GetRelationSubjects(RelationTypeHandle, ChildEntity);
			AITEST_TRUE("No subjects point to the ChildEntity as the relation's object", TestedEntities.IsEmpty());
			TestedEntities = RelationshipManagerPtr->GetRelationSubjects(RelationTypeHandle, ParentEntity);
			AITEST_TRUE("ParentEntity is an object of a relation of the given type", TestedEntities.Num() > 0);
			AITEST_TRUE("ParentEntity is an object of exactly one relation of the given type", TestedEntities.Num() == 1);
			AITEST_TRUE("The ChildEntity is the subject of the give relation, where ParentEntity is the object", TestedEntities[0] == ChildEntity);

			TestedEntities = RelationshipManagerPtr->GetRelationObjects(RelationTypeHandle, ChildEntity);
			AITEST_TRUE("The ChildEntity is has exactly one object for the given relation type", TestedEntities.Num() == 1);
			AITEST_TRUE("The object for the given relation for the ChildEntity is the ParentEntity", TestedEntities[0] == ParentEntity);
			TestedEntities = RelationshipManagerPtr->GetRelationObjects(RelationTypeHandle, ParentEntity);
			AITEST_TRUE("The ParentEntity has no objects for the given relation type", TestedEntities.IsEmpty());

			RelationshipManagerPtr->DestroyRelationInstance(RelationTypeHandle, ChildEntity, ParentEntity);
			EntityManager->FlushCommands();
			TestedEntities = RelationshipManagerPtr->GetRelationSubjects(RelationTypeHandle, ChildEntity);
			AITEST_TRUE("No relation subjects for ChildEntity still", TestedEntities.IsEmpty());
			TestedEntities = RelationshipManagerPtr->GetRelationSubjects(RelationTypeHandle, ParentEntity);
			AITEST_TRUE("No relation subjects for ParentEntity anymore", TestedEntities.IsEmpty());

			TestedEntities = RelationshipManagerPtr->GetRelationObjects(RelationTypeHandle, ChildEntity);
			AITEST_TRUE("No relation objects for ChildEntity anymore", TestedEntities.IsEmpty());
			TestedEntities = RelationshipManagerPtr->GetRelationObjects(RelationTypeHandle, ParentEntity);
			AITEST_TRUE("No relation objects for ParentEntity still", TestedEntities.IsEmpty());

			return true;
		}

	};
	IMPLEMENT_AI_INSTANT_TEST(FSingleRelationCreation, "System.Mass.Relations.CreateSingle");

	struct FCreationWithAdditionalElements : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			TArray<FMassEntityHandle> CreatedEntities;
			EntityManager->BatchCreateEntities(IntsArchetype, 4, CreatedEntities);

			const UScriptStruct* AdditionalElements[] = { FTestFragment_Float::StaticStruct(), FTestTag_A::StaticStruct() };
			const TArray<FMassEntityHandle> ExtendedRelationEntities = RelationshipManagerPtr->CreateRelationInstances(RelationTypeHandle
				, MakeArrayView(&CreatedEntities[0], 1), MakeArrayView(&CreatedEntities[1], 1)
				, { .AdditionalRelationElements = AdditionalElements });
			const TArray<FMassEntityHandle> PlainRelationEntities = RelationshipManagerPtr->CreateRelationInstances(RelationTypeHandle
				, MakeArrayView(&CreatedEntities[2], 1), MakeArrayView(&CreatedEntities[3], 1));
			EntityManager->FlushCommands();

			AITEST_EQUAL("Number of relation entities created with additional elements", ExtendedRelationEntities.Num(), 1);
			AITEST_EQUAL("Number of relation entities created without additional elements", PlainRelationEntities.Num(), 1);
			AITEST_EQUAL("Relation with additional elements is created", GetRelationObject(CreatedEntities[0]), CreatedEntities[1]);
			AITEST_EQUAL("Relation without additional elements is created", GetRelationObject(CreatedEntities[2]), CreatedEntities[3]);

			const FMassEntityHandle ExtendedRelationEntity = ExtendedRelationEntities[0];
			AITEST_TRUE("Relation entity has the additional fragment"
				, EntityManager->GetFragmentDataPtr<FTestFragment_Float>(ExtendedRelationEntity) != nullptr);
			AITEST_TRUE("Relation entity has the additional tag", EntityManager->DoesEntityHaveElement<FTestTag_A>(ExtendedRelationEntity));
			AITEST_TRUE("Relation entity keeps the relation fragment"
				, EntityManager->GetFragmentDataPtr<FMassRelationFragment>(ExtendedRelationEntity) != nullptr);

			const UScriptStruct* RelationTag = RelationTypeHandle.GetScriptStruct();
			const FMassArchetypeHandle PlainArchetype = EntityManager->CreateArchetype({ FMassRelationFragment::StaticStruct(), RelationTag });
			const FMassArchetypeHandle ExtendedArchetype = EntityManager->CreateArchetype(
				{ FMassRelationFragment::StaticStruct(), RelationTag, FTestFragment_Float::StaticStruct(), FTestTag_A::StaticStruct() });

			AITEST_EQUAL("Archetype with additional elements", EntityManager->GetArchetypeForEntity(ExtendedRelationEntity), ExtendedArchetype);
			AITEST_EQUAL("Archetype with an empty list", EntityManager->GetArchetypeForEntity(PlainRelationEntities[0]), PlainArchetype);

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FCreationWithAdditionalElements, "System.Mass.Relations.CreateWithAdditionalElements");

	struct FCreationWithAdditionalRoleElements : FRelationTestBase
	{
		virtual void TweakRelation(FRelationTypeTraits& TempRelationTraits) override
		{
			// not hierarchical, so nothing but the role elements and the additional ones changes the subjects' and objects' composition
			TempRelationTraits.bHierarchical = false;
		}

		virtual bool InstantTest() override
		{
			TArray<FMassEntityHandle> CreatedEntities;
			EntityManager->BatchCreateEntities(IntsArchetype, 4, CreatedEntities);

			const UScriptStruct* SubjectElements[] = { FTestTag_A::StaticStruct() };
			const UScriptStruct* ObjectElements[] = { FTestTag_B::StaticStruct(), FTestFragment_Float::StaticStruct() };
			RelationshipManagerPtr->CreateRelationInstances(RelationTypeHandle, MakeArrayView(&CreatedEntities[0], 1)
				, MakeArrayView(&CreatedEntities[1], 1)
				, { .AdditionalSubjectElements = SubjectElements, .AdditionalObjectElements = ObjectElements });
			EntityManager->FlushCommands();

			const UScriptStruct* RelationTag = RelationTypeHandle.GetScriptStruct();
			FMassArchetypeCompositionDescriptor IntsComposition = EntityManager->GetArchetypeComposition(IntsArchetype);

			FMassArchetypeCompositionDescriptor SubjectComposition = IntsComposition;
			SubjectComposition.Add(RelationTag);
			SubjectComposition.Add<FTestTag_A>();
			FMassArchetypeCompositionDescriptor ObjectComposition = IntsComposition;
			ObjectComposition.Add(RelationTag);
			ObjectComposition.Add<FTestTag_B>();
			ObjectComposition.Add<FTestFragment_Float>();
			AITEST_TRUE("Add gives the subject its role element and additional elements"
				, EntityManager->GetArchetypeComposition(EntityManager->GetArchetypeForEntity(CreatedEntities[0])).IsEquivalent(SubjectComposition));
			AITEST_TRUE("Add gives the object its role element and additional elements"
				, EntityManager->GetArchetypeComposition(EntityManager->GetArchetypeForEntity(CreatedEntities[1])).IsEquivalent(ObjectComposition));

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FCreationWithAdditionalRoleElements, "System.Mass.Relations.CreateWithAdditionalRoleElements");

	struct FDeferredCreationWithAdditionalRoleElements : FRelationTestBase
	{
		virtual void TweakRelation(FRelationTypeTraits& TempRelationTraits) override
		{
			// not hierarchical, so nothing but the role elements and the additional ones changes the subjects' and objects' composition
			TempRelationTraits.bHierarchical = false;
		}

		virtual bool InstantTest() override
		{
			TArray<FMassEntityHandle> CreatedEntities;
			EntityManager->BatchCreateEntities(IntsArchetype, 4, CreatedEntities);

			const UScriptStruct* SubjectElements[] = { FTestTag_A::StaticStruct() };
			const UScriptStruct* ObjectElements[] = { FTestTag_B::StaticStruct(), FTestFragment_Float::StaticStruct() };
			{
				// while processing, the role elements are added through commands, the same as off the game thread
				FMassEntityManager::FScopedProcessing ProcessingScope = EntityManager->NewProcessingScope();
				// the subject and the object get different elements, so each gets a command of its own
				RelationshipManagerPtr->CreateRelationInstances(RelationTypeHandle, MakeArrayView(&CreatedEntities[0], 1)
					, MakeArrayView(&CreatedEntities[1], 1)
					, { .AdditionalSubjectElements = SubjectElements, .AdditionalObjectElements = ObjectElements });
				// both roles use the relation tag, so with the same additional elements on both sides one command adds them to both
				RelationshipManagerPtr->CreateRelationInstances(RelationTypeHandle, MakeArrayView(&CreatedEntities[2], 1)
					, MakeArrayView(&CreatedEntities[3], 1)
					, { .AdditionalSubjectElements = SubjectElements, .AdditionalObjectElements = SubjectElements });
				for (const FMassEntityHandle Entity : CreatedEntities)
				{
					AITEST_EQUAL("Nothing is added before the commands are flushed", EntityManager->GetArchetypeForEntity(Entity)
						, IntsArchetype);
				}
			}
			EntityManager->FlushCommands();

			AITEST_EQUAL("The relation with a command per side is created", GetRelationObject(CreatedEntities[0]), CreatedEntities[1]);
			AITEST_EQUAL("The relation with one command for both sides is created", GetRelationObject(CreatedEntities[2])
				, CreatedEntities[3]);

			const UScriptStruct* RelationTag = RelationTypeHandle.GetScriptStruct();
			FMassArchetypeCompositionDescriptor IntsComposition = EntityManager->GetArchetypeComposition(IntsArchetype);

			FMassArchetypeCompositionDescriptor SubjectComposition = IntsComposition;
			SubjectComposition.Add(RelationTag);
			SubjectComposition.Add<FTestTag_A>();
			FMassArchetypeCompositionDescriptor ObjectComposition = IntsComposition;
			ObjectComposition.Add(RelationTag);
			ObjectComposition.Add<FTestTag_B>();
			ObjectComposition.Add<FTestFragment_Float>();
			AITEST_TRUE("The subject's command gives it its role element and additional elements"
				, EntityManager->GetArchetypeComposition(EntityManager->GetArchetypeForEntity(CreatedEntities[0])).IsEquivalent(SubjectComposition));
			AITEST_TRUE("The object's command gives it its role element and additional elements"
				, EntityManager->GetArchetypeComposition(EntityManager->GetArchetypeForEntity(CreatedEntities[1])).IsEquivalent(ObjectComposition));

			FMassArchetypeCompositionDescriptor SharedComposition = IntsComposition;
			SharedComposition.Add(RelationTag);
			SharedComposition.Add<FTestTag_A>();
			AITEST_TRUE("The shared command gives the subject its role element and the additional elements"
				, EntityManager->GetArchetypeComposition(EntityManager->GetArchetypeForEntity(CreatedEntities[2])).IsEquivalent(SharedComposition));
			AITEST_TRUE("The shared command gives the object its role element and the additional elements"
				, EntityManager->GetArchetypeComposition(EntityManager->GetArchetypeForEntity(CreatedEntities[3])).IsEquivalent(SharedComposition));

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FDeferredCreationWithAdditionalRoleElements, "System.Mass.Relations.CreateDeferredWithAdditionalRoleElements");

	struct FBatchDestruction : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			constexpr int32 ParentIndex = 0;
			constexpr int32 FirstChildIndex = 1;
			constexpr int32 SecondChildIndex = 2;
			constexpr int32 ThirdChildIndex = 3;
			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, 4, Entities);

			RelationshipManagerPtr->CreateRelationInstances(RelationTypeHandle, MakeArrayView(&Entities[FirstChildIndex], 3)
				, MakeArrayView(&Entities[ParentIndex], 1));
			EntityManager->FlushCommands();
			AITEST_EQUAL("Number of the parent's children before", RelationshipManagerPtr->GetRelationSubjects(RelationTypeHandle
				, Entities[ParentIndex]).Num(), 3);

			// the first child is listed twice, and the last pair has no relation instance
			const FMassEntityHandle Subjects[] = { Entities[FirstChildIndex], Entities[SecondChildIndex], Entities[FirstChildIndex]
				, Entities[ThirdChildIndex] };
			const FMassEntityHandle Objects[] = { Entities[ParentIndex], Entities[ParentIndex], Entities[ParentIndex]
				, Entities[FirstChildIndex] };
			TBitArray<> Destroyed;
			const int32 NumDestroyed = RelationshipManagerPtr->DestroyRelationInstances(RelationTypeHandle, Subjects, Objects, &Destroyed);
			EntityManager->FlushCommands();

			AITEST_EQUAL("Number of pairs with a relation instance", NumDestroyed, 3);
			AITEST_EQUAL("One bit per pair", Destroyed.Num(), 4);
			AITEST_TRUE("First pair is destroyed", Destroyed[0]);
			AITEST_TRUE("Second pair is destroyed", Destroyed[1]);
			AITEST_TRUE("Repeated pair is reported", Destroyed[2]);
			AITEST_FALSE("(NOT) Pair without a relation instance is destroyed", Destroyed[3]);

			AITEST_FALSE("First child has a parent", GetRelationObject(Entities[FirstChildIndex]).IsValid());
			AITEST_FALSE("Second child has a parent", GetRelationObject(Entities[SecondChildIndex]).IsValid());
			AITEST_EQUAL("Third child keeps its parent", GetRelationObject(Entities[ThirdChildIndex]), Entities[ParentIndex]);
			AITEST_EQUAL("Number of the parent's children after", RelationshipManagerPtr->GetRelationSubjects(RelationTypeHandle
				, Entities[ParentIndex]).Num(), 1);

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FBatchDestruction, "System.Mass.Relations.DestroyBatch");

	struct FBatchDestructionByEntity : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			constexpr int32 ParentIndex = 0;
			constexpr int32 FirstChildIndex = 1;
			constexpr int32 SecondChildIndex = 2;
			constexpr int32 ThirdChildIndex = 3;
			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, 4, Entities);

			RelationshipManagerPtr->CreateRelationInstances(RelationTypeHandle, MakeArrayView(&Entities[FirstChildIndex], 3)
				, MakeArrayView(&Entities[ParentIndex], 1));
			EntityManager->FlushCommands();
			const FMassEntityHandle FirstRelation = RelationshipManagerPtr->FindRelationInstance(RelationTypeHandle, Entities[FirstChildIndex]
				, Entities[ParentIndex]);
			const FMassEntityHandle SecondRelation = RelationshipManagerPtr->FindRelationInstance(RelationTypeHandle, Entities[SecondChildIndex]
				, Entities[ParentIndex]);

			// the first relation is listed twice, and the last handle isn't a relation entity that exists
			const FMassEntityHandle RelationEntities[] = { FirstRelation, SecondRelation, FirstRelation, FMassEntityHandle() };
			TBitArray<> Destroyed;
			const int32 NumDestroyed = RelationshipManagerPtr->DestroyRelationEntities(RelationTypeHandle, RelationEntities, &Destroyed);
			EntityManager->FlushCommands();

			AITEST_EQUAL("Number of relation entities destroyed", NumDestroyed, 3);
			AITEST_EQUAL("One bit per entity", Destroyed.Num(), 4);
			AITEST_TRUE("First relation is destroyed", Destroyed[0]);
			AITEST_TRUE("Second relation is destroyed", Destroyed[1]);
			AITEST_TRUE("Repeated relation is reported", Destroyed[2]);
			AITEST_FALSE("(NOT) Handle that isn't a relation entity is destroyed", Destroyed[3]);
			AITEST_FALSE("(NOT) First relation entity is still valid", EntityManager->IsEntityValid(FirstRelation));
			AITEST_FALSE("(NOT) Second relation entity is still valid", EntityManager->IsEntityValid(SecondRelation));

			AITEST_FALSE("First child has a parent", GetRelationObject(Entities[FirstChildIndex]).IsValid());
			AITEST_FALSE("Second child has a parent", GetRelationObject(Entities[SecondChildIndex]).IsValid());
			AITEST_EQUAL("Third child keeps its parent", GetRelationObject(Entities[ThirdChildIndex]), Entities[ParentIndex]);
			AITEST_EQUAL("Number of the parent's children after", RelationshipManagerPtr->GetRelationSubjects(RelationTypeHandle
				, Entities[ParentIndex]).Num(), 1);

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FBatchDestructionByEntity, "System.Mass.Relations.DestroyBatchByEntity");

	struct FBatchDestructionUnderCreationLock : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			if (FEntityBuilder::GetDefaultValueOfForceDeferredCommit())
			{
				// this test assumes synchronous EntityBuilder commits. Bailing out
				// to avoid generating false positives
				return true;
			}

			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, 2, Entities);
			{
				// the lock still holds the relation entity's creation, so its destroy notification is dropped
				TSharedRef<UE::Mass::ObserverManager::FObserverLock> ObserversLock = EntityManager->GetOrMakeObserversLock();
				RelationshipManagerPtr->CreateRelationInstances(RelationTypeHandle, MakeArrayView(&Entities[0], 1)
					, MakeArrayView(&Entities[1], 1));
				AITEST_EQUAL("Number of pairs destroyed", RelationshipManagerPtr->DestroyRelationInstances(RelationTypeHandle
					, MakeArrayView(&Entities[0], 1), MakeArrayView(&Entities[1], 1)), 1);
			}
			EntityManager->FlushCommands();

			AITEST_FALSE("(NOT) Subject has objects", RelationshipManagerPtr->HasRelationObjects(RelationTypeHandle, Entities[0]));
			AITEST_FALSE("(NOT) Object has subjects", RelationshipManagerPtr->HasRelationSubjects(RelationTypeHandle, Entities[1]));

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FBatchDestructionUnderCreationLock, "System.Mass.Relations.DestroyBatchUnderCreationLock");

	struct FBatchDestructionSubjectRoleMappedOnly : FRelationTestBase
	{
		virtual void TweakRelation(FRelationTypeTraits& TempRelationTraits) override
		{
			// only the Object's Subject entries are kept, so a pair can't be found from the Subject's side
			TempRelationTraits.RoleTraits[static_cast<uint8>(ERelationRole::Object)].RequiresExternalMapping = EExternalMappingRequired::No;
			// CleanUp on the Subject role would read the Object's entries, which aren't kept, so Mass declines that observer with an ensure.
			// The test destroys pairs directly and never destroys a participant, so the role doesn't need one.
			TempRelationTraits.RoleTraits[static_cast<uint8>(ERelationRole::Subject)].DestructionPolicy = ERemovalPolicy::Custom;
			TempRelationTraits.bHierarchical = false;
		}

		virtual bool InstantTest() override
		{
			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, 2, Entities);
			RelationshipManagerPtr->CreateRelationInstances(RelationTypeHandle, MakeArrayView(&Entities[0], 1)
				, MakeArrayView(&Entities[1], 1));
			EntityManager->FlushCommands();
			AITEST_TRUE("The pair is found", RelationshipManagerPtr->IsSubjectOfRelation(RelationTypeHandle, Entities[0], Entities[1]));

			AITEST_EQUAL("Number of pairs destroyed", RelationshipManagerPtr->DestroyRelationInstances(RelationTypeHandle
				, MakeArrayView(&Entities[0], 1), MakeArrayView(&Entities[1], 1)), 1);
			EntityManager->FlushCommands();

			AITEST_FALSE("(NOT) The pair is found", RelationshipManagerPtr->IsSubjectOfRelation(RelationTypeHandle, Entities[0], Entities[1]));
			AITEST_FALSE("(NOT) Object has subjects", RelationshipManagerPtr->HasRelationSubjects(RelationTypeHandle, Entities[1]));

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FBatchDestructionSubjectRoleMappedOnly, "System.Mass.Relations.DestroyBatchSubjectRoleMappedOnly");

	struct FLookupAfterObjectIndexReused : FRelationTestBase
	{
		virtual void TweakRelation(FRelationTypeTraits& TempRelationTraits) override
		{
			TempRelationTraits.RoleTraits[static_cast<uint8>(ERelationRole::Object)].DestructionPolicy = ERemovalPolicy::CleanUp;
		}

		virtual bool InstantTest() override
		{
			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, 2, Entities);
			FMassEntityHandle Subject = Entities[0];
			FMassEntityHandle Object = Entities[1];
			RelationshipManagerPtr->CreateRelationInstances(RelationTypeHandle, MakeArrayView(&Subject, 1), MakeArrayView(&Object, 1));
			EntityManager->FlushCommands();
			AITEST_TRUE("The pair is found", RelationshipManagerPtr->IsSubjectOfRelation(RelationTypeHandle, Subject, Object));
			{
				// the lock holds the Object's destruction notification, so the Subject's entry for it stays while another entity takes its index
				TSharedRef<UE::Mass::ObserverManager::FObserverLock> ObserversLock = EntityManager->GetOrMakeObserversLock();
				EntityManager->DestroyEntity(Object);
				TArray<FMassEntityHandle> NewEntities;
				EntityManager->BatchCreateEntities(IntsArchetype, 1, NewEntities);
				FMassEntityHandle Reused = NewEntities[0];
				AITEST_EQUAL("The new entity takes the destroyed Object's index", Reused.Index, Object.Index);

				AITEST_FALSE("(NOT) The new entity is found as the Object", RelationshipManagerPtr->IsSubjectOfRelation(RelationTypeHandle
					, Subject, Reused));
				AITEST_EQUAL("Number of pairs destroyed", RelationshipManagerPtr->DestroyRelationInstances(RelationTypeHandle
					, MakeArrayView(&Subject, 1), MakeArrayView(&Reused, 1)), 0);
			}
			EntityManager->FlushCommands();

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FLookupAfterObjectIndexReused, "System.Mass.Relations.LookupAfterObjectIndexReused");

	struct FDeferredRepeatedPairIsRefused : FRelationTestBase
	{
		virtual void TweakRelation(FRelationTypeTraits& TempRelationTraits) override
		{
			// with neither role exclusive and no hierarchy, only the duplicate check keeps a second request from creating another relation
			TempRelationTraits.RoleTraits[static_cast<uint8>(ERelationRole::Object)].bExclusive = false;
			TempRelationTraits.bHierarchical = false;
		}

		virtual bool InstantTest() override
		{
			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, 2, Entities);
			TArray<FMassEntityHandle> FirstRelations;
			TArray<FMassEntityHandle> SecondRelations;
			{
				// while processing, the relation entity is only reserved until the commands are flushed
				FMassEntityManager::FScopedProcessing ProcessingScope = EntityManager->NewProcessingScope();
				FirstRelations = RelationshipManagerPtr->CreateRelationInstances(RelationTypeHandle, MakeArrayView(&Entities[0], 1)
					, MakeArrayView(&Entities[1], 1));
				AITEST_TRUE("The pending pair is found", RelationshipManagerPtr->IsSubjectOfRelation(RelationTypeHandle, Entities[0], Entities[1]));
				{
					MASS_SCOPED_ENSURE_TEST("Relation between the two entities already exists", 1);
					SecondRelations = RelationshipManagerPtr->CreateRelationInstances(RelationTypeHandle, MakeArrayView(&Entities[0], 1)
						, MakeArrayView(&Entities[1], 1));
				}
			}
			EntityManager->FlushCommands();

			AITEST_EQUAL("The first request creates the relation", FirstRelations.Num(), 1);
			AITEST_EQUAL("The second request is refused", SecondRelations.Num(), 0);
			AITEST_EQUAL("The subject has one object", RelationshipManagerPtr->GetRelationObjects(RelationTypeHandle, Entities[0]).Num(), 1);

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FDeferredRepeatedPairIsRefused, "System.Mass.Relations.DeferredRepeatedPairIsRefused");

	struct FLookupAfterRelationIndexReused : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			if (FEntityBuilder::GetDefaultValueOfForceDeferredCommit())
			{
				// this test assumes synchronous EntityBuilder commits. Bailing out
				// to avoid generating false positives
				return true;
			}

			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, 2, Entities);
			{
				// the lock still holds the relation entity's creation, so its destroy notification is dropped and the pair's entries stay
				// while an ordinary entity takes the relation entity's index
				TSharedRef<UE::Mass::ObserverManager::FObserverLock> ObserversLock = EntityManager->GetOrMakeObserversLock();
				const TArray<FMassEntityHandle> Relations = RelationshipManagerPtr->CreateRelationInstances(RelationTypeHandle
					, MakeArrayView(&Entities[0], 1), MakeArrayView(&Entities[1], 1));
				AITEST_EQUAL("The relation is created", Relations.Num(), 1);
				AITEST_TRUE("The relation is destroyed", RelationshipManagerPtr->DestroyRelationInstance(RelationTypeHandle, Entities[0]
					, Entities[1]));
				TArray<FMassEntityHandle> NewEntities;
				EntityManager->BatchCreateEntities(IntsArchetype, 1, NewEntities);
				const FMassEntityHandle Reused = NewEntities[0];
				AITEST_EQUAL("The new entity takes the relation entity's index", Reused.Index, Relations[0].Index);

				AITEST_FALSE("(NOT) The new entity is found as the relation", RelationshipManagerPtr->FindRelationInstance(RelationTypeHandle
					, Entities[0], Entities[1]).IsValid());
				TBitArray<> Destroyed;
				AITEST_EQUAL("Number of pairs destroyed", RelationshipManagerPtr->DestroyRelationInstances(RelationTypeHandle
					, MakeArrayView(&Entities[0], 1), MakeArrayView(&Entities[1], 1), &Destroyed), 0);
				AITEST_FALSE("(NOT) The pair is reported as destroyed", Destroyed[0]);
				AITEST_TRUE("The new entity is kept", EntityManager->IsEntityActive(Reused));
			}
			EntityManager->FlushCommands();

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FLookupAfterRelationIndexReused, "System.Mass.Relations.LookupAfterRelationIndexReused");

	struct FLookupAfterRelationIndexReusedByPairWithSameObject : FRelationTestBase
	{
		virtual void TweakRelation(FRelationTypeTraits& TempRelationTraits) override
		{
			// the second Subject relates to the same Object without replacing the first pair
			TempRelationTraits.RoleTraits[static_cast<uint8>(ERelationRole::Object)].bExclusive = false;
			TempRelationTraits.bHierarchical = false;
		}

		virtual bool InstantTest() override
		{
			if (FEntityBuilder::GetDefaultValueOfForceDeferredCommit())
			{
				// this test assumes synchronous EntityBuilder commits. Bailing out
				// to avoid generating false positives
				return true;
			}

			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, 3, Entities);
			FMassEntityHandle Subject = Entities[0];
			FMassEntityHandle Object = Entities[1];
			FMassEntityHandle OtherSubject = Entities[2];
			{
				// the lock still holds the relation entity's creation, so its destroy notification is dropped and the Subject's entry stays
				// while the relation of another Subject with the same Object takes the relation entity's index
				TSharedRef<UE::Mass::ObserverManager::FObserverLock> ObserversLock = EntityManager->GetOrMakeObserversLock();
				const TArray<FMassEntityHandle> Relations = RelationshipManagerPtr->CreateRelationInstances(RelationTypeHandle
					, MakeArrayView(&Subject, 1), MakeArrayView(&Object, 1));
				AITEST_EQUAL("The relation is created", Relations.Num(), 1);
				AITEST_TRUE("The relation is destroyed", RelationshipManagerPtr->DestroyRelationInstance(RelationTypeHandle, Subject, Object));
				const TArray<FMassEntityHandle> OtherRelations = RelationshipManagerPtr->CreateRelationInstances(RelationTypeHandle
					, MakeArrayView(&OtherSubject, 1), MakeArrayView(&Object, 1));
				AITEST_EQUAL("The other relation is created", OtherRelations.Num(), 1);
				AITEST_EQUAL("The other relation takes the relation entity's index", OtherRelations[0].Index, Relations[0].Index);

				AITEST_FALSE("(NOT) The other relation is found as the destroyed pair", RelationshipManagerPtr->FindRelationInstance(
					RelationTypeHandle, Subject, Object).IsValid());
				AITEST_EQUAL("Number of pairs destroyed", RelationshipManagerPtr->DestroyRelationInstances(RelationTypeHandle
					, MakeArrayView(&Subject, 1), MakeArrayView(&Object, 1)), 0);
				AITEST_TRUE("The other relation is kept", EntityManager->IsEntityActive(OtherRelations[0]));
			}
			EntityManager->FlushCommands();
			AITEST_TRUE("The other pair is found", RelationshipManagerPtr->IsSubjectOfRelation(RelationTypeHandle, OtherSubject, Object));

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FLookupAfterRelationIndexReusedByPairWithSameObject
		, "System.Mass.Relations.LookupAfterRelationIndexReusedByPairWithSameObject");

	struct FLookupAfterRelationIndexReusedByOtherRelationType : FRelationTestBase
	{
		virtual void TweakRelation(FRelationTypeTraits& TempRelationTraits) override
		{
			TempRelationTraits.bHierarchical = false;
		}

		virtual bool InstantTest() override
		{
			if (FEntityBuilder::GetDefaultValueOfForceDeferredCommit())
			{
				// this test assumes synchronous EntityBuilder commits. Bailing out
				// to avoid generating false positives
				return true;
			}

			FRelationTypeTraits OtherRelationTraits = CreateRelationTypeDescription("TestRelationIndexReusedByOtherType");
			OtherRelationTraits.bHierarchical = false;
			const FTypeHandle OtherRelationTypeHandle = EntityManager->GetTypeManager().RegisterType(MoveTemp(OtherRelationTraits));

			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, 2, Entities);
			FMassEntityHandle Subject = Entities[0];
			FMassEntityHandle Object = Entities[1];
			{
				// the lock still holds the relation entity's creation, so its destroy notification is dropped and the participants' entries
				// stay while a relation of the other type between the same participants takes the relation entity's index
				TSharedRef<UE::Mass::ObserverManager::FObserverLock> ObserversLock = EntityManager->GetOrMakeObserversLock();
				const TArray<FMassEntityHandle> Relations = RelationshipManagerPtr->CreateRelationInstances(RelationTypeHandle
					, MakeArrayView(&Subject, 1), MakeArrayView(&Object, 1));
				AITEST_EQUAL("The relation is created", Relations.Num(), 1);
				AITEST_TRUE("The relation is destroyed", RelationshipManagerPtr->DestroyRelationInstance(RelationTypeHandle, Subject, Object));
				const TArray<FMassEntityHandle> OtherRelations = RelationshipManagerPtr->CreateRelationInstances(OtherRelationTypeHandle
					, MakeArrayView(&Subject, 1), MakeArrayView(&Object, 1));
				AITEST_EQUAL("The other type's relation is created", OtherRelations.Num(), 1);
				AITEST_EQUAL("The other type's relation takes the relation entity's index", OtherRelations[0].Index, Relations[0].Index);

				AITEST_FALSE("(NOT) The other type's relation is found as the destroyed pair", RelationshipManagerPtr->FindRelationInstance(
					RelationTypeHandle, Subject, Object).IsValid());
				AITEST_EQUAL("Number of pairs destroyed", RelationshipManagerPtr->DestroyRelationInstances(RelationTypeHandle
					, MakeArrayView(&Subject, 1), MakeArrayView(&Object, 1)), 0);
				AITEST_TRUE("The other type's relation is kept", EntityManager->IsEntityActive(OtherRelations[0]));
			}
			EntityManager->FlushCommands();
			AITEST_TRUE("The other type's pair is found", RelationshipManagerPtr->IsSubjectOfRelation(OtherRelationTypeHandle, Subject, Object));

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FLookupAfterRelationIndexReusedByOtherRelationType
		, "System.Mass.Relations.LookupAfterRelationIndexReusedByOtherRelationType");

	struct FHierarchyWithRoleElementsPresent : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			AITEST_TRUE("Relation type is hierarchical", RelationTraits->bHierarchical);

			// without a dedicated role element both roles use the relation tag
			const UScriptStruct* RoleElement = RelationTypeHandle.GetScriptStruct();
			const FMassArchetypeHandle ParticipantArchetype = EntityManager->CreateArchetype(IntsArchetype, MakeArrayView(&RoleElement, 1));

			constexpr int32 RootIndex = 0;
			constexpr int32 MiddleIndex = 1;
			constexpr int32 FirstLeafIndex = 2;
			constexpr int32 SecondLeafIndex = 3;
			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(ParticipantArchetype, 4, Entities);

			RelationshipManagerPtr->CreateRelationInstances(RelationTypeHandle, MakeArrayView(&Entities[MiddleIndex], 1)
				, MakeArrayView(&Entities[RootIndex], 1));
			EntityManager->FlushCommands();
			const TArray<FMassEntityHandle> LeafRelationEntities = RelationshipManagerPtr->CreateRelationInstances(RelationTypeHandle
				, MakeArrayView(&Entities[FirstLeafIndex], 2), MakeArrayView(&Entities[MiddleIndex], 1));
			EntityManager->FlushCommands();

			AITEST_EQUAL("Number of leaf relation entities", LeafRelationEntities.Num(), 2);
			AITEST_EQUAL("Middle's parent", GetRelationObject(Entities[MiddleIndex]), Entities[RootIndex]);
			AITEST_EQUAL("First leaf's parent", GetRelationObject(Entities[FirstLeafIndex]), Entities[MiddleIndex]);
			AITEST_EQUAL("Second leaf's parent", GetRelationObject(Entities[SecondLeafIndex]), Entities[MiddleIndex]);
			AITEST_EQUAL("Number of middle's children"
				, RelationshipManagerPtr->GetRelationSubjects(RelationTypeHandle, Entities[MiddleIndex]).Num(), 2);
			AITEST_FALSE("Root has a parent", GetRelationObject(Entities[RootIndex]).IsValid());

			AITEST_TRUE("First leaf is a descendant of root"
				, RelationshipManagerPtr->IsSubjectOfRelationRecursive(RelationTypeHandle, Entities[FirstLeafIndex], Entities[RootIndex]));
			AITEST_TRUE("Second leaf is a descendant of root"
				, RelationshipManagerPtr->IsSubjectOfRelationRecursive(RelationTypeHandle, Entities[SecondLeafIndex], Entities[RootIndex]));
			AITEST_FALSE("(NOT) Root is a descendant of first leaf"
				, RelationshipManagerPtr->IsSubjectOfRelationRecursive(RelationTypeHandle, Entities[RootIndex], Entities[FirstLeafIndex]));
			AITEST_FALSE("(NOT) First leaf is a descendant of second leaf"
				, RelationshipManagerPtr->IsSubjectOfRelationRecursive(RelationTypeHandle, Entities[FirstLeafIndex], Entities[SecondLeafIndex]));

			const int32 ExpectedDepths[] = { 0, 1, 2, 2 };
			for (int32 EntityIndex = 0; EntityIndex < Entities.Num(); ++EntityIndex)
			{
				AITEST_TRUE("Participant keeps its role element", EntityManager->DoesEntityHaveElement(Entities[EntityIndex]
					, TNotNull<const UScriptStruct*>(RoleElement)));
				const FArchetypeGroupHandle GroupHandle = EntityManager->GetGroupForEntity(Entities[EntityIndex]
					, RelationTraits->RegisteredGroupType);
				AITEST_EQUAL("Participant's group level", GroupHandle.GetGroupID(), ExpectedDepths[EntityIndex]);
			}

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FHierarchyWithRoleElementsPresent, "System.Mass.Relations.Hierarchy.RoleElementsPresent");


	struct FUnitHierarchy : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			const FMassArchetypeHandle OriginalArchetype = IntsArchetype;

			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(OriginalArchetype, 2, Entities);

			constexpr int32 ParentIndex = 1;
			constexpr int32 ChildIndex = 0;
			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Entities[ChildIndex], Entities[ParentIndex]);

			const FMassArchetypeHandle ArchetypeParent = EntityManager->GetArchetypeForEntity(Entities[ParentIndex]);
			const FMassArchetypeHandle ArchetypeChild = EntityManager->GetArchetypeForEntity(Entities[ChildIndex]);

			AITEST_NOT_EQUAL("Child and Parent archetypes", ArchetypeParent, ArchetypeChild);
			AITEST_NOT_EQUAL("Child and the original archetype", ArchetypeChild, OriginalArchetype);
			AITEST_NOT_EQUAL("Parent and the original archetype", ArchetypeParent, OriginalArchetype);

			FArchetypeGroupHandle GroupHandle = EntityManager->GetGroupForEntity(Entities[ChildIndex], RelationTraits->RegisteredGroupType);
			AITEST_EQUAL("Leaf entity's is at expected group level", GroupHandle.GetGroupID(), 1);
			
			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FUnitHierarchy, "System.Mass.Relations.Hierarchy.Unit");

	struct FChainHierarchy : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			constexpr int32 NumEntities = 3;
			const FMassArchetypeHandle OriginalArchetype = IntsArchetype;

			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(OriginalArchetype, NumEntities, Entities);

			constexpr int32 LeafIndex = 1;
			constexpr int32 MiddleIndex = 0;
			constexpr int32 RootIndex = 2;
			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Entities[LeafIndex], Entities[MiddleIndex]);
			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Entities[MiddleIndex], Entities[RootIndex]);

			FMassArchetypeHandle Archetypes[NumEntities] = {
				EntityManager->GetArchetypeForEntity(Entities[0])
				, EntityManager->GetArchetypeForEntity(Entities[1])
				, EntityManager->GetArchetypeForEntity(Entities[2])
			};

			for (int32 Index = 0; Index < NumEntities; ++Index)
			{
				AITEST_NOT_EQUAL("Each pair of archetypes", Archetypes[Index], Archetypes[(Index + 1) % NumEntities]);
			}
			{
				constexpr int32 EntityIndex = LeafIndex;
				const FMassEntityHandle Object = GetRelationObject(Entities[EntityIndex]);
				
				AITEST_EQUAL("Leaf entity's Object vs Middle", Object, Entities[MiddleIndex]);
				TArray<FMassEntityHandle> Subjects = RelationshipManagerPtr->GetRelationSubjects(RelationTypeHandle, Entities[EntityIndex]);
				AITEST_TRUE("Leaf entity's has no children", Subjects.IsEmpty());

				FArchetypeGroupHandle GroupHandle = EntityManager->GetGroupForEntity(Entities[EntityIndex], RelationTraits->RegisteredGroupType);
				AITEST_EQUAL("Leaf entity's is at expected group level", GroupHandle.GetGroupID(), 2);
			}
			{
				constexpr int32 EntityIndex = MiddleIndex;
				const FMassEntityHandle Object = GetRelationObject(Entities[EntityIndex]);
				AITEST_EQUAL("Middle entity's Object vs Root", Object, Entities[RootIndex]);
				TArray<FMassEntityHandle> Subjects = RelationshipManagerPtr->GetRelationSubjects(RelationTypeHandle,  Entities[EntityIndex]);
				AITEST_TRUE("Middle entity's has a single child", Subjects.Num() == 1);
				AITEST_TRUE("Middle entity's sole child is the leaf entity", Subjects.Last() == Entities[LeafIndex]);

				FArchetypeGroupHandle GroupHandle = EntityManager->GetGroupForEntity(Entities[EntityIndex], RelationTraits->RegisteredGroupType);
				AITEST_EQUAL("Leaf entity's is at expected group level", GroupHandle.GetGroupID(), 1);
			}
			{
				constexpr int32 EntityIndex = RootIndex;
				const FMassEntityHandle Object = GetRelationObject(Entities[EntityIndex]);
				AITEST_TRUE("Root entity has no parent", Object.IsValid() == false);
				TArray<FMassEntityHandle> Subjects = RelationshipManagerPtr->GetRelationSubjects(RelationTypeHandle,  Entities[EntityIndex]);
				AITEST_TRUE("Root entity's has a single child", Subjects.Num() == 1);
				AITEST_TRUE("Root entity's sole child is the middle entity", Subjects.Last() == Entities[MiddleIndex]);

				FArchetypeGroupHandle GroupHandle = EntityManager->GetGroupForEntity(Entities[EntityIndex], RelationTraits->RegisteredGroupType);
				AITEST_EQUAL("Leaf entity's is at expected group level", GroupHandle.GetGroupID(), 0);
			}
			
			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FChainHierarchy, "System.Mass.Relations.Hierarchy.Chain");

	struct FHierarchyWithoutDepthGrouping : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			FRelationTypeTraits LocalRelationTraits = CreateRelationTypeDescription("TestRelationHierarchyWithoutDepthGrouping");
			LocalRelationTraits.bGroupParticipantsByDepth = false;
			const FTypeHandle LocalRelationTypeHandle = EntityManager->GetTypeManager().RegisterType(MoveTemp(LocalRelationTraits));
			const FRelationTypeTraits& LocalRegisteredTraits = EntityManager->GetTypeManager().GetRelationTypeChecked(LocalRelationTypeHandle);
			// registering a type can reallocate the type manager's storage, which the fixture's cached RelationTraits pointer does not follow
			const FRelationTypeTraits& FixtureTraits = EntityManager->GetTypeManager().GetRelationTypeChecked(RelationTypeHandle);

			AITEST_TRUE("The ungrouped type is hierarchical", LocalRegisteredTraits.bHierarchical);
			AITEST_FALSE("The ungrouped type does not group its participants", LocalRegisteredTraits.ShouldGroupParticipantsByDepth());
			AITEST_TRUE("The fixture's type keeps the default and groups its participants", FixtureTraits.ShouldGroupParticipantsByDepth());
			// a group handle of an invalid type is invalid for every entity, which would make the checks below pass vacuously
			AITEST_TRUE("The ungrouped type has a valid group type to be queried with", LocalRegisteredTraits.RegisteredGroupType.IsValid());

			constexpr int32 NumEntities = 3;
			constexpr int32 LeafIndex = 1;
			constexpr int32 MiddleIndex = 0;
			constexpr int32 RootIndex = 2;

			TArray<FMassEntityHandle> UngroupedEntities;
			EntityManager->BatchCreateEntities(IntsArchetype, NumEntities, UngroupedEntities);
			// the control chain is built the same way with the fixture's type, to show the regrouping is observable here
			TArray<FMassEntityHandle> GroupedEntities;
			EntityManager->BatchCreateEntities(IntsArchetype, NumEntities, GroupedEntities);

			// leaf first, so the second call has a sub-hierarchy below its Subject for the grouping to walk
			RelationshipManagerPtr->CreateRelationInstance(LocalRelationTypeHandle, UngroupedEntities[LeafIndex], UngroupedEntities[MiddleIndex]);
			RelationshipManagerPtr->CreateRelationInstance(LocalRelationTypeHandle, UngroupedEntities[MiddleIndex], UngroupedEntities[RootIndex]);
			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, GroupedEntities[LeafIndex], GroupedEntities[MiddleIndex]);
			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, GroupedEntities[MiddleIndex], GroupedEntities[RootIndex]);
			EntityManager->FlushCommands();

			constexpr int32 ExpectedDepths[NumEntities] = { /*Middle*/1, /*Leaf*/2, /*Root*/0 };
			for (int32 EntityIndex = 0; EntityIndex < NumEntities; ++EntityIndex)
			{
				const FArchetypeGroupHandle GroupedHandle = EntityManager->GetGroupForEntity(GroupedEntities[EntityIndex]
					, FixtureTraits.RegisteredGroupType);
				AITEST_TRUE("Control: the participant has been put in a group", GroupedHandle.IsValid());
				AITEST_EQUAL("Control: the participant's group is its depth", static_cast<int32>(GroupedHandle.GetGroupID())
					, ExpectedDepths[EntityIndex]);

				const FArchetypeGroupHandle UngroupedHandle = EntityManager->GetGroupForEntity(UngroupedEntities[EntityIndex]
					, LocalRegisteredTraits.RegisteredGroupType);
				AITEST_FALSE("The participant of the ungrouped type has not been put in a group", UngroupedHandle.IsValid());
			}

			// both roles of the test type add the same element, so without depth groups nothing tells the three participants apart
			const FMassArchetypeHandle UngroupedRootArchetype = EntityManager->GetArchetypeForEntity(UngroupedEntities[RootIndex]);
			AITEST_NOT_EQUAL("Taking part in the relation still adds the role element", UngroupedRootArchetype, IntsArchetype);
			AITEST_EQUAL("Ungrouped Middle shares the Root's archetype"
				, EntityManager->GetArchetypeForEntity(UngroupedEntities[MiddleIndex]), UngroupedRootArchetype);
			AITEST_EQUAL("Ungrouped Leaf shares the Root's archetype"
				, EntityManager->GetArchetypeForEntity(UngroupedEntities[LeafIndex]), UngroupedRootArchetype);
			AITEST_NOT_EQUAL("Control: grouped Middle and Root are in different archetypes"
				, EntityManager->GetArchetypeForEntity(GroupedEntities[MiddleIndex])
				, EntityManager->GetArchetypeForEntity(GroupedEntities[RootIndex]));

			TArray<FMassEntityHandle> Objects = RelationshipManagerPtr->GetRelationObjects(LocalRelationTypeHandle, UngroupedEntities[LeafIndex]);
			AITEST_EQUAL("Ungrouped Leaf has one Object", Objects.Num(), 1);
			AITEST_TRUE("Ungrouped Leaf's Object is the Middle", Objects[0] == UngroupedEntities[MiddleIndex]);
			Objects = RelationshipManagerPtr->GetRelationObjects(LocalRelationTypeHandle, UngroupedEntities[MiddleIndex]);
			AITEST_EQUAL("Ungrouped Middle has one Object", Objects.Num(), 1);
			AITEST_TRUE("Ungrouped Middle's Object is the Root", Objects[0] == UngroupedEntities[RootIndex]);

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FHierarchyWithoutDepthGrouping, "System.Mass.Relations.Hierarchy.WithoutDepthGrouping");

	struct FHierarchySelfRelationWithoutDepthGrouping : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			FRelationTypeTraits LocalRelationTraits = CreateRelationTypeDescription("TestRelationSelfRelationWithoutDepthGrouping");
			LocalRelationTraits.bGroupParticipantsByDepth = false;
			const FTypeHandle LocalRelationTypeHandle = EntityManager->GetTypeManager().RegisterType(MoveTemp(LocalRelationTraits));

			const FMassEntityHandle Entity = EntityManager->CreateEntity(IntsArchetype);

			FMassEntityHandle SelfRelationEntity;
			{
				MASS_SCOPED_ENSURE_TEST("Hierarchical relation requires the subject and object to be different", /*ExpectedCount=*/1);
				SelfRelationEntity = RelationshipManagerPtr->CreateRelationInstance(LocalRelationTypeHandle, Entity, Entity);
			}
			EntityManager->FlushCommands();
			AITEST_FALSE("The self-relation has been rejected", SelfRelationEntity.IsValid());
			AITEST_EQUAL("The entity did not become its own Object"
				, RelationshipManagerPtr->GetRelationObjects(LocalRelationTypeHandle, Entity).Num(), 0);

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FHierarchySelfRelationWithoutDepthGrouping, "System.Mass.Relations.Hierarchy.SelfRelationWithoutDepthGrouping");

	struct FHierarchyTrivialReparenting : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			if (FEntityBuilder::GetDefaultValueOfForceDeferredCommit())
			{
				// this test assumes synchronous EntityBuilder commits. Bailing out
				// to avoid generating false positives
				return true;
			}

			constexpr int32 NumEntities = 3;
			const FMassArchetypeHandle OriginalArchetype = IntsArchetype;

			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(OriginalArchetype, NumEntities, Entities);

			constexpr int32 LeafIndex = 1;
			constexpr int32 OriginalParentIndex = 0;
			constexpr int32 FinalParentIndex = 2;
			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Entities[LeafIndex], Entities[OriginalParentIndex]);
			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Entities[LeafIndex], Entities[FinalParentIndex]);
			{
				constexpr int32 EntityIndex = LeafIndex;
				const FMassEntityHandle Object = GetRelationObject(Entities[EntityIndex]);
				AITEST_NOT_EQUAL("Leaf entity's Object vs Original Parent", Object, Entities[OriginalParentIndex]);
				AITEST_EQUAL("Leaf entity's Object vs Final Parent", Object, Entities[FinalParentIndex]);

				TArray<FMassEntityHandle> Subjects = RelationshipManagerPtr->GetRelationSubjects(RelationTypeHandle,  Entities[EntityIndex]);
				AITEST_TRUE("Leaf entity's has no children", Subjects.IsEmpty());
			}
			{
				constexpr int32 EntityIndex = OriginalParentIndex;
				const FMassEntityHandle Object = GetRelationObject(Entities[EntityIndex]);
				AITEST_FALSE("Original Parent has a parent", Object.IsValid());

				TArray<FMassEntityHandle> Subjects = RelationshipManagerPtr->GetRelationSubjects(RelationTypeHandle,  Entities[EntityIndex]);
				AITEST_TRUE("Original Parent has no children", Subjects.IsEmpty());
			}
			{
				constexpr int32 EntityIndex = FinalParentIndex;
				const FMassEntityHandle Object = GetRelationObject(Entities[EntityIndex]);
				AITEST_FALSE("Final Parent has a parent", Object.IsValid());

				TArray<FMassEntityHandle> Subjects = RelationshipManagerPtr->GetRelationSubjects(RelationTypeHandle,  Entities[EntityIndex]);
				AITEST_TRUE("Final Parent has one child", Subjects.Num() == 1);
				AITEST_TRUE("Final Parent's sole child is the Leaf entity", Subjects.Last() == Entities[LeafIndex]);
			}

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FHierarchyTrivialReparenting, "System.Mass.Relations.Hierarchy.TrivialReparenting");

	struct FComplexHierarchy : FRelationTestBase
	{
		using Super = FRelationTestBase;

		int32 NoRelation = INDEX_NONE;
		int32 SingleChildParent = INDEX_NONE;
		int32 SingleChildChild = INDEX_NONE;
		static constexpr int32 NumEntities = 9;
		bool Result[NumEntities][NumEntities] = {
				{ false, false, false, false, false, false, false, false, false},
				{ false, false, false, false, false, false, false, false, false},
				{ false, false, false, false, false, false, false, false, false},
				{ false, false, false, false, false, false, false, false, false},
				{ false, false, false, false, false, false, false, false, false},
				{ false, false, false, false, false, false, false, false, false},
				{ false, false, false, false, false, false, false, false, false},
				{ false, false, false, false, false, false, false, false, false},
				{ false, false, false, false, false, false, false, false, false},
			};

		FMassArchetypeHandle OriginalArchetype;
		TArray<FMassEntityHandle> Entities;

		virtual bool SetUp() override
		{
			Super::SetUp();

			OriginalArchetype = IntsArchetype;
			EntityManager->BatchCreateEntities(OriginalArchetype, NumEntities, Entities);

			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Entities[3], Entities[0]);
			Result[3][0] = true;
			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Entities[5], Entities[3]);
			Result[5][3] = true;
			Result[5][0] = true; // grandparent
			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Entities[7], Entities[3]);
			Result[7][3] = true;
			Result[7][0] = true; // grandparent
			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Entities[6], Entities[5]);
			Result[6][5] = true;
			Result[6][3] = true; // grandparent
			Result[6][0] = true; // grand-grandparent

			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Entities[8], Entities[0]);
			Result[8][0] = true;

			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Entities[4], Entities[1]);
			Result[4][1] = true;

			NoRelation = 2;
			SingleChildParent = 1;
			SingleChildChild = 4;
			

			// we now have the following hierarchy, indexing Entities array
			// 0				1				2 - Not in hierarchy
			// +---	3			+- 4
			// |	+ 	5
			// |	|	+	 6
			// |	|
			// |	+ 	7
			// |
			// +---	8
			//

			return true;
		}
	};

	struct FChildOf : FComplexHierarchy
	{
		virtual bool InstantTest() override
		{
			// no relation
			for (int32 EntityIndex = 0; EntityIndex < Entities.Num(); ++EntityIndex)
			{
				if (EntityIndex != NoRelation)
				{
					AITEST_FALSE("NoRelation is a child of another entity", RelationshipManagerPtr->IsSubjectOfRelation(RelationTypeHandle, Entities[NoRelation], Entities[EntityIndex]));
					AITEST_FALSE("NoRelation is a parent to another entity", RelationshipManagerPtr->IsSubjectOfRelation(RelationTypeHandle, Entities[EntityIndex], Entities[NoRelation]));
				}
			}

			// simple 1-1 hierarchy
			AITEST_FALSE("(NOT) SingleChildParent is a child of SingleChildChild", RelationshipManagerPtr->IsSubjectOfRelation(RelationTypeHandle, Entities[SingleChildParent], Entities[SingleChildChild]));
			AITEST_TRUE("SingleChildChild is a child of SingleChildParent", RelationshipManagerPtr->IsSubjectOfRelation(RelationTypeHandle, Entities[SingleChildChild], Entities[SingleChildParent]));

			// We'll test everything else in bulk. Here's what we want to see, rows are "children", columns the result of IsSubjectOfRelation
			// note that Result contains cumulative results, so we test indirect relations too
			for (int32 ChildIndex = 0; ChildIndex < Entities.Num(); ++ChildIndex)
			{
				for (int32 ParentIndex = 0; ParentIndex < Entities.Num(); ++ParentIndex)
				{
					AITEST_EQUAL("Child is a child", RelationshipManagerPtr->IsSubjectOfRelationRecursive(RelationTypeHandle, Entities[ChildIndex], Entities[ParentIndex]), Result[ChildIndex][ParentIndex]);
				}
			}

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FChildOf, "System.Mass.Relations.Hierarchy.ChildOf");

	/** Testing individual policies being applied properly when relation object gets destroyed. */
	struct FObjectDestroyedPolicy : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			const FMassArchetypeHandle OriginalArchetype = IntsArchetype;

			const FMassEntityHandle SubjectEntity = EntityManager->CreateEntity(OriginalArchetype);
			const FMassEntityHandle ObjectEntity = EntityManager->CreateEntity(OriginalArchetype);
			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, SubjectEntity, ObjectEntity);

			EntityManager->DestroyEntity(ObjectEntity);
			EntityManager->FlushCommands();
			AITEST_TRUE("The source entity is destroyed along with the relation object", EntityManager->IsEntityValid(SubjectEntity) == false);

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FObjectDestroyedPolicy, "System.Mass.Relations.Policy.OnObjectDestroyed");

	struct FSubjectDestroyedPolicy : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			const FMassArchetypeHandle OriginalArchetype = IntsArchetype;
			{
				FRelationTypeTraits LocalRelationTraits = CreateRelationTypeDescription("TestRelationA");
				LocalRelationTraits.RoleTraits[static_cast<int32>(ERelationRole::Subject)].DestructionPolicy = ERemovalPolicy::Destroy;

				const FTypeHandle LocalRelationTypeHandle = EntityManager->GetTypeManager().RegisterType(MoveTemp(LocalRelationTraits));

				const FMassEntityHandle SubjectEntity = EntityManager->CreateEntity(OriginalArchetype);
				const FMassEntityHandle ObjectEntity = EntityManager->CreateEntity(OriginalArchetype);
				RelationshipManagerPtr->CreateRelationInstance(LocalRelationTypeHandle, SubjectEntity, ObjectEntity);

				EntityManager->DestroyEntity(SubjectEntity);
				EntityManager->FlushCommands();
				AITEST_TRUE("The object entity is destroyed along with the relation source", EntityManager->IsEntityValid(ObjectEntity) == false);
			}
			{
				FRelationTypeTraits LocalRelationTraits = CreateRelationTypeDescription("TestRelationB");
				LocalRelationTraits.RoleTraits[static_cast<int32>(ERelationRole::Subject)].DestructionPolicy = ERemovalPolicy::CleanUp;
				const FTypeHandle LocalRelationTypeHandle = EntityManager->GetTypeManager().RegisterType(MoveTemp(LocalRelationTraits));

				const FMassEntityHandle SubjectEntity = EntityManager->CreateEntity(OriginalArchetype);
				const FMassEntityHandle ObjectEntity = EntityManager->CreateEntity(OriginalArchetype);
				RelationshipManagerPtr->CreateRelationInstance(LocalRelationTypeHandle, SubjectEntity, ObjectEntity);

				EntityManager->DestroyEntity(SubjectEntity);
				EntityManager->FlushCommands();
				AITEST_TRUE("The object entity is still valid once the relation source gets destroyed", EntityManager->IsEntityValid(ObjectEntity));
				// The relation has been cleaned up
				AITEST_TRUE("The object entity is still valid once the the relation source gets destroyed", EntityManager->IsEntityValid(ObjectEntity));
				TArray<FMassEntityHandle> Subjects = RelationshipManagerPtr->GetRelationSubjects(LocalRelationTypeHandle, ObjectEntity);
				AITEST_EQUAL("Expected remaining sources count", Subjects.Num(), 0);
			}
			{
				FRelationTypeTraits LocalRelationTraits = CreateRelationTypeDescription("TestRelationC");
				LocalRelationTraits.RoleTraits[static_cast<int32>(ERelationRole::Subject)].DestructionPolicy = ERemovalPolicy::Splice;
				// not that for this test to work the Object's Destruction policy can't be Destroy
				// since then the LeafEntity (created below) will be destroyed as part of SubjectEntity's destruction
				// before the new, patched relation gets created
				LocalRelationTraits.RoleTraits[static_cast<int32>(ERelationRole::Object)].DestructionPolicy = ERemovalPolicy::Splice;
				const FTypeHandle LocalRelationTypeHandle = EntityManager->GetTypeManager().RegisterType(MoveTemp(LocalRelationTraits));

				const FMassEntityHandle SubjectEntity = EntityManager->CreateEntity(OriginalArchetype);
				const FMassEntityHandle LeafEntity = EntityManager->CreateEntity(OriginalArchetype);
				const FMassEntityHandle ObjectEntity = EntityManager->CreateEntity(OriginalArchetype);
				RelationshipManagerPtr->CreateRelationInstance(LocalRelationTypeHandle, SubjectEntity, ObjectEntity);
				RelationshipManagerPtr->CreateRelationInstance(LocalRelationTypeHandle, LeafEntity, SubjectEntity);

				EntityManager->DestroyEntity(SubjectEntity);
				EntityManager->FlushCommands();
				AITEST_TRUE("The object entity is still valid once the relation source gets destroyed", EntityManager->IsEntityValid(ObjectEntity));
				AITEST_TRUE("The leaf entity is still valid once the relation source gets destroyed", EntityManager->IsEntityValid(LeafEntity));
				TArray<FMassEntityHandle> Subjects = RelationshipManagerPtr->GetRelationSubjects(LocalRelationTypeHandle, ObjectEntity);
				AITEST_EQUAL("Expected remaining sources count", Subjects.Num(), 1);
				AITEST_EQUAL("The leaf entity is the child now", Subjects[0], LeafEntity);
			}

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FSubjectDestroyedPolicy, "System.Mass.Relations.Policy.OnSubjectDestroyed");

	struct FSpliceMultipleChildren : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			const FMassArchetypeHandle OriginalArchetype = IntsArchetype;

			FRelationTypeTraits LocalRelationTraits = CreateRelationTypeDescription("TestRelationSpliceMany");
			LocalRelationTraits.RoleTraits[static_cast<int32>(ERelationRole::Subject)].DestructionPolicy = ERemovalPolicy::Splice;
			// see FSubjectDestroyedPolicy: the Object policy must not be Destroy or the leaves die with the middle entity
			LocalRelationTraits.RoleTraits[static_cast<int32>(ERelationRole::Object)].DestructionPolicy = ERemovalPolicy::Splice;
			const FTypeHandle LocalRelationTypeHandle = EntityManager->GetTypeManager().RegisterType(MoveTemp(LocalRelationTraits));

			const FMassEntityHandle GrandParentEntity = EntityManager->CreateEntity(OriginalArchetype);
			const FMassEntityHandle MiddleEntity = EntityManager->CreateEntity(OriginalArchetype);
			const FMassEntityHandle FirstLeafEntity = EntityManager->CreateEntity(OriginalArchetype);
			const FMassEntityHandle SecondLeafEntity = EntityManager->CreateEntity(OriginalArchetype);

			RelationshipManagerPtr->CreateRelationInstance(LocalRelationTypeHandle, MiddleEntity, GrandParentEntity);
			RelationshipManagerPtr->CreateRelationInstance(LocalRelationTypeHandle, FirstLeafEntity, MiddleEntity);
			RelationshipManagerPtr->CreateRelationInstance(LocalRelationTypeHandle, SecondLeafEntity, MiddleEntity);

			// splicing out an entity with several children reattaches them all to its single object, which is
			// the one place inside Mass that depends on broadcasting a single Object across many Subjects
			EntityManager->DestroyEntity(MiddleEntity);
			EntityManager->FlushCommands();

			AITEST_TRUE("The first leaf survived the splice", EntityManager->IsEntityValid(FirstLeafEntity));
			AITEST_TRUE("The second leaf survived the splice", EntityManager->IsEntityValid(SecondLeafEntity));

			TArray<FMassEntityHandle> GrandParentsChildren = RelationshipManagerPtr->GetRelationSubjects(LocalRelationTypeHandle, GrandParentEntity);
			AITEST_EQUAL("Both leaves were reattached to the grandparent", GrandParentsChildren.Num(), 2);
			AITEST_TRUE("The grandparent knows the first leaf", GrandParentsChildren.Contains(FirstLeafEntity));
			AITEST_TRUE("The grandparent knows the second leaf", GrandParentsChildren.Contains(SecondLeafEntity));

			TArray<FMassEntityHandle> FirstLeafsParents = RelationshipManagerPtr->GetRelationObjects(LocalRelationTypeHandle, FirstLeafEntity);
			AITEST_EQUAL("The first leaf has exactly one parent", FirstLeafsParents.Num(), 1);
			AITEST_TRUE("The first leaf's parent is the grandparent", FirstLeafsParents[0] == GrandParentEntity);

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FSpliceMultipleChildren, "System.Mass.Relations.Policy.SpliceMultipleChildren");

#if DO_ENSURE
	struct FSpliceOneSidedEntity : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			const FMassArchetypeHandle OriginalArchetype = IntsArchetype;

			FRelationTypeTraits LocalRelationTraits = CreateRelationTypeDescription("TestRelationSpliceOneSided");
			LocalRelationTraits.RoleTraits[static_cast<int32>(ERelationRole::Subject)].DestructionPolicy = ERemovalPolicy::Splice;
			LocalRelationTraits.RoleTraits[static_cast<int32>(ERelationRole::Object)].DestructionPolicy = ERemovalPolicy::Splice;
			const FTypeHandle LocalRelationTypeHandle = EntityManager->GetTypeManager().RegisterType(MoveTemp(LocalRelationTraits));

			{
				const FMassEntityHandle ParentEntity = EntityManager->CreateEntity(OriginalArchetype);
				const FMassEntityHandle LeafEntity = EntityManager->CreateEntity(OriginalArchetype);
				RelationshipManagerPtr->CreateRelationInstance(LocalRelationTypeHandle, LeafEntity, ParentEntity);

				// an ensure site that already fired in this process stays silent until re-armed
				ResetEnsureState();
				FEnsureScope EnsureScope;
				EntityManager->DestroyEntity(LeafEntity);
				EntityManager->FlushCommands();

				AITEST_EQUAL("Splicing out an entity with no subjects is not expected to raise an ensure", EnsureScope.GetCount(), 0);
				AITEST_TRUE("The parent is expected to outlive its only child", EntityManager->IsEntityValid(ParentEntity));
			}
			{
				const FMassEntityHandle RootEntity = EntityManager->CreateEntity(OriginalArchetype);
				const FMassEntityHandle ChildEntity = EntityManager->CreateEntity(OriginalArchetype);
				RelationshipManagerPtr->CreateRelationInstance(LocalRelationTypeHandle, ChildEntity, RootEntity);

				ResetEnsureState();
				FEnsureScope EnsureScope;
				EntityManager->DestroyEntity(RootEntity);
				EntityManager->FlushCommands();

				AITEST_EQUAL("Splicing out an entity with no objects is not expected to raise an ensure", EnsureScope.GetCount(), 0);
				AITEST_TRUE("The child is expected to outlive its parent", EntityManager->IsEntityValid(ChildEntity));
			}

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FSpliceOneSidedEntity, "System.Mass.Relations.Policy.SpliceOneSidedEntity");
#endif // DO_ENSURE

	struct FDestroyEverythingPolicy : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			const FMassArchetypeHandle OriginalArchetype = IntsArchetype;
			{
				const FMassEntityHandle SubjectEntity = EntityManager->CreateEntity(OriginalArchetype);
				const FMassEntityHandle ObjectEntity = EntityManager->CreateEntity(OriginalArchetype);
				RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, SubjectEntity, ObjectEntity);

				EntityManager->DestroyEntity(ObjectEntity);
				EntityManager->FlushCommands();
				AITEST_TRUE("The source entity is destroyed along with the relation object", EntityManager->IsEntityValid(SubjectEntity) == false);
			}
			{
				const FMassEntityHandle SubjectEntity = EntityManager->CreateEntity(OriginalArchetype);
				const FMassEntityHandle ObjectEntity = EntityManager->CreateEntity(OriginalArchetype);
				RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, SubjectEntity, ObjectEntity);

				EntityManager->DestroyEntity(SubjectEntity);
				EntityManager->FlushCommands();
				AITEST_TRUE("The source entity is destroyed along with the relation object", EntityManager->IsEntityValid(SubjectEntity) == false);
			}


			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FDestroyEverythingPolicy, "System.Mass.Relations.Policy.DestroyEverything");

	struct FHierarchyTrivialCycle : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			const FMassArchetypeHandle OriginalArchetype = IntsArchetype;

			const FMassEntityHandle Entity = EntityManager->CreateEntity(OriginalArchetype);
			{
				MASS_SCOPED_ENSURE_TEST("subject and object to be different", 1);
				RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Entity, Entity);
			}
			const FMassArchetypeHandle FinalArchetype = EntityManager->GetArchetypeForEntity(Entity);
			AITEST_TRUE("The entity has not changed archetypes", FinalArchetype == OriginalArchetype);

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FHierarchyTrivialCycle, "System.Mass.Relations.Hierarchy.TrivialCycle");

#if 0
	// this test is disabled for now, no elaborate cycle detection in place yet
	struct FHierarchyCycle : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			constexpr int32 NumEntities = 3;
			const FMassArchetypeHandle OriginalArchetype = IntsArchetype;

			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(OriginalArchetype, NumEntities, Entities);

			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Entities[1], Entities[0]);
			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Entities[2], Entities[1]);
			{
				// this relation registration should fail as it would create a cycle
				MASS_SCOPED_ENSURE_TEST("result in a cycle", 1);
				RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Entities[0], Entities[2]);
			}

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FHierarchyCycle, "System.Mass.Relations.Hierarchy.Cycle");
#endif

	struct FDestructionPolicy : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			const FMassArchetypeHandle OriginalArchetype = IntsArchetype;

			UScriptStruct* DestroyChildOnParentDestructionRelation = MakeRelationType("DestroyChildOnParentDestruction");
			FRelationTypeTraits LocalRelationTraits = CreateRelationTypeDescription(DestroyChildOnParentDestructionRelation);
			LocalRelationTraits.RoleTraits[static_cast<uint8>(ERelationRole::Object)].DestructionPolicy = ERemovalPolicy::Destroy;

			FTypeHandle LocalRelationTypeHandle = EntityManager->GetTypeManager().RegisterType(MoveTemp(LocalRelationTraits));

			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(OriginalArchetype, 2, Entities);

			RelationshipManagerPtr->CreateRelationInstance(LocalRelationTypeHandle, Entities[1], Entities[0]);
			EntityManager->FlushCommands();

			EntityManager->DestroyEntity(Entities[0]);

			EntityManager->FlushCommands();
			AITEST_TRUE("Destroying the parent destroys the child.", EntityManager->IsEntityActive(Entities[1]) == false);

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FDestructionPolicy, "System.Mass.Relations.DestructionPolicy");

	struct FExclusivity : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			if (FEntityBuilder::GetDefaultValueOfForceDeferredCommit())
			{
				// this test assumes synchronous EntityBuilder commits. Bailing out
				// to avoid generating false positives
				return true;
			}

			constexpr int32 NumEntities = 3;
			constexpr int32 OriginalParentIndex = 0;
			constexpr int32 ChildIndex = 1;
			constexpr int32 NewParentIndex = 2;
			const FMassArchetypeHandle OriginalArchetype = IntsArchetype;

			UScriptStruct* DestroyChildOnParentDestructionRelation = MakeRelationType("DestroyChildOnParentDestruction");
			FRelationTypeTraits LocalRelationTraits = CreateRelationTypeDescription(DestroyChildOnParentDestructionRelation);
			LocalRelationTraits.RoleTraits[static_cast<uint8>(ERelationRole::Subject)].DestructionPolicy = ERemovalPolicy::Destroy;

			FTypeHandle LocalRelationTypeHandle = EntityManager->GetTypeManager().RegisterType(MoveTemp(LocalRelationTraits));

			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(OriginalArchetype, NumEntities, Entities);

			RelationshipManagerPtr->CreateRelationInstance(LocalRelationTypeHandle, Entities[ChildIndex], Entities[OriginalParentIndex]);
			// swapping parent
			RelationshipManagerPtr->CreateRelationInstance(LocalRelationTypeHandle, Entities[ChildIndex], Entities[NewParentIndex]);

			AITEST_TRUE("Original parent has no children", RelationshipManagerPtr->GetRelationSubjects(LocalRelationTypeHandle, Entities[OriginalParentIndex]).Num() == 0);
			AITEST_TRUE("New parent has exactly one child", RelationshipManagerPtr->GetRelationSubjects(LocalRelationTypeHandle, Entities[NewParentIndex]).Num() == 1);
			AITEST_TRUE("New parent's child matches expectations", RelationshipManagerPtr->GetRelationSubjects(LocalRelationTypeHandle, Entities[NewParentIndex])[0] == Entities[ChildIndex]);
			AITEST_TRUE("The Child has parents", RelationshipManagerPtr->GetRelationObjects(LocalRelationTypeHandle, Entities[ChildIndex]).Num() > 0);
			AITEST_TRUE("The Child knows about the new parent", RelationshipManagerPtr->GetRelationObjects(LocalRelationTypeHandle, Entities[ChildIndex])[0] == Entities[NewParentIndex]);

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FExclusivity, "System.Mass.Relations.Exclusivity");

	struct FReparentBackBeforeEvictedRelationIsDestroyed : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, 3, Entities);
			const FMassEntityHandle Child = Entities[0];
			const FMassEntityHandle FirstParent = Entities[1];
			const FMassEntityHandle OtherParent = Entities[2];

			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Child, FirstParent);
			EntityManager->FlushCommands();
			{
				// holds back the destruction of the relation entity evicted by the first re-parent until the child is back under FirstParent
				TSharedRef<FMassObserverManager::FObserverLock> ObserversLock = EntityManager->GetOrMakeObserversLock();
				RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Child, OtherParent);
				RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Child, FirstParent);
			}
			EntityManager->FlushCommands();

			const TArray<FMassEntityHandle> Parents = RelationshipManagerPtr->GetRelationObjects(RelationTypeHandle, Child);
			AITEST_EQUAL("Destroying the evicted relation entity leaves the child's newer relation to the same parent in place, and only that one"
				, Parents.Num(), 1);
			AITEST_EQUAL("The child's parent", Parents[0], FirstParent);
			const TArray<FMassEntityHandle> Children = RelationshipManagerPtr->GetRelationSubjects(RelationTypeHandle, FirstParent);
			AITEST_EQUAL("The first parent lists the child once", Children.Num(), 1);
			AITEST_EQUAL("The first parent's child", Children[0], Child);

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FReparentBackBeforeEvictedRelationIsDestroyed, "System.Mass.Relations.ReparentBackBeforeEvictedRelationIsDestroyed");

	struct FInvalidRelations : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			if (FEntityBuilder::GetDefaultValueOfForceDeferredCommit())
			{
				// this test assumes synchronous EntityBuilder commits. Bailing out
				// to avoid generating false positives
				return true;
			}

			constexpr int32 NumEntities = 5;
			const FMassArchetypeHandle OriginalArchetype = IntsArchetype;

			UScriptStruct* DestroyChildOnParentDestructionRelation = MakeRelationType("DestroyChildOnParentDestruction");
			FRelationTypeTraits LocalRelationTraits = CreateRelationTypeDescription(DestroyChildOnParentDestructionRelation);
			const FTypeHandle LocalRelationTypeHandle = EntityManager->GetTypeManager().RegisterType(MoveTemp(LocalRelationTraits));

			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(OriginalArchetype, NumEntities, Entities);

			RelationshipManagerPtr->CreateRelationInstance(LocalRelationTypeHandle, Entities[0], Entities[1]);
			EntityManager->FlushCommands();

			// broadcasting a single Subject across multiple Objects would give one child two parents, and the Object role is exclusive.
			// entities 2..4 are untouched by the relation above, so both pairs are valid and the fan-out is what gets rejected
			{
				MASS_SCOPED_ENSURE_TEST("while the Object role is exclusive", 1);
				TArray<FMassEntityHandle> RelationInstances = RelationshipManagerPtr->CreateRelationInstances(LocalRelationTypeHandle
					, TArrayView<FMassEntityHandle>(&Entities[2], 1), TArrayView<FMassEntityHandle>(&Entities[3], 2));
				AITEST_EQUAL("A: The fan-out onto an exclusive Object role created nothing", RelationInstances.Num(), 0);
			}
			{
				TArray<FMassEntityHandle> Subjects;
				TArray<FMassEntityHandle> Objects;

				MASS_SCOPED_ENSURE_TEST("Relation needs a valid Subject entity", 1);
				Subjects.Add(FMassEntityHandle());
				Objects.Add(Entities[0]);

				MASS_SCOPED_ENSURE_TEST("Relation needs a valid Object entity", 1);
				Subjects.Add(Entities[0]);
				Objects.Add(FMassEntityHandle());
				
				MASS_SCOPED_ENSURE_TEST("Hierarchical relation requires the subject and object to be different", 1);
				Subjects.Add(Entities[0]);
				Objects.Add(Entities[0]);

				// this one we expect to succeed:
				Subjects.Add(Entities[1]);
				Objects.Add(Entities[2]);

				MASS_SCOPED_ENSURE_TEST("Relation between the two entities already exists", 1);
				Subjects.Add(Entities[0]);
				Objects.Add(Entities[1]);

				TArray<FMassEntityHandle> RelationInstances = RelationshipManagerPtr->CreateRelationInstances(LocalRelationTypeHandle, Subjects, Objects);
				AITEST_EQUAL("Expected number of valid relation instances created", RelationInstances.Num(), 1);

				FMassRelationFragment* RelationFragment = EntityManager->GetFragmentDataPtr<FMassRelationFragment>(RelationInstances[0]);
				AITEST_NOT_NULL(TEXT("The created relation entity has the relation fragment"), RelationFragment);
				AITEST_TRUE("The created relation instance has the expected subject", RelationFragment->Subject == Entities[1]);
				AITEST_TRUE("The created relation instance has the expected object", RelationFragment->Object == Entities[2]);
			}

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FInvalidRelations, "System.Mass.Relations.InvalidRelations");

	struct FBroadcastObject : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			constexpr int32 NumEntities = 4;
			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, NumEntities, Entities);

			FMassEntityHandle Parent = Entities[0];
			TArray<FMassEntityHandle> Children({ Entities[1], Entities[2], Entities[3] });

			TArray<FMassEntityHandle> RelationInstances = RelationshipManagerPtr->CreateRelationInstances(RelationTypeHandle
				, Children, TArrayView<FMassEntityHandle>(&Parent, 1));
			EntityManager->FlushCommands();

			AITEST_EQUAL("One relation instance per broadcast pair", RelationInstances.Num(), Children.Num());

			TArray<FMassEntityHandle> ParentsChildren = RelationshipManagerPtr->GetRelationSubjects(RelationTypeHandle, Parent);
			AITEST_EQUAL("The parent kept every child, none evicted the one before it", ParentsChildren.Num(), Children.Num());
			for (const FMassEntityHandle Child : Children)
			{
				AITEST_TRUE("The parent knows this child", ParentsChildren.Contains(Child));

				TArray<FMassEntityHandle> ChildsParents = RelationshipManagerPtr->GetRelationObjects(RelationTypeHandle, Child);
				AITEST_EQUAL("The child has exactly one parent", ChildsParents.Num(), 1);
				AITEST_TRUE("The child's parent is the broadcast Object", ChildsParents[0] == Parent);
			}

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FBroadcastObject, "System.Mass.Relations.BroadcastObject");

	struct FBroadcastObjectSkipsInvalidPairs : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			constexpr int32 NumEntities = 4;
			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, NumEntities, Entities);

			// the broadcast view is one element of a longer array, so a compaction that failed to skip the broadcast side
			// would swap into the trailing sentinels rather than run off the end of a lone handle
			TArray<FMassEntityHandle> ObjectStorage({ Entities[0], Entities[2], Entities[3] });
			const FMassEntityHandle Parent = ObjectStorage[0];
			// the Parent pairs with itself in the middle slot, which a hierarchical relation rejects
			TArray<FMassEntityHandle> Children({ Entities[1], Parent, Entities[2] });

			TArray<FMassEntityHandle> RelationInstances;
			{
				MASS_SCOPED_ENSURE_TEST("Hierarchical relation requires the subject and object to be different", 1);
				RelationInstances = RelationshipManagerPtr->CreateRelationInstances(RelationTypeHandle
					, Children, TArrayView<FMassEntityHandle>(&ObjectStorage[0], 1));
			}
			EntityManager->FlushCommands();

			AITEST_EQUAL("Only the valid pairs produced relation instances", RelationInstances.Num(), 2);
			AITEST_TRUE("The broadcast Object itself was not swapped out by the compaction", ObjectStorage[0] == Entities[0]);
			AITEST_TRUE("The compaction did not write past the broadcast view", ObjectStorage[1] == Entities[2]);
			AITEST_TRUE("The compaction did not write past the broadcast view", ObjectStorage[2] == Entities[3]);

			TArray<FMassEntityHandle> ParentsChildren = RelationshipManagerPtr->GetRelationSubjects(RelationTypeHandle, Parent);
			AITEST_EQUAL("The parent got both surviving children", ParentsChildren.Num(), 2);
			AITEST_TRUE("The parent is not its own child", ParentsChildren.Contains(Parent) == false);
			AITEST_TRUE("The parent knows the first child", ParentsChildren.Contains(Entities[1]));
			AITEST_TRUE("The parent knows the last child", ParentsChildren.Contains(Entities[2]));

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FBroadcastObjectSkipsInvalidPairs, "System.Mass.Relations.BroadcastObjectSkipsInvalidPairs");

	struct FRepeatedSubjectWithExclusiveObjectRole : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			FRelationTypeTraits LocalRelationTraits = CreateRelationTypeDescription("TestRelationRepeatedSubject");
			// depth-grouped hierarchical relations reject a repeated Subject for a separate reason; turn hierarchy off to isolate exclusivity
			LocalRelationTraits.bHierarchical = false;
			const FTypeHandle LocalRelationTypeHandle = EntityManager->GetTypeManager().RegisterType(MoveTemp(LocalRelationTraits));

			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, 3, Entities);

			const FMassEntityHandle Child = Entities[0];
			TArray<FMassEntityHandle> Subjects({ Child, Child });
			TArray<FMassEntityHandle> Objects({ Entities[1], Entities[2] });

			TArray<FMassEntityHandle> RelationInstances;
			{
				MASS_SCOPED_ENSURE_TEST("while the Object role is exclusive", 1);
				RelationInstances = RelationshipManagerPtr->CreateRelationInstances(LocalRelationTypeHandle, Subjects, Objects);
			}
			EntityManager->FlushCommands();

			AITEST_EQUAL("The batch was rejected whole rather than leaving the last pair standing", RelationInstances.Num(), 0);
			AITEST_EQUAL("The child gained no parent", RelationshipManagerPtr->GetRelationObjects(LocalRelationTypeHandle, Child).Num(), 0);
			AITEST_EQUAL("The first object gained no child"
				, RelationshipManagerPtr->GetRelationSubjects(LocalRelationTypeHandle, Entities[1]).Num(), 0);
			AITEST_EQUAL("The second object gained no child"
				, RelationshipManagerPtr->GetRelationSubjects(LocalRelationTypeHandle, Entities[2]).Num(), 0);

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FRepeatedSubjectWithExclusiveObjectRole, "System.Mass.Relations.RepeatedSubjectWithExclusiveObjectRole");

	struct FRepeatedObjectWithExclusiveSubjectRole : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			FRelationTypeTraits LocalRelationTraits = CreateRelationTypeDescription("TestRelationRepeatedObject");
			// the mirror of the default shape: an Object may hold a single Subject, a Subject may hold many Objects
			LocalRelationTraits.RoleTraits[static_cast<int32>(ERelationRole::Subject)].bExclusive = true;
			LocalRelationTraits.RoleTraits[static_cast<int32>(ERelationRole::Object)].bExclusive = false;
			LocalRelationTraits.bHierarchical = false;
			const FTypeHandle LocalRelationTypeHandle = EntityManager->GetTypeManager().RegisterType(MoveTemp(LocalRelationTraits));

			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, 3, Entities);

			const FMassEntityHandle Parent = Entities[0];
			TArray<FMassEntityHandle> Subjects({ Entities[1], Entities[2] });
			TArray<FMassEntityHandle> Objects({ Parent, Parent });

			TArray<FMassEntityHandle> RelationInstances;
			{
				MASS_SCOPED_ENSURE_TEST("while the Subject role is exclusive", 1);
				RelationInstances = RelationshipManagerPtr->CreateRelationInstances(LocalRelationTypeHandle, Subjects, Objects);
			}
			EntityManager->FlushCommands();

			AITEST_EQUAL("The batch was rejected whole rather than leaving the last pair standing", RelationInstances.Num(), 0);
			AITEST_EQUAL("The parent gained no child", RelationshipManagerPtr->GetRelationSubjects(LocalRelationTypeHandle, Parent).Num(), 0);
			AITEST_EQUAL("The first subject gained no object"
				, RelationshipManagerPtr->GetRelationObjects(LocalRelationTypeHandle, Entities[1]).Num(), 0);
			AITEST_EQUAL("The second subject gained no object"
				, RelationshipManagerPtr->GetRelationObjects(LocalRelationTypeHandle, Entities[2]).Num(), 0);

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FRepeatedObjectWithExclusiveSubjectRole, "System.Mass.Relations.RepeatedObjectWithExclusiveSubjectRole");

	struct FRepeatedSubjectInHierarchicalRelation : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			FRelationTypeTraits LocalRelationTraits = CreateRelationTypeDescription("TestRelationRepeatedSubjectHierarchy");
			// with the Object role non-exclusive nothing would be evicted; the hierarchy grouping is what cannot cope
			LocalRelationTraits.RoleTraits[static_cast<int32>(ERelationRole::Object)].bExclusive = false;
			const FTypeHandle LocalRelationTypeHandle = EntityManager->GetTypeManager().RegisterType(MoveTemp(LocalRelationTraits));

			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, 3, Entities);

			const FMassEntityHandle Child = Entities[0];
			TArray<FMassEntityHandle> Subjects({ Child, Child });
			TArray<FMassEntityHandle> Objects({ Entities[1], Entities[2] });

			TArray<FMassEntityHandle> RelationInstances;
			{
				MASS_SCOPED_ENSURE_TEST("of one depth-grouped hierarchical relation batch", /*ExpectedCount=*/1);
				RelationInstances = RelationshipManagerPtr->CreateRelationInstances(LocalRelationTypeHandle, Subjects, Objects);
			}
			EntityManager->FlushCommands();

			AITEST_EQUAL("The batch was rejected whole", RelationInstances.Num(), 0);
			AITEST_EQUAL("The child gained no parent", RelationshipManagerPtr->GetRelationObjects(LocalRelationTypeHandle, Child).Num(), 0);

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FRepeatedSubjectInHierarchicalRelation, "System.Mass.Relations.RepeatedSubjectInHierarchicalRelation");

	struct FRepeatedSubjectInHierarchicalRelationWithoutDepthGrouping : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			// RepeatedSubjectInHierarchicalRelation with the grouping off: distinct Objects leave nothing to reject the batch for
			FRelationTypeTraits LocalRelationTraits = CreateRelationTypeDescription("TestRelationRepeatedSubjectUngroupedHierarchy");
			LocalRelationTraits.RoleTraits[static_cast<int32>(ERelationRole::Object)].bExclusive = false;
			LocalRelationTraits.bGroupParticipantsByDepth = false;
			const FTypeHandle LocalRelationTypeHandle = EntityManager->GetTypeManager().RegisterType(MoveTemp(LocalRelationTraits));
			AITEST_TRUE("The type is hierarchical"
				, EntityManager->GetTypeManager().GetRelationTypeChecked(LocalRelationTypeHandle).bHierarchical);

			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, 3, Entities);

			const FMassEntityHandle Child = Entities[0];
			TArray<FMassEntityHandle> Subjects({ Child, Child });
			TArray<FMassEntityHandle> Objects({ Entities[1], Entities[2] });

			TArray<FMassEntityHandle> RelationInstances = RelationshipManagerPtr->CreateRelationInstances(LocalRelationTypeHandle, Subjects, Objects);
			EntityManager->FlushCommands();

			AITEST_EQUAL("Both pairs produced a relation instance", RelationInstances.Num(), 2);
			TArray<FMassEntityHandle> ChildsObjects = RelationshipManagerPtr->GetRelationObjects(LocalRelationTypeHandle, Child);
			AITEST_EQUAL("The child gained both parents", ChildsObjects.Num(), 2);
			AITEST_TRUE("The child knows the first parent", ChildsObjects.Contains(Entities[1]));
			AITEST_TRUE("The child knows the second parent", ChildsObjects.Contains(Entities[2]));

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FRepeatedSubjectInHierarchicalRelationWithoutDepthGrouping
		, "System.Mass.Relations.RepeatedSubjectInHierarchicalRelationWithoutDepthGrouping");

	struct FRepeatedPairInHierarchicalRelationWithoutDepthGrouping : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			// neither role is exclusive and nothing is grouped, so no other batch check stands in for the repeated pair one
			FRelationTypeTraits LocalRelationTraits = CreateRelationTypeDescription("TestRelationRepeatedPairUngroupedHierarchy");
			LocalRelationTraits.RoleTraits[static_cast<int32>(ERelationRole::Subject)].bExclusive = false;
			LocalRelationTraits.RoleTraits[static_cast<int32>(ERelationRole::Object)].bExclusive = false;
			LocalRelationTraits.bGroupParticipantsByDepth = false;
			const FTypeHandle LocalRelationTypeHandle = EntityManager->GetTypeManager().RegisterType(MoveTemp(LocalRelationTraits));

			constexpr int32 NumEntities = 5;
			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, NumEntities, Entities);
			const FMassEntityHandle Child = Entities[0];
			const FMassEntityHandle Parent = Entities[1];
			const FMassEntityHandle OtherParent = Entities[2];
			const FMassEntityHandle OtherChild = Entities[3];
			const FMassEntityHandle BroadcastChild = Entities[4];

			// more pairs than HasRepeatedPair scans linearly, each with a Subject of its own and the two parents alternating
			constexpr int32 NumLargeBatchPairs = 20;
			TArray<FMassEntityHandle> LargeBatchSubjects;
			EntityManager->BatchCreateEntities(IntsArchetype, NumLargeBatchPairs, LargeBatchSubjects);
			TArray<FMassEntityHandle> LargeBatchObjects;
			for (int32 PairIndex = 0; PairIndex < NumLargeBatchPairs; ++PairIndex)
			{
				LargeBatchObjects.Add((PairIndex % 2) == 0 ? Parent : OtherParent);
			}
			// the last pair takes the first pair's Subject, which pair 0 relates to Parent
			LargeBatchSubjects.Last() = LargeBatchSubjects[0];

			auto TestBatchIsRejected = [this, LocalRelationTypeHandle, Child, Parent, OtherParent, OtherChild]
				(const TCHAR* BatchName, TArray<FMassEntityHandle> Subjects, TArray<FMassEntityHandle> Objects) -> bool
			{
				const TArray<FMassEntityHandle> RelationInstances
					= RelationshipManagerPtr->CreateRelationInstances(LocalRelationTypeHandle, Subjects, Objects);
				EntityManager->FlushCommands();

				AITEST_EQUAL(FString::Printf(TEXT("%s: the batch was rejected whole"), BatchName), RelationInstances.Num(), 0);
				AITEST_EQUAL(FString::Printf(TEXT("%s: the child gained no parent"), BatchName)
					, RelationshipManagerPtr->GetRelationObjects(LocalRelationTypeHandle, Child).Num(), 0);
				AITEST_EQUAL(FString::Printf(TEXT("%s: the other child gained no parent"), BatchName)
					, RelationshipManagerPtr->GetRelationObjects(LocalRelationTypeHandle, OtherChild).Num(), 0);
				AITEST_EQUAL(FString::Printf(TEXT("%s: the parent gained no child"), BatchName)
					, RelationshipManagerPtr->GetRelationSubjects(LocalRelationTypeHandle, Parent).Num(), 0);
				AITEST_EQUAL(FString::Printf(TEXT("%s: the other parent gained no child"), BatchName)
					, RelationshipManagerPtr->GetRelationSubjects(LocalRelationTypeHandle, OtherParent).Num(), 0);
				return true;
			};

			{
				constexpr int32 NumRejectedBatches = 4;
				MASS_SCOPED_ENSURE_TEST("pair cannot be listed twice in one batch of a hierarchical relation", NumRejectedBatches);
				// the repeated pair is kept apart by a pair that repeats only its Subject, and by one that repeats only its Object
				const bool bPairIndexedRejected = TestBatchIsRejected(TEXT("Pair-indexed")
					, { Child, Child, OtherChild, Child }, { Parent, OtherParent, Parent, Parent });
				// a broadcast side repeats its entity in every pair
				const bool bBroadcastSubjectRejected = TestBatchIsRejected(TEXT("Broadcast Subject"), { Child }, { Parent, OtherParent, Parent });
				const bool bBroadcastObjectRejected = TestBatchIsRejected(TEXT("Broadcast Object"), { Child, OtherChild, Child }, { Parent });
				// the last pair repeats pair 0
				TArray<FMassEntityHandle> RepeatingLargeBatchObjects = LargeBatchObjects;
				RepeatingLargeBatchObjects.Last() = Parent;
				const bool bLargeBatchRejected = TestBatchIsRejected(TEXT("Large batch"), LargeBatchSubjects, RepeatingLargeBatchObjects);
				if (!bPairIndexedRejected || !bBroadcastSubjectRejected || !bBroadcastObjectRejected || !bLargeBatchRejected)
				{
					return false;
				}
			}

			// control: a Subject and an Object are each in two pairs, and no pair is repeated
			TArray<FMassEntityHandle> Subjects({ Child, Child, OtherChild });
			TArray<FMassEntityHandle> Objects({ Parent, OtherParent, Parent });
			const TArray<FMassEntityHandle> RelationInstances
				= RelationshipManagerPtr->CreateRelationInstances(LocalRelationTypeHandle, Subjects, Objects);
			EntityManager->FlushCommands();
			AITEST_EQUAL("Every distinct pair produced a relation instance", RelationInstances.Num(), 3);
			AITEST_EQUAL("The child gained both parents", RelationshipManagerPtr->GetRelationObjects(LocalRelationTypeHandle, Child).Num(), 2);
			AITEST_EQUAL("The other child gained its parent"
				, RelationshipManagerPtr->GetRelationObjects(LocalRelationTypeHandle, OtherChild).Num(), 1);
			AITEST_EQUAL("The parent gained both children", RelationshipManagerPtr->GetRelationSubjects(LocalRelationTypeHandle, Parent).Num(), 2);

			// control: a broadcast Subject with distinct Objects repeats no pair
			TArray<FMassEntityHandle> BroadcastSubject({ BroadcastChild });
			TArray<FMassEntityHandle> DistinctObjects({ Parent, OtherParent });
			const TArray<FMassEntityHandle> BroadcastRelationInstances
				= RelationshipManagerPtr->CreateRelationInstances(LocalRelationTypeHandle, BroadcastSubject, DistinctObjects);
			EntityManager->FlushCommands();
			AITEST_EQUAL("Every pair of the broadcast Subject produced a relation instance", BroadcastRelationInstances.Num(), 2);
			AITEST_EQUAL("The broadcast child gained both parents"
				, RelationshipManagerPtr->GetRelationObjects(LocalRelationTypeHandle, BroadcastChild).Num(), 2);

			// control: the large batch as built, where the last pair repeats pair 0's Subject with the other parent
			const TArray<FMassEntityHandle> LargeBatchRelationInstances
				= RelationshipManagerPtr->CreateRelationInstances(LocalRelationTypeHandle, LargeBatchSubjects, LargeBatchObjects);
			EntityManager->FlushCommands();
			AITEST_EQUAL("Every pair of the large batch produced a relation instance", LargeBatchRelationInstances.Num(), NumLargeBatchPairs);
			AITEST_EQUAL("The Subject repeated in the large batch gained both parents"
				, RelationshipManagerPtr->GetRelationObjects(LocalRelationTypeHandle, LargeBatchSubjects[0]).Num(), 2);

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FRepeatedPairInHierarchicalRelationWithoutDepthGrouping
		, "System.Mass.Relations.RepeatedPairInHierarchicalRelationWithoutDepthGrouping");

	struct FRepeatedPairWithNonExclusiveRoles : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			FRelationTypeTraits LocalRelationTraits = CreateRelationTypeDescription("TestRelationRepeatedPair");
			// with neither role exclusive and no hierarchy, only the pair check keeps the batch from making two relation entities
			LocalRelationTraits.RoleTraits[static_cast<int32>(ERelationRole::Subject)].bExclusive = false;
			LocalRelationTraits.RoleTraits[static_cast<int32>(ERelationRole::Object)].bExclusive = false;
			LocalRelationTraits.bHierarchical = false;
			const FTypeHandle LocalRelationTypeHandle = EntityManager->GetTypeManager().RegisterType(MoveTemp(LocalRelationTraits));

			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, 2, Entities);

			TArray<FMassEntityHandle> Subjects({ Entities[0], Entities[0] });
			TArray<FMassEntityHandle> Objects({ Entities[1], Entities[1] });

			TArray<FMassEntityHandle> RelationInstances;
			{
				MASS_SCOPED_ENSURE_TEST("pair cannot appear more than once in one batch", 1);
				RelationInstances = RelationshipManagerPtr->CreateRelationInstances(LocalRelationTypeHandle, Subjects, Objects);
			}
			EntityManager->FlushCommands();

			AITEST_EQUAL("The batch was rejected whole", RelationInstances.Num(), 0);
			AITEST_EQUAL("The subject gained no object"
				, RelationshipManagerPtr->GetRelationObjects(LocalRelationTypeHandle, Entities[0]).Num(), 0);
			AITEST_EQUAL("The object gained no subject"
				, RelationshipManagerPtr->GetRelationSubjects(LocalRelationTypeHandle, Entities[1]).Num(), 0);

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FRepeatedPairWithNonExclusiveRoles, "System.Mass.Relations.RepeatedPairWithNonExclusiveRoles");

	struct FRepeatedObjectIsAllowedWhenTheAccumulatingRoleIsNotExclusive : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, 3, Entities);

			const FMassEntityHandle Parent = Entities[0];
			// the equal-length spelling of the broadcast in BroadcastObject: a repeated Object accumulates in the Subject
			// role's slot, which the fixture's relation leaves non-exclusive, so the batch must not be rejected
			TArray<FMassEntityHandle> Subjects({ Entities[1], Entities[2] });
			TArray<FMassEntityHandle> Objects({ Parent, Parent });

			TArray<FMassEntityHandle> RelationInstances = RelationshipManagerPtr->CreateRelationInstances(RelationTypeHandle, Subjects, Objects);
			EntityManager->FlushCommands();

			AITEST_EQUAL("Both pairs produced a relation instance", RelationInstances.Num(), 2);

			TArray<FMassEntityHandle> ParentsChildren = RelationshipManagerPtr->GetRelationSubjects(RelationTypeHandle, Parent);
			AITEST_EQUAL("The parent kept both children", ParentsChildren.Num(), 2);
			AITEST_TRUE("The parent knows the first child", ParentsChildren.Contains(Entities[1]));
			AITEST_TRUE("The parent knows the second child", ParentsChildren.Contains(Entities[2]));

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FRepeatedObjectIsAllowedWhenTheAccumulatingRoleIsNotExclusive
		, "System.Mass.Relations.RepeatedObjectIsAllowedWhenTheAccumulatingRoleIsNotExclusive");

	struct FRepeatCompactedAwayIsNotHeldAgainstTheBatch : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, 2, Entities);

			const FMassEntityHandle Child = Entities[0];
			// the fixture's Object role is exclusive, so this pair of Subjects would be rejected outright - but the pair
			// carrying the repeat is invalid and compacts away first, leaving a single legal pair behind
			TArray<FMassEntityHandle> Subjects({ Child, Child });
			TArray<FMassEntityHandle> Objects({ FMassEntityHandle(), Entities[1] });

			TArray<FMassEntityHandle> RelationInstances;
			{
				MASS_SCOPED_ENSURE_TEST("Relation needs a valid Object entity", 1);
				RelationInstances = RelationshipManagerPtr->CreateRelationInstances(RelationTypeHandle, Subjects, Objects);
			}
			EntityManager->FlushCommands();

			AITEST_EQUAL("The surviving pair produced its relation instance", RelationInstances.Num(), 1);
			AITEST_EQUAL("The child got the one valid parent", RelationshipManagerPtr->GetRelationObjects(RelationTypeHandle, Child).Num(), 1);

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FRepeatCompactedAwayIsNotHeldAgainstTheBatch, "System.Mass.Relations.RepeatCompactedAwayIsNotHeldAgainstTheBatch");

	struct FRepeatDetectedInABatchTooWideForTheLinearScan : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			// past the point where the repeat search switches from a linear scan to a set; the repeat sits in the last
			// pair so the scan cannot short-circuit before reaching the widest part of either implementation
			constexpr int32 NumPairs = 20;
			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, NumPairs + 1, Entities);

			TArray<FMassEntityHandle> Subjects;
			TArray<FMassEntityHandle> Objects;
			for (int32 PairIndex = 0; PairIndex < NumPairs; ++PairIndex)
			{
				Subjects.Add(Entities[PairIndex]);
				Objects.Add(Entities[NumPairs]);
			}
			// the fixture's Subject role is non-exclusive, so a repeated Object alone would be legal; repeating a Subject
			// in the last pair is what the exclusive Object role rejects
			Subjects.Last() = Entities[0];

			TArray<FMassEntityHandle> RelationInstances;
			{
				MASS_SCOPED_ENSURE_TEST("while the Object role is exclusive", 1);
				RelationInstances = RelationshipManagerPtr->CreateRelationInstances(RelationTypeHandle, Subjects, Objects);
			}
			EntityManager->FlushCommands();

			AITEST_EQUAL("The batch was rejected whole", RelationInstances.Num(), 0);
			AITEST_EQUAL("The shared object gained no child"
				, RelationshipManagerPtr->GetRelationSubjects(RelationTypeHandle, Entities[NumPairs]).Num(), 0);

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FRepeatDetectedInABatchTooWideForTheLinearScan
		, "System.Mass.Relations.RepeatDetectedInABatchTooWideForTheLinearScan");

	struct FBroadcastSubject : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			FRelationTypeTraits LocalRelationTraits = CreateRelationTypeDescription("TestRelationBroadcastSubject");
			// one Subject fanning out across several Objects is only legal where the Object role it accumulates is not
			// exclusive; hierarchy is off for the same reason - it rejects a shared Subject on depth grounds
			LocalRelationTraits.RoleTraits[static_cast<int32>(ERelationRole::Object)].bExclusive = false;
			LocalRelationTraits.bHierarchical = false;
			const FTypeHandle LocalRelationTypeHandle = EntityManager->GetTypeManager().RegisterType(MoveTemp(LocalRelationTraits));

			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, 4, Entities);

			// the broadcast view is one element of a longer array, so a compaction that failed to skip the broadcast side
			// would swap into the trailing sentinels rather than run off the end of a lone handle
			TArray<FMassEntityHandle> SubjectStorage({ Entities[0], Entities[2], Entities[3] });
			const FMassEntityHandle Child = SubjectStorage[0];
			// the middle Object is invalid, so the mirror of BroadcastObjectSkipsInvalidPairs compacts the Objects side
			TArray<FMassEntityHandle> Objects({ Entities[1], FMassEntityHandle(), Entities[2] });

			TArray<FMassEntityHandle> RelationInstances;
			{
				MASS_SCOPED_ENSURE_TEST("Relation needs a valid Object entity", 1);
				RelationInstances = RelationshipManagerPtr->CreateRelationInstances(LocalRelationTypeHandle
					, TArrayView<FMassEntityHandle>(&SubjectStorage[0], 1), Objects);
			}
			EntityManager->FlushCommands();

			AITEST_EQUAL("Only the valid pairs produced relation instances", RelationInstances.Num(), 2);
			AITEST_TRUE("The broadcast Subject itself was not swapped out by the compaction", SubjectStorage[0] == Entities[0]);
			AITEST_TRUE("The compaction did not write past the broadcast view", SubjectStorage[1] == Entities[2]);
			AITEST_TRUE("The compaction did not write past the broadcast view", SubjectStorage[2] == Entities[3]);

			TArray<FMassEntityHandle> ChildsParents = RelationshipManagerPtr->GetRelationObjects(LocalRelationTypeHandle, Child);
			AITEST_EQUAL("The child collected both valid objects", ChildsParents.Num(), 2);
			AITEST_TRUE("The child knows the first object", ChildsParents.Contains(Entities[1]));
			AITEST_TRUE("The child knows the last object", ChildsParents.Contains(Entities[2]));

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FBroadcastSubject, "System.Mass.Relations.BroadcastSubject");

	struct FReRegisteringRelationType : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			{
				FRelationTypeTraits LocalRelationTraits = CreateRelationTypeDescription("TestFragmentA");
				EntityManager->GetTypeManager().RegisterType(MoveTemp(LocalRelationTraits));
			}
			{
				MASS_SCOPED_ENSURE_TEST("Modifying relationship after registration done is not supported", 1);
				FRelationTypeTraits LocalRelationTraits = CreateRelationTypeDescription("TestFragmentA");
				// make it different
				LocalRelationTraits.bHierarchical = !LocalRelationTraits.bHierarchical;
				EntityManager->GetTypeManager().RegisterType(MoveTemp(LocalRelationTraits));
			}
			{
				MASS_SCOPED_ENSURE_TEST("Modifying relationship after registration done is not supported", 1);
				FRelationTypeTraits LocalRelationTraits = CreateRelationTypeDescription("TestFragmentB");
				// register with existing name
				EntityManager->GetTypeManager().RegisterType(MoveTemp(LocalRelationTraits));
			}
			{
				MASS_SCOPED_ENSURE_TEST("Modifying relationship after registration done is not supported", 1);
				FRelationTypeTraits LocalRelationTraits = CreateRelationTypeDescription("TestFragmentA");
				// register existing traits - source and object elements are supposed to be unique
				EntityManager->GetTypeManager().RegisterType(MoveTemp(LocalRelationTraits));
			}

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FReRegisteringRelationType, "System.Mass.Relations.Type.Registration");

	struct FSymmetricCleanup : FRelationTestBase
	{
		virtual void TweakRelation(FRelationTypeTraits& TempRelationTraits) override
		{
			TempRelationTraits.RoleTraits[0].DestructionPolicy = ERemovalPolicy::CleanUp;
			TempRelationTraits.RoleTraits[1].DestructionPolicy = ERemovalPolicy::CleanUp;
		}

		virtual bool InstantTest() override
		{
			const FMassArchetypeHandle OriginalArchetype = IntsArchetype;

			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(OriginalArchetype, 2, Entities);

			constexpr int32 ObjectIndex = 1;
			constexpr int32 SubjecIndex = 0;
			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Entities[SubjecIndex], Entities[ObjectIndex]);

			TArray<FMassEntityHandle> SubjectEntities = RelationshipManagerPtr->GetRelationSubjects(RelationTypeHandle, Entities[ObjectIndex]);
			AITEST_EQUAL("Expected number of object's subjects", SubjectEntities.Num(), 1);
			AITEST_TRUE("Object's subject meets expectations", SubjectEntities[0] == Entities[SubjecIndex]);

			TArray<FMassEntityHandle> ObjectEntities = RelationshipManagerPtr->GetRelationObjects(RelationTypeHandle, Entities[SubjecIndex]);
			AITEST_EQUAL("Expected number of subject's objects", ObjectEntities.Num(), 1);
			AITEST_TRUE("Subject's object meets expectations", ObjectEntities[0] == Entities[ObjectIndex]);

			EntityManager->DestroyEntity(Entities[ObjectIndex]);

			ObjectEntities = RelationshipManagerPtr->GetRelationObjects(RelationTypeHandle, Entities[SubjecIndex]);
			AITEST_EQUAL("After object's destruction: Expected number of subject's objects", ObjectEntities.Num(), 0);
			
			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FSymmetricCleanup, "System.Mass.Relations.SymmetricCleanup");

	struct FHasRelationSubjectsAndObjects : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			const FMassArchetypeHandle OriginalArchetype = IntsArchetype;

			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(OriginalArchetype, 3, Entities);

			const FMassEntityHandle ChildA = Entities[0];
			const FMassEntityHandle ChildB = Entities[1];
			const FMassEntityHandle Parent = Entities[2];

			// Before any relations: nothing should exist
			AITEST_FALSE("Parent has no subjects before relations", RelationshipManagerPtr->HasRelationSubjects(RelationTypeHandle, Parent));
			AITEST_FALSE("ChildA has no objects before relations", RelationshipManagerPtr->HasRelationObjects(RelationTypeHandle, ChildA));
			AITEST_FALSE("ChildA has no subjects before relations", RelationshipManagerPtr->HasRelationSubjects(RelationTypeHandle, ChildA));

			// Create ChildA -> Parent
			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, ChildA, Parent);
			EntityManager->FlushCommands();

			AITEST_TRUE("Parent has subjects after first relation", RelationshipManagerPtr->HasRelationSubjects(RelationTypeHandle, Parent));
			AITEST_TRUE("ChildA has objects after first relation", RelationshipManagerPtr->HasRelationObjects(RelationTypeHandle, ChildA));
			AITEST_FALSE("ChildA has no subjects (it is a leaf)", RelationshipManagerPtr->HasRelationSubjects(RelationTypeHandle, ChildA));
			AITEST_FALSE("Parent has no objects (it is a root)", RelationshipManagerPtr->HasRelationObjects(RelationTypeHandle, Parent));

			// Create ChildB -> Parent (second child)
			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, ChildB, Parent);
			EntityManager->FlushCommands();

			AITEST_TRUE("Parent still has subjects after second relation", RelationshipManagerPtr->HasRelationSubjects(RelationTypeHandle, Parent));
			AITEST_TRUE("ChildB has objects after relation", RelationshipManagerPtr->HasRelationObjects(RelationTypeHandle, ChildB));

			// Destroy ChildA -> Parent
			RelationshipManagerPtr->DestroyRelationInstance(RelationTypeHandle, ChildA, Parent);
			EntityManager->FlushCommands();

			AITEST_TRUE("Parent still has subjects (ChildB remains)", RelationshipManagerPtr->HasRelationSubjects(RelationTypeHandle, Parent));
			AITEST_FALSE("ChildA has no objects after relation destroyed", RelationshipManagerPtr->HasRelationObjects(RelationTypeHandle, ChildA));

			// Destroy ChildB -> Parent
			RelationshipManagerPtr->DestroyRelationInstance(RelationTypeHandle, ChildB, Parent);
			EntityManager->FlushCommands();

			AITEST_FALSE("Parent has no subjects after all relations destroyed", RelationshipManagerPtr->HasRelationSubjects(RelationTypeHandle, Parent));
			AITEST_FALSE("ChildB has no objects after relation destroyed", RelationshipManagerPtr->HasRelationObjects(RelationTypeHandle, ChildB));

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FHasRelationSubjectsAndObjects, "System.Mass.Relations.HasRelationSubjectsAndObjects");

	struct FForEachRelationSubjectAndObject : FRelationTestBase
	{
		virtual bool InstantTest() override
		{
			const FMassArchetypeHandle OriginalArchetype = IntsArchetype;

			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(OriginalArchetype, 4, Entities);

			const FMassEntityHandle ChildA = Entities[0];
			const FMassEntityHandle ChildB = Entities[1];
			const FMassEntityHandle ChildC = Entities[2];
			const FMassEntityHandle Parent = Entities[3];

			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, ChildA, Parent);
			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, ChildB, Parent);
			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, ChildC, Parent);
			EntityManager->FlushCommands();

			// ForEachRelationSubject: enumerate children of Parent
			{
				TArray<FMassEntityHandle> CollectedSubjects;
				RelationshipManagerPtr->ForEachRelationSubject(RelationTypeHandle, Parent,
					[&CollectedSubjects](FMassEntityHandle Entity)
					{
						CollectedSubjects.Add(Entity);
					});

				TArray<FMassEntityHandle> ExpectedSubjects = RelationshipManagerPtr->GetRelationSubjects(RelationTypeHandle, Parent);
				AITEST_EQUAL("ForEachRelationSubject count matches GetRelationSubjects", CollectedSubjects.Num(), ExpectedSubjects.Num());

				// Verify same set of entities (order may differ)
				for (const FMassEntityHandle& Expected : ExpectedSubjects)
				{
					AITEST_TRUE("ForEachRelationSubject contains expected entity", CollectedSubjects.Contains(Expected));
				}
			}

			// ForEachRelationObject: enumerate parents of ChildA
			{
				TArray<FMassEntityHandle> CollectedObjects;
				RelationshipManagerPtr->ForEachRelationObject(RelationTypeHandle, ChildA,
					[&CollectedObjects](FMassEntityHandle Entity)
					{
						CollectedObjects.Add(Entity);
					});

				TArray<FMassEntityHandle> ExpectedObjects = RelationshipManagerPtr->GetRelationObjects(RelationTypeHandle, ChildA);
				AITEST_EQUAL("ForEachRelationObject count matches GetRelationObjects", CollectedObjects.Num(), ExpectedObjects.Num());

				for (const FMassEntityHandle& Expected : ExpectedObjects)
				{
					AITEST_TRUE("ForEachRelationObject contains expected entity", CollectedObjects.Contains(Expected));
				}
			}

			// ForEach on entity with no relations: callback should not fire
			{
				int32 CallCount = 0;
				RelationshipManagerPtr->ForEachRelationSubject(RelationTypeHandle, ChildA,
					[&CallCount](FMassEntityHandle)
					{
						++CallCount;
					});
				AITEST_EQUAL("ForEachRelationSubject on leaf fires zero callbacks", CallCount, 0);
			}
			{
				int32 CallCount = 0;
				RelationshipManagerPtr->ForEachRelationObject(RelationTypeHandle, Parent,
					[&CallCount](FMassEntityHandle)
					{
						++CallCount;
					});
				AITEST_EQUAL("ForEachRelationObject on root fires zero callbacks", CallCount, 0);
			}

			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FForEachRelationSubjectAndObject, "System.Mass.Relations.ForEachRelationSubjectAndObject");

#if WITH_MASSENTITY_DEBUG
	struct FDebuggerRelationTestBase : FRelationTestBase
	{
		FName GetExpectedRelationName() const
		{
			const UScriptStruct* TagType = RelationTraits->GetRelationTagType();
			return RelationTraits->RelationName.IsNone() ? TagType->GetFName() : RelationTraits->RelationName;
		}
	};

	struct FDebuggerRelationParticipation : FDebuggerRelationTestBase
	{
		virtual bool InstantTest() override
		{
			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, 3, Entities);
			const FMassEntityHandle Child = Entities[0];
			const FMassEntityHandle Parent = Entities[1];
			const FMassEntityHandle Unrelated = Entities[2];

			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Child, Parent);
			EntityManager->FlushCommands();

			const UScriptStruct* Tag = RelationTraits->GetRelationTagType();
			UE::Mass::Debug::FRelationParticipation Out[4];

			int32 Total = FMassDebugger::GetEntityRelations(*EntityManager, Child, Out);
			AITEST_EQUAL("The child takes part in one relation type", Total, 1);
			AITEST_TRUE("The child relation tag matches", Out[0].RelationTag == Tag);
			AITEST_EQUAL("The child relation name matches", Out[0].RelationName, GetExpectedRelationName());
			AITEST_EQUAL("The child is the subject of one link", Out[0].NumAsSubject, 1);
			AITEST_EQUAL("The child is the object of no links", Out[0].NumAsObject, 0);

			Out[0] = UE::Mass::Debug::FRelationParticipation();
			Total = FMassDebugger::GetEntityRelations(*EntityManager, Parent, Out);
			AITEST_EQUAL("The parent takes part in one relation type", Total, 1);
			AITEST_TRUE("The parent relation tag matches", Out[0].RelationTag == Tag);
			AITEST_EQUAL("The parent is the subject of no links", Out[0].NumAsSubject, 0);
			AITEST_EQUAL("The parent is the object of one link", Out[0].NumAsObject, 1);

			Total = FMassDebugger::GetEntityRelations(*EntityManager, Unrelated, Out);
			AITEST_EQUAL("An unrelated entity takes part in no relation types", Total, 0);
			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FDebuggerRelationParticipation, "System.Mass.Relations.Debugger.Participation");

	struct FDebuggerRelationLinks : FDebuggerRelationTestBase
	{
		virtual bool InstantTest() override
		{
			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, 4, Entities);
			const FMassEntityHandle Parent = Entities[0];
			const FMassEntityHandle Children[3] = { Entities[1], Entities[2], Entities[3] };

			for (const FMassEntityHandle Child : Children)
			{
				RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Child, Parent);
			}
			EntityManager->FlushCommands();

			const UScriptStruct* Tag = RelationTraits->GetRelationTagType();
			FMassRelationRoleInstanceHandle Out[8];

			int32 Num = FMassDebugger::GetEntityRelationLinks(*EntityManager, Parent, Tag, ERelationRole::Object, Out);
			AITEST_EQUAL("The parent has three links in the role", Num, 3);
			for (int32 Index = 0; Index < 3; ++Index)
			{
				AITEST_TRUE("Links resolve to the children in creation order", Out[Index].GetRoleEntityHandle(*EntityManager) == Children[Index]);
			}

			Out[0] = FMassRelationRoleInstanceHandle();
			Num = FMassDebugger::GetEntityRelationLinks(*EntityManager, Parent, Tag, ERelationRole::Object, Out, 2);
			AITEST_EQUAL("First = 2 still reports the full length", Num, 3);
			AITEST_TRUE("First = 2 copies the last child", Out[0].GetRoleEntityHandle(*EntityManager) == Children[2]);

			Num = FMassDebugger::GetEntityRelationLinks(*EntityManager, Parent, Tag, ERelationRole::Object, Out, 3);
			AITEST_EQUAL("First past the end still reports the length", Num, 3);

			Num = FMassDebugger::GetEntityRelationLinks(*EntityManager, Parent, Tag, ERelationRole::Object, TArrayView<FMassRelationRoleInstanceHandle>(Out, 2));
			AITEST_EQUAL("A small buffer still reports the full length", Num, 3);

			Num = FMassDebugger::GetEntityRelationLinks(*EntityManager, Children[1], Tag, ERelationRole::Subject, Out);
			AITEST_EQUAL("The child role has one link", Num, 1);
			AITEST_TRUE("The child object is the parent", Out[0].GetRoleEntityHandle(*EntityManager) == Parent);

			Num = FMassDebugger::GetEntityRelationLinks(*EntityManager, Parent, FMassRelation::StaticStruct(), ERelationRole::Object, Out);
			AITEST_EQUAL("An unregistered tag returns INDEX_NONE", Num, static_cast<int32>(INDEX_NONE));

			Num = FMassDebugger::GetEntityRelationLinks(*EntityManager, Parent, nullptr, ERelationRole::Object, Out);
			AITEST_EQUAL("A null tag returns INDEX_NONE", Num, static_cast<int32>(INDEX_NONE));

			Num = FMassDebugger::GetEntityRelationLinks(*EntityManager, Parent, Tag, ERelationRole::Object, Out, -1);
			AITEST_EQUAL("A negative First returns INDEX_NONE", Num, static_cast<int32>(INDEX_NONE));
			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FDebuggerRelationLinks, "System.Mass.Relations.Debugger.Links");

	struct FDebuggerRelationLinksSizeThenFill : FDebuggerRelationTestBase
	{
		virtual bool InstantTest() override
		{
			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, 3, Entities);
			const FMassEntityHandle Parent = Entities[0];
			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Entities[1], Parent);
			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Entities[2], Parent);
			EntityManager->FlushCommands();

			const UScriptStruct* Tag = RelationTraits->GetRelationTagType();
			const int32 Num = FMassDebugger::GetEntityRelationLinks(*EntityManager, Parent, Tag, ERelationRole::Object, {});
			AITEST_EQUAL("An empty buffer reports the length", Num, 2);

			TArray<FMassRelationRoleInstanceHandle> Links;
			Links.SetNum(Num);
			AITEST_EQUAL("The second call reports the same length", FMassDebugger::GetEntityRelationLinks(*EntityManager, Parent, Tag, ERelationRole::Object, Links), Num);
			AITEST_TRUE("The first link is filled in", Links[0].GetRoleEntityHandle(*EntityManager) == Entities[1]);
			AITEST_TRUE("The second link is filled in", Links[1].GetRoleEntityHandle(*EntityManager) == Entities[2]);
			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FDebuggerRelationLinksSizeThenFill, "System.Mass.Relations.Debugger.LinksSizeThenFill");

	struct FDebuggerRelationLinksNoSerialNumber : FDebuggerRelationTestBase
	{
		virtual bool InstantTest() override
		{
			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, 1, Entities);

			// A struct nothing has keyed or weakly referenced has no serial number. Looking it up must not give it one,
			// because a debugger calling in a stopped process can't have side effects.
			const UScriptStruct* NeverKeyed = MakeRelationType("DebuggerNeverKeyedRelation");
			const int32 ObjectIndex = GUObjectArray.ObjectToIndex(NeverKeyed);
			AITEST_EQUAL("A fresh struct has no serial number", GUObjectArray.GetSerialNumber(ObjectIndex), 0);

			FMassRelationRoleInstanceHandle Out[1];
			const int32 Num = FMassDebugger::GetEntityRelationLinks(*EntityManager, Entities[0], NeverKeyed, ERelationRole::Object, Out);
			AITEST_EQUAL("A never keyed struct returns INDEX_NONE", Num, static_cast<int32>(INDEX_NONE));
			AITEST_EQUAL("The lookup leaves the serial number unallocated", GUObjectArray.GetSerialNumber(ObjectIndex), 0);
			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FDebuggerRelationLinksNoSerialNumber, "System.Mass.Relations.Debugger.LinksNoSerialNumber");

#if UE_WITH_OBJECT_HANDLE_TRACKING
	struct FDebuggerRelationLinksNoHandleRead : FDebuggerRelationTestBase
	{
		virtual bool InstantTest() override
		{
			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, 2, Entities);
			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Entities[0], Entities[1]);
			EntityManager->FlushCommands();

			// Read callbacks can lock, which a debugger calling in a stopped process can't risk. Building an object key from a
			// pointer goes through FObjectPtr and fires them, so the lookup must not.
			const UScriptStruct* Tag = RelationTraits->GetRelationTagType();
			// The callback is process-wide, so only reads on this thread count; that also keeps the counter single-threaded.
			const uint32 TestThreadId = FPlatformTLS::GetCurrentThreadId();
			int32 NumReadCallbacks = 0;
			const UE::CoreUObject::FObjectHandleTrackingCallbackId CallbackId = UE::CoreUObject::AddObjectHandleReadCallback(
				[TestThreadId, &NumReadCallbacks](const TArrayView<const UObject* const>&)
				{
					if (FPlatformTLS::GetCurrentThreadId() == TestThreadId)
					{
						++NumReadCallbacks;
					}
				});
			FMassRelationRoleInstanceHandle Out[1];
			const int32 Num = FMassDebugger::GetEntityRelationLinks(*EntityManager, Entities[1], Tag, ERelationRole::Object, Out);
			UE::CoreUObject::RemoveObjectHandleReadCallback(CallbackId);

			AITEST_EQUAL("The parent has one link", Num, 1);
			AITEST_EQUAL("The lookup fires no object handle read callbacks", NumReadCallbacks, 0);
			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FDebuggerRelationLinksNoHandleRead, "System.Mass.Relations.Debugger.LinksNoHandleRead");
#endif // UE_WITH_OBJECT_HANDLE_TRACKING

	struct FDebuggerRelationOutTooSmall : FDebuggerRelationTestBase
	{
		virtual bool InstantTest() override
		{
			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, 2, Entities);
			const FMassEntityHandle Child = Entities[0];
			const FMassEntityHandle Parent = Entities[1];

			// RelationTraits points into the type manager's map, which registering the second type can reallocate.
			const UScriptStruct* FirstTag = RelationTraits->GetRelationTagType();
			UScriptStruct* SecondRelationType = MakeRelationType("DebuggerSecondRelation");
			const FTypeHandle SecondTypeHandle = EntityManager->GetTypeManager().RegisterType(CreateRelationTypeDescription(SecondRelationType));
			AITEST_TRUE("The second relation type registers", SecondTypeHandle.IsValid());

			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Child, Parent);
			RelationshipManagerPtr->CreateRelationInstance(SecondTypeHandle, Child, Parent);
			EntityManager->FlushCommands();

			UE::Mass::Debug::FRelationParticipation Out[1];
			const int32 Total = FMassDebugger::GetEntityRelations(*EntityManager, Child, Out);
			AITEST_EQUAL("The total counts both types", Total, 2);
			AITEST_TRUE("The buffer slot holds one of the two tags", Out[0].RelationTag == FirstTag || Out[0].RelationTag == SecondRelationType);
			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FDebuggerRelationOutTooSmall, "System.Mass.Relations.Debugger.OutSmallerThanTotal");

	struct FDebuggerRelationDestroyed : FDebuggerRelationTestBase
	{
		virtual bool InstantTest() override
		{
			TArray<FMassEntityHandle> Entities;
			EntityManager->BatchCreateEntities(IntsArchetype, 2, Entities);
			const FMassEntityHandle Child = Entities[0];
			const FMassEntityHandle Parent = Entities[1];

			RelationshipManagerPtr->CreateRelationInstance(RelationTypeHandle, Child, Parent);
			EntityManager->FlushCommands();
			RelationshipManagerPtr->DestroyRelationInstance(RelationTypeHandle, Child, Parent);
			EntityManager->FlushCommands();

			UE::Mass::Debug::FRelationParticipation Out[4];
			AITEST_EQUAL("The child has no relation types after the link is destroyed", FMassDebugger::GetEntityRelations(*EntityManager, Child, Out), 0);
			AITEST_EQUAL("The parent has no relation types after the link is destroyed", FMassDebugger::GetEntityRelations(*EntityManager, Parent, Out), 0);
			return true;
		}
	};
	IMPLEMENT_AI_INSTANT_TEST(FDebuggerRelationDestroyed, "System.Mass.Relations.Debugger.EmptyAfterDestroy");
#endif // WITH_MASSENTITY_DEBUG

}// UE::Mass::Test::Relations

UE_ENABLE_OPTIMIZATION_SHIP

#undef LOCTEXT_NAMESPACE
