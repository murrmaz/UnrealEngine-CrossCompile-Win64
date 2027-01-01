// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "MetaHumanSkeletalMeshEditTool.h"
#include "MetaHumanSkeletalMeshEditToolConfig.h"
#include "SkeletalMeshTool/SkeletalMeshToolInternal.h"
#include "SkeletalMeshEditToolTestUtils.h"

#include "DNA.h"
#include "DNAReader.h"
#include "DNAUtils.h"
#include "Animation/AnimInstance.h"
#include "Animation/ReferenceSkeletonModifier.h"
#include "Engine/SkeletalMesh.h"
#include "MetaHumanRigEvaluatedState.h"
#include "Misc/FileHelper.h"
#include "ReferenceSkeleton.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "SkeletalMeshEngineData.h"
#include "SkelMeshDNAUtils.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"


BEGIN_DEFINE_SPEC(FMetaHumanSkeletalMeshEditToolSpec,
	"MetaHuman.TechTools.SkeletalMeshEditTool",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

	using FFaceState = FMetaHumanCharacterIdentity::FState;
	using FBodyState = FMetaHumanCharacterBodyIdentity::FState;
	using FRecorder = UE::MetaHuman::SkelMeshToolTest::FDelegateRecorder;
	using EEvent = FRecorder::EEvent;

	// Set by the data-driven wrapper's BeforeEach. Null means the required MetaHuman content (or the
	// pristine mesh build) is unavailable, which that BeforeEach has already reported as an error.
	// Rows early-return on null.
	const UMetaHumanSkeletalMeshEditTool::FIdentityModels* SharedModels = nullptr;
	const UE::MetaHuman::SkelMeshToolTest::FPristineMeshes* PristineMeshes = nullptr;

	// Untouched channels must match byte-for-byte. Edits are driven a full centimeter, so anything
	// under a millimeter is solver noise. Restores re-evaluate the same state and get a small epsilon.
	static constexpr float UntouchedTolerance = 0.0f;
	static constexpr float ChangedTolerance = 1.0e-3f;
	static constexpr float RestoredTolerance = 1.0e-4f;

	/** Creates target references. The fixture's strong pointers keep meshes alive during garbage collection. */
	static FMetaHumanSkelMeshToolMeshTargets MakeTargetSet(const UE::MetaHuman::SkelMeshToolTest::FWorkingMeshFixture& InMeshes)
	{
		FMetaHumanSkelMeshToolMeshTargets TargetSet;
		TargetSet.FaceMesh = InMeshes.FaceMesh.Get();
		TargetSet.BodyMesh = InMeshes.BodyMesh.Get();
		TargetSet.FaceDnaMap = InMeshes.FaceDnaMap;
		TargetSet.BodyDnaMap = InMeshes.BodyDnaMap;
		return TargetSet;
	}

	/**
	 * Initialized tool with attached targets and clean committed state; fixture strong pointers retain meshes until
	 * Release/destruction.
	 */
	struct FToolFixture
	{
		TStrongObjectPtr<UMetaHumanSkeletalMeshEditTool> Tool;
		FMetaHumanSkelMeshToolMeshTargets TargetSet;
		UE::MetaHuman::SkelMeshToolTest::FWorkingMeshFixture Meshes;

		bool IsUsable() const { return Tool.IsValid() && Meshes.HasFace() && Meshes.HasBody(); }

		void ClearTargets()
		{
			TargetSet.FaceMesh = nullptr;
			TargetSet.BodyMesh = nullptr;
			TargetSet.FaceDnaMap.Reset();
			TargetSet.BodyDnaMap.Reset();
			// Attach the empty set to detach targets; clearing the host container alone leaves the tool's weak references unchanged.
			Tool->SetMeshTargets(TargetSet);
		}

		void Release()
		{
			TargetSet = FMetaHumanSkelMeshToolMeshTargets();
			Meshes.Release();
			Tool.Reset();
		}
	};

	/** Builds the fixture. Reports through AddError and returns an unusable fixture on any failure. */
	FToolFixture PrepareToolFixture()
	{
		namespace SkelMeshToolTest = UE::MetaHuman::SkelMeshToolTest;

		FToolFixture Fixture;

		Fixture.Meshes = SkelMeshToolTest::MakeWorkingMeshes(/*bInFace*/ true, /*bInBody*/ true);
		if (!Fixture.Meshes.HasFace() || !Fixture.Meshes.HasBody())
		{
			AddError(TEXT("Failed to build the working mesh fixture"));
			return Fixture;
		}

		const TSharedPtr<FFaceState> FaceState = SkelMeshToolTest::RequireArchetypeFaceState(*this);
		const TSharedPtr<FBodyState> BodyState = SkelMeshToolTest::RequireArchetypeBodyState(*this);
		if (!FaceState.IsValid() || !BodyState.IsValid())
		{
			Fixture.Release();
			return Fixture;
		}

		Fixture.Tool = TStrongObjectPtr<UMetaHumanSkeletalMeshEditTool>(NewObject<UMetaHumanSkeletalMeshEditTool>(GetTransientPackage()));

		const UMetaHumanSkeletalMeshEditToolConfig* Config = SkelMeshToolTest::GetSharedTestIdentityConfig();
		UMetaHumanSkeletalMeshEditTool::FEditState Seed;
		if (!Config || !SkelMeshToolTest::MakeArchetypeEditState(Seed))
		{
			AddError(TEXT("Failed to build the real identity-model fixture initialization state"));
			Fixture.Release();
			return Fixture;
		}
		UMetaHumanSkeletalMeshEditTool::FInitParams InitParams{ .Config = Config, .InitialState = Seed };
		if (!Fixture.Tool->Initialize(InitParams))
		{
			AddError(TEXT("Failed to initialize the fixture tool with real identity models"));
			Fixture.Release();
			return Fixture;
		}

		// The tool is initialized for real identity models; this fixture supplies its own working meshes as write targets.
		if (!Fixture.Tool->IsBodyModelValid())
		{
			AddError(TEXT("PREMISE: real identity-model initialization did not provide a body model"));
			Fixture.Release();
			return Fixture;
		}

		Fixture.TargetSet = MakeTargetSet(Fixture.Meshes);
		Fixture.Tool->SetMeshTargets(Fixture.TargetSet);

		// Apply the face state before the body state: the body apply currently runs face-from-body,
		// which needs a valid face state in place.
		Fixture.Tool->ApplyFaceState(FaceState.ToSharedRef());

		TArray<FTransform> UnusedBones;
		Fixture.Tool->ApplyBodyState(*BodyState, UMetaHumanSkeletalMeshEditTool::EBodyMeshUpdateMode::Full, /*bInEvaluateBodyPose*/ false, UnusedBones);

		// Commit so the baseline is clean: committed == live, dirty flags cleared.
		Fixture.Tool->Commit();

		return Fixture;
	}

	/**
	 * A tool built through the real Initialize path from the archetype edit state. Seed holds the
	 * edit state Initialize consumed; the created meshes are rooted on the fixture.
	 */
	struct FInitializedToolFixture
	{
		TStrongObjectPtr<UMetaHumanSkeletalMeshEditTool> Tool;
		FMetaHumanSkelMeshToolMeshTargets TargetSet;
		TStrongObjectPtr<USkeletalMesh> FaceMesh;
		TStrongObjectPtr<USkeletalMesh> BodyMesh;
		UMetaHumanSkeletalMeshEditTool::FEditState Seed;

		bool IsUsable() const { return Tool.IsValid() && FaceMesh.IsValid() && BodyMesh.IsValid(); }

		void Release()
		{
			TargetSet = FMetaHumanSkelMeshToolMeshTargets();
			FaceMesh.Reset();
			BodyMesh.Reset();
			Tool.Reset();
		}
	};

	/**
	 * Builds the fixture through the real Initialize path, driven by the shared test identity config
	 * (parametric by default; the fixed-body config when the body mesh must be prebuilt rather than
	 * state-driven). Reports through AddError and returns an unusable fixture on any failure.
	 */
	FInitializedToolFixture PrepareInitializedTool(bool bInBodyMeshDrivenByState = true)
	{
		namespace SkelMeshToolTest = UE::MetaHuman::SkelMeshToolTest;

		FInitializedToolFixture Fixture;

		const UMetaHumanSkeletalMeshEditToolConfig* Config = bInBodyMeshDrivenByState
			? SkelMeshToolTest::GetSharedTestIdentityConfig()
			: SkelMeshToolTest::GetSharedFixedBodyTestIdentityConfig();
		if (!Config)
		{
			AddError(TEXT("Failed to build the shared test identity config"));
			return Fixture;
		}

		if (!SkelMeshToolTest::MakeArchetypeEditState(Fixture.Seed))
		{
			AddError(TEXT("Failed to build the archetype edit state"));
			return Fixture;
		}

		Fixture.Tool = TStrongObjectPtr<UMetaHumanSkeletalMeshEditTool>(NewObject<UMetaHumanSkeletalMeshEditTool>(GetTransientPackage()));

		UMetaHumanSkeletalMeshEditTool::FInitParams InitParams{
			.Config = Config,
		};
		InitParams.InitialState = Fixture.Seed;

		// Rebuilding on an uninitialized tool only adds the tool's own guard errors on top of this one.
		if (!Fixture.Tool->Initialize(InitParams))
		{
			AddError(TEXT("Initialize failed"));
			Fixture.Release();
			return Fixture;
		}

		const FMetaHumanSkelMeshToolMeshTargets GeneratedTargets = Fixture.Tool->RebuildTargetsAndAttach();
		Fixture.TargetSet = GeneratedTargets;
		const FMetaHumanSkelMeshToolMeshTargets CreatedMeshes = Fixture.Tool->GetAttachedTargets();
		if (!CreatedMeshes.FaceMesh || !CreatedMeshes.BodyMesh)
		{
			AddError(TEXT("Initialize failed to create the working meshes"));
			Fixture.Release();
			return Fixture;
		}

		Fixture.FaceMesh = TStrongObjectPtr<USkeletalMesh>(CreatedMeshes.FaceMesh);
		Fixture.BodyMesh = TStrongObjectPtr<USkeletalMesh>(CreatedMeshes.BodyMesh);
		return Fixture;
	}

	/** Copy authored inputs, not the shared fixture's lazy solver cache, for failure injection. */
	static TStrongObjectPtr<UMetaHumanSkeletalMeshEditToolConfig> MakeIsolatedIdentityConfig(const UMetaHumanSkeletalMeshEditToolConfig& InSource)
	{
		// Preserve the owning mount and raw paths so the plugin content prefix is applied only once.
		TStrongObjectPtr<UMetaHumanSkeletalMeshEditToolConfig> Config(NewObject<UMetaHumanSkeletalMeshEditToolConfig>(InSource.GetOutermost(), NAME_None, RF_Transient));
		Config->FaceIdentityModel = InSource.FaceIdentityModel;
		Config->FaceArchetypeDna = InSource.FaceArchetypeDna;
		Config->CombinedBodyDna = InSource.CombinedBodyDna;
		Config->HeadOrientation = InSource.HeadOrientation;
		Config->HeadFitPartMeshIndices = InSource.HeadFitPartMeshIndices;
		Config->FaceArchetypeMesh = InSource.FaceArchetypeMesh;
		Config->BodyMode = InSource.BodyMode;
		Config->BodyIdentityModelDir = InSource.BodyIdentityModelDir;
		Config->LegacyBodiesDir = InSource.LegacyBodiesDir;
		Config->BodyArchetypeDna = InSource.BodyArchetypeDna;
		Config->BodyArchetypeMesh = InSource.BodyArchetypeMesh;
		Config->BodyMeshSet = InSource.BodyMeshSet;
		Config->DefaultBodyMesh = InSource.DefaultBodyMesh;
		return Config;
	}

	/** Compare all committed fields, including the deliberately empty fixed-body placeholder. */
	static TArray<uint8> SerializeEditState(UMetaHumanSkeletalMeshEditTool::FEditState InState)
	{
		TArray<uint8> Bytes;
		FMemoryWriter Writer(Bytes);
		InState.Serialize(Writer);
		return Bytes;
	}

	// Shared edits.

	/** Drags face gizmo 0 by +1cm in X through the public edit call. Errors and returns false when the
	 *  tool exposes no gizmos. */
	bool DriveFaceGizmoEdit(TNotNull<UMetaHumanSkeletalMeshEditTool*> InTool)
	{
		const TArray<FVector3f> Gizmos = InTool->GetFaceGizmos();
		if (Gizmos.IsEmpty())
		{
			AddError(TEXT("The tool reported no face gizmos"));
			return false;
		}

		InTool->SetFaceGizmoPosition(InTool->GetFaceState(), 0, Gizmos[0] + FVector3f(1.0f, 0.0f, 0.0f), /*bInSymmetric*/ false, /*bInEnforceBounds*/ false);
		return true;
	}

	/** Drives the first body constraint to the top of its range through the public edit call. Errors
	 *  and returns false when the model exposes no constraints. */
	bool DriveBodyConstraintEdit(TNotNull<UMetaHumanSkeletalMeshEditTool*> InTool)
	{
		TArray<FMetaHumanCharacterBodyConstraint> Constraints = InTool->GetBodyConstraints(/*bInScaleWithHeight*/ false);
		if (Constraints.IsEmpty())
		{
			AddError(TEXT("The tool reported no body constraints"));
			return false;
		}

		Constraints[0].bIsActive = true;
		Constraints[0].TargetMeasurement = Constraints[0].MaxMeasurement;
		InTool->SetBodyConstraints(Constraints);
		return true;
	}

	// Delegate-sequence assertion.

	static const TCHAR* DescribeEvent(EEvent InEvent)
	{
		switch (InEvent)
		{
		case EEvent::FaceStateChanged:  return TEXT("FaceStateChanged");
		case EEvent::BodyStateChanged:  return TEXT("BodyStateChanged");
		case EEvent::FaceMeshUpdated:   return TEXT("FaceMeshUpdated");
		case EEvent::BodyMeshUpdated:   return TEXT("BodyMeshUpdated");
		case EEvent::Committed:         return TEXT("Committed");
		default:                        return TEXT("Unknown");
		}
	}

	static FString DescribeEvents(TConstArrayView<EEvent> InEvents)
	{
		FString Result;
		for (EEvent Event : InEvents)
		{
			if (!Result.IsEmpty())
			{
				Result += TEXT(", ");
			}
			Result += DescribeEvent(Event);
		}
		return Result.IsEmpty() ? TEXT("(none)") : Result;
	}

	/** Asserts the recorder saw exactly the expected sequence: order and counts, nothing extra. */
	void TestEventSequence(const FString& InWhat, const FRecorder& InRecorder, std::initializer_list<EEvent> InExpected)
	{
		const TArray<EEvent> Expected(InExpected);
		const TArray<EEvent>& Actual = InRecorder.GetEvents();

		const bool bMatches = (Actual == Expected);
		TestTrue(FString::Printf(TEXT("%s (expected [%s], got [%s])"), *InWhat, *DescribeEvents(Expected), *DescribeEvents(Actual)), bMatches);
	}

END_DEFINE_SPEC(FMetaHumanSkeletalMeshEditToolSpec)

void FMetaHumanSkeletalMeshEditToolSpec::Define()
{
	// Function-scope using directive
	using namespace UE::MetaHuman;

	// Tests of plain structs and uninitialized tools; no content required.
	Describe("Smoke tests without content", [this]()
	{
		It("Default construction", [this]()
		{
			// State queries need initialization. Check only delegates, committed state, and settings here.
			UMetaHumanSkeletalMeshEditTool* Tool = NewObject<UMetaHumanSkeletalMeshEditTool>(GetTransientPackage());
			TestNotNull(TEXT("NewObject creates a tool"), Tool);
			if (!Tool)
			{
				return;
			}

			TestFalse(TEXT("OnFaceStateChanged starts unbound"), Tool->OnFaceStateChanged.IsBound());
			TestFalse(TEXT("OnBodyStateChanged starts unbound"), Tool->OnBodyStateChanged.IsBound());
			TestFalse(TEXT("OnFaceMeshUpdated starts unbound"), Tool->OnFaceMeshUpdated.IsBound());
			TestFalse(TEXT("OnBodyMeshUpdated starts unbound"), Tool->OnBodyMeshUpdated.IsBound());
			TestFalse(TEXT("OnCommitted starts unbound"), Tool->OnCommitted.IsBound());

			const UMetaHumanSkeletalMeshEditTool::FEditState& Committed = Tool->GetCommittedState();
			TestEqual(TEXT("Committed face buffer starts empty"), static_cast<int32>(Committed.FaceStateData.GetSize()), 0);
			TestEqual(TEXT("Committed body buffer starts empty"), static_cast<int32>(Committed.BodyStateData.GetSize()), 0);
			TestFalse(TEXT("No face DNA by default"), Committed.bHasFaceDNA);
			TestFalse(TEXT("No body DNA by default"), Committed.bHasBodyDNA);

			const FMetaHumanSkelMeshToolFaceEvaluationSettings& Settings = Tool->GetFaceEvaluationSettings();
			TestEqual(TEXT("Default global delta"), Settings.GlobalDelta, 1.0f);
			TestEqual(TEXT("Default high frequency delta"), Settings.HighFrequencyDelta, 1.0f);
			TestEqual(TEXT("Default head scale"), Settings.HeadScale, 1.0f);
		});

		It("FEditState::Serialize round-trip", [this]()
		{
			UMetaHumanSkeletalMeshEditTool::FEditState Original;
			Original.bFixedBodyType = true;
			Original.bHasFaceDNA = true;
			Original.bHasBodyDNA = false;
			Original.FaceDNABuffer = { 1, 2, 3, 4, 5 };
			Original.BodyDNABuffer = { 9, 8, 7 };
			const TArray<uint8> FaceStateBytes = { 10, 20, 30, 40 };
			Original.FaceStateData = FSharedBuffer::Clone(FaceStateBytes.GetData(), FaceStateBytes.Num());
			// BodyStateData stays empty to cover the zero-size buffer round-trip.
			Original.FaceEvaluationSettings.GlobalDelta = 0.25f;
			Original.FaceEvaluationSettings.HighFrequencyDelta = 0.5f;
			Original.FaceEvaluationSettings.HeadScale = 2.0f;
			Original.FaceTextureIndex = 7;

			TArray<uint8> Archive;
			FMemoryWriter Writer(Archive);
			Original.Serialize(Writer);
			TestTrue(TEXT("The serializer produced bytes"), Archive.Num() > 0);

			UMetaHumanSkeletalMeshEditTool::FEditState Loaded;
			FMemoryReader Reader(Archive);
			Loaded.Serialize(Reader);

			TestEqual(TEXT("bFixedBodyType"), Loaded.bFixedBodyType, Original.bFixedBodyType);
			TestEqual(TEXT("bHasFaceDNA"), Loaded.bHasFaceDNA, Original.bHasFaceDNA);
			TestEqual(TEXT("bHasBodyDNA"), Loaded.bHasBodyDNA, Original.bHasBodyDNA);
			TestEqual(TEXT("FaceDNABuffer"), Loaded.FaceDNABuffer, Original.FaceDNABuffer);
			TestEqual(TEXT("BodyDNABuffer"), Loaded.BodyDNABuffer, Original.BodyDNABuffer);
			TestTrue(TEXT("FaceStateData round-trips byte-for-byte"),
				SkelMeshToolTest::AreBuffersEqual(Loaded.FaceStateData, Original.FaceStateData));
			TestEqual(TEXT("The empty BodyStateData stays empty"), static_cast<int32>(Loaded.BodyStateData.GetSize()), 0);
			TestEqual(TEXT("GlobalDelta"), Loaded.FaceEvaluationSettings.GlobalDelta, 0.25f);
			TestEqual(TEXT("HighFrequencyDelta"), Loaded.FaceEvaluationSettings.HighFrequencyDelta, 0.5f);
			TestEqual(TEXT("HeadScale"), Loaded.FaceEvaluationSettings.HeadScale, 2.0f);
			TestEqual(TEXT("FaceTextureIndex"), Loaded.FaceTextureIndex, 7);
		});

		It("Revert and undo uninitialized tool", [this]()
		{
			// A never-initialized tool must not crash on these paths.
			UMetaHumanSkeletalMeshEditTool* Tool = NewObject<UMetaHumanSkeletalMeshEditTool>(GetTransientPackage());
			if (!TestNotNull(TEXT("NewObject creates a tool"), Tool))
			{
				return;
			}

			FRecorder Recorder;
			Recorder.Observe(Tool);

			Tool->RevertToCommitted();
			TestEventSequence(TEXT("RevertToCommitted on an uninitialized tool is silent"), Recorder, {});

			// Contract, pinned (header: OnCommitted "fires after a commit or PostEditUndo"): the
			// broadcast is unconditional, so it fires even though the uninitialized reconcile
			// early-returned.
			Recorder.Reset();
			Tool->PostEditUndo();
			TestEventSequence(TEXT("PostEditUndo fires OnCommitted despite the failed reconcile"), Recorder, { EEvent::Committed });
		});

		It("Autorig on an uninitialized tool is rejected with a reason", [this]()
		{
			UMetaHumanSkeletalMeshEditTool* Tool = NewObject<UMetaHumanSkeletalMeshEditTool>(GetTransientPackage());
			if (!TestNotNull(TEXT("NewObject creates a tool"), Tool))
			{
				return;
			}

			FRecorder Recorder;
			Recorder.Observe(Tool);

			FText Reason;
			TestFalse(TEXT("CanAutorig is false"), Tool->CanAutorig(Reason));
			TestFalse(TEXT("CanAutorig gives a reason"), Reason.IsEmpty());

			FText Error;
			TestFalse(TEXT("Autorig is rejected"), Tool->Autorig({}, &Error));
			TestFalse(TEXT("Autorig gives an error"), Error.IsEmpty());
			TestFalse(TEXT("The face is not rigged"), Tool->IsFaceRigged());
			TestEventSequence(TEXT("A rejected Autorig is silent"), Recorder, {});
		});
	});

	Describe("Tool with content", [this]()
	{
		// The MetaHuman content and the pristine mesh fixture are required for these rows, so their absence is reported as an
		// error (a loud failure), not a skip. Every row early-returns on the nulls that have already been reported.
		BeforeEach([this]()
		{
			SharedModels = SkelMeshToolTest::GetSharedIdentityModels();
			PristineMeshes = SkelMeshToolTest::GetSharedPristineMeshes();
			if (!SharedModels)
			{
				AddError(TEXT("MetaHuman identity model data is not available in this workspace. Sync the required MetaHuman content before running this suite."));
			}
			else if (!PristineMeshes)
			{
				AddError(TEXT("The archetype skeletal-mesh fixture could not be built (skeleton assets or DNA interchange unavailable). The mesh-driven rows cannot run."));
			}
		});

		AfterEach([this]()
		{
			SharedModels = nullptr;
			PristineMeshes = nullptr;
		});

		Describe("Committed restoration regressions", [this]()
		{
			It("Default solver body reverts before the first commit", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}
				const UMetaHumanSkeletalMeshEditToolConfig* Config = SkelMeshToolTest::GetSharedTestIdentityConfig();
				if (!TestNotNull(TEXT("Identity config"), Config))
				{
					return;
				}
				TStrongObjectPtr<UMetaHumanSkeletalMeshEditTool> Tool(NewObject<UMetaHumanSkeletalMeshEditTool>(GetTransientPackage()));
				UMetaHumanSkeletalMeshEditTool::FInitParams Params{ .Config = Config };
				if (!TestTrue(TEXT("Empty initialization"), Tool->Initialize(Params)))
				{
					return;
				}
				const TArray<uint8> Baseline = SerializeEditState(Tool->GetCommittedState());
				const FMetaHumanRigEvaluatedState BodyBaseline = Tool->GetBodyState()->GetVerticesAndVertexNormals();
				const FMetaHumanRigEvaluatedState FaceBaseline = Tool->GetFaceState()->Evaluate();
				if (!DriveBodyConstraintEdit(Tool.Get()))
				{
					return;
				}
				TestTrue(TEXT("Constraint actually changed body geometry"), SkelMeshToolTest::VerticesDiffer(BodyBaseline.Vertices, Tool->GetBodyState()->GetVerticesAndVertexNormals().Vertices, ChangedTolerance));
				FRecorder Recorder;
				Recorder.Observe(Tool.Get());
				Tool->RevertToCommitted();
				TestEventSequence(TEXT("State-only revert does not commit"), Recorder, { EEvent::BodyStateChanged, EEvent::FaceStateChanged });
				TestTrue(TEXT("Body bytes restored"), SkelMeshToolTest::AreBuffersEqual(Tool->GetCommittedState().BodyStateData, SkelMeshToolTest::SerializeBodyState(*Tool->GetBodyState())));
				TestTrue(TEXT("Body geometry restored"), SkelMeshToolTest::CompareVertices(BodyBaseline.Vertices, Tool->GetBodyState()->GetVerticesAndVertexNormals().Vertices, RestoredTolerance));
				const FMetaHumanRigEvaluatedState RestoredFace = Tool->GetFaceState()->Evaluate();
				TestTrue(TEXT("Face body context restored"), SkelMeshToolTest::CompareVertices(FaceBaseline.Vertices, RestoredFace.Vertices, RestoredTolerance));
				TestTrue(TEXT("Face normals restored"), SkelMeshToolTest::CompareVertices(FaceBaseline.VertexNormals, RestoredFace.VertexNormals, RestoredTolerance));
				Recorder.Reset();
				Tool->Commit();
				Tool->CommitBodyStateAndAdaptFaceState();
				TestEventSequence(TEXT("Restored clean commits are silent"), Recorder, {});
				TestEqual(TEXT("Committed baseline unchanged"), SerializeEditState(Tool->GetCommittedState()), Baseline);
			});

			for (const bool bFixedBody : { false, true })
			{
				It(bFixedBody ? "Fixed face context survives repeated load and revert" : "Parametric face context survives repeated load and revert", [this, bFixedBody]()
				{
					if (!SharedModels || !PristineMeshes)
					{
						return;
					}
					const UMetaHumanSkeletalMeshEditToolConfig* Config = bFixedBody ? SkelMeshToolTest::GetSharedFixedBodyTestIdentityConfig() : SkelMeshToolTest::GetSharedTestIdentityConfig();
					if (!TestNotNull(TEXT("Identity config"), Config))
					{
						return;
					}
					TStrongObjectPtr<UMetaHumanSkeletalMeshEditTool> Source(NewObject<UMetaHumanSkeletalMeshEditTool>(GetTransientPackage()));
					UMetaHumanSkeletalMeshEditTool::FInitParams Params{ .Config = Config };
					if (!TestTrue(TEXT("Initialize source"), Source->Initialize(Params)))
					{
						return;
					}
					if (!bFixedBody)
					{
						const TArray<FVector3f> Before = Source->GetBodyState()->GetVerticesAndVertexNormals().Vertices;
						if (!DriveBodyConstraintEdit(Source.Get()))
						{
							return;
						}
						TestTrue(TEXT("Nontrivial body edit"), SkelMeshToolTest::VerticesDiffer(Before, Source->GetBodyState()->GetVerticesAndVertexNormals().Vertices, ChangedTolerance));
					}
					if (!DriveFaceGizmoEdit(Source.Get()))
					{
						return;
					}
					Source->Commit();
					const UMetaHumanSkeletalMeshEditTool::FEditState Baseline = Source->GetCommittedState();
					const FMetaHumanRigEvaluatedState FaceBaseline = Source->GetFaceState()->Evaluate();
					const FMetaHumanSkelMeshToolMeshTargets BaselineTargets = Source->RebuildTargets(EMetaHumanSkelMeshRebuildScope::Face);
					TStrongObjectPtr<USkeletalMesh> BaselineMesh(BaselineTargets.FaceMesh);
					if (!TestNotNull(TEXT("Baseline face generated"), BaselineMesh.Get()))
					{
						return;
					}
					const TArray<FVector3f> BaselineVertices = SkelMeshToolTest::ReadLodModelVertices(BaselineMesh.Get(), 0);
					for (int32 Pass = 0; Pass < 3; ++Pass)
					{
						TStrongObjectPtr<UMetaHumanSkeletalMeshEditTool> Loaded(NewObject<UMetaHumanSkeletalMeshEditTool>(GetTransientPackage()));
						Params.InitialState = Source->GetCommittedState();
						if (!TestTrue(TEXT("Load committed state"), Loaded->Initialize(Params)))
						{
							return;
						}
						const FMetaHumanRigEvaluatedState LoadedFace = Loaded->GetFaceState()->Evaluate();
						TestTrue(TEXT("Loaded face positions match"), SkelMeshToolTest::CompareVertices(FaceBaseline.Vertices, LoadedFace.Vertices, RestoredTolerance));
						TestTrue(TEXT("Loaded face normals match"), SkelMeshToolTest::CompareVertices(FaceBaseline.VertexNormals, LoadedFace.VertexNormals, RestoredTolerance));
						TestTrue(TEXT("Loaded authored bytes are not refitted"), SkelMeshToolTest::AreBuffersEqual(Baseline.FaceStateData, SkelMeshToolTest::SerializeFaceState(*Loaded->GetFaceState())));
						if (!DriveFaceGizmoEdit(Loaded.Get()))
						{
							return;
						}
						const FMetaHumanSkelMeshToolMeshTargets Rebuilt = Loaded->RebuildTargets(EMetaHumanSkelMeshRebuildScope::Face);
						TStrongObjectPtr<USkeletalMesh> RebuiltMesh(Rebuilt.FaceMesh);
						TestTrue(TEXT("Generation ignores live face edits"), SkelMeshToolTest::CompareVertices(BaselineVertices, SkelMeshToolTest::ReadLodModelVertices(RebuiltMesh.Get(), 0), RestoredTolerance));
						Loaded->RevertToCommitted();
						const FMetaHumanRigEvaluatedState Reverted = Loaded->GetFaceState()->Evaluate();
						TestTrue(TEXT("Revert positions match"), SkelMeshToolTest::CompareVertices(FaceBaseline.Vertices, Reverted.Vertices, RestoredTolerance));
						TestTrue(TEXT("Revert normals match"), SkelMeshToolTest::CompareVertices(FaceBaseline.VertexNormals, Reverted.VertexNormals, RestoredTolerance));
						TestEqual(TEXT("Committed state unchanged"), SerializeEditState(Loaded->GetCommittedState()), SerializeEditState(Baseline));
						Source = MoveTemp(Loaded);
					}
				});
			}
		});

		Describe("Generation failure regressions", [this]()
		{
			It("Materialization failure returns null only in scope and never attaches old outputs as synced", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}
				const UMetaHumanSkeletalMeshEditToolConfig* SharedConfig = SkelMeshToolTest::GetSharedFixedBodyTestIdentityConfig();
				if (!TestNotNull(TEXT("Fixed identity config"), SharedConfig))
				{
					return;
				}
				TStrongObjectPtr<UMetaHumanSkeletalMeshEditToolConfig> Config = MakeIsolatedIdentityConfig(*SharedConfig);
				TStrongObjectPtr<UMetaHumanSkeletalMeshEditTool> Tool(NewObject<UMetaHumanSkeletalMeshEditTool>(GetTransientPackage()));
				UMetaHumanSkeletalMeshEditTool::FInitParams Params{ .Config = Config.Get() };
				if (!TestTrue(TEXT("Fixed initialization"), Tool->Initialize(Params)))
				{
					return;
				}
				SkelMeshToolTest::FWorkingMeshFixture Meshes = SkelMeshToolTest::MakeWorkingMeshes(true, true);
				if (!TestTrue(TEXT("Working targets"), Meshes.HasFace() && Meshes.HasBody()))
				{
					return;
				}
				const FMetaHumanSkelMeshToolMeshTargets Original = MakeTargetSet(Meshes);
				const TArray<uint8> Baseline = SerializeEditState(Tool->GetCommittedState());
				FMetaHumanIdentityBodyMesh* Selected = Config->BodyMeshSet.FindByPredicate([&Tool](const FMetaHumanIdentityBodyMesh& Entry)
				{
					return Entry.Name == Tool->GetSelectedBodyMesh();
				});
				if (!TestNotNull(TEXT("Selected catalog entry"), Selected))
				{
					return;
				}
				const TSoftObjectPtr<USkeletalMesh> CombinedMesh = Selected->CombinedMesh;
				Selected->CombinedMesh.Reset();
				for (const EMetaHumanSkelMeshRebuildScope Scope : { EMetaHumanSkelMeshRebuildScope::All, EMetaHumanSkelMeshRebuildScope::Face, EMetaHumanSkelMeshRebuildScope::Body })
				{
					Tool->SetMeshTargets(Original);
					const bool bFaceInScope = Scope != EMetaHumanSkelMeshRebuildScope::Body;
					const bool bBodyInScope = Scope != EMetaHumanSkelMeshRebuildScope::Face;
					const auto TestFailedTargets = [this, &Original, bFaceInScope, bBodyInScope](const FMetaHumanSkelMeshToolMeshTargets& Targets)
					{
						TestEqual(TEXT("Face mesh respects failure scope"), Targets.FaceMesh.Get(), bFaceInScope ? nullptr : Original.FaceMesh.Get());
						TestEqual(TEXT("Body mesh respects failure scope"), Targets.BodyMesh.Get(), bBodyInScope ? nullptr : Original.BodyMesh.Get());
						TestTrue(TEXT("Face map respects failure scope"), Targets.FaceDnaMap == (bFaceInScope ? nullptr : Original.FaceDnaMap));
						TestTrue(TEXT("Body map respects failure scope"), Targets.BodyDnaMap == (bBodyInScope ? nullptr : Original.BodyDnaMap));
					};
					AddExpectedError(TEXT("failed to materialize the committed states"), EAutomationExpectedErrorFlags::Contains, 3);
					TestFailedTargets(Tool->RebuildTargets(Scope));
					const FMetaHumanSkelMeshToolMeshTargets StillAttached = Tool->GetAttachedTargets();
					TestEqual(TEXT("Pure generation keeps attached face"), StillAttached.FaceMesh.Get(), Original.FaceMesh.Get());
					TestEqual(TEXT("Pure generation keeps attached body"), StillAttached.BodyMesh.Get(), Original.BodyMesh.Get());
					TestTrue(TEXT("Pure generation keeps attached maps"), StillAttached.FaceDnaMap == Original.FaceDnaMap && StillAttached.BodyDnaMap == Original.BodyDnaMap);
					TestEqual(TEXT("Pure generation preserves all committed fields"), SerializeEditState(Tool->GetCommittedState()), Baseline);
					TestFailedTargets(Tool->RebuildTargetsAndAttach(Scope));
					TestFailedTargets(Tool->GetAttachedTargets());
					// Targets that fail to attach must remain invalidated so generation can be retried.
					TestFailedTargets(Tool->RebuildTargets(EMetaHumanSkelMeshRebuildScope::Invalidated));
					TestEqual(TEXT("Attachment failure preserves all committed fields"), SerializeEditState(Tool->GetCommittedState()), Baseline);
				}
				Selected->CombinedMesh = CombinedMesh;
				const FMetaHumanSkelMeshToolMeshTargets Retried = Tool->RebuildTargetsAndAttach(EMetaHumanSkelMeshRebuildScope::All);
				TStrongObjectPtr<USkeletalMesh> RetriedFace(Retried.FaceMesh);
				TStrongObjectPtr<USkeletalMesh> RetriedBody(Retried.BodyMesh);
				TestNotNull(TEXT("Face retries without reinitialization"), RetriedFace.Get());
				TestNotNull(TEXT("Body retries without reinitialization"), RetriedBody.Get());
				TestEqual(TEXT("Retry preserves committed selection and bytes"), SerializeEditState(Tool->GetCommittedState()), Baseline);
			});

			It("Fixed body construction failure preserves selection and can retry", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}
				const UMetaHumanSkeletalMeshEditToolConfig* SharedConfig = SkelMeshToolTest::GetSharedFixedBodyTestIdentityConfig();
				if (!TestNotNull(TEXT("Fixed identity config"), SharedConfig))
				{
					return;
				}
				TStrongObjectPtr<UMetaHumanSkeletalMeshEditToolConfig> Config = MakeIsolatedIdentityConfig(*SharedConfig);
				TStrongObjectPtr<UMetaHumanSkeletalMeshEditTool> Tool(NewObject<UMetaHumanSkeletalMeshEditTool>(GetTransientPackage()));
				UMetaHumanSkeletalMeshEditTool::FInitParams Params{ .Config = Config.Get() };
				if (!TestTrue(TEXT("Initialize"), Tool->Initialize(Params)))
				{
					return;
				}
				TestFalse(TEXT("Fixed mode has no solver"), Tool->IsBodyModelValid());
				TestEqual(TEXT("Fixed placeholder remains empty"), Tool->GetCommittedState().BodyStateData.GetSize(), uint64(0));
				const TArray<uint8> Baseline = SerializeEditState(Tool->GetCommittedState());
				FMetaHumanIdentityBodyMesh* Selected = Config->BodyMeshSet.FindByPredicate([&Tool](const FMetaHumanIdentityBodyMesh& Entry)
				{
					return Entry.Name == Tool->GetSelectedBodyMesh();
				});
				if (!TestNotNull(TEXT("Selected catalog entry"), Selected))
				{
					return;
				}
				const TSoftObjectPtr<USkeletalMesh> BodyMesh = Selected->Mesh;
				Selected->Mesh.Reset();
				AddExpectedError(TEXT("failed to resolve selected fixed body"), EAutomationExpectedErrorFlags::Contains, 1);
				const FMetaHumanSkelMeshToolMeshTargets Failed = Tool->RebuildTargetsAndAttach(EMetaHumanSkelMeshRebuildScope::Body);
				TestNull(TEXT("Failed body is null"), Failed.BodyMesh.Get());
				TestFalse(TEXT("Failed body map is null"), Failed.BodyDnaMap.IsValid());
				TestEqual(TEXT("Failure preserves all committed fields"), SerializeEditState(Tool->GetCommittedState()), Baseline);
				Selected->Mesh = BodyMesh;
				const FMetaHumanSkelMeshToolMeshTargets Retried = Tool->RebuildTargetsAndAttach(EMetaHumanSkelMeshRebuildScope::All);
				TStrongObjectPtr<USkeletalMesh> RetriedFace(Retried.FaceMesh);
				TStrongObjectPtr<USkeletalMesh> RetriedBody(Retried.BodyMesh);
				TestNotNull(TEXT("Face context survives body failure"), RetriedFace.Get());
				TestNotNull(TEXT("Selected body retries"), RetriedBody.Get());
				TestEqual(TEXT("Retry preserves all committed fields"), SerializeEditState(Tool->GetCommittedState()), Baseline);
			});

			It("Missing body archetype DNA permits state editing and face generation but rejects solver body output", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}
				const UMetaHumanSkeletalMeshEditToolConfig* SharedConfig = SkelMeshToolTest::GetSharedTestIdentityConfig();
				if (!TestNotNull(TEXT("Identity config"), SharedConfig))
				{
					return;
				}
				TStrongObjectPtr<UMetaHumanSkeletalMeshEditToolConfig> Config = MakeIsolatedIdentityConfig(*SharedConfig);
				Config->BodyArchetypeDna.Reset();
				const TSharedPtr<UMetaHumanSkeletalMeshEditTool::FIdentityModels> Models = Config->GetOrBuildIdentityModels();
				if (!TestTrue(TEXT("Isolated config builds solver models"), Models.IsValid() && Models->Body.IsValid()))
				{
					return;
				}
				TestFalse(TEXT("Cache really has no body reader"), Models->BodyArchetypeDna.IsValid());
				TStrongObjectPtr<UMetaHumanSkeletalMeshEditTool> Tool(NewObject<UMetaHumanSkeletalMeshEditTool>(GetTransientPackage()));
				UMetaHumanSkeletalMeshEditTool::FInitParams Params{ .Config = Config.Get() };
				// State-only mode is reported once at initialization instead of on every reproduction.
				AddExpectedMessage(TEXT("has no BodyArchetypeDna"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
				if (!TestTrue(TEXT("State-only initialization succeeds"), Tool->Initialize(Params)))
				{
					return;
				}
				const FSharedBuffer InitialBody = Tool->GetCommittedState().BodyStateData;
				if (!DriveBodyConstraintEdit(Tool.Get()))
				{
					return;
				}
				FRecorder Recorder;
				Recorder.Observe(Tool.Get());
				Tool->Commit();
				TestEventSequence(TEXT("State-only edit commits"), Recorder, { EEvent::Committed });
				TestTrue(TEXT("Body edit was persisted"), SkelMeshToolTest::BuffersDiffer(InitialBody, Tool->GetCommittedState().BodyStateData));
				const TArray<uint8> Baseline = SerializeEditState(Tool->GetCommittedState());
				SkelMeshToolTest::FWorkingMeshFixture Meshes = SkelMeshToolTest::MakeWorkingMeshes(true, true);
				if (!TestTrue(TEXT("Working targets"), Meshes.HasFace() && Meshes.HasBody()))
				{
					return;
				}
				const FMetaHumanSkelMeshToolMeshTargets Original = MakeTargetSet(Meshes);
				Tool->SetMeshTargets(Original);
				AddExpectedError(TEXT("requires body archetype DNA to generate a state-driven body mesh"), EAutomationExpectedErrorFlags::Contains, 1);
				const FMetaHumanSkelMeshToolMeshTargets Failed = Tool->RebuildTargets(EMetaHumanSkelMeshRebuildScope::Body);
				TestNull(TEXT("Solver body output fails gracefully"), Failed.BodyMesh.Get());
				TestFalse(TEXT("Solver body map is null"), Failed.BodyDnaMap.IsValid());
				TestEqual(TEXT("Face carries over exactly"), Failed.FaceMesh.Get(), Original.FaceMesh.Get());
				TestTrue(TEXT("Face map carries over exactly"), Failed.FaceDnaMap == Original.FaceDnaMap);
				const FMetaHumanSkelMeshToolMeshTargets Attached = Tool->GetAttachedTargets();
				TestEqual(TEXT("Pure failure keeps attached body"), Attached.BodyMesh.Get(), Original.BodyMesh.Get());
				TestTrue(TEXT("Pure failure keeps attached body map"), Attached.BodyDnaMap == Original.BodyDnaMap);
				TestEqual(TEXT("Failure preserves committed fields"), SerializeEditState(Tool->GetCommittedState()), Baseline);
				const FMetaHumanSkelMeshToolMeshTargets FaceTargets = Tool->RebuildTargets(EMetaHumanSkelMeshRebuildScope::Face);
				TStrongObjectPtr<USkeletalMesh> FaceMesh(FaceTargets.FaceMesh);
				TestNotNull(TEXT("Face-only generation does not need body reader"), FaceMesh.Get());
				TestEqual(TEXT("Face generation preserves committed fields"), SerializeEditState(Tool->GetCommittedState()), Baseline);
			});
		});

		Describe("Smoke tests", [this]()
		{
			It("Initialize", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FInitializedToolFixture Fixture = PrepareInitializedTool();
				if (!Fixture.IsUsable())
				{
					return;
				}

				// Committed state BUFFERS == the seed's, verbatim. (The struct as a whole is not: Initialize
				// overwrites bFixedBodyType, and self-heals BodyMeshName in fixed mode, before seeding.)
				const UMetaHumanSkeletalMeshEditTool::FEditState& Committed = Fixture.Tool->GetCommittedState();
				TestTrue(FString::Printf(TEXT("Committed face buffer equals the seed (%s vs %s)"),
						*SkelMeshToolTest::DescribeBuffer(Committed.FaceStateData), *SkelMeshToolTest::DescribeBuffer(Fixture.Seed.FaceStateData)),
					SkelMeshToolTest::AreBuffersEqual(Committed.FaceStateData, Fixture.Seed.FaceStateData));
				TestTrue(FString::Printf(TEXT("Committed body buffer equals the seed (%s vs %s)"),
						*SkelMeshToolTest::DescribeBuffer(Committed.BodyStateData), *SkelMeshToolTest::DescribeBuffer(Fixture.Seed.BodyStateData)),
					SkelMeshToolTest::AreBuffersEqual(Committed.BodyStateData, Fixture.Seed.BodyStateData));

				// Compare the loaded seed with restored body context; the raw archetype lacks coupled body normals.
				const TSharedPtr<FFaceState> SeedFace = SkelMeshToolTest::RequireArchetypeFaceState(*this);
				if (!SeedFace.IsValid() || !TestTrue(TEXT("Deserialize seed face"), SeedFace->Deserialize(Fixture.Seed.FaceStateData)))
				{
					return;
				}
				const TSharedRef<FFaceState> ExpectedFace = StateOps::FaceFromBodyCore(*SeedFace, *Fixture.Tool->GetBodyState());
				TestTrue(TEXT("Loaded face matches the seed with restored body context"),
					SkelMeshToolTest::AreBuffersEqual(SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState()), SkelMeshToolTest::SerializeFaceState(*ExpectedFace)));
				TestTrue(TEXT("Live body state deserializes byte-for-byte from the seed"),
					SkelMeshToolTest::AreBuffersEqual(SkelMeshToolTest::SerializeBodyState(*Fixture.Tool->GetBodyState()), Fixture.Seed.BodyStateData));

				// Dirty flags start clean: a commit straight after Initialize must be a silent no-op.
				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());
				Fixture.Tool->Commit();
				TestEventSequence(TEXT("Commit after Initialize is a no-op"), Recorder, {});

				// Auto-attach: a drag must write the returned face mesh without any target-set update.
				const TArray<FVector3f> BaselineLod0 = SkelMeshToolTest::ReadLodModelVertices(Fixture.FaceMesh.Get(), 0);
				if (BaselineLod0.IsEmpty())
				{
					AddError(TEXT("The created face mesh has no LOD0 vertices"));
					return;
				}

				if (DriveFaceGizmoEdit(Fixture.Tool.Get()))
				{
					TestTrue(TEXT("The drag wrote the auto-attached face mesh"),
						SkelMeshToolTest::VerticesDiffer(BaselineLod0, SkelMeshToolTest::ReadLodModelVertices(Fixture.FaceMesh.Get(), 0), ChangedTolerance));
				}
			});

			It("Initialize seeds solver states without committing", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				const UMetaHumanSkeletalMeshEditToolConfig* Config = SkelMeshToolTest::GetSharedTestIdentityConfig();
				if (!Config)
				{
					AddError(TEXT("Failed to build the shared test identity config"));
					return;
				}

				TStrongObjectPtr<UMetaHumanSkeletalMeshEditTool> Tool(NewObject<UMetaHumanSkeletalMeshEditTool>(GetTransientPackage()));
				FRecorder Recorder;
				Recorder.Observe(Tool.Get());
				UMetaHumanSkeletalMeshEditTool::FInitParams Params{ .Config = Config };
				if (!TestTrue(TEXT("Empty-state initialization succeeds"), Tool->Initialize(Params)))
				{
					return;
				}
				TestEventSequence(TEXT("Initialization emits no recorded edit events"), Recorder, {});
				if (!TestTrue(TEXT("Fixture has a body solver"), Tool->IsBodyModelValid()))
				{
					return;
				}

				const FSharedBuffer FaceBaseline = Tool->GetCommittedState().FaceStateData;
				const FSharedBuffer BodyBaseline = Tool->GetCommittedState().BodyStateData;
				TestTrue(TEXT("Face baseline is populated"), FaceBaseline.GetSize() > 0);
				TestTrue(TEXT("Body baseline is populated"), BodyBaseline.GetSize() > 0);
				TestTrue(TEXT("Face baseline matches live state"), SkelMeshToolTest::AreBuffersEqual(FaceBaseline, SkelMeshToolTest::SerializeFaceState(*Tool->GetFaceState())));
				TestTrue(TEXT("Body baseline matches live state"), SkelMeshToolTest::AreBuffersEqual(BodyBaseline, SkelMeshToolTest::SerializeBodyState(*Tool->GetBodyState())));

				const FMetaHumanSkelMeshToolMeshTargets Attached = Tool->GetAttachedTargets();
				TestNull(TEXT("No face target was generated"), Attached.FaceMesh.Get());
				TestNull(TEXT("No body target was generated"), Attached.BodyMesh.Get());

				Recorder.Reset();
				Tool->Commit();
				TestEventSequence(TEXT("Initially clean commit is silent"), Recorder, {});
				Recorder.Reset();
				Tool->CommitBodyStateAndAdaptFaceState();
				TestEventSequence(TEXT("Initially clean combined commit is silent"), Recorder, {});
				TestTrue(TEXT("Clean commits preserve face baseline"), SkelMeshToolTest::AreBuffersEqual(FaceBaseline, Tool->GetCommittedState().FaceStateData));
				TestTrue(TEXT("Clean commits preserve body baseline"), SkelMeshToolTest::AreBuffersEqual(BodyBaseline, Tool->GetCommittedState().BodyStateData));
			});

			It("Initialize -> drag -> mesh moved -> Commit", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FInitializedToolFixture Fixture = PrepareInitializedTool();
				if (!Fixture.IsUsable())
				{
					return;
				}

				const FSharedBuffer SeedFace = Fixture.Tool->GetCommittedState().FaceStateData;
				const TArray<FVector3f> BaselineLod0 = SkelMeshToolTest::ReadLodModelVertices(Fixture.FaceMesh.Get(), 0);

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				if (!DriveFaceGizmoEdit(Fixture.Tool.Get()))
				{
					return;
				}

				TestTrue(TEXT("The drag moved the face mesh"),
					SkelMeshToolTest::VerticesDiffer(BaselineLod0, SkelMeshToolTest::ReadLodModelVertices(Fixture.FaceMesh.Get(), 0), ChangedTolerance));

				Recorder.Reset();
				Fixture.Tool->Commit();

				const FSharedBuffer CommittedFace = Fixture.Tool->GetCommittedState().FaceStateData;
				TestTrue(FString::Printf(TEXT("The commit persisted the edit (%s vs seed %s)"),
						*SkelMeshToolTest::DescribeBuffer(CommittedFace), *SkelMeshToolTest::DescribeBuffer(SeedFace)),
					SkelMeshToolTest::BuffersDiffer(CommittedFace, SeedFace));
				TestTrue(TEXT("The committed face equals the live face"),
					SkelMeshToolTest::AreBuffersEqual(CommittedFace, SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState())));
				TestEqual(TEXT("Exactly one OnCommitted"), Recorder.CountOf(EEvent::Committed), 1);
			});

			It("Reset", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				// Releasing is the test here, so this row keeps its explicit release calls.
				TWeakObjectPtr<UMetaHumanSkeletalMeshEditTool> WeakTool = Fixture.Tool.Get();
				Fixture.Tool.Reset();

				CollectGarbage(RF_NoFlags);

				// The tool holds its targets weakly: it collects when unreferenced, and it never keeps the
				// caller's meshes alive.
				TestFalse(TEXT("The unreferenced tool was collected"), WeakTool.IsValid());
				TestTrue(TEXT("The caller-owned face mesh survived the tool"), IsValid(Fixture.Meshes.FaceMesh.Get()));
				TestTrue(TEXT("The caller-owned body mesh survived the tool"), IsValid(Fixture.Meshes.BodyMesh.Get()));
				TestTrue(TEXT("The face mesh still has its LOD data"), !SkelMeshToolTest::ReadLodModelVertices(Fixture.Meshes.FaceMesh.Get(), 0).IsEmpty());
			});

			It("Post-processing setters accept null meshes and clear the anim blueprint", [this]()
				{
					if (!SharedModels || !PristineMeshes)
					{
						return;
					}

					// Null tolerance: both statics must accept absent meshes.
					UMetaHumanSkeletalMeshEditTool::EnableSkeletalPostProcessing(nullptr, nullptr, FSoftObjectPath(), FSoftObjectPath());
					UMetaHumanSkeletalMeshEditTool::DisableSkeletalPostProcessing(nullptr, nullptr);

					// Disable clears the post-process anim blueprint on real meshes. The positive Enable path
					// needs a content anim blueprint and is not covered.
					UE::MetaHuman::SkelMeshToolTest::FWorkingMeshFixture Meshes = SkelMeshToolTest::MakeWorkingMeshes(/*bInFace*/ true, /*bInBody*/ true);
					if (!Meshes.HasFace() || !Meshes.HasBody())
					{
						AddError(TEXT("Failed to build the working mesh fixture"));
						return;
					}

					UMetaHumanSkeletalMeshEditTool::DisableSkeletalPostProcessing(Meshes.FaceMesh.Get(), Meshes.BodyMesh.Get());
					TestNull(TEXT("The face post-process ABP is cleared"), Meshes.FaceMesh->GetPartial<FSkeletalMeshEngineData>().GetPostProcessAnimBlueprint().Get());
					TestNull(TEXT("The body post-process ABP is cleared"), Meshes.BodyMesh->GetPartial<FSkeletalMeshEngineData>().GetPostProcessAnimBlueprint().Get());
				});
		});

		Describe("Mesh targets", [this]()
		{
			It("No targets: state updates and StateChanged fires, mesh and MeshUpdated do not", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				const FSharedBuffer FaceBefore = SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState());
				const FSharedBuffer BodyBefore = SkelMeshToolTest::SerializeBodyState(*Fixture.Tool->GetBodyState());
				const TArray<FVector3f> FaceLod0 = SkelMeshToolTest::ReadLodModelVertices(Fixture.Meshes.FaceMesh.Get(), 0);
				const TArray<FVector3f> BodyLod0 = SkelMeshToolTest::ReadLodModelVertices(Fixture.Meshes.BodyMesh.Get(), 0);

				// Detach (empty targets = detach by contract).
				Fixture.ClearTargets();

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				// Face edit: the state must still update, the mesh must not move, MeshUpdated must not fire.
				if (!DriveFaceGizmoEdit(Fixture.Tool.Get()))
				{
					return;
				}
				TestTrue(TEXT("The face state still updated while detached"),
					SkelMeshToolTest::BuffersDiffer(FaceBefore, SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState())));
				TestEventSequence(TEXT("Detached face edit: StateChanged only"), Recorder, { EEvent::FaceStateChanged });

				// Body edits also update face state, so both state events must fire.
				Recorder.Reset();
				if (!DriveBodyConstraintEdit(Fixture.Tool.Get()))
				{
					return;
				}
				TestTrue(TEXT("The body state still updated while detached"),
					SkelMeshToolTest::BuffersDiffer(BodyBefore, SkelMeshToolTest::SerializeBodyState(*Fixture.Tool->GetBodyState())));
				TestEventSequence(TEXT("Detached body edit: the state pair only"), Recorder, { EEvent::BodyStateChanged, EEvent::FaceStateChanged });

				// Neither mesh moved a byte.
				TestTrue(TEXT("The detached face mesh is byte-untouched"),
					SkelMeshToolTest::CompareVertices(FaceLod0, SkelMeshToolTest::ReadLodModelVertices(Fixture.Meshes.FaceMesh.Get(), 0), UntouchedTolerance));
				TestTrue(TEXT("The detached body mesh is byte-untouched"),
					SkelMeshToolTest::CompareVertices(BodyLod0, SkelMeshToolTest::ReadLodModelVertices(Fixture.Meshes.BodyMesh.Get(), 0), UntouchedTolerance));
			});

			It("GCed target does not crash", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				// Clear the untracked host mesh pointer before GC, but keep the DNA map attached to test a mismatched pair.
				TWeakObjectPtr<USkeletalMesh> WeakFaceMesh = Fixture.Meshes.FaceMesh.Get();
				Fixture.Meshes.FaceMesh.Reset();
				Fixture.TargetSet.FaceMesh = nullptr;
				CollectGarbage(RF_NoFlags);
				if (WeakFaceMesh.IsValid())
				{
					AddError(TEXT("The face mesh was not collected"));
					return;
				}

				const FSharedBuffer FaceBefore = SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState());

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				if (!DriveFaceGizmoEdit(Fixture.Tool.Get()))
				{
					return;
				}

				TestTrue(TEXT("The face state still updated over the stale target"),
					SkelMeshToolTest::BuffersDiffer(FaceBefore, SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState())));
				TestEventSequence(TEXT("Stale-target face edit: StateChanged only"), Recorder, { EEvent::FaceStateChanged });
			});

			It("Re-attaching resumes mesh reproduction", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				const TArray<FVector3f> FaceLod0 = SkelMeshToolTest::ReadLodModelVertices(Fixture.Meshes.FaceMesh.Get(), 0);

				// Detach, edit, re-attach, edit again.
				Fixture.ClearTargets();
				if (!DriveFaceGizmoEdit(Fixture.Tool.Get()))
				{
					return;
				}
				if (!SkelMeshToolTest::CompareVertices(FaceLod0, SkelMeshToolTest::ReadLodModelVertices(Fixture.Meshes.FaceMesh.Get(), 0), UntouchedTolerance))
				{
					AddError(TEXT("The detached drag unexpectedly wrote the mesh"));
					return;
				}

				Fixture.TargetSet = MakeTargetSet(Fixture.Meshes);
				Fixture.Tool->SetMeshTargets(Fixture.TargetSet);

				if (!DriveFaceGizmoEdit(Fixture.Tool.Get()))
				{
					return;
				}
				TestTrue(TEXT("The re-attached drag wrote the mesh"),
					SkelMeshToolTest::VerticesDiffer(FaceLod0, SkelMeshToolTest::ReadLodModelVertices(Fixture.Meshes.FaceMesh.Get(), 0), ChangedTolerance));
			});

			It("Report failure when no targets", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				Fixture.ClearTargets();

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				// Pre-seed the out arrays so a guard that fails to reset them is caught.
				const FMetaHumanRigEvaluatedState BodyEval = Fixture.Tool->GetBodyState()->GetVerticesAndVertexNormals();
				const FMetaHumanRigEvaluatedState FaceEval = Fixture.Tool->CopyFaceState()->Evaluate();
				TArray<FTransform> OutBones;
				OutBones.Add(FTransform::Identity);
				TestFalse(TEXT("UpdateMeshesFromConformIteration reports failure while detached"),
					Fixture.Tool->UpdateMeshesFromConformIteration(BodyEval, FaceEval, TArray<FVector3f>(), TArray<FRotator3f>(), OutBones));
				TestEqual(TEXT("The conform-iteration out array was reset"), OutBones.Num(), 0);

				OutBones.Add(FTransform::Identity);
				Fixture.Tool->GetDebugBoneTransforms(OutBones);
				TestEqual(TEXT("The debug-bones out array was reset"), OutBones.Num(), 0);

				// Require one guard diagnostic to prove detachment, not a later failure, rejected the call.
				AddExpectedMessage(TEXT("Cannot update body mesh from DNA"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
				TestFalse(TEXT("ApplyBodyDnaToTarget reports failure while detached"),
					Fixture.Tool->ApplyBodyDnaToTarget(SharedModels->BodyArchetypeDna.ToSharedRef()));

				TestEventSequence(TEXT("Every detached guard is silent"), Recorder, {});

				// Detached ApplyBodyDna still commits and broadcasts OnCommitted; only target-update guards stay silent.
				TestTrue(TEXT("ApplyBodyDna commits while detached"),
					Fixture.Tool->ApplyBodyDna(SharedModels->BodyArchetypeDna.ToSharedRef()));

				TestEventSequence(TEXT("The detached ApplyBodyDna still commits"), Recorder, { EEvent::Committed });
			});

		});

		Describe("Delegates", [this]()
		{
			It("Face state update fires exactly FaceMeshUpdated then FaceStateChanged", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				const FSharedBuffer FaceBefore = SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState());

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				if (!DriveFaceGizmoEdit(Fixture.Tool.Get()))
				{
					return;
				}

				TestTrue(TEXT("The drag changed the live face state"),
					SkelMeshToolTest::BuffersDiffer(FaceBefore, SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState())));
				TestEventSequence(TEXT("Face edit sequence"), Recorder, { EEvent::FaceMeshUpdated, EEvent::FaceStateChanged });
			});

			It("Body state update fires both mesh updates, then both state changes, face last", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				const FSharedBuffer BodyBefore = SkelMeshToolTest::SerializeBodyState(*Fixture.Tool->GetBodyState());

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				if (!DriveBodyConstraintEdit(Fixture.Tool.Get()))
				{
					return;
				}

				TestTrue(TEXT("The constraint edit changed the live body state"),
					SkelMeshToolTest::BuffersDiffer(BodyBefore, SkelMeshToolTest::SerializeBodyState(*Fixture.Tool->GetBodyState())));
				TestEventSequence(TEXT("Body edit sequence"), Recorder,
					{ EEvent::BodyMeshUpdated, EEvent::FaceMeshUpdated, EEvent::BodyStateChanged, EEvent::FaceStateChanged });
			});

			It("Face-only operations broadcast exactly one mesh update and one state change", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				FMetaHumanSkelMeshToolFaceEvaluationSettings Settings;
				Settings.GlobalDelta = 0.5f;
				Fixture.Tool->ApplyFaceEvaluationSettings(Settings);
				TestEventSequence(TEXT("ApplyFaceEvaluationSettings broadcasts"), Recorder, { EEvent::FaceMeshUpdated, EEvent::FaceStateChanged });
				TestEqual(TEXT("The settings were stored"), Fixture.Tool->GetFaceEvaluationSettings().GlobalDelta, 0.5f);

				Recorder.Reset();
				UMetaHumanSkeletalMeshEditTool::FTeethVariantParams Teeth;
				Teeth.ToothLength = 1.0f;
				Fixture.Tool->ApplyEyelashesAndTeethProperties(/*InEyelashesVariantIndex*/ 1, Teeth, /*bInApplyEyelashes*/ true, /*bInApplyTeeth*/ true, ELodUpdateOption::LOD0Only);
				TestEventSequence(TEXT("ApplyEyelashesAndTeethProperties broadcasts"), Recorder, { EEvent::FaceMeshUpdated, EEvent::FaceStateChanged });

				Recorder.Reset();
				Fixture.Tool->ResetFace();
				TestEventSequence(TEXT("ResetFace broadcasts"), Recorder, { EEvent::FaceMeshUpdated, EEvent::FaceStateChanged });

				// The blend preset is a dragged copy of the live state, so the blend has something to move
				// towards.
				if (!DriveFaceGizmoEdit(Fixture.Tool.Get()))
				{
					return;
				}
				const TSharedRef<FFaceState> Preset = Fixture.Tool->CopyFaceState();
				Fixture.Tool->ResetFace();
				const FSharedBuffer BeforeBlend = SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState());

				Recorder.Reset();
				const TArray<TSharedPtr<const FFaceState>> Presets = { Preset };
				const float Weights[] = { 1.0f };
				Fixture.Tool->BlendFaceRegion(/*InRegionIndex*/ 0, Fixture.Tool->GetFaceState(), Presets, Weights, EBlendOptions::Both, /*bInBlendSymmetrically*/ false);
				TestTrue(TEXT("The blend changed the live face state"),
					SkelMeshToolTest::BuffersDiffer(BeforeBlend, SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState())));
				TestEventSequence(TEXT("BlendFaceRegion broadcasts"), Recorder, { EEvent::FaceMeshUpdated, EEvent::FaceStateChanged });
			});

			It("Parametric body reset reproduces the meshes before broadcasting", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				// Move the body off the baseline first so the reset has something to reset.
				if (!DriveBodyConstraintEdit(Fixture.Tool.Get()))
				{
					return;
				}
				const TArray<FVector3f> MovedBodyLod0 = SkelMeshToolTest::ReadLodModelVertices(Fixture.Meshes.BodyMesh.Get(), 0);

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				// The mesh events come before the state pair, which proves the write happened first.
				Fixture.Tool->ResetParametricBody();
				TestEventSequence(TEXT("ResetParametricBody reproduces then broadcasts"), Recorder,
					{ EEvent::BodyMeshUpdated, EEvent::FaceMeshUpdated, EEvent::BodyStateChanged, EEvent::FaceStateChanged });

				TestTrue(TEXT("The reset wrote the body mesh back"),
					SkelMeshToolTest::VerticesDiffer(MovedBodyLod0, SkelMeshToolTest::ReadLodModelVertices(Fixture.Meshes.BodyMesh.Get(), 0), ChangedTolerance));
			});

			It("Rejected state leaves the live state untouched", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				const FSharedBuffer FaceBefore = SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState());

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				// Two presets, one weight: the blend is rejected and logs an error the framework must expect.
				AddExpectedError(TEXT("Face region blend rejected"), EAutomationExpectedErrorFlags::Contains, 1);

				const TSharedRef<FFaceState> Preset = Fixture.Tool->CopyFaceState();
				const TArray<TSharedPtr<const FFaceState>> Presets = { Preset, Preset };
				const float Weights[] = { 1.0f };
				const TArray<FVector3f> Returned = Fixture.Tool->BlendFaceRegion(0, Fixture.Tool->GetFaceState(), Presets, Weights, EBlendOptions::Both, false);

				TestEventSequence(TEXT("A rejected blend broadcasts nothing"), Recorder, {});
				TestTrue(TEXT("A rejected blend leaves the live face state byte-identical"),
					SkelMeshToolTest::AreBuffersEqual(FaceBefore, SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState())));
				TestEqual(TEXT("The rejected blend still returns the current gizmos"), Returned.Num(), Fixture.Tool->GetFaceGizmos().Num());
			});

			It("Queries and state-only variant setters never broadcast and never touch the live states", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				const FSharedBuffer FaceBefore = SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState());
				const FSharedBuffer BodyBefore = SkelMeshToolTest::SerializeBodyState(*Fixture.Tool->GetBodyState());

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				// The read queries.
				Fixture.Tool->GetFaceGizmos();
				Fixture.Tool->GetFaceLandmarks();
				Fixture.Tool->GetBodyGizmos();
				Fixture.Tool->GetBodyConstraints(/*bInScaleWithHeight*/ true);
				TArray<float> Coefficients;
				Fixture.Tool->GetFaceModelCoefficients(Coefficients);
				Fixture.Tool->GetBodyGlobalDeltaScale();
				Fixture.Tool->SnapshotStates();
				Fixture.Tool->GetCommittedState();
				Fixture.Tool->GetFaceEvaluationSettings();

				// The state-only variant setters write the caller's state, never the tool's.
				const TSharedRef<FFaceState> ScratchState = Fixture.Tool->CopyFaceState();
				const int32 VariantBefore = ScratchState->GetHighFrequencyVariant();
				Fixture.Tool->SetEyelashesVariant(ScratchState, 1);
				UMetaHumanSkeletalMeshEditTool::FTeethVariantParams Teeth;
				Teeth.ToothLength = 1.0f;
				Fixture.Tool->SetTeethVariant(ScratchState, Teeth);
				// BRITTLE ASSUMPTION: the argument is a TEXTURE index but is chosen against a VARIANT value;
				// the TestNotEqual below holds only while the texture->variant mapping keeps index 1 and 2 on
				// distinct variants. If that mapping changes, re-derive the expected variant instead.
				Fixture.Tool->SetHighFrequencyVariantFromTextureIndex(ScratchState, VariantBefore == 1 ? 2 : 1);

				TestEventSequence(TEXT("Queries and state-only setters broadcast nothing"), Recorder, {});
				TestTrue(TEXT("The live face state is byte-identical"),
					SkelMeshToolTest::AreBuffersEqual(FaceBefore, SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState())));
				TestTrue(TEXT("The live body state is byte-identical"),
					SkelMeshToolTest::AreBuffersEqual(BodyBefore, SkelMeshToolTest::SerializeBodyState(*Fixture.Tool->GetBodyState())));

				// Read the variant back directly to show the setters wrote the caller's state.
				TestNotEqual(TEXT("The state-only setters wrote the caller's state"),
					ScratchState->GetHighFrequencyVariant(), VariantBefore);
			});

			It("ParametricFitToCompatibilityBody: silent no-op on a blendable body, full sequence otherwise", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				// The archetype body is blendable, so the first call is the no-op path.
				if (Fixture.Tool->GetBodyState()->GetMetaHumanBodyType() != EMetaHumanBodyType::BlendableBody)
				{
					AddError(TEXT("The archetype body is not blendable"));
					return;
				}

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				TestFalse(TEXT("A blendable body reports no fit"), Fixture.Tool->ParametricFitToCompatibilityBody());
				TestEventSequence(TEXT("The false path is silent"), Recorder, {});

				// Force a concrete body type. The fit must then run with the full sequence.
				Recorder.Reset();
				Fixture.Tool->SetMetaHumanBodyType(EMetaHumanBodyType::f_med_nrw, UMetaHumanSkeletalMeshEditTool::EBodyMeshUpdateMode::Minimal);
				TestEventSequence(TEXT("SetMetaHumanBodyType fires the coupled sequence"), Recorder,
					{ EEvent::BodyMeshUpdated, EEvent::FaceMeshUpdated, EEvent::BodyStateChanged, EEvent::FaceStateChanged });

				Recorder.Reset();
				TestTrue(TEXT("A concrete body fits back to blendable"), Fixture.Tool->ParametricFitToCompatibilityBody());
				TestEventSequence(TEXT("The fit reproduces then broadcasts"), Recorder,
					{ EEvent::BodyMeshUpdated, EEvent::FaceMeshUpdated, EEvent::BodyStateChanged, EEvent::FaceStateChanged });
				TestEqual(TEXT("The body type is blendable again"),
					static_cast<int32>(Fixture.Tool->GetBodyState()->GetMetaHumanBodyType()), static_cast<int32>(EMetaHumanBodyType::BlendableBody));
			});
		});

		Describe("Apply", [this]()
		{
			It("ApplyFaceState sets a copy and mirrors the state's evaluation settings", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				// Give the caller state distinctive settings through the state core. The tool-level setter
				// would modify the live state.
				const TSharedRef<FFaceState> Caller = Fixture.Tool->CopyFaceState();
				FMetaHumanSkelMeshToolFaceEvaluationSettings CallerSettings;
				CallerSettings.GlobalDelta = 0.5f;
				CallerSettings.HighFrequencyDelta = 0.75f;
				CallerSettings.HeadScale = 1.0f;
				StateOps::ApplyFaceEvaluationSettings(*Caller, CallerSettings);

				const FSharedBuffer CallerBytes = SkelMeshToolTest::SerializeFaceState(*Caller);

				Fixture.Tool->ApplyFaceState(Caller);

				// The stored state is byte-faithful, and the tool mirrored the state's settings.
				TestTrue(TEXT("The live face equals the caller's state"),
					SkelMeshToolTest::AreBuffersEqual(CallerBytes, SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState())));
				TestEqual(TEXT("GlobalDelta mirrored from the applied state"), Fixture.Tool->GetFaceEvaluationSettings().GlobalDelta, 0.5f);
				TestEqual(TEXT("HighFrequencyDelta mirrored from the applied state"), Fixture.Tool->GetFaceEvaluationSettings().HighFrequencyDelta, 0.75f);

				// The tool stores a copy: modifying the caller's state afterwards must not leak into live.
				FMetaHumanSkelMeshToolFaceEvaluationSettings Reverted;
				StateOps::ApplyFaceEvaluationSettings(*Caller, Reverted);
				if (!SkelMeshToolTest::BuffersDiffer(CallerBytes, SkelMeshToolTest::SerializeFaceState(*Caller)))
				{
					AddError(TEXT("The caller's state did not change after the apply"));
					return;
				}
				TestTrue(TEXT("The live face still holds the applied bytes (copy, not alias)"),
					SkelMeshToolTest::AreBuffersEqual(CallerBytes, SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState())));
			});

			It("ApplyBodyState never modifies the caller's state and honors the debug-bones out contract", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				const TSharedPtr<FBodyState> Caller = SkelMeshToolTest::RequireDistinctPreset(*this, *Fixture.Tool->GetBodyState());
				if (!Caller.IsValid())
				{
					return;
				}
				const FSharedBuffer CallerBytes = SkelMeshToolTest::SerializeBodyState(*Caller);
				if (!SkelMeshToolTest::BuffersDiffer(CallerBytes, SkelMeshToolTest::SerializeBodyState(*Fixture.Tool->GetBodyState())))
				{
					AddError(TEXT("The reshaped caller state does not differ from the live body"));
					return;
				}

				// bInEvaluateBodyPose=false: the out array must be emptied, so pre-seed a sentinel.
				TArray<FTransform> DebugBones;
				DebugBones.Add(FTransform::Identity);
				Fixture.Tool->ApplyBodyState(*Caller, UMetaHumanSkeletalMeshEditTool::EBodyMeshUpdateMode::Minimal, /*bInEvaluateBodyPose*/ false, DebugBones);

				TestEqual(TEXT("bInEvaluateBodyPose=false empties the out array"), DebugBones.Num(), 0);
				TestTrue(TEXT("The caller's state is byte-identical after the apply"),
					SkelMeshToolTest::AreBuffersEqual(CallerBytes, SkelMeshToolTest::SerializeBodyState(*Caller)));
				TestTrue(TEXT("The live body took the caller's bytes"),
					SkelMeshToolTest::AreBuffersEqual(CallerBytes, SkelMeshToolTest::SerializeBodyState(*Fixture.Tool->GetBodyState())));

				// bInEvaluateBodyPose=true: the out array is populated from the attached body mesh.
				Fixture.Tool->ApplyBodyState(*Caller, UMetaHumanSkeletalMeshEditTool::EBodyMeshUpdateMode::Minimal, /*bInEvaluateBodyPose*/ true, DebugBones);
				TestTrue(TEXT("bInEvaluateBodyPose=true yields debug bone transforms"), DebugBones.Num() > 0);
				TestTrue(TEXT("The caller's state is still byte-identical (the pose flag went to the copy)"),
					SkelMeshToolTest::AreBuffersEqual(CallerBytes, SkelMeshToolTest::SerializeBodyState(*Caller)));
			});

			It("ApplyBodyStateIfMeshDriven is a total no-op when the body mesh is pre-built", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				// The gate flag only enters through Initialize.
				FInitializedToolFixture Fixture = PrepareInitializedTool(/*bInBodyMeshDrivenByState*/ false);
				if (!Fixture.IsUsable())
				{
					return;
				}

				// A prebuilt (fixed mesh-set) body has NO body solver: the tool's live body state is
				// solver-less and every solver-backed accessor on it check()s. The caller's state is
				// therefore reshaped from the shared PARAMETRIC archetype, and the no-op is observed on
				// the recorder and the body MESH channel -- never by serializing or reshaping the tool's
				// own body state.
				TSharedPtr<FBodyState> ArchetypeState = SkelMeshToolTest::RequireArchetypeBodyState(*this);
				if (!ArchetypeState.IsValid())
				{
					return;
				}
				const TSharedPtr<FBodyState> Caller = SkelMeshToolTest::RequireDistinctPreset(*this, *ArchetypeState);
				if (!Caller.IsValid())
				{
					return;
				}

				const TArray<FVector3f> BodyLod0Before = SkelMeshToolTest::ReadLodModelVertices(Fixture.BodyMesh.Get(), 0);
				if (BodyLod0Before.IsEmpty())
				{
					AddError(TEXT("The created body mesh has no LOD0 vertices"));
					return;
				}

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				Fixture.Tool->ApplyBodyStateIfMeshDriven(*Caller, UMetaHumanSkeletalMeshEditTool::EBodyMeshUpdateMode::Full);

				TestEventSequence(TEXT("The prebuilt-body gate is silent"), Recorder, {});
				TestTrue(TEXT("The prebuilt body mesh is untouched"),
					SkelMeshToolTest::CompareVertices(BodyLod0Before, SkelMeshToolTest::ReadLodModelVertices(Fixture.BodyMesh.Get(), 0), UntouchedTolerance));
			});
		});

		Describe("Commit", [this]()
		{
			It("Committing a clean tool is a silent no-op on every commit function", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				const FSharedBuffer CommittedFace = Fixture.Tool->GetCommittedState().FaceStateData;
				const FSharedBuffer CommittedBody = Fixture.Tool->GetCommittedState().BodyStateData;

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				Fixture.Tool->CommitBodyStateAndAdaptFaceState();
				Fixture.Tool->Commit();

				TestEventSequence(TEXT("No OnCommitted on a clean tool"), Recorder, {});
				TestTrue(TEXT("The committed face bytes are untouched"),
					SkelMeshToolTest::AreBuffersEqual(CommittedFace, Fixture.Tool->GetCommittedState().FaceStateData));
				TestTrue(TEXT("The committed body bytes are untouched"),
					SkelMeshToolTest::AreBuffersEqual(CommittedBody, Fixture.Tool->GetCommittedState().BodyStateData));
			});

			It("Commit on a face-only edit persists the face and the evaluation settings", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				const FSharedBuffer BaselineFace = Fixture.Tool->GetCommittedState().FaceStateData;
				const FSharedBuffer BaselineBody = Fixture.Tool->GetCommittedState().BodyStateData;

				// A settings apply dirties the face and gives the commit a settings side effect to persist.
				FMetaHumanSkelMeshToolFaceEvaluationSettings Settings;
				Settings.GlobalDelta = 0.5f;
				Fixture.Tool->ApplyFaceEvaluationSettings(Settings);

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				Fixture.Tool->Commit();

				const UMetaHumanSkeletalMeshEditTool::FEditState& Committed = Fixture.Tool->GetCommittedState();
				TestTrue(TEXT("The committed face bytes changed"), SkelMeshToolTest::BuffersDiffer(BaselineFace, Committed.FaceStateData));
				TestTrue(TEXT("The committed face equals the live face"),
					SkelMeshToolTest::AreBuffersEqual(Committed.FaceStateData, SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState())));
				TestEqual(TEXT("The evaluation settings were persisted"), Committed.FaceEvaluationSettings.GlobalDelta, 0.5f);
				TestTrue(TEXT("The body half is untouched"), SkelMeshToolTest::AreBuffersEqual(BaselineBody, Committed.BodyStateData));
				TestEventSequence(TEXT("Exactly one OnCommitted"), Recorder, { EEvent::Committed });

				// The dirty flag cleared: a second commit is silent.
				Recorder.Reset();
				Fixture.Tool->Commit();
				TestEventSequence(TEXT("A second Commit is a no-op"), Recorder, {});
			});

			It("Commit triggers a single OnCommitted", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				const FSharedBuffer BaselineFace = Fixture.Tool->GetCommittedState().FaceStateData;
				const FSharedBuffer BaselineBody = Fixture.Tool->GetCommittedState().BodyStateData;

				// One body edit dirties both halves.
				if (!DriveBodyConstraintEdit(Fixture.Tool.Get()))
				{
					return;
				}

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				Fixture.Tool->Commit();

				const UMetaHumanSkeletalMeshEditTool::FEditState& Committed = Fixture.Tool->GetCommittedState();
				TestTrue(TEXT("The committed body bytes changed"), SkelMeshToolTest::BuffersDiffer(BaselineBody, Committed.BodyStateData));
				TestTrue(TEXT("The committed face bytes changed"), SkelMeshToolTest::BuffersDiffer(BaselineFace, Committed.FaceStateData));
				TestTrue(TEXT("The committed face equals the live face"), SkelMeshToolTest::AreBuffersEqual(Committed.FaceStateData, SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState())));
				TestTrue(TEXT("The committed body equals the live body"), SkelMeshToolTest::AreBuffersEqual(Committed.BodyStateData, SkelMeshToolTest::SerializeBodyState(*Fixture.Tool->GetBodyState())));
				TestEventSequence(TEXT("Exactly one OnCommitted for the combined commit"), Recorder, { EEvent::Committed });

				// Fully clean afterwards.
				Recorder.Reset();
				Fixture.Tool->Commit();
				TestEventSequence(TEXT("A follow-up Commit is a no-op"), Recorder, {});
			});
		});

		Describe("Interactive edit", [this]()
		{
			It("Begin -> drag -> end commits exactly the touched face", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				const FSharedBuffer BaselineFace = Fixture.Tool->GetCommittedState().FaceStateData;
				const FSharedBuffer BaselineBody = Fixture.Tool->GetCommittedState().BodyStateData;

				Fixture.Tool->BeginInteraction();
				if (!DriveFaceGizmoEdit(Fixture.Tool.Get()))
				{
					return;
				}

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				Fixture.Tool->EndInteraction();

				const UMetaHumanSkeletalMeshEditTool::FEditState& Committed = Fixture.Tool->GetCommittedState();
				TestEventSequence(TEXT("EndInteraction commits once"), Recorder, { EEvent::Committed });
				TestTrue(TEXT("The face half was committed"),
					SkelMeshToolTest::AreBuffersEqual(Committed.FaceStateData, SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState())));
				TestTrue(TEXT("The committed face bytes changed"), SkelMeshToolTest::BuffersDiffer(BaselineFace, Committed.FaceStateData));
				TestTrue(TEXT("The untouched body half stayed the baseline"),
					SkelMeshToolTest::AreBuffersEqual(BaselineBody, Committed.BodyStateData));
			});

			It("Begin -> drag -> cancel restores the snapshot without touching the committed slot", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				const FSharedBuffer PreBeginFace = SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState());
				const FSharedBuffer BaselineCommittedFace = Fixture.Tool->GetCommittedState().FaceStateData;
				const TArray<FVector3f> BaselineFaceLod0 = SkelMeshToolTest::ReadLodModelVertices(Fixture.Meshes.FaceMesh.Get(), 0);

				Fixture.Tool->BeginInteraction();
				if (!DriveFaceGizmoEdit(Fixture.Tool.Get()))
				{
					return;
				}
				if (!SkelMeshToolTest::VerticesDiffer(BaselineFaceLod0, SkelMeshToolTest::ReadLodModelVertices(Fixture.Meshes.FaceMesh.Get(), 0), ChangedTolerance))
				{
					AddError(TEXT("The drag did not move the face mesh"));
					return;
				}

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				Fixture.Tool->CancelInteraction();

				TestEventSequence(TEXT("Cancel reproduces both meshes then fires the state pair"), Recorder,
					{ EEvent::BodyMeshUpdated, EEvent::FaceMeshUpdated, EEvent::BodyStateChanged, EEvent::FaceStateChanged });
				TestTrue(TEXT("The live face is byte-identical to the pre-Begin snapshot"),
					SkelMeshToolTest::AreBuffersEqual(PreBeginFace, SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState())));

				// Compute the delta before formatting it; function argument evaluation order is not guaranteed.
				
				float RestoreDelta = 0.0f;
				const bool bMeshRestored = SkelMeshToolTest::CompareVertices(BaselineFaceLod0, SkelMeshToolTest::ReadLodModelVertices(Fixture.Meshes.FaceMesh.Get(), 0), RestoredTolerance, RestoreDelta);
				TestTrue(FString::Printf(TEXT("The face mesh was reproduced back to the baseline (max delta %f)"), RestoreDelta), bMeshRestored);
				TestTrue(TEXT("The committed slot is untouched"),
					SkelMeshToolTest::AreBuffersEqual(BaselineCommittedFace, Fixture.Tool->GetCommittedState().FaceStateData));

				// By design, pinned (see CancelInteraction): the dirty flags stay conservatively set, so
				// the next Commit fires with byte-identical content rather than risk dropping a
				// slipped-through edit.
				Recorder.Reset();
				Fixture.Tool->Commit();
				TestEventSequence(TEXT("A post-Cancel Commit still fires"), Recorder, { EEvent::Committed });
				TestTrue(TEXT("The byte-identical commit did not change the committed bytes"),
					SkelMeshToolTest::AreBuffersEqual(BaselineCommittedFace, Fixture.Tool->GetCommittedState().FaceStateData));
			});

			It("Cancel without Begin is a total no-op", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				const FSharedBuffer FaceBefore = SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState());
				const FSharedBuffer BodyBefore = SkelMeshToolTest::SerializeBodyState(*Fixture.Tool->GetBodyState());

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				Fixture.Tool->CancelInteraction();

				TestEventSequence(TEXT("Cancel without Begin broadcasts nothing"), Recorder, {});
				TestTrue(TEXT("The live face state is byte-identical"),
					SkelMeshToolTest::AreBuffersEqual(FaceBefore, SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState())));
				TestTrue(TEXT("The live body state is byte-identical"),
					SkelMeshToolTest::AreBuffersEqual(BodyBefore, SkelMeshToolTest::SerializeBodyState(*Fixture.Tool->GetBodyState())));
			});
		});

		Describe("Landmarks and gizmo bounds", [this]()
		{
			It("AddFaceLandmark and RemoveFaceLandmark broadcast a state change and return evaluated landmarks", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				int32 FreeVertex = INDEX_NONE;
				for (int32 VertexIndex = 0; VertexIndex < 128; ++VertexIndex)
				{
					if (!Fixture.Tool->HasFaceLandmark(VertexIndex))
					{
						FreeVertex = VertexIndex;
						break;
					}
				}
				if (FreeVertex == INDEX_NONE)
				{
					AddError(TEXT("The first 128 face vertices all carry landmarks; the fixture cannot add one"));
					return;
				}

				const int32 NumBefore = Fixture.Tool->GetFaceLandmarks().Num();

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				const TArray<FVector3f> AfterAdd = Fixture.Tool->AddFaceLandmark(FreeVertex);
				TestEventSequence(TEXT("Add broadcasts a state change only (no mesh update)"), Recorder, { EEvent::FaceStateChanged });
				// Symmetry can add the mirrored counterpart too, so the count grows by one or two.
				TestTrue(FString::Printf(TEXT("Add grew the landmark count (%i -> %i)"), NumBefore, AfterAdd.Num()), AfterAdd.Num() > NumBefore);
				TestTrue(TEXT("HasFaceLandmark reports the added vertex"), Fixture.Tool->HasFaceLandmark(FreeVertex));

				Recorder.Reset();
				Fixture.Tool->Commit();
				TestEventSequence(TEXT("The landmark add marked the face half dirty"), Recorder, { EEvent::Committed });

				Recorder.Reset();
				const TArray<FVector3f> AfterRemove = Fixture.Tool->RemoveFaceLandmark(AfterAdd.Num() - 1);
				TestEventSequence(TEXT("Remove broadcasts a state change only (no mesh update)"), Recorder, { EEvent::FaceStateChanged });
				// Symmetry can remove the mirrored counterpart too, so the count shrinks by one or two.
				TestTrue(FString::Printf(TEXT("Remove shrank the landmark count (%i -> %i)"), AfterAdd.Num(), AfterRemove.Num()), AfterRemove.Num() < AfterAdd.Num());
			});

			It("ResetFaceNeckRegion applies the reset state then refits the neck from the body", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				Fixture.Tool->ResetFaceNeckRegion();

				// ApplyFaceState fires the first mesh-updated/state-changed pair. The face-from-body neck
				// refit fires the second.
				TestEventSequence(TEXT("Reset applies the state then refits the neck"), Recorder,
					{ EEvent::FaceMeshUpdated, EEvent::FaceStateChanged, EEvent::FaceMeshUpdated, EEvent::FaceStateChanged });

				Recorder.Reset();
				Fixture.Tool->Commit();
				TestEventSequence(TEXT("The neck reset marked the face half dirty"), Recorder, { EEvent::Committed });
			});

			It("Gizmo bounds contain the current gizmo values", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				if (Fixture.Tool->GetFaceGizmos().IsEmpty())
				{
					AddError(TEXT("The tool reported no face gizmos"));
					return;
				}

				FVector3f MinPosition, MaxPosition;
				Fixture.Tool->GetFaceGizmoPositionBounds(0, MinPosition, MaxPosition, /*InBBoxReduction*/ 0.2f, /*bInExpandToCurrent*/ true);

				FVector3f Position;
				Fixture.Tool->GetFaceState()->GetGizmoPosition(0, Position);
				TestTrue(TEXT("The current gizmo position sits inside the expanded position bounds"),
					Position.X >= MinPosition.X - UE_KINDA_SMALL_NUMBER && Position.X <= MaxPosition.X + UE_KINDA_SMALL_NUMBER &&
					Position.Y >= MinPosition.Y - UE_KINDA_SMALL_NUMBER && Position.Y <= MaxPosition.Y + UE_KINDA_SMALL_NUMBER &&
					Position.Z >= MinPosition.Z - UE_KINDA_SMALL_NUMBER && Position.Z <= MaxPosition.Z + UE_KINDA_SMALL_NUMBER);

				FVector3f MinRotation, MaxRotation;
				Fixture.Tool->GetFaceGizmoRotationBounds(0, MinRotation, MaxRotation, /*bInExpandToCurrent*/ true);

				FVector3f Rotation;
				Fixture.Tool->GetFaceState()->GetGizmoRotation(0, Rotation);
				TestTrue(TEXT("The current gizmo rotation sits inside the expanded rotation bounds"),
					Rotation.X >= MinRotation.X - UE_KINDA_SMALL_NUMBER && Rotation.X <= MaxRotation.X + UE_KINDA_SMALL_NUMBER &&
					Rotation.Y >= MinRotation.Y - UE_KINDA_SMALL_NUMBER && Rotation.Y <= MaxRotation.Y + UE_KINDA_SMALL_NUMBER &&
					Rotation.Z >= MinRotation.Z - UE_KINDA_SMALL_NUMBER && Rotation.Z <= MaxRotation.Z + UE_KINDA_SMALL_NUMBER);

				float MinScale = 0.0f;
				float MaxScale = 0.0f;
				Fixture.Tool->GetFaceGizmoScaleBounds(0, MinScale, MaxScale, /*bInExpandToCurrent*/ true);

				float Scale = 0.0f;
				Fixture.Tool->GetFaceState()->GetGizmoScale(0, Scale);
				TestTrue(TEXT("The current gizmo scale sits inside the expanded scale bounds"),
					Scale >= MinScale - UE_KINDA_SMALL_NUMBER && Scale <= MaxScale + UE_KINDA_SMALL_NUMBER);
			});

			It("SetTransactionLabel leaves the commit path intact", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				Fixture.Tool->SetTransactionLabel(NSLOCTEXT("MetaHumanSkeletalMeshEditToolSpec", "CustomLabel", "Custom Edit Label"));
				if (!DriveFaceGizmoEdit(Fixture.Tool.Get()))
				{
					return;
				}

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				Fixture.Tool->Commit();
				TestEventSequence(TEXT("Commit fires with a custom transaction label installed"), Recorder, { EEvent::Committed });

				// An empty label falls back to the default per-commit labels.
				Fixture.Tool->SetTransactionLabel(FText::GetEmpty());
				if (!DriveFaceGizmoEdit(Fixture.Tool.Get()))
				{
					return;
				}

				Recorder.Reset();
				Fixture.Tool->Commit();
				TestEventSequence(TEXT("Commit fires after clearing the label"), Recorder, { EEvent::Committed });
			});

			It("Commit with a label does not change the session label", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				const FText SessionLabel = NSLOCTEXT("MetaHumanSkeletalMeshEditToolSpec", "SessionLabel", "Session Edit Label");
				const FText OneShotLabel = NSLOCTEXT("MetaHumanSkeletalMeshEditToolSpec", "OneShotLabel", "One-Shot Edit Label");
				Fixture.Tool->SetTransactionLabel(SessionLabel);
				if (!DriveFaceGizmoEdit(Fixture.Tool.Get()))
				{
					return;
				}

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				Fixture.Tool->Commit(OneShotLabel);
				TestEventSequence(TEXT("Commit fires with a one-shot transaction label"), Recorder, { EEvent::Committed });
				TestTrue(TEXT("A labeled commit leaves the session label unchanged"), Fixture.Tool->GetTransactionLabel().EqualTo(SessionLabel));
			});
		});

		Describe("Undo and revert", [this]()
		{
			It("RevertToCommitted discards live divergence and reproduces the meshes", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FInitializedToolFixture Fixture = PrepareInitializedTool();
				if (!Fixture.IsUsable())
				{
					return;
				}

				// Revert before capturing baselines so meshes use their reproduced form.
				// Face restoration deserializes committed data and restores body context without another neck adaptation.
				Fixture.Tool->RevertToCommitted();
				const TArray<FVector3f> BaselineFaceLod0 = SkelMeshToolTest::ReadLodModelVertices(Fixture.FaceMesh.Get(), 0);
				const FSharedBuffer BaselineFaceState = SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState());

				if (!DriveFaceGizmoEdit(Fixture.Tool.Get()))
				{
					return;
				}
				if (!SkelMeshToolTest::VerticesDiffer(BaselineFaceLod0, SkelMeshToolTest::ReadLodModelVertices(Fixture.FaceMesh.Get(), 0), ChangedTolerance))
				{
					AddError(TEXT("The drag did not move the face mesh"));
					return;
				}

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				Fixture.Tool->RevertToCommitted();

				// The reproduces broadcast MeshUpdated as always (the reproduction helpers are the sole
				// MeshUpdated broadcasters), then the state pair. No OnCommitted -- the header contract
				// excludes RevertToCommitted.
				TestEventSequence(TEXT("Revert reproduces both meshes then fires the state pair"), Recorder,
					{ EEvent::BodyMeshUpdated, EEvent::FaceMeshUpdated, EEvent::BodyStateChanged, EEvent::FaceStateChanged });
				TestTrue(TEXT("The live face deserialized back to the committed form"),
					SkelMeshToolTest::AreBuffersEqual(BaselineFaceState, SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState())));

				// Compute the delta before formatting it; function argument evaluation order is not guaranteed.
				float RestoreDelta = 0.0f;
				const bool bMeshRestored = SkelMeshToolTest::CompareVertices(BaselineFaceLod0, SkelMeshToolTest::ReadLodModelVertices(Fixture.FaceMesh.Get(), 0), RestoredTolerance, RestoreDelta);
				TestTrue(FString::Printf(TEXT("The face mesh was reproduced back to the baseline (max delta %f)"), RestoreDelta), bMeshRestored);

				// The revert also cleared the dirty flags.
				Recorder.Reset();
				Fixture.Tool->Commit();
				TestEventSequence(TEXT("Commit after a revert is a no-op"), Recorder, {});
			});

			It("PostEditUndo reconciles live back to the committed slot and fires OnCommitted last", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FInitializedToolFixture Fixture = PrepareInitializedTool();
				if (!Fixture.IsUsable())
				{
					return;
				}

				// Commit an edit, then diverge live again. The reconcile must land on the committed content.
				// Calling PostEditUndo directly avoids depending on the editor transaction buffer.
				if (!DriveFaceGizmoEdit(Fixture.Tool.Get()))
				{
					return;
				}
				Fixture.Tool->Commit();
				const FSharedBuffer CommittedFace = Fixture.Tool->GetCommittedState().FaceStateData;

				if (!DriveFaceGizmoEdit(Fixture.Tool.Get()))
				{
					return;
				}
				if (!SkelMeshToolTest::BuffersDiffer(CommittedFace, SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState())))
				{
					AddError(TEXT("Live did not diverge from the committed slot"));
					return;
				}

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				Fixture.Tool->PostEditUndo();

				TestEventSequence(TEXT("PostEditUndo reconciles then fires OnCommitted last"), Recorder,
					{ EEvent::BodyMeshUpdated, EEvent::FaceMeshUpdated, EEvent::BodyStateChanged, EEvent::FaceStateChanged, EEvent::Committed });
				// Compare restored serialized bytes exactly; reconciliation restores body context without repeating neck
				// adaptation.
				TestTrue(TEXT("The live face equals the committed content"),
					SkelMeshToolTest::AreBuffersEqual(CommittedFace, SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState())));

				// The reconcile cleared the dirty flags.
				Recorder.Reset();
				Fixture.Tool->Commit();
				TestEventSequence(TEXT("Commit after the reconcile is a no-op"), Recorder, {});
			});
		});

		Describe("Import fit and conform", [this]()
		{
			It("ConformHead: rejects a target without a head and leaves the live face alone", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				const FSharedBuffer FaceBefore = SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState());

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				// A caller can hand over a map with no head, which nothing can conform.
				AddExpectedError(TEXT("must contain a head mesh entry"), EAutomationExpectedErrorFlags::Contains, 1);
				TMap<FName, TArray<FVector3f>> NoHead;
				NoHead.Add(SkelMeshToolTest::LeftEyePartName).SetNumZeroed(4);

				FFitToTargetOptions Options;
				Options.AlignmentOptions = EAlignmentOptions::None;

				TestFalse(TEXT("A target without a head is rejected"), Fixture.Tool->ConformHead(NoHead, Options));
				TestEventSequence(TEXT("The guard path is silent"), Recorder, {});
				TestTrue(TEXT("The live face is untouched"),
					SkelMeshToolTest::AreBuffersEqual(FaceBefore, SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState())));
			});

			It("ConformFromTemplate: the fitted state is set through ApplyFaceState", [this]()
			{
				// A successful conform installs through ApplyFaceState, so the mesh update and state broadcast pair up.
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				const UMetaHumanSkeletalMeshEditToolConfig* TestConfig = SkelMeshToolTest::GetSharedTestIdentityConfig();
				USkeletalMesh* ArchetypeMesh = TestConfig ? TestConfig->FaceArchetypeMesh.LoadSynchronous() : nullptr;
				if (!ArchetypeMesh)
				{
					SkelMeshToolTest::SkipRow(*this, TEXT("the shared test config has no loadable face archetype mesh"));
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				UMetaHumanSkeletalMeshEditTool::FConformFromTemplateParams Params;
				Params.HeadMesh = ArchetypeMesh;
				Params.AlignmentOptions = EAlignmentOptions::None;

				const UMetaHumanSkeletalMeshEditTool::FConformFromTemplateResult Result = Fixture.Tool->ConformFromTemplate(Params);
				SkelMeshToolTest::TestImportErrorCode(*this, TEXT("Self-conform"),
					Result.HeadStatus, UMetaHumanSkeletalMeshEditTool::EImportErrorCode::Success);

				// Parametric fixture, so one face mutation; a fixed-body character would add a second for the neck.
				TestEventSequence(TEXT("The fitted state set through ApplyFaceState"), Recorder, { EEvent::FaceMeshUpdated, EEvent::FaceStateChanged });
			});

			It("ConformFromTemplate: conforming the archetype to itself leaves the head where it was", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				const UMetaHumanSkeletalMeshEditToolConfig* TestConfig = SkelMeshToolTest::GetSharedTestIdentityConfig();
				USkeletalMesh* ArchetypeMesh = TestConfig ? TestConfig->FaceArchetypeMesh.LoadSynchronous() : nullptr;
				if (!ArchetypeMesh)
				{
					SkelMeshToolTest::SkipRow(*this, TEXT("the shared test config has no loadable face archetype mesh to conform against"));
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				const TArray<FVector3f> Before = Fixture.Tool->CopyFaceState()->Evaluate().Vertices;

				// Full alignment on purpose: the solve is where a coordinate-conversion error would surface.
				UMetaHumanSkeletalMeshEditTool::FConformFromTemplateParams Params;
				Params.HeadMesh = ArchetypeMesh;
				Params.AlignmentOptions = EAlignmentOptions::ScalingRotationTranslation;

				const UMetaHumanSkeletalMeshEditTool::FConformFromTemplateResult Result = Fixture.Tool->ConformFromTemplate(Params);
				TestTrue(TEXT("The head pass was attempted"), Result.bHeadAttempted);
				TestFalse(TEXT("No body template means no body pass"), Result.bBodyAttempted);
				SkelMeshToolTest::TestImportErrorCode(*this, TEXT("Conforming the archetype to itself"),
					Result.HeadStatus, UMetaHumanSkeletalMeshEditTool::EImportErrorCode::Success);
				if (Result.HeadStatus != UMetaHumanSkeletalMeshEditTool::EImportErrorCode::Success)
				{
					return;
				}

				const TArray<FVector3f> After = Fixture.Tool->CopyFaceState()->Evaluate().Vertices;
				TestEqual(TEXT("The conformed state evaluates to the same vertex count"), After.Num(), Before.Num());
				if (After.Num() != Before.Num())
				{
					return;
				}

				// The template IS this character's archetype, so a correct conform barely moves it.
				float MaxDelta = 0.0f;
				const bool bStayedPut = SkelMeshToolTest::CompareVertices(Before, After, 1.0f, MaxDelta);
				TestTrue(FString::Printf(TEXT("Conforming the archetype to itself does not move it (max %f cm)"), MaxDelta), bStayedPut);

				if (!bStayedPut)
				{
					// A smaller Y-negated delta means the head was reflected, i.e. the solver's coordinate space.
					TArray<FVector3f> MirroredAfter = After;
					for (FVector3f& Vertex : MirroredAfter)
					{
						Vertex.Y = -Vertex.Y;
					}

					float MirrorDelta = 0.0f;
					SkelMeshToolTest::CompareVertices(Before, MirroredAfter, 1.0f, MirrorDelta);
					AddError(FString::Printf(
						TEXT("Mirror check: as-is max %f cm, Y-negated max %f cm. A smaller Y-negated delta means the head was reflected, which points at the DNA coordinate space handed to the solver rather than at the fit."),
						MaxDelta, MirrorDelta));
				}
			});

			It("ConformFromTemplate: conforming the archetype DNA to itself leaves the head where it was", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				const UMetaHumanSkeletalMeshEditToolConfig* TestConfig = SkelMeshToolTest::GetSharedTestIdentityConfig();
				UDNA* ArchetypeDna = TestConfig ? TestConfig->FaceArchetypeDna.LoadSynchronous() : nullptr;
				if (!ArchetypeDna || !ArchetypeDna->GetDNAReader().IsValid())
				{
					SkelMeshToolTest::SkipRow(*this, TEXT("the shared test config has no loadable face archetype DNA to conform against"));
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				const TArray<FVector3f> Before = Fixture.Tool->CopyFaceState()->Evaluate().Vertices;

				UMetaHumanSkeletalMeshEditTool::FConformFromTemplateParams Params;
				Params.HeadMesh = ArchetypeDna;
				Params.AlignmentOptions = EAlignmentOptions::ScalingRotationTranslation;

				const UMetaHumanSkeletalMeshEditTool::FConformFromTemplateResult Result = Fixture.Tool->ConformFromTemplate(Params);
				TestTrue(TEXT("The head pass was attempted"), Result.bHeadAttempted);
				TestFalse(TEXT("No body template means no body pass"), Result.bBodyAttempted);
				SkelMeshToolTest::TestImportErrorCode(*this, TEXT("Conforming the archetype DNA to itself"),
					Result.HeadStatus, UMetaHumanSkeletalMeshEditTool::EImportErrorCode::Success);
				if (Result.HeadStatus != UMetaHumanSkeletalMeshEditTool::EImportErrorCode::Success)
				{
					return;
				}

				const TArray<FVector3f> After = Fixture.Tool->CopyFaceState()->Evaluate().Vertices;
				TestEqual(TEXT("The conformed state evaluates to the same vertex count"), After.Num(), Before.Num());
				if (After.Num() != Before.Num())
				{
					return;
				}

				// The template IS this character's archetype DNA. A double coordinate swizzle in the head DNA
				// extractor (UDNA is already UE-space; FitToTarget converts) would mirror the result.
				float MaxDelta = 0.0f;
				const bool bStayedPut = SkelMeshToolTest::CompareVertices(Before, After, 1.0f, MaxDelta);
				TestTrue(FString::Printf(TEXT("Conforming the archetype DNA to itself does not move it (max %f cm)"), MaxDelta), bStayedPut);
			});

			It("ConformFromTemplate: a DNA head with a skeletal body both fit", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				const UMetaHumanSkeletalMeshEditToolConfig* TestConfig = SkelMeshToolTest::GetSharedTestIdentityConfig();
				UDNA* ArchetypeHeadDna = TestConfig ? TestConfig->FaceArchetypeDna.LoadSynchronous() : nullptr;
				USkeletalMesh* ArchetypeBodyMesh = TestConfig ? TestConfig->BodyArchetypeMesh.LoadSynchronous() : nullptr;
				if (!ArchetypeHeadDna || !ArchetypeHeadDna->GetDNAReader().IsValid())
				{
					SkelMeshToolTest::SkipRow(*this, TEXT("the shared test config has no loadable face archetype DNA"));
					return;
				}
				if (!ArchetypeBodyMesh)
				{
					SkelMeshToolTest::SkipRow(*this, TEXT("the shared test config has no loadable body archetype mesh"));
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				// Mixed types must not be rejected: the body pass gathers its own vertices and scatters the DNA head.
				UMetaHumanSkeletalMeshEditTool::FConformFromTemplateParams Params;
				Params.HeadMesh = ArchetypeHeadDna;
				Params.BodyMesh = ArchetypeBodyMesh;

				const UMetaHumanSkeletalMeshEditTool::FConformFromTemplateResult Result = Fixture.Tool->ConformFromTemplate(Params);
				TestTrue(TEXT("The head pass was attempted"), Result.bHeadAttempted);
				TestTrue(TEXT("The body pass was attempted"), Result.bBodyAttempted);
				SkelMeshToolTest::TestImportErrorCode(*this, TEXT("Conforming a DNA head"),
					Result.HeadStatus, UMetaHumanSkeletalMeshEditTool::EImportErrorCode::Success);
				SkelMeshToolTest::TestImportErrorCode(*this, TEXT("Conforming a skeletal body against a DNA head"),
					Result.BodyStatus, UMetaHumanSkeletalMeshEditTool::EImportErrorCode::Success);
				TestTrue(TEXT("At least one part changed the live state"), Result.bAnyChangeApplied);
			});

			It("ImportFromTemplateMeshes rejects an invalid template before touching anything", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				const FSharedBuffer FaceBefore = SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState());

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				// A garbage-flagged object is the representable invalid template. Any concrete class works
				// as the stand-in. The bare UObject class is abstract and cannot be constructed.
				AddExpectedError(TEXT("invalid template mesh"), EAutomationExpectedErrorFlags::Contains, 1);
				UObject* GarbageTemplate = NewObject<UMetaHumanSkeletalMeshEditTool>(GetTransientPackage());
				GarbageTemplate->MarkAsGarbage();

				UMetaHumanSkeletalMeshEditTool::FConformFromTemplateParams GarbageParams;
				GarbageParams.HeadMesh = GarbageTemplate;
				SkelMeshToolTest::TestImportErrorCode(*this, TEXT("Garbage template"),
					Fixture.Tool->ConformFromTemplate(GarbageParams).HeadStatus,
					UMetaHumanSkeletalMeshEditTool::EImportErrorCode::InvalidHeadMesh);

				TestEventSequence(TEXT("The guard path is silent"), Recorder, {});
				TestTrue(TEXT("The live face is untouched"),
					SkelMeshToolTest::AreBuffersEqual(FaceBefore, SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState())));
			});

			It("ConformBody applies on success and leaves the live body untouched on failure", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				// Build a real conform target from the body archetype DNA.
				TArray<FVector3f> TargetVertices;
				SkelMeshToolTest::TestImportErrorCode(*this, TEXT("Conform target extraction"),
					Fixture.Tool->GetMeshForBodyConforming(SharedModels->BodyArchetypeDna.ToSharedRef(), nullptr, TargetVertices),
					UMetaHumanSkeletalMeshEditTool::EImportErrorCode::Success);
				TArray<FVector3f> JointTranslations;
				TArray<FVector3f> JointRotations;
				SkelMeshToolTest::TestImportErrorCode(*this, TEXT("Conform joints extraction"),
					Fixture.Tool->GetJointsForBodyConforming(SharedModels->BodyArchetypeDna.ToSharedRef(), JointTranslations, JointRotations),
					UMetaHumanSkeletalMeshEditTool::EImportErrorCode::Success);
				if (TargetVertices.IsEmpty() || JointRotations.IsEmpty())
				{
					AddError(TEXT("The conforming extraction returned no data"));
					return;
				}

				// A rejected conform must leave the live body unchanged.
				AddExpectedError(TEXT("no target vertices supplied"), EAutomationExpectedErrorFlags::Contains, 1);
				const FSharedBuffer BodyBeforeFailure = SkelMeshToolTest::SerializeBodyState(*Fixture.Tool->GetBodyState());
				TestFalse(TEXT("An empty conform target is rejected"),
					Fixture.Tool->ConformBody(TArray<FVector3f>(), TArray<FVector3f>(), /*bInRepose*/ true, /*bInEstimateJointsFromMesh*/ false));
				TestTrue(TEXT("The failed conform left the live body untouched"),
					SkelMeshToolTest::AreBuffersEqual(BodyBeforeFailure, SkelMeshToolTest::SerializeBodyState(*Fixture.Tool->GetBodyState())));

				TestTrue(TEXT("The conform succeeds"),
					Fixture.Tool->ConformBody(TargetVertices, JointRotations, /*bInRepose*/ true, /*bInEstimateJointsFromMesh*/ false));

				// Same failure contract as the conform above.
				AddExpectedError(TEXT("Cannot set body joints"), EAutomationExpectedErrorFlags::Contains, 1);
				const FSharedBuffer BodyBeforeJoints = SkelMeshToolTest::SerializeBodyState(*Fixture.Tool->GetBodyState());
				TestFalse(TEXT("Empty joint arrays are rejected"),
					Fixture.Tool->SetBodyJoints(TArray<FVector3f>(), TArray<FVector3f>(), /*bInImportHelperJoints*/ true));
				TestTrue(TEXT("The failed joints call left the live body untouched"),
					SkelMeshToolTest::AreBuffersEqual(BodyBeforeJoints, SkelMeshToolTest::SerializeBodyState(*Fixture.Tool->GetBodyState())));
			});

			It("ParametricFitToDnaBody: silent guard without body DNA, one folded apply on success", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				// No body DNA in the edit state: false, silent, live body untouched.
				const FSharedBuffer BodyBeforeFit = SkelMeshToolTest::SerializeBodyState(*Fixture.Tool->GetBodyState());
				TestFalse(TEXT("No body DNA reports false"),
					Fixture.Tool->ParametricFitToDnaBody(UMetaHumanSkeletalMeshEditTool::FEditState()));
				TestEventSequence(TEXT("The guard path is silent"), Recorder, {});
				TestTrue(TEXT("The failed fit left the live body untouched"),
					SkelMeshToolTest::AreBuffersEqual(BodyBeforeFit, SkelMeshToolTest::SerializeBodyState(*Fixture.Tool->GetBodyState())));

				// Success: the archetype body DNA as the edit-state buffer. The fit runs exactly one full
				// apply and folds the blendable body type into the result before applying.
				UMetaHumanSkeletalMeshEditTool::FIdentityModelInitParams DnaPaths;
				if (!SkelMeshToolTest::ResolveIdentityModelInitParams(DnaPaths))
				{
					AddError(TEXT("Failed to resolve the DNA paths"));
					return;
				}
				UMetaHumanSkeletalMeshEditTool::FEditState WithBodyDna;
				WithBodyDna.bHasBodyDNA = true;
				if (!FFileHelper::LoadFileToArray(WithBodyDna.BodyDNABuffer, *DnaPaths.BodyArchetypeDnaPath))
				{
					AddError(TEXT("Failed to load the body archetype DNA bytes"));
					return;
				}

				Recorder.Reset();
				TestTrue(TEXT("The parametric fit succeeds"), Fixture.Tool->ParametricFitToDnaBody(WithBodyDna));
				TestEventSequence(TEXT("Exactly one full apply"), Recorder,
					{ EEvent::BodyMeshUpdated, EEvent::FaceMeshUpdated, EEvent::BodyStateChanged, EEvent::FaceStateChanged });

				TestEqual(TEXT("The blendable body type was folded into the live body"),
					static_cast<int32>(Fixture.Tool->GetBodyState()->GetMetaHumanBodyType()), static_cast<int32>(EMetaHumanBodyType::BlendableBody));
				TestTrue(TEXT("The successful fit changed the live body"),
					!SkelMeshToolTest::AreBuffersEqual(BodyBeforeFit, SkelMeshToolTest::SerializeBodyState(*Fixture.Tool->GetBodyState())));
			});

			It("SetToTargetPosedState: an empty buffer is rejected silently; a valid one runs both applies", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				const FSharedBuffer FaceBefore = SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState());
				const FSharedBuffer BodyBefore = SkelMeshToolTest::SerializeBodyState(*Fixture.Tool->GetBodyState());

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				// A corrupt buffer is accepted by the decoder, so the empty buffer is the only deterministic
				// reject.
				TestFalse(TEXT("An empty posed buffer is rejected"), Fixture.Tool->SetToTargetPosedState(FSharedBuffer()));
				TestEventSequence(TEXT("The rejected buffer is silent"), Recorder, {});
				TestTrue(TEXT("The live face is untouched"),
					SkelMeshToolTest::AreBuffersEqual(FaceBefore, SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState())));
				TestTrue(TEXT("The live body is untouched"),
					SkelMeshToolTest::AreBuffersEqual(BodyBefore, SkelMeshToolTest::SerializeBodyState(*Fixture.Tool->GetBodyState())));

				// The posed buffer drives a face refit, then the body applies unposed. The event sequence
				// shows both applies ran, in order.
				const FSharedBuffer PosedBuffer = SkelMeshToolTest::SerializeBodyState(*Fixture.Tool->GetBodyState());
				Recorder.Reset();
				TestTrue(TEXT("A valid posed buffer succeeds"), Fixture.Tool->SetToTargetPosedState(PosedBuffer));
				TestEventSequence(TEXT("Face refit then Minimal body apply"), Recorder,
					{ EEvent::FaceMeshUpdated, EEvent::FaceStateChanged,
					  EEvent::BodyMeshUpdated, EEvent::FaceMeshUpdated, EEvent::BodyStateChanged, EEvent::FaceStateChanged });
			});
		});

		Describe("DNA synchronization regressions", [this]()
		{
			for (const bool bFixedBody : { false, true })
			{
				It(bFixedBody ? "Fixed targets reconcile DNA and pending replacements" : "Parametric targets reconcile DNA and pending replacements", [this, bFixedBody]()
				{
					if (!SharedModels || !PristineMeshes)
					{
						return;
					}
					FInitializedToolFixture Fixture = PrepareInitializedTool(!bFixedBody);
					if (!Fixture.IsUsable())
					{
						return;
					}
					UMetaHumanSkeletalMeshEditTool& Tool = *Fixture.Tool;
					const auto StateOnly = Tool.GetCommittedState();
					TestTrue(TEXT("Ordinary face attachment is solver-synced"), Tool.FaceTarget.bSyncedToActiveState);
					TestTrue(TEXT("Ordinary body attachment is solver-synced"), Tool.BodyTarget.bSyncedToActiveState);

					int32 Invalidations = 0;
					const FDelegateHandle Handle = Tool.OnTargetsInvalidated.AddLambda([&]() { ++Invalidations; });
					Tool.RevertToCommitted();
					TestEqual(TEXT("State-only restoration stays in place"), Invalidations, 0);
					TestTrue(TEXT("Same face attachment"), Tool.GetAttachedTargets().FaceMesh == Fixture.FaceMesh.Get());

					// Simulate transaction-restored state with a stale true sync flag; cover state to DNA without executing
					// editor undo.
					Tool.CommittedEditState.bHasFaceDNA = true;
					Tool.CommittedEditState.FaceDNABuffer = { 1 };
					bool bFacePendingDuringBodyUpdate = false;
					const FDelegateHandle BodyHandle = Tool.OnBodyMeshUpdated.AddLambda([&](bool)
					{
						bFacePendingDuringBodyUpdate = !Tool.FaceTarget.bSyncedToActiveState;
					});
					Tool.PostEditUndo();
					TestEqual(TEXT("State to DNA notifies in either mode"), Invalidations, 1);
					TestFalse(TEXT("Restored DNA forces face unsynced"), Tool.FaceTarget.bSyncedToActiveState);
					TestTrue(TEXT("Unchanged body remains synced"), Tool.BodyTarget.bSyncedToActiveState);
					if (!bFixedBody)
					{
						TestTrue(TEXT("Pending flag precedes body reproduction callbacks"), bFacePendingDuringBodyUpdate);
					}
					Tool.OnBodyMeshUpdated.Remove(BodyHandle);

					Tool.SetMeshTargets(Fixture.TargetSet);
					TestFalse(TEXT("DNA attachment remains unsynced"), Tool.FaceTarget.bSyncedToActiveState);
					TestEqual(TEXT("Attachment does not recursively invalidate"), Invalidations, 1);
					Tool.CommittedEditState.FaceDNABuffer = { 2 };
					Tool.FaceTarget.bSyncedToActiveState = true;
					Tool.PostEditUndo();
					TestEqual(TEXT("DNA A to B invalidates even with a stale true flag"), Invalidations, 2);
					TestFalse(TEXT("DNA A to B marks face pending"), Tool.FaceTarget.bSyncedToActiveState);

					Tool.CommittedEditState = StateOnly;
					Tool.PostEditUndo();
					TestEqual(TEXT("DNA to state retains replacement requirement"), Invalidations, 3);
					TestFalse(TEXT("No host leaves face pending"), Tool.FaceTarget.bSyncedToActiveState);
					const auto Rebuilt = Tool.RebuildTargetsAndAttach(EMetaHumanSkelMeshRebuildScope::Invalidated);
					TStrongObjectPtr<USkeletalMesh> RebuiltFace(Rebuilt.FaceMesh);
					TestNotNull(TEXT("State face replacement succeeds"), Rebuilt.FaceMesh.Get());
					TestTrue(TEXT("State replacement restores solver sync"), Tool.FaceTarget.bSyncedToActiveState);
					TestTrue(TEXT("Body outside replacement scope is retained"), Rebuilt.BodyMesh == Fixture.BodyMesh.Get());
					TestEqual(TEXT("Rebuild does not invalidate recursively"), Invalidations, 3);

					// Failure after invalidation detaches the requested half and retains its pending flag.
					Tool.FaceTarget.bSyncedToActiveState = false;
					Tool.OuterForGeneratedAssets = nullptr;
					AddExpectedError(TEXT("has no valid outer for generated assets"), EAutomationExpectedErrorFlags::Contains, 1);
					const auto Failed = Tool.RebuildTargetsAndAttach(EMetaHumanSkelMeshRebuildScope::Invalidated);
					TestNull(TEXT("Failed face detached"), Failed.FaceMesh.Get());
					TestFalse(TEXT("Failed face stays pending"), Tool.FaceTarget.bSyncedToActiveState);
					TestTrue(TEXT("Failure preserves body sync"), Tool.BodyTarget.bSyncedToActiveState);
					Tool.OnTargetsInvalidated.Remove(Handle);
					Tool.RevertToCommitted();
					TestFalse(TEXT("No-listener reconcile retains pending face"), Tool.FaceTarget.bSyncedToActiveState);

					Tool.SetMeshTargets(Fixture.TargetSet);
					Tool.BodyTarget.bSyncedToActiveState = false;
					Tool.RevertToCommitted();
					TestTrue(TEXT("Body-only invalidation does not invalidate state face"), Tool.FaceTarget.bSyncedToActiveState);
					TestFalse(TEXT("Body-only pending flag retained"), Tool.BodyTarget.bSyncedToActiveState);
				});
			}

			It("Live face operations mutate state and preserve committed DNA", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}
				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}
				UMetaHumanSkeletalMeshEditTool& Tool = *Fixture.Tool;
				Fixture.ClearTargets();
				DriveFaceGizmoEdit(&Tool);
				TestTrue(TEXT("Commit face DNA"), Tool.CommitFaceDna(SharedModels->FaceArchetypeDna.ToSharedRef(), true));
				const TArray<uint8> Dna = Tool.GetCommittedState().FaceDNABuffer;
				const FSharedBuffer Before = SkelMeshToolTest::SerializeFaceState(*Tool.GetFaceState());
				DriveFaceGizmoEdit(&Tool);
				DriveFaceGizmoEdit(&Tool);
				TestTrue(TEXT("DNA does not reject state edits"), SkelMeshToolTest::BuffersDiffer(Before, SkelMeshToolTest::SerializeFaceState(*Tool.GetFaceState())));
				Tool.AddFaceLandmark(0);
				Tool.RemoveFaceLandmark(Tool.GetFaceLandmarks().Num() - 1);
				Tool.ApplyFaceEvaluationSettings(Tool.GetFaceEvaluationSettings());
				Tool.ApplyEyelashesAndTeethProperties(0, {}, true, false, ELodUpdateOption::LOD0Only);
				Tool.SetBodyGlobalDeltaScale(Tool.GetBodyGlobalDeltaScale());
				Tool.ResetFaceNeckRegion();
				Tool.BeginInteraction();
				Tool.CancelInteraction();
				Tool.SetEyelashesVariant(Tool.CopyFaceState(), 0); // Candidate-only mutation.
				Tool.Commit();
				TestEqual(TEXT("State commit preserves DNA bytes"), Tool.GetCommittedState().FaceDNABuffer, Dna);
				Tool.RevertToCommitted();
			});

			for (const bool bFixedBody : { false, true })
			{
				It(bFixedBody ? "Fixed-body faces bind to their face state's joints unless a face DNA is committed" : "Parametric faces keep their bind pose when face joints are bound to the state", [this, bFixedBody]()
				{
					if (!SharedModels || !PristineMeshes)
					{
						return;
					}
					FInitializedToolFixture Fixture = PrepareInitializedTool(!bFixedBody);
					if (!Fixture.IsUsable())
					{
						return;
					}
					UMetaHumanSkeletalMeshEditTool& Tool = *Fixture.Tool;
					USkeletalMesh* FaceMesh = Fixture.FaceMesh.Get();
					const TSharedPtr<FDNAToSkelMeshMap> FaceDnaMap = Tool.GetAttachedTargets().FaceDnaMap;
					const TSharedPtr<const IDNAReader> BodyJointsDna = Tool.MakeFaceBindPoseSource(*Tool.BodyState).ArchetypeBodyDna;
					const TSharedPtr<IDNAReader> StateDna = StateOps::FaceStateToDna(*Tool.FaceState, USkelMeshDNAUtils::GetDNAReader(FaceMesh));
					if (!TestTrue(TEXT("Face DNA map, body joint names and state DNA"), FaceDnaMap.IsValid() && BodyJointsDna.IsValid() && StateDna.IsValid()))
					{
						return;
					}

					// The local bind pose of every face-only joint: a DNA joint below the top joint that the body does not have.
					TSet<FName> BodyJointNames;
					for (uint16 JointIndex = 0; JointIndex < BodyJointsDna->GetJointCount(); ++JointIndex)
					{
						BodyJointNames.Add(FName(*BodyJointsDna->GetJointName(JointIndex)));
					}
					const FReferenceSkeleton& RefSkeleton = FaceMesh->GetRefSkeleton();
					TMap<int32, FTransform> StatePoses;
					for (uint16 JointIndex = 0; JointIndex < StateDna->GetJointCount(); ++JointIndex)
					{
						const FName JointName(*StateDna->GetJointName(JointIndex));
						const int32 BoneIndex = RefSkeleton.FindRawBoneIndex(JointName);
						if (StateDna->GetJointParentIndex(JointIndex) != JointIndex && !BodyJointNames.Contains(JointName) && BoneIndex != INDEX_NONE)
						{
							const FVector Rotation = StateDna->GetNeutralJointRotation(JointIndex);
							FTransform Pose(FRotator(Rotation.X, Rotation.Y, Rotation.Z), StateDna->GetNeutralJointTranslation(JointIndex));
							Pose.NormalizeRotation();
							StatePoses.Add(BoneIndex, Pose);
						}
					}
					if (!TestTrue(TEXT("The face has face-only joints"), StatePoses.Num() > 0))
					{
						return;
					}
					for (const TCHAR* EyeJoint : { TEXT("FACIAL_L_Eye"), TEXT("FACIAL_R_Eye") })
					{
						const int32 EyeBone = RefSkeleton.FindRawBoneIndex(FName(EyeJoint));
						TestTrue(FString::Printf(TEXT("The face-only joints checked include %s"), EyeJoint), EyeBone != INDEX_NONE && StatePoses.Contains(EyeBone));
					}
					const auto FaceOnlyJointsMatchState = [&RefSkeleton, &StatePoses]()
					{
						for (const TPair<int32, FTransform>& Entry : StatePoses)
						{
							if (!RefSkeleton.GetRawRefBonePose()[Entry.Key].Equals(Entry.Value, ChangedTolerance))
							{
								return false;
							}
						}
						return true;
					};
					if (bFixedBody)
					{
						TestTrue(TEXT("The generated fixed-body face is bound to its face state's joints"), FaceOnlyJointsMatchState());
					}

					// Move every face-only joint off the state's pose, the way an archetype bind pose or a stored face DNA leaves it.
					const FVector Offset(0.0, 0.0, 1.0);
					{
						FReferenceSkeletonModifier Modifier(FaceMesh->GetRefSkeleton(), FaceMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton());
						for (const TPair<int32, FTransform>& Entry : StatePoses)
						{
							FTransform Moved = Entry.Value;
							Moved.AddToTranslation(Offset);
							Modifier.UpdateRefPoseTransform(Entry.Key, Moved);
						}
					}
					const TArray<FTransform> MovedPose = SkelMeshToolTest::SnapshotRefPose(FaceMesh);

					const bool bHadFaceDna = Tool.CommittedEditState.bHasFaceDNA;
					Tool.CommittedEditState.bHasFaceDNA = true;
					Tool.BindFaceJointsToState(FaceMesh, FaceDnaMap, *Tool.FaceState);
					TestTrue(TEXT("A committed face DNA keeps its own joints"), SkelMeshToolTest::RefPosesMatch(MovedPose, SkelMeshToolTest::SnapshotRefPose(FaceMesh), UntouchedTolerance));

					Tool.CommittedEditState.bHasFaceDNA = false;
					Tool.BindFaceJointsToState(FaceMesh, FaceDnaMap, *Tool.FaceState);
					if (bFixedBody)
					{
						TestTrue(TEXT("Without a face DNA, the face-only joints return to the face state's joints"), FaceOnlyJointsMatchState());
					}
					else
					{
						TestTrue(TEXT("A parametric face keeps its bind pose"), SkelMeshToolTest::RefPosesMatch(MovedPose, SkelMeshToolTest::SnapshotRefPose(FaceMesh), UntouchedTolerance));
					}
					Tool.CommittedEditState.bHasFaceDNA = bHadFaceDna;
				});
			}

			It("Fixed-body faces without a face DNA take the built body's shared joints and keep their own face joints", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}
				const UMetaHumanSkeletalMeshEditToolConfig* SharedConfig = SkelMeshToolTest::GetSharedFixedBodyTestIdentityConfig();
				if (!TestNotNull(TEXT("Fixed identity config"), SharedConfig) || !TestEqual(TEXT("One catalog body"), SharedConfig->BodyMeshSet.Num(), 1))
				{
					return;
				}
				USkeletalMesh* CatalogBody = SharedConfig->BodyMeshSet[0].Mesh.LoadSynchronous();
				const USkeletalMesh* FaceArchetype = SharedConfig->FaceArchetypeMesh.LoadSynchronous();
				const TSharedPtr<IDNAReader> BodyJointsDna = SharedConfig->LoadCombinedBodyDnaReader();
				if (!TestTrue(TEXT("Catalog body, face archetype and body joint names"), CatalogBody && FaceArchetype && BodyJointsDna.IsValid()))
				{
					return;
				}
				TSet<FName> BodyJointNames;
				for (uint16 JointIndex = 0; JointIndex < BodyJointsDna->GetJointCount(); ++JointIndex)
				{
					BodyJointNames.Add(FName(*BodyJointsDna->GetJointName(JointIndex)));
				}

				// A second catalog body whose shared joints sit higher than the first one's, as the Fort bodies' head chains sit
				// above the face archetype's.
				const FVector SharedJointOffset(0.0, 0.0, 1.0);
				TStrongObjectPtr<USkeletalMesh> RaisedBody(DuplicateObject<USkeletalMesh>(CatalogBody, GetTransientPackage()));
				{
					FReferenceSkeletonModifier Modifier(RaisedBody->GetRefSkeleton(), RaisedBody->GetPartial<FSkeletalMeshEngineData>().GetSkeleton());
					const FReferenceSkeleton& RaisedSkeleton = RaisedBody->GetRefSkeleton();
					for (int32 BoneIndex = 0; BoneIndex < RaisedSkeleton.GetRawBoneNum(); ++BoneIndex)
					{
						if (BodyJointNames.Contains(RaisedSkeleton.GetBoneName(BoneIndex)))
						{
							FTransform Raised = RaisedSkeleton.GetRawRefBonePose()[BoneIndex];
							Raised.AddToTranslation(SharedJointOffset);
							Modifier.UpdateRefPoseTransform(BoneIndex, Raised);
						}
					}
				}
				const FName RaisedBodyName(TEXT("RaisedTestBody"));
				TStrongObjectPtr<UMetaHumanSkeletalMeshEditToolConfig> Config = MakeIsolatedIdentityConfig(*SharedConfig);
				FMetaHumanIdentityBodyMesh RaisedEntry = Config->BodyMeshSet[0];
				RaisedEntry.Name = RaisedBodyName;
				RaisedEntry.Mesh = RaisedBody.Get();
				Config->BodyMeshSet.Add(RaisedEntry);

				// Every face joint the bind-pose filter names has the built body's bind pose (so not the face archetype's), and
				// every other joint of InFaceJointsDna keeps that DNA's neutral pose.
				const FReferenceSkeleton& ArchetypeSkeleton = FaceArchetype->GetRefSkeleton();
				const auto TestFaceAlignedToBody = [this, &BodyJointNames, &ArchetypeSkeleton](const FString& InCase,
					TNotNull<const UMetaHumanSkeletalMeshEditTool*> InTool, const USkeletalMesh* InFace, const USkeletalMesh* InBody,
					const TSharedPtr<IDNAReader>& InFaceJointsDna, bool bInHasFaceDna)
				{
					if (InFace == nullptr || InBody == nullptr || !InFaceJointsDna.IsValid())
					{
						AddError(InCase + TEXT(": missing face, body or face joint DNA"));
						return;
					}
					TestEqual(InCase + TEXT(": committed face DNA"), InTool->GetCommittedState().bHasFaceDNA, bInHasFaceDna);
					const IDNAReader& JointsDna = *InFaceJointsDna;
					const FReferenceSkeleton& FaceSkeleton = InFace->GetRefSkeleton();
					const FReferenceSkeleton& BodySkeleton = InBody->GetRefSkeleton();
					int32 NumShared = 0;
					int32 NumOffArchetype = 0;
					int32 NumFaceOnly = 0;
					TArray<FString> Mismatches;
					for (int32 FaceBone = 0; FaceBone < FaceSkeleton.GetRawBoneNum(); ++FaceBone)
					{
						const FName BoneName = FaceSkeleton.GetBoneName(FaceBone);
						const int32 BodyBone = BodySkeleton.FindRawBoneIndex(BoneName);
						if (!BodyJointNames.Contains(BoneName) || BodyBone == INDEX_NONE)
						{
							continue;
						}
						++NumShared;
						const FTransform& FacePose = FaceSkeleton.GetRawRefBonePose()[FaceBone];
						const FTransform& BodyPose = BodySkeleton.GetRawRefBonePose()[BodyBone];
						const int32 ArchetypeBone = ArchetypeSkeleton.FindRawBoneIndex(BoneName);
						if (ArchetypeBone != INDEX_NONE && !ArchetypeSkeleton.GetRawRefBonePose()[ArchetypeBone].Equals(FacePose, ChangedTolerance))
						{
							++NumOffArchetype;
						}
						if (!FacePose.Equals(BodyPose, RestoredTolerance))
						{
							Mismatches.Add(FString::Printf(TEXT("%s (%.4f cm from the body)"), *BoneName.ToString(),
								FVector::Dist(FacePose.GetTranslation(), BodyPose.GetTranslation())));
						}
					}
					for (uint16 JointIndex = 0; JointIndex < JointsDna.GetJointCount(); ++JointIndex)
					{
						const FName JointName(*JointsDna.GetJointName(JointIndex));
						const int32 FaceBone = FaceSkeleton.FindRawBoneIndex(JointName);
						if (JointsDna.GetJointParentIndex(JointIndex) == JointIndex || BodyJointNames.Contains(JointName) || FaceBone == INDEX_NONE)
						{
							continue;
						}
						++NumFaceOnly;
						const FVector Rotation = JointsDna.GetNeutralJointRotation(JointIndex);
						FTransform StatePose(FRotator(Rotation.X, Rotation.Y, Rotation.Z), JointsDna.GetNeutralJointTranslation(JointIndex));
						StatePose.NormalizeRotation();
						if (!FaceSkeleton.GetRawRefBonePose()[FaceBone].Equals(StatePose, ChangedTolerance))
						{
							Mismatches.Add(FString::Printf(TEXT("face joint %s is off its DNA pose"), *JointName.ToString()));
						}
					}
					TestTrue(InCase + TEXT(": the face shares joints with the body and has its own"), NumShared > 0 && NumFaceOnly > 0);
					TestTrue(InCase + TEXT(": the face's shared joints are not the face archetype's"), NumOffArchetype > 0);
					TestTrue(InCase + TEXT(": shared joints match the built body and face joints their DNA: ") + FString::Join(Mismatches, TEXT(", ")),
						Mismatches.IsEmpty());
				};

				// Built for the raised body from the start, as the character editor and the assembly build a saved character.
				UMetaHumanSkeletalMeshEditTool::FEditState RaisedSeed;
				if (!TestTrue(TEXT("Archetype edit state"), SkelMeshToolTest::MakeArchetypeEditState(RaisedSeed)))
				{
					return;
				}
				UMetaHumanSkeletalMeshEditTool::FEditState FirstSeed = RaisedSeed;
				RaisedSeed.BodyMeshName = RaisedBodyName;
				TStrongObjectPtr<UMetaHumanSkeletalMeshEditTool> BuiltTool(NewObject<UMetaHumanSkeletalMeshEditTool>(GetTransientPackage()));
				UMetaHumanSkeletalMeshEditTool::FInitParams BuiltParams{ .Config = Config.Get(), .InitialState = RaisedSeed };
				if (!TestTrue(TEXT("Initialize on the raised body"), BuiltTool->Initialize(BuiltParams)))
				{
					return;
				}
				const FMetaHumanSkelMeshToolMeshTargets Built = BuiltTool->RebuildTargetsAndAttach();
				TStrongObjectPtr<USkeletalMesh> BuiltFace(Built.FaceMesh);
				TStrongObjectPtr<USkeletalMesh> BuiltBody(Built.BodyMesh);
				TestEqual(TEXT("The raised body is selected"), BuiltTool->GetSelectedBodyMesh(), RaisedBodyName);
				const auto MakeStateDna = [](const UMetaHumanSkeletalMeshEditTool* InTool, USkeletalMesh* InFace)
				{
					return InFace ? StateOps::FaceStateToDna(*InTool->FaceState, USkelMeshDNAUtils::GetDNAReader(InFace)) : TSharedPtr<IDNAReader>();
				};
				TestFaceAlignedToBody(TEXT("Initial build"), BuiltTool.Get(), BuiltFace.Get(), BuiltBody.Get(),
					MakeStateDna(BuiltTool.Get(), BuiltFace.Get()), /*bInHasFaceDna*/ false);

				// The same face rebuilt from a stored face DNA (as an autorigged or preset character keeps it) takes the built body's
				// shared joints too.
				const TSharedPtr<IDNAReader> FaceDna = MakeStateDna(BuiltTool.Get(), BuiltFace.Get());
				if (TestTrue(TEXT("Face DNA from the face state"), FaceDna.IsValid()))
				{
					SaveDNAToBuffer(FaceDna.Get(), EDNADataLayer::All, BuiltTool->CommittedEditState.FaceDNABuffer);
					BuiltTool->CommittedEditState.bHasFaceDNA = true;
					const FMetaHumanSkelMeshToolMeshTargets DnaBuilt = BuiltTool->RebuildTargetsAndAttach(EMetaHumanSkelMeshRebuildScope::Face);
					TStrongObjectPtr<USkeletalMesh> DnaFace(DnaBuilt.FaceMesh);
					TestFaceAlignedToBody(TEXT("Face DNA build"), BuiltTool.Get(), DnaFace.Get(), BuiltBody.Get(), FaceDna, /*bInHasFaceDna*/ true);
				}

				// Switched to the raised body after the first build: the attached face is reproduced and the body rebuilt.
				TStrongObjectPtr<UMetaHumanSkeletalMeshEditTool> SwitchedTool(NewObject<UMetaHumanSkeletalMeshEditTool>(GetTransientPackage()));
				UMetaHumanSkeletalMeshEditTool::FInitParams SwitchedParams{ .Config = Config.Get(), .InitialState = FirstSeed };
				if (!TestTrue(TEXT("Initialize on the first body"), SwitchedTool->Initialize(SwitchedParams)))
				{
					return;
				}
				const FMetaHumanSkelMeshToolMeshTargets First = SwitchedTool->RebuildTargetsAndAttach();
				TStrongObjectPtr<USkeletalMesh> FirstFace(First.FaceMesh);
				TStrongObjectPtr<USkeletalMesh> FirstBody(First.BodyMesh);
				if (!TestTrue(TEXT("Select the raised body"), SwitchedTool->SetFixedBodyMesh(RaisedBodyName)))
				{
					return;
				}
				const FMetaHumanSkelMeshToolMeshTargets Switched = SwitchedTool->RebuildTargetsAndAttach(EMetaHumanSkelMeshRebuildScope::Invalidated);
				TStrongObjectPtr<USkeletalMesh> SwitchedBody(Switched.BodyMesh);
				TestTrue(TEXT("The face target is kept across the body switch"), Switched.FaceMesh == FirstFace.Get());
				TestTrue(TEXT("The body target is rebuilt for the new body"), Switched.BodyMesh != FirstBody.Get());
				TestFaceAlignedToBody(TEXT("Body switch"), SwitchedTool.Get(), FirstFace.Get(), SwitchedBody.Get(),
					MakeStateDna(SwitchedTool.Get(), FirstFace.Get()), /*bInHasFaceDna*/ false);
			});
		});

		Describe("DNA", [this]()
		{
			It("ApplyFaceDna fires one mesh update and never a state change", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				const FSharedBuffer FaceStateBefore = SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState());

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				// Use archetype DNA with bInUpdateDescendentFaceJoints=true to model a reset-to-archetype application.
				const bool bApplied = Fixture.Tool->ApplyFaceDna(
					SharedModels->FaceArchetypeDna.ToSharedRef(), ELodUpdateOption::LOD0Only, /*bInUpdateDescendentFaceJoints*/ true);

				TestTrue(TEXT("The face DNA was applied"), bApplied);

				// Applying DNA commits and patches the target without changing solver FaceState or emitting FaceStateChanged.
				TestEventSequence(TEXT("One Committed, one FaceMeshUpdated, nothing else"), Recorder, { EEvent::Committed, EEvent::FaceMeshUpdated });
				TestTrue(TEXT("The live face state is byte-identical"),
					SkelMeshToolTest::AreBuffersEqual(FaceStateBefore, SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState())));
			});

			It("ApplyFaceDna while detached commits and invalidates instead of touching meshes", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				Fixture.ClearTargets();

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());

				int32 InvalidationCount = 0;
				const FDelegateHandle InvalidatedHandle =
					Fixture.Tool->OnTargetsInvalidated.AddLambda([&InvalidationCount]() { ++InvalidationCount; });

				const bool bApplied = Fixture.Tool->ApplyFaceDna(
					SharedModels->FaceArchetypeDna.ToSharedRef(), ELodUpdateOption::LOD0Only, /*bInUpdateDescendentFaceJoints*/ true);

				// Detached ApplyFaceDna commits DNA and invalidates the face target for host replacement without touching meshes.
				TestTrue(TEXT("The detached apply still commits"), bApplied);
				TestEqual(TEXT("The face target was invalidated once"), InvalidationCount, 1);
				TestEventSequence(TEXT("One Committed and no mesh updates"), Recorder, { EEvent::Committed });

				Fixture.Tool->OnTargetsInvalidated.Remove(InvalidatedHandle);
			});

			It("IsFaceRigged follows the committed face DNA", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				TestFalse(TEXT("A state-driven face is not rigged"), Fixture.Tool->IsFaceRigged());

				const bool bApplied = Fixture.Tool->ApplyFaceDna(
					SharedModels->FaceArchetypeDna.ToSharedRef(), ELodUpdateOption::LOD0Only, /*bInUpdateDescendentFaceJoints*/ true);
				TestTrue(TEXT("The face DNA was applied"), bApplied);
				TestEqual(TEXT("IsFaceRigged mirrors the committed flag"), Fixture.Tool->IsFaceRigged(), Fixture.Tool->GetCommittedState().bHasFaceDNA);
				TestTrue(TEXT("A committed face DNA counts as rigged"), Fixture.Tool->IsFaceRigged());
			});

			It("ApplyBodyDna commits compatible DNA", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				// Body DNA is committed without creating a mesh; mesh-creation assertions do not apply.
				FInitializedToolFixture Fixture = PrepareInitializedTool();
				if (!Fixture.IsUsable())
				{
					return;
				}

				TestTrue(TEXT("Compatible body DNA commits"), Fixture.Tool->ApplyBodyDna(SharedModels->BodyArchetypeDna.ToSharedRef()));

				// The commit leaves the attached body target editable: a later body edit still writes it.
				const TArray<FVector3f> AttachedLod0 = SkelMeshToolTest::ReadLodModelVertices(Fixture.BodyMesh.Get(), 0);
				if (DriveBodyConstraintEdit(Fixture.Tool.Get()))
				{
					TestTrue(TEXT("The body edit wrote the attached target"),
						SkelMeshToolTest::VerticesDiffer(AttachedLod0, SkelMeshToolTest::ReadLodModelVertices(Fixture.BodyMesh.Get(), 0), ChangedTolerance));
				}

				// Incompatible face DNA is rejected. Occurrences=0 (at-least-once, count unpinned): the
				// compatibility guard logs from MetaHumanSkeletalMeshUtils, a lower layer, and pinning its
				// exact log cadence would couple this row to that layer's internals.
				AddExpectedMessage(TEXT("Joint count mismatch"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 0);
				TestFalse(TEXT("Incompatible body DNA is rejected"), Fixture.Tool->ApplyBodyDna(SharedModels->FaceArchetypeDna.ToSharedRef()));
			});
		});

		Describe("Autorig", [this]()
		{
			It("Autorig needs a fixed body and leaves a parametric tool untouched", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FInitializedToolFixture Fixture = PrepareInitializedTool();
				if (!Fixture.IsUsable())
				{
					return;
				}

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());
				int32 InvalidationCount = 0;
				const FDelegateHandle InvalidatedHandle =
					Fixture.Tool->OnTargetsInvalidated.AddLambda([&InvalidationCount]() { ++InvalidationCount; });

				FText Reason;
				TestFalse(TEXT("CanAutorig is false without a fixed body"), Fixture.Tool->CanAutorig(Reason));
				TestFalse(TEXT("CanAutorig gives a reason"), Reason.IsEmpty());
				FText Error;
				TestFalse(TEXT("Autorig is rejected"), Fixture.Tool->Autorig({}, &Error));
				TestFalse(TEXT("The face is not rigged"), Fixture.Tool->IsFaceRigged());
				TestEventSequence(TEXT("A rejected Autorig is silent"), Recorder, {});
				TestEqual(TEXT("A rejected Autorig does not invalidate targets"), InvalidationCount, 0);

				Fixture.Tool->OnTargetsInvalidated.Remove(InvalidatedHandle);
			});

			It("Autorig on a fixed body commits the rig and invalidates the face target", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FInitializedToolFixture Fixture = PrepareInitializedTool(/*bInBodyMeshDrivenByState*/ false);
				if (!Fixture.IsUsable())
				{
					return;
				}

				// Autorig needs a build with local autorigging and autorig data in the face model, which the test content may lack.
				FText Reason;
				if (!Fixture.Tool->CanAutorig(Reason))
				{
					AddInfo(FString::Printf(TEXT("Skipping the Autorig run: %s"), *Reason.ToString()));
					return;
				}

				const FSharedBuffer FaceStateBefore = SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState());

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());
				int32 InvalidationCount = 0;
				const FDelegateHandle InvalidatedHandle =
					Fixture.Tool->OnTargetsInvalidated.AddLambda([&InvalidationCount]() { ++InvalidationCount; });

				FText Error;
				const bool bRigged = Fixture.Tool->Autorig({}, &Error);
				TestTrue(FString::Printf(TEXT("Autorig succeeds (%s)"), *Error.ToString()), bRigged);
				TestTrue(TEXT("The face is rigged"), Fixture.Tool->IsFaceRigged());
				TestFalse(TEXT("The committed face DNA is not empty"), Fixture.Tool->GetCommittedState().FaceDNABuffer.IsEmpty());
				TestEqual(TEXT("The face target was invalidated once"), InvalidationCount, 1);
				TestEventSequence(TEXT("A clean tool commits once"), Recorder, { EEvent::Committed });
				TestTrue(TEXT("The live face state is byte-identical"),
					SkelMeshToolTest::AreBuffersEqual(FaceStateBefore, SkelMeshToolTest::SerializeFaceState(*Fixture.Tool->GetFaceState())));

				Fixture.Tool->OnTargetsInvalidated.Remove(InvalidatedHandle);
			});

			It("RemoveFaceRig on an unrigged face is a silent no-op", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());
				int32 InvalidationCount = 0;
				const FDelegateHandle InvalidatedHandle =
					Fixture.Tool->OnTargetsInvalidated.AddLambda([&InvalidationCount]() { ++InvalidationCount; });

				FText Error;
				TestFalse(TEXT("RemoveFaceRig is rejected"), Fixture.Tool->RemoveFaceRig(Error));
				TestFalse(TEXT("A rejected RemoveFaceRig gives an error"), Error.IsEmpty());
				TestEventSequence(TEXT("A rejected RemoveFaceRig is silent"), Recorder, {});
				TestEqual(TEXT("A rejected RemoveFaceRig does not invalidate targets"), InvalidationCount, 0);

				Fixture.Tool->OnTargetsInvalidated.Remove(InvalidatedHandle);
			});

			It("A rigged face blocks Autorig until RemoveFaceRig drops the DNA", [this]()
			{
				if (!SharedModels || !PristineMeshes)
				{
					return;
				}

				FToolFixture Fixture = PrepareToolFixture();
				if (!Fixture.IsUsable())
				{
					return;
				}

				TestTrue(TEXT("The face DNA was applied"), Fixture.Tool->ApplyFaceDna(
					SharedModels->FaceArchetypeDna.ToSharedRef(), ELodUpdateOption::LOD0Only, /*bInUpdateDescendentFaceJoints*/ true));
				TestTrue(TEXT("The face is rigged"), Fixture.Tool->IsFaceRigged());

				// The rigged check comes before the fixed-body check, so the reason names the rig even on this parametric tool. Build
				// availability is checked first, so a build without autorigging reports that instead.
				FText Reason;
				TestFalse(TEXT("CanAutorig is false while rigged"), Fixture.Tool->CanAutorig(Reason));
				if (UMetaHumanSkeletalMeshEditTool::IsAutoriggingAvailable())
				{
					TestTrue(TEXT("The reason names the rig"), Reason.ToString().Contains(TEXT("rigged")));
				}

				FRecorder Recorder;
				Recorder.Observe(Fixture.Tool.Get());
				int32 InvalidationCount = 0;
				const FDelegateHandle InvalidatedHandle =
					Fixture.Tool->OnTargetsInvalidated.AddLambda([&InvalidationCount]() { ++InvalidationCount; });

				FText Error;
				TestTrue(FString::Printf(TEXT("RemoveFaceRig succeeds (%s)"), *Error.ToString()), Fixture.Tool->RemoveFaceRig(Error));
				TestFalse(TEXT("The face is not rigged"), Fixture.Tool->IsFaceRigged());
				TestTrue(TEXT("The committed face DNA is empty"), Fixture.Tool->GetCommittedState().FaceDNABuffer.IsEmpty());
				TestEqual(TEXT("The face target was invalidated once"), InvalidationCount, 1);
				TestEventSequence(TEXT("Restoring the body context changes the face state, then a clean tool commits once"), Recorder,
					{ EEvent::FaceStateChanged, EEvent::Committed });

				Reason = FText::GetEmpty();
				Fixture.Tool->CanAutorig(Reason);
				TestFalse(TEXT("CanAutorig no longer blames the rig"), Reason.ToString().Contains(TEXT("rigged")));

				Fixture.Tool->OnTargetsInvalidated.Remove(InvalidatedHandle);
			});
		});
	});
}

#endif // WITH_DEV_AUTOMATION_TESTS
