// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SequencerAnimToolsEditorLibrary.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Animation/SkeletalMeshActor.h"
#include "AnimationGhostingSettings.h"
#include "BaseGizmos/TransformProxy.h"
#include "Blueprint/BlueprintExceptionInfo.h"
#include "Channels/MovieSceneDoubleChannel.h"
#include "Channels/MovieSceneFloatChannel.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "ControlRig.h"
#include "ControlRigAssetReference.h"
#include "ControlRigSequencerEditorLibrary.h"
#include "EditMode/ControlRigEditMode.h"
#include "EditMode/ControlRigSelectionTimes.h"
#include "Editor.h"
#include "Editor/Transactor.h"
#include "EditorModeManager.h"
#include "Engine/Selection.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/World.h"
#include "Ghosts/SequencerGhostOptions.h"
#include "Ghosts/SequencerGhostPins.h"
#include "ISequencer.h"
#include "InteractiveToolManager.h"
#include "Kismet/KismetSystemLibrary.h"
#include "LevelEditorSequencerIntegration.h"
#include "LevelSequence.h"
#include "LevelSequenceEditorBlueprintLibrary.h"
#include "Misc/AutomationTest.h"
#include "Misc/FrameRate.h"
#include "Misc/Optional.h"
#include "Misc/ScopeExit.h"
#include "MotionTrailInteraction.h"
#include "MovieScene.h"
#include "MovieSceneBindingProxy.h"
#include "MovieSceneMarkedFrame.h"
#include "Rigs/RigHierarchy.h"
#include "Sections/MovieScene3DTransformSection.h"
#include "Sequencer/MovieSceneControlRigParameterSection.h"
#include "Sequencer/MovieSceneControlRigParameterTrack.h"
#include "SequencerAnimEditPivotTool.h"
#include "SequencerFrameKeying.h"
#include "SequencerPivotFrameItems.h"
#include "Tests/ScopedConfigRestore.h"
#include "Tests/ScopedTestTransactionBuffer.h"
#include "TimePosing/TimePosingSettings.h"
#include "Tools/EdModeInteractiveToolsContext.h"
#include "Tools/MotionTrailMenuHelpers.h"
#include "Tools/MotionTrailOptions.h"
#include "Tools/TrailCategory.h"
#include "ToolsetCore/ToolsetProvider.h"
#include "Tracks/MovieScene3DTransformTrack.h"
#include "UObject/Package.h"
#include "UObject/Script.h"
#include "UObject/Stack.h"
#include "UObject/StrongObjectPtr.h"

namespace UE::SequencerAnimTools::Tests
{
	/** Collects script errors raised while alive: pushes a script frame and claims the exception broadcast. */
	struct FScriptErrorCapture
	{
		FScriptErrorCapture()
			: Frame(GetMutableDefault<UKismetSystemLibrary>(),
				UKismetSystemLibrary::StaticClass()->FindFunctionByName(GET_FUNCTION_NAME_CHECKED(UKismetSystemLibrary, RaiseScriptError)), nullptr)
		{
			Handle = FBlueprintCoreDelegates::OnScriptException.AddLambda(
				[this](const UObject*, const FFrame&, const FBlueprintExceptionInfo& Info)
				{
					Errors.Add(Info.GetDescription().ToString());
				});
		}

		~FScriptErrorCapture()
		{
			FBlueprintCoreDelegates::OnScriptException.Remove(Handle);
		}

		FScriptErrorCapture(const FScriptErrorCapture&) = delete;
		FScriptErrorCapture& operator=(const FScriptErrorCapture&) = delete;

		TArray<FString> Errors;
		FScopedClaimScriptException Claim;
		FFrame Frame;
		FDelegateHandle Handle;
	};

	/** Runs InFunc inside a script frame and returns each script error it raised, in order. */
	TArray<FString> CaptureScriptErrors(TFunctionRef<void()> InFunc)
	{
		FScriptErrorCapture Capture;
		InFunc();
		return MoveTemp(Capture.Errors);
	}

	bool HasError(const TArray<FString>& InErrors, const TCHAR* InText)
	{
		return InErrors.ContainsByPredicate([InText](const FString& Error) { return Error.Contains(InText); });
	}

	/** Keyed frames of the cube and the skeletal actor, display rate. */
	const TArray<int32> KeyedFrames = { 0, 15, 25, 35, 50 };

	/** Keys every channel of the binding's Transform section (added when missing) to InTransform at a display-rate frame. */
	void KeyTransform(ULevelSequence* InSequence, const FGuid& InBinding, int32 InDisplayFrame, const FTransform& InTransform)
	{
		UMovieScene* MovieScene = InSequence->GetMovieScene();
		UMovieScene3DTransformTrack* Track = MovieScene->FindTrack<UMovieScene3DTransformTrack>(InBinding);
		if (!Track)
		{
			Track = MovieScene->AddTrack<UMovieScene3DTransformTrack>(InBinding);
		}
		if (Track->GetAllSections().IsEmpty())
		{
			Track->AddSection(*Track->CreateNewSection());
		}
		UMovieScene3DTransformSection* Section = Cast<UMovieScene3DTransformSection>(Track->GetAllSections()[0]);
		Section->SetRange(TRange<FFrameNumber>::All());

		const FFrameNumber Tick = FFrameRate::TransformTime(FFrameTime(InDisplayFrame), MovieScene->GetDisplayRate(), MovieScene->GetTickResolution()).RoundToFrame();
		const FVector Location = InTransform.GetLocation();
		const FRotator Rotation = InTransform.Rotator();
		const FVector Scale = InTransform.GetScale3D();
		const double Values[9] = { Location.X, Location.Y, Location.Z, Rotation.Roll, Rotation.Pitch, Rotation.Yaw, Scale.X, Scale.Y, Scale.Z };
		TArrayView<FMovieSceneDoubleChannel*> Channels = Section->GetChannelProxy().GetChannels<FMovieSceneDoubleChannel>();
		Section->Modify();
		for (int32 Index = 0; Index < 9 && Channels.IsValidIndex(Index); ++Index)
		{
			FMovieSceneDoubleValue Value(Values[Index]);
			Value.InterpMode = RCIM_Linear;
			Channels[Index]->GetData().UpdateOrAddKey(Tick, Value);
		}
	}

	/**
	 * A level sequence open in Sequencer with a cube keyed along X at KeyedFrames (x = 10 * frame) and a BasicIKChain actor keyed along
	 * Y with a BasicControls Control Rig track. Restores the open sequence, Animation Mode and motion trail visibility on destruction.
	 */
	struct FSequencerAnimToolsFixture
	{
		FSequencerAnimToolsFixture()
			: PreviousSequence(ULevelSequenceEditorBlueprintLibrary::GetCurrentLevelSequence())
			, bAnimationModeWasActive(GLevelEditorModeTools().IsModeActive(FControlRigEditMode::ModeName))
			, TrailCategoriesBefore(FTrailCategoryRegistry::GetVisibleCategories() & (ETrailCategory::Transform | ETrailCategory::ControlRig))
			, bTrailsWereRunning(USequencerAnimToolsEditorLibrary::AreMotionTrailsVisible())
		{
			World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
			bWorldWasDirty = World && World->GetOutermost()->IsDirty();
			UStaticMesh* CubeMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
			USkeletalMesh* RigMesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Game/Tests/Animation/ControlRig/BasicIKChain.BasicIKChain"), nullptr, LOAD_NoWarn | LOAD_Quiet);
			UObject* RigAsset = LoadObject<UObject>(nullptr, TEXT("/Game/Animation/ControlRig/BasicControls_CtrlRig.BasicControls_CtrlRig"), nullptr, LOAD_NoWarn | LOAD_Quiet);
			if (!World || !CubeMesh || !RigMesh)
			{
				SetupMissing.Add(!World ? TEXT("editor world") : (!CubeMesh ? TEXT("/Engine/BasicShapes/Cube") : TEXT("/Game/Tests/Animation/ControlRig/BasicIKChain")));
				return;
			}

			const FString FolderPath = FString::Printf(TEXT("/Game/Automation/SequencerAnimTools/%s"), *FGuid::NewGuid().ToString());
			Package.Reset(CreatePackage(*(FolderPath + TEXT("/Sequence"))));
			Sequence.Reset(NewObject<ULevelSequence>(Package.Get(), TEXT("Sequence"), RF_Public | RF_Standalone | RF_Transactional));
			Sequence->Initialize();
			UMovieScene* MovieScene = Sequence->GetMovieScene();
			MovieScene->SetPlaybackRange(FFrameNumber(0), MovieScene->GetTickResolution().AsFrameNumber(4.0).Value);

			Cube = World->SpawnActor<AStaticMeshActor>(FVector(0.0, 0.0, 100.0), FRotator::ZeroRotator);
			SkeletalActor = World->SpawnActor<ASkeletalMeshActor>(FVector(300.0, 0.0, 0.0), FRotator::ZeroRotator);
			if (!Cube.IsValid() || !SkeletalActor.IsValid())
			{
				SetupMissing.Add(TEXT("the spawned cube and skeletal actor"));
				return;
			}
			Cube->GetRootComponent()->SetMobility(EComponentMobility::Movable);
			Cube->GetStaticMeshComponent()->SetStaticMesh(CubeMesh);
			SkeletalActor->GetRootComponent()->SetMobility(EComponentMobility::Movable);
			SkeletalActor->GetSkeletalMeshComponent()->SetSkeletalMeshAsset(RigMesh);

			// Binds and keys both actors before the sequence opens.
			const FGuid CubeGuid = MovieScene->AddPossessable(Cube->GetActorLabel(), Cube->GetClass());
			Sequence->BindPossessableObject(CubeGuid, *Cube, World);
			const FGuid SkeletalGuid = MovieScene->AddPossessable(SkeletalActor->GetActorLabel(), SkeletalActor->GetClass());
			Sequence->BindPossessableObject(SkeletalGuid, *SkeletalActor, World);
			for (const int32 Frame : KeyedFrames)
			{
				KeyTransform(Sequence.Get(), CubeGuid, Frame, FTransform(FVector(10.0 * Frame, 0.0, 100.0)));
				KeyTransform(Sequence.Get(), SkeletalGuid, Frame, FTransform(FVector(300.0, 5.0 * Frame, 0.0)));
			}
			Package->SetDirtyFlag(false);

			bOpened = ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(Sequence.Get());
			const TSharedPtr<ISequencer> Sequencer = ULevelSequenceEditorBlueprintLibrary::GetCurrentSequencer();
			if (!bOpened || !Sequencer)
			{
				SetupMissing.Add(TEXT("the sequence open in Sequencer"));
				return;
			}

			if (RigAsset)
			{
				UMovieSceneControlRigParameterTrack* Track = Cast<UMovieSceneControlRigParameterTrack>(UControlRigSequencerEditorLibrary::FindOrCreateControlRigTrackFromReference(
					World, Sequence.Get(), FControlRigAssetStrongReference(RigAsset), FMovieSceneBindingProxy(SkeletalGuid, Sequence.Get())));
				ControlRig = Track ? Track->GetControlRig() : nullptr;
				ControlRigTrack = Track;
			}
			if (ControlRig)
			{
				for (FRigControlElement* Control : ControlRig->GetAvailableControls())
				{
					const ERigControlType ControlType = ControlRig->GetHierarchy()->GetControlSettingsTopology(Control).ControlType;
					if (!Control->IsAnimationChannel() && (ControlType == ERigControlType::Transform || ControlType == ERigControlType::TransformNoScale
						|| ControlType == ERigControlType::EulerTransform))
					{
						ControlName = Control->GetFName();
						break;
					}
				}
			}
			Sequencer->ForceEvaluate();
		}

		~FSequencerAnimToolsFixture()
		{
			USequencerAnimToolsEditorLibrary::SetEditPivotToolActive(false);
			// Hides the trail categories the test turned on.
			const ETrailCategory AddedTrailCategories = FTrailCategoryRegistry::GetVisibleCategories()
				& (ETrailCategory::Transform | ETrailCategory::ControlRig) & ~TrailCategoriesBefore;
			if (AddedTrailCategories != ETrailCategory::None)
			{
				UE::Sequencer::MotionTrailMenu::ToggleMotionTrailCategory(AddedTrailCategories, /*bApplyModifierKeys*/ false);
			}
			if (bOpened)
			{
				ULevelSequenceEditorBlueprintLibrary::CloseLevelSequence();
			}
			if (ULevelSequence* Previous = PreviousSequence.Get())
			{
				ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(Previous);
			}
			const bool bAnimationModeIsActive = GLevelEditorModeTools().IsModeActive(FControlRigEditMode::ModeName);
			if (bAnimationModeWasActive && !bAnimationModeIsActive)
			{
				GLevelEditorModeTools().ActivateMode(FControlRigEditMode::ModeName);
			}
			else if (!bAnimationModeWasActive && bAnimationModeIsActive)
			{
				GLevelEditorModeTools().DeactivateMode(FControlRigEditMode::ModeName);
			}
			// Shows the trail categories the test hid, and restarts motion trails if they stopped during the test.
			const ETrailCategory RemovedTrailCategories = TrailCategoriesBefore & ~FTrailCategoryRegistry::GetVisibleCategories();
			if (RemovedTrailCategories != ETrailCategory::None)
			{
				FTrailCategoryRegistry::SetCategoryVisible(RemovedTrailCategories, true);
			}
			if (bTrailsWereRunning && !FLevelEditorSequencerIntegration::Get().GetSequencers().IsEmpty())
			{
				USequencerAnimToolsEditorLibrary::SetMotionTrailsVisible(true);
			}
			for (TWeakObjectPtr<AActor> Actor : { TWeakObjectPtr<AActor>(Cube.Get()), TWeakObjectPtr<AActor>(SkeletalActor.Get()) })
			{
				if (World && Actor.IsValid())
				{
					World->DestroyActor(Actor.Get());
				}
			}
			if (World)
			{
				World->GetOutermost()->SetDirtyFlag(bWorldWasDirty);
			}
			if (Sequence)
			{
				Sequence->ClearFlags(RF_Public | RF_Standalone);
			}
			if (Package)
			{
				Package->SetDirtyFlag(false);
			}
		}

		FSequencerAnimToolsFixture(const FSequencerAnimToolsFixture&) = delete;
		FSequencerAnimToolsFixture& operator=(const FSequencerAnimToolsFixture&) = delete;

		/** Adds an error naming each missing part and returns false when the fixture is incomplete; the Control Rig only when bNeedControlRig. */
		bool CheckValid(FAutomationTestBase& InTest, bool bNeedControlRig) const
		{
			TArray<FString> Missing = SetupMissing;
			if (Missing.IsEmpty() && bNeedControlRig && (!ControlRig || ControlName == NAME_None))
			{
				Missing.Add(TEXT("a BasicControls Control Rig track with a transform control"));
			}
			if (!Missing.IsEmpty())
			{
				InTest.AddError(FString::Printf(TEXT("The fixture is missing %s"), *FString::Join(Missing, TEXT(", "))));
			}
			return Missing.IsEmpty();
		}

		/** The cube's world X at each of KeyedFrames, from one GetActorWorldTransforms call that evaluates every frame. */
		TMap<int32, double> CubeXAtKeyedFrames() const
		{
			TArray<FFrameNumber> Frames;
			for (const int32 Frame : KeyedFrames)
			{
				Frames.Add(FFrameNumber(Frame));
			}
			const TArray<FTransform> Transforms = UControlRigSequencerEditorLibrary::GetActorWorldTransforms(Sequence.Get(), Cube.Get(), Frames);
			TMap<int32, double> Values;
			for (int32 Index = 0; Index < Transforms.Num() && Index < KeyedFrames.Num(); ++Index)
			{
				Values.Add(KeyedFrames[Index], Transforms[Index].GetLocation().X);
			}
			return Values;
		}

		UWorld* World = nullptr;
		TStrongObjectPtr<UPackage> Package;
		TStrongObjectPtr<ULevelSequence> Sequence;
		TWeakObjectPtr<AStaticMeshActor> Cube;
		TWeakObjectPtr<ASkeletalMeshActor> SkeletalActor;
		UControlRig* ControlRig = nullptr;
		TWeakObjectPtr<UMovieSceneControlRigParameterTrack> ControlRigTrack;
		FName ControlName = NAME_None;
		TArray<FString> SetupMissing;
		TWeakObjectPtr<ULevelSequence> PreviousSequence;
		bool bAnimationModeWasActive = false;
		ETrailCategory TrailCategoriesBefore = ETrailCategory::None;
		bool bTrailsWereRunning = false;
		bool bOpened = false;
		bool bWorldWasDirty = false;
	};

	/** A display-rate frame of the sequence in its tick resolution. */
	FFrameNumber DisplayFrameToTick(const ULevelSequence* InSequence, int32 InDisplayFrame)
	{
		const UMovieScene* MovieScene = InSequence->GetMovieScene();
		return FFrameRate::TransformTime(FFrameTime(InDisplayFrame), MovieScene->GetDisplayRate(), MovieScene->GetTickResolution()).RoundToFrame();
	}

	/** Key counts of the control's translation X/Y/Z then rotation X/Y/Z channels; empty when the control has none. */
	TArray<int32> ControlKeyCounts(const UMovieSceneControlRigParameterTrack* InTrack, const FName& InControlName)
	{
		TArray<int32> Counts;
		UMovieSceneControlRigParameterSection* Section = InTrack ? Cast<UMovieSceneControlRigParameterSection>(InTrack->GetSectionToKey(InControlName)) : nullptr;
		if (!Section)
		{
			return Counts;
		}
		// The channel proxy is read before the control channel map, which it rebuilds.
		const TArrayView<FMovieSceneFloatChannel*> Channels = Section->GetChannelProxy().GetChannels<FMovieSceneFloatChannel>();
		if (const FChannelMapInfo* ChannelInfo = Section->ControlChannelMap.Find(InControlName))
		{
			for (int32 Index = ChannelInfo->ChannelIndex; Index < ChannelInfo->ChannelIndex + 6 && Channels.IsValidIndex(Index); ++Index)
			{
				Counts.Add(Channels[Index]->GetNumKeys());
			}
		}
		return Counts;
	}

	/** Keys every transform channel of the control at display-rate frames to the value it has there. */
	void KeyControlWhereItIs(ULevelSequence* InSequence, UControlRig* InControlRig, const FName& InControlName, const TArray<FFrameNumber>& InDisplayFrames)
	{
		const TArray<FTransform> World = UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(InSequence, InControlRig, InControlName, InDisplayFrames);
		UControlRigSequencerEditorLibrary::SetControlRigWorldTransforms(InSequence, InControlRig, InControlName, InDisplayFrames, World);
	}

	/** The pinned trail with the id, copied out of InPinned. */
	TOptional<FSequencerPinnedMotionTrail> FindPinned(const TArray<FSequencerPinnedMotionTrail>& InPinned, const FGuid& InTrailId)
	{
		const FSequencerPinnedMotionTrail* Found = InPinned.FindByPredicate([&InTrailId](const FSequencerPinnedMotionTrail& Entry) { return Entry.TrailId == InTrailId; });
		return Found ? TOptional<FSequencerPinnedMotionTrail>(*Found) : TOptional<FSequencerPinnedMotionTrail>();
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimToolsLibrarySurfaceTest,
	"AI.SequencerAnimTools.AITools.Surface",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FSequencerAnimToolsLibrarySurfaceTest::RunTest(const FString& Parameters)
{
	const UClass* LibraryClass = USequencerAnimToolsEditorLibrary::StaticClass();
	TestTrue(TEXT("Library is a toolset provider"), LibraryClass->ImplementsInterface(UToolsetProvider::StaticClass()));

	static const TSet<FName> ReadNames = {
		"AreMotionTrailsVisible", "GetMotionTrailSettings", "GetPinnedMotionTrails", "IsTimePosingActive", "GetTimePosingRange", "GetTimePosingWeight",
		"GetTimePosingSettings", "IsEditPivotToolActive", "AreGhostsVisible", "GetGhostSettings", "GetPinnedGhosts", "GetGhostFrames",
		"GetGhostCustomFrames" };

	int32 ToolCount = 0;
	int32 ReadCount = 0;
	for (TFieldIterator<UFunction> Function(LibraryClass, EFieldIteratorFlags::ExcludeSuper); Function; ++Function)
	{
		const FString Name = Function->GetName();
		if (!TestTrue(FString::Printf(TEXT("%s is Python callable"), *Name), Function->HasMetaData(TEXT("PythonCallable"))))
		{
			continue;
		}
		++ToolCount;
		TestTrue(FString::Printf(TEXT("%s is an AI tool"), *Name), Function->HasMetaData(TEXT("AICallable")));
		TestTrue(FString::Printf(TEXT("%s uses static dispatch"), *Name), Function->HasAnyFunctionFlags(FUNC_Static));
		TestFalse(FString::Printf(TEXT("%s adds no Blueprint surface"), *Name), Function->HasAnyFunctionFlags(FUNC_BlueprintCallable));
		const bool bRead = ReadNames.Contains(Function->GetFName());
		ReadCount += bRead ? 1 : 0;
		TestEqual(FString::Printf(TEXT("%s access mode"), *Name), Function->GetMetaData(TEXT("AIAccessMode")), bRead ? FString(TEXT("Read")) : FString(TEXT("Write")));
	}
	TestEqual(TEXT("Every read tool exists"), ReadCount, ReadNames.Num());
	TestEqual(TEXT("AI tool count"), ToolCount, 44);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimToolsLibraryErrorsTest,
	"AI.SequencerAnimTools.Errors",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FSequencerAnimToolsLibraryErrorsTest::RunTest(const FString& Parameters)
{
	using namespace UE::SequencerAnimTools::Tests;

	FScopedConfigRestore RestoreTrailOptions(UMotionTrailToolOptions::GetTrailOptions());
	FScopedConfigRestore RestoreTimePosingSettings(GetMutableDefault<UTimePosingSettings>());
	FScopedConfigRestore RestoreGhostOptions(USequencerGhostToolOptions::GetGhostOptions());
	FScopedConfigRestore RestoreGhostRenderSettings(UAnimationGhostingSettings::Get());

	const double KeySizeBefore = UMotionTrailToolOptions::GetTrailOptions()->KeySize;
	const struct
	{
		const TCHAR* Label;
		TFunction<void()> Call;
		const TCHAR* Expected;
	} Cases[] = {
		{ TEXT("SetTimePosingActive: null sequence"), []() { USequencerAnimToolsEditorLibrary::SetTimePosingActive(nullptr, true); }, TEXT("The level sequence is null") },
		{ TEXT("GetTimePosingRange: null sequence"), []() { USequencerAnimToolsEditorLibrary::GetTimePosingRange(nullptr); }, TEXT("The level sequence is null") },
		{ TEXT("PinActorMotionTrail: null sequence"), []() { USequencerAnimToolsEditorLibrary::PinActorMotionTrail(nullptr, nullptr); }, TEXT("The level sequence is null") },
		{ TEXT("UnpinMotionTrail: unknown id"), []() { USequencerAnimToolsEditorLibrary::UnpinMotionTrail(FGuid::NewGuid()); }, TEXT("No pinned motion trail has id") },
		{ TEXT("SetMotionTrailSpace: unknown id"), []() { USequencerAnimToolsEditorLibrary::SetMotionTrailSpace(FGuid::NewGuid(), nullptr, NAME_None); }, TEXT("No pinned motion trail has id") },
		{ TEXT("TransformActorsAboutPivot: null sequence"), []() { USequencerAnimToolsEditorLibrary::TransformActorsAboutPivot(nullptr, {}, {}, FTransform::Identity, FTransform::Identity); },
			TEXT("The level sequence is null") },
		{ TEXT("SetMotionTrailSettings: MaxNumberPinned below 5"), []()
			{
				FSequencerMotionTrailSettings Settings = USequencerAnimToolsEditorLibrary::GetMotionTrailSettings();
				Settings.MaxNumberPinned = 3;
				USequencerAnimToolsEditorLibrary::SetMotionTrailSettings(Settings);
			}, TEXT("MaxNumberPinned must be from 5 to 100") },
		{ TEXT("SetMotionTrailSettings: negative size"), []()
			{
				FSequencerMotionTrailSettings Settings = USequencerAnimToolsEditorLibrary::GetMotionTrailSettings();
				Settings.KeySize = -1.0;
				USequencerAnimToolsEditorLibrary::SetMotionTrailSettings(Settings);
			}, TEXT("KeySize must be a finite value of 0 or more") },
		{ TEXT("SetTimePosingSettings: falloff below 0.01"), []()
			{
				FSequencerTimePosingSettings Settings = USequencerAnimToolsEditorLibrary::GetTimePosingSettings();
				Settings.FalloffWidth = 0.0;
				USequencerAnimToolsEditorLibrary::SetTimePosingSettings(Settings);
			}, TEXT("FalloffWidth must be a finite value of 0.01 or more") },
		{ TEXT("PinActorGhosts: null sequence"), []() { USequencerAnimToolsEditorLibrary::PinActorGhosts(nullptr, nullptr); }, TEXT("The level sequence is null") },
		{ TEXT("GetGhostFrames: null sequence"), []() { USequencerAnimToolsEditorLibrary::GetGhostFrames(nullptr); }, TEXT("The level sequence is null") },
		{ TEXT("UnpinGhost: unknown id"), []() { USequencerAnimToolsEditorLibrary::UnpinGhost(FGuid::NewGuid()); }, TEXT("No pinned ghost has id") },
		{ TEXT("SetGhostSettings: CustomFrameStep below 1"), []()
			{
				FSequencerGhostSettings Settings = USequencerAnimToolsEditorLibrary::GetGhostSettings();
				Settings.CustomFrameStep = 0;
				USequencerAnimToolsEditorLibrary::SetGhostSettings(Settings);
			}, TEXT("CustomFrameStep must be 1 or more") },
		{ TEXT("SetGhostSettings: opacity above 1"), []()
			{
				FSequencerGhostSettings Settings = USequencerAnimToolsEditorLibrary::GetGhostSettings();
				Settings.FillOpacity = 1.5;
				USequencerAnimToolsEditorLibrary::SetGhostSettings(Settings);
			}, TEXT("FillOpacity must be from 0 to 1") },
	};
	for (const auto& Case : Cases)
	{
		const TArray<FString> Errors = CaptureScriptErrors(Case.Call);
		if (!TestTrue(Case.Label, HasError(Errors, Case.Expected)))
		{
			AddInfo(FString::Join(Errors, TEXT(" | ")));
		}
	}

	TestEqual(TEXT("A refused settings call changes nothing"), UMotionTrailToolOptions::GetTrailOptions()->KeySize, KeySizeBefore);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimToolsLibraryMotionTrailsTest,
	"AI.SequencerAnimTools.MotionTrails",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FSequencerAnimToolsLibraryMotionTrailsTest::RunTest(const FString& Parameters)
{
	using namespace UE::SequencerAnimTools::Tests;

	FScopedConfigRestore RestoreTrailOptions(UMotionTrailToolOptions::GetTrailOptions());
	FSequencerAnimToolsFixture Fixture;
	if (!Fixture.CheckValid(*this, /*bNeedControlRig*/ true))
	{
		return false;
	}
	ULevelSequence* Sequence = Fixture.Sequence.Get();
	TArray<FGuid> TrailIds;
	auto UnpinTestTrails = [&TrailIds]()
	{
		for (const FGuid& TrailId : TrailIds)
		{
			if (UMotionTrailToolOptions::GetTrailOptions()->GetIndexFromGuid(TrailId) != INDEX_NONE)
			{
				USequencerAnimToolsEditorLibrary::UnpinMotionTrail(TrailId);
			}
		}
	};
	ON_SCOPE_EXIT
	{
		UnpinTestTrails();
	};

	if (!USequencerAnimToolsEditorLibrary::AreMotionTrailsVisible())
	{
		const TArray<FString> HiddenErrors = CaptureScriptErrors([&Fixture, Sequence]()
		{
			USequencerAnimToolsEditorLibrary::PinActorMotionTrail(Sequence, Fixture.Cube.Get());
		});
		TestTrue(TEXT("Pinning with trails hidden raises"), HasError(HiddenErrors, TEXT("Motion trails are hidden")));
	}

	const TArray<FString> Errors = CaptureScriptErrors([this, &Fixture, Sequence, &TrailIds]()
	{
		USequencerAnimToolsEditorLibrary::SetMotionTrailsVisible(true);
		TestTrue(TEXT("Trails are visible"), USequencerAnimToolsEditorLibrary::AreMotionTrailsVisible());

		// Actor trail: pin, offset, space, unpin.
		const FGuid CubeTrail = USequencerAnimToolsEditorLibrary::PinActorMotionTrail(Sequence, Fixture.Cube.Get());
		TrailIds.Add(CubeTrail);
		TestTrue(TEXT("The cube trail is pinned"), CubeTrail.IsValid() && FindPinned(USequencerAnimToolsEditorLibrary::GetPinnedMotionTrails(), CubeTrail).IsSet());
		TestTrue(TEXT("Pinning the cube again returns the same trail"), USequencerAnimToolsEditorLibrary::PinActorMotionTrail(Sequence, Fixture.Cube.Get()) == CubeTrail);

		USequencerAnimToolsEditorLibrary::SetMotionTrailOffset(CubeTrail, FVector(0.0, 0.0, 50.0));
		const TOptional<FSequencerPinnedMotionTrail> WithOffset = FindPinned(USequencerAnimToolsEditorLibrary::GetPinnedMotionTrails(), CubeTrail);
		TestTrue(TEXT("The cube trail has an offset"), WithOffset.IsSet() && WithOffset->bHasOffset);
		USequencerAnimToolsEditorLibrary::ClearMotionTrailOffset(CubeTrail);
		const TOptional<FSequencerPinnedMotionTrail> WithoutOffset = FindPinned(USequencerAnimToolsEditorLibrary::GetPinnedMotionTrails(), CubeTrail);
		TestTrue(TEXT("The cube trail's offset is cleared"), WithoutOffset.IsSet() && !WithoutOffset->bHasOffset);

		USequencerAnimToolsEditorLibrary::SetMotionTrailSpace(CubeTrail, Fixture.SkeletalActor.Get(), NAME_None);
		const TOptional<FSequencerPinnedMotionTrail> InSpace = FindPinned(USequencerAnimToolsEditorLibrary::GetPinnedMotionTrails(), CubeTrail);
		TestTrue(TEXT("The cube trail is in the skeletal actor's space"), InSpace.IsSet() && InSpace->SpaceName == Fixture.SkeletalActor->GetActorLabel());
		USequencerAnimToolsEditorLibrary::ClearMotionTrailSpace(CubeTrail);
		const TOptional<FSequencerPinnedMotionTrail> InWorld = FindPinned(USequencerAnimToolsEditorLibrary::GetPinnedMotionTrails(), CubeTrail);
		TestTrue(TEXT("The cube trail is back in world space"), InWorld.IsSet() && InWorld->SpaceName.IsEmpty());

		USequencerAnimToolsEditorLibrary::UnpinMotionTrail(CubeTrail);
		TestFalse(TEXT("The cube trail is unpinned"), FindPinned(USequencerAnimToolsEditorLibrary::GetPinnedMotionTrails(), CubeTrail).IsSet());

		// Control trail.
		const FGuid ControlTrail = USequencerAnimToolsEditorLibrary::PinControlRigMotionTrail(Sequence, Fixture.ControlRig, Fixture.ControlName);
		TrailIds.Add(ControlTrail);
		TestTrue(TEXT("The control trail is pinned"), ControlTrail.IsValid() && FindPinned(USequencerAnimToolsEditorLibrary::GetPinnedMotionTrails(), ControlTrail).IsSet());
		TestFalse(TEXT("Pinning a control trail leaves the control unselected"), Fixture.ControlRig->IsControlSelected(Fixture.ControlName));

		// Socket trail: pinning the same socket again replaces the entry.
		USkeletalMeshComponent* SkeletalComponent = Fixture.SkeletalActor->GetSkeletalMeshComponent();
		const FName BoneName = SkeletalComponent->GetBoneName(0);
		const FGuid SocketTrail = USequencerAnimToolsEditorLibrary::PinSocketMotionTrail(Sequence, SkeletalComponent, BoneName);
		TrailIds.Add(SocketTrail);
		const int32 PinnedWithSocket = USequencerAnimToolsEditorLibrary::GetPinnedMotionTrails().Num();
		const FGuid SocketTrailAgain = USequencerAnimToolsEditorLibrary::PinSocketMotionTrail(Sequence, SkeletalComponent, BoneName);
		TrailIds.Add(SocketTrailAgain);
		TestTrue(TEXT("The socket trail is pinned"), SocketTrailAgain.IsValid() && FindPinned(USequencerAnimToolsEditorLibrary::GetPinnedMotionTrails(), SocketTrailAgain).IsSet());
		TestFalse(TEXT("Re-pinning the socket drops the old entry"), FindPinned(USequencerAnimToolsEditorLibrary::GetPinnedMotionTrails(), SocketTrail).IsSet());
		TestEqual(TEXT("Re-pinning the socket keeps the pinned count"), USequencerAnimToolsEditorLibrary::GetPinnedMotionTrails().Num(), PinnedWithSocket);
	});
	if (!TestEqual(TEXT("Motion trail calls raise nothing"), Errors.Num(), 0))
	{
		AddInfo(FString::Join(Errors, TEXT(" | ")));
	}

	const TArray<FString> MissingSocketErrors = CaptureScriptErrors([&Fixture, Sequence]()
	{
		USequencerAnimToolsEditorLibrary::PinSocketMotionTrail(Sequence, Fixture.SkeletalActor->GetSkeletalMeshComponent(), TEXT("NoSuchSocket"));
	});
	TestTrue(TEXT("Pinning a missing socket raises"), HasError(MissingSocketErrors, TEXT("has no socket or bone")));

	TestNotNull(TEXT("The trail interaction runs while trails are visible"), UMotionTrailInteraction::Get());
	UnpinTestTrails();
	USequencerAnimToolsEditorLibrary::SetMotionTrailsVisible(false);
	TestFalse(TEXT("Trails are hidden"), USequencerAnimToolsEditorLibrary::AreMotionTrailsVisible());
	// A category of another plugin can still be visible, and it keeps the interaction running.
	if (FTrailCategoryRegistry::GetVisibleCategories() == ETrailCategory::None)
	{
		TestNull(TEXT("The trail interaction stops when trails are hidden"), UMotionTrailInteraction::Get());
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimToolsLibraryGhostsTest,
	"AI.SequencerAnimTools.Ghosts",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FSequencerAnimToolsLibraryGhostsTest::RunTest(const FString& Parameters)
{
	using namespace UE::SequencerAnimTools::Tests;

	FScopedConfigRestore RestoreGhostOptions(USequencerGhostToolOptions::GetGhostOptions());
	FScopedConfigRestore RestoreGhostRenderSettings(UAnimationGhostingSettings::Get());
	FSequencerAnimToolsFixture Fixture;
	if (!Fixture.CheckValid(*this, /*bNeedControlRig*/ true))
	{
		return false;
	}
	ULevelSequence* Sequence = Fixture.Sequence.Get();
	const TSharedPtr<ISequencer> Sequencer = ULevelSequenceEditorBlueprintLibrary::GetCurrentSequencer();
	if (!TestTrue(TEXT("The sequence has a Sequencer"), Sequencer.IsValid()))
	{
		return false;
	}
	const bool bGhostsWereVisible = USequencerAnimToolsEditorLibrary::AreGhostsVisible();
	TArray<FGuid> GhostIds;
	ON_SCOPE_EXIT
	{
		for (const FGuid& GhostId : GhostIds)
		{
			if (USequencerGhostToolOptions::GetGhostOptions()->GetIndexFromGuid(GhostId) != INDEX_NONE)
			{
				USequencerAnimToolsEditorLibrary::UnpinGhost(GhostId);
			}
		}
		if (!bGhostsWereVisible)
		{
			USequencerAnimToolsEditorLibrary::SetGhostsVisible(false);
		}
	};

	if (!bGhostsWereVisible)
	{
		const TArray<FString> HiddenErrors = CaptureScriptErrors([&Fixture, Sequence]()
		{
			USequencerAnimToolsEditorLibrary::PinActorGhosts(Sequence, Fixture.Cube.Get());
		});
		TestTrue(TEXT("Pinning with ghosts hidden raises"), HasError(HiddenErrors, TEXT("Ghosts are hidden")));
	}

	const UMovieScene* MovieScene = Sequence->GetMovieScene();
	const auto ToTick = [MovieScene](int32 InDisplayFrame)
	{
		return FFrameRate::TransformTime(FFrameTime(InDisplayFrame), MovieScene->GetDisplayRate(), MovieScene->GetTickResolution()).RoundToFrame();
	};
	const auto IsPinned = [](const FGuid& InGhostId)
	{
		return USequencerAnimToolsEditorLibrary::GetPinnedGhosts().ContainsByPredicate(
			[&InGhostId](const FSequencerPinnedGhost& Entry) { return Entry.GhostId == InGhostId; });
	};
	const auto TestGhostFrames = [this, Sequence](const TCHAR* InLabel, const TArray<int32>& InExpected)
	{
		TArray<int32> Frames;
		for (const FFrameNumber& Frame : USequencerAnimToolsEditorLibrary::GetGhostFrames(Sequence))
		{
			Frames.Add(Frame.Value);
		}
		if (!TestTrue(InLabel, Frames == InExpected))
		{
			AddInfo(FString::Printf(TEXT("%s: got %s"), InLabel, *FString::JoinBy(Frames, TEXT(", "), [](int32 Frame) { return FString::FromInt(Frame); })));
		}
	};

	const TArray<FString> Errors = CaptureScriptErrors([this, &Fixture, Sequence, &Sequencer, &GhostIds, &ToTick, &IsPinned, &TestGhostFrames]()
	{
		FSequencerGhostSettings Settings = USequencerAnimToolsEditorLibrary::GetGhostSettings();
		Settings.bShowGhostsOnSelection = false;
		Settings.bShowGhostedObject = true;
		Settings.bShowOutline = true;
		Settings.GhostTiming = EGhostTiming::FrameStep;
		Settings.CustomFrameStep = 1;
		Settings.FramesBefore = 2;
		Settings.FramesAfter = 3;
		Settings.MaxNumGhosts = 30;
		Settings.ColorMode = EGhostColorMode::Default;
		USequencerAnimToolsEditorLibrary::SetGhostSettings(Settings);

		USequencerAnimToolsEditorLibrary::SetGhostsVisible(true);
		TestTrue(TEXT("Ghosts are visible"), USequencerAnimToolsEditorLibrary::AreGhostsVisible());
		Sequencer->SetLocalTime(FFrameTime(ToTick(20)));

		// Cube: pin, pin again, frames per timing mode.
		const TArray<FGuid> CubeGhosts = USequencerAnimToolsEditorLibrary::PinActorGhosts(Sequence, Fixture.Cube.Get());
		GhostIds.Append(CubeGhosts);
		if (!TestEqual(TEXT("The cube has one ghost"), CubeGhosts.Num(), 1))
		{
			return;
		}
		TestTrue(TEXT("The cube ghost is pinned"), IsPinned(CubeGhosts[0]));
		TestTrue(TEXT("Pinning the cube again returns the same ghost"), USequencerAnimToolsEditorLibrary::PinActorGhosts(Sequence, Fixture.Cube.Get()) == CubeGhosts);

		TestGhostFrames(TEXT("Frame step ghost frames"), { 18, 19, 21, 22, 23 });
		TestEqual(TEXT("Ghost frames in ticks"), USequencerAnimToolsEditorLibrary::GetGhostFrames(Sequence, EMovieSceneTimeUnit::TickResolution).Num(), 5);

		Settings.GhostTiming = EGhostTiming::OnKeys;
		Settings.FramesBefore = 10;
		Settings.FramesAfter = 20;
		USequencerAnimToolsEditorLibrary::SetGhostSettings(Settings);
		TestGhostFrames(TEXT("Key ghost frames ignore the range"), { 0, 15, 25, 35, 50 });

		// The maximum keeps the frames nearest the current time.
		Settings.MaxNumGhosts = 2;
		USequencerAnimToolsEditorLibrary::SetGhostSettings(Settings);
		TestGhostFrames(TEXT("Key ghost frames up to the maximum"), { 15, 25 });
		Settings.MaxNumGhosts = 30;
		USequencerAnimToolsEditorLibrary::SetGhostSettings(Settings);

		Sequence->GetMovieScene()->Modify();
		Sequence->GetMovieScene()->AddMarkedFrame(FMovieSceneMarkedFrame(ToTick(30)));
		Settings.GhostTiming = EGhostTiming::OnMarks;
		USequencerAnimToolsEditorLibrary::SetGhostSettings(Settings);
		TestGhostFrames(TEXT("Mark ghost frames"), { 30 });

		// Custom frames: the list is sorted, and the frame at the current time gets no ghost.
		USequencerAnimToolsEditorLibrary::SetGhostCustomFrames({ 33, 19, 20, 19 });
		TestTrue(TEXT("Custom frames are sorted without duplicates"), USequencerAnimToolsEditorLibrary::GetGhostCustomFrames() == TArray<int32>({ 19, 20, 33 }));
		TestEqual(TEXT("Setting custom frames switches the timing"), USequencerAnimToolsEditorLibrary::GetGhostSettings().GhostTiming, EGhostTiming::CustomFrames);
		TestGhostFrames(TEXT("Custom ghost frames"), { 19, 33 });

		// A pin that keeps its settings is a new ghost, and keeps its custom frames when the settings change.
		const TArray<FGuid> KeptCubeGhosts = USequencerAnimToolsEditorLibrary::PinActorGhosts(Sequence, Fixture.Cube.Get(), /*bKeepCurrentSettings*/ true);
		GhostIds.Append(KeptCubeGhosts);
		TestTrue(TEXT("The kept cube ghost is a new ghost"), KeptCubeGhosts.Num() == 1 && KeptCubeGhosts[0] != CubeGhosts[0] && IsPinned(KeptCubeGhosts[0]));
		const TArray<FSequencerPinnedGhost> PinnedGhosts = USequencerAnimToolsEditorLibrary::GetPinnedGhosts();
		const FSequencerPinnedGhost* KeptEntry = PinnedGhosts.FindByPredicate(
			[&KeptCubeGhosts](const FSequencerPinnedGhost& Entry) { return KeptCubeGhosts.Contains(Entry.GhostId); });
		const bool bKeptEntryHasSettings = KeptEntry != nullptr && KeptEntry->bKeepsSettings && KeptEntry->Settings.GhostTiming == EGhostTiming::CustomFrames;
		TestTrue(TEXT("The kept cube ghost reports its settings"), bKeptEntryHasSettings);
		Settings = USequencerAnimToolsEditorLibrary::GetGhostSettings();
		Settings.GhostTiming = EGhostTiming::OnMarks;
		USequencerAnimToolsEditorLibrary::SetGhostSettings(Settings);
		TestGhostFrames(TEXT("Mark and kept custom ghost frames"), { 19, 30, 33 });
		for (const FGuid& KeptCubeGhost : KeptCubeGhosts)
		{
			USequencerAnimToolsEditorLibrary::UnpinGhost(KeptCubeGhost);
		}
		TestGhostFrames(TEXT("Mark ghost frames after unpinning the kept ghost"), { 30 });

		// Control and skeletal mesh ghosts.
		const FGuid ControlGhost = USequencerAnimToolsEditorLibrary::PinControlRigGhost(Sequence, Fixture.ControlRig, Fixture.ControlName);
		GhostIds.Add(ControlGhost);
		TestTrue(TEXT("The control ghost is pinned"), ControlGhost.IsValid() && IsPinned(ControlGhost));
		TestFalse(TEXT("Pinning a control ghost leaves the control unselected"), Fixture.ControlRig->IsControlSelected(Fixture.ControlName));

		const TArray<FGuid> SkeletalGhosts = USequencerAnimToolsEditorLibrary::PinActorGhosts(Sequence, Fixture.SkeletalActor.Get());
		GhostIds.Append(SkeletalGhosts);
		TestTrue(TEXT("The skeletal actor ghost is pinned"), SkeletalGhosts.Num() == 1 && IsPinned(SkeletalGhosts[0]));

		// Unpin one, then the rest.
		USequencerAnimToolsEditorLibrary::UnpinGhost(CubeGhosts[0]);
		TestFalse(TEXT("The cube ghost is unpinned"), IsPinned(CubeGhosts[0]));
		TestTrue(TEXT("The control ghost stays pinned"), IsPinned(ControlGhost));
		for (const FSequencerPinnedGhost& PinnedGhost : USequencerAnimToolsEditorLibrary::GetPinnedGhosts())
		{
			USequencerAnimToolsEditorLibrary::UnpinGhost(PinnedGhost.GhostId);
		}
		TestEqual(TEXT("Nothing is pinned"), USequencerAnimToolsEditorLibrary::GetPinnedGhosts().Num(), 0);
		TestGhostFrames(TEXT("Nothing has ghost frames"), {});

		// A skeletal ghost that keeps its pose stays at the frames it was pinned at when the time moves.
		Settings = USequencerAnimToolsEditorLibrary::GetGhostSettings();
		Settings.GhostTiming = EGhostTiming::FrameStep;
		Settings.FramesBefore = 1;
		Settings.FramesAfter = 1;
		USequencerAnimToolsEditorLibrary::SetGhostSettings(Settings);
		const TArray<FGuid> KeptPoseGhosts = USequencerAnimToolsEditorLibrary::PinActorGhosts(Sequence, Fixture.SkeletalActor.Get(), /*bKeepCurrentSettings*/ false, /*bKeepCurrentPose*/ true);
		GhostIds.Append(KeptPoseGhosts);
		TestTrue(TEXT("The kept pose ghost is pinned"), KeptPoseGhosts.Num() == 1 && IsPinned(KeptPoseGhosts[0]));
		const TArray<FSequencerPinnedGhost> KeptPoseEntries = USequencerAnimToolsEditorLibrary::GetPinnedGhosts();
		const FSequencerPinnedGhost* KeptPoseEntry = KeptPoseEntries.FindByPredicate(
			[&KeptPoseGhosts](const FSequencerPinnedGhost& Entry) { return KeptPoseGhosts.Contains(Entry.GhostId); });
		TestTrue(TEXT("The kept pose ghost reports its pose and settings"), KeptPoseEntry != nullptr && KeptPoseEntry->bKeepsPose && KeptPoseEntry->bKeepsSettings);
		TestGhostFrames(TEXT("Kept pose ghost frames"), { 19, 21 });
		Sequencer->SetLocalTime(FFrameTime(ToTick(30)));
		TestGhostFrames(TEXT("Kept pose ghost frames stay when the time moves"), { 19, 21 });
		Sequencer->SetLocalTime(FFrameTime(ToTick(20)));
		for (const FGuid& KeptPoseGhost : KeptPoseGhosts)
		{
			USequencerAnimToolsEditorLibrary::UnpinGhost(KeptPoseGhost);
		}

		// Supplied poses draw at their frames, and changing them in place moves the ghosts.
		USkeletalMeshComponent* SkeletalComponent = Fixture.SkeletalActor->GetSkeletalMeshComponent();
		const USkeletalMesh* SkeletalMesh = SkeletalComponent ? SkeletalComponent->GetSkeletalMeshAsset() : nullptr;
		const FGuid SkeletalBinding = Sequencer->GetHandleToObject(Fixture.SkeletalActor.Get(), /*bCreateHandleIfMissing*/ false);
		if (!SkeletalComponent || !SkeletalMesh || !TestTrue(TEXT("The skeletal actor is bound"), SkeletalBinding.IsValid()))
		{
			return;
		}
		FSequencerGhostPose RefPose;
		RefPose.BoneSpaceTransforms = MakeShared<const TArray<FTransform>>(SkeletalMesh->GetRefSkeleton().GetRefBonePose());
		RefPose.ComponentTransform = SkeletalComponent->GetComponentTransform();
		const TSharedRef<FSequencerGhostPoses> SuppliedPoses = MakeShared<FSequencerGhostPoses>();
		SuppliedPoses->Poses.Add(ToTick(5), RefPose);
		SuppliedPoses->Poses.Add(ToTick(40), RefPose);
		const TSharedRef<const FSequencerGhostSettings> SuppliedSettings = MakeShared<const FSequencerGhostSettings>(USequencerAnimToolsEditorLibrary::GetGhostSettings());
		TestTrue(TEXT("Supplied poses pin"), UE::SequencerAnimTools::Ghosts::PinSkeletalMeshGhost(*Sequencer, *SkeletalComponent, SkeletalBinding, SuppliedSettings, SuppliedPoses));
		TestTrue(TEXT("The supplied pose pin is found by its settings"), UE::SequencerAnimTools::Ghosts::IsPinnedWithSettings(SuppliedSettings));
		TestGhostFrames(TEXT("Supplied pose ghost frames"), { 5, 40 });
		SuppliedPoses->Poses.Remove(ToTick(5));
		SuppliedPoses->Poses.Add(ToTick(10), RefPose);
		UE::SequencerAnimTools::Ghosts::RefreshPinnedGhosts();
		TestGhostFrames(TEXT("Supplied pose ghost frames after changing them in place"), { 10, 40 });
		UE::SequencerAnimTools::Ghosts::UnpinGhostsWithSettings(SuppliedSettings);
		TestFalse(TEXT("The supplied pose pin is unpinned"), UE::SequencerAnimTools::Ghosts::IsPinnedWithSettings(SuppliedSettings));
		TestGhostFrames(TEXT("Nothing has ghost frames after unpinning the supplied poses"), {});
	});
	if (!TestEqual(TEXT("Ghost calls raise nothing"), Errors.Num(), 0))
	{
		AddInfo(FString::Join(Errors, TEXT(" | ")));
	}

	const TArray<FString> MissingControlErrors = CaptureScriptErrors([&Fixture, Sequence]()
	{
		USequencerAnimToolsEditorLibrary::PinControlRigGhost(Sequence, Fixture.ControlRig, TEXT("NoSuchControl"));
	});
	TestTrue(TEXT("Pinning a missing control raises"), HasError(MissingControlErrors, TEXT("does not exist on the Control Rig")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimToolsLibrarySettingsTest,
	"AI.SequencerAnimTools.Settings",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FSequencerAnimToolsLibrarySettingsTest::RunTest(const FString& Parameters)
{
	using namespace UE::SequencerAnimTools::Tests;

	FScopedConfigRestore RestoreTrailOptions(UMotionTrailToolOptions::GetTrailOptions());
	FScopedConfigRestore RestoreTimePosingSettings(GetMutableDefault<UTimePosingSettings>());
	FScopedConfigRestore RestoreGhostOptions(USequencerGhostToolOptions::GetGhostOptions());
	FScopedConfigRestore RestoreGhostRenderSettings(UAnimationGhostingSettings::Get());

	const TArray<FString> Errors = CaptureScriptErrors([this]()
	{
		FSequencerMotionTrailSettings TrailSettings = USequencerAnimToolsEditorLibrary::GetMotionTrailSettings();
		TrailSettings.TrailThickness = 2.5;
		TrailSettings.FramesBefore = 7;
		TrailSettings.MotionTrailRange = EMotionTrailRange::SpecifiedRange;
		TrailSettings.DefaultColor = FLinearColor::Red;
		USequencerAnimToolsEditorLibrary::SetMotionTrailSettings(TrailSettings);
		const UMotionTrailToolOptions* Options = UMotionTrailToolOptions::GetTrailOptions();
		TestEqual(TEXT("TrailThickness is set"), Options->TrailThickness, 2.5);
		TestEqual(TEXT("FramesBefore is set"), Options->FramesBefore, 7);
		TestTrue(TEXT("MotionTrailRange is set"), Options->MotionTrailRange == EMotionTrailRange::SpecifiedRange);
		TestTrue(TEXT("DefaultColor is set"), Options->DefaultColor == FLinearColor::Red);
		TestEqual(TEXT("The settings read back"), USequencerAnimToolsEditorLibrary::GetMotionTrailSettings().TrailThickness, 2.5);

		FSequencerTimePosingSettings TimePosingSettings = USequencerAnimToolsEditorLibrary::GetTimePosingSettings();
		TimePosingSettings.FalloffWidth = 1.25;
		TimePosingSettings.LinkMode = ETimePosingLinkMode::Fixed;
		TimePosingSettings.Falloff = ETimePosingFalloff::Linear;
		TimePosingSettings.bSetKeyOnBoundaries = true;
		USequencerAnimToolsEditorLibrary::SetTimePosingSettings(TimePosingSettings);
		const UTimePosingSettings* Settings = GetDefault<UTimePosingSettings>();
		TestEqual(TEXT("FalloffWidth is set"), Settings->TimePoseFalloffWidth, 1.25);
		TestTrue(TEXT("LinkMode is set"), Settings->LinkMode == ETimePosingLinkMode::Fixed);
		TestTrue(TEXT("Falloff is set"), Settings->Falloff == ETimePosingFalloff::Linear);
		TestTrue(TEXT("bSetKeyOnBoundaries is set"), Settings->bSetKeyOnBoundaries);

		FSequencerGhostSettings GhostSettings = USequencerAnimToolsEditorLibrary::GetGhostSettings();
		GhostSettings.FramesBefore = 9;
		GhostSettings.GhostTiming = EGhostTiming::OnKeys;
		GhostSettings.FillOpacity = 0.3;
		GhostSettings.PreColor = FLinearColor::Blue;
		GhostSettings.bShowOutline = false;
		GhostSettings.bAllowGhostPosing = false;
		GhostSettings.bScreenSpaceExpand = true;
		GhostSettings.ScreenSpaceExpandPixels = 25;
		USequencerAnimToolsEditorLibrary::SetGhostSettings(GhostSettings);
		const USequencerGhostToolOptions* GhostOptions = USequencerGhostToolOptions::GetGhostOptions();
		const UAnimationGhostingSettings* GhostRenderSettings = UAnimationGhostingSettings::Get();
		TestEqual(TEXT("Ghost FramesBefore is set"), GhostOptions->GhostFramesBefore, 9);
		TestTrue(TEXT("GhostTiming is set"), GhostOptions->GhostTiming == EGhostTiming::OnKeys);
		TestEqual(TEXT("FillOpacity is set"), GhostRenderSettings->FillOpacity, 0.3f);
		TestTrue(TEXT("Ghost PreColor is set"), GhostRenderSettings->PreColor == FLinearColor::Blue);
		TestFalse(TEXT("bShowOutline is set"), GhostRenderSettings->bShowOutline);
		TestFalse(TEXT("bAllowGhostPosing is set"), GhostOptions->bAllowGhostPosing);
		TestTrue(TEXT("bScreenSpaceExpand is set"), GhostOptions->bScreenSpaceExpand);
		TestEqual(TEXT("ScreenSpaceExpandPixels is set"), GhostOptions->ScreenSpaceExpandPixels, 25);
		TestEqual(TEXT("The ghost settings read back"), USequencerAnimToolsEditorLibrary::GetGhostSettings().FramesBefore, 9);
	});
	if (!TestEqual(TEXT("Settings calls raise nothing"), Errors.Num(), 0))
	{
		AddInfo(FString::Join(Errors, TEXT(" | ")));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimToolsLibraryTimePosingTest,
	"AI.SequencerAnimTools.TimePosing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FSequencerAnimToolsLibraryTimePosingTest::RunTest(const FString& Parameters)
{
	using namespace UE::SequencerAnimTools::Tests;

	FScopedConfigRestore RestoreTimePosingSettings(GetMutableDefault<UTimePosingSettings>());
	FSequencerAnimToolsFixture Fixture;
	if (!Fixture.CheckValid(*this, /*bNeedControlRig*/ false))
	{
		return false;
	}
	ULevelSequence* Sequence = Fixture.Sequence.Get();
	ON_SCOPE_EXIT
	{
		USequencerAnimToolsEditorLibrary::SetTimePosingActive(Sequence, false);
	};

	const TArray<FString> InactiveErrors = CaptureScriptErrors([Sequence]()
	{
		USequencerAnimToolsEditorLibrary::SetTimePosingActive(Sequence, false);
		USequencerAnimToolsEditorLibrary::GetTimePosingWeight(Sequence, FFrameNumber(25));
	});
	TestTrue(TEXT("Reading the weight with Time Posing off raises"), HasError(InactiveErrors, TEXT("Time Posing is off")));

	const TArray<FString> Errors = CaptureScriptErrors([this, &Fixture, Sequence]()
	{
		FSequencerTimePosingSettings Settings = USequencerAnimToolsEditorLibrary::GetTimePosingSettings();
		Settings.LinkMode = ETimePosingLinkMode::Fixed;
		Settings.Falloff = ETimePosingFalloff::Linear;
		Settings.bSetKeyOnBoundaries = false;
		USequencerAnimToolsEditorLibrary::SetTimePosingSettings(Settings);

		USequencerAnimToolsEditorLibrary::SetTimePosingActive(Sequence, true);
		TestTrue(TEXT("Time Posing is on"), USequencerAnimToolsEditorLibrary::IsTimePosingActive(Sequence));

		FSequencerTimePosingRange Range;
		Range.FarLeft = FFrameNumber(10);
		Range.MiddleLeft = FFrameNumber(20);
		Range.MiddleRight = FFrameNumber(30);
		Range.FarRight = FFrameNumber(40);
		USequencerAnimToolsEditorLibrary::SetTimePosingRange(Sequence, Range);
		const FSequencerTimePosingRange ReadBack = USequencerAnimToolsEditorLibrary::GetTimePosingRange(Sequence);
		TestTrue(TEXT("The range reads back"), ReadBack.FarLeft == Range.FarLeft && ReadBack.MiddleLeft == Range.MiddleLeft
			&& ReadBack.MiddleRight == Range.MiddleRight && ReadBack.FarRight == Range.FarRight);

		TestEqual(TEXT("Full weight in the middle band"), USequencerAnimToolsEditorLibrary::GetTimePosingWeight(Sequence, FFrameNumber(25)), 1.0);
		TestEqual(TEXT("No weight at a far anchor"), USequencerAnimToolsEditorLibrary::GetTimePosingWeight(Sequence, FFrameNumber(10)), 0.0);
		TestEqual(TEXT("Half weight halfway down a linear falloff"), USequencerAnimToolsEditorLibrary::GetTimePosingWeight(Sequence, FFrameNumber(15)), 0.5, 1e-6);

		// +100 X at frame 25: frames 15 and 35 get half, 25 all of it, 0 and 50 nothing.
		const TMap<int32, double> Before = Fixture.CubeXAtKeyedFrames();
		if (!TestEqual(TEXT("Every keyed frame reads back"), Before.Num(), KeyedFrames.Num()))
		{
			return;
		}
		const FTransform Target(FVector(Before[25] + 100.0, 0.0, 100.0));
		USequencerAnimToolsEditorLibrary::TimePoseActorWorldTransform(Sequence, Fixture.Cube.Get(), FFrameNumber(25), Target);
		const TMap<int32, double> After = Fixture.CubeXAtKeyedFrames();
		if (!TestEqual(TEXT("Every keyed frame reads back after time posing"), After.Num(), KeyedFrames.Num()))
		{
			return;
		}
		TestEqual(TEXT("Frame 25 gets the full offset"), After[25], Before[25] + 100.0, 0.01);
		TestEqual(TEXT("Frame 15 gets half"), After[15], Before[15] + 50.0, 0.01);
		TestEqual(TEXT("Frame 35 gets half"), After[35], Before[35] + 50.0, 0.01);
		TestEqual(TEXT("Frame 0 is unchanged"), After[0], Before[0], 0.01);
		TestEqual(TEXT("Frame 50 is unchanged"), After[50], Before[50], 0.01);
	});
	if (!TestEqual(TEXT("Time Posing calls raise nothing"), Errors.Num(), 0))
	{
		AddInfo(FString::Join(Errors, TEXT(" | ")));
	}

	const TArray<FString> RangeErrors = CaptureScriptErrors([Sequence]()
	{
		FSequencerTimePosingRange Inverted;
		Inverted.FarLeft = FFrameNumber(40);
		Inverted.MiddleLeft = FFrameNumber(30);
		Inverted.MiddleRight = FFrameNumber(20);
		Inverted.FarRight = FFrameNumber(10);
		USequencerAnimToolsEditorLibrary::SetTimePosingRange(Sequence, Inverted);
		USequencerAnimToolsEditorLibrary::TimePoseActorWorldTransform(Sequence, nullptr, FFrameNumber(5), FTransform::Identity);
	});
	TestTrue(TEXT("An out-of-order range raises"), HasError(RangeErrors, TEXT("The anchors must keep FarLeft < MiddleLeft")));
	TestTrue(TEXT("Time posing outside the window raises"), HasError(RangeErrors, TEXT("is not inside the Time Posing window")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimToolsLibraryPivotTest,
	"AI.SequencerAnimTools.Pivot",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FSequencerAnimToolsLibraryPivotTest::RunTest(const FString& Parameters)
{
	using namespace UE::SequencerAnimTools::Tests;

	FSequencerAnimToolsFixture Fixture;
	if (!Fixture.CheckValid(*this, /*bNeedControlRig*/ false))
	{
		return false;
	}
	ULevelSequence* Sequence = Fixture.Sequence.Get();
	AActor* Cube = Fixture.Cube.Get();

	const TArray<FString> Errors = CaptureScriptErrors([this, Sequence, Cube]()
	{
		// Frame 15 sits at (150, 0, 100); a 90 degree yaw about the origin takes it to (0, 150, 100).
		const FTransform Yaw90(FRotator(0.0, 90.0, 0.0));
		USequencerAnimToolsEditorLibrary::TransformActorsAboutPivot(Sequence, { Cube }, { FFrameNumber(15) }, Yaw90, FTransform::Identity);
		const FTransform Rotated = UControlRigSequencerEditorLibrary::GetActorWorldTransform(Sequence, Cube, FFrameNumber(15));
		TestTrue(TEXT("The cube moved about the pivot"), Rotated.GetLocation().Equals(FVector(0.0, 150.0, 100.0), 0.05));
		TestEqual(TEXT("The cube turned with it"), Rotated.Rotator().Yaw, 90.0, 0.05);

		// Frame 35 sits at (350, 0, 100); orbiting keeps the cube's rotation.
		USequencerAnimToolsEditorLibrary::TransformActorsAboutPivot(Sequence, { Cube }, { FFrameNumber(35) }, Yaw90, FTransform::Identity, /*bKeepOrientation*/ true);
		const FTransform Orbited = UControlRigSequencerEditorLibrary::GetActorWorldTransform(Sequence, Cube, FFrameNumber(35));
		TestTrue(TEXT("The cube orbited the pivot"), Orbited.GetLocation().Equals(FVector(0.0, 350.0, 100.0), 0.05));
		TestEqual(TEXT("The cube kept its rotation"), Orbited.Rotator().Yaw, 0.0, 0.05);
	});
	if (!TestEqual(TEXT("Pivot calls raise nothing"), Errors.Num(), 0))
	{
		AddInfo(FString::Join(Errors, TEXT(" | ")));
	}

	// The Edit Pivot tool works on the selection, and motion trails stay on beside it.
	TArray<AActor*> PreviousSelection;
	GEditor->GetSelectedActors()->GetSelectedObjects<AActor>(PreviousSelection);
	TArray<TWeakObjectPtr<AActor>> PreviousActors(PreviousSelection);
	const FLastSelectedObjects PreviousLastSelectedObjects = USequencerPivotTool::LastSelectedObjects;
	GEditor->SelectNone(false, true);
	GEditor->SelectActor(Cube, true, true);
	ON_SCOPE_EXIT
	{
		USequencerAnimToolsEditorLibrary::SetEditPivotToolActive(false);
		USequencerPivotTool::LastSelectedObjects = PreviousLastSelectedObjects;
		// Restores the actor selection from before the test.
		GEditor->SelectNone(false, true);
		for (const TWeakObjectPtr<AActor>& Actor : PreviousActors)
		{
			if (Actor.IsValid())
			{
				GEditor->SelectActor(Actor.Get(), true, false);
			}
		}
		GEditor->NoteSelectionChange();
	};
	const TArray<FString> ToolErrors = CaptureScriptErrors([this]()
	{
		USequencerAnimToolsEditorLibrary::SetMotionTrailsVisible(true);
		USequencerAnimToolsEditorLibrary::SetEditPivotToolActive(true);
		TestTrue(TEXT("The Edit Pivot tool is on"), USequencerAnimToolsEditorLibrary::IsEditPivotToolActive());
		TestTrue(TEXT("Motion trails stay on while the Edit Pivot tool is on"), USequencerAnimToolsEditorLibrary::AreMotionTrailsVisible());
		USequencerAnimToolsEditorLibrary::SetEditPivotToolActive(false);
		TestFalse(TEXT("The Edit Pivot tool is off"), USequencerAnimToolsEditorLibrary::IsEditPivotToolActive());
		TestTrue(TEXT("Motion trails stay on after the Edit Pivot tool ends"), USequencerAnimToolsEditorLibrary::AreMotionTrailsVisible());
	});
	if (!TestEqual(TEXT("Edit Pivot tool calls raise nothing"), ToolErrors.Num(), 0))
	{
		AddInfo(FString::Join(ToolErrors, TEXT(" | ")));
	}

	// With nothing selected the Edit Pivot tool cannot start, and motion trails stay on.
	GEditor->SelectNone(false, true);
	if (Fixture.ControlRig)
	{
		Fixture.ControlRig->ClearControlSelection();
	}
	USequencerPivotTool::LastSelectedObjects = FLastSelectedObjects();
	const TArray<FString> StartErrors = CaptureScriptErrors([]()
	{
		USequencerAnimToolsEditorLibrary::SetEditPivotToolActive(true);
	});
	TestEqual(TEXT("Starting the Edit Pivot tool with nothing selected raises once"), StartErrors.Num(), 1);
	TestFalse(TEXT("The Edit Pivot tool did not start"), USequencerAnimToolsEditorLibrary::IsEditPivotToolActive());
	TestTrue(TEXT("Motion trails stay on when the Edit Pivot tool cannot start"), USequencerAnimToolsEditorLibrary::AreMotionTrailsVisible());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimToolsPivotMathTest,
	"AI.SequencerAnimTools.PivotMath",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FSequencerAnimToolsPivotMathTest::RunTest(const FString& Parameters)
{
	using namespace UE::SequencerAnimTools;

	const FTransform Start(FQuat::Identity, FVector(100.0, 0.0, 50.0));
	const FTransform Yaw90(FRotator(0.0, 90.0, 0.0));
	const FTransform Orbited = TransformAboutPivot(Start, FTransform::Identity, Yaw90, /*bKeepOrientation*/ false);
	TestTrue(TEXT("Rotating the pivot orbits the item"), Orbited.GetLocation().Equals(FVector(0.0, 100.0, 50.0), 0.01));
	TestEqual(TEXT("The item turns with the pivot"), Orbited.Rotator().Yaw, 90.0, 0.01);
	const FTransform Kept = TransformAboutPivot(Start, FTransform::Identity, Yaw90, /*bKeepOrientation*/ true);
	TestTrue(TEXT("Keep orientation still orbits"), Kept.GetLocation().Equals(FVector(0.0, 100.0, 50.0), 0.01));
	TestEqual(TEXT("Keep orientation keeps the rotation"), Kept.Rotator().Yaw, 0.0, 0.01);
	const FTransform Moved = TransformAboutPivot(Start, FTransform::Identity, FTransform(FVector(10.0, 20.0, 30.0)), /*bKeepOrientation*/ false);
	TestTrue(TEXT("Moving the pivot moves the item"), Moved.GetLocation().Equals(FVector(110.0, 20.0, 80.0), 0.01));
	const FTransform Scaled(FQuat::Identity, FVector(100.0, 0.0, 50.0), FVector(2.0));
	TestTrue(TEXT("Scale is unchanged"), TransformAboutPivot(Scaled, FTransform::Identity, Yaw90, /*bKeepOrientation*/ false).GetScale3D().Equals(FVector(2.0)));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimToolsFrameKeyingTest,
	"AI.SequencerAnimTools.FrameKeying",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FSequencerAnimToolsFrameKeyingTest::RunTest(const FString& Parameters)
{
	using namespace UE::SequencerAnimTools;
	using namespace UE::SequencerAnimTools::Tests;

	FSequencerAnimToolsFixture Fixture;
	if (!Fixture.CheckValid(*this, /*bNeedControlRig*/ true))
	{
		return false;
	}
	ULevelSequence* Sequence = Fixture.Sequence.Get();
	UControlRig* ControlRig = Fixture.ControlRig;
	const UMovieSceneControlRigParameterTrack* Track = Fixture.ControlRigTrack.Get();
	const TSharedPtr<ISequencer> Sequencer = ULevelSequenceEditorBlueprintLibrary::GetCurrentSequencer();
	if (!Sequence || !ControlRig || !Track || !TestTrue(TEXT("The sequence has a Sequencer"), Sequencer.IsValid()))
	{
		return false;
	}

	// Keys at frames 0 and 30 hold the control there, so the frames between them interpolate.
	KeyControlWhereItIs(Sequence, ControlRig, Fixture.ControlName, { FFrameNumber(0), FFrameNumber(30) });
	Sequencer->SetLocalTime(FFrameTime(DisplayFrameToTick(Sequence, 0)));

	const TArray<FFrameNumber> ReadFrames = { FFrameNumber(0), FFrameNumber(10), FFrameNumber(20) };
	const TArray<FTransform> Before = UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(Sequence, ControlRig, Fixture.ControlName, ReadFrames);
	const TArray<int32> KeysBefore = ControlKeyCounts(Track, Fixture.ControlName);
	if (!TestEqual(TEXT("The control has a transform at each frame"), Before.Num(), 3)
		|| !TestEqual(TEXT("The control has translation and rotation channels"), KeysBefore.Num(), 6))
	{
		return false;
	}

	TArray<FControlFrameEdit> Edits;
	const TPair<int32, double> Moves[] = { TPair<int32, double>(1, 25.0), TPair<int32, double>(2, 40.0) };
	for (const TPair<int32, double>& Move : Moves)
	{
		FControlFrameEdit& Edit = Edits.AddDefaulted_GetRef();
		Edit.ControlRig = ControlRig;
		Edit.ControlName = Fixture.ControlName;
		Edit.Frame = DisplayFrameToTick(Sequence, ReadFrames[Move.Key].Value);
		Edit.NewControlWorld = Before[Move.Key];
		Edit.NewControlWorld.AddToTranslation(FVector(0.0, 0.0, Move.Value));
	}
	KeyControlsAtFrames(Sequencer, Edits);

	const TArray<FTransform> After = UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(Sequence, ControlRig, Fixture.ControlName, ReadFrames);
	const TArray<int32> KeysAfter = ControlKeyCounts(Track, Fixture.ControlName);
	if (!TestEqual(TEXT("The control still has a transform at each frame"), After.Num(), 3)
		|| !TestEqual(TEXT("The control still has its channels"), KeysAfter.Num(), 6))
	{
		return false;
	}
	TestTrue(TEXT("Frame 10 reached its transform"), After[1].GetLocation().Equals(Before[1].GetLocation() + FVector(0.0, 0.0, 25.0), 0.05));
	TestTrue(TEXT("Frame 20 reached its transform"), After[2].GetLocation().Equals(Before[2].GetLocation() + FVector(0.0, 0.0, 40.0), 0.05));
	TestTrue(TEXT("The current time is unchanged"), After[0].Equals(Before[0], 0.05));

	const int32 TranslationKeysGained = (KeysAfter[0] + KeysAfter[1] + KeysAfter[2]) - (KeysBefore[0] + KeysBefore[1] + KeysBefore[2]);
	const int32 RotationKeysGained = (KeysAfter[3] + KeysAfter[4] + KeysAfter[5]) - (KeysBefore[3] + KeysBefore[4] + KeysBefore[5]);
	TestTrue(TEXT("Translation gained a key at each frame"), TranslationKeysGained >= 2);
	TestEqual(TEXT("Rotation gained no key"), RotationKeysGained, 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimToolsPivotFrameItemsTest,
	"AI.SequencerAnimTools.PivotFrameItems",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FSequencerAnimToolsPivotFrameItemsTest::RunTest(const FString& Parameters)
{
	using namespace UE::SequencerAnimTools;
	using namespace UE::SequencerAnimTools::Tests;

	FSequencerAnimToolsFixture Fixture;
	if (!Fixture.CheckValid(*this, /*bNeedControlRig*/ true))
	{
		return false;
	}
	ULevelSequence* Sequence = Fixture.Sequence.Get();
	UControlRig* ControlRig = Fixture.ControlRig;
	const FName ControlName = Fixture.ControlName;
	const TSharedPtr<ISequencer> Sequencer = ULevelSequenceEditorBlueprintLibrary::GetCurrentSequencer();
	if (!Sequence || !ControlRig || !TestTrue(TEXT("The sequence has a Sequencer"), Sequencer.IsValid()))
	{
		return false;
	}

	KeyControlWhereItIs(Sequence, ControlRig, ControlName, { FFrameNumber(0), FFrameNumber(30) });
	Sequencer->SetLocalTime(FFrameTime(DisplayFrameToTick(Sequence, 0)));
	const TArray<FTransform> World = UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(Sequence, ControlRig, ControlName, { FFrameNumber(10), FFrameNumber(20) });
	if (!TestEqual(TEXT("The control has a transform at each frame"), World.Num(), 2))
	{
		return false;
	}

	const TArray<TWeakObjectPtr<UControlRig>> Rigs = { TWeakObjectPtr<UControlRig>(ControlRig) };
	const FFrameNumber Frame10 = DisplayFrameToTick(Sequence, 10);
	const FFrameNumber Frame20 = DisplayFrameToTick(Sequence, 20);
	const TArray<FFrameNumber> SelectedFrames = { Frame20, Frame10 };
	UE::ControlRigEditor::FControlRigSelectionTimes& SelectionTimes = UE::ControlRigEditor::FControlRigSelectionTimes::Get();
	ON_SCOPE_EXIT
	{
		SelectionTimes.SetTimes(ControlRig, ControlName, TConstArrayView<FFrameNumber>());
		ControlRig->ClearControlSelection();
	};
	ControlRig->ClearControlSelection();
	ControlRig->SelectControl(ControlName, true);
	SelectionTimes.SetTimes(ControlRig, ControlName, SelectedFrames);

	TArray<FPivotFrameItem> Items;
	GatherPivotFrameItems(Sequencer, Sequence, Rigs, Items);
	if (!TestEqual(TEXT("One item per selected frame"), Items.Num(), 2))
	{
		return false;
	}
	TestEqual(TEXT("First item is at the first frame"), Items[0].Frame.Value, Frame10.Value);
	TestEqual(TEXT("Second item is at the second frame"), Items[1].Frame.Value, Frame20.Value);
	TestTrue(TEXT("The items are the control"), Items[0].ControlRig.Get() == ControlRig && Items[0].ControlName == ControlName && !Items[0].Actor.IsValid());
	TestTrue(TEXT("The items have their transforms"), Items[0].bHasTransform && Items[1].bHasTransform);
	TestTrue(TEXT("The item starts at the control's transform at its frame"), Items[0].StartWorld.Equals(World[0], 0.05));
	TestTrue(TEXT("The second item starts at the control's transform at its frame"), Items[1].StartWorld.Equals(World[1], 0.05));
	TestTrue(TEXT("HasPivotFrameSelection sees the frames"), HasPivotFrameSelection(Sequencer, Rigs));

	TArray<FPivotFrameItem> Targets;
	GatherPivotFrameTargets(Sequencer, Rigs, Targets);
	TestTrue(TEXT("The targets match the items"), HaveSamePivotFrameTargets(Targets, Items));

	SelectionTimes.SetTimes(ControlRig, ControlName, TConstArrayView<FFrameNumber>());
	GatherPivotFrameItems(Sequencer, Sequence, Rigs, Items);
	TestEqual(TEXT("A control selected at the current time is no frame item"), Items.Num(), 0);
	TestFalse(TEXT("HasPivotFrameSelection sees no frames"), HasPivotFrameSelection(Sequencer, Rigs));
	TestFalse(TEXT("The targets changed"), HaveSamePivotFrameTargets(Targets, Items));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimToolsPivotFramesTest,
	"AI.SequencerAnimTools.PivotFrames",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FSequencerAnimToolsPivotFramesTest::RunTest(const FString& Parameters)
{
	using namespace UE::SequencerAnimTools;
	using namespace UE::SequencerAnimTools::Tests;

	FSequencerAnimToolsFixture Fixture;
	if (!Fixture.CheckValid(*this, /*bNeedControlRig*/ true))
	{
		return false;
	}
	ULevelSequence* Sequence = Fixture.Sequence.Get();
	UControlRig* ControlRig = Fixture.ControlRig;
	const FName ControlName = Fixture.ControlName;
	const UMovieSceneControlRigParameterTrack* Track = Fixture.ControlRigTrack.Get();
	const TSharedPtr<ISequencer> Sequencer = ULevelSequenceEditorBlueprintLibrary::GetCurrentSequencer();
	if (!Sequence || !ControlRig || !Track || !TestTrue(TEXT("The sequence has a Sequencer"), Sequencer.IsValid()))
	{
		return false;
	}

	// A private undo history holds the test's transactions.
	FScopedTestTransactionBuffer TransactionBuffer;
	if (!TestTrue(TEXT("No transaction is open"), TransactionBuffer.IsActive()))
	{
		return false;
	}

	// The Edit Pivot tool reads its Control Rigs from Animation Mode.
	if (!GLevelEditorModeTools().IsModeActive(FControlRigEditMode::ModeName))
	{
		GLevelEditorModeTools().ActivateMode(FControlRigEditMode::ModeName);
	}
	FControlRigEditMode* EditMode = static_cast<FControlRigEditMode*>(GLevelEditorModeTools().GetActiveMode(FControlRigEditMode::ModeName));
	TestNotNull(TEXT("Animation Mode is active"), EditMode);
	if (!EditMode || !TestTrue(TEXT("Animation Mode has the Control Rig"), EditMode->GetControlRigsArray(/*bIsVisible*/ false).Contains(ControlRig)))
	{
		return false;
	}

	// Keys at frames 0 and 30 hold the control there, so the frames between them interpolate.
	KeyControlWhereItIs(Sequence, ControlRig, ControlName, { FFrameNumber(0), FFrameNumber(30) });
	Sequencer->SetLocalTime(FFrameTime(DisplayFrameToTick(Sequence, 0)));

	// The control is selected at frames 10 and 20, and nothing else is selected.
	TArray<AActor*> PreviousSelection;
	GEditor->GetSelectedActors()->GetSelectedObjects<AActor>(PreviousSelection);
	TArray<TWeakObjectPtr<AActor>> PreviousActors(PreviousSelection);
	const FLastSelectedObjects PreviousLastSelectedObjects = USequencerPivotTool::LastSelectedObjects;
	const FFrameNumber Frame10 = DisplayFrameToTick(Sequence, 10);
	const FFrameNumber Frame20 = DisplayFrameToTick(Sequence, 20);
	const TArray<FFrameNumber> SelectedFrames = { Frame10, Frame20 };
	const TArray<FFrameNumber> OneSelectedFrame = { Frame10 };
	UE::ControlRigEditor::FControlRigSelectionTimes& SelectionTimes = UE::ControlRigEditor::FControlRigSelectionTimes::Get();
	ON_SCOPE_EXIT
	{
		USequencerAnimToolsEditorLibrary::SetEditPivotToolActive(false);
		USequencerPivotTool::LastSelectedObjects = PreviousLastSelectedObjects;
		SelectionTimes.SetTimes(ControlRig, ControlName, TConstArrayView<FFrameNumber>());
		ControlRig->ClearControlSelection();
		// Restores the actor selection from before the test.
		GEditor->SelectNone(false, true);
		for (const TWeakObjectPtr<AActor>& Actor : PreviousActors)
		{
			if (Actor.IsValid())
			{
				GEditor->SelectActor(Actor.Get(), true, false);
			}
		}
		GEditor->NoteSelectionChange();
		// Cancels a transaction the test left open.
		if (GEditor->IsTransactionActive())
		{
			AddError(TEXT("A transaction is still open at the end of the test"));
			GEditor->CancelTransaction(0);
		}
	};
	GEditor->SelectNone(false, true);
	ControlRig->ClearControlSelection();
	ControlRig->SelectControl(ControlName, true);
	SelectionTimes.SetTimes(ControlRig, ControlName, SelectedFrames);

	const TArray<FFrameNumber> ReadFrames = { FFrameNumber(0), FFrameNumber(10), FFrameNumber(20) };
	const TArray<FTransform> Before = UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(Sequence, ControlRig, ControlName, ReadFrames);
	const TArray<int32> KeysBefore = ControlKeyCounts(Track, ControlName);
	if (!TestEqual(TEXT("The control has a transform at each frame"), Before.Num(), 3)
		|| !TestEqual(TEXT("The control has translation and rotation channels"), KeysBefore.Num(), 6))
	{
		return false;
	}

	const TArray<FString> ToolErrors = CaptureScriptErrors([]()
	{
		USequencerAnimToolsEditorLibrary::SetEditPivotToolActive(true);
	});
	if (!TestEqual(TEXT("Starting the Edit Pivot tool raises nothing"), ToolErrors.Num(), 0))
	{
		AddInfo(FString::Join(ToolErrors, TEXT(" | ")));
	}
	const UEditorInteractiveToolsContext* ToolsContext = GLevelEditorModeTools().GetInteractiveToolsContext();
	UInteractiveToolManager* ToolManager = ToolsContext ? ToolsContext->ToolManager.Get() : nullptr;
	USequencerPivotTool* Tool = ToolManager ? Cast<USequencerPivotTool>(ToolManager->GetActiveTool(EToolSide::Left)) : nullptr;
	UTransformProxy* Proxy = Tool ? Tool->GetTransformProxy() : nullptr;
	TestNotNull(TEXT("The Edit Pivot tool is the active tool"), Tool);
	TestNotNull(TEXT("The Edit Pivot tool has a transform proxy"), Proxy);
	if (!Tool || !Proxy)
	{
		return false;
	}
	TestTrue(TEXT("The Edit Pivot tool reports it is on"), USequencerPivotTool::IsActive());
	if (!TestEqual(TEXT("The tool has an item per selected frame"), Tool->GetFrameItems().Num(), 2))
	{
		return false;
	}

	// The drag is one step in the undo history.
	const int32 UndoStepsBefore = GEditor->Trans->GetQueueLength();

	// One drag turns the pivot 90 degrees.
	Tool->SetPivotMode(true);
	const FTransform Pivot = Proxy->GetTransform();
	const FTransform PivotNow = FTransform(FRotator(0.0, 90.0, 0.0)) * Pivot;
	Proxy->BeginTransformEditSequence();
	Proxy->SetTransform(PivotNow);
	Proxy->EndTransformEditSequence();
	TestTrue(TEXT("The Edit Pivot tool stays on after the drag"), USequencerAnimToolsEditorLibrary::IsEditPivotToolActive());
	TestFalse(TEXT("No transaction is open after the drag"), GEditor->IsTransactionActive());
	TestEqual(TEXT("The drag adds one undo step"), GEditor->Trans->GetQueueLength(), UndoStepsBefore + 1);

	const TArray<FTransform> After = UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(Sequence, ControlRig, ControlName, ReadFrames);
	const TArray<int32> KeysAfter = ControlKeyCounts(Track, ControlName);
	if (!TestEqual(TEXT("The control still has a transform at each frame"), After.Num(), 3)
		|| !TestEqual(TEXT("The control still has its channels"), KeysAfter.Num(), 6))
	{
		return false;
	}
	TestTrue(TEXT("Frame 10 turned about the pivot"), After[1].Equals(TransformAboutPivot(Before[1], Pivot, PivotNow, /*bKeepOrientation*/ false), 0.05));
	TestTrue(TEXT("Frame 20 turned about the pivot"), After[2].Equals(TransformAboutPivot(Before[2], Pivot, PivotNow, /*bKeepOrientation*/ false), 0.05));
	TestTrue(TEXT("The current time did not move"), After[0].Equals(Before[0], 0.05));
	const int32 RotationKeysGained = (KeysAfter[3] + KeysAfter[4] + KeysAfter[5]) - (KeysBefore[3] + KeysBefore[4] + KeysBefore[5]);
	TestTrue(TEXT("Rotation gained a key at each frame"), RotationKeysGained >= 2);
	TestTrue(TEXT("The Edit Pivot tool stays on after the sequence is read"), USequencerAnimToolsEditorLibrary::IsEditPivotToolActive());

	// One undo step takes the drag back.
	FText UndoBlockedReason;
	if (!GEditor->Trans->CanUndo(&UndoBlockedReason))
	{
		AddError(FString::Printf(TEXT("Undo is blocked: %s"), *UndoBlockedReason.ToString()));
	}
	TestTrue(TEXT("The drag can be undone"), GEditor->UndoTransaction());
	TestTrue(TEXT("Undo removes the keys"), ControlKeyCounts(Track, ControlName) == KeysBefore);
	const TArray<FTransform> Undone = UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(Sequence, ControlRig, ControlName, ReadFrames);
	if (TestEqual(TEXT("The control has a transform at each frame after undo"), Undone.Num(), 3))
	{
		TestTrue(TEXT("Undo puts frame 10 back"), Undone[1].Equals(Before[1], 0.05));
		TestTrue(TEXT("Undo puts frame 20 back"), Undone[2].Equals(Before[2], 0.05));
	}
	TestTrue(TEXT("The Edit Pivot tool stays on after undo"), USequencerAnimToolsEditorLibrary::IsEditPivotToolActive());

	// A scoped selection change keeps the tool on; a plain one ends it.
	{
		const FPivotToolSelectionScope Scope;
		ControlRig->ClearControlSelection();
		ControlRig->SelectControl(ControlName, true);
		SelectionTimes.SetTimes(ControlRig, ControlName, OneSelectedFrame);
	}
	TestTrue(TEXT("A scoped selection change keeps the Edit Pivot tool on"), USequencerAnimToolsEditorLibrary::IsEditPivotToolActive());
	ControlRig->ClearControlSelection();
	TestFalse(TEXT("A plain selection change ends the Edit Pivot tool"), USequencerAnimToolsEditorLibrary::IsEditPivotToolActive());
	TestFalse(TEXT("The Edit Pivot tool reports it is off"), USequencerPivotTool::IsActive());
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
