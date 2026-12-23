// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// ====================================================================================================================================================================================
// Packed mesh collision - Test Suite (SceneGraph.PackedMesh.Collision)
//
// Packed mesh physics bodies: profiles, toggles, OnRep, transforms, in-place rebuilds.
// Each test builds a cube packed mesh in a game world, adds it to the scene and sweeps.
//
// Tests (59):
// +-------+-----------------------------------------------------------------------------------+---------------------------------------------------------+-------+--------------------+
// | Group | Test                                                                              | What it verifies                                        | World | Packed mesh        |
// +-------+-----------------------------------------------------------------------------------+---------------------------------------------------------+-------+--------------------+
// | 1     | Bodies.CreatesOneBodyPerInstanceAndResolvesHitsToTheComponentAndEntity            | 3 cubes, sweep -> hit resolves to component and entity  | Game  | Builder, transient |
// | 1     | Bodies.SkipsZeroScaleInstancesButKeepsTheirOrdinal                                | Zero-scale middle cube -> no body, Item ordinal kept    | Game  | Builder, transient |
// | 1     | Bodies.RigidBodyStaysInert                                                        | Packed mesh component -> GetBodySetup is null           | Game  | Builder, transient |
// | 1     | Bodies.UsesEachBatchCollisionProfile                                              | BlockAll and NoCollision batches -> only blocking hit   | Game  | Builder, transient |
// | 1     | Bodies.ReportsTheDescriptorObjectTypeOnTheOwnerAndTheBody                         | BlockAllDynamic descriptor -> owner, body WorldDynamic  | Game  | Builder, transient |
// | 1     | Bodies.CarriesThePhysicalMaterialOverrideToTheOwnerAndAHit                        | Phys material override -> on the hit and the owner      | Game  | Builder, transient |
// | 1     | Bodies.KeepsThePhysicalMaterialOverrideAliveWhileOnlyItsBodiesReferenceIt         | Descriptor drops the override, GC -> override survives  | Game  | Builder, transient |
// | 1     | Bodies.BlocksTheInteractionTraceForAnInteractableEntityWhateverItsProfileAuthored | Interactable entity, profile ignores -> trace blocked   | Game  | Builder, transient |
// | 1     | Bodies.KeepsTheAuthoredInteractionTraceResponseForAnEntityThatIsNotInteractable   | Not interactable, profile ignores -> trace passes       | Game  | Builder, transient |
// +-------+-----------------------------------------------------------------------------------+---------------------------------------------------------+-------+--------------------+
// | 2     | Toggles.CreatesNoBodiesWhenCollidableAndQueryableStartOff                         | Both flags off -> no hit; Queryable on -> hit           | Game  | Builder, transient |
// | 2     | Toggles.RemovesBodiesWhenBothFlagsTurnOff                                         | Hit, then both flags off -> no hit                      | Game  | Builder, transient |
// | 2     | Toggles.CountsItsBodiesInTheComponentResourceSize                                 | Both flags off -> resource size drops by 3 bodies       | Game  | Builder, transient |
// +-------+-----------------------------------------------------------------------------------+---------------------------------------------------------+-------+--------------------+
// | 3     | OnRep.OnRep_QueryableInternalNotifiesTheImplSoBodiesAreDestroyedAndRecreated      | Queryable OnRep off/on -> no hit, then hit, rebuilt     | Game  | Builder, transient |
// | 3     | OnRep.OnRep_CollidableInternalNotifiesTheImplSoTheBodyCollisionModeFollows        | Collidable OnRep -> body mode set in place, 0 rebuilds  | Game  | Builder, transient |
// | 3     | OnRep.OnRep_CollidableInternalNotifiesTheImplSoBodiesAreDestroyedAndRecreated     | Collidable OnRep, Queryable off -> destroy then rebuild | Game  | Builder, transient |
// +-------+-----------------------------------------------------------------------------------+---------------------------------------------------------+-------+--------------------+
// | 4     | Transform.MovingTheEntityMovesTheBodies                                           | Move entity 5000 cm -> no hit at old spot, hit at new   | Game  | Builder, transient |
// | 4     | Transform.ScalingTheEntityRescalesTheBodyShapes                                   | Scale entity x4 -> cube top and third cube move out     | Game  | Builder, transient |
// | 4     | Transform.BodiesCreatedWhileAMoveIsPendingEndUpAtTheFinalTransform                | Move away, collision on, move back, tick -> bodies at A | Game  | Builder, transient |
// | 4     | Scene.RemovesTheBodiesWhenTheEntityLeavesTheSceneAndRecreatesThemWhenItReenters   | Leave scene -> no hit, re-enter -> hit again            | Game  | Builder, transient |
// +-------+-----------------------------------------------------------------------------------+---------------------------------------------------------+-------+--------------------+
// | 5     | RebuiltInPlace.OnCollisionSettingsChangedReconcilesBodiesWhenABatchShrinksInPlace | Batch shrinks 2 -> 1 unnotified, toggle -> 1 body       | Game  | Builder, transient |
// | 5     | RebuiltInPlace.UpdateBatchBodyTransformsReconcilesBodiesWhenABatchGrowsInPlace    | Batch grows 1 -> 2 unnotified, move -> 2 bodies         | Game  | Builder, transient |
// | 5     | RebuiltInPlace.DoesNotRebuildACollisionGatedOffBatchOnAPlainTransformUpdate       | Gated-off batch, plain move -> 0 body rebuilds          | Game  | Builder, transient |
// +-------+-----------------------------------------------------------------------------------+---------------------------------------------------------+-------+--------------------+
// | 6     | MovementBase.IsInvalidWhileTheMeshIsDisabledAndValidAgainOnceReenabled            | Cached base: disable -> invalid, re-enable -> valid     | Game  | Builder, transient |
// | 6     | MovementBase.IsInvalidWhenResolvedFromAFloorHitKeptAcrossABodyRebuild             | Floor hit kept over disable+enable -> resolves no base  | Game  | Builder, transient |
// | 6     | MovementBase.IsInvalidOnceAReinitializationFreesTheImplementationOfALiveComponent | Cached base, implementation dropped -> invalid          | Game  | Builder, transient |
// | 6     | MovementBase.FreesBodyOwnersThatOutlivedTheirImplementationOnceTheComponentIsGone | Implementation dropped -> owner kept; GC -> freed       | Game  | Builder, transient |
// | 6     | MovementBase.ResolvesFromTheComponentAloneAsAClientResolvesAReplicatedBase        | Component alone, no physics object -> valid base        | Game  | Builder, transient |
// | 6     | MovementBase.ResolvesFromTheComponentAloneThroughTheFirstBatchWithBodies          | First batch bodiless -> base is the blocking batch      | Game  | Builder, transient |
// | 6     | MovementBase.ResolvesAStaticMeshComponentFromTheComponentAlone                    | Control: static mesh_component -> valid base            | Game  | Builder, transient |
// | 6     | Collection.CollectsAnInitializedComponentThatLeftTheScene                         | Left scene, never uninitialized, GC -> collected        | Game  | Builder, transient |
// | 6     | Collection.CollectsAnInitializedComponentThatNeverEnteredTheScene                 | Initialized only, GC -> collected                       | Game  | Builder, transient |
// +-------+-----------------------------------------------------------------------------------+---------------------------------------------------------+-------+--------------------+
// | 7     | Navigation.RegistersOneElementPerNavigationRelevantBatch                          | Cube + sphere batches -> 2 navigation elements          | Game  | Builder, transient |
// | 7     | Navigation.RegistersNothingForABatchWithoutCollision                              | Default + NoCollision batches -> 1 element              | Game  | Builder, transient |
// | 7     | Navigation.RegistersNothingForABatchWhoseDescriptorCannotAffectNavigation         | Descriptor bCanEverAffectNavigation off -> 1 of 2       | Game  | Builder, transient |
// | 7     | Navigation.RegistersNothingForABatchThatDoesNotBlockPawns                         | OverlapAll batch -> 1 of 2                              | Game  | Builder, transient |
// | 7     | Navigation.RegistersNothingWhileCanAffectNavigationStartsOff                      | Flag off before scene -> bodies, no element             | Game  | Builder, transient |
// | 7     | Navigation.UnregistersWhenDisabledAndRegistersAgainWhenEnabled                    | Disable -> 0, enable -> 1                               | Game  | Builder, transient |
// | 7     | Navigation.UnregistersWhenTheEntityLeavesTheSceneAndRegistersAgainWhenItReenters  | Leave scene -> 0, re-enter -> 1                         | Game  | Builder, transient |
// | 7     | Navigation.UnregistersWhenTheEntityShutsDown                                      | Shutdown -> world element count drops by 1              | Game  | Builder, transient |
// | 7     | Navigation.RebuildingInPlaceRegistersTheNewBatchesOnly                            | Rebuild 2 batches -> 1 -> 1 element                     | Game  | Builder, transient |
// | 7     | Navigation.ExportsTheBatchMeshWithAPerInstanceDelegateOverItsLiveInstances        | Shape exported once, per-instance delegate: 2 of 3      | Game  | Builder, transient |
// | 7     | Navigation.PerInstanceDelegateReturnsTheInstancesInTheAreaBox                     | Area box around x=400 -> 1 world transform              | Game  | Builder, transient |
// | 7     | Navigation.ExportsModifiersInsteadOfGeometryWithTheObstacleOverride               | Obstacle override -> no shape, per-instance areas       | Game  | Builder, transient |
// | 7     | Navigation.ExportStaysValidAfterTheBatchAndTheComponentAreGone                    | Disable, shutdown, GC -> delegates still export         | Game  | Builder, transient |
// | 7     | Navigation.TogglingCanAffectNavigationUnregistersAndRegistersTheBatch             | Flag off -> 0, on -> 1 (needs server code)              | Game  | Builder, transient |
// | 7     | Navigation.UnregistersWhenQueryableTurnsOffButNotWhenOnlyCollidableDoes           | QueryOnly -> 1, PhysicsOnly -> 0, back -> 1             | Game  | Builder, transient |
// | 7     | Navigation.StaysUnregisteredWhenQueryableReturnsWhileCanAffectNavigationIsOff     | Flag off, Queryable off then on -> 0                    | Game  | Builder, transient |
// | 7     | Navigation.AppliesACanAffectNavigationChangeMadeWhileDisabled                     | Flag edited while disabled -> applies on enable         | Game  | Builder, transient |
// | 7     | Navigation.MovingTheEntityMovesTheElement                                         | Move Y=5000 -> bounds and instances follow              | Game  | Builder, transient |
// | 7     | Navigation.ScalingTheEntityRegistersTheBatchOnceAndZeroScaleUnregistersIt         | Scale x4 -> 1 element, zero scale -> 0                  | Game  | Builder, transient |
// | 7     | Navigation.UnregistersABatchWhileItsPartCompilesAndRegistersItOnceCompiled        | Part compiles -> 0, compiled -> 1                       | Game  | Builder, transient |
// | 7     | Navigation.KeepsNoInstanceCopyForABatchThatCanNeverAffectNavigation               | Descriptor rules navigation out -> no instance copy     | Game  | Builder, transient |
// | 7     | Navigation.KeepsTheInstanceCopyWhileCanAffectNavigationIsOff                      | Flag off -> unregistered, 3 instances kept              | Game  | Builder, transient |
// +-------+-----------------------------------------------------------------------------------+---------------------------------------------------------+-------+--------------------+
// | 8     | VersePhysicsScene.RegistersEveryBodyAsAProxyItReportsContactsFor                  | 3 cubes in scene -> every body a valid Verse proxy      | Game  | Builder, transient |
// | 8     | VersePhysicsScene.RegistersTheBodiesEveryRebuildCreates                           | Rescale, collision toggle, re-enable -> still valid     | Game  | Builder, transient |
// | 8     | VersePhysicsScene.UnregistersEveryBodyBeforeReleasingIt                           | Disable -> no released proxy left registered            | Game  | Builder, transient |
// | 8     | VersePhysicsScene.LetsAVerseBodyReportTheContactsItMakesWithTheBatch              | Sphere lands on batch -> contacts pass the Verse filter | Game  | Builder, transient |
// +-------+-----------------------------------------------------------------------------------+---------------------------------------------------------+-------+--------------------+
// | 9     | EntityOverlapEvents.ReportsThePackedMeshEnteringAndLeavingAnotherEntitysOverlaps  | Cube inside then away -> pack entered, then exited      | Game  | Builder, transient |
// | 9     | EntityOverlapEvents.WarnsNoOneWhileNothingSubscribesToItsOwnOverlapEvents         | No subscriber, Queryable toggled -> no warning          | Game  | Builder, transient |
// +-------+-----------------------------------------------------------------------------------+---------------------------------------------------------+-------+--------------------+
//
// ====================================================================================================================================================================================

#include "Algo/AllOf.h"
#include "AI/Navigation/NavigationElement.h"
#include "Assets/AssetTypes.h"
#include "AI/Navigation/NavigationRelevantData.h"
#include "AI/NavigationModifier.h"
#include "AI/NavigationSystemHelpers.h"
#include "CollisionQueryParams.h"
#include "CollisionShape.h"
#include "CoreGlobals.h"
#include "Engine/CollisionProfile.h"
#include "Engine/EngineTypes.h"
#include "Engine/HitResult.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Entity.h"
#include "EntityTestUtils.h"
#include "EntityTypes.h"
#include "EventManager.h"
#include "EventsData.h"
#include "GameFramework/Character.h"
#include "Interfaces/MovementBaseInterface.h"
#include "PackedMesh.h"
#include "PackedMeshBuilder.h"
#include "PackedMeshRetiredRenderStates.h"
#include "PackedMeshTestHelpers.h"
#include "MeshEntityComponent.h"
#include "Misc/AutomationTest.h"
#include "Misc/Guid.h"
#include "Misc/OutputDevice.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Misc/ScopeExit.h"
#include "PBDRigidsSolver.h"
#include "Physics/EntityComponentChaosData.h"
#include "Physics/Experimental/PhysScene_Chaos.h"
#include "Physics/VersePhysicsScene.h"
#include "Physics/VerseRigidBody.h"
#include "PhysicalMaterials/PhysicalMaterial.h"
#include "PhysicsEngine/BodyInstance.h"
#include "PhysicsEngine/PhysicsBodyInstanceOwnerInterface.h"
#include "PhysicsProxy/SingleParticlePhysicsProxy.h"
#include "PhysicsSceneComponent.h"
#include "ProfilingDebugging/ResourceSize.h"
#include "RigidBodyComponent.h"
#include "StaticMeshCompiler.h"
#include "StaticMeshEngineData.h"
#include "String/Find.h"
#include "Templates/Function.h"
#include "Tests/EnsureScope.h"
#include "TransformEntityComponent.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/WeakObjectPtrTemplates.h"

#include <atomic>

#if WITH_EDITOR
#include "Engine/StaticMeshSourceData.h"
#include "StaticMeshEditorData.h"
#endif

#if WITH_AUTOMATION_WORKER && WITH_EDITOR

namespace FPackedMeshCollisionTests
{
	using namespace UE::PackedMeshTests;

	/** Counts the shapes a navigation element exports and keeps its per-instance transform delegate. */
	struct FRecordingGeometryExport : public FNavigableGeometryExport
	{
		int32 NumShapes = 0;
		FNavDataPerInstanceTransformDelegate PerInstanceTransforms;

		virtual void ExportChaosTriMesh(const Chaos::FTriangleMeshImplicitObject* const TriMesh, const FTransform& LocalToWorld) override
		{
			++NumShapes;
		}

		virtual void ExportChaosConvexMesh(const FKConvexElem* const Convex, const FTransform& LocalToWorld) override
		{
			++NumShapes;
		}

		virtual void ExportChaosHeightField(const Chaos::FHeightField* const Heightfield, const FTransform& LocalToWorld) override
		{
			++NumShapes;
		}

		virtual void ExportChaosHeightFieldSlice(const FNavHeightfieldSamples& PrefetchedHeightfieldSamples, const int32 NumRows, const int32 NumCols, const FTransform& LocalToWorld, const FBox& SliceBox) override
		{
			++NumShapes;
		}

		virtual void ExportRigidBodySetup(UBodySetup& BodySetup, const FTransform& LocalToWorld) override
		{
			++NumShapes;
		}

		virtual void ExportCustomMesh(const FVector* VertexBuffer, int32 NumVerts, const int32* IndexBuffer, int32 NumIndices, const FTransform& LocalToWorld) override
		{
			++NumShapes;
		}

		virtual void AddNavModifiers(const FCompositeNavModifier& Modifiers) override
		{
		}

		virtual void SetNavDataPerInstanceTransformDelegate(const FNavDataPerInstanceTransformDelegate& InDelegate) override
		{
			PerInstanceTransforms = InDelegate;
		}
	};

	/**
	 * Counts the contacts Chaos reports between one body and any of a batch's bodies, and how many of them Verse collision
	 * events would report: FVerseCollisionEventDispatcher drops a contact unless the Verse physics scene knows both of its
	 * proxies and the event data maps both of them to contacts.
	 */
	struct FBatchContactRecorder
	{
		FBatchContactRecorder(const verse::FVersePhysicsScene& InVersePhysicsScene, const IPhysicsProxyBase* InBodyProxy, TConstArrayView<const IPhysicsProxyBase*> InBatchProxies)
			: VersePhysicsScene(InVersePhysicsScene)
			, BodyProxy(InBodyProxy)
			, BatchProxies(InBatchProxies.GetData(), InBatchProxies.Num())
		{
		}

		void OnCollision(const Chaos::FCollisionEventData& CollisionEventData)
		{
			const TMap<IPhysicsProxyBase*, TArray<int32>>& ProxyToIndices = CollisionEventData.PhysicsProxyToCollisionIndices.PhysicsProxyToIndicesMap;
			for (const Chaos::FCollidingData& Contact : CollisionEventData.CollisionData.AllCollisionsArray)
			{
				const IPhysicsProxyBase* OtherProxy = Contact.Proxy1 == BodyProxy ? Contact.Proxy2 : (Contact.Proxy2 == BodyProxy ? Contact.Proxy1 : nullptr);
				if (OtherProxy == nullptr || !BatchProxies.Contains(OtherProxy))
				{
					continue;
				}

				++NumContacts;
				if (VersePhysicsScene.IsValidProxy(Contact.Proxy1) && VersePhysicsScene.IsValidProxy(Contact.Proxy2) && ProxyToIndices.Contains(Contact.Proxy1) && ProxyToIndices.Contains(Contact.Proxy2))
				{
					++NumReportableContacts;
				}
			}
		}

		const verse::FVersePhysicsScene& VersePhysicsScene;
		const IPhysicsProxyBase* BodyProxy = nullptr;
		TArray<const IPhysicsProxyBase*> BatchProxies;
		int32 NumContacts = 0;
		int32 NumReportableContacts = 0;
	};

	/** Counts, while it exists, the warnings and errors logged that contain every one of a set of substrings. */
	class FLogWarningCounter : public FOutputDevice
	{
	public:
		explicit FLogWarningCounter(TArray<FString> InRequiredSubstrings)
			: RequiredSubstrings(MoveTemp(InRequiredSubstrings))
		{
			GLog->AddOutputDevice(this);
		}

		virtual ~FLogWarningCounter() override
		{
			GLog->RemoveOutputDevice(this);
		}

		UE_NONCOPYABLE(FLogWarningCounter);

		virtual void Serialize(const TCHAR* Message, ELogVerbosity::Type Verbosity, const FName& Category) override
		{
			if (Verbosity > ELogVerbosity::Warning)
			{
				return;
			}
			const FStringView MessageView(Message);
			const bool bMatches = Algo::AllOf(RequiredSubstrings, [MessageView](const FString& Substring)
			{
				return UE::String::FindFirst(MessageView, Substring) != INDEX_NONE;
			});
			if (bMatches)
			{
				NumMatches.fetch_add(1, std::memory_order_relaxed);
			}
		}

		virtual bool CanBeUsedOnMultipleThreads() const override
		{
			return true;
		}

		int32 GetNumMatches() const
		{
			GLog->Flush();
			return NumMatches.load(std::memory_order_relaxed);
		}

	private:
		TArray<FString> RequiredSubstrings;
		std::atomic<int32> NumMatches = 0;
	};

	BEGIN_DEFINE_SPEC(FPackedMeshCollisionSpec, "SceneGraph.PackedMesh.Collision", EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)
		TUniquePtr<FEntityTestHelpers::FEntityTestContext> TestContext;
		UWorld* World = nullptr;
		FPackedMeshEntity Subject;
		TArray<TWeakObjectPtr<UPackage>> ScratchPackages;

		/**
		 * A package for a test to build a real asset into instead of the engine's single shared transient package,
		 * named uniquely so a re-run never meets a resident package from an earlier one. AfterEach's
		 * DestroyScratchPackage pass reclaims it, so the RF_Standalone asset a build marks in it does not pile up
		 * for the life of the process.
		 */
		UPackage* CreateScratchPackage(const FString& Suffix)
		{
			UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Temp/PackedMeshCollisionTests/%s_%s"), *Suffix, *FGuid::NewGuid().ToString()));
			Package->SetFlags(RF_Transient);
			ScratchPackages.Add(Package);
			return Package;
		}

		/** Three cubes at x = 0, 200, 400 sharing the descriptor ConfigureDescriptor edits, the middle one optionally at zero scale. */
		void MakeThreeCubeSubjectWith(bool bMiddleCubeZeroScale, TFunctionRef<void(FSoftISMComponentDescriptor&)> ConfigureDescriptor)
		{
			FPackedMeshBuildInput Input;
			FSoftISMComponentDescriptor Descriptor;
			ConfigureDescriptor(Descriptor);
			const int32 DescriptorIndex = Input.AddDescriptor(Descriptor);
			for (int32 CubeIndex = 0; CubeIndex < 3; ++CubeIndex)
			{
				const bool bZeroScale = bMiddleCubeZeroScale && CubeIndex == 1;
				FPackedMeshBuildInput::FInstance& Instance = Input.Instances.AddDefaulted_GetRef();
				Instance.Mesh = LoadCube();
				Instance.Transform = FTransform(FQuat::Identity, FVector(CubeIndex * 200.0, 0.0, 0.0), bZeroScale ? FVector::ZeroVector : FVector::OneVector);
				Instance.DescriptorIndex = DescriptorIndex;
			}
			Subject = MakePackedMeshEntity(*World, FPackedMeshBuilder::Build(Input, GetTransientPackage()));
			ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
		}

		/** Three cubes at x = 0, 200, 400, the middle one optionally at zero scale, with query and physics collision (see SetQueryAndPhysicsBlockAll). */
		void MakeThreeCubeSubject(bool bMiddleCubeZeroScale)
		{
			MakeThreeCubeSubjectWith(bMiddleCubeZeroScale, SetQueryAndPhysicsBlockAll);
		}

		const IPhysicsBodyInstanceOwner* ResolveOwner(const FHitResult& Hit)
		{
			return IPhysicsBodyInstanceOwner::GetPhysicsBodyInstanceOwnerFromHitResult(Hit, /*bPreferComponent=*/false);
		}

		/** Lets the subject go still initialized, as an entity that skipped its teardown is, and collects it. */
		void CollectSubjectWithoutUninitializing()
		{
			const TWeakObjectPtr<verse::mesh_component> MeshComponent = Subject.MeshComponent;
			FEntityTestHelpers::RemoveTedsEntityData(Subject.Entity);
			FEntityAutomationAccess::ReleaseWithoutUninitialize(Subject.Entity, World);
			// AfterEach's Shutdown would otherwise reach the collected entity.
			Subject = UE::PackedMeshTests::FPackedMeshEntity();
			CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS, true);
			TestFalse(TEXT("The component was collected"), MeshComponent.IsValid(/*bEvenIfPendingKill=*/true));
		}

		/** Writes a replicated field the way a network deserialize leaves it, without running its RepNotify. */
		void SetReplicatedField(TNotNull<verse::mesh_component*> MeshComponent, const FString& VerseFieldName, bool bValue)
		{
			FEntityTestHelpers::SetReplicatedLogicField(*this, MeshComponent, VerseFieldName, bValue);
		}

		/**
		 * Writes a logic field the way an authored value leaves it, without going through its setter. CanAffectNavigation's
		 * setter only exists in builds with server code, and the UEFN editor has none.
		 */
		void SetAuthoredField(TNotNull<verse::mesh_component*> MeshComponent, const FString& VerseFieldName, bool bValue)
		{
			SetReplicatedField(MeshComponent, VerseFieldName, bValue);
		}

		/** Runs a replicated field's RepNotify the way the replication layer does: through the function its property names. */
		void NotifyReplicatedField(TNotNull<verse::mesh_component*> MeshComponent, const FString& VerseFieldName)
		{
			FEntityTestHelpers::NotifyReplicatedLogicField(*this, MeshComponent, VerseFieldName);
		}

		/** Two single-cube batches with explicit descriptor bodies: x=0 uses BlockAll, x=600 uses NoCollision. */
		void MakeProfileSubject()
		{
			FPackedMeshBuildInput Input;
			FPackedMeshBuildInput::FInstance& Blocking = Input.Instances.AddDefaulted_GetRef();
			Blocking.Mesh = LoadCube();
			Blocking.Transform = FTransform(FQuat::Identity, FVector(0.0, 0.0, 0.0));
			FSoftISMComponentDescriptor BlockingDescriptor;
			BlockingDescriptor.bUseDefaultCollision = false;
			BlockingDescriptor.BodyInstance.SetCollisionProfileName(UCollisionProfile::BlockAll_ProfileName);
			Blocking.DescriptorIndex = Input.AddDescriptor(BlockingDescriptor);
			FPackedMeshBuildInput::FInstance& Ghost = Input.Instances.AddDefaulted_GetRef();
			Ghost.Mesh = LoadCube();
			Ghost.Transform = FTransform(FQuat::Identity, FVector(600.0, 0.0, 0.0));
			FSoftISMComponentDescriptor GhostDescriptor;
			GhostDescriptor.bUseDefaultCollision = false;
			GhostDescriptor.BodyInstance.SetCollisionProfileName(UCollisionProfile::NoCollision_ProfileName);
			Ghost.DescriptorIndex = Input.AddDescriptor(GhostDescriptor);
			Subject = MakePackedMeshEntity(*World, FPackedMeshBuilder::Build(Input, GetTransientPackage()));
			ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
		}

		/** One cube at the origin whose descriptor body uses a WorldDynamic profile instead of the FBodyInstance default (WorldStatic). */
		void MakeBlockAllDynamicSubject()
		{
			FPackedMeshBuildInput Input;
			FPackedMeshBuildInput::FInstance& Instance = Input.Instances.AddDefaulted_GetRef();
			Instance.Mesh = LoadCube();
			Instance.Transform = FTransform(FQuat::Identity, FVector(0.0, 0.0, 0.0));
			FSoftISMComponentDescriptor Descriptor;
			Descriptor.bUseDefaultCollision = false;
			Descriptor.BodyInstance.SetCollisionProfileName(UCollisionProfile::BlockAllDynamic_ProfileName);
			Instance.DescriptorIndex = Input.AddDescriptor(Descriptor);
			Subject = MakePackedMeshEntity(*World, FPackedMeshBuilder::Build(Input, GetTransientPackage()));
			ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
		}

		/** One blocking cube at the origin whose descriptor body carries a physical material override.
		    A fresh instance, distinct from GEngine's default physical material, so the test cannot pass by
		    coincidentally matching whatever GetSimplePhysicalMaterial would fall back to without an override. */
		UPhysicalMaterial* MakePhysMaterialOverrideSubject()
		{
			UPhysicalMaterial* OverrideMaterial = NewObject<UPhysicalMaterial>();
			FPackedMeshBuildInput Input;
			FPackedMeshBuildInput::FInstance& Instance = Input.Instances.AddDefaulted_GetRef();
			Instance.Mesh = LoadCube();
			Instance.Transform = FTransform(FQuat::Identity, FVector(0.0, 0.0, 0.0));
			FSoftISMComponentDescriptor Descriptor;
			SetQueryAndPhysicsBlockAll(Descriptor);
			Descriptor.BodyInstance.SetPhysMaterialOverride(OverrideMaterial);
			Instance.DescriptorIndex = Input.AddDescriptor(Descriptor);
			Subject = MakePackedMeshEntity(*World, FPackedMeshBuilder::Build(Input, GetTransientPackage()));
			return OverrideMaterial;
		}

		/** Three cubes at x = 0, 200, 400 whose descriptor body blocks everything but the interaction trace channel, which it ignores. */
		void MakeInteractionIgnoringSubject()
		{
			MakeThreeCubeSubjectWith(false, [](FSoftISMComponentDescriptor& Descriptor)
			{
				SetQueryAndPhysicsBlockAll(Descriptor);
				Descriptor.BodyInstance.SetResponseToChannel(ECC_GameTraceChannel1 /*FCC_Trace_Interaction*/, ECR_Ignore);
			});
		}

		/** Line trace straight down through XY on the interaction trace channel, the one the interact reticle traces on. */
		bool TraceInteractionDownAt(const FVector2D& XY, FHitResult& OutHit)
		{
			const FVector Start(XY.X, XY.Y, 500.0);
			const FVector End(XY.X, XY.Y, -500.0);
			FCollisionQueryParams Params(SCENE_QUERY_STAT(PackedMeshCollisionTests), /*bInTraceComplex=*/false);
			return World->LineTraceSingleByChannel(OutHit, Start, End, ECC_GameTraceChannel1 /*FCC_Trace_Interaction*/, Params);
		}

		/** SweepDownAt does not ask for a physical material, which the override test needs on the hit itself. */
		bool SweepDownAtWithPhysMaterial(const FVector2D& XY, FHitResult& OutHit)
		{
			const FVector Start(XY.X, XY.Y, 500.0);
			const FVector End(XY.X, XY.Y, -500.0);
			FCollisionQueryParams Params(SCENE_QUERY_STAT(PackedMeshCollisionTests), /*bInTraceComplex=*/false);
			Params.bReturnPhysicalMaterial = true;
			return World->SweepSingleByChannel(OutHit, Start, End, FQuat::Identity, ECC_WorldStatic, FCollisionShape::MakeSphere(10.f), Params);
		}

		/** One batch of NumInstances collidable cubes spaced 200 units apart along X, built in Package under Name. */
		UPackedMesh* BuildFixedPackedMesh(UPackage* Package, FName Name, int32 NumInstances)
		{
			FPackedMeshBuildInput Input;
			for (int32 Index = 0; Index < NumInstances; ++Index)
			{
				FPackedMeshBuildInput::FInstance& Instance = Input.Instances.AddDefaulted_GetRef();
				Instance.Mesh = LoadCube();
				Instance.Transform = FTransform(FQuat::Identity, FVector(Index * 200.0, 0.0, 0.0));
			}
			return FPackedMeshBuilder::Build(Input, Package, Name);
		}

		/**
		 * Gives PackedMesh the batches of a BuildFixedPackedMesh bake of NumInstances cubes without the refresh broadcast, so
		 * the asset keeps its identity while the components drawing it are not told: the state the per-batch guards exist
		 * for. The builder always broadcasts when it rebuilds in place, so the arrays are written directly.
		 */
		void ChangeBatchesWithoutNotifying(UPackedMesh& PackedMesh, int32 NumInstances)
		{
			const UPackedMesh* Rebaked = BuildFixedPackedMesh(CreateScratchPackage(TEXT("ChangeBatchesWithoutNotifying")), NAME_None, NumInstances);
			PackedMesh.Batches = Rebaked->Batches;
			PackedMesh.LocalBounds = Rebaked->LocalBounds;
		}

		/**
		 * Adds to Input the descriptor a producer bakes for a part whose mesh_component has CanAffectNavigation on, edited by
		 * ConfigureDescriptor, and returns its index. A default descriptor copies the project's static mesh component default
		 * instead, which Fortnite turns off.
		 */
		static int32 AddNavigationDescriptor(FPackedMeshBuildInput& Input, TFunctionRef<void(FSoftISMComponentDescriptor&)> ConfigureDescriptor)
		{
			FSoftISMComponentDescriptor Descriptor;
			Descriptor.bCanEverAffectNavigation = true;
			ConfigureDescriptor(Descriptor);
			return Input.AddDescriptor(Descriptor);
		}

		static int32 AddNavigationDescriptor(FPackedMeshBuildInput& Input)
		{
			return AddNavigationDescriptor(Input, [](FSoftISMComponentDescriptor&)
			{
			});
		}

		/** BlockAll's responses with query and physics collision: Fortnite redefines the BlockAll profile itself as query-only. */
		static void SetQueryAndPhysicsBlockAll(FSoftISMComponentDescriptor& Descriptor)
		{
			Descriptor.bUseDefaultCollision = false;
			Descriptor.BodyInstance.SetCollisionProfileName(UCollisionProfile::BlockAll_ProfileName);
			// Changing the mode keeps the profile's responses and makes the body a custom one.
			Descriptor.BodyInstance.SetCollisionEnabled(ECollisionEnabled::QueryAndPhysics, false);
		}

		/** Three cubes at x = 0, 200, 400, the middle one optionally at zero scale, sharing a navigation descriptor (see AddNavigationDescriptor). */
		void MakeThreeCubeNavigationSubject(bool bMiddleCubeZeroScale)
		{
			MakeThreeCubeSubjectWith(bMiddleCubeZeroScale, [](FSoftISMComponentDescriptor& Descriptor)
			{
				Descriptor.bCanEverAffectNavigation = true;
			});
		}

		/** A cube at x = 0 and a sphere at x = 600 sharing a navigation descriptor: two batches that both affect navigation. Built into Outer. */
		void MakeTwoMeshSubject(UObject* Outer)
		{
			FPackedMeshBuildInput Input;
			const int32 DescriptorIndex = AddNavigationDescriptor(Input);
			FPackedMeshBuildInput::FInstance& Cube = Input.Instances.AddDefaulted_GetRef();
			Cube.Mesh = LoadCube();
			Cube.Transform = FTransform(FQuat::Identity, FVector(0.0, 0.0, 0.0));
			Cube.DescriptorIndex = DescriptorIndex;
			FPackedMeshBuildInput::FInstance& Sphere = Input.Instances.AddDefaulted_GetRef();
			Sphere.Mesh = LoadSphere();
			Sphere.Transform = FTransform(FQuat::Identity, FVector(600.0, 0.0, 0.0));
			Sphere.DescriptorIndex = DescriptorIndex;
			Subject = MakePackedMeshEntity(*World, FPackedMeshBuilder::Build(Input, (Outer != nullptr && Outer->IsA<UPackage>()) ? Outer : GetTransientPackage()));
			ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
		}

		/** A cube at x = 0 with a navigation descriptor and, at x = 600, a cube whose navigation descriptor ConfigureDescriptor edits: two batches. */
		void MakeCustomDescriptorSubject(TFunctionRef<void(FSoftISMComponentDescriptor&)> ConfigureDescriptor)
		{
			FPackedMeshBuildInput Input;
			FPackedMeshBuildInput::FInstance& Default = Input.Instances.AddDefaulted_GetRef();
			Default.Mesh = LoadCube();
			Default.Transform = FTransform(FQuat::Identity, FVector(0.0, 0.0, 0.0));
			Default.DescriptorIndex = AddNavigationDescriptor(Input);
			FPackedMeshBuildInput::FInstance& Custom = Input.Instances.AddDefaulted_GetRef();
			Custom.Mesh = LoadCube();
			Custom.Transform = FTransform(FQuat::Identity, FVector(600.0, 0.0, 0.0));
			Custom.DescriptorIndex = AddNavigationDescriptor(Input, ConfigureDescriptor);
			Subject = MakePackedMeshEntity(*World, FPackedMeshBuilder::Build(Input, GetTransientPackage()));
			ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
		}

		/** One cube at the origin whose navigation descriptor ConfigureDescriptor edits: one batch, at index 0. */
		void MakeOneCustomCubeSubject(TFunctionRef<void(FSoftISMComponentDescriptor&)> ConfigureDescriptor)
		{
			FPackedMeshBuildInput Input;
			FPackedMeshBuildInput::FInstance& Instance = Input.Instances.AddDefaulted_GetRef();
			Instance.Mesh = LoadCube();
			Instance.Transform = FTransform(FQuat::Identity, FVector(0.0, 0.0, 0.0));
			Instance.DescriptorIndex = AddNavigationDescriptor(Input, ConfigureDescriptor);
			Subject = MakePackedMeshEntity(*World, FPackedMeshBuilder::Build(Input, GetTransientPackage()));
			ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
		}

		/** Navigation elements the world holds for the subject's component. */
		int32 CountSubjectNavigationElements()
		{
			return CountNavigationElements(*this, *World, GetPathNameSafe(Subject.MeshComponent));
		}

		/** The Verse physics scene of the subject's simulation, or nullptr. */
		verse::FVersePhysicsScene* GetSubjectVersePhysicsScene()
		{
			verse::physics_scene_component* PhysicsSceneComponent = Subject.Entity != nullptr ? verse::physics_scene_component::GetForEntity(Subject.Entity) : nullptr;
			return PhysicsSceneComponent != nullptr ? PhysicsSceneComponent->GetPhysicsScene() : nullptr;
		}

		/** The physics proxy of every body of the subject's first batch, found through the owner a sweep at the origin hits; empty when it hits nothing. */
		TArray<const IPhysicsProxyBase*> GetFirstBatchProxies()
		{
			TArray<const IPhysicsProxyBase*> Proxies;
			FHitResult Hit;
			const IPhysicsBodyInstanceOwner* Owner = SweepDownAt(*World, FVector2D(0.0, 0.0), Hit) ? ResolveOwner(Hit) : nullptr;
			if (Owner == nullptr || Subject.PackedMesh == nullptr || Subject.PackedMesh->Batches.IsEmpty())
			{
				return Proxies;
			}
			for (int32 InstanceIndex = 0; InstanceIndex < Subject.PackedMesh->Batches[0].GetNumInstances(); ++InstanceIndex)
			{
				const FBodyInstance* Body = Owner->GetBodyInstance(NAME_None, /*bGetWelded=*/true, InstanceIndex);
				if (Body != nullptr && Body->GetPhysicsActor() != nullptr)
				{
					Proxies.Add(Body->GetPhysicsActor());
				}
			}
			return Proxies;
		}

		/** A detached entity drawing the engine cube as a plain static mesh at Location. */
		FPackedMeshEntity MakeStaticCubeEntity(const FVector& Location)
		{
			FPackedMeshEntity Result;
			Result.Entity = NewObject<verse::entity>(World, NAME_None, RF_Transient);
			verse::transform_component* TransformComponent = NewObject<verse::transform_component>(Result.Entity, NAME_None, RF_Transient);
			Result.MeshComponent = NewObject<verse::mesh_component>(Result.Entity, NAME_None, RF_Transient);
			verse::mesh* MeshAsset = NewObject<verse::mesh>(Result.MeshComponent, NAME_None, RF_Transient);
			MeshAsset->SetAssetPath(TEXT("/Engine/BasicShapes/Cube.Cube"));
			Result.MeshComponent->Mesh.Init(MeshAsset, Result.MeshComponent);

			TArray<TNotNull<verse::component*>, TInlineAllocator<2>> Components;
			Components.Add(TransformComponent);
			Components.Add(Result.MeshComponent);
			Result.Entity->AddComponentsNative(Components);
			TransformComponent->SetLocalFTransform(FTransform(Location));
			return Result;
		}

		/** Whether VersePhysicsScene reports contacts for every one of Proxies, of which there must be NumExpected. */
		bool AreAllValidVerseProxies(const verse::FVersePhysicsScene& VersePhysicsScene, TConstArrayView<const IPhysicsProxyBase*> Proxies, int32 NumExpected)
		{
			return Proxies.Num() == NumExpected && Algo::AllOf(Proxies, [&VersePhysicsScene](const IPhysicsProxyBase* Proxy)
			{
				return VersePhysicsScene.IsValidProxy(Proxy);
			});
		}
	END_DEFINE_SPEC(FPackedMeshCollisionSpec)

	void FPackedMeshCollisionSpec::Define()
	{
		BeforeEach([this]()
		{
			TestContext = MakeUnique<FEntityTestHelpers::FEntityTestContext>(EWorldType::Game);
			World = TestContext->TestWorld;
			UE::SceneGraphUtil::SetIsTestingRuntimeFlow(true);
		});

		AfterEach([this]()
		{
			Shutdown(Subject, *World);
			UE::SceneGraphUtil::SetIsTestingRuntimeFlow(false);
			World = nullptr;
			TestContext.Reset();

			for (const TWeakObjectPtr<UPackage>& ScratchPackage : ScratchPackages)
			{
				DestroyScratchPackage(ScratchPackage);
			}
			ScratchPackages.Reset();
			CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS, true);
		});

		Describe("Bodies", [this]()
		{
			It("CreatesOneBodyPerInstanceAndResolvesHitsToTheComponentAndEntity", [this]()
			{
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("Sweep hits the first cube"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
				ENTITY_TEST_EQUAL(TEXT("Item is the instance index"), 0, Hit.Item);

				const IPhysicsBodyInstanceOwner* Owner = ResolveOwner(Hit);
				ENTITY_TEST_NOT_NULL(TEXT("Body owner resolves"), Owner);
				ENTITY_TEST_TRUE(TEXT("Source object is the mesh component"), Owner->GetSourceObject() == Subject.MeshComponent);
				ENTITY_TEST_TRUE(TEXT("Source object owner is the entity"), Owner->GetSourceObjectOwner() == Subject.Entity);
				ENTITY_TEST_TRUE(TEXT("Static physics"), Owner->IsStaticPhysics());
				ENTITY_TEST_EQUAL(TEXT("Three bodies"), 3, Owner->GetAllPhysicsObjects().Num());
				ENTITY_TEST_TRUE(TEXT("Scene Graph resolves the hit component"), FEntityComponentChaosData::GetEntityComponentFromHitResult(Hit) == Subject.MeshComponent);
				ENTITY_TEST_TRUE(TEXT("Scene Graph resolves the hit entity"), FEntityComponentChaosData::GetEntityFromHitResult(Hit) == Subject.Entity);
			});

			It("SkipsZeroScaleInstancesButKeepsTheirOrdinal", [this]()
			{
				MakeThreeCubeSubject(true);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("Sweep hits the third cube"), SweepDownAt(*World, FVector2D(400.0, 0.0), Hit));
				ENTITY_TEST_EQUAL(TEXT("Item keeps the original ordinal"), 2, Hit.Item);

				const IPhysicsBodyInstanceOwner* Owner = ResolveOwner(Hit);
				ENTITY_TEST_NOT_NULL(TEXT("Body owner resolves"), Owner);
				ENTITY_TEST_EQUAL(TEXT("Only two bodies exist"), 2, Owner->GetAllPhysicsObjects().Num());
				ENTITY_TEST_NULL(TEXT("Zero-scale ordinal has no body"), Owner->GetBodyInstance(NAME_None, true, 1));

				FHitResult MiddleHit;
				ENTITY_TEST_FALSE(TEXT("Nothing to hit at the zero-scale instance"), SweepDownAt(*World, FVector2D(200.0, 0.0), MiddleHit));
			});

			It("RigidBodyStaysInert", [this]()
			{
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				// The packed batch carries the collision, so the component has bodies for a spare rigid body to duplicate.
				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("Sweep hits the first cube"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
				const IPhysicsBodyInstanceOwner* Owner = ResolveOwner(Hit);
				ENTITY_TEST_NOT_NULL(TEXT("Body owner resolves"), Owner);
				ENTITY_TEST_EQUAL(TEXT("The hit body belongs to the batch of three"), 3, Owner->GetAllPhysicsObjects().Num());

				ENTITY_TEST_NULL(TEXT("Packed mesh reports no body setup to rigid_body"), Subject.MeshComponent->GetBodySetup());
				ENTITY_TEST_NULL(TEXT("The packed mesh hands out no Verse rigid body, since its physics is the batches' bodies"), Subject.MeshComponent->GetVerseRigidBody());
			});

			It("UsesEachBatchCollisionProfile", [this]()
			{
				MakeProfileSubject();
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				ENTITY_TEST_EQUAL(TEXT("Two batches for two collision profiles"), 2, Subject.PackedMesh->Batches.Num());
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("BlockAll batch is hit"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
				const IPhysicsBodyInstanceOwner* Owner = ResolveOwner(Hit);
				ENTITY_TEST_NOT_NULL(TEXT("Owner resolves"), Owner);
				ENTITY_TEST_TRUE(TEXT("Owner reports the batch profile response"), Owner->GetCollisionResponseToChannel(ECC_Pawn) == ECR_Block);
				ENTITY_TEST_EQUAL(TEXT("Only the blocking batch made bodies"), 1, Owner->GetAllPhysicsObjects().Num());

				FHitResult GhostHit;
				ENTITY_TEST_FALSE(TEXT("NoCollision batch has no bodies to hit"), SweepDownAt(*World, FVector2D(600.0, 0.0), GhostHit));
			});

			It("ReportsTheDescriptorObjectTypeOnTheOwnerAndTheBody", [this]()
			{
				MakeBlockAllDynamicSubject();
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("BlockAllDynamic batch is hit"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
				const IPhysicsBodyInstanceOwner* Owner = ResolveOwner(Hit);
				ENTITY_TEST_NOT_NULL(TEXT("Owner resolves"), Owner);
				ENTITY_TEST_TRUE(TEXT("Owner reports the descriptor object type"), Owner->GetCollisionObjectType() == ECC_WorldDynamic);

				const FBodyInstance* Body = Owner->GetBodyInstance();
				ENTITY_TEST_NOT_NULL(TEXT("Body resolves"), Body);
				ENTITY_TEST_TRUE(TEXT("Body reports the descriptor object type"), Body->GetObjectType() == ECC_WorldDynamic);
			});

			It("CarriesThePhysicalMaterialOverrideToTheOwnerAndAHit", [this]()
			{
				UPhysicalMaterial* OverrideMaterial = MakePhysMaterialOverrideSubject();
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				// A physical material created at runtime only reaches a hit once the physics scene has stepped and synced its
				// query materials, which can take several frames: a hit with no material yet waits, any other one is final.
				FHitResult Hit;
				bool bHit = SweepDownAtWithPhysMaterial(FVector2D(0.0, 0.0), Hit);
				for (int32 Frame = 0; Frame < 60 && bHit && Hit.PhysMaterial == nullptr; ++Frame)
				{
					TickWorld(*World, 1);
					bHit = SweepDownAtWithPhysMaterial(FVector2D(0.0, 0.0), Hit);
				}
				ENTITY_TEST_TRUE(TEXT("Blocking batch is hit"), bHit);
				ENTITY_TEST_TRUE(TEXT("Hit reports the override material"), Hit.PhysMaterial.Get() == OverrideMaterial);

				const IPhysicsBodyInstanceOwner* Owner = ResolveOwner(Hit);
				ENTITY_TEST_NOT_NULL(TEXT("Owner resolves"), Owner);
				ENTITY_TEST_TRUE(TEXT("Owner reports the override material"), Owner->GetPhysicsMaterialOverride() == OverrideMaterial);
			});

			It("KeepsThePhysicalMaterialOverrideAliveWhileOnlyItsBodiesReferenceIt", [this]()
			{
				const TWeakObjectPtr<UPhysicalMaterial> OverrideMaterial = MakePhysMaterialOverrideSubject();
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);
				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("The bodies exist"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));

				// The bodies copied the override from the descriptor, so once the descriptor lets go of it, only they hold it.
				Subject.PackedMesh->Batches[0].Descriptor.BodyInstance.SetPhysMaterialOverride(nullptr);
				CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS, true);
				ENTITY_TEST_TRUE(TEXT("The override survives a garbage collection while the bodies use it"), OverrideMaterial.IsValid());
			});

			It("BlocksTheInteractionTraceForAnInteractableEntityWhateverItsProfileAuthored", [this]()
			{
				MakeInteractionIgnoringSubject();
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				// Bound by the interaction game feature when it is loaded; replaced for this spec only.
				const verse::FShouldEntityBlockInteractionTrace SavedShouldBlockInteractionTrace = verse::GetShouldEntityBlockInteractionTraceDelegate();
				ON_SCOPE_EXIT
				{
					verse::GetShouldEntityBlockInteractionTraceDelegate() = SavedShouldBlockInteractionTrace;
				};
				const verse::mesh_component* InteractableComponent = Subject.MeshComponent;
				verse::GetShouldEntityBlockInteractionTraceDelegate().BindLambda([InteractableComponent](const verse::component& BodyOwner)
				{
					return &BodyOwner == InteractableComponent;
				});
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("The interaction trace stops on the packed mesh"), TraceInteractionDownAt(FVector2D(0.0, 0.0), Hit));
				const IPhysicsBodyInstanceOwner* Owner = ResolveOwner(Hit);
				ENTITY_TEST_NOT_NULL(TEXT("Owner resolves"), Owner);
				ENTITY_TEST_TRUE(TEXT("Owner reports the forced block"), Owner->GetCollisionResponseToChannel(ECC_GameTraceChannel1) == ECR_Block);
			});

			It("KeepsTheAuthoredInteractionTraceResponseForAnEntityThatIsNotInteractable", [this]()
			{
				MakeInteractionIgnoringSubject();
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				const verse::FShouldEntityBlockInteractionTrace SavedShouldBlockInteractionTrace = verse::GetShouldEntityBlockInteractionTraceDelegate();
				ON_SCOPE_EXIT
				{
					verse::GetShouldEntityBlockInteractionTraceDelegate() = SavedShouldBlockInteractionTrace;
				};
				verse::GetShouldEntityBlockInteractionTraceDelegate().BindLambda([](const verse::component&)
				{
					return false;
				});
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("The packed bodies exist"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
				FHitResult InteractionHit;
				ENTITY_TEST_FALSE(TEXT("The interaction trace passes through the packed mesh"), TraceInteractionDownAt(FVector2D(0.0, 0.0), InteractionHit));
			});
		});

		Describe("Toggles", [this]()
		{
			It("CreatesNoBodiesWhenCollidableAndQueryableStartOff", [this]()
			{
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				Subject.MeshComponent->SetCollidable(Eaccessor{}, false);
				Subject.MeshComponent->SetQueryable(Eaccessor{}, false);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				FHitResult Hit;
				ENTITY_TEST_FALSE(TEXT("No body to hit"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));

				Subject.MeshComponent->SetQueryable(Eaccessor{}, true);
				TickWorld(*World, 2);
				ENTITY_TEST_TRUE(TEXT("Bodies created when Queryable turns on"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
			});

			It("RemovesBodiesWhenBothFlagsTurnOff", [this]()
			{
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("Hit before toggling"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));

				Subject.MeshComponent->SetCollidable(Eaccessor{}, false);
				Subject.MeshComponent->SetQueryable(Eaccessor{}, false);
				TickWorld(*World, 2);
				ENTITY_TEST_FALSE(TEXT("No hit after both flags are off"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
			});

			It("CountsItsBodiesInTheComponentResourceSize", [this]()
			{
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);
				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("The bodies exist"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
				const SIZE_T SizeWithBodies = Subject.MeshComponent->GetResourceSizeBytes(EResourceSizeMode::Exclusive);

				// Both flags off destroys the bodies and keeps the batch physics states (see RemovesBodiesWhenBothFlagsTurnOff).
				Subject.MeshComponent->SetCollidable(Eaccessor{}, false);
				Subject.MeshComponent->SetQueryable(Eaccessor{}, false);
				TickWorld(*World, 2);
				ENTITY_TEST_FALSE(TEXT("The bodies are gone"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
				const SIZE_T SizeWithoutBodies = Subject.MeshComponent->GetResourceSizeBytes(EResourceSizeMode::Exclusive);

				AddInfo(FString::Printf(TEXT("Exclusive resource size: %llu bytes with three bodies, %llu without"), static_cast<uint64>(SizeWithBodies), static_cast<uint64>(SizeWithoutBodies)));
				ENTITY_TEST_TRUE(TEXT("The three bodies count toward the component's resource size"), SizeWithBodies >= SizeWithoutBodies + 3 * sizeof(FBodyInstance));
			});
		});

		Describe("OnRep", [this]()
		{
			It("OnRep_QueryableInternalNotifiesTheImplSoBodiesAreDestroyedAndRecreated", [this]()
			{
				// Collidable is pinned off for the whole spec: with Queryable also off this reaches genuine
				// NoCollision (bodies destroyed), and with Queryable on it reaches QueryOnly (bodies recreated and
				// query-visible), so a plain sweep can observe both ends of the transition. Written before AddToScene,
				// this is the initial-replication case, which already works: body creation reads the current values.
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				SetReplicatedField(Subject.MeshComponent, TEXT("CollidableInternal"), false);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("Hit while Queryable starts on"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));

				// Simulates the receiving side of replication: the backing field already holds the new value (as a
				// network deserialize would leave it) before the RepNotify runs. Writing the field directly and
				// calling the OnRep is the only way to exercise this path without going through the setter, which
				// notifies the impl on its own and so cannot exercise the RepNotify path.
				SetReplicatedField(Subject.MeshComponent, TEXT("QueryableInternal"), false);
				NotifyReplicatedField(Subject.MeshComponent, TEXT("QueryableInternal"));

				ENTITY_TEST_FALSE(TEXT("No hit once the OnRep gates both flags to no collision"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));

				UE::SceneGraph::PackedMesh::ResetNumPhysicsStateRebuildsForTest();
				SetReplicatedField(Subject.MeshComponent, TEXT("QueryableInternal"), true);
				NotifyReplicatedField(Subject.MeshComponent, TEXT("QueryableInternal"));

				ENTITY_TEST_TRUE(TEXT("Hit again once the OnRep recreates the bodies"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
				ENTITY_TEST_TRUE(TEXT("Bodies were actually rebuilt, not merely re-gated"), UE::SceneGraph::PackedMesh::GetNumPhysicsStateRebuildsForTest() > 0);
			});

			It("OnRep_CollidableInternalNotifiesTheImplSoTheBodyCollisionModeFollows", [this]()
			{
				// Queryable is pinned on for the whole spec, so the batch never reaches NoCollision: toggling
				// Collidable alone only ever moves an existing body between QueryAndPhysics and QueryOnly, which
				// CreateBodies/DestroyBodies never runs for (OnCollisionSettingsChanged calls SetCollisionEnabled on
				// the body in place instead). That in-place mode is what this spec observes.
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("Hit while both flags start on"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
				const IPhysicsBodyInstanceOwner* Owner = ResolveOwner(Hit);
				ENTITY_TEST_NOT_NULL(TEXT("Owner resolves"), Owner);
				const FBodyInstance* Body = Owner->GetBodyInstance();
				ENTITY_TEST_NOT_NULL(TEXT("Body resolves"), Body);
				ENTITY_TEST_TRUE(TEXT("Body starts as QueryAndPhysics"), Body->GetCollisionEnabled() == ECollisionEnabled::QueryAndPhysics);

				UE::SceneGraph::PackedMesh::ResetNumPhysicsStateRebuildsForTest();

				// Simulates the receiving side of replication, as above: write the backing field directly, then
				// invoke the OnRep, never the setter.
				SetReplicatedField(Subject.MeshComponent, TEXT("CollidableInternal"), false);
				NotifyReplicatedField(Subject.MeshComponent, TEXT("CollidableInternal"));

				ENTITY_TEST_TRUE(TEXT("Body becomes QueryOnly once the OnRep notifies the impl"), Body->GetCollisionEnabled() == ECollisionEnabled::QueryOnly);

				SetReplicatedField(Subject.MeshComponent, TEXT("CollidableInternal"), true);
				NotifyReplicatedField(Subject.MeshComponent, TEXT("CollidableInternal"));

				ENTITY_TEST_TRUE(TEXT("Body returns to QueryAndPhysics once the OnRep notifies the impl again"), Body->GetCollisionEnabled() == ECollisionEnabled::QueryAndPhysics);
				ENTITY_TEST_EQUAL(TEXT("The body was re-gated in place, never destroyed and recreated"), 0, UE::SceneGraph::PackedMesh::GetNumPhysicsStateRebuildsForTest());
			});

			It("OnRep_CollidableInternalNotifiesTheImplSoBodiesAreDestroyedAndRecreated", [this]()
			{
				// Queryable is pinned off for the whole spec: with Collidable also off this reaches genuine NoCollision
				// (bodies destroyed), and with Collidable on it reaches PhysicsOnly (bodies recreated). Neither mode is
				// query-visible, so unlike the Queryable spec above, a sweep cannot observe either end here: the rebuild
				// counter is the only available signal, which is enough to prove OnRep_CollidableInternal itself crosses
				// the destroy/recreate boundary, not just the in-place re-gate the spec above covers.
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				SetReplicatedField(Subject.MeshComponent, TEXT("QueryableInternal"), false);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				UE::SceneGraph::PackedMesh::ResetNumPhysicsStateRebuildsForTest();

				// Simulates the receiving side of replication, as above: write the backing field directly, then
				// invoke the OnRep, never the setter.
				SetReplicatedField(Subject.MeshComponent, TEXT("CollidableInternal"), false);
				NotifyReplicatedField(Subject.MeshComponent, TEXT("CollidableInternal"));

				ENTITY_TEST_EQUAL(TEXT("No bodies were (re)created: the OnRep only destroyed them, crossing into NoCollision"), 0, UE::SceneGraph::PackedMesh::GetNumPhysicsStateRebuildsForTest());

				SetReplicatedField(Subject.MeshComponent, TEXT("CollidableInternal"), true);
				NotifyReplicatedField(Subject.MeshComponent, TEXT("CollidableInternal"));

				ENTITY_TEST_TRUE(TEXT("Bodies were recreated once the OnRep gated Collidable back on, crossing out of NoCollision"), UE::SceneGraph::PackedMesh::GetNumPhysicsStateRebuildsForTest() > 0);
			});
		});

		Describe("Transform", [this]()
		{
			It("MovingTheEntityMovesTheBodies", [this]()
			{
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("Hit at the original location"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));

				verse::transform_component* TransformComponent = Subject.Entity->GetComponentByType<verse::transform_component>();
				TransformComponent->SetGlobalFTransform(FTransform(FQuat::Identity, FVector(0.0, 5000.0, 0.0)));
				TickWorld(*World, 2);

				ENTITY_TEST_FALSE(TEXT("No hit at the old location"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
				ENTITY_TEST_TRUE(TEXT("Hit at the new location"), SweepDownAt(*World, FVector2D(0.0, 5000.0), Hit));
			});

			It("ScalingTheEntityRescalesTheBodyShapes", [this]()
			{
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				// A basic cube is 100 cm across, so an unscaled instance at the origin is hit 50 cm up.
				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("Hit before scaling"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
				ENTITY_TEST_TRUE(TEXT("Hit at the unscaled cube top"), FMath::IsNearlyEqual(Hit.ImpactPoint.Z, 50.0, 5.0));

				verse::transform_component* TransformComponent = Subject.Entity->GetComponentByType<verse::transform_component>();
				TransformComponent->SetGlobalFTransform(FTransform(FQuat::Identity, FVector::ZeroVector, FVector(4.0)));
				TickWorld(*World, 2);

				// Teleporting the bodies alone would leave the shapes at their original size and the third cube at x = 400.
				ENTITY_TEST_TRUE(TEXT("Hit at the scaled cube top"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
				ENTITY_TEST_TRUE(TEXT("Shape scale followed the entity"), FMath::IsNearlyEqual(Hit.ImpactPoint.Z, 200.0, 5.0));
				ENTITY_TEST_FALSE(TEXT("Nothing left at the unscaled third cube"), SweepDownAt(*World, FVector2D(400.0, 0.0), Hit));
				ENTITY_TEST_TRUE(TEXT("Third cube moved out to the scaled distance"), SweepDownAt(*World, FVector2D(1600.0, 0.0), Hit));
			});

			It("BodiesCreatedWhileAMoveIsPendingEndUpAtTheFinalTransform", [this]()
			{
				// Collidable and Queryable both off gate the batch to no collision: its physics state exists, with no body.
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				Subject.MeshComponent->SetCollidable(Eaccessor{}, false);
				Subject.MeshComponent->SetQueryable(Eaccessor{}, false);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				FHitResult Hit;
				ENTITY_TEST_FALSE(TEXT("No body to hit while both flags are off"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
				ENTITY_TEST_NULL(TEXT("No batch has a body while both flags are off"), Subject.MeshComponent->ResolvePhysicsBodyInstanceOwner(Chaos::FConstPhysicsObjectHandle()));
				verse::transform_component* TransformComponent = Subject.Entity->GetComponentByType<verse::transform_component>();
				const FTransform StartTransform = TransformComponent->GetGlobalFTransform();
				ENTITY_TEST_TRUE(TEXT("The entity starts at the origin"), StartTransform.Equals(FTransform::Identity));

				// Everything up to the tick happens within one frame: a move only signals the push of the transform to the
				// bodies, which runs once in the frame's physics transform update, while turning collision on creates the
				// bodies right away. Nothing in between may run that update early, so the bodies are checked without a sweep.
				TransformComponent->SetGlobalFTransform(FTransform(FQuat::Identity, FVector(0.0, 5000.0, 0.0)));
				Subject.MeshComponent->SetCollidable(Eaccessor{}, true);
				Subject.MeshComponent->SetQueryable(Eaccessor{}, true);
				const IPhysicsBodyInstanceOwner* Owner = Subject.MeshComponent->ResolvePhysicsBodyInstanceOwner(Chaos::FConstPhysicsObjectHandle());
				ENTITY_TEST_NOT_NULL(TEXT("Turning collision on creates the bodies right away"), Owner);
				ENTITY_TEST_EQUAL(TEXT("One body per cube"), 3, Owner->GetAllPhysicsObjects().Num());
				TransformComponent->SetGlobalFTransform(StartTransform);
				TickWorld(*World, 2);

				ENTITY_TEST_TRUE(TEXT("Hit where the entity ended the frame"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
				ENTITY_TEST_FALSE(TEXT("No hit where the entity only passed during the frame"), SweepDownAt(*World, FVector2D(0.0, 5000.0), Hit));
			});
		});

		Describe("Scene", [this]()
		{
			It("RemovesTheBodiesWhenTheEntityLeavesTheSceneAndRecreatesThemWhenItReenters", [this]()
			{
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("Sweep hits the first cube while the entity is in the scene"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));

				FEntityAutomationAccess::NotifyRemovingFromScene(Subject.Entity, World);
				TickWorld(*World, 2);
				ENTITY_TEST_FALSE(TEXT("Sweep misses once the entity left the scene"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));

				// Coming back goes through a re-initialization, as in the editor. It also leaves the entity in the scene for
				// AfterEach's Shutdown, like every other spec.
				FEntityAutomationAccess::NotifyUninitialize(Subject.Entity, World);
				FEntityAutomationAccess::NotifyInitialize(Subject.Entity, World);
				FEntityAutomationAccess::NotifyAddedToScene(Subject.Entity, World);
				TickWorld(*World, 2);
				ENTITY_TEST_TRUE(TEXT("Sweep hits the first cube again once the entity re-entered the scene"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
			});
		});

		Describe("RebuiltInPlace", [this]()
		{
			It("OnCollisionSettingsChangedReconcilesBodiesWhenABatchShrinksInPlace", [this]()
			{
				UPackage* Package = CreateScratchPackage(TEXT("PM_RebuiltInPlace_Shrink"));
				const FName Name(TEXT("PM_RebuiltInPlace_Shrink"));
				Subject = MakePackedMeshEntity(*World, BuildFixedPackedMesh(Package, Name, 2));
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("Hit before the rebuild"), SweepDownAt(*World, FVector2D(200.0, 0.0), Hit));
				const IPhysicsBodyInstanceOwner* OwnerBeforeRebuild = ResolveOwner(Hit);
				ENTITY_TEST_NOT_NULL(TEXT("Owner resolves before the rebuild"), OwnerBeforeRebuild);
				ENTITY_TEST_EQUAL(TEXT("Two bodies before the rebuild"), 2, OwnerBeforeRebuild->GetAllPhysicsObjects().Num());

				// The same asset object loses the second instance the physics state was built for, and the component is not told.
				ChangeBatchesWithoutNotifying(*Subject.PackedMesh, 1);
				ENTITY_TEST_EQUAL(TEXT("The asset now holds one instance"), 1, Subject.PackedMesh->GetNumInstances());

				// Toggling Collidable reaches OnCollisionSettingsChanged, which finds GetNumInstancesBuiltFor() out of step
				// with the batch's new instance count and rebuilds the batch's bodies (DestroyBodies then CreateBodies)
				// before SetCollisionEnabled ever gets a chance to walk the stale Bodies array.
				Subject.MeshComponent->SetCollidable(Eaccessor{}, false);
				Subject.MeshComponent->SetCollidable(Eaccessor{}, true);

				FHitResult HitAfterRebuild;
				ENTITY_TEST_TRUE(TEXT("Hit at the surviving instance after the rebuild"), SweepDownAt(*World, FVector2D(0.0, 0.0), HitAfterRebuild));
				const IPhysicsBodyInstanceOwner* OwnerAfterRebuild = ResolveOwner(HitAfterRebuild);
				ENTITY_TEST_NOT_NULL(TEXT("Owner resolves after the rebuild"), OwnerAfterRebuild);
				ENTITY_TEST_EQUAL(TEXT("Body count matches the rebuilt batch's one instance"), 1, OwnerAfterRebuild->GetAllPhysicsObjects().Num());
			});

			It("UpdateBatchBodyTransformsReconcilesBodiesWhenABatchGrowsInPlace", [this]()
			{
				UPackage* Package = CreateScratchPackage(TEXT("PM_RebuiltInPlace_Grow"));
				const FName Name(TEXT("PM_RebuiltInPlace_Grow"));
				Subject = MakePackedMeshEntity(*World, BuildFixedPackedMesh(Package, Name, 1));
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("Hit before the rebuild"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));

				// The same asset object gains a second instance, and the component is not told. UpdateBatchBodyTransforms
				// finds GetNumInstancesBuiltFor() out of step with the batch's new instance count and rebuilds the batch's
				// bodies (DestroyBodies then CreateBodies) for both instances before UpdateBodyTransforms ever runs: the
				// same rebuild guard OnCollisionSettingsChanged takes above.
				ChangeBatchesWithoutNotifying(*Subject.PackedMesh, 2);
				ENTITY_TEST_EQUAL(TEXT("The asset now holds two instances"), 2, Subject.PackedMesh->GetNumInstances());

				verse::transform_component* TransformComponent = Subject.Entity->GetComponentByType<verse::transform_component>();
				TransformComponent->SetGlobalFTransform(FTransform(FQuat::Identity, FVector(0.0, 5000.0, 0.0)));
				TickWorld(*World, 2);

				ENTITY_TEST_TRUE(TEXT("Hit at the first instance's new location"), SweepDownAt(*World, FVector2D(0.0, 5000.0), Hit));
				const IPhysicsBodyInstanceOwner* Owner = ResolveOwner(Hit);
				ENTITY_TEST_NOT_NULL(TEXT("Owner resolves"), Owner);
				ENTITY_TEST_EQUAL(TEXT("Body count matches the rebuilt batch's two instances"), 2, Owner->GetAllPhysicsObjects().Num());
				ENTITY_TEST_TRUE(TEXT("Hit at the second instance's new location"), SweepDownAt(*World, FVector2D(200.0, 5000.0), Hit));
			});

			It("DoesNotRebuildACollisionGatedOffBatchOnAPlainTransformUpdate", [this]()
			{
				// Collidable and Queryable both off gates every batch's bodies to NoCollision, an entirely ordinary,
				// designed state, not a stale one: CreateBodies always early-returns for it but still records
				// NumInstancesBuiltFor unconditionally, so the per-batch guard does not misread it as stale and
				// rebuild it for no reason.
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				Subject.MeshComponent->SetCollidable(Eaccessor{}, false);
				Subject.MeshComponent->SetQueryable(Eaccessor{}, false);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				UE::SceneGraph::PackedMesh::ResetNumPhysicsStateRebuildsForTest();

				// A plain translation, no scale change: UpdateBatchBodyTransforms's own per-batch guard is the only
				// thing that could call CreateBodies here, and a batch that never went stale should not hit it.
				verse::transform_component* TransformComponent = Subject.Entity->GetComponentByType<verse::transform_component>();
				TransformComponent->SetGlobalFTransform(FTransform(FQuat::Identity, FVector(0.0, 5000.0, 0.0)));
				TickWorld(*World, 2);

				ENTITY_TEST_EQUAL(TEXT("Gated-off batch was not destroyed and recreated by a plain move"), 0, UE::SceneGraph::PackedMesh::GetNumPhysicsStateRebuildsForTest());
			});
		});

		Describe("MovementBase", [this]()
		{
			It("IsInvalidWhileTheMeshIsDisabledAndValidAgainOnceReenabled", [this]()
			{
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("Sweep hits the first cube"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));

				// What a character standing on the cube caches: a raw body owner, guarded only by weak pointers to the physics
				// object owner and to the body owner's source object. Both are the mesh component, which outlives its bodies.
				const FMovementBaseInterfaceData MovementBase = MovementBaseUtility::GetMovementBaseDataFromHitResult(&Hit);
				ENTITY_TEST_TRUE(TEXT("The batch body owner is the movement base"), MovementBase.GetBodyInstanceOwner() == ResolveOwner(Hit));
				ENTITY_TEST_TRUE(TEXT("The movement base is valid while the bodies exist"), MovementBase.IsValid());

				Subject.MeshComponent->Disable();
				ENTITY_TEST_FALSE(TEXT("No hit once the component is disabled"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
				ENTITY_TEST_FALSE(TEXT("The movement base is not valid once the bodies are gone"), MovementBase.IsValid());

				Subject.MeshComponent->Enable();
				FHitResult HitAfterReenable;
				ENTITY_TEST_TRUE(TEXT("Sweep hits the first cube again once the component is re-enabled"), SweepDownAt(*World, FVector2D(0.0, 0.0), HitAfterReenable));
				ENTITY_TEST_TRUE(TEXT("The batch keeps its body owner across the disable"), ResolveOwner(HitAfterReenable) == MovementBase.GetBodyInstanceOwner());
				ENTITY_TEST_TRUE(TEXT("The movement base is valid again on the recreated bodies"), MovementBase.IsValid());
			});

			It("IsInvalidWhenResolvedFromAFloorHitKeptAcrossABodyRebuild", [this]()
			{
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				// A character standing still keeps its floor hit across frames, and resolves its movement base from that hit
				// again on every walking tick for as long as the base it resolved before stays valid.
				FHitResult KeptHit;
				ENTITY_TEST_TRUE(TEXT("Sweep hits the first cube"), SweepDownAt(*World, FVector2D(0.0, 0.0), KeptHit));
				ENTITY_TEST_TRUE(TEXT("The kept hit resolves to a valid movement base while its body exists"), MovementBaseUtility::GetMovementBaseDataFromHitResult(&KeptHit).IsValid());
				const IPhysicsBodyInstanceOwner* Owner = ResolveOwner(KeptHit);
				ENTITY_TEST_NOT_NULL(TEXT("Body owner resolves"), Owner);

				// Disabling and enabling within one frame destroys the batch's bodies and creates new ones under the same owner,
				// so a base resolved before stays valid. The frames after it let the asynchronous physics steps free the physics
				// objects of the old bodies.
				Subject.MeshComponent->Disable();
				Subject.MeshComponent->Enable();
				TickWorld(*World, 8);

				FHitResult HitAfterRebuild;
				ENTITY_TEST_TRUE(TEXT("Sweep hits the first cube on the recreated bodies"), SweepDownAt(*World, FVector2D(0.0, 0.0), HitAfterRebuild));
				ENTITY_TEST_TRUE(TEXT("The batch keeps its body owner across the rebuild"), ResolveOwner(HitAfterRebuild) == Owner);
				ENTITY_TEST_FALSE(TEXT("The kept hit's physics object belongs to none of the recreated bodies"), Owner->GetAllPhysicsObjects().Contains(KeptHit.PhysicsObject));

				const FMovementBaseInterfaceData BaseFromKeptHit = MovementBaseUtility::GetMovementBaseDataFromHitResult(&KeptHit);
				const bool bBaseIsOnALivePhysicsObject = BaseFromKeptHit.IsValid() && BaseFromKeptHit.GetBodyInstanceOwner()->GetAllPhysicsObjects().Contains(KeptHit.PhysicsObject);
				ENTITY_TEST_TRUE(TEXT("A floor hit kept across a body rebuild resolves to no movement base rather than to one on a freed physics object"), !BaseFromKeptHit.IsValid() || bBaseIsOnALivePhysicsObject);
			});

			It("ResolvesFromTheComponentAloneAsAClientResolvesAReplicatedBase", [this]()
			{
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				verse::transform_component* TransformComponent = Subject.Entity->GetComponentByType<verse::transform_component>();
				TransformComponent->SetGlobalFTransform(FTransform(FQuat::Identity, FVector(0.0, 5000.0, 0.0)));
				TickWorld(*World, 2);

				// A replicated base names only the component, so a simulated proxy resolves it with no physics object, and skips
				// its movement while that base does not resolve.
				const FMovementBaseInterfaceData MovementBase = MovementBaseUtility::GetMovementBaseDataFromPhysicsOwner(Subject.MeshComponent);
				ENTITY_TEST_TRUE(TEXT("The component alone resolves to a valid movement base"), MovementBase.IsValid());
				ENTITY_TEST_TRUE(TEXT("The base follows the component transform"), MovementBase.GetBodyInstanceOwner()->GetPhysicsOwnerTransform().Equals(Subject.MeshComponent->GetTransform()));

				Subject.MeshComponent->Disable();
				ENTITY_TEST_FALSE(TEXT("Nothing resolves once the component is disabled"), MovementBaseUtility::GetMovementBaseDataFromPhysicsOwner(Subject.MeshComponent).IsValid());
				// Without p.MovementBase.VerifyPhysicsActorForMovementBaseIsValidChecks, a returned owner with no body is a valid base.
				ENTITY_TEST_NULL(TEXT("No owner answers for the component once no batch has a body"), Subject.MeshComponent->ResolvePhysicsBodyInstanceOwner(Chaos::FConstPhysicsObjectHandle()));
			});

			It("ResolvesFromTheComponentAloneThroughTheFirstBatchWithBodies", [this]()
			{
				FPackedMeshBuildInput Input;
				FSoftISMComponentDescriptor NoCollisionDescriptor(Input.DescriptorTable[0]);
				NoCollisionDescriptor.bUseDefaultCollision = false;
				NoCollisionDescriptor.BodyInstance.SetCollisionProfileName(UCollisionProfile::NoCollision_ProfileName);
				FSoftISMComponentDescriptor BlockingDescriptor(Input.DescriptorTable[0]);
				SetQueryAndPhysicsBlockAll(BlockingDescriptor);
				FPackedMeshBuildInput::FInstance& Bodiless = Input.Instances.AddDefaulted_GetRef();
				Bodiless.Mesh = LoadCube();
				Bodiless.DescriptorIndex = Input.AddDescriptor(NoCollisionDescriptor);
				// A different mesh, so the bodiless cube batch sorts first: batches are ordered by mesh before anything else.
				FPackedMeshBuildInput::FInstance& Blocking = Input.Instances.AddDefaulted_GetRef();
				Blocking.Mesh = LoadSphere();
				Blocking.Transform = FTransform(FQuat::Identity, FVector(600.0, 0.0, 0.0));
				Blocking.DescriptorIndex = Input.AddDescriptor(BlockingDescriptor);
				Subject = MakePackedMeshEntity(*World, FPackedMeshBuilder::Build(Input, GetTransientPackage()));
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				ENTITY_TEST_EQUAL(TEXT("Two batches"), 2, Subject.PackedMesh->Batches.Num());
				ENTITY_TEST_EQUAL(TEXT("The first batch has no collision"), ECollisionEnabled::NoCollision, Subject.PackedMesh->Batches[0].Descriptor.BodyInstance.GetCollisionEnabled());
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("Sweep hits the blocking cube"), SweepDownAt(*World, FVector2D(600.0, 0.0), Hit));
				const FMovementBaseInterfaceData MovementBase = MovementBaseUtility::GetMovementBaseDataFromPhysicsOwner(Subject.MeshComponent);
				ENTITY_TEST_TRUE(TEXT("The component alone resolves to a valid movement base"), MovementBase.IsValid());
				ENTITY_TEST_TRUE(TEXT("The base is the owner of the batch with bodies"), MovementBase.GetBodyInstanceOwner() == ResolveOwner(Hit));
			});

			It("ResolvesAStaticMeshComponentFromTheComponentAlone", [this]()
			{
				// Control for the two specs above: a static mesh_component answers with its rigid body, which is in the physics scene.
				verse::entity* Entity = NewObject<verse::entity>(World, NAME_None, RF_Transient);
				verse::transform_component* TransformComponent = NewObject<verse::transform_component>(Entity, NAME_None, RF_Transient);
				verse::mesh_component* MeshComponent = NewObject<verse::mesh_component>(Entity, NAME_None, RF_Transient);
				verse::mesh* MeshAsset = NewObject<verse::mesh>(MeshComponent, NAME_None, RF_Transient);
				MeshAsset->SetAssetPath(LoadCube()->GetPathName());
				MeshComponent->Mesh.Init(MeshAsset, MeshComponent);
				TArray<TNotNull<verse::component*>, TInlineAllocator<2>> Components;
				Components.Add(TransformComponent);
				Components.Add(MeshComponent);
				Entity->AddComponentsNative(Components);
				FEntityAutomationAccess::NotifyInitialize(Entity, World);
				FEntityAutomationAccess::NotifyAddedToScene(Entity, World);
				ON_SCOPE_EXIT
				{
					FEntityAutomationAccess::Shutdown(Entity, World);
				};
				TickWorld(*World, 2);

				ENTITY_TEST_TRUE(TEXT("The component alone resolves to a valid movement base"), MovementBaseUtility::GetMovementBaseDataFromPhysicsOwner(MeshComponent).IsValid());
			});

			It("IsInvalidOnceAReinitializationFreesTheImplementationOfALiveComponent", [this]()
			{
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("Sweep hits the first cube"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
				const FMovementBaseInterfaceData MovementBase = MovementBaseUtility::GetMovementBaseDataFromHitResult(&Hit);
				ENTITY_TEST_TRUE(TEXT("The movement base is valid while the bodies exist"), MovementBase.IsValid());

				// A re-initialization that resolves another asset class, or none, frees the implementation that owned the bodies
				// while the component, the only object the movement base checks before calling into its body owner, lives on.
				FEntityAutomationAccess::NotifyRemovingFromScene(Subject.Entity, World);
				FEntityAutomationAccess::NotifyUninitialize(Subject.Entity, World);
				Subject.MeshComponent->SetWantsImplementation(false);
				FEntityAutomationAccess::NotifyInitialize(Subject.Entity, World);
				FEntityAutomationAccess::NotifyAddedToScene(Subject.Entity, World);
				ENTITY_TEST_EQUAL(TEXT("The re-initialization freed the implementation"), 0, CountPrimitives(*Subject.MeshComponent));

				ENTITY_TEST_FALSE(TEXT("The movement base is not valid once the implementation that owned its bodies is gone"), MovementBase.IsValid());
			});

			It("FreesBodyOwnersThatOutlivedTheirImplementationOnceTheComponentIsGone", [this]()
			{
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);
				const int32 NumRetiredBefore = UE::SceneGraph::PackedMesh::GetNumRetiredBodyInstanceOwnersForTest();

				FEntityAutomationAccess::NotifyRemovingFromScene(Subject.Entity, World);
				FEntityAutomationAccess::NotifyUninitialize(Subject.Entity, World);
				Subject.MeshComponent->SetWantsImplementation(false);
				FEntityAutomationAccess::NotifyInitialize(Subject.Entity, World);
				ENTITY_TEST_EQUAL(TEXT("The body owner of the single batch outlives the freed implementation"), NumRetiredBefore + 1, UE::SceneGraph::PackedMesh::GetNumRetiredBodyInstanceOwnersForTest());

				const TWeakObjectPtr<verse::mesh_component> MeshComponent = Subject.MeshComponent;
				Shutdown(Subject, *World);
				CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS, true);
				ENTITY_TEST_FALSE(TEXT("The component was collected"), MeshComponent.IsValid(/*bEvenIfPendingKill=*/true));
				ENTITY_TEST_EQUAL(TEXT("The body owner is freed once its component is gone"), NumRetiredBefore, UE::SceneGraph::PackedMesh::GetNumRetiredBodyInstanceOwnersForTest());
			});
		});

		Describe("Collection", [this]()
		{
			It("CollectsAnInitializedComponentThatLeftTheScene", [this]()
			{
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);
				ENTITY_TEST_TRUE(TEXT("The implementation holds its batches"), CountPrimitives(*Subject.MeshComponent) > 0);
				const int32 NumRetiredBefore = UE::SceneGraph::PackedMesh::GetNumRetiredBodyInstanceOwnersForTest();

				FEntityAutomationAccess::NotifyRemovingFromScene(Subject.Entity, World);
				CollectSubjectWithoutUninitializing();
				ENTITY_TEST_EQUAL(TEXT("No body owner outlives a component destroyed with its implementation"), NumRetiredBefore, UE::SceneGraph::PackedMesh::GetNumRetiredBodyInstanceOwnersForTest());
			});

			It("CollectsAnInitializedComponentThatNeverEnteredTheScene", [this]()
			{
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				FEntityAutomationAccess::NotifyInitialize(Subject.Entity, World);
				TickWorld(*World, 2);
				ENTITY_TEST_TRUE(TEXT("The implementation holds its batches"), CountPrimitives(*Subject.MeshComponent) > 0);

				CollectSubjectWithoutUninitializing();
			});
		});

		Describe("Navigation", [this]()
		{
			It("RegistersOneElementPerNavigationRelevantBatch", [this]()
			{
				MakeTwoMeshSubject(World);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				ENTITY_TEST_EQUAL(TEXT("Two batches"), 2, Subject.PackedMesh->Batches.Num());
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				ENTITY_TEST_EQUAL(TEXT("One navigation element per batch"), 2, CountSubjectNavigationElements());
			});

			It("RegistersNothingForABatchWithoutCollision", [this]()
			{
				MakeCustomDescriptorSubject([](FSoftISMComponentDescriptor& Descriptor)
				{
					Descriptor.bUseDefaultCollision = false;
					Descriptor.BodyInstance.SetCollisionProfileName(UCollisionProfile::NoCollision_ProfileName);
				});
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				ENTITY_TEST_EQUAL(TEXT("Two batches"), 2, Subject.PackedMesh->Batches.Num());
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				ENTITY_TEST_EQUAL(TEXT("Only the blocking batch affects navigation"), 1, CountSubjectNavigationElements());
			});

			It("RegistersNothingForABatchWhoseDescriptorCannotAffectNavigation", [this]()
			{
				MakeCustomDescriptorSubject([](FSoftISMComponentDescriptor& Descriptor)
				{
					Descriptor.bCanEverAffectNavigation = false;
				});
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				ENTITY_TEST_EQUAL(TEXT("Two batches"), 2, Subject.PackedMesh->Batches.Num());
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				ENTITY_TEST_EQUAL(TEXT("Only the default batch affects navigation"), 1, CountSubjectNavigationElements());
			});

			It("RegistersNothingForABatchThatDoesNotBlockPawns", [this]()
			{
				MakeCustomDescriptorSubject([](FSoftISMComponentDescriptor& Descriptor)
				{
					Descriptor.bUseDefaultCollision = false;
					Descriptor.BodyInstance.SetCollisionProfileName(UCollisionProfile::OverlapAll_ProfileName);
				});
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				ENTITY_TEST_EQUAL(TEXT("Two batches"), 2, Subject.PackedMesh->Batches.Num());
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				ENTITY_TEST_EQUAL(TEXT("Only the blocking batch affects navigation"), 1, CountSubjectNavigationElements());
			});

			It("RegistersNothingWhileCanAffectNavigationStartsOff", [this]()
			{
				MakeThreeCubeNavigationSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				SetAuthoredField(Subject.MeshComponent, TEXT("CanAffectNavigationInternal"), false);
				ENTITY_TEST_FALSE(TEXT("CanAffectNavigation starts off"), Subject.MeshComponent->CanAffectNavigation());
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("The bodies exist"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
				ENTITY_TEST_EQUAL(TEXT("No navigation element"), 0, CountSubjectNavigationElements());
			});

			It("UnregistersWhenDisabledAndRegistersAgainWhenEnabled", [this]()
			{
				MakeThreeCubeNavigationSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);
				ENTITY_TEST_EQUAL(TEXT("Registered while enabled"), 1, CountSubjectNavigationElements());

				Subject.MeshComponent->Disable();
				ENTITY_TEST_EQUAL(TEXT("Unregistered once disabled"), 0, CountSubjectNavigationElements());

				Subject.MeshComponent->Enable();
				ENTITY_TEST_EQUAL(TEXT("Registered again once re-enabled"), 1, CountSubjectNavigationElements());
			});

			It("UnregistersWhenTheEntityLeavesTheSceneAndRegistersAgainWhenItReenters", [this]()
			{
				MakeThreeCubeNavigationSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);
				ENTITY_TEST_EQUAL(TEXT("Registered while in the scene"), 1, CountSubjectNavigationElements());

				FEntityAutomationAccess::NotifyRemovingFromScene(Subject.Entity, World);
				TickWorld(*World, 2);
				ENTITY_TEST_EQUAL(TEXT("Unregistered once out of the scene"), 0, CountSubjectNavigationElements());

				// Coming back goes through a re-initialization, as in the editor, and leaves the entity in the scene for AfterEach.
				FEntityAutomationAccess::NotifyUninitialize(Subject.Entity, World);
				FEntityAutomationAccess::NotifyInitialize(Subject.Entity, World);
				FEntityAutomationAccess::NotifyAddedToScene(Subject.Entity, World);
				TickWorld(*World, 2);
				ENTITY_TEST_EQUAL(TEXT("Registered again once back in the scene"), 1, CountSubjectNavigationElements());
			});

			It("UnregistersWhenTheEntityShutsDown", [this]()
			{
				MakeThreeCubeNavigationSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);
				const int32 NumWorldElementsWhileRegistered = CountNavigationElements(*this, *World, FString());
				ENTITY_TEST_EQUAL(TEXT("Registered before the shutdown"), 1, CountSubjectNavigationElements());

				// Counted over the whole world: a leaked element would no longer resolve its owner's path once the component is gone.
				Shutdown(Subject, *World);
				ENTITY_TEST_EQUAL(TEXT("The shutdown removed the element"), NumWorldElementsWhileRegistered - 1, CountNavigationElements(*this, *World, FString()));
			});

			It("RebuildingInPlaceRegistersTheNewBatchesOnly", [this]()
			{
				MakeTwoMeshSubject(CreateScratchPackage(TEXT("PM_Navigation_Rebuild")));
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);
				ENTITY_TEST_EQUAL(TEXT("Two elements before the rebuild"), 2, CountSubjectNavigationElements());

				FPackedMeshBuildInput OneMeshInput;
				FPackedMeshBuildInput::FInstance& Instance = OneMeshInput.Instances.AddDefaulted_GetRef();
				Instance.Mesh = LoadCube();
				Instance.Transform = FTransform::Identity;
				Instance.DescriptorIndex = AddNavigationDescriptor(OneMeshInput);
				ENTITY_TEST_TRUE(TEXT("The rebuild succeeds"), FPackedMeshBuilder::RebuildInPlace(OneMeshInput, *Subject.PackedMesh));
				TickWorld(*World, 2);

				ENTITY_TEST_EQUAL(TEXT("One batch after the rebuild"), 1, Subject.PackedMesh->Batches.Num());
				ENTITY_TEST_EQUAL(TEXT("Only the remaining batch is registered"), 1, CountSubjectNavigationElements());
			});

			It("ExportsTheBatchMeshWithAPerInstanceDelegateOverItsLiveInstances", [this]()
			{
				MakeThreeCubeNavigationSubject(true);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				const TSharedPtr<FNavigationElement> Element = UE::SceneGraph::PackedMesh::MakeBatchNavigationElementForTest(*Subject.MeshComponent, 0);
				ENTITY_TEST_TRUE(TEXT("The batch has a navigation element"), Element.IsValid());

				FRecordingGeometryExport Recording;
				bool bExportDefaultGeometry = true;
				ENTITY_TEST_TRUE(TEXT("The geometry export runs"), Element->CustomGeometryExportDelegate.ExecuteIfBound(*Element, Recording, bExportDefaultGeometry));
				ENTITY_TEST_FALSE(TEXT("The default body setup export is skipped"), bExportDefaultGeometry);
				ENTITY_TEST_TRUE(TEXT("The batch mesh shape is exported"), Recording.NumShapes > 0);
				ENTITY_TEST_TRUE(TEXT("The per-instance delegate is set"), Recording.PerInstanceTransforms.IsBound());

				TArray<FTransform> InstanceTransforms;
				Recording.PerInstanceTransforms.Execute(FBox(FVector(-1.0e6), FVector(1.0e6)), InstanceTransforms);
				ENTITY_TEST_EQUAL(TEXT("The zero-scale instance is left out"), 2, InstanceTransforms.Num());
			});

			It("PerInstanceDelegateReturnsTheInstancesInTheAreaBox", [this]()
			{
				MakeThreeCubeNavigationSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				const TSharedPtr<FNavigationElement> Element = UE::SceneGraph::PackedMesh::MakeBatchNavigationElementForTest(*Subject.MeshComponent, 0);
				ENTITY_TEST_TRUE(TEXT("The batch has a navigation element"), Element.IsValid());

				FRecordingGeometryExport Recording;
				bool bExportDefaultGeometry = true;
				Element->CustomGeometryExportDelegate.ExecuteIfBound(*Element, Recording, bExportDefaultGeometry);

				TArray<FTransform> InstanceTransforms;
				ENTITY_TEST_TRUE(TEXT("The per-instance delegate runs"), Recording.PerInstanceTransforms.ExecuteIfBound(FBox(FVector(390.0, -10.0, -10.0), FVector(410.0, 10.0, 10.0)), InstanceTransforms));
				ENTITY_TEST_EQUAL(TEXT("Only the third cube overlaps the area box"), 1, InstanceTransforms.Num());
				ENTITY_TEST_TRUE(TEXT("It is returned at its world location"), InstanceTransforms[0].GetLocation().Equals(FVector(400.0, 0.0, 0.0), 0.1));
			});

			It("ExportsModifiersInsteadOfGeometryWithTheObstacleOverride", [this]()
			{
				MakeOneCustomCubeSubject([](FSoftISMComponentDescriptor& Descriptor)
				{
					Descriptor.bOverrideNavigationExport = true;
					Descriptor.bForceNavigationObstacle = true;
				});
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				ENTITY_TEST_NOT_NULL(TEXT("The cube has navigation collision"), LoadCube()->GetPartial<FStaticMeshEngineData>().GetNavCollision());
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				const TSharedPtr<FNavigationElement> Element = UE::SceneGraph::PackedMesh::MakeBatchNavigationElementForTest(*Subject.MeshComponent, 0);
				ENTITY_TEST_TRUE(TEXT("The batch has a navigation element"), Element.IsValid());

				FRecordingGeometryExport Recording;
				bool bExportDefaultGeometry = true;
				Element->CustomGeometryExportDelegate.ExecuteIfBound(*Element, Recording, bExportDefaultGeometry);
				ENTITY_TEST_EQUAL(TEXT("An obstacle exports no geometry"), 0, Recording.NumShapes);
				ENTITY_TEST_FALSE(TEXT("Nor the default geometry"), bExportDefaultGeometry);

				FNavigationRelevantData Data(Element.ToSharedRef());
				ENTITY_TEST_TRUE(TEXT("The navigation data export runs"), Element->NavigationDataExportDelegate.ExecuteIfBound(*Element, Data));
				ENTITY_TEST_TRUE(TEXT("The obstacle is exported as per-instance modifiers"), Data.Modifiers.IsPerInstanceModifier());
				ENTITY_TEST_FALSE(TEXT("With at least one area"), Data.Modifiers.GetAreas().IsEmpty());
				ENTITY_TEST_TRUE(TEXT("Placed by the per-instance delegate"), Data.NavDataPerInstanceTransformDelegate.IsBound());
			});

			It("ExportStaysValidAfterTheBatchAndTheComponentAreGone", [this]()
			{
				MakeThreeCubeNavigationSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				const TSharedPtr<FNavigationElement> Element = UE::SceneGraph::PackedMesh::MakeBatchNavigationElementForTest(*Subject.MeshComponent, 0);
				ENTITY_TEST_TRUE(TEXT("The batch has a navigation element"), Element.IsValid());

				// Disabling destroys the batch's physics and navigation state while the component lives on: an element the
				// navigation generator still holds must not depend on that state.
				Subject.MeshComponent->Disable();
				ENTITY_TEST_EQUAL(TEXT("Nothing registered once disabled"), 0, CountSubjectNavigationElements());

				FRecordingGeometryExport Recording;
				bool bExportDefaultGeometry = true;
				ENTITY_TEST_TRUE(TEXT("The geometry export still runs"), Element->CustomGeometryExportDelegate.ExecuteIfBound(*Element, Recording, bExportDefaultGeometry));
				ENTITY_TEST_TRUE(TEXT("It still exports the batch shape"), Recording.NumShapes > 0);

				// The per-instance delegate is bound to nothing but the snapshot, so it keeps working once the component is gone.
				Shutdown(Subject, *World);
				CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS, true);
				TArray<FTransform> InstanceTransforms;
				ENTITY_TEST_TRUE(TEXT("The per-instance delegate still runs"), Recording.PerInstanceTransforms.ExecuteIfBound(FBox(FVector(-1.0e6), FVector(1.0e6)), InstanceTransforms));
				ENTITY_TEST_EQUAL(TEXT("It still returns the three instances"), 3, InstanceTransforms.Num());
			});

			It("TogglingCanAffectNavigationUnregistersAndRegistersTheBatch", [this]()
			{
#if WITH_SERVER_CODE
				MakeThreeCubeNavigationSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);
				ENTITY_TEST_EQUAL(TEXT("Registered while CanAffectNavigation is on"), 1, CountSubjectNavigationElements());

				UE::SceneGraph::PackedMesh::ResetNumPhysicsStateRebuildsForTest();
				Subject.MeshComponent->SetCanAffectNavigation(Eaccessor{}, false);
				TickWorld(*World, 1);
				ENTITY_TEST_EQUAL(TEXT("Unregistered once it turns off"), 0, CountSubjectNavigationElements());

				Subject.MeshComponent->SetCanAffectNavigation(Eaccessor{}, true);
				TickWorld(*World, 1);
				ENTITY_TEST_EQUAL(TEXT("Registered again once it turns back on"), 1, CountSubjectNavigationElements());
				ENTITY_TEST_EQUAL(TEXT("The bodies were left alone"), 0, UE::SceneGraph::PackedMesh::GetNumPhysicsStateRebuildsForTest());
#else
				AddInfo(TEXT("Skipped: CanAffectNavigation only changes at runtime in builds with server code"));
#endif // WITH_SERVER_CODE
			});

			It("UnregistersWhenQueryableTurnsOffButNotWhenOnlyCollidableDoes", [this]()
			{
				// Query and physics, so turning Queryable off keeps physics-only bodies: the re-gate in place, not a body rebuild.
				MakeOneCustomCubeSubject(SetQueryAndPhysicsBlockAll);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				UE::SceneGraph::PackedMesh::ResetNumPhysicsStateRebuildsForTest();
				Subject.MeshComponent->SetCollidable(Eaccessor{}, false);
				TickWorld(*World, 1);
				ENTITY_TEST_EQUAL(TEXT("Query-only collision still affects navigation"), 1, CountSubjectNavigationElements());

				Subject.MeshComponent->SetCollidable(Eaccessor{}, true);
				Subject.MeshComponent->SetQueryable(Eaccessor{}, false);
				TickWorld(*World, 1);
				ENTITY_TEST_EQUAL(TEXT("Physics-only collision does not"), 0, CountSubjectNavigationElements());

				Subject.MeshComponent->SetQueryable(Eaccessor{}, true);
				TickWorld(*World, 1);
				ENTITY_TEST_EQUAL(TEXT("Registered again once Queryable is back"), 1, CountSubjectNavigationElements());
				ENTITY_TEST_EQUAL(TEXT("The bodies were re-gated in place, never rebuilt"), 0, UE::SceneGraph::PackedMesh::GetNumPhysicsStateRebuildsForTest());
			});

			It("StaysUnregisteredWhenQueryableReturnsWhileCanAffectNavigationIsOff", [this]()
			{
				MakeOneCustomCubeSubject(SetQueryAndPhysicsBlockAll);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				SetAuthoredField(Subject.MeshComponent, TEXT("CanAffectNavigationInternal"), false);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				Subject.MeshComponent->SetQueryable(Eaccessor{}, false);
				TickWorld(*World, 1);
				Subject.MeshComponent->SetQueryable(Eaccessor{}, true);
				TickWorld(*World, 1);

				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("Queryable is back on the bodies"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
				ENTITY_TEST_EQUAL(TEXT("Still nothing registered"), 0, CountSubjectNavigationElements());
			});

			It("AppliesACanAffectNavigationChangeMadeWhileDisabled", [this]()
			{
				MakeThreeCubeNavigationSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				Subject.MeshComponent->Disable();
				SetAuthoredField(Subject.MeshComponent, TEXT("CanAffectNavigationInternal"), false);
				Subject.MeshComponent->Enable();
				TickWorld(*World, 1);
				ENTITY_TEST_EQUAL(TEXT("Re-enabled with CanAffectNavigation off: nothing registered"), 0, CountSubjectNavigationElements());

				Subject.MeshComponent->Disable();
				SetAuthoredField(Subject.MeshComponent, TEXT("CanAffectNavigationInternal"), true);
				Subject.MeshComponent->Enable();
				TickWorld(*World, 1);
				ENTITY_TEST_EQUAL(TEXT("Re-enabled with CanAffectNavigation on: registered"), 1, CountSubjectNavigationElements());
			});

			It("MovingTheEntityMovesTheElement", [this]()
			{
				MakeThreeCubeNavigationSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				verse::transform_component* TransformComponent = Subject.Entity->GetComponentByType<verse::transform_component>();
				TransformComponent->SetGlobalFTransform(FTransform(FQuat::Identity, FVector(0.0, 5000.0, 0.0)));
				TickWorld(*World, 2);

				ENTITY_TEST_EQUAL(TEXT("Still one element after the move"), 1, CountSubjectNavigationElements());
				// The repository's copy is what the navigation octree is rebuilt from, when it is created after the move.
				const FBox RegisteredBounds = FindNavigationElementBounds(*this, *World, GetPathNameSafe(Subject.MeshComponent), 0);
				ENTITY_TEST_TRUE(TEXT("The repository's element followed the entity"), RegisteredBounds.IsValid && FMath::IsNearlyEqual(RegisteredBounds.GetCenter().Y, 5000.0, 1.0));
				const TSharedPtr<FNavigationElement> Element = UE::SceneGraph::PackedMesh::MakeBatchNavigationElementForTest(*Subject.MeshComponent, 0);
				ENTITY_TEST_TRUE(TEXT("The batch has a navigation element"), Element.IsValid());
				ENTITY_TEST_TRUE(TEXT("The element bounds followed the entity"), FMath::IsNearlyEqual(Element->GetBounds().GetCenter().Y, 5000.0, 1.0));

				FRecordingGeometryExport Recording;
				bool bExportDefaultGeometry = true;
				Element->CustomGeometryExportDelegate.ExecuteIfBound(*Element, Recording, bExportDefaultGeometry);
				TArray<FTransform> InstanceTransforms;
				Recording.PerInstanceTransforms.ExecuteIfBound(FBox(FVector(390.0, 4990.0, -10.0), FVector(410.0, 5010.0, 10.0)), InstanceTransforms);
				ENTITY_TEST_EQUAL(TEXT("The third cube is found at its new location"), 1, InstanceTransforms.Num());
				ENTITY_TEST_TRUE(TEXT("At its new world location"), InstanceTransforms[0].GetLocation().Equals(FVector(400.0, 5000.0, 0.0), 0.1));
			});

			It("ScalingTheEntityRegistersTheBatchOnceAndZeroScaleUnregistersIt", [this]()
			{
				MakeThreeCubeNavigationSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				// A scale change rebuilds the bodies, and the navigation with them: DestroyBodies resets it first, so the
				// repository never sees the batch's handle registered twice (it would ensure).
				verse::transform_component* TransformComponent = Subject.Entity->GetComponentByType<verse::transform_component>();
				TransformComponent->SetGlobalFTransform(FTransform(FQuat::Identity, FVector::ZeroVector, FVector(4.0)));
				TickWorld(*World, 2);
				ENTITY_TEST_EQUAL(TEXT("Registered once after the scale change"), 1, CountSubjectNavigationElements());

				TransformComponent->SetGlobalFTransform(FTransform(FQuat::Identity, FVector::ZeroVector, FVector::ZeroVector));
				TickWorld(*World, 2);
				ENTITY_TEST_EQUAL(TEXT("Nothing registered at zero scale"), 0, CountSubjectNavigationElements());
			});

			It("UnregistersABatchWhileItsPartCompilesAndRegistersItOnceCompiled", [this]()
			{
				// Watching the part compile needs static mesh compilation to be asynchronous, whatever the editor settings say.
				FEntityTestHelpers::FScopedAsyncStaticMeshCompilation AsyncCompilation;
				if (!AsyncCompilation.IsActive())
				{
					AddInfo(TEXT("Skipped: static mesh compilation cannot run asynchronously here"));
					return;
				}

				UStaticMesh* Part = DuplicateObject<UStaticMesh>(LoadCube(), World, TEXT("SM_NavigationCompilingCube"));
				Part->SetFlags(RF_Transient);
				FinishBuild(Part);
				FPackedMeshBuildInput Input;
				FPackedMeshBuildInput::FInstance& Instance = Input.Instances.AddDefaulted_GetRef();
				Instance.Mesh = Part;
				Instance.Transform = FTransform::Identity;
				Instance.DescriptorIndex = AddNavigationDescriptor(Input);
				Subject = MakePackedMeshEntity(*World, FPackedMeshBuilder::Build(Input, GetTransientPackage()));
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);
				ENTITY_TEST_EQUAL(TEXT("Registered while the part is built"), 1, CountSubjectNavigationElements());

				// A compiling part's properties are locked and only the game thread may wait for them, so the navigation
				// generator must not export the batch from a worker until the compile lands.
				Part->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings.BuildScale3D = FVector(1.5, 1.5, 1.5);
				Part->PostEditChange();
				ENTITY_TEST_TRUE(TEXT("The part is compiling"), Part->IsCompiling());
				ENTITY_TEST_EQUAL(TEXT("Unregistered while the part compiles"), 0, CountSubjectNavigationElements());

				FStaticMeshCompilingManager::Get().FinishCompilation({ Part });
				TickWorld(*World, 2);
				ENTITY_TEST_EQUAL(TEXT("Registered again once the part compiled"), 1, CountSubjectNavigationElements());
			});

			It("KeepsNoInstanceCopyForABatchThatCanNeverAffectNavigation", [this]()
			{
				MakeOneCustomCubeSubject([](FSoftISMComponentDescriptor& Descriptor)
				{
					Descriptor.bCanEverAffectNavigation = false;
				});
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("The batch has bodies"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
				ENTITY_TEST_EQUAL(TEXT("No instance copy is kept"), 0, UE::SceneGraph::PackedMesh::GetNumBatchNavigationInstancesForTest(*Subject.MeshComponent, 0));
			});

			It("KeepsTheInstanceCopyWhileCanAffectNavigationIsOff", [this]()
			{
				MakeThreeCubeNavigationSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				SetAuthoredField(Subject.MeshComponent, TEXT("CanAffectNavigationInternal"), false);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				// CanAffectNavigation can turn on at runtime, and no body rebuild would copy the instances then.
				ENTITY_TEST_EQUAL(TEXT("Nothing registered"), 0, CountSubjectNavigationElements());
				ENTITY_TEST_EQUAL(TEXT("The instances are kept for when it turns on"), 3, UE::SceneGraph::PackedMesh::GetNumBatchNavigationInstancesForTest(*Subject.MeshComponent, 0));
			});
		});

		Describe("VersePhysicsScene", [this]()
		{
			It("RegistersEveryBodyAsAProxyItReportsContactsFor", [this]()
			{
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				const verse::FVersePhysicsScene* VersePhysicsScene = GetSubjectVersePhysicsScene();
				ENTITY_TEST_NOT_NULL(TEXT("The simulation has a Verse physics scene"), VersePhysicsScene);
				ENTITY_TEST_TRUE(TEXT("Every body of the batch is a valid Verse proxy"), AreAllValidVerseProxies(*VersePhysicsScene, GetFirstBatchProxies(), 3));
			});

			It("RegistersTheBodiesEveryRebuildCreates", [this]()
			{
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);
				const verse::FVersePhysicsScene* VersePhysicsScene = GetSubjectVersePhysicsScene();
				ENTITY_TEST_NOT_NULL(TEXT("The simulation has a Verse physics scene"), VersePhysicsScene);

				// A scale change recreates every body.
				verse::transform_component* TransformComponent = Subject.Entity->GetComponentByType<verse::transform_component>();
				TransformComponent->SetGlobalFTransform(FTransform(FQuat::Identity, FVector::ZeroVector, FVector(2.0)));
				TickWorld(*World, 2);
				ENTITY_TEST_TRUE(TEXT("The bodies a scale change recreates are valid Verse proxies"), AreAllValidVerseProxies(*VersePhysicsScene, GetFirstBatchProxies(), 3));

				// Losing both collision flags destroys the bodies, and regaining one creates them again.
				Subject.MeshComponent->SetCollidable(Eaccessor{}, false);
				Subject.MeshComponent->SetQueryable(Eaccessor{}, false);
				TickWorld(*World, 2);
				Subject.MeshComponent->SetQueryable(Eaccessor{}, true);
				TickWorld(*World, 2);
				ENTITY_TEST_TRUE(TEXT("The bodies a collision toggle recreates are valid Verse proxies"), AreAllValidVerseProxies(*VersePhysicsScene, GetFirstBatchProxies(), 3));

				Subject.MeshComponent->Disable();
				Subject.MeshComponent->Enable();
				TickWorld(*World, 2);
				ENTITY_TEST_TRUE(TEXT("The bodies enabling the component recreates are valid Verse proxies"), AreAllValidVerseProxies(*VersePhysicsScene, GetFirstBatchProxies(), 3));
			});

			It("UnregistersEveryBodyBeforeReleasingIt", [this]()
			{
#if DO_ENSURE
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);
				verse::FVersePhysicsScene* VersePhysicsScene = GetSubjectVersePhysicsScene();
				ENTITY_TEST_NOT_NULL(TEXT("The simulation has a Verse physics scene"), VersePhysicsScene);
				const TArray<const IPhysicsProxyBase*> ReleasedProxies = GetFirstBatchProxies();
				ENTITY_TEST_EQUAL(TEXT("Three bodies"), 3, ReleasedProxies.Num());

				// RegisterProxy ensures on a proxy the scene still holds, and only stores the pointer, so registering a proxy again
				// tells whether the scene still holds it. The ensure fires once per process, so it is re-armed before each count.
				TFunction<bool(const FEnsureHandlerArgs&)> IsDuplicateRegistration = [](const FEnsureHandlerArgs& Args)
				{
					return Args.Message != nullptr && FCString::Strstr(Args.Message, TEXT("RegisterProxy: duplicate call")) != nullptr;
				};
				{
					ResetEnsureState();
					FEnsureScope DuplicateRegistrations(IsDuplicateRegistration);
					// The proxy stays registered: adding it again to the set changes nothing.
					VersePhysicsScene->RegisterProxy(ReleasedProxies[0]);
					ENTITY_TEST_EQUAL(TEXT("Registering a live body again is reported"), DuplicateRegistrations.GetCount(), 1);
				}

				Subject.MeshComponent->Disable();

				// A released proxy reads as invalid whether or not the scene still holds it, since it is marked deleted, and a
				// stale entry is what IsValidProxy later dereferences once the proxy is freed.
				ResetEnsureState();
				FEnsureScope DuplicateRegistrations(IsDuplicateRegistration);
				for (const IPhysicsProxyBase* Proxy : ReleasedProxies)
				{
					VersePhysicsScene->RegisterProxy(Proxy);
					VersePhysicsScene->UnregisterProxy(Proxy);
				}
				ENTITY_TEST_EQUAL(TEXT("No released body was still registered"), DuplicateRegistrations.GetCount(), 0);
#else
				AddInfo(TEXT("Skipped: ensures are compiled out, so a duplicate registration cannot be observed"));
#endif // DO_ENSURE
			});

			It("LetsAVerseBodyReportTheContactsItMakesWithTheBatch", [this]()
			{
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 2);
				verse::FVersePhysicsScene* VersePhysicsScene = GetSubjectVersePhysicsScene();
				ENTITY_TEST_NOT_NULL(TEXT("The simulation has a Verse physics scene"), VersePhysicsScene);
				const TArray<const IPhysicsProxyBase*> BatchProxies = GetFirstBatchProxies();
				ENTITY_TEST_EQUAL(TEXT("Three bodies"), 3, BatchProxies.Num());

				// Stands in for a Verse body: simulated, asking for contact notifies, and registered with the Verse physics scene
				// the way FVerseRigidBody registers its own.
				FBodyInstance FallingBody;
				FallingBody.SetCollisionProfileName(UCollisionProfile::BlockAll_ProfileName);
				FallingBody.SetCollisionEnabled(ECollisionEnabled::QueryAndPhysics, /*bUpdatePhysicsFilterData=*/false);
				FallingBody.SetInstanceNotifyRBCollision(true);
				FallingBody.bSimulatePhysics = true;
				FallingBody.InitBody(LoadSphere()->GetPartial<FStaticMeshEngineData>().GetBodySetup(), FTransform(FVector(0.0, 0.0, 300.0)), nullptr, World->GetPhysicsScene(), FInitBodySpawnParams(/*bStaticPhysics=*/false, /*bPhysicsTypeDeterminesSimulation=*/false));
				const IPhysicsProxyBase* FallingProxy = FallingBody.GetPhysicsActor();
				ENTITY_TEST_NOT_NULL(TEXT("The falling body was created"), FallingProxy);
				VersePhysicsScene->RegisterProxy(FallingProxy);

				FBatchContactRecorder Recorder(*VersePhysicsScene, FallingProxy, BatchProxies);
				Chaos::FEventManager* EventManager = World->GetPhysicsScene()->GetSolver()->GetEventManager();
				EventManager->RegisterHandler<Chaos::FCollisionEventData>(Chaos::EEventType::Collision, &Recorder, &FBatchContactRecorder::OnCollision);
				ON_SCOPE_EXIT
				{
					EventManager->UnregisterHandler(Chaos::EEventType::Collision, &Recorder);
					VersePhysicsScene->UnregisterProxy(FallingProxy);
					FallingBody.TermBody();
				};

				for (int32 Frame = 0; Frame < 120 && Recorder.NumContacts == 0; ++Frame)
				{
					TickWorld(*World, 1);
				}
				ENTITY_TEST_LARGER_THAN(TEXT("The sphere lands on the batch"), Recorder.NumContacts, 0);
				ENTITY_TEST_EQUAL(TEXT("Every contact passes the filter Verse collision events apply"), Recorder.NumContacts, Recorder.NumReportableContacts);
			});
		});

		Describe("EntityOverlapEvents", [this]()
		{
			It("ReportsThePackedMeshEnteringAndLeavingAnotherEntitysOverlaps", [this]()
			{
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				FPackedMeshEntity Visitor = MakeStaticCubeEntity(FVector::ZeroVector);
				AddToScene(Visitor, *World);
				ON_SCOPE_EXIT
				{
					Shutdown(Visitor, *World);
				};
				TickWorld(*World, 2);

				// The step mesh_component::FindOverlaps runs every frame for a subscriber of the visitor's EntityEnteredEvent
				// and EntityExitedEvent, recording the entities instead of signaling the events.
				TArray<verse::entity*> EnteredEntities;
				TArray<verse::entity*> ExitedEntities;
				const verse::FEntityHitFunctor RecordEntered = [&EnteredEntities](verse::entity* EnteredEntity)
				{
					EnteredEntities.Add(EnteredEntity);
				};
				const verse::FEntityHitFunctor RecordExited = [&ExitedEntities](verse::entity* ExitedEntity)
				{
					ExitedEntities.Add(ExitedEntity);
				};

				Visitor.MeshComponent->GetRigidBody()->GenerateOverlapEvents(Visitor.MeshComponent->GetTransform(), RecordEntered, RecordExited, {}, {});
				ENTITY_TEST_TRUE(TEXT("The packed mesh enters the overlaps of the cube inside it"), EnteredEntities.Contains(Subject.Entity));
				ENTITY_TEST_FALSE(TEXT("Nothing has left yet"), ExitedEntities.Contains(Subject.Entity));

				verse::transform_component* VisitorTransform = Visitor.Entity->GetComponentByType<verse::transform_component>();
				VisitorTransform->SetGlobalFTransform(FTransform(FVector(0.0, 2000.0, 0.0)));
				TickWorld(*World, 2);
				EnteredEntities.Reset();

				Visitor.MeshComponent->GetRigidBody()->GenerateOverlapEvents(Visitor.MeshComponent->GetTransform(), RecordEntered, RecordExited, {}, {});
				ENTITY_TEST_TRUE(TEXT("The packed mesh leaves the overlaps of the cube once it moved away"), ExitedEntities.Contains(Subject.Entity));
				ENTITY_TEST_FALSE(TEXT("The packed mesh does not enter again"), EnteredEntities.Contains(Subject.Entity));
			});

			It("WarnsNoOneWhileNothingSubscribesToItsOwnOverlapEvents", [this]()
			{
				MakeThreeCubeSubject(false);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				// Matched on the packed mesh's path, which stays put, unlike the component's: adding the entity re-outers it.
				const FLogWarningCounter OverlapWarnings({ GetPathNameSafe(Subject.PackedMesh), TEXT("EntityEnteredEvent") });
				AddToScene(Subject, *World);
				TickWorld(*World, 2);

				// A Queryable change sets the overlap events up again, as a subscription change does.
				Subject.MeshComponent->SetQueryable(Eaccessor{}, false);
				Subject.MeshComponent->SetQueryable(Eaccessor{}, true);
				TickWorld(*World, 1);
				ENTITY_TEST_EQUAL(TEXT("No warning about the overlap events without a subscriber"), 0, OverlapWarnings.GetNumMatches());
			});
		});
	}
}

#endif // WITH_AUTOMATION_WORKER && WITH_EDITOR
