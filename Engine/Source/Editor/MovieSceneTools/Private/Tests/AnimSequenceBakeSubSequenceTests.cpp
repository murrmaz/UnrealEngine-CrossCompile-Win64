// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Animation/AnimData/IAnimationDataController.h"
#include "Animation/AnimData/IAnimationDataModel.h"
#include "Animation/AnimSequence.h"
#include "Animation/SkeletalMeshActor.h"
#include "Animation/Skeleton.h"
#include "Baker/ISequencerBaker.h"
#include "Baker/SequencerBaker.h"
#include "Baker/SequencerBakerSubsystem.h"
#include "Editor.h"
#include "Editor/TransBuffer.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "Evaluation/MovieSceneEvaluationTemplateInstance.h"
#include "Evaluation/MovieSceneSequenceHierarchy.h"
#include "Features/IModularFeatures.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "IMovieSceneAnimSequenceBakeScope.h"
#include "Interfaces/Interface_AssetUserData.h"
#include "ISequencer.h"
#include "ISequencerModule.h"
#include "LevelSequence.h"
#include "LevelSequenceAnimSequenceLink.h"
#include "MRUFavoritesList.h"
#include "Misc/AutomationTest.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "Modules/ModuleManager.h"
#include "MovieScene.h"
#include "MovieSceneObjectBindingID.h"
#include "MovieScenePossessable.h"
#include "MovieSceneTimeHelpers.h"
#include "Sections/MovieSceneSpawnSection.h"
#include "Sections/MovieSceneSubSection.h"
#include "Sections/MovieSceneTimeWarpSection.h"
#include "SequencerBakingSetupRestore.h"
#include "SequencerSettings.h"
#include "SkeletalMeshEngineData.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "Templates/UnrealTemplate.h"
#include "Tests/AutomationEditorCommon.h"
#include "TrackEditors/CommonAnimationTrackEditor.h"
#include "TrackEditors/SkeletalAnimationTrackEditor.h"
#include "Tracks/MovieSceneSkeletalAnimationTrack.h"
#include "Tracks/MovieSceneSpawnTrack.h"
#include "Tracks/MovieSceneSubTrack.h"
#include "Tracks/MovieSceneTimeWarpTrack.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "Variants/MovieSceneTimeWarpVariant.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace UE::Sequencer::AnimSequenceBakeSubSequenceTests
{

/** Exposes the bake behind the binding's Bake Animation Sequence entry, so the test drives the same code as the menu */
class FTestSkeletalAnimationTrackEditor : public FSkeletalAnimationTrackEditor
{
public:
	explicit FTestSkeletalAnimationTrackEditor(TSharedRef<ISequencer> InSequencer)
		: FSkeletalAnimationTrackEditor(InSequencer)
	{
	}

	using FCommonAnimationTrackEditor::BakeAndLinkAnimSequence;
	using FCommonAnimationTrackEditor::OnSequencerSaved;
};

/** Records whether Sequencer evaluated sub-sequences in isolation while the anim sequence bake played the sequence */
class FIsolationRecordingBakeScope : public IMovieSceneAnimSequenceBakeScope
{
public:
	explicit FIsolationRecordingBakeScope(TSharedRef<ISequencer> InSequencer)
		: WeakSequencer(InSequencer)
	{
		IModularFeatures::Get().RegisterModularFeature(IMovieSceneAnimSequenceBakeScope::GetModularFeatureName(), this);
	}

	virtual ~FIsolationRecordingBakeScope()
	{
		IModularFeatures::Get().UnregisterModularFeature(IMovieSceneAnimSequenceBakeScope::GetModularFeatureName(), this);
	}

	virtual void BeginBakeScope() override
	{
		if (const TSharedPtr<ISequencer> Sequencer = WeakSequencer.Pin())
		{
			bEvaluatedInIsolation = Sequencer->GetSequencerSettings()->ShouldEvaluateSubSequencesInIsolation();
			EvaluatedInIsolationPerBake.Add(bEvaluatedInIsolation.GetValue());
		}
	}

	virtual void EndBakeScope() override
	{
	}

	TWeakPtr<ISequencer> WeakSequencer;
	TOptional<bool> bEvaluatedInIsolation;
	TArray<bool> EvaluatedInIsolationPerBake;
};

/** Records, each time the Sequencer baker starts baking it, whether Sequencer evaluated sub-sequences in isolation */
class FIsolationRecordingBakeRecorder final : public ISequencerBakeRecorder
{
public:
	FIsolationRecordingBakeRecorder(TSharedRef<ISequencer> InSequencer, const FGuid& InBinding)
		: WeakSequencer(InSequencer)
		, Binding(InBinding)
	{
	}

	virtual uint32 GetHash() override
	{
		return PointerHash(this);
	}

	virtual void BakeStarted(const UE::AIE::FBakeTimeRange& InRange) override
	{
		if (const TSharedPtr<ISequencer> Sequencer = WeakSequencer.Pin())
		{
			EvaluatedInIsolationPerBake.Add(Sequencer->GetSequencerSettings()->ShouldEvaluateSubSequencesInIsolation());
		}
	}

	virtual void BakeFrame(const UE::AIE::FBakeTimeIndex& InIndex) override
	{
	}

	virtual void BakeCancelled() override
	{
	}

	virtual void BakeFinished() override
	{
	}

	virtual bool HasSequencerBinding(FGuid InGuid) override
	{
		return InGuid == Binding;
	}

	virtual bool IsolateBakeResult(bool bIsolate) override
	{
		return false;
	}

	virtual void SetRecordingEnabled(bool bInEnabled) override
	{
	}

	virtual bool GetRecordingEnabled() override
	{
		return true;
	}

	virtual void ReadyToBake() override
	{
	}

	virtual void RemovedFromBake() override
	{
	}

	TWeakPtr<ISequencer> WeakSequencer;
	FGuid Binding;
	TArray<bool> EvaluatedInIsolationPerBake;
};

/**
 * Pins a bool cvar, such as Sequencer.SubsequenceAnimBakeInIsolation at its default of on, and restores both its value
 * and its set-by priority after, so ini and project settings still control it once the test is done. A tagged SetByTemp
 * write is unset afterwards; only the interactive console outranks SetByTemp, so a value set from there is overwritten
 * at console priority and written back.
 */
struct FScopedBoolCVar
{
	FScopedBoolCVar(const TCHAR* InName, bool bInValue)
		: Variable(IConsoleManager::Get().FindConsoleVariable(InName))
		, bSavedValue(Variable && Variable->GetBool())
		, SavedSetBy(Variable ? EConsoleVariableFlags(Variable->GetFlags() & ECVF_SetByMask) : ECVF_SetByConstructor)
	{
		if (Variable)
		{
			if (SavedSetBy > ECVF_SetByTemp)
			{
				Variable->Set(bInValue, SavedSetBy);
			}
			else
			{
				Variable->Set(bInValue, ECVF_SetByTemp, OverrideTag);
			}
		}
	}

	~FScopedBoolCVar()
	{
		if (Variable)
		{
			if (SavedSetBy > ECVF_SetByTemp)
			{
				Variable->Set(bSavedValue, SavedSetBy);
			}
			else
			{
				Variable->Unset(ECVF_SetByTemp, OverrideTag);
			}
		}
	}

	IConsoleVariable* Variable;
	bool bSavedValue;
	EConsoleVariableFlags SavedSetBy;
	const FName OverrideTag = "AnimSequenceBakeSubSequenceTests";
};

/**
 * Opening an asset editor adds the asset to the editor's recent assets, which hold a bounded number of entries and are
 * saved to the user's ini, so each test sequence opened would push out one of the user's real entries. Snapshots the
 * list and puts it back, then saves it, on destruction.
 */
struct FScopedRecentAssetsRestore
{
	FScopedRecentAssetsRestore()
	{
		if (const FMainMRUFavoritesList* RecentAssets = GetRecentAssets())
		{
			for (int32 Index = 0; Index < RecentAssets->GetNumItems(); ++Index)
			{
				SavedItems.Add(RecentAssets->GetMRUItem(Index));
			}
			bSaved = true;
		}
	}

	~FScopedRecentAssetsRestore()
	{
		FMainMRUFavoritesList* const RecentAssets = GetRecentAssets();
		if (!bSaved || !RecentAssets)
		{
			return;
		}
		RecentAssets->ClearMRUItems();
		// AddMRUItem puts each item at the top, so add the oldest first. It only accepts valid package names.
		for (int32 Index = SavedItems.Num() - 1; Index >= 0; --Index)
		{
			if (FPackageName::IsValidLongPackageName(SavedItems[Index]))
			{
				RecentAssets->AddMRUItem(SavedItems[Index]);
			}
		}
		GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->SaveOpenAssetEditors(false);
	}

	static FMainMRUFavoritesList* GetRecentAssets()
	{
		const UAssetEditorSubsystem* const AssetEditorSubsystem = GEditor ? GEditor->GetEditorSubsystem<UAssetEditorSubsystem>() : nullptr;
		return AssetEditorSubsystem ? AssetEditorSubsystem->GetRecentlyOpenedAssets() : nullptr;
	}

	TArray<FString> SavedItems;
	bool bSaved = false;
};

/**
 * Records the editor's transactions in a throwaway buffer while in scope, so the user's undo history gains no test entry
 * and does not keep the test package alive
 */
struct FScopedThrowawayTransactions
{
	FScopedThrowawayTransactions()
		: OriginalBuffer(GEditor->Trans.Get())
		, TestBuffer(MakeTestBuffer())
		, BufferGuard(GEditor->Trans, TestBuffer.Get())
	{
	}

	static UTransBuffer* MakeTestBuffer()
	{
		UTransBuffer* const Buffer = NewObject<UTransBuffer>(GetTransientPackage());
		Buffer->Initialize(1024 * 1024);
		return Buffer;
	}

	const TStrongObjectPtr<UTransactor> OriginalBuffer;
	const TStrongObjectPtr<UTransBuffer> TestBuffer;
	TGuardValue<TObjectPtr<UTransactor>> BufferGuard;
};

static constexpr int32 TickResolution = 24000;
static constexpr int32 DisplayRate = 30;
static constexpr float RootTravel = 100.0f;

/** A one second animation that moves the root bone RootTravel along X, so a bake of the animated mesh has moving root keys */
static UAnimSequence* MakeMovingRootAnimSequence(USkeleton* InSkeleton)
{
	UAnimSequence* const AnimSequence = NewObject<UAnimSequence>(GetTransientPackage(), NAME_None, RF_Transient);
	AnimSequence->SetSkeleton(InSkeleton);

	const FReferenceSkeleton& RefSkeleton = InSkeleton->GetReferenceSkeleton();
	const int32 NumFrames = DisplayRate;

	IAnimationDataController& Controller = AnimSequence->GetController();
	Controller.OpenBracket(INVTEXT("Creating Animation Sequence"), /*bShouldTransact=*/false);
	Controller.InitializeModel();
	Controller.SetFrameRate(FFrameRate(DisplayRate, 1), /*bShouldTransact=*/false);
	Controller.SetNumberOfFrames(FFrameNumber(NumFrames), /*bShouldTransact=*/false);
	for (int32 BoneIndex = 0; BoneIndex < RefSkeleton.GetNum(); ++BoneIndex)
	{
		const FName BoneName = RefSkeleton.GetBoneName(BoneIndex);
		const FTransform& RefTransform = RefSkeleton.GetRefBonePose()[BoneIndex];

		TArray<FVector3f> PositionKeys;
		TArray<FQuat4f> RotationKeys;
		TArray<FVector3f> ScaleKeys;
		for (int32 Key = 0; Key <= NumFrames; ++Key)
		{
			const float Alpha = static_cast<float>(Key) / static_cast<float>(NumFrames);
			const FVector Offset = BoneIndex == 0 ? FVector(RootTravel * Alpha, 0.0, 0.0) : FVector::ZeroVector;
			PositionKeys.Add(FVector3f(RefTransform.GetTranslation() + Offset));
			RotationKeys.Add(FQuat4f(RefTransform.GetRotation()));
			ScaleKeys.Add(FVector3f(RefTransform.GetScale3D()));
		}

		Controller.AddBoneCurve(BoneName, /*bShouldTransact=*/false);
		Controller.SetBoneTrackKeys(BoneName, PositionKeys, RotationKeys, ScaleKeys, /*bShouldTransact=*/false);
	}
	Controller.NotifyPopulated();
	Controller.CloseBracket(/*bShouldTransact=*/false);
	AnimSequence->CacheDerivedDataForCurrentPlatform();
	AnimSequence->WaitOnExistingCompression();

	return AnimSequence;
}

static ULevelSequence* MakeLevelSequence(UPackage* InPackage, const TCHAR* InName)
{
	ULevelSequence* const LevelSequence = NewObject<ULevelSequence>(InPackage, InName, RF_Public | RF_Standalone | RF_Transactional);
	LevelSequence->Initialize();
	UMovieScene* const MovieScene = LevelSequence->GetMovieScene();
	MovieScene->SetDisplayRate(FFrameRate(DisplayRate, 1));
	MovieScene->SetTickResolutionDirectly(FFrameRate(TickResolution, 1));
	MovieScene->SetPlaybackRange(FFrameNumber(0), TickResolution);
	return LevelSequence;
}

/**
 * A root level sequence playing one sub-sequence for its whole length, open in the Level Sequence editor so that
 * spawnables really spawn into the editor world, as they do for a user. Closes the editor on destruction.
 */
struct FSubSequenceFixture
{
	/** Declared first, so it snapshots the recent assets before the editor opens and restores them after it closes */
	FScopedRecentAssetsRestore RecentAssetsRestore;

	FSubSequenceFixture()
	{
		// A test that ends play on the editor world leaves it tearing down, and spawnables cannot spawn into it then
		const UWorld* const EditorWorld = GEditor->GetEditorWorldContext().World();
		if (!EditorWorld || EditorWorld->bIsTearingDown)
		{
			FAutomationEditorCommonUtils::CreateNewMap();
		}

		const FString PackagePath = FString::Printf(TEXT("/Game/Automation/AnimSequenceBakeSubSequence/Sequences_%s"), *FGuid::NewGuid().ToString());
		Package.Reset(CreatePackage(*PackagePath));
		RootSequence.Reset(MakeLevelSequence(Package.Get(), TEXT("Root")));
		SubSequence.Reset(MakeLevelSequence(Package.Get(), TEXT("Sub")));

		UMovieSceneSubTrack* const SubTrack = RootSequence->GetMovieScene()->AddTrack<UMovieSceneSubTrack>();
		SubSection = SubTrack->AddSequence(SubSequence.Get(), FFrameNumber(0), TickResolution);

		Mesh.Reset(LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube")));

		ISequencerModule& SequencerModule = FModuleManager::LoadModuleChecked<ISequencerModule>(TEXT("Sequencer"));
		TWeakPtr<ISequencer> CreatedSequencer;
		const FDelegateHandle CreatedHandle = SequencerModule.RegisterOnSequencerCreated(
			FOnSequencerCreated::FDelegate::CreateLambda([&CreatedSequencer](TSharedRef<ISequencer> InSequencer) { CreatedSequencer = InSequencer; }));
		GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->OpenEditorForAsset(RootSequence.Get());
		SequencerModule.UnregisterOnSequencerCreated(CreatedHandle);

		Sequencer = CreatedSequencer.Pin();
		if (Sequencer)
		{
			bSavedEvaluateInIsolation = Sequencer->GetSequencerSettings()->ShouldEvaluateSubSequencesInIsolation();
			Sequencer->GetSequencerSettings()->SetEvaluateSubSequencesInIsolation(false);
			Sequencer->SetGlobalTime(FFrameTime(FFrameNumber(TickResolution / 2)));
			Sequencer->ForceEvaluate();
		}
	}

	~FSubSequenceFixture()
	{
		if (Sequencer)
		{
			Sequencer->GetSequencerSettings()->SetEvaluateSubSequencesInIsolation(bSavedEvaluateInIsolation);
		}
		Sequencer.Reset();
		GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->CloseAllEditorsForAsset(RootSequence.Get());

		RootSequence->ClearFlags(RF_Public | RF_Standalone);
		SubSequence->ClearFlags(RF_Public | RF_Standalone);
		Package->SetDirtyFlag(false);
	}

	/** Adds a spawnable skeletal mesh actor, set to spawn for the whole range, to the focused sequence */
	FGuid AddSpawnableToFocusedSequence()
	{
		FGuid SpawnableGuid;
		{
			// MakeNewSpawnable opens its own transaction
			const FScopedThrowawayTransactions ThrowawayTransactions;
			SpawnableGuid = Sequencer->MakeNewSpawnable(*Mesh);
		}
		UMovieScene* const MovieScene = Sequencer->GetFocusedMovieSceneSequence()->GetMovieScene();
		if (SpawnableGuid.IsValid() && !MovieScene->FindTrack<UMovieSceneSpawnTrack>(SpawnableGuid))
		{
			UMovieSceneSpawnTrack* const SpawnTrack = MovieScene->AddTrack<UMovieSceneSpawnTrack>(SpawnableGuid);
			UMovieSceneSection* const SpawnSection = SpawnTrack->CreateNewSection();
			SpawnSection->SetRange(TRange<FFrameNumber>::All());
			SpawnTrack->AddSection(*SpawnSection);
		}
		Sequencer->NotifyMovieSceneDataChanged(EMovieSceneDataChangeType::MovieSceneStructureItemAdded);
		Sequencer->ForceEvaluate();
		return SpawnableGuid;
	}

	/** Adds a possessable to InSequence that proxies InSpawnedActor, as Sequencer binds one dragged in */
	FGuid AddProxy(ULevelSequence& InSequence, FMovieSceneSequenceID InSequenceID, UObject* InSpawnedActor)
	{
		UMovieScene* const MovieScene = InSequence.GetMovieScene();
		const FGuid ProxyGuid = MovieScene->AddPossessable(TEXT("Proxy"), ASkeletalMeshActor::StaticClass());
		if (!MovieScene->FindPossessable(ProxyGuid)->BindSpawnableObject(InSequenceID, InSpawnedActor, Sequencer->GetSharedPlaybackState()))
		{
			return FGuid();
		}
		return ProxyGuid;
	}

	/** Adds a spawnable to the root sequence, which is focused, and returns the actor it spawned */
	ASkeletalMeshActor* AddSpawnableToRootSequence()
	{
		const FGuid SpawnableGuid = AddSpawnableToFocusedSequence();
		const TArrayView<TWeakObjectPtr<>> SpawnedObjects = Sequencer->FindBoundObjects(SpawnableGuid, MovieSceneSequenceID::Root);
		return SpawnedObjects.Num() == 1 ? Cast<ASkeletalMeshActor>(SpawnedObjects[0].Get()) : nullptr;
	}

	/** Plays MakeMovingRootAnimSequence on the binding in the focused sequence */
	void AddMovingRootAnimation(const FGuid& InBinding)
	{
		UMovieScene* const MovieScene = Sequencer->GetFocusedMovieSceneSequence()->GetMovieScene();
		UMovieSceneSkeletalAnimationTrack* const AnimTrack = MovieScene->AddTrack<UMovieSceneSkeletalAnimationTrack>(InBinding);
		AnimTrack->AddNewAnimation(FFrameNumber(0), MakeMovingRootAnimSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton()));
		Sequencer->NotifyMovieSceneDataChanged(EMovieSceneDataChangeType::MovieSceneStructureItemAdded);
		Sequencer->ForceEvaluate();
	}

	/** Bakes the binding in the focused sequence the way Bake Animation Sequence does, with the default export options */
	bool Bake(const FGuid& InBinding, UAnimSequence*& OutAnimSequence, TOptional<bool>& bOutEvaluatedInIsolation)
	{
		OutAnimSequence = NewObject<UAnimSequence>(GetTransientPackage(), NAME_None, RF_Transient);
		OutAnimSequence->SetSkeleton(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton());

		const FIsolationRecordingBakeScope BakeScope(Sequencer.ToSharedRef());
		const TSharedRef<FTestSkeletalAnimationTrackEditor> TrackEditor = MakeShared<FTestSkeletalAnimationTrackEditor>(Sequencer.ToSharedRef());
		const bool bBaked = TrackEditor->BakeAndLinkAnimSequence(OutAnimSequence, /*SkelMeshComp=*/nullptr, InBinding
			, /*bCreateSoftLink=*/false, /*bBake=*/true, /*bShowExportOptionsWindow=*/false);
		bOutEvaluatedInIsolation = BakeScope.bEvaluatedInIsolation;
		return bBaked;
	}

	/** How far the root bone travels across the baked animation, or a negative number if it has no root track */
	float GetBakedRootTravel(const UAnimSequence* InAnimSequence) const
	{
		const IAnimationDataModel* const Model = InAnimSequence->GetDataModel();
		TArray<FTransform> RootTransforms;
		if (Model)
		{
			Model->GetBoneTrackTransforms(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton()->GetReferenceSkeleton().GetBoneName(0), RootTransforms);
		}
		if (RootTransforms.Num() == 0)
		{
			return -1.0f;
		}

		float Travel = 0.0f;
		for (const FTransform& RootTransform : RootTransforms)
		{
			Travel = FMath::Max(Travel, static_cast<float>(FVector::Dist(RootTransform.GetTranslation(), RootTransforms[0].GetTranslation())));
		}
		return Travel;
	}

	TStrongObjectPtr<UPackage> Package;
	TStrongObjectPtr<ULevelSequence> RootSequence;
	TStrongObjectPtr<ULevelSequence> SubSequence;
	UMovieSceneSubSection* SubSection = nullptr;
	TStrongObjectPtr<USkeletalMesh> Mesh;
	TSharedPtr<ISequencer> Sequencer;
	bool bSavedEvaluateInIsolation = false;
};

} // namespace UE::Sequencer::AnimSequenceBakeSubSequenceTests

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAnimSequenceBakeProxyBindingInSubSequenceTest
	, "System.Engine.Sequencer.AnimSequenceBake.ProxyBindingInSubSequence"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FAnimSequenceBakeProxyBindingInSubSequenceTest::RunTest(const FString& InParameters)
{
	using namespace UE::Sequencer::AnimSequenceBakeSubSequenceTests;

	const FScopedBoolCVar CVarGuard(TEXT("Sequencer.SubsequenceAnimBakeInIsolation"), true);
	FSubSequenceFixture Fixture;
	UTEST_NOT_NULL(TEXT("The engine skeletal cube loaded"), Fixture.Mesh.Get());
	UTEST_TRUE(TEXT("Sequencer opened on the root sequence"), Fixture.Sequencer.IsValid());

	// The spawnable belongs to the root sequence
	const FGuid SpawnableGuid = Fixture.AddSpawnableToFocusedSequence();
	UTEST_TRUE(TEXT("The root sequence has a spawnable"), SpawnableGuid.IsValid());
	const TArrayView<TWeakObjectPtr<>> SpawnedObjects = Fixture.Sequencer->FindBoundObjects(SpawnableGuid, MovieSceneSequenceID::Root);
	UTEST_EQUAL(TEXT("The spawnable spawned"), SpawnedObjects.Num(), 1);
	ASkeletalMeshActor* const SpawnedActor = Cast<ASkeletalMeshActor>(SpawnedObjects[0].Get());
	UTEST_NOT_NULL(TEXT("The spawnable spawned a skeletal mesh actor"), SpawnedActor);

	// The sub-sequence proxies it: a possessable bound to the parent's spawnable, as Sequencer binds one dragged in
	Fixture.Sequencer->FocusSequenceInstance(*Fixture.SubSection);
	UTEST_TRUE(TEXT("The sub-sequence is focused"), Fixture.Sequencer->GetFocusedMovieSceneSequence() == Fixture.SubSequence.Get());
	UMovieScene* const SubMovieScene = Fixture.SubSequence->GetMovieScene();
	const FGuid ProxyGuid = SubMovieScene->AddPossessable(TEXT("Proxy"), ASkeletalMeshActor::StaticClass());
	UTEST_TRUE(TEXT("The proxy binds to the parent's spawnable")
		, SubMovieScene->FindPossessable(ProxyGuid)->BindSpawnableObject(Fixture.Sequencer->GetFocusedTemplateID(), SpawnedActor, Fixture.Sequencer->GetSharedPlaybackState()));
	Fixture.AddMovingRootAnimation(ProxyGuid);
	UTEST_TRUE(TEXT("The proxy resolves to the spawned actor"), Fixture.Sequencer->FindSpawnedObjectOrTemplate(ProxyGuid) == SpawnedActor);

	UAnimSequence* BakedAnimSequence = nullptr;
	TOptional<bool> bEvaluatedInIsolation;
	const bool bBaked = Fixture.Bake(ProxyGuid, BakedAnimSequence, bEvaluatedInIsolation);

	TestTrue(TEXT("The bake succeeded"), bBaked);
	const float BakedRootTravel = Fixture.GetBakedRootTravel(BakedAnimSequence);
	TestTrue(FString::Printf(TEXT("The baked root bone follows the proxy's animation (travels %.1f of %.1f)"), BakedRootTravel, RootTravel), BakedRootTravel > RootTravel * 0.5f);
	TestTrue(TEXT("The bake evaluated from the root, which owns the proxied spawnable"), bEvaluatedInIsolation.IsSet() && !bEvaluatedInIsolation.GetValue());
	TestFalse(TEXT("The bake leaves Evaluate Sub Sequences In Isolation off"), Fixture.Sequencer->GetSequencerSettings()->ShouldEvaluateSubSequencesInIsolation());

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAnimSequenceBakeSpawnableInSubSequenceTest
	, "System.Engine.Sequencer.AnimSequenceBake.SpawnableInSubSequence"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FAnimSequenceBakeSpawnableInSubSequenceTest::RunTest(const FString& InParameters)
{
	using namespace UE::Sequencer::AnimSequenceBakeSubSequenceTests;

	const FScopedBoolCVar CVarGuard(TEXT("Sequencer.SubsequenceAnimBakeInIsolation"), true);
	FSubSequenceFixture Fixture;
	UTEST_NOT_NULL(TEXT("The engine skeletal cube loaded"), Fixture.Mesh.Get());
	UTEST_TRUE(TEXT("Sequencer opened on the root sequence"), Fixture.Sequencer.IsValid());

	// A spawnable the sub-sequence owns itself bakes in isolation, so the parent's tracks do not leak into the bake
	Fixture.Sequencer->FocusSequenceInstance(*Fixture.SubSection);
	UTEST_TRUE(TEXT("The sub-sequence is focused"), Fixture.Sequencer->GetFocusedMovieSceneSequence() == Fixture.SubSequence.Get());
	const FGuid SpawnableGuid = Fixture.AddSpawnableToFocusedSequence();
	UTEST_TRUE(TEXT("The sub-sequence has a spawnable"), SpawnableGuid.IsValid());
	Fixture.AddMovingRootAnimation(SpawnableGuid);

	UAnimSequence* BakedAnimSequence = nullptr;
	TOptional<bool> bEvaluatedInIsolation;
	const bool bBaked = Fixture.Bake(SpawnableGuid, BakedAnimSequence, bEvaluatedInIsolation);

	TestTrue(TEXT("The bake succeeded"), bBaked);
	const float BakedRootTravel = Fixture.GetBakedRootTravel(BakedAnimSequence);
	TestTrue(FString::Printf(TEXT("The baked root bone follows the spawnable's animation (travels %.1f of %.1f)"), BakedRootTravel, RootTravel), BakedRootTravel > RootTravel * 0.5f);
	TestTrue(TEXT("The bake evaluated the sub-sequence in isolation"), bEvaluatedInIsolation.IsSet() && bEvaluatedInIsolation.GetValue());
	TestFalse(TEXT("The bake restores Evaluate Sub Sequences In Isolation"), Fixture.Sequencer->GetSequencerSettings()->ShouldEvaluateSubSequencesInIsolation());

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAnimSequenceBakeProxyOfProxyInSubSequenceTest
	, "System.Engine.Sequencer.AnimSequenceBake.ProxyOfProxyInSubSequence"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FAnimSequenceBakeProxyOfProxyInSubSequenceTest::RunTest(const FString& InParameters)
{
	using namespace UE::Sequencer::AnimSequenceBakeSubSequenceTests;

	const FScopedBoolCVar CVarGuard(TEXT("Sequencer.SubsequenceAnimBakeInIsolation"), true);
	FSubSequenceFixture Fixture;
	UTEST_NOT_NULL(TEXT("The engine skeletal cube loaded"), Fixture.Mesh.Get());
	UTEST_TRUE(TEXT("Sequencer opened on the root sequence"), Fixture.Sequencer.IsValid());

	ASkeletalMeshActor* const SpawnedActor = Fixture.AddSpawnableToRootSequence();
	UTEST_NOT_NULL(TEXT("The root sequence's spawnable spawned a skeletal mesh actor"), SpawnedActor);

	// The sub-sequence plays a nested sequence whose proxy targets the root's spawnable
	Fixture.Sequencer->FocusSequenceInstance(*Fixture.SubSection);
	UTEST_TRUE(TEXT("The sub-sequence is focused"), Fixture.Sequencer->GetFocusedMovieSceneSequence() == Fixture.SubSequence.Get());
	ULevelSequence* const NestedSequence = MakeLevelSequence(Fixture.Package.Get(), TEXT("Nested"));
	ON_SCOPE_EXIT
	{
		NestedSequence->ClearFlags(RF_Public | RF_Standalone);
	};
	Fixture.SubSequence->GetMovieScene()->AddTrack<UMovieSceneSubTrack>()->AddSequence(NestedSequence, FFrameNumber(0), TickResolution);
	Fixture.Sequencer->NotifyMovieSceneDataChanged(EMovieSceneDataChangeType::MovieSceneStructureItemAdded);
	Fixture.Sequencer->ForceEvaluate();

	FMovieSceneSequenceID NestedSequenceID = MovieSceneSequenceID::Invalid;
	if (const FMovieSceneSequenceHierarchy* Hierarchy = Fixture.Sequencer->GetEvaluationTemplate().GetHierarchy())
	{
		for (const TPair<FMovieSceneSequenceID, FMovieSceneSubSequenceData>& Pair : Hierarchy->AllSubSequenceData())
		{
			if (Pair.Value.GetSequence() == NestedSequence)
			{
				NestedSequenceID = Pair.Key;
			}
		}
	}
	UTEST_TRUE(TEXT("The nested sequence is in the hierarchy"), NestedSequenceID != MovieSceneSequenceID::Invalid);
	const FGuid NestedProxyGuid = Fixture.AddProxy(*NestedSequence, NestedSequenceID, SpawnedActor);
	UTEST_TRUE(TEXT("The nested proxy binds to the root's spawnable"), NestedProxyGuid.IsValid());

	// The focused sequence's proxy targets the nested proxy, so its first hop stays inside the focused sequence
	UMovieScene* const SubMovieScene = Fixture.SubSequence->GetMovieScene();
	const FGuid ProxyGuid = SubMovieScene->AddPossessable(TEXT("ProxyOfProxy"), ASkeletalMeshActor::StaticClass());
	SubMovieScene->FindPossessable(ProxyGuid)->SetSpawnableObjectBindingID(UE::MovieScene::FFixedObjectBindingID(NestedProxyGuid, NestedSequenceID));
	Fixture.AddMovingRootAnimation(ProxyGuid);
	UTEST_TRUE(TEXT("The proxy resolves through the nested proxy to the spawned actor"), Fixture.Sequencer->FindSpawnedObjectOrTemplate(ProxyGuid) == SpawnedActor);
	TestTrue(TEXT("The proxy of a proxy counts as a proxy for a spawnable outside the focused sequence")
		, UE::Sequencer::FSequencerBakingSetupRestore::IsProxyForSpawnableOutsideFocusedSequence(*Fixture.Sequencer, ProxyGuid));

	UAnimSequence* BakedAnimSequence = nullptr;
	TOptional<bool> bEvaluatedInIsolation;
	const bool bBaked = Fixture.Bake(ProxyGuid, BakedAnimSequence, bEvaluatedInIsolation);

	TestTrue(TEXT("The bake succeeded"), bBaked);
	const float BakedRootTravel = Fixture.GetBakedRootTravel(BakedAnimSequence);
	TestTrue(FString::Printf(TEXT("The baked root bone follows the proxy's animation (travels %.1f of %.1f)"), BakedRootTravel, RootTravel), BakedRootTravel > RootTravel * 0.5f);
	TestTrue(TEXT("The bake evaluated from the root, which owns the proxied spawnable"), bEvaluatedInIsolation.IsSet() && !bEvaluatedInIsolation.GetValue());

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAnimSequenceBakeSaveLinkedProxyAndSpawnableTest
	, "System.Engine.Sequencer.AnimSequenceBake.SaveLinkedProxyAndSpawnable"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FAnimSequenceBakeSaveLinkedProxyAndSpawnableTest::RunTest(const FString& InParameters)
{
	using namespace UE::Sequencer::AnimSequenceBakeSubSequenceTests;

	const FScopedBoolCVar CVarGuard(TEXT("Sequencer.SubsequenceAnimBakeInIsolation"), true);
	FSubSequenceFixture Fixture;
	UTEST_NOT_NULL(TEXT("The engine skeletal cube loaded"), Fixture.Mesh.Get());
	UTEST_TRUE(TEXT("Sequencer opened on the root sequence"), Fixture.Sequencer.IsValid());

	ASkeletalMeshActor* const SpawnedActor = Fixture.AddSpawnableToRootSequence();
	UTEST_NOT_NULL(TEXT("The root sequence's spawnable spawned a skeletal mesh actor"), SpawnedActor);

	// The focused sub-sequence links anim sequences to both a proxy of the root's spawnable and a spawnable of its own
	Fixture.Sequencer->FocusSequenceInstance(*Fixture.SubSection);
	UTEST_TRUE(TEXT("The sub-sequence is focused"), Fixture.Sequencer->GetFocusedMovieSceneSequence() == Fixture.SubSequence.Get());
	const FGuid ProxyGuid = Fixture.AddProxy(*Fixture.SubSequence, Fixture.Sequencer->GetFocusedTemplateID(), SpawnedActor);
	UTEST_TRUE(TEXT("The proxy binds to the parent's spawnable"), ProxyGuid.IsValid());
	Fixture.AddMovingRootAnimation(ProxyGuid);
	const FGuid SpawnableGuid = Fixture.AddSpawnableToFocusedSequence();
	UTEST_TRUE(TEXT("The sub-sequence has a spawnable"), SpawnableGuid.IsValid());
	Fixture.AddMovingRootAnimation(SpawnableGuid);

	// Saving a link writes its anim sequence's package, so keep them in /Temp and delete the files after
	const FString AnimPackagePath = FString::Printf(TEXT("/Temp/Automation/AnimSequenceBakeSubSequence/Anims_%s"), *FGuid::NewGuid().ToString());
	const TStrongObjectPtr<UPackage> AnimPackage(CreatePackage(*AnimPackagePath));
	ULevelSequenceAnimSequenceLink* const LevelAnimLink = NewObject<ULevelSequenceAnimSequenceLink>(Fixture.SubSequence.Get(), NAME_None, RF_Public | RF_Transactional);
	TArray<TStrongObjectPtr<UAnimSequence>> LinkedAnimSequences;
	for (const FGuid& Binding : { ProxyGuid, SpawnableGuid })
	{
		UAnimSequence* const AnimSequence = NewObject<UAnimSequence>(AnimPackage.Get(), *FString::Printf(TEXT("Linked_%s"), *Binding.ToString()), RF_Public | RF_Standalone);
		AnimSequence->SetSkeleton(Fixture.Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton());
		LinkedAnimSequences.Emplace(AnimSequence);
		FLevelSequenceAnimSequenceLinkItem& Item = LevelAnimLink->AnimSequenceLinks.AddDefaulted_GetRef();
		Item.SkelTrackGuid = Binding;
		Item.SetAnimSequence(AnimSequence);
	}
	Cast<IInterface_AssetUserData>(Fixture.SubSequence.Get())->AddAssetUserData(LevelAnimLink);
	ON_SCOPE_EXIT
	{
		for (const TStrongObjectPtr<UAnimSequence>& AnimSequence : LinkedAnimSequences)
		{
			AnimSequence->ClearFlags(RF_Public | RF_Standalone);
		}
		AnimPackage->SetDirtyFlag(false);
		IFileManager::Get().Delete(*FPackageName::LongPackageNameToFilename(AnimPackagePath, FPackageName::GetAssetPackageExtension()), false, false, true);
	};

	// The save path also bakes every recorder registered with Sequencer's baker: one per binding, and one for no binding
	USequencerBakeSubsystem* const BakeSubsystem = GEditor->GetEditorSubsystem<USequencerBakeSubsystem>();
	const TSharedPtr<UE::Sequencer::FSequencerBaker> Baker = BakeSubsystem ? BakeSubsystem->GetSequencerBaker(Fixture.Sequencer) : nullptr;
	UTEST_TRUE(TEXT("Sequencer has a baker"), Baker.IsValid());
	const TSharedRef<FIsolationRecordingBakeRecorder> ProxyRecorder = MakeShared<FIsolationRecordingBakeRecorder>(Fixture.Sequencer.ToSharedRef(), ProxyGuid);
	const TSharedRef<FIsolationRecordingBakeRecorder> SpawnableRecorder = MakeShared<FIsolationRecordingBakeRecorder>(Fixture.Sequencer.ToSharedRef(), SpawnableGuid);
	const TSharedRef<FIsolationRecordingBakeRecorder> UnboundRecorder = MakeShared<FIsolationRecordingBakeRecorder>(Fixture.Sequencer.ToSharedRef(), FGuid::NewGuid());
	TArray<TSharedPtr<ISequencerBakeRecorder>> Recorders = { ProxyRecorder, SpawnableRecorder, UnboundRecorder };
	for (TSharedPtr<ISequencerBakeRecorder>& Recorder : Recorders)
	{
		Baker->AddRecorder(Recorder, UE::AIE::ISequencerBaker::FRecorderOptions());
	}
	ON_SCOPE_EXIT
	{
		for (TSharedPtr<ISequencerBakeRecorder>& Recorder : Recorders)
		{
			Baker->RemoveRecorder(Recorder);
		}
	};

	// One-shot recorders that are queued but never registered, which the save must bake once each, in their own group
	const TSharedRef<FIsolationRecordingBakeRecorder> ProxyExtraRecorder = MakeShared<FIsolationRecordingBakeRecorder>(Fixture.Sequencer.ToSharedRef(), ProxyGuid);
	const TSharedRef<FIsolationRecordingBakeRecorder> SpawnableExtraRecorder = MakeShared<FIsolationRecordingBakeRecorder>(Fixture.Sequencer.ToSharedRef(), SpawnableGuid);

	const TSharedRef<FTestSkeletalAnimationTrackEditor> TrackEditor = MakeShared<FTestSkeletalAnimationTrackEditor>(Fixture.Sequencer.ToSharedRef());
	for (const bool bUseOldSave : { false, true })
	{
		const FString SavePath = bUseOldSave ? TEXT("old save path") : TEXT("save path");
		const FScopedBoolCVar SavePathGuard(TEXT("Sequencer.UseOldSaveLinkedAnimsWhenSaving"), bUseOldSave);
		const FIsolationRecordingBakeScope BakeScope(Fixture.Sequencer.ToSharedRef());
		ProxyRecorder->EvaluatedInIsolationPerBake.Reset();
		SpawnableRecorder->EvaluatedInIsolationPerBake.Reset();
		UnboundRecorder->EvaluatedInIsolationPerBake.Reset();
		// Editing a binding's tracks queues its recorder before the save, which must not bake it in the other group too
		TestTrue(FString::Printf(TEXT("The proxy's recorder was queued before saving (%s)"), *SavePath), Baker->AddRecorderToBake(Recorders[0]));
		if (!bUseOldSave)
		{
			// The old save path never bakes the baker's queue, so only queue these where they get baked and leave the queue
			Baker->AddExtraRecordersToBake({ SpawnableExtraRecorder, ProxyExtraRecorder });
		}
		TrackEditor->OnSequencerSaved(*Fixture.Sequencer);

		if (bUseOldSave)
		{
			TestTrue(TEXT("The old save path does not bake the baker's recorders"), ProxyRecorder->EvaluatedInIsolationPerBake.IsEmpty()
				&& SpawnableRecorder->EvaluatedInIsolationPerBake.IsEmpty() && UnboundRecorder->EvaluatedInIsolationPerBake.IsEmpty());
		}
		else
		{
			TestTrue(TEXT("The proxy's recorder baked once, from the root"), ProxyRecorder->EvaluatedInIsolationPerBake == TArray<bool>({ false }));
			TestTrue(TEXT("The sub-sequence's spawnable's recorder baked once, in isolation"), SpawnableRecorder->EvaluatedInIsolationPerBake == TArray<bool>({ true }));
			TestTrue(TEXT("A recorder for no linked binding baked once, in isolation"), UnboundRecorder->EvaluatedInIsolationPerBake == TArray<bool>({ true }));
			TestTrue(TEXT("A one-shot recorder queued for the proxy baked once, from the root"), ProxyExtraRecorder->EvaluatedInIsolationPerBake == TArray<bool>({ false }));
			TestTrue(TEXT("A one-shot recorder queued for the sub-sequence's spawnable baked once, in isolation"), SpawnableExtraRecorder->EvaluatedInIsolationPerBake == TArray<bool>({ true }));
		}

		// Each link bakes once; only the proxy's bake may leave isolation, which would change the other's bake range
		TestEqual(FString::Printf(TEXT("Both links baked (%s)"), *SavePath), BakeScope.EvaluatedInIsolationPerBake.Num(), 2);
		TestTrue(FString::Printf(TEXT("The sub-sequence's spawnable baked in isolation (%s)"), *SavePath), BakeScope.EvaluatedInIsolationPerBake.Contains(true));
		TestTrue(FString::Printf(TEXT("The proxy baked from the root (%s)"), *SavePath), BakeScope.EvaluatedInIsolationPerBake.Contains(false));
		for (const TStrongObjectPtr<UAnimSequence>& AnimSequence : LinkedAnimSequences)
		{
			const float BakedRootTravel = Fixture.GetBakedRootTravel(AnimSequence.Get());
			TestTrue(FString::Printf(TEXT("%s follows its binding's animation (travels %.1f of %.1f, %s)"), *AnimSequence->GetName(), BakedRootTravel, RootTravel, *SavePath), BakedRootTravel > RootTravel * 0.5f);
		}
		TestFalse(FString::Printf(TEXT("Saving restores Evaluate Sub Sequences In Isolation (%s)"), *SavePath), Fixture.Sequencer->GetSequencerSettings()->ShouldEvaluateSubSequencesInIsolation());
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAnimSequenceBakeChildOfProxyInSubSequenceTest
	, "System.Engine.Sequencer.AnimSequenceBake.ChildOfProxyInSubSequence"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FAnimSequenceBakeChildOfProxyInSubSequenceTest::RunTest(const FString& InParameters)
{
	using namespace UE::Sequencer::AnimSequenceBakeSubSequenceTests;

	const FScopedBoolCVar CVarGuard(TEXT("Sequencer.SubsequenceAnimBakeInIsolation"), true);
	FSubSequenceFixture Fixture;
	UTEST_NOT_NULL(TEXT("The engine skeletal cube loaded"), Fixture.Mesh.Get());
	UTEST_TRUE(TEXT("Sequencer opened on the root sequence"), Fixture.Sequencer.IsValid());

	ASkeletalMeshActor* const RootSpawnedActor = Fixture.AddSpawnableToRootSequence();
	UTEST_NOT_NULL(TEXT("The root sequence's spawnable spawned a skeletal mesh actor"), RootSpawnedActor);

	// The focused sub-sequence proxies the root's spawnable, and has a spawnable of its own
	Fixture.Sequencer->FocusSequenceInstance(*Fixture.SubSection);
	UTEST_TRUE(TEXT("The sub-sequence is focused"), Fixture.Sequencer->GetFocusedMovieSceneSequence() == Fixture.SubSequence.Get());
	const FMovieSceneSequenceID FocusedSequenceID = Fixture.Sequencer->GetFocusedTemplateID();
	const FGuid ParentProxyGuid = Fixture.AddProxy(*Fixture.SubSequence, FocusedSequenceID, RootSpawnedActor);
	UTEST_TRUE(TEXT("The parent proxy binds to the root's spawnable"), ParentProxyGuid.IsValid());
	const FGuid SubSpawnableGuid = Fixture.AddSpawnableToFocusedSequence();
	UTEST_TRUE(TEXT("The sub-sequence has a spawnable"), SubSpawnableGuid.IsValid());
	const TArrayView<TWeakObjectPtr<>> SubSpawnedObjects = Fixture.Sequencer->FindBoundObjects(SubSpawnableGuid, FocusedSequenceID);
	UTEST_EQUAL(TEXT("The sub-sequence's spawnable spawned"), SubSpawnedObjects.Num(), 1);
	ASkeletalMeshActor* const SubSpawnedActor = Cast<ASkeletalMeshActor>(SubSpawnedObjects[0].Get());
	UTEST_NOT_NULL(TEXT("The sub-sequence's spawnable spawned a skeletal mesh actor"), SubSpawnedActor);

	// A child of the parent proxy that is itself a proxy, of the sub-sequence's own spawnable. It only resolves through its
	// parent's objects, so it still needs the root's spawnable to spawn.
	UMovieScene* const SubMovieScene = Fixture.SubSequence->GetMovieScene();
	const FGuid ChildGuid = SubMovieScene->AddPossessable(TEXT("ChildProxy"), ASkeletalMeshActor::StaticClass());
	FMovieScenePossessable* const ChildPossessable = SubMovieScene->FindPossessable(ChildGuid);
	ChildPossessable->SetParent(ParentProxyGuid, SubMovieScene);
	UTEST_TRUE(TEXT("The child proxy binds to the sub-sequence's spawnable")
		, ChildPossessable->BindSpawnableObject(FocusedSequenceID, SubSpawnedActor, Fixture.Sequencer->GetSharedPlaybackState()));
	Fixture.AddMovingRootAnimation(ChildGuid);
	UTEST_TRUE(TEXT("The child proxy resolves to the sub-sequence's spawned actor"), Fixture.Sequencer->FindSpawnedObjectOrTemplate(ChildGuid) == SubSpawnedActor);

	TestTrue(TEXT("A child of a proxy for a spawnable outside the focused sequence counts as one")
		, UE::Sequencer::FSequencerBakingSetupRestore::IsProxyForSpawnableOutsideFocusedSequence(*Fixture.Sequencer, ChildGuid));
	TestFalse(TEXT("The sub-sequence's own spawnable does not count as one")
		, UE::Sequencer::FSequencerBakingSetupRestore::IsProxyForSpawnableOutsideFocusedSequence(*Fixture.Sequencer, SubSpawnableGuid));

	UAnimSequence* BakedAnimSequence = nullptr;
	TOptional<bool> bEvaluatedInIsolation;
	const bool bBaked = Fixture.Bake(ChildGuid, BakedAnimSequence, bEvaluatedInIsolation);

	TestTrue(TEXT("The bake succeeded"), bBaked);
	const float BakedRootTravel = Fixture.GetBakedRootTravel(BakedAnimSequence);
	TestTrue(FString::Printf(TEXT("The baked root bone follows the child proxy's animation (travels %.1f of %.1f)"), BakedRootTravel, RootTravel), BakedRootTravel > RootTravel * 0.5f);
	TestTrue(TEXT("The bake evaluated from the root, which owns the parent's spawnable"), bEvaluatedInIsolation.IsSet() && !bEvaluatedInIsolation.GetValue());

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAnimSequenceBakeProxyInRepeatedSubSequenceTest
	, "System.Engine.Sequencer.AnimSequenceBake.ProxyInRepeatedSubSequence"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FAnimSequenceBakeProxyInRepeatedSubSequenceTest::RunTest(const FString& InParameters)
{
	using namespace UE::Sequencer::AnimSequenceBakeSubSequenceTests;

	const FScopedBoolCVar CVarGuard(TEXT("Sequencer.SubsequenceAnimBakeInIsolation"), true);
	FSubSequenceFixture Fixture;
	UTEST_NOT_NULL(TEXT("The engine skeletal cube loaded"), Fixture.Mesh.Get());
	UTEST_TRUE(TEXT("Sequencer opened on the root sequence"), Fixture.Sequencer.IsValid());

	ASkeletalMeshActor* const SpawnedActor = Fixture.AddSpawnableToRootSequence();
	UTEST_NOT_NULL(TEXT("The root sequence's spawnable spawned a skeletal mesh actor"), SpawnedActor);

	// The root plays the sub-sequence a second time, on another track, for half as long
	UMovieSceneSubSection* const ShortSubSection = Fixture.RootSequence->GetMovieScene()->AddTrack<UMovieSceneSubTrack>()->AddSequence(Fixture.SubSequence.Get(), FFrameNumber(0), TickResolution / 2);
	UTEST_NOT_NULL(TEXT("The root plays the sub-sequence twice"), ShortSubSection);
	Fixture.Sequencer->NotifyMovieSceneDataChanged(EMovieSceneDataChangeType::MovieSceneStructureItemAdded);
	Fixture.Sequencer->SetGlobalTime(FFrameTime(FFrameNumber(TickResolution / 4)));
	Fixture.Sequencer->ForceEvaluate();

	// The sub-sequence's proxy, shared by both instances, plays the moving root animation
	Fixture.Sequencer->FocusSequenceInstance(*Fixture.SubSection);
	UTEST_TRUE(TEXT("The sub-sequence is focused"), Fixture.Sequencer->GetFocusedMovieSceneSequence() == Fixture.SubSequence.Get());
	const FGuid ProxyGuid = Fixture.AddProxy(*Fixture.SubSequence, Fixture.Sequencer->GetFocusedTemplateID(), SpawnedActor);
	UTEST_TRUE(TEXT("The proxy binds to the root's spawnable"), ProxyGuid.IsValid());
	Fixture.AddMovingRootAnimation(ProxyGuid);

	// Bake each instance, so that whichever one an asset lookup finds first, the other bake would take its range
	for (UMovieSceneSubSection* const Section : { Fixture.SubSection, ShortSubSection })
	{
		const TCHAR* const InstanceName = Section == ShortSubSection ? TEXT("short instance") : TEXT("full instance");
		Fixture.Sequencer->PopToSequenceInstance(MovieSceneSequenceID::Root);
		Fixture.Sequencer->FocusSequenceInstance(*Section);
		Fixture.Sequencer->SetGlobalTime(FFrameTime(FFrameNumber(TickResolution / 4)));
		Fixture.Sequencer->ForceEvaluate();
		UTEST_TRUE(FString::Printf(TEXT("The sub-sequence is focused (%s)"), InstanceName), Fixture.Sequencer->GetFocusedMovieSceneSequence() == Fixture.SubSequence.Get());
		UTEST_TRUE(FString::Printf(TEXT("The proxy resolves to the spawned actor (%s)"), InstanceName), Fixture.Sequencer->FindSpawnedObjectOrTemplate(ProxyGuid) == SpawnedActor);

		UAnimSequence* BakedAnimSequence = nullptr;
		TOptional<bool> bEvaluatedInIsolation;
		const bool bBaked = Fixture.Bake(ProxyGuid, BakedAnimSequence, bEvaluatedInIsolation);
		TestTrue(FString::Printf(TEXT("The bake succeeded (%s)"), InstanceName), bBaked);
		TestTrue(FString::Printf(TEXT("The bake evaluated from the root (%s)"), InstanceName), bEvaluatedInIsolation.IsSet() && !bEvaluatedInIsolation.GetValue());

		const double ExpectedLength = UE::MovieScene::DiscreteSize(Section->GetRange()) / static_cast<double>(TickResolution);
		const double BakedLength = BakedAnimSequence->GetPlayLength();
		TestTrue(FString::Printf(TEXT("The bake covers the focused instance's %.3fs, not the other instance's (baked %.3fs, %s)"), ExpectedLength, BakedLength, InstanceName)
			, FMath::Abs(BakedLength - ExpectedLength) <= 1.5 / DisplayRate);
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAnimSequenceBakeProxyInRepeatedTimeWarpedSubSequenceTest
	, "System.Engine.Sequencer.AnimSequenceBake.ProxyInRepeatedTimeWarpedSubSequence"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FAnimSequenceBakeProxyInRepeatedTimeWarpedSubSequenceTest::RunTest(const FString& InParameters)
{
	using namespace UE::Sequencer::AnimSequenceBakeSubSequenceTests;

	static constexpr double InnerPlayRate = 2.0;

	const FScopedBoolCVar CVarGuard(TEXT("Sequencer.SubsequenceAnimBakeInIsolation"), true);
	FSubSequenceFixture Fixture;
	UTEST_NOT_NULL(TEXT("The engine skeletal cube loaded"), Fixture.Mesh.Get());
	UTEST_TRUE(TEXT("Sequencer opened on the root sequence"), Fixture.Sequencer.IsValid());

	ASkeletalMeshActor* const SpawnedActor = Fixture.AddSpawnableToRootSequence();
	UTEST_NOT_NULL(TEXT("The root sequence's spawnable spawned a skeletal mesh actor"), SpawnedActor);

	// The root plays the sub-sequence a second time, on another track, for half as long
	UMovieSceneSubSection* const ShortSubSection = Fixture.RootSequence->GetMovieScene()->AddTrack<UMovieSceneSubTrack>()->AddSequence(Fixture.SubSequence.Get(), FFrameNumber(0), TickResolution / 2);
	UTEST_NOT_NULL(TEXT("The root plays the sub-sequence twice"), ShortSubSection);

	// The sub-sequence warps its own time to play twice as fast, so each instance plays twice its length of the sub-sequence
	UMovieSceneTimeWarpTrack* const TimeWarpTrack = Fixture.SubSequence->GetMovieScene()->AddTrack<UMovieSceneTimeWarpTrack>();
	UTEST_NOT_NULL(TEXT("The sub-sequence has a time-warp track"), TimeWarpTrack);
	UMovieSceneTimeWarpSection* const TimeWarpSection = Cast<UMovieSceneTimeWarpSection>(TimeWarpTrack->CreateNewSection());
	UTEST_NOT_NULL(TEXT("The time-warp track has a section"), TimeWarpSection);
	TimeWarpSection->SetRange(TRange<FFrameNumber>(FFrameNumber(0), FFrameNumber(TickResolution * 4)));
	TimeWarpSection->TimeWarp = FMovieSceneTimeWarpVariant(InnerPlayRate);
	TimeWarpTrack->AddSection(*TimeWarpSection);

	Fixture.Sequencer->NotifyMovieSceneDataChanged(EMovieSceneDataChangeType::MovieSceneStructureItemAdded);
	Fixture.Sequencer->SetGlobalTime(FFrameTime(FFrameNumber(TickResolution / 8)));
	Fixture.Sequencer->ForceEvaluate();

	// The sub-sequence's proxy, shared by both instances, plays the moving root animation
	Fixture.Sequencer->FocusSequenceInstance(*Fixture.SubSection);
	UTEST_TRUE(TEXT("The sub-sequence is focused"), Fixture.Sequencer->GetFocusedMovieSceneSequence() == Fixture.SubSequence.Get());
	const FGuid ProxyGuid = Fixture.AddProxy(*Fixture.SubSequence, Fixture.Sequencer->GetFocusedTemplateID(), SpawnedActor);
	UTEST_TRUE(TEXT("The proxy binds to the root's spawnable"), ProxyGuid.IsValid());
	Fixture.AddMovingRootAnimation(ProxyGuid);

	const FName RootBoneName = Fixture.Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton()->GetReferenceSkeleton().GetBoneName(0);
	for (UMovieSceneSubSection* const Section : { Fixture.SubSection, ShortSubSection })
	{
		const TCHAR* const InstanceName = Section == ShortSubSection ? TEXT("short instance") : TEXT("full instance");
		Fixture.Sequencer->PopToSequenceInstance(MovieSceneSequenceID::Root);
		Fixture.Sequencer->FocusSequenceInstance(*Section);
		Fixture.Sequencer->SetGlobalTime(FFrameTime(FFrameNumber(TickResolution / 8)));
		Fixture.Sequencer->ForceEvaluate();
		UTEST_TRUE(FString::Printf(TEXT("The sub-sequence is focused (%s)"), InstanceName), Fixture.Sequencer->GetFocusedMovieSceneSequence() == Fixture.SubSequence.Get());
		UTEST_TRUE(FString::Printf(TEXT("The proxy resolves to the spawned actor (%s)"), InstanceName), Fixture.Sequencer->FindSpawnedObjectOrTemplate(ProxyGuid) == SpawnedActor);

		UAnimSequence* BakedAnimSequence = nullptr;
		TOptional<bool> bEvaluatedInIsolation;
		const bool bBaked = Fixture.Bake(ProxyGuid, BakedAnimSequence, bEvaluatedInIsolation);
		UTEST_TRUE(FString::Printf(TEXT("The bake succeeded (%s)"), InstanceName), bBaked);
		TestTrue(FString::Printf(TEXT("The bake evaluated from the root (%s)"), InstanceName), bEvaluatedInIsolation.IsSet() && !bEvaluatedInIsolation.GetValue());

		// The bake samples the instance in its unwarped local time, which runs with the root, so it lasts as long as the
		// instance does in the root, not as long as the stretch of the sub-sequence the warp plays in that time
		const double ExpectedLength = UE::MovieScene::DiscreteSize(Section->GetRange()) / static_cast<double>(TickResolution);
		const double BakedLength = BakedAnimSequence->GetPlayLength();
		TestTrue(FString::Printf(TEXT("The bake covers the focused instance's %.3fs in the root, not its %.3fs of warped time (baked %.3fs, %s)"), ExpectedLength, ExpectedLength * InnerPlayRate, BakedLength, InstanceName)
			, FMath::Abs(BakedLength - ExpectedLength) <= 1.5 / DisplayRate);

		// Each baked frame is the root time it stands for, so the warped animation shows up in it at twice its speed
		TArray<FTransform> RootKeys;
		if (const IAnimationDataModel* const Model = BakedAnimSequence->GetDataModel())
		{
			Model->GetBoneTrackTransforms(RootBoneName, RootKeys);
		}
		const int32 ExpectedKeyCount = FMath::RoundToInt32(ExpectedLength * DisplayRate) + 1;
		UTEST_EQUAL(FString::Printf(TEXT("The bake has one root key per frame of the instance (%s)"), InstanceName), RootKeys.Num(), ExpectedKeyCount);
		for (int32 KeyIndex = 0; KeyIndex < RootKeys.Num(); ++KeyIndex)
		{
			const double WarpedSeconds = InnerPlayRate * KeyIndex / static_cast<double>(DisplayRate);
			if (WarpedSeconds > 1.0)
			{
				// Past the end of the one second animation, which the bake does not define
				break;
			}
			const double ExpectedTravel = RootTravel * WarpedSeconds;
			const double BakedTravel = RootKeys[KeyIndex].GetTranslation().X - RootKeys[0].GetTranslation().X;
			TestTrue(FString::Printf(TEXT("Baked frame %d samples root time %.3fs, where the animation has travelled %.1f (baked %.1f, %s)"), KeyIndex, KeyIndex / static_cast<double>(DisplayRate), ExpectedTravel, BakedTravel, InstanceName)
				, FMath::Abs(BakedTravel - ExpectedTravel) <= RootTravel * 0.02);
		}
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAnimSequenceBakeProxyUnderTimeWarpedParentTest
	, "System.Engine.Sequencer.AnimSequenceBake.ProxyUnderTimeWarpedParent"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FAnimSequenceBakeProxyUnderTimeWarpedParentTest::RunTest(const FString& InParameters)
{
	using namespace UE::Sequencer::AnimSequenceBakeSubSequenceTests;

	static constexpr double InnerPlayRate = 2.0;

	const auto AddTimeWarp = [](ULevelSequence& InSequence)
	{
		UMovieSceneTimeWarpTrack* const TimeWarpTrack = InSequence.GetMovieScene()->AddTrack<UMovieSceneTimeWarpTrack>();
		UMovieSceneTimeWarpSection* const TimeWarpSection = TimeWarpTrack ? Cast<UMovieSceneTimeWarpSection>(TimeWarpTrack->CreateNewSection()) : nullptr;
		if (!TimeWarpSection)
		{
			return false;
		}
		TimeWarpSection->SetRange(TRange<FFrameNumber>(FFrameNumber(0), FFrameNumber(TickResolution * 4)));
		TimeWarpSection->TimeWarp = FMovieSceneTimeWarpVariant(InnerPlayRate);
		TimeWarpTrack->AddSection(*TimeWarpSection);
		return true;
	};

	// The child is unwarped in the first case and warped as well in the second
	for (const bool bChildTimeWarped : { false, true })
	{
		const TCHAR* const CaseName = bChildTimeWarped ? TEXT("warped child") : TEXT("unwarped child");

		const FScopedBoolCVar CVarGuard(TEXT("Sequencer.SubsequenceAnimBakeInIsolation"), true);
		FSubSequenceFixture Fixture;
		UTEST_NOT_NULL(TEXT("The engine skeletal cube loaded"), Fixture.Mesh.Get());
		UTEST_TRUE(TEXT("Sequencer opened on the root sequence"), Fixture.Sequencer.IsValid());

		// The root plays the fixture's sub-sequence, the parent, for 1s. The parent warps its own time to play twice as fast, so
		// it plays 2s of itself, all of which a child sub-sequence covers.
		const TStrongObjectPtr<ULevelSequence> ChildSequence(MakeLevelSequence(Fixture.Package.Get(), TEXT("Child")));
		ON_SCOPE_EXIT
		{
			ChildSequence->ClearFlags(RF_Public | RF_Standalone);
		};
		ChildSequence->GetMovieScene()->SetPlaybackRange(FFrameNumber(0), TickResolution * 2);
		UMovieScene* const ParentMovieScene = Fixture.SubSequence->GetMovieScene();
		ParentMovieScene->SetPlaybackRange(FFrameNumber(0), TickResolution * 2);
		UTEST_TRUE(FString::Printf(TEXT("The parent has a time-warp (%s)"), CaseName), AddTimeWarp(*Fixture.SubSequence));
		UMovieSceneSubSection* const ChildSection = ParentMovieScene->AddTrack<UMovieSceneSubTrack>()->AddSequence(ChildSequence.Get(), FFrameNumber(0), TickResolution * 2);
		UTEST_NOT_NULL(FString::Printf(TEXT("The parent plays the child (%s)"), CaseName), ChildSection);
		if (bChildTimeWarped)
		{
			UTEST_TRUE(FString::Printf(TEXT("The child has a time-warp (%s)"), CaseName), AddTimeWarp(*ChildSequence));
		}
		Fixture.Sequencer->NotifyMovieSceneDataChanged(EMovieSceneDataChangeType::MovieSceneStructureItemAdded);
		Fixture.Sequencer->ForceEvaluate();

		// The root animates its own spawnable, so each baked frame shows which root time it sampled
		const FGuid SpawnableGuid = Fixture.AddSpawnableToFocusedSequence();
		const TArrayView<TWeakObjectPtr<>> SpawnedObjects = Fixture.Sequencer->FindBoundObjects(SpawnableGuid, MovieSceneSequenceID::Root);
		ASkeletalMeshActor* const SpawnedActor = SpawnedObjects.Num() == 1 ? Cast<ASkeletalMeshActor>(SpawnedObjects[0].Get()) : nullptr;
		UTEST_NOT_NULL(FString::Printf(TEXT("The root sequence's spawnable spawned a skeletal mesh actor (%s)"), CaseName), SpawnedActor);
		Fixture.AddMovingRootAnimation(SpawnableGuid);

		Fixture.Sequencer->FocusSequenceInstance(*Fixture.SubSection);
		Fixture.Sequencer->FocusSequenceInstance(*ChildSection);
		Fixture.Sequencer->SetGlobalTime(FFrameTime(FFrameNumber(TickResolution / 8)));
		Fixture.Sequencer->ForceEvaluate();
		UTEST_TRUE(FString::Printf(TEXT("The child is focused (%s)"), CaseName), Fixture.Sequencer->GetFocusedMovieSceneSequence() == ChildSequence.Get());
		const FGuid ProxyGuid = Fixture.AddProxy(*ChildSequence, Fixture.Sequencer->GetFocusedTemplateID(), SpawnedActor);
		UTEST_TRUE(FString::Printf(TEXT("The child's proxy binds to the root's spawnable (%s)"), CaseName), ProxyGuid.IsValid());
		UTEST_TRUE(FString::Printf(TEXT("The proxy resolves to the spawned actor (%s)"), CaseName), Fixture.Sequencer->FindSpawnedObjectOrTemplate(ProxyGuid) == SpawnedActor);

		UAnimSequence* BakedAnimSequence = nullptr;
		TOptional<bool> bEvaluatedInIsolation;
		const bool bBaked = Fixture.Bake(ProxyGuid, BakedAnimSequence, bEvaluatedInIsolation);
		UTEST_TRUE(FString::Printf(TEXT("The bake succeeded (%s)"), CaseName), bBaked);
		TestTrue(FString::Printf(TEXT("The bake evaluated from the root (%s)"), CaseName), bEvaluatedInIsolation.IsSet() && !bEvaluatedInIsolation.GetValue());

		// The bake samples through a transform that skips every warp, so it runs with the root: the child lasts as long as the
		// parent's instance does in the root, not as long as the stretch of the parent its warp plays in that time
		const double ExpectedLength = UE::MovieScene::DiscreteSize(Fixture.SubSection->GetRange()) / static_cast<double>(TickResolution);
		const double BakedLength = BakedAnimSequence->GetPlayLength();
		TestTrue(FString::Printf(TEXT("The bake covers the parent instance's %.3fs in the root, not its %.3fs of warped time (baked %.3fs, %s)"), ExpectedLength, ExpectedLength * InnerPlayRate, BakedLength, CaseName)
			, FMath::Abs(BakedLength - ExpectedLength) <= 1.5 / DisplayRate);

		// Baked frame k samples root time k / DisplayRate, where the root's animation has travelled that fraction of RootTravel
		TArray<FTransform> RootKeys;
		if (const IAnimationDataModel* const Model = BakedAnimSequence->GetDataModel())
		{
			Model->GetBoneTrackTransforms(Fixture.Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton()->GetReferenceSkeleton().GetBoneName(0), RootKeys);
		}
		const int32 ExpectedKeyCount = FMath::RoundToInt32(ExpectedLength * DisplayRate) + 1;
		TestEqual(FString::Printf(TEXT("The bake has one root key per frame of the parent instance (%s)"), CaseName), RootKeys.Num(), ExpectedKeyCount);
		for (int32 KeyIndex = 0; KeyIndex < FMath::Min(RootKeys.Num(), ExpectedKeyCount); ++KeyIndex)
		{
			const double ExpectedTravel = RootTravel * KeyIndex / static_cast<double>(DisplayRate);
			const double BakedTravel = RootKeys[KeyIndex].GetTranslation().X - RootKeys[0].GetTranslation().X;
			TestTrue(FString::Printf(TEXT("Baked frame %d samples root time %.3fs, where the animation has travelled %.1f (baked %.1f, %s)"), KeyIndex, KeyIndex / static_cast<double>(DisplayRate), ExpectedTravel, BakedTravel, CaseName)
				, FMath::Abs(BakedTravel - ExpectedTravel) <= RootTravel * 0.02);
		}
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAnimSequenceBakeProxyAtOtherTickResolutionTest
	, "System.Engine.Sequencer.AnimSequenceBake.ProxyAtOtherTickResolution"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FAnimSequenceBakeProxyAtOtherTickResolutionTest::RunTest(const FString& InParameters)
{
	using namespace UE::Sequencer::AnimSequenceBakeSubSequenceTests;

	const FScopedBoolCVar CVarGuard(TEXT("Sequencer.SubsequenceAnimBakeInIsolation"), true);
	FSubSequenceFixture Fixture;
	UTEST_NOT_NULL(TEXT("The engine skeletal cube loaded"), Fixture.Mesh.Get());
	UTEST_TRUE(TEXT("Sequencer opened on the root sequence"), Fixture.Sequencer.IsValid());

	// The sub-sequence ticks twice as fast as the root, which plays it at normal speed
	UMovieScene* const SubMovieScene = Fixture.SubSequence->GetMovieScene();
	SubMovieScene->SetTickResolutionDirectly(FFrameRate(TickResolution * 2, 1));
	SubMovieScene->SetPlaybackRange(FFrameNumber(0), TickResolution * 2);
	Fixture.Sequencer->NotifyMovieSceneDataChanged(EMovieSceneDataChangeType::MovieSceneStructureItemAdded);
	Fixture.Sequencer->ForceEvaluate();

	// The root sequence animates its own spawnable, so the root's tracks drive what the proxy bake records
	const FGuid SpawnableGuid = Fixture.AddSpawnableToFocusedSequence();
	UTEST_TRUE(TEXT("The root sequence has a spawnable"), SpawnableGuid.IsValid());
	const TArrayView<TWeakObjectPtr<>> SpawnedObjects = Fixture.Sequencer->FindBoundObjects(SpawnableGuid, MovieSceneSequenceID::Root);
	UTEST_EQUAL(TEXT("The spawnable spawned"), SpawnedObjects.Num(), 1);
	ASkeletalMeshActor* const SpawnedActor = Cast<ASkeletalMeshActor>(SpawnedObjects[0].Get());
	UTEST_NOT_NULL(TEXT("The spawnable spawned a skeletal mesh actor"), SpawnedActor);
	Fixture.AddMovingRootAnimation(SpawnableGuid);

	Fixture.Sequencer->FocusSequenceInstance(*Fixture.SubSection);
	UTEST_TRUE(TEXT("The sub-sequence is focused"), Fixture.Sequencer->GetFocusedMovieSceneSequence() == Fixture.SubSequence.Get());
	const FGuid ProxyGuid = Fixture.AddProxy(*Fixture.SubSequence, Fixture.Sequencer->GetFocusedTemplateID(), SpawnedActor);
	UTEST_TRUE(TEXT("The proxy binds to the root's spawnable"), ProxyGuid.IsValid());

	UAnimSequence* BakedAnimSequence = nullptr;
	TOptional<bool> bEvaluatedInIsolation;
	const bool bBaked = Fixture.Bake(ProxyGuid, BakedAnimSequence, bEvaluatedInIsolation);

	TestTrue(TEXT("The bake succeeded"), bBaked);
	TestTrue(TEXT("The bake evaluated from the root, which owns the proxied spawnable"), bEvaluatedInIsolation.IsSet() && !bEvaluatedInIsolation.GetValue());
	const float BakedRootTravel = Fixture.GetBakedRootTravel(BakedAnimSequence);
	TestTrue(FString::Printf(TEXT("The root's animation is sampled at root time, so the baked root bone travels all of it (%.1f of %.1f)"), BakedRootTravel, RootTravel), BakedRootTravel > RootTravel * 0.9f);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAnimSequenceBakeProxyAtOtherTickResolutionAutoBakeTest
	, "System.Engine.Sequencer.AnimSequenceBake.ProxyAtOtherTickResolutionAutoBake"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FAnimSequenceBakeProxyAtOtherTickResolutionAutoBakeTest::RunTest(const FString& InParameters)
{
	using namespace UE::Sequencer::AnimSequenceBakeSubSequenceTests;

	const FScopedBoolCVar CVarGuard(TEXT("Sequencer.SubsequenceAnimBakeInIsolation"), true);
	const FScopedBoolCVar SavePathGuard(TEXT("Sequencer.UseOldSaveLinkedAnimsWhenSaving"), false);
	FSubSequenceFixture Fixture;
	UTEST_NOT_NULL(TEXT("The engine skeletal cube loaded"), Fixture.Mesh.Get());
	UTEST_TRUE(TEXT("Sequencer opened on the root sequence"), Fixture.Sequencer.IsValid());

	// The sub-sequence ticks twice as fast as the root, which plays it at normal speed
	UMovieScene* const SubMovieScene = Fixture.SubSequence->GetMovieScene();
	SubMovieScene->SetTickResolutionDirectly(FFrameRate(TickResolution * 2, 1));
	SubMovieScene->SetPlaybackRange(FFrameNumber(0), TickResolution * 2);
	Fixture.Sequencer->NotifyMovieSceneDataChanged(EMovieSceneDataChangeType::MovieSceneStructureItemAdded);
	Fixture.Sequencer->ForceEvaluate();

	// The root sequence animates its own spawnable, so the root's tracks drive what the proxy's auto bake records
	const FGuid SpawnableGuid = Fixture.AddSpawnableToFocusedSequence();
	UTEST_TRUE(TEXT("The root sequence has a spawnable"), SpawnableGuid.IsValid());
	const TArrayView<TWeakObjectPtr<>> SpawnedObjects = Fixture.Sequencer->FindBoundObjects(SpawnableGuid, MovieSceneSequenceID::Root);
	UTEST_EQUAL(TEXT("The spawnable spawned"), SpawnedObjects.Num(), 1);
	ASkeletalMeshActor* const SpawnedActor = Cast<ASkeletalMeshActor>(SpawnedObjects[0].Get());
	UTEST_NOT_NULL(TEXT("The spawnable spawned a skeletal mesh actor"), SpawnedActor);
	Fixture.AddMovingRootAnimation(SpawnableGuid);

	Fixture.Sequencer->FocusSequenceInstance(*Fixture.SubSection);
	UTEST_TRUE(TEXT("The sub-sequence is focused"), Fixture.Sequencer->GetFocusedMovieSceneSequence() == Fixture.SubSequence.Get());
	const FGuid ProxyGuid = Fixture.AddProxy(*Fixture.SubSequence, Fixture.Sequencer->GetFocusedTemplateID(), SpawnedActor);
	UTEST_TRUE(TEXT("The proxy binds to the root's spawnable"), ProxyGuid.IsValid());

	USequencerBakeSubsystem* const BakeSubsystem = GEditor->GetEditorSubsystem<USequencerBakeSubsystem>();
	const TSharedPtr<UE::Sequencer::FSequencerBaker> Baker = BakeSubsystem ? BakeSubsystem->GetSequencerBaker(Fixture.Sequencer) : nullptr;
	UTEST_TRUE(TEXT("Sequencer has a baker"), Baker.IsValid());

	// The save writes the linked anim sequence's package, so keep it in /Temp and delete the file after
	const FString AnimPackagePath = FString::Printf(TEXT("/Temp/Automation/AnimSequenceBakeSubSequence/Anims_%s"), *FGuid::NewGuid().ToString());
	const TStrongObjectPtr<UPackage> AnimPackage(CreatePackage(*AnimPackagePath));
	const TStrongObjectPtr<UAnimSequence> LinkedAnimSequence(NewObject<UAnimSequence>(AnimPackage.Get(), TEXT("AutoBaked"), RF_Public | RF_Standalone | RF_Transactional));
	LinkedAnimSequence->SetSkeleton(Fixture.Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton());
	ON_SCOPE_EXIT
	{
		LinkedAnimSequence->ClearFlags(RF_Public | RF_Standalone);
		AnimPackage->SetDirtyFlag(false);
		IFileManager::Get().Delete(*FPackageName::LongPackageNameToFilename(AnimPackagePath, FPackageName::GetAssetPackageExtension()), false, false, true);
	};

	// Turn on Auto Bake for the proxy as the editor does, which links the anim sequence and registers its recorder
	TArray<ISequencerBakeRecorder*> AddedRecorders;
	const FDelegateHandle AddedHandle = Baker->OnAddBakeRecorder.AddLambda([&AddedRecorders](ISequencerBakeRecorder* InRecorder) { AddedRecorders.Add(InRecorder); });
	{
		const FScopedThrowawayTransactions ThrowawayTransactions;
		UE::Sequencer::FCommonAnimationTrackEditor::ConfigureAutoBake(Fixture.Sequencer, { ProxyGuid }, { LinkedAnimSequence.Get() });
	}
	Baker->OnAddBakeRecorder.Remove(AddedHandle);

	const TArray<FLevelSequenceAnimSequenceLinkItem*> LinkItems = UE::Sequencer::FCommonAnimationTrackEditor::GetLinkedAnimSequences(Fixture.Sequencer, ProxyGuid);
	UTEST_EQUAL(TEXT("Auto Bake linked one anim sequence to the proxy"), LinkItems.Num(), 1);
	UTEST_TRUE(TEXT("The link is to the test's anim sequence, with Auto Bake on")
		, LinkItems[0]->ResolveAnimSequence() == LinkedAnimSequence.Get() && LinkItems[0]->bAutoBake);
	UTEST_TRUE(TEXT("Auto Bake registered a recorder for the proxy with Sequencer's baker"), AddedRecorders.ContainsByPredicate([&ProxyGuid](ISequencerBakeRecorder* InRecorder)
	{
		return InRecorder && InRecorder->HasSequencerBinding(ProxyGuid);
	}));

	// Records whether the save's bake of the proxy's group evaluated in isolation
	const TSharedRef<FIsolationRecordingBakeRecorder> IsolationRecorder = MakeShared<FIsolationRecordingBakeRecorder>(Fixture.Sequencer.ToSharedRef(), ProxyGuid);
	TSharedPtr<ISequencerBakeRecorder> IsolationRecorderPtr = IsolationRecorder;
	Baker->AddRecorder(IsolationRecorderPtr, UE::AIE::ISequencerBaker::FRecorderOptions());
	ON_SCOPE_EXIT
	{
		Baker->RemoveRecorder(IsolationRecorderPtr);
	};

	// Saving bakes Auto Bake links through Sequencer's baker
	const TSharedRef<FTestSkeletalAnimationTrackEditor> TrackEditor = MakeShared<FTestSkeletalAnimationTrackEditor>(Fixture.Sequencer.ToSharedRef());
	TrackEditor->OnSequencerSaved(*Fixture.Sequencer);

	TestTrue(TEXT("The save baked the proxy once, from the root, which owns the proxied spawnable"), IsolationRecorder->EvaluatedInIsolationPerBake == TArray<bool>({ false }));
	const float BakedRootTravel = Fixture.GetBakedRootTravel(LinkedAnimSequence.Get());
	TestTrue(FString::Printf(TEXT("The baker evaluates root time at the root's tick resolution, so the auto-baked root bone travels all of the root's animation (%.1f of %.1f)"), BakedRootTravel, RootTravel), BakedRootTravel > RootTravel * 0.9f);
	TestFalse(TEXT("Saving restores Evaluate Sub Sequences In Isolation"), Fixture.Sequencer->GetSequencerSettings()->ShouldEvaluateSubSequencesInIsolation());

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAnimSequenceBakeFixtureKeepsRecentAssetsTest
	, "System.Engine.Sequencer.AnimSequenceBake.FixtureKeepsRecentAssets"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FAnimSequenceBakeFixtureKeepsRecentAssetsTest::RunTest(const FString& InParameters)
{
	using namespace UE::Sequencer::AnimSequenceBakeSubSequenceTests;

	const FMainMRUFavoritesList* const RecentAssets = FScopedRecentAssetsRestore::GetRecentAssets();
	UTEST_NOT_NULL(TEXT("The editor has a recent assets list"), RecentAssets);
	TArray<FString> ItemsBefore;
	for (int32 Index = 0; Index < RecentAssets->GetNumItems(); ++Index)
	{
		ItemsBefore.Add(RecentAssets->GetMRUItem(Index));
	}

	FString FixturePackageName;
	{
		FSubSequenceFixture Fixture;
		UTEST_TRUE(TEXT("Sequencer opened on the root sequence"), Fixture.Sequencer.IsValid());
		FixturePackageName = Fixture.Package->GetName();
		TestTrue(TEXT("Opening the test sequence added it to the recent assets"), RecentAssets->FindMRUItemIdx(FixturePackageName) != INDEX_NONE);
	}

	TArray<FString> ItemsAfter;
	for (int32 Index = 0; Index < RecentAssets->GetNumItems(); ++Index)
	{
		ItemsAfter.Add(RecentAssets->GetMRUItem(Index));
	}
	TestEqual(TEXT("The test sequence is no longer a recent asset"), RecentAssets->FindMRUItemIdx(FixturePackageName), int32(INDEX_NONE));
	TestTrue(FString::Printf(TEXT("The recent assets are as before, in the same order (%d before, %d after)"), ItemsBefore.Num(), ItemsAfter.Num()), ItemsAfter == ItemsBefore);

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
