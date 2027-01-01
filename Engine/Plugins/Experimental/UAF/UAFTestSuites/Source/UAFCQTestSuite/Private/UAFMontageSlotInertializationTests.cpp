// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS

#include "CQTest.h"
#include "UAFMontageSlotInertializationTestTypes.h"
#include "NotifyHandlerTestTypes.h"

#include "AlphaBlend.h"
#include "AnimNode/UAFRunAnimNodeComponent.h"
#include "Animation/AnimData/IAnimationDataController.h"
#include "Animation/AnimData/IAnimationDataModel.h"
#include "Animation/AnimInstance.h"
#include "Animation/AnimMontage.h"
#include "Animation/AnimSequence.h"
#include "Animation/Skeleton.h"
#include "Component/AnimNextComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/Engine.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "Features/IModularFeatures.h"
#include "GameFramework/Actor.h"
#include "GameFramework/WorldSettings.h"
#include "SkeletalMeshEngineData.h"
#include "UAF/AnimNodeCore/UAFAnimNodeDescEx.h"
#include "UAF/AnimNodes/UAFSequencePlayerNode.h"
#include "UAF/AnimNodes/Montage/UAFMontageSlotNode.h"
#include "UAF/Notify/UAFNotifyAssetInfo.h"
#include "UObject/StrongObjectPtr.h"

namespace UE::UAF::Tests::MontageSlotInertialization
{
	constexpr float DeltaTime = 1.0f / 30.0f;
	constexpr float InertializationDuration = 0.2f;

	// The montage pose sits far from the input pose, so which one the slot outputs is unambiguous
	const FVector InputPoseOffset(100.0, 0.0, 0.0);
	const FVector MontagePoseOffset(0.0, 100.0, 0.0);

	// The default sequencer-backed data model evaluates hand-authored transient sequences as reference pose.
	// Suspending the model-class features makes new sequences fall back to the legacy direct-track model, whose authored keys evaluate.
	struct FScopedLegacyAnimDataModel final
	{
		TArray<UE::Anim::DataModel::IAnimationDataModels*> SuspendedFeatures;

		FScopedLegacyAnimDataModel()
		{
			IModularFeatures& Features = IModularFeatures::Get();
			const FName FeatureName = UE::Anim::DataModel::IAnimationDataModels::GetModularFeatureName();
			SuspendedFeatures = Features.GetModularFeatureImplementations<UE::Anim::DataModel::IAnimationDataModels>(FeatureName);
			for (UE::Anim::DataModel::IAnimationDataModels* Feature : SuspendedFeatures)
			{
				Features.UnregisterModularFeature(FeatureName, Feature);
			}
		}

		~FScopedLegacyAnimDataModel()
		{
			IModularFeatures& Features = IModularFeatures::Get();
			const FName FeatureName = UE::Anim::DataModel::IAnimationDataModels::GetModularFeatureName();
			for (UE::Anim::DataModel::IAnimationDataModels* Feature : SuspendedFeatures)
			{
				Features.RegisterModularFeature(FeatureName, Feature);
			}
		}
	};

	// Creates a transient sequence holding every bone at its reference pose moved by InOffset, and by InVelocity over time.
	// Every bone is keyed, so whichever bone the probe reads first carries the offset.
	UAnimSequence* CreateOffsetPoseSequence(USkeleton* InSkeleton, const FVector& InOffset, float InDurationSeconds, const FVector& InVelocity = FVector::ZeroVector)
	{
		const FScopedLegacyAnimDataModel ScopedLegacyModel;

		UAnimSequence* Sequence = NewObject<UAnimSequence>(GetTransientPackage(), NAME_None, RF_Transient);
		Sequence->SetSkeleton(InSkeleton);

		constexpr int32 FramesPerSecond = 30;
		const int32 NumFrames = FMath::Max(1, FMath::CeilToInt(InDurationSeconds * FramesPerSecond));
		const FReferenceSkeleton& RefSkeleton = InSkeleton->GetReferenceSkeleton();

		IAnimationDataController& Controller = Sequence->GetController();
		Controller.OpenBracket(NSLOCTEXT("UAFMontageSlotInertializationTest", "InitSequence", "InitSequence"), false);
		Controller.InitializeModel();
		Controller.SetFrameRate(FFrameRate(FramesPerSecond, 1), false);
		Controller.SetNumberOfFrames(NumFrames, false);

		for (int32 BoneIndex = 0; BoneIndex < RefSkeleton.GetNum(); ++BoneIndex)
		{
			const FName BoneName = RefSkeleton.GetBoneName(BoneIndex);
			const FTransform& RefTransform = RefSkeleton.GetRefBonePose()[BoneIndex];

			TArray<FVector3f> PosKeys;
			TArray<FQuat4f> RotKeys;
			TArray<FVector3f> ScaleKeys;
			for (int32 Key = 0; Key <= NumFrames; ++Key)
			{
				const double KeyTime = static_cast<double>(Key) / FramesPerSecond;
				PosKeys.Add(FVector3f(RefTransform.GetTranslation() + InOffset + InVelocity * KeyTime));
				RotKeys.Add(FQuat4f(RefTransform.GetRotation()));
				ScaleKeys.Add(FVector3f(RefTransform.GetScale3D()));
			}

			Controller.AddBoneCurve(BoneName, false);
			Controller.SetBoneTrackKeys(BoneName, PosKeys, RotKeys, ScaleKeys, false);
		}

		// Without it the authored tracks never reach the samplers
		Controller.NotifyPopulated();
		Controller.CloseBracket(false);

		// Samplers read the compressed data, so compress the authored tracks synchronously
		Sequence->CacheDerivedDataForCurrentPlatform();
		Sequence->WaitOnExistingCompression();
		return Sequence;
	}

	TInstancedStruct<FUAFAnimNodeDesc> MakeProbedSlotDesc(UAnimSequence* InInputSequence, bool bInSupportInertialization, EUAFMontageSlotInertializationMode InInertializationMode,
		const FUAFExtrapolateTowardsSettings& InDeadBlendSettings)
	{
		TInstancedStruct<FUAFAnimNodeDesc> InputDesc;
		FUAFSequencePlayerNodeDesc& Input = InputDesc.InitializeAs<FUAFSequencePlayerNodeDesc>();
		Input.Sequence = InInputSequence;
		Input.LoopMode = EAnimAssetLoopMode::ForceLoop;

		TInstancedStruct<FUAFAnimNodeDesc> SlotDesc;
		FUAFMontageSlotNodeDesc& Slot = SlotDesc.InitializeAs<FUAFMontageSlotNodeDesc>();
		Slot.SlotName = FAnimSlotGroup::DefaultSlotName;
		Slot.bSupportInertialization = bInSupportInertialization;
		Slot.InertializationMode = InInertializationMode;
		Slot.DeadBlendSettings = InDeadBlendSettings;
		Slot.Input = FUAFAnimNodeDescEx::Make(InputDesc, {});

		TInstancedStruct<FUAFAnimNodeDesc> ProbeDesc;
		FUAFTestMontageSlotProbeNodeDesc& Probe = ProbeDesc.InitializeAs<FUAFTestMontageSlotProbeNodeDesc>();
		Probe.Input = SlotDesc;
		return ProbeDesc;
	}

	// Replays interrupt a long inertialization, and 7 updates apart no remaining time lands exactly on an update.
	constexpr float ReplayInertializationDuration = 1.0f;
	constexpr int32 ReplayIntervalTicks = 7;

	FMontageBlendSettings MakeInertialBlendSettings(EAlphaBlendOption InBlendOption = EAlphaBlendOption::Linear, float InDuration = InertializationDuration)
	{
		FMontageBlendSettings Settings(InDuration);
		Settings.BlendMode = EMontageBlendMode::Inertialization;
		Settings.Blend.BlendOption = InBlendOption;
		return Settings;
	}

	// The dead blend weight of the montage pose after the given number of updates into the blend.
	// A Linear montage blend does not ask for a blend option, so the dead blend uses the default one.
	double GetExpectedDeadBlendAlpha(int32 InNumUpdates, EAlphaBlendOption InBlendOption = UE::Anim::DefaultBlendOption)
	{
		return FAlphaBlend::AlphaToBlendOption(FMath::Clamp(InNumUpdates * DeltaTime / InertializationDuration, 0.0f, 1.0f), InBlendOption);
	}

	// How far the slot output has moved from the input pose towards the montage pose, 0 at the input pose and 1 at the montage pose
	double GetMontagePoseAlpha(const FVector& InTranslation, const FVector& InInputPoseTranslation)
	{
		const FVector OffsetDelta = MontagePoseOffset - InputPoseOffset;
		return FVector::DotProduct(InTranslation - InInputPoseTranslation, OffsetDelta) / OffsetDelta.SizeSquared();
	}
}

// Plays and stops montages on an actor driven by a UAF system whose root is a montage slot, ticking a game world so the
// montage component, the anim instance it creates and its inertialization requests all take part.
TEST_CLASS(FUAFMontageSlotInertializationTests, "Animation.UAF.Montage")
{
	UWorld* World = nullptr;
	AActor* Actor = nullptr;
	USkeletalMeshComponent* MeshComponent = nullptr;

	// Transient and referenced by nothing else until they are played, garbage collection must not take them between the ticks of a test
	TStrongObjectPtr<UAnimSequence> InputSequence;
	TStrongObjectPtr<UAnimMontage> Montage;

	// Translation of the probed bone at the input pose, recorded before any montage plays
	FVector InputPoseTranslation = FVector::ZeroVector;

	BEFORE_EACH()
	{
		using namespace UE::UAF::Tests::MontageSlotInertialization;

		UE::UAF::FUAFTestMontageSlotProbeNode::ResetRecordings();

		USkeletalMesh* SkeletalMesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
		ASSERT_THAT(IsNotNull(SkeletalMesh));
		FSkeletalMeshEngineData& EngineData = SkeletalMesh->GetPartial<FSkeletalMeshEngineData>();
		ASSERT_THAT(IsNotNull(EngineData.GetSkeleton()));

		InputSequence.Reset(CreateOffsetPoseSequence(EngineData.GetSkeleton(), InputPoseOffset, 1.0f));
		UAnimSequence* MontageSequence = CreateOffsetPoseSequence(EngineData.GetSkeleton(), MontagePoseOffset, 10.0f);
		Montage.Reset(UAnimMontage::CreateSlotAnimationAsDynamicMontage(MontageSequence, FAnimSlotGroup::DefaultSlotName, 0.0f, 0.0f));
		ASSERT_THAT(IsNotNull(Montage.Get()));

		World = UWorld::CreateWorld(EWorldType::Game, false, TEXT("UAFMontageSlotInertializationTest"));
		ASSERT_THAT(IsNotNull(World));
		FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Game);
		WorldContext.SetCurrentWorld(World);
		World->InitializeActorsForPlay(FURL());
		World->BeginPlay();

		// Without a game mode nothing starts play, so actors would never begin play and the UAF component would never activate
		World->GetWorldSettings()->NotifyBeginPlay();
		ASSERT_THAT(IsTrue(World->HasBegunPlay()));

		Actor = World->SpawnActor<AActor>();
		ASSERT_THAT(IsNotNull(Actor));

		// The montage component only binds to a mesh that UAF animates rather than an anim instance
		MeshComponent = NewObject<USkeletalMeshComponent>(Actor);
		MeshComponent->SetEnableAnimation(false);
		MeshComponent->SetSkeletalMesh(SkeletalMesh);
		Actor->SetRootComponent(MeshComponent);
		MeshComponent->RegisterComponent();
	}

	AFTER_EACH()
	{
		if (World)
		{
			// Ending play first and keeping the context until the world is gone keeps the teardown free of warnings
			World->EndPlay(EEndPlayReason::Quit);
			World->DestroyWorld(false);
			GEngine->DestroyWorldContext(World);
			World = nullptr;
		}
		Actor = nullptr;
		MeshComponent = nullptr;
		InputSequence.Reset();
		Montage.Reset();
		UE::UAF::FUAFTestMontageSlotProbeNode::ResetRecordings();
	}

	// The helpers below return false once they recorded a failure, so the test method can stop with ASSERT_THAT
	[[nodiscard]] bool StartSystem(bool bSupportInertialization, UE::UAF::EUAFMontageSlotInertializationMode InertializationMode = UE::UAF::EUAFMontageSlotInertializationMode::Inertialize,
		const UE::UAF::FUAFExtrapolateTowardsSettings& DeadBlendSettings = UE::UAF::FUAFExtrapolateTowardsSettings())
	{
		using namespace UE::UAF::Tests::MontageSlotInertialization;

		UUAFComponent* UAFComponent = NewObject<UUAFComponent>(Actor);
		Actor->AddInstanceComponent(UAFComponent);
		UAFComponent->SetAsset(TInstancedStruct<FUAFSystemFactoryAsset>::Make<FUAFSystemFactoryAsset_AnimNode>(
			UE::UAF::FUAFAnimNodeDescEx::Make(MakeProbedSlotDesc(InputSequence.Get(), bSupportInertialization, InertializationMode, DeadBlendSettings), {})));
		// The actor has begun play, so registering also begins play on the component, which activates it
		UAFComponent->RegisterComponent();

		// The slot needs one recorded output before it can inertialize, and the montage component binds to the mesh on the game thread
		Tick(2);
		const int32 NumEvaluationsBefore = UE::UAF::FUAFTestMontageSlotProbeAnimOp::RecordedTranslations.Num();
		Tick(1);
		const int32 NumEvaluationsAfter = UE::UAF::FUAFTestMontageSlotProbeAnimOp::RecordedTranslations.Num();

		if (!Assert.IsTrue(UAFComponent->IsActive(), TEXT("The UAF component did not activate"))
			|| !Assert.IsTrue(NumEvaluationsAfter > NumEvaluationsBefore, FString::Printf(TEXT("The system stopped evaluating, %d evaluations before the last tick and %d after"), NumEvaluationsBefore, NumEvaluationsAfter))
			|| !Assert.IsNotNull(MeshComponent->GetAnimInstance(), TEXT("The montage component did not create an anim instance on the mesh")))
		{
			return false;
		}

		InputPoseTranslation = UE::UAF::FUAFTestMontageSlotProbeAnimOp::RecordedTranslations.Last();
		return true;
	}

	void Tick(int32 NumTicks)
	{
		using namespace UE::UAF::Tests::MontageSlotInertialization;

		for (int32 TickIndex = 0; TickIndex < NumTicks; ++TickIndex)
		{
			// A tick function runs at most once per engine frame, and all of these ticks happen within one
			++GFrameCounter;
			World->Tick(LEVELTICK_All, DeltaTime);
		}
	}

	// Ticks once and returns how far the slot output is towards the montage pose, and which inertialization transition the slot blended through.
	[[nodiscard]] bool TickAndRecord(double& OutMontagePoseAlpha, UE::UAF::ETestInertializationTransition& OutTransition)
	{
		using namespace UE::UAF::Tests::MontageSlotInertialization;

		const int32 NumUpdatesBefore = UE::UAF::FUAFTestMontageSlotProbeNode::RecordedInertializationTransitions.Num();
		const int32 NumEvaluationsBefore = UE::UAF::FUAFTestMontageSlotProbeAnimOp::RecordedTranslations.Num();
		Tick(1);
		if (!Assert.IsTrue(UE::UAF::FUAFTestMontageSlotProbeNode::RecordedInertializationTransitions.Num() > NumUpdatesBefore, TEXT("The slot did not update this tick"))
			|| !Assert.IsTrue(UE::UAF::FUAFTestMontageSlotProbeAnimOp::RecordedTranslations.Num() > NumEvaluationsBefore, FString::Printf(TEXT("The slot output had no bone transforms on update %d"), NumUpdatesBefore)))
		{
			return false;
		}

		OutMontagePoseAlpha = GetMontagePoseAlpha(UE::UAF::FUAFTestMontageSlotProbeAnimOp::RecordedTranslations.Last(), InputPoseTranslation);
		OutTransition = UE::UAF::FUAFTestMontageSlotProbeNode::RecordedInertializationTransitions.Last();
		return true;
	}

	// Ticks past the inertialization and returns the last montage pose alpha. Fails if the transition outlives its duration.
	[[nodiscard]] bool TickUntilSettled(double& OutMontagePoseAlpha)
	{
		using namespace UE::UAF::Tests::MontageSlotInertialization;

		// The transition completes once its duration elapsed and the slot prunes it on the following update
		const int32 NumTicks = FMath::CeilToInt(InertializationDuration / DeltaTime) + 3;
		UE::UAF::ETestInertializationTransition Transition = UE::UAF::ETestInertializationTransition::None;
		for (int32 TickIndex = 0; TickIndex < NumTicks; ++TickIndex)
		{
			if (!TickAndRecord(OutMontagePoseAlpha, Transition))
			{
				return false;
			}
		}

		return Assert.IsTrue(Transition == UE::UAF::ETestInertializationTransition::None, TEXT("The inertialization transition was not pruned after its duration"));
	}

	// Replays the montage with a long inertialization, ticks once and returns what the probe saw.
	// Fails unless the slot built a new inertialization transition for the replay.
	[[nodiscard]] bool ReplayAndRecord(UE::UAF::FTestInertializationRecord& OutRecord)
	{
		using namespace UE::UAF::Tests::MontageSlotInertialization;

		const FMontageBlendSettings Settings = MakeInertialBlendSettings(EAlphaBlendOption::Linear, ReplayInertializationDuration);
		if (!Assert.IsTrue(MeshComponent->GetAnimInstance()->Montage_PlayWithBlendSettings(Montage.Get(), Settings) > 0.0f, TEXT("The montage did not play")))
		{
			return false;
		}

		const int32 NumUpdatesBefore = UE::UAF::FUAFTestMontageSlotProbeNode::RecordedInertializations.Num();
		Tick(1);
		if (!Assert.IsTrue(UE::UAF::FUAFTestMontageSlotProbeNode::RecordedInertializations.Num() > NumUpdatesBefore, TEXT("The slot did not update this tick")))
		{
			return false;
		}

		OutRecord = UE::UAF::FUAFTestMontageSlotProbeNode::RecordedInertializations.Last();
		return Assert.IsTrue(OutRecord.bNewTransition, TEXT("The slot did not build a new inertialization transition for the replay"));
	}

	// Puts a spawn modifier notify state with no SiteTag on the sequence the montage plays, over [InStart, InStart + InDuration].
	// The graph of these tests authors no injection site, so a modifier can only spawn at the implicit site of the montage player.
	[[nodiscard]] bool AddUntaggedSpawnStateToMontageSequence(float InStart, float InDuration)
	{
		UAnimSequence* Sequence = Cast<UAnimSequence>(Montage->SlotAnimTracks[0].AnimTrack.AnimSegments[0].GetAnimReference());
		if (!Assert.IsNotNull(Sequence, TEXT("The montage plays no sequence")))
		{
			return false;
		}

		FAnimNotifyEvent NotifyEvent;
		NotifyEvent.NotifyName = TEXT("TestUAFSpawnState");
		NotifyEvent.NotifyStateClass = NewObject<UUAFTestSpawnModifierNotifyState>(Sequence);
		NotifyEvent.SetTime(InStart);
		NotifyEvent.SetDuration(InDuration);
		NotifyEvent.TrackIndex = 0;
		Sequence->Notifies.Add(NotifyEvent);

		// What placing the state in the editor does
		return Assert.IsTrue(UE::UAF::Notify::UpdateNotifyAssetInfo(*Sequence), TEXT("The sequence was not flagged"))
			&& Assert.IsTrue(UE::UAF::Notify::NeedsImplicitInjectionSite(*Montage), TEXT("The montage does not read the flag of its sequence"));
	}

	TEST_METHOD(UntaggedSpawnNotify_SpawnsAtTheMontagePlayersImplicitSite)
	{
		using namespace UE::UAF::Tests::MontageSlotInertialization;

		UE::UAF::FUAFTestNotifySpawnedModifierNode::ResetCounters();
		ASSERT_THAT(IsTrue(AddUntaggedSpawnStateToMontageSequence(/*InStart*/ 0.2f, /*InDuration*/ 0.5f)));
		ASSERT_THAT(IsTrue(StartSystem(/*bSupportInertialization*/ false)));

		ASSERT_THAT(IsTrue(MeshComponent->GetAnimInstance()->Montage_Play(Montage.Get()) > 0.0f));

		// Inside the span: the montage player emitted the notify from inside its site, and the modifier spawned there
		Tick(FMath::CeilToInt(0.45f / DeltaTime));
		ASSERT_THAT(AreEqual(UE::UAF::FUAFTestNotifySpawnedModifierNode::AliveCount, 1));

		// Past the span: the notify end took the modifier out again
		Tick(FMath::CeilToInt(0.5f / DeltaTime));
		ASSERT_THAT(AreEqual(UE::UAF::FUAFTestNotifySpawnedModifierNode::AliveCount, 0));
	}

	TEST_METHOD(UntaggedSpawnNotify_StoppedMontageTakesItsModifierWithIt)
	{
		using namespace UE::UAF::Tests::MontageSlotInertialization;

		UE::UAF::FUAFTestNotifySpawnedModifierNode::ResetCounters();
		ASSERT_THAT(IsTrue(AddUntaggedSpawnStateToMontageSequence(/*InStart*/ 0.2f, /*InDuration*/ 5.0f)));
		ASSERT_THAT(IsTrue(StartSystem(/*bSupportInertialization*/ false)));

		UAnimInstance* AnimInstance = MeshComponent->GetAnimInstance();
		ASSERT_THAT(IsTrue(AnimInstance->Montage_Play(Montage.Get()) > 0.0f));
		Tick(FMath::CeilToInt(0.45f / DeltaTime));
		ASSERT_THAT(AreEqual(UE::UAF::FUAFTestNotifySpawnedModifierNode::AliveCount, 1));

		// The montage stops inside the span. Its player and the site around it go, and the modifier with them.
		AnimInstance->Montage_Stop(0.0f, Montage.Get());
		Tick(4);
		ASSERT_THAT(AreEqual(UE::UAF::FUAFTestNotifySpawnedModifierNode::AliveCount, 0));
	}

	TEST_METHOD(InertialPlay_BlendsAwayFromTheInputPose)
	{
		using namespace UE::UAF::Tests::MontageSlotInertialization;

		ASSERT_THAT(IsTrue(StartSystem(/*bSupportInertialization*/ true)));

		const float PlayLength = MeshComponent->GetAnimInstance()->Montage_PlayWithBlendSettings(Montage.Get(), MakeInertialBlendSettings());
		ASSERT_THAT(IsTrue(PlayLength > 0.0f, TEXT("The montage did not play")));

		// The montage is at full weight right away, the inertial transition hides the snap
		double MontagePoseAlpha = 1.0;
		UE::UAF::ETestInertializationTransition Transition = UE::UAF::ETestInertializationTransition::None;
		ASSERT_THAT(IsTrue(TickAndRecord(MontagePoseAlpha, Transition)));
		ASSERT_THAT(IsTrue(Transition == UE::UAF::ETestInertializationTransition::Inertial, TEXT("The slot did not create an inertial transition for an inertializing montage")));
		ASSERT_THAT(IsTrue(MontagePoseAlpha < 0.1, FString::Printf(TEXT("The first update after the play should stay at the input pose, was %.3f of the way to the montage pose"), MontagePoseAlpha)));

		// Moving towards the montage pose while the offset decays
		double NextMontagePoseAlpha = 0.0;
		ASSERT_THAT(IsTrue(TickAndRecord(NextMontagePoseAlpha, Transition)));
		ASSERT_THAT(IsTrue(Transition == UE::UAF::ETestInertializationTransition::Inertial));
		ASSERT_THAT(IsTrue(NextMontagePoseAlpha > MontagePoseAlpha, TEXT("The slot output did not move towards the montage pose")));

		double SettledMontagePoseAlpha = 0.0;
		ASSERT_THAT(IsTrue(TickUntilSettled(SettledMontagePoseAlpha)));
		ASSERT_THAT(IsNear(1.0, SettledMontagePoseAlpha, 0.01));
	}

	TEST_METHOD(InertialStop_BlendsAwayFromTheMontagePose)
	{
		using namespace UE::UAF::Tests::MontageSlotInertialization;

		ASSERT_THAT(IsTrue(StartSystem(/*bSupportInertialization*/ true)));

		UAnimInstance* AnimInstance = MeshComponent->GetAnimInstance();
		ASSERT_THAT(IsTrue(AnimInstance->Montage_PlayWithBlendSettings(Montage.Get(), MakeInertialBlendSettings()) > 0.0f));

		double MontagePoseAlpha = 0.0;
		ASSERT_THAT(IsTrue(TickUntilSettled(MontagePoseAlpha)));
		ASSERT_THAT(IsNear(1.0, MontagePoseAlpha, 0.01));

		AnimInstance->Montage_StopWithBlendSettings(MakeInertialBlendSettings(), Montage.Get());

		UE::UAF::ETestInertializationTransition Transition = UE::UAF::ETestInertializationTransition::None;
		ASSERT_THAT(IsTrue(TickAndRecord(MontagePoseAlpha, Transition)));
		ASSERT_THAT(IsTrue(Transition == UE::UAF::ETestInertializationTransition::Inertial, TEXT("The slot did not create an inertial transition for a montage that stopped inertializing")));
		ASSERT_THAT(IsTrue(MontagePoseAlpha > 0.9, FString::Printf(TEXT("The first update after the stop should stay at the montage pose, was %.3f of the way there"), MontagePoseAlpha)));

		ASSERT_THAT(IsTrue(TickUntilSettled(MontagePoseAlpha)));
		ASSERT_THAT(IsNear(0.0, MontagePoseAlpha, 0.01));
	}

	TEST_METHOD(WithoutSupport_InertialPlaySnaps)
	{
		using namespace UE::UAF::Tests::MontageSlotInertialization;

		ASSERT_THAT(IsTrue(StartSystem(/*bSupportInertialization*/ false)));

		ASSERT_THAT(IsTrue(MeshComponent->GetAnimInstance()->Montage_PlayWithBlendSettings(Montage.Get(), MakeInertialBlendSettings()) > 0.0f));

		double MontagePoseAlpha = 0.0;
		UE::UAF::ETestInertializationTransition Transition = UE::UAF::ETestInertializationTransition::Inertial;
		ASSERT_THAT(IsTrue(TickAndRecord(MontagePoseAlpha, Transition)));
		ASSERT_THAT(IsTrue(Transition == UE::UAF::ETestInertializationTransition::None, TEXT("A slot that does not support inertialization created an inertialization transition")));
		ASSERT_THAT(IsNear(1.0, MontagePoseAlpha, 0.01));
	}

	TEST_METHOD(DeadBlendPlay_BlendsFromInput)
	{
		using namespace UE::UAF::Tests::MontageSlotInertialization;

		ASSERT_THAT(IsTrue(StartSystem(/*bSupportInertialization*/ true, UE::UAF::EUAFMontageSlotInertializationMode::DeadBlend)));
		ASSERT_THAT(IsTrue(MeshComponent->GetAnimInstance()->Montage_PlayWithBlendSettings(Montage.Get(), MakeInertialBlendSettings()) > 0.0f));

		// The poses don't move, so the dead blend is a plain cross-fade following the blend curve.
		for (int32 NumUpdates = 1; NumUpdates <= 2; ++NumUpdates)
		{
			double MontagePoseAlpha = 0.0;
			UE::UAF::ETestInertializationTransition Transition = UE::UAF::ETestInertializationTransition::None;
			ASSERT_THAT(IsTrue(TickAndRecord(MontagePoseAlpha, Transition)));
			ASSERT_THAT(IsTrue(Transition == UE::UAF::ETestInertializationTransition::DeadBlend, TEXT("The slot did not create a dead blend transition for an inertializing montage")));
			ASSERT_THAT(IsNear(GetExpectedDeadBlendAlpha(NumUpdates), MontagePoseAlpha, 0.02));
		}

		double SettledMontagePoseAlpha = 0.0;
		ASSERT_THAT(IsTrue(TickUntilSettled(SettledMontagePoseAlpha)));
		ASSERT_THAT(IsNear(1.0, SettledMontagePoseAlpha, 0.01));
	}

	TEST_METHOD(DeadBlendStop_BlendsFromMontage)
	{
		using namespace UE::UAF::Tests::MontageSlotInertialization;

		ASSERT_THAT(IsTrue(StartSystem(/*bSupportInertialization*/ true, UE::UAF::EUAFMontageSlotInertializationMode::DeadBlend)));

		UAnimInstance* AnimInstance = MeshComponent->GetAnimInstance();
		ASSERT_THAT(IsTrue(AnimInstance->Montage_PlayWithBlendSettings(Montage.Get(), MakeInertialBlendSettings()) > 0.0f));

		double MontagePoseAlpha = 0.0;
		ASSERT_THAT(IsTrue(TickUntilSettled(MontagePoseAlpha)));
		ASSERT_THAT(IsNear(1.0, MontagePoseAlpha, 0.01));

		AnimInstance->Montage_StopWithBlendSettings(MakeInertialBlendSettings(), Montage.Get());

		UE::UAF::ETestInertializationTransition Transition = UE::UAF::ETestInertializationTransition::None;
		ASSERT_THAT(IsTrue(TickAndRecord(MontagePoseAlpha, Transition)));
		ASSERT_THAT(IsTrue(Transition == UE::UAF::ETestInertializationTransition::DeadBlend, TEXT("The slot did not create a dead blend transition for a montage that stopped inertializing")));
		ASSERT_THAT(IsNear(1.0 - GetExpectedDeadBlendAlpha(1), MontagePoseAlpha, 0.02));

		ASSERT_THAT(IsTrue(TickUntilSettled(MontagePoseAlpha)));
		ASSERT_THAT(IsNear(0.0, MontagePoseAlpha, 0.01));
	}

	TEST_METHOD(DeadBlendPlay_ExtrapolatesMovingInput)
	{
		using namespace UE::UAF::Tests::MontageSlotInertialization;

		// The input rises, away from the montage pose, long enough not to loop during the test.
		const FVector InputVelocity(0.0, 0.0, 300.0);
		InputSequence.Reset(CreateOffsetPoseSequence(MeshComponent->GetSkeletalMeshAsset()->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), InputPoseOffset, 10.0f, InputVelocity));

		ASSERT_THAT(IsTrue(StartSystem(/*bSupportInertialization*/ true, UE::UAF::EUAFMontageSlotInertializationMode::DeadBlend)));
		const FVector LastInputTranslation = UE::UAF::FUAFTestMontageSlotProbeAnimOp::RecordedTranslations.Last();

		ASSERT_THAT(IsTrue(MeshComponent->GetAnimInstance()->Montage_PlayWithBlendSettings(Montage.Get(), MakeInertialBlendSettings()) > 0.0f));

		double MontagePoseAlpha = 0.0;
		UE::UAF::ETestInertializationTransition Transition = UE::UAF::ETestInertializationTransition::None;
		ASSERT_THAT(IsTrue(TickAndRecord(MontagePoseAlpha, Transition)));
		ASSERT_THAT(IsTrue(Transition == UE::UAF::ETestInertializationTransition::DeadBlend));

		// Cross-fading the last recorded input would pull it down towards the montage pose.
		// Extrapolating carries it on upwards.
		const FVector OutputTranslation = UE::UAF::FUAFTestMontageSlotProbeAnimOp::RecordedTranslations.Last();
		ASSERT_THAT(IsTrue(OutputTranslation.Z > LastInputTranslation.Z,
			FString::Printf(TEXT("The first update after the play should continue the input's motion, went from %.2f to %.2f"), LastInputTranslation.Z, OutputTranslation.Z)));
	}

	TEST_METHOD(DeadBlendPlay_UsesSlotSettings)
	{
		using namespace UE::UAF::Tests::MontageSlotInertialization;

		const FVector InputVelocity(0.0, 0.0, 300.0);
		InputSequence.Reset(CreateOffsetPoseSequence(MeshComponent->GetSkeletalMeshAsset()->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), InputPoseOffset, 10.0f, InputVelocity));

		// Without any translation velocity the slot output is not extrapolated, only cross-faded.
		UE::UAF::FUAFExtrapolateTowardsSettings Frozen;
		Frozen.MaxTranslationVelocity = 0.0f;
		ASSERT_THAT(IsTrue(StartSystem(/*bSupportInertialization*/ true, UE::UAF::EUAFMontageSlotInertializationMode::DeadBlend, Frozen)));
		const FVector LastInputTranslation = UE::UAF::FUAFTestMontageSlotProbeAnimOp::RecordedTranslations.Last();

		ASSERT_THAT(IsTrue(MeshComponent->GetAnimInstance()->Montage_PlayWithBlendSettings(Montage.Get(), MakeInertialBlendSettings()) > 0.0f));

		double MontagePoseAlpha = 0.0;
		UE::UAF::ETestInertializationTransition Transition = UE::UAF::ETestInertializationTransition::None;
		ASSERT_THAT(IsTrue(TickAndRecord(MontagePoseAlpha, Transition)));
		ASSERT_THAT(IsTrue(Transition == UE::UAF::ETestInertializationTransition::DeadBlend));

		// The cross-fade pulls the last recorded input down towards the montage pose.
		const FVector OutputTranslation = UE::UAF::FUAFTestMontageSlotProbeAnimOp::RecordedTranslations.Last();
		ASSERT_THAT(IsTrue(OutputTranslation.Z < LastInputTranslation.Z,
			FString::Printf(TEXT("The slot's dead blend settings should stop the extrapolation, went from %.2f to %.2f"), LastInputTranslation.Z, OutputTranslation.Z)));
	}

	TEST_METHOD(DeadBlendPlay_UsesMontageBlendMode)
	{
		using namespace UE::UAF::Tests::MontageSlotInertialization;

		ASSERT_THAT(IsTrue(StartSystem(/*bSupportInertialization*/ true, UE::UAF::EUAFMontageSlotInertializationMode::DeadBlend)));

		// A non-Linear montage blend asks the inertialization for its blend option.
		// CircularIn stays well clear of the default curve, so ignoring the request's blend option would fail.
		const EAlphaBlendOption BlendOption = EAlphaBlendOption::CircularIn;
		ASSERT_THAT(IsTrue(MeshComponent->GetAnimInstance()->Montage_PlayWithBlendSettings(Montage.Get(), MakeInertialBlendSettings(BlendOption)) > 0.0f));

		for (int32 NumUpdates = 1; NumUpdates <= 3; ++NumUpdates)
		{
			ASSERT_THAT(IsTrue(FMath::Abs(GetExpectedDeadBlendAlpha(NumUpdates, BlendOption) - GetExpectedDeadBlendAlpha(NumUpdates)) > 0.02,
				TEXT("The montage blend option must differ from the default one by more than the tolerance")));

			double MontagePoseAlpha = 0.0;
			UE::UAF::ETestInertializationTransition Transition = UE::UAF::ETestInertializationTransition::None;
			ASSERT_THAT(IsTrue(TickAndRecord(MontagePoseAlpha, Transition)));
			ASSERT_THAT(IsTrue(Transition == UE::UAF::ETestInertializationTransition::DeadBlend));
			ASSERT_THAT(IsNear(GetExpectedDeadBlendAlpha(NumUpdates, BlendOption), MontagePoseAlpha, 0.02));
		}
	}

	TEST_METHOD(DeadBlendWithoutSupport_Snaps)
	{
		using namespace UE::UAF::Tests::MontageSlotInertialization;

		ASSERT_THAT(IsTrue(StartSystem(/*bSupportInertialization*/ false, UE::UAF::EUAFMontageSlotInertializationMode::DeadBlend)));
		ASSERT_THAT(IsTrue(MeshComponent->GetAnimInstance()->Montage_PlayWithBlendSettings(Montage.Get(), MakeInertialBlendSettings()) > 0.0f));

		double MontagePoseAlpha = 0.0;
		UE::UAF::ETestInertializationTransition Transition = UE::UAF::ETestInertializationTransition::DeadBlend;
		ASSERT_THAT(IsTrue(TickAndRecord(MontagePoseAlpha, Transition)));
		ASSERT_THAT(IsTrue(Transition == UE::UAF::ETestInertializationTransition::None, TEXT("The mode alone made a slot without inertialization support create an inertialization transition")));
		ASSERT_THAT(IsNear(1.0, MontagePoseAlpha, 0.01));
	}

	TEST_METHOD(DeadBlendStopMidBlend_DoesNotJump)
	{
		using namespace UE::UAF::Tests::MontageSlotInertialization;

		ASSERT_THAT(IsTrue(StartSystem(/*bSupportInertialization*/ true, UE::UAF::EUAFMontageSlotInertializationMode::DeadBlend)));

		UAnimInstance* AnimInstance = MeshComponent->GetAnimInstance();
		ASSERT_THAT(IsTrue(AnimInstance->Montage_PlayWithBlendSettings(Montage.Get(), MakeInertialBlendSettings()) > 0.0f));

		// Halfway into the blend in.
		double MontagePoseAlpha = 0.0;
		UE::UAF::ETestInertializationTransition Transition = UE::UAF::ETestInertializationTransition::None;
		for (int32 TickIndex = 0; TickIndex < 3; ++TickIndex)
		{
			ASSERT_THAT(IsTrue(TickAndRecord(MontagePoseAlpha, Transition)));
		}
		ASSERT_THAT(IsTrue(MontagePoseAlpha > 0.3, FString::Printf(TEXT("The blend in should be under way, was %.3f of the way to the montage pose"), MontagePoseAlpha)));

		// Snapping back to the input would drop all of that in one update.
		AnimInstance->Montage_StopWithBlendSettings(MakeInertialBlendSettings(), Montage.Get());

		const double MontagePoseAlphaBeforeStop = MontagePoseAlpha;
		ASSERT_THAT(IsTrue(TickAndRecord(MontagePoseAlpha, Transition)));
		ASSERT_THAT(IsTrue(Transition == UE::UAF::ETestInertializationTransition::DeadBlend));
		ASSERT_THAT(IsTrue(FMath::Abs(MontagePoseAlpha - MontagePoseAlphaBeforeStop) < 0.2,
			FString::Printf(TEXT("The stop jumped from %.3f to %.3f of the way to the montage pose"), MontagePoseAlphaBeforeStop, MontagePoseAlpha)));

		ASSERT_THAT(IsTrue(TickUntilSettled(MontagePoseAlpha)));
		ASSERT_THAT(IsNear(0.0, MontagePoseAlpha, 0.01));
	}

	TEST_METHOD(InertialReplay_FirstInterruptionBlendsForTheFullDuration)
	{
		using namespace UE::UAF::Tests::MontageSlotInertialization;

		ASSERT_THAT(IsTrue(StartSystem(/*bSupportInertialization*/ true)));

		UE::UAF::FTestInertializationRecord Record;
		ASSERT_THAT(IsTrue(ReplayAndRecord(Record)));
		ASSERT_THAT(IsNear(ReplayInertializationDuration - DeltaTime, Record.TimeRemaining, 1.0e-3f));

		// The first interruption only records the time the first inertialization had left.
		Tick(ReplayIntervalTicks - 1);
		ASSERT_THAT(IsTrue(ReplayAndRecord(Record)));
		ASSERT_THAT(IsNear(ReplayInertializationDuration - DeltaTime, Record.TimeRemaining, 1.0e-3f));
	}

	TEST_METHOD(InertialReplay_SecondInterruptionIsShortenedByTheTimeLeft)
	{
		using namespace UE::UAF::Tests::MontageSlotInertialization;

		ASSERT_THAT(IsTrue(StartSystem(/*bSupportInertialization*/ true)));

		UE::UAF::FTestInertializationRecord Record;
		ASSERT_THAT(IsTrue(ReplayAndRecord(Record)));
		Tick(ReplayIntervalTicks - 1);
		ASSERT_THAT(IsTrue(ReplayAndRecord(Record)));
		Tick(ReplayIntervalTicks - 1);

		// The slot reads the time left in the interrupted inertialization before that inertialization updates, so it sees the last recorded value.
		const float TimeLeft = UE::UAF::FUAFTestMontageSlotProbeNode::RecordedInertializations.Last().TimeRemaining;
		ASSERT_THAT(IsTrue(TimeLeft > 0.0f, TEXT("The second inertialization completed before it was interrupted")));

		ASSERT_THAT(IsTrue(ReplayAndRecord(Record)));
		ASSERT_THAT(IsNear(ReplayInertializationDuration - TimeLeft - DeltaTime, Record.TimeRemaining, 1.0e-3f));
	}

	TEST_METHOD(InertialReplay_DeficitClearsOnceATransitionCompletes)
	{
		using namespace UE::UAF::Tests::MontageSlotInertialization;

		ASSERT_THAT(IsTrue(StartSystem(/*bSupportInertialization*/ true)));

		// Three replays leave a shortened inertialization and a deficit behind.
		UE::UAF::FTestInertializationRecord Record;
		for (int32 ReplayIndex = 0; ReplayIndex < 3; ++ReplayIndex)
		{
			if (ReplayIndex > 0)
			{
				Tick(ReplayIntervalTicks - 1);
			}
			ASSERT_THAT(IsTrue(ReplayAndRecord(Record)));
		}
		ASSERT_THAT(IsTrue(Record.TimeRemaining < ReplayInertializationDuration - DeltaTime - 0.1f, TEXT("The third replay was not shortened")));

		// The slot prunes the completed inertialization on the update after it completes, so the next replay lands on exactly that update.
		bool bCompleted = false;
		for (int32 TickIndex = 0; TickIndex < 30 && !bCompleted; ++TickIndex)
		{
			Tick(1);
			const UE::UAF::FTestInertializationRecord& Last = UE::UAF::FUAFTestMontageSlotProbeNode::RecordedInertializations.Last();
			bCompleted = Last.Transition == UE::UAF::ETestInertializationTransition::Inertial && Last.TimeRemaining <= 0.0f;
		}
		ASSERT_THAT(IsTrue(bCompleted, TEXT("The shortened inertialization never completed")));

		// A replay that interrupts nothing starts a new chain, so the replay after it is a first interruption again.
		ASSERT_THAT(IsTrue(ReplayAndRecord(Record)));
		ASSERT_THAT(IsNear(ReplayInertializationDuration - DeltaTime, Record.TimeRemaining, 1.0e-3f));
		Tick(ReplayIntervalTicks - 1);
		ASSERT_THAT(IsTrue(ReplayAndRecord(Record)));
		ASSERT_THAT(IsNear(ReplayInertializationDuration - DeltaTime, Record.TimeRemaining, 1.0e-3f));
	}

	TEST_METHOD(DeadBlendReplay_IsNeverShortened)
	{
		using namespace UE::UAF::Tests::MontageSlotInertialization;

		ASSERT_THAT(IsTrue(StartSystem(/*bSupportInertialization*/ true, UE::UAF::EUAFMontageSlotInertializationMode::DeadBlend)));

		UE::UAF::FTestInertializationRecord Record;
		for (int32 ReplayIndex = 0; ReplayIndex < 3; ++ReplayIndex)
		{
			if (ReplayIndex > 0)
			{
				Tick(ReplayIntervalTicks - 1);
			}
			ASSERT_THAT(IsTrue(ReplayAndRecord(Record)));
			ASSERT_THAT(IsTrue(Record.Transition == UE::UAF::ETestInertializationTransition::DeadBlend));
			ASSERT_THAT(IsNear(ReplayInertializationDuration - DeltaTime, Record.TimeRemaining, 1.0e-3f));
		}
	}

	TEST_METHOD(InertialReplay_MovingMontageDoesNotOvershoot)
	{
		using namespace UE::UAF::Tests::MontageSlotInertialization;

		// A montage that moves like locomotion, replayed into itself while each long inertialization still runs, as in the reported contortion.
		const FVector MontageVelocity(0.0, 300.0, 0.0);
		UAnimSequence* MovingSequence = CreateOffsetPoseSequence(MeshComponent->GetSkeletalMeshAsset()->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), MontagePoseOffset, 10.0f, MontageVelocity);
		Montage.Reset(UAnimMontage::CreateSlotAnimationAsDynamicMontage(MovingSequence, FAnimSlotGroup::DefaultSlotName, 0.0f, 0.0f));
		ASSERT_THAT(IsNotNull(Montage.Get()));

		ASSERT_THAT(IsTrue(StartSystem(/*bSupportInertialization*/ true)));
		const double ReferenceY = InputPoseTranslation.Y - InputPoseOffset.Y;

		constexpr int32 NumReplays = 4;
		constexpr int32 ReplayGapTicks = 8;
		double HighestY = -UE_BIG_NUMBER;
		UE::UAF::FTestInertializationRecord Record;
		for (int32 ReplayIndex = 0; ReplayIndex < NumReplays; ++ReplayIndex)
		{
			ASSERT_THAT(IsTrue(ReplayAndRecord(Record)));
			Tick(ReplayGapTicks - 1);
			for (const FVector& Translation : UE::UAF::FUAFTestMontageSlotProbeAnimOp::RecordedTranslations)
			{
				HighestY = FMath::Max(HighestY, Translation.Y - ReferenceY);
			}
		}

		// Between replays the montage pose climbs from 100 to about 180 cm.
		// Inertializing with the overshoot guards and the deficit peaks at about 240 cm.
		// Extrapolating every replay's velocity without them carries the pose to about 390 cm.
		ASSERT_THAT(IsTrue(HighestY < 300.0, FString::Printf(TEXT("The replayed montage overshot to %.1f cm"), HighestY)));
	}
};

#endif // WITH_DEV_AUTOMATION_TESTS
