// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "LevelSequenceEditorBlueprintLibrary.h"
#include "LevelSequenceEditorSubsystem.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "AsyncFunctionResult/AsyncFunctionResultContext.h"
#include "AsyncFunctionResult/AsyncFunctionResultVoid.h"
#include "Bindings/MovieSceneReplaceableActorBinding.h"
#include "Bindings/MovieSceneSpawnableActorBinding.h"
#include "Camera/CameraActor.h"
#include "Camera/CameraComponent.h"
#include "Channels/MovieSceneChannelProxy.h"
#include "Channels/MovieSceneDoubleChannel.h"
#include "Components/SceneComponent.h"
#include "Containers/Array.h"
#include "Containers/Set.h"
#include "Delegates/IDelegateInstance.h"
#include "Editor.h"
#include "EditorModeManager.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "HAL/PlatformTime.h"
#include "IAssetTools.h"
#include "ILevelEditor.h"
#include "ISequencer.h"
#include "Internationalization/Text.h"
#include "LevelEditor.h"
#include "LevelEditorViewport.h"
#include "LevelSequence.h"
#include "LevelSequenceEditorTestPermissionProvider.h"
#include "LevelSequenceEditorTestScriptCall.h"
#include "Misc/AutomationTest.h"
#include "Misc/Guid.h"
#include "Math/NumericLimits.h"
#include "Misc/NamePermissionList.h"
#include "Misc/Optional.h"
#include "Misc/ScopeExit.h"
#include "Modules/ModuleManager.h"
#include "MovieScene.h"
#include "MovieSceneBindingProxy.h"
#include "MovieSceneBindingReferences.h"
#include "MovieSceneSection.h"
#include "MovieSceneTrack.h"
#include "SLevelViewport.h"
#include "Sections/MovieScene3DTransformSection.h"
#include "Sections/MovieSceneSubSection.h"
#include "SequencerCommands.h"
#include "SequencerSettings.h"
#include "SequencerUtilities.h"
#include "Tasks/Task.h"
#include "Tests/ScopedFakePackageSave.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"
#include "Templates/SubclassOf.h"
#include "Templates/UniquePtr.h"
#include "ToolsetCore/ToolsetProvider.h"
#include "Tracks/MovieScene3DTransformTrack.h"
#include "Tracks/MovieSceneSubTrack.h"
#include "UObject/Package.h"
#include "UObject/ScriptInterface.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"
#include "UObject/WeakObjectPtrTemplates.h"

namespace UE::LevelSequenceEditor::Tests
{
	/** Speed of the motion keyed for the fixture's actor, so its X location identifies the evaluated time. */
	constexpr double KeyedUnitsPerSecond = 300.0;

	/** Binds Actor as a possessable of Sequence whose transform track moves Location.X linearly by KeyedUnitsPerSecond from time 0. */
	bool BindActorWithLinearMotion(ULevelSequence& Sequence, AActor& Actor, UWorld& World)
	{
		UMovieScene* MovieScene = Sequence.GetMovieScene();
		const FGuid Guid = MovieScene->AddPossessable(Actor.GetActorLabel(), Actor.GetClass());
		Sequence.BindPossessableObject(Guid, Actor, &World);
		UMovieScene3DTransformTrack* Track = MovieScene->AddTrack<UMovieScene3DTransformTrack>(Guid);
		UMovieScene3DTransformSection* Section = Track ? Cast<UMovieScene3DTransformSection>(Track->CreateNewSection()) : nullptr;
		if (!Section)
		{
			return false;
		}
		Section->SetRange(TRange<FFrameNumber>::All());
		Track->AddSection(*Section);
		FMovieSceneDoubleChannel* LocationX = Section->GetChannelProxy().GetChannel<FMovieSceneDoubleChannel>(0);
		if (!LocationX)
		{
			return false;
		}
		LocationX->AddLinearKey(FFrameNumber(0), 0.0);
		LocationX->AddLinearKey(MovieScene->GetTickResolution().AsFrameNumber(4.0), 4.0 * KeyedUnitsPerSecond);
		return true;
	}

	/** Which fixture sequence animates the fixture's keyed actor. */
	enum class EKeyedActorOwner
	{
		None,
		Root,
		Child,
	};

	/** Layout of the fixture's sub-sequence within its root sequence. */
	struct FFixtureOptions
	{
		/** Where the sub-section starts in the root sequence, so local and global times differ by this offset. */
		double SubSectionStartSeconds = 0.0;

		/** Tick resolution of the sub-sequence when it should differ from the root's. */
		TOptional<FFrameRate> ChildTickResolution;

		/** The sequence that moves a camera actor with keyed linear motion, if any. */
		EKeyedActorOwner KeyedActorOwner = EKeyedActorOwner::None;
	};

	/** A level sequence asset with one sub-section, opened in Sequencer for the fixture's lifetime. */
	struct FOpenSequenceFixture
	{
		explicit FOpenSequenceFixture(const FFixtureOptions& Options = FFixtureOptions())
		{
			FolderPath = FString::Printf(TEXT("/Game/Automation/LevelSequenceEditorScriptErrors/%s"), *FGuid::NewGuid().ToString());
			Package.Reset(CreatePackage(*(FolderPath + TEXT("/Sequence"))));
			ChildPackage.Reset(CreatePackage(*(FolderPath + TEXT("/Child"))));
			Sequence.Reset(NewObject<ULevelSequence>(Package.Get(), TEXT("Sequence"), RF_Public | RF_Standalone | RF_Transactional));
			Sequence->Initialize();
			Child.Reset(NewObject<ULevelSequence>(ChildPackage.Get(), TEXT("Child"), RF_Public | RF_Standalone | RF_Transactional));
			Child->Initialize();

			UMovieScene* MovieScene = Sequence->GetMovieScene();
			UMovieScene* ChildMovieScene = Child->GetMovieScene();
			if (Options.ChildTickResolution.IsSet())
			{
				ChildMovieScene->SetTickResolutionDirectly(Options.ChildTickResolution.GetValue());
			}
			const FFrameRate TickResolution = MovieScene->GetTickResolution();
			const int32 Duration = TickResolution.AsFrameNumber(4.0).Value;
			const FFrameNumber SubSectionStart = TickResolution.AsFrameNumber(Options.SubSectionStartSeconds);
			MovieScene->SetPlaybackRange(FFrameNumber(0), SubSectionStart.Value + Duration);
			ChildMovieScene->SetPlaybackRange(FFrameNumber(0), ChildMovieScene->GetTickResolution().AsFrameNumber(4.0).Value);
			UMovieSceneSubTrack* SubTrack = MovieScene->AddTrack<UMovieSceneSubTrack>();
			SubSection = SubTrack ? SubTrack->AddSequence(Child.Get(), SubSectionStart, Duration) : nullptr;

			if (Options.KeyedActorOwner != EKeyedActorOwner::None)
			{
				World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
				if (World)
				{
					bWorldWasDirty = World->GetOutermost()->IsDirty();
					KeyedActor = World->SpawnActor<ACameraActor>();
					ULevelSequence* Owner = Options.KeyedActorOwner == EKeyedActorOwner::Root ? Sequence.Get() : Child.Get();
					bKeyedActorBound = KeyedActor.IsValid() && BindActorWithLinearMotion(*Owner, *KeyedActor, *World);
				}
				bKeyedActorRequested = true;
			}

			Package->SetDirtyFlag(false);
			ChildPackage->SetDirtyFlag(false);
			bOpened = ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(Sequence.Get());
			Sequencer = ULevelSequenceEditorBlueprintLibrary::GetCurrentSequencer();
		}

		~FOpenSequenceFixture()
		{
			if (bOpened)
			{
				ULevelSequenceEditorBlueprintLibrary::CloseLevelSequence();
			}
			if (World && KeyedActor.IsValid())
			{
				World->DestroyActor(KeyedActor.Get());
			}
			if (World)
			{
				World->GetOutermost()->SetDirtyFlag(bWorldWasDirty);
			}
			Sequence->ClearFlags(RF_Public | RF_Standalone);
			Child->ClearFlags(RF_Public | RF_Standalone);
			Package->SetDirtyFlag(false);
			ChildPackage->SetDirtyFlag(false);
		}

		bool IsOpen() const
		{
			const TSharedPtr<ISequencer> PinnedSequencer = Sequencer.Pin();
			return bOpened && PinnedSequencer && PinnedSequencer->GetRootMovieSceneSequence() == Sequence.Get() && SubSection
				&& (!bKeyedActorRequested || bKeyedActorBound);
		}

		/** The keyed actor's X location, which is KeyedUnitsPerSecond times the evaluated time of its sequence. */
		double GetKeyedActorX() const
		{
			return KeyedActor.IsValid() ? KeyedActor->GetActorLocation().X : TNumericLimits<double>::Max();
		}

		FString FolderPath;
		TStrongObjectPtr<UPackage> Package;
		TStrongObjectPtr<UPackage> ChildPackage;
		TStrongObjectPtr<ULevelSequence> Sequence;
		TStrongObjectPtr<ULevelSequence> Child;
		UMovieSceneSubSection* SubSection = nullptr;
		/** Weak because the fixture outlives frames, and Sequencer requires its owner to hold the only persistent reference. */
		TWeakPtr<ISequencer> Sequencer;
		bool bOpened = false;
		UWorld* World = nullptr;
		bool bWorldWasDirty = false;
		TWeakObjectPtr<AActor> KeyedActor;
		bool bKeyedActorRequested = false;
		bool bKeyedActorBound = false;
	};

	/** Restores the dirty state of the editor world's package, which spawning and destroying actors changes. */
	struct FEditorWorldDirtyGuard
	{
		explicit FEditorWorldDirtyGuard(const UWorld* World)
			: Package(World ? World->GetOutermost() : nullptr)
			, bWasDirty(Package && Package->IsDirty())
		{
		}

		~FEditorWorldDirtyGuard()
		{
			if (Package)
			{
				Package->SetDirtyFlag(bWasDirty);
			}
		}

		UPackage* Package;
		bool bWasDirty;
	};

	/** Denies a content folder in an asset-tools folder filter for the guard's lifetime, as a restricted host does. */
	struct FScopedFolderDenial
	{
		FScopedFolderDenial(TSharedRef<FPathPermissionList> InPermissions, const FString& FolderPath)
			: Permissions(MoveTemp(InPermissions))
			, Owner(*FGuid::NewGuid().ToString())
		{
			Permissions->AddDenyListItem(Owner, FolderPath);
		}

		~FScopedFolderDenial()
		{
			Permissions->UnregisterOwner(Owner);
		}

		TSharedRef<FPathPermissionList> Permissions;
		FName Owner;
	};

	UObject* GetLibrary()
	{
		return ULevelSequenceEditorBlueprintLibrary::StaticClass()->GetDefaultObject();
	}

	ULevelSequenceEditorSubsystem* GetSubsystem()
	{
		return GEditor ? GEditor->GetEditorSubsystem<ULevelSequenceEditorSubsystem>() : nullptr;
	}

	/** Resets the emulated network mask to All on exit, so one test's mask choice never leaks into the next. */
	struct FResetEmulatedNetworkMaskOnExit
	{
		~FResetEmulatedNetworkMaskOnExit()
		{
			if (ULevelSequenceEditorSubsystem* const Subsystem = GetSubsystem())
			{
				Subsystem->SetEmulatedNetworkMask(EMovieSceneServerClientMask::All);
			}
		}
	};

	/** Waits for an async result, then runs the checks, which may release the fixture they captured. */
	class FCheckAsyncResult final : public IAutomationLatentCommand
	{
	public:
		FCheckAsyncResult(FAutomationTestBase* InTest, UAsyncFunctionResultVoid* InResult, TFunction<void(UAsyncFunctionResultVoid&)> InCheck)
			: Test(InTest)
			, Result(InResult)
			, Check(MoveTemp(InCheck))
			, Deadline(FPlatformTime::Seconds() + 10.0)
		{
		}

		virtual bool Update() override
		{
			const bool bTimedOut = FPlatformTime::Seconds() >= Deadline;
			if (!bTimedOut && !Result->bIsComplete)
			{
				return false;
			}
			Test->TestFalse(TEXT("The operation finishes within ten seconds"), bTimedOut);
			Check(*Result);
			Check.Reset();
			return true;
		}

	private:
		FAutomationTestBase* Test;
		TStrongObjectPtr<UAsyncFunctionResultVoid> Result;
		TFunction<void(UAsyncFunctionResultVoid&)> Check;
		double Deadline;
	};

	/** The per-user Sequencer settings the Level Sequence Editor reads, available whether or not a Sequencer is open. */
	USequencerSettings* GetLevelSequenceEditorSettings()
	{
		return USequencerSettingsContainer::GetOrCreate<USequencerSettings>(TEXT("LevelSequenceEditor"));
	}

	/** The focused sequence's local playhead in display-rate frames. */
	int32 GetLocalDisplayFrame(ISequencer& Sequencer)
	{
		return ConvertFrameTime(Sequencer.GetLocalTime().Time, Sequencer.GetFocusedTickResolution(), Sequencer.GetFocusedDisplayRate()).RoundToFrame().Value;
	}
} // namespace UE::LevelSequenceEditor::Tests

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLevelSequenceEditorNoSequencerErrorTests,
	"AI.Sequencer.LevelSequenceEditorTools.ScriptErrors.NoSequencer",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FLevelSequenceEditorNoSequencerErrorTests::RunTest(const FString& Parameters)
{
	using namespace UE::LevelSequenceEditor::Tests;
	ULevelSequenceEditorSubsystem* Subsystem = GetSubsystem();
	if (!TestNotNull(TEXT("Level sequence editor subsystem"), Subsystem))
	{
		return false;
	}
	ULevelSequenceEditorBlueprintLibrary::CloseLevelSequence();
	if (!TestFalse(TEXT("No Sequencer is open"), ULevelSequenceEditorBlueprintLibrary::GetCurrentSequencer().IsValid()))
	{
		return false;
	}

	auto CallWithoutArguments = [](UObject* Target, FName FunctionName)
	{
		FScriptCall Call(Target, FunctionName);
		return Call.CallAndCaptureErrors();
	};
	// Another editor, such as Motion Design, can still have a level sequence open in its own Sequencer, which the calls
	// that work on the active Sequencer then use. The scripting layer comes from the active Sequencer, so those calls
	// are checked only where that layer is null.
	if (Subsystem->GetScriptingLayer())
	{
		AddInfo(TEXT("Skipped the calls that work on the active Sequencer, since another editor has a level sequence open in Sequencer"));
	}
	else
	{
		TestTrue(TEXT("CopyBindingsToText rejects a closed Sequencer"),
			CallWithoutArguments(Subsystem, TEXT("CopyBindingsToText")).Contains(TEXT("No level sequence is open in Sequencer")));
		TestTrue(TEXT("CopyFoldersToText rejects a closed Sequencer"),
			CallWithoutArguments(Subsystem, TEXT("CopyFoldersToText")).Contains(TEXT("No level sequence is open in Sequencer")));
		TestTrue(TEXT("PasteBindingsFromText rejects a closed Sequencer"),
			CallWithoutArguments(Subsystem, TEXT("PasteBindingsFromText")).Contains(TEXT("No level sequence is open in Sequencer")));
		TestTrue(TEXT("SetLockCameraBindingToViewport rejects a closed Sequencer"),
			CallWithoutArguments(Subsystem, TEXT("SetLockCameraBindingToViewport")).Contains(TEXT("No level sequence is open in Sequencer")));
		TestTrue(TEXT("IsCameraBindingLockedToViewport rejects a closed Sequencer"),
			CallWithoutArguments(Subsystem, TEXT("IsCameraBindingLockedToViewport")).Contains(TEXT("No level sequence is open in Sequencer")));
		TestTrue(TEXT("Curve Editor tools reject a closed Sequencer"),
			CallWithoutArguments(Subsystem, TEXT("OpenCurveEditor")).Contains(TEXT("requires an active Sequencer")));
		TestTrue(TEXT("RefreshThumbnails rejects a closed Sequencer"),
			CallWithoutArguments(Subsystem, TEXT("RefreshThumbnails")).Contains(TEXT("No level sequence is open in Sequencer")));
	}
	TestTrue(TEXT("Outliner tools reject a closed Sequencer"),
		CallWithoutArguments(Subsystem, TEXT("GetOutlinerNodes")).Contains(TEXT("No Level Sequence is open in Sequencer")));
	TestTrue(TEXT("SortAllNodes rejects a closed Sequencer"),
		CallWithoutArguments(Subsystem, TEXT("SortAllNodes")).Contains(TEXT("No Level Sequence is open in Sequencer")));

	auto TestFailsWithoutSequencer = [this](const TCHAR* Name, UAsyncFunctionResultVoid* InResult)
	{
		const TStrongObjectPtr<UAsyncFunctionResultVoid> Result(InResult);
		TestTrue(FString::Printf(TEXT("%s fails immediately without a Sequencer"), Name),
			Result->bIsComplete && Result->Error.Contains(TEXT("No sequence is open in Sequencer")));
	};
	TestFailsWithoutSequencer(TEXT("RefreshCurrentLevelSequenceAsync"), Subsystem->RefreshCurrentLevelSequenceAsync());
	TestFailsWithoutSequencer(TEXT("PlayAsync"), Subsystem->PlayAsync());
	TestFailsWithoutSequencer(TEXT("PauseAsync"), Subsystem->PauseAsync());
	TestFailsWithoutSequencer(TEXT("ForceUpdateAsync"), Subsystem->ForceUpdateAsync());
	TestFailsWithoutSequencer(TEXT("SetLockCameraCutToViewportAsync"), Subsystem->SetLockCameraCutToViewportAsync(false));
	TestFailsWithoutSequencer(TEXT("FocusParentSequenceAsync"), Subsystem->FocusParentSequenceAsync());
	TestFailsWithoutSequencer(TEXT("SetPlayheadFrameAsync"), Subsystem->SetPlayheadFrameAsync(0));
	TestFailsWithoutSequencer(TEXT("PlayToFrameAsync"), Subsystem->PlayToFrameAsync(0, 1.0));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLevelSequenceEditorOpenSequenceErrorTests,
	"AI.Sequencer.LevelSequenceEditorTools.ScriptErrors.OpenSequence",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FLevelSequenceEditorOpenSequenceErrorTests::RunTest(const FString& Parameters)
{
	using namespace UE::LevelSequenceEditor::Tests;
	ULevelSequenceEditorSubsystem* Subsystem = GetSubsystem();
	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	if (!TestNotNull(TEXT("Level sequence editor subsystem"), Subsystem) || !TestNotNull(TEXT("Editor world"), World))
	{
		return false;
	}

	const FEditorWorldDirtyGuard DirtyGuard(World);
	AActor* BoundActor = World->SpawnActor<AActor>();
	ON_SCOPE_EXIT
	{
		if (BoundActor)
		{
			World->DestroyActor(BoundActor);
		}
	};
	if (!TestNotNull(TEXT("Bound actor"), BoundActor))
	{
		return false;
	}

	FOpenSequenceFixture Fixture;
	if (!TestTrue(TEXT("The fixture sequence is open in Sequencer"), Fixture.IsOpen()))
	{
		return false;
	}

	const TArray<FMovieSceneBindingProxy> Bindings = Subsystem->AddActors({ BoundActor });
	if (!TestEqual(TEXT("One binding is added for the bound actor"), Bindings.Num(), 1))
	{
		return false;
	}
	const FMovieSceneBindingProxy Binding = Bindings[0];

	auto ConvertBinding = [Subsystem](const FMovieSceneBindingProxy& ObjectBinding, FString& OutError)
	{
		FScriptCall Call(Subsystem, TEXT("ConvertToCustomBinding"));
		Call.Param<FMovieSceneBindingProxy>(TEXT("ObjectBinding")) = ObjectBinding;
		Call.Param<TSubclassOf<UMovieSceneCustomBinding>>(TEXT("BindingType")) = UMovieSceneReplaceableActorBinding::StaticClass();
		OutError = Call.CallAndCaptureErrors();
		return Call.Param<FMovieSceneBindingProxy>(TEXT("ReturnValue"));
	};
	FString FirstConversionError;
	const FMovieSceneBindingProxy Converted = ConvertBinding(Binding, FirstConversionError);
	TestTrue(TEXT("Converting a possessable to a replaceable binding succeeds"), FirstConversionError.IsEmpty() && Converted.BindingID.IsValid());
	if (Converted.BindingID.IsValid())
	{
		TestEqual(TEXT("The converted binding uses the requested type"),
			Subsystem->GetCustomBindingType(Converted).Get(), UMovieSceneReplaceableActorBinding::StaticClass());
		TestNotNull(TEXT("The converted binding is in the sequence"), Fixture.Sequence->GetMovieScene()->FindBinding(Converted.BindingID));

		FString SameTypeError;
		const FMovieSceneBindingProxy Unchanged = ConvertBinding(Converted, SameTypeError);
		TestTrue(TEXT("Converting a binding to the type it already uses raises an error"), SameTypeError.Contains(TEXT("cannot be converted")));
		TestFalse(TEXT("A rejected conversion returns no binding"), Unchanged.BindingID.IsValid());
		TestEqual(TEXT("A rejected conversion keeps the binding's type"),
			Subsystem->GetCustomBindingType(Converted).Get(), UMovieSceneReplaceableActorBinding::StaticClass());
		TestNotNull(TEXT("A rejected conversion keeps the binding"), Fixture.Sequence->GetMovieScene()->FindBinding(Converted.BindingID));
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLevelSequenceEditorBindingQueryTests,
	"AI.Sequencer.LevelSequenceEditorTools.ScriptErrors.BindingQueries",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FLevelSequenceEditorBindingQueryTests::RunTest(const FString& Parameters)
{
	using namespace UE::LevelSequenceEditor::Tests;
	ULevelSequenceEditorSubsystem* Subsystem = GetSubsystem();
	if (!TestNotNull(TEXT("Level sequence editor subsystem"), Subsystem))
	{
		return false;
	}
	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	if (!TestNotNull(TEXT("Editor world"), World))
	{
		return false;
	}
	const FEditorWorldDirtyGuard DirtyGuard(World);
	AActor* ChildActor = World->SpawnActor<AActor>();
	ON_SCOPE_EXIT
	{
		if (ChildActor)
		{
			World->DestroyActor(ChildActor);
		}
	};
	if (!TestNotNull(TEXT("Child actor"), ChildActor))
	{
		return false;
	}

	FOpenSequenceFixture Fixture;
	if (!TestTrue(TEXT("The fixture sequence is open in Sequencer"), Fixture.IsOpen()))
	{
		return false;
	}

	auto ResolveBinding = [Subsystem](const FMovieSceneBindingProxy& Binding, TArray<UObject*>& OutObjects)
	{
		FScriptCall Call(Subsystem, TEXT("GetBoundObjectsForBinding"));
		Call.Param<FMovieSceneBindingProxy>(TEXT("Binding")) = Binding;
		const FString Errors = Call.CallAndCaptureErrors();
		OutObjects = Call.Param<TArray<UObject*>>(TEXT("ReturnValue"));
		return Errors;
	};
	const FGuid ChildGuid = Fixture.Child->GetMovieScene()->AddPossessable(TEXT("ChildBinding"), AActor::StaticClass());
	Fixture.Child->BindPossessableObject(ChildGuid, *ChildActor, World);
	Fixture.Sequencer.Pin()->ForceEvaluate();
	TArray<UObject*> ChildObjects;
	TestTrue(TEXT("A binding of a sub-sequence that is not focused resolves without an error"),
		ResolveBinding(FMovieSceneBindingProxy(ChildGuid, Fixture.Child.Get()), ChildObjects).IsEmpty());
	TestTrue(TEXT("A binding of a sub-sequence that is not focused resolves to its bound actor"),
		ChildObjects.Num() == 1 && ChildObjects[0] == ChildActor);

	TArray<UObject*> MissingObjects;
	TestTrue(TEXT("A binding missing from its sequence is reported as missing"),
		ResolveBinding(FMovieSceneBindingProxy(FGuid::NewGuid(), Fixture.Child.Get()), MissingObjects).Contains(TEXT("does not exist in its level sequence")));
	TestTrue(TEXT("A missing binding resolves to nothing"), MissingObjects.IsEmpty());

	FScriptCall DiscardMissing(Subsystem, TEXT("DiscardPreAnimatedState"));
	DiscardMissing.Param<TArray<FMovieSceneBindingProxy>>(TEXT("Bindings")) = { FMovieSceneBindingProxy(FGuid::NewGuid(), Fixture.Child.Get()) };
	TestTrue(TEXT("DiscardPreAnimatedState names the binding missing from its sequence by index"),
		DiscardMissing.CallAndCaptureErrors().Contains(TEXT("The binding at index 0 does not exist in its level sequence")));

	FScriptCall DiscardUnowned(Subsystem, TEXT("DiscardPreAnimatedState"));
	DiscardUnowned.Param<TArray<FMovieSceneBindingProxy>>(TEXT("Bindings")) = { FMovieSceneBindingProxy(ChildGuid, Fixture.Child.Get()), FMovieSceneBindingProxy(FGuid::NewGuid(), nullptr) };
	TestTrue(TEXT("DiscardPreAnimatedState names the binding without a sequence by index"),
		DiscardUnowned.CallAndCaptureErrors().Contains(TEXT("A valid level sequence of the binding at index 1 is required")));

	const UMovieScene* RootMovieScene = Fixture.Sequence->GetMovieScene();
	const int32 BindingCount = RootMovieScene->GetBindings().Num();
	FScriptCall AddByName(Subsystem, TEXT("AddActorsByName"));
	AddByName.Param<TArray<FString>>(TEXT("ActorNames")) = { FGuid::NewGuid().ToString() };
	TestTrue(TEXT("AddActorsByName reports names that match no actor in the playback world"),
		AddByName.CallAndCaptureErrors().Contains(TEXT("No level actors match the supplied names")));
	TestEqual(TEXT("A failed AddActorsByName adds no binding"), RootMovieScene->GetBindings().Num(), BindingCount);

	const int32 TrackCount = RootMovieScene->GetTracks().Num();
	FScriptCall PasteTracks(Subsystem, TEXT("PasteTracksFromText"));
	PasteTracks.Param<FString>(TEXT("TextToImport")) = TEXT("not a Sequencer clipboard token");
	PasteTracks.Param<FMovieScenePasteTracksParams>(TEXT("PasteTracksParams")).Sequence = Fixture.Sequence.Get();
	const FString PasteError = PasteTracks.CallAndCaptureErrors();
	TestTrue(TEXT("A failed paste explains that nothing was pasted"), PasteError.Contains(TEXT("No tracks were pasted")));
	TestEqual(TEXT("A failed paste raises one error"), PasteTracks.GetErrorCount(), 1);
	TestEqual(TEXT("A failed paste adds no track"), RootMovieScene->GetTracks().Num(), TrackCount);

	FScriptCall PasteSections(Subsystem, TEXT("PasteSectionsFromText"));
	PasteSections.Param<FString>(TEXT("TextToImport")) = TEXT("not a Sequencer clipboard token");
	PasteSections.Param<FMovieScenePasteSectionsParams>(TEXT("PasteSectionsParams")).DecorationTargets.AddDefaulted_GetRef().Container =
		Fixture.Sequence->GetMovieScene();
	const FString SectionPasteError = PasteSections.CallAndCaptureErrors();
	TestFalse(TEXT("A movie scene is accepted as a decoration container of its own sequence"),
		SectionPasteError.Contains(TEXT("must belong to its level sequence")));
	TestTrue(TEXT("The paste into the movie scene container reaches the clipboard import"), SectionPasteError.Contains(TEXT("No sections were pasted")));
	TestEqual(TEXT("A failed paste into the movie scene container adds no track"), RootMovieScene->GetTracks().Num(), TrackCount);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLevelSequenceEditorDiscardPreAnimatedStateTests,
	"AI.Sequencer.LevelSequenceEditorTools.DiscardPreAnimatedState",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FLevelSequenceEditorDiscardPreAnimatedStateTests::RunTest(const FString& Parameters)
{
	using namespace UE::LevelSequenceEditor::Tests;

	ULevelSequenceEditorSubsystem* const Subsystem = GetSubsystem();
	if (!TestNotNull(TEXT("Level sequence editor subsystem"), Subsystem))
	{
		return false;
	}

	UWorld* const World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	if (!TestNotNull(TEXT("Editor world"), World))
	{
		return false;
	}
	const FEditorWorldDirtyGuard DirtyGuard(World);

	FFixtureOptions Options;
	Options.KeyedActorOwner = EKeyedActorOwner::Root;
	const FOpenSequenceFixture Fixture(Options);
	if (!TestTrue(TEXT("The fixture sequence is open in Sequencer"), Fixture.IsOpen()))
	{
		return false;
	}

	const TSharedPtr<ISequencer> Sequencer = Fixture.Sequencer.Pin();
	const UMovieScene* const RootMovieScene = Fixture.Sequence->GetMovieScene();
	if (!TestEqual(TEXT("The root sequence binds only the keyed actor"), RootMovieScene->GetBindings().Num(), 1))
	{
		return false;
	}
	const FMovieSceneBindingProxy KeyedBinding(RootMovieScene->GetBindings()[0].GetObjectGuid(), Fixture.Sequence.Get());

	// A binding of a sequence outside the open hierarchy exists in its own sequence and fails only when it is resolved
	const TStrongObjectPtr<ULevelSequence> Unrelated(NewObject<ULevelSequence>(GetTransientPackage()));
	Unrelated->Initialize();
	const FMovieSceneBindingProxy UnrelatedBinding(Unrelated->GetMovieScene()->AddPossessable(TEXT("Unrelated"), AActor::StaticClass()), Unrelated.Get());

	Sequencer->SetLocalTimeDirectly(FFrameTime(RootMovieScene->GetTickResolution().AsFrameNumber(2.0)));
	Sequencer->ForceEvaluate();
	if (!TestNearlyEqual(TEXT("The keyed actor is animated"), Fixture.GetKeyedActorX(), KeyedUnitsPerSecond * 2.0, 0.5))
	{
		return false;
	}

	FScriptCall Discard(Subsystem, TEXT("DiscardPreAnimatedState"));
	Discard.Param<TArray<FMovieSceneBindingProxy>>(TEXT("Bindings")) = { KeyedBinding, UnrelatedBinding };
	TestTrue(TEXT("A binding outside the open hierarchy is reported")
		, Discard.CallAndCaptureErrors().Contains(TEXT("Unable to locate Sequence for InBinding")));
	Sequencer->RestorePreAnimatedState();
	TestNearlyEqual(TEXT("A failed call keeps the earlier binding's pre-animated state, so restoring returns the actor")
		, Fixture.GetKeyedActorX(), 0.0, 0.5);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLevelSequenceEditorCreateSequenceTests,
	"AI.Sequencer.LevelSequenceEditorTools.ScriptErrors.CreateLevelSequence",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FLevelSequenceEditorCreateSequenceTests::RunTest(const FString& Parameters)
{
	using namespace UE::LevelSequenceEditor::Tests;
	const FString FolderPath = FString::Printf(TEXT("/Game/Automation/LevelSequenceEditorCreate/%s"), *FGuid::NewGuid().ToString());
	auto Create = [](const FString& PackagePath, const FString& AssetName, ULevelSequence*& OutSequence)
	{
		FScriptCall Call(GetLibrary(), TEXT("CreateLevelSequence"));
		Call.Param<FString>(TEXT("PackagePath")) = PackagePath;
		Call.Param<FString>(TEXT("AssetName")) = AssetName;
		const FString Errors = Call.CallAndCaptureErrors();
		OutSequence = Call.Param<ULevelSequence*>(TEXT("ReturnValue"));
		return Errors;
	};

	ULevelSequence* Created = nullptr;
	TestTrue(TEXT("A name that sanitization would change is refused"),
		Create(FolderPath, TEXT("Invalid Name"), Created).Contains(TEXT("sanitization")));
	TestNull(TEXT("A refused name creates no sequence"), Created);
	{
		const FScopedFolderDenial ReadOnlyFolder(IAssetTools::Get().GetWritableFolderPermissionList(), FolderPath);
		TestTrue(TEXT("A folder that is not writable is refused"),
			Create(FolderPath, TEXT("Denied"), Created).Contains(TEXT("is not writable")));
		TestNull(TEXT("A refused folder creates no sequence"), Created);
	}
	TestNull(TEXT("No asset is allocated for a refused folder"),
		FindObject<ULevelSequence>(nullptr, *(FolderPath + TEXT("/Denied.Denied"))));

	TestTrue(TEXT("An asset name containing a path separator is refused"),
		Create(FolderPath, TEXT("Sub/Shot"), Created).Contains(TEXT("is not a valid object name")));
	TestNull(TEXT("A refused object name creates no sequence"), Created);
	TestNull(TEXT("No package is allocated for a refused object name"), FindPackage(nullptr, *(FolderPath + TEXT("/Sub/Shot"))));

	TestTrue(TEXT("A path outside any mounted content root is refused"),
		Create(TEXT("NotAMountedRoot"), TEXT("Relative"), Created).Contains(TEXT("mounted content root")));
	TestNull(TEXT("A refused root creates no sequence"), Created);

	// A package that already holds an object of another name is still an existing asset location.
	TStrongObjectPtr<UPackage> ExistingPackage(CreatePackage(*(FolderPath + TEXT("/Occupied"))));
	TStrongObjectPtr<ULevelSequence> Occupant(NewObject<ULevelSequence>(ExistingPackage.Get(), TEXT("OtherName"), RF_Transient));
	TestTrue(TEXT("A package that already exists is refused"),
		Create(FolderPath, TEXT("Occupied"), Created).Contains(TEXT("already exists")));
	TestNull(TEXT("A refused existing package gets no new sequence"), Created);
	TestNull(TEXT("No second asset is added to the existing package"),
		FindObject<ULevelSequence>(ExistingPackage.Get(), TEXT("Occupied")));
	{
		const FScopedFolderDenial HiddenFolder(IAssetTools::Get().GetFolderPermissionList(), FolderPath);
		TestTrue(TEXT("A hidden folder is refused"),
			Create(FolderPath, TEXT("HiddenTarget"), Created).Contains(TEXT("is not writable")));
		TestNull(TEXT("A hidden folder gets no sequence"), Created);
		const FString OccupiedError = Create(FolderPath, TEXT("Occupied"), Created);
		TestTrue(TEXT("An existing package in a hidden folder gets the same refusal"), OccupiedError.Contains(TEXT("is not writable")));
		TestFalse(TEXT("A hidden folder does not reveal which packages exist"), OccupiedError.Contains(TEXT("already exists")));
	}
	TestNull(TEXT("No asset is allocated in a hidden folder"),
		FindObject<ULevelSequence>(nullptr, *(FolderPath + TEXT("/HiddenTarget.HiddenTarget"))));
	ExistingPackage->SetDirtyFlag(false);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLevelSequenceEditorHiddenSequenceTests,
	"AI.Sequencer.LevelSequenceEditorTools.ScriptErrors.HiddenSequence",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FLevelSequenceEditorHiddenSequenceTests::RunTest(const FString& Parameters)
{
	using namespace UE::LevelSequenceEditor::Tests;
	ULevelSequenceEditorSubsystem* Subsystem = GetSubsystem();
	if (!TestNotNull(TEXT("Level sequence editor subsystem"), Subsystem))
	{
		return false;
	}
	FOpenSequenceFixture Fixture;
	if (!TestTrue(TEXT("The fixture sequence is open in Sequencer"), Fixture.IsOpen()))
	{
		return false;
	}
	ULevelSequence* const RootSequence = Fixture.Sequence.Get();
	const TSharedPtr<ISequencer> Sequencer = Fixture.Sequencer.Pin();

	const FScopedFolderDenial HiddenFolder(IAssetTools::Get().GetFolderPermissionList(), Fixture.FolderPath);
	const TStrongObjectPtr<UAsyncFunctionResultVoid> Opened(Subsystem->OpenLevelSequenceAsync(Fixture.Child.Get()));
	TestTrue(TEXT("OpenLevelSequenceAsync refuses a hidden sequence"),
		Opened->bIsComplete && Opened->Error.Contains(TEXT("hidden or read-only")));
	TestEqual(TEXT("The refused open leaves the root sequence open"),
		ULevelSequenceEditorBlueprintLibrary::GetCurrentLevelSequence(), RootSequence);
	const TStrongObjectPtr<UAsyncFunctionResultVoid> Focused(Subsystem->FocusLevelSequenceAsync(Fixture.SubSection));
	TestTrue(TEXT("FocusLevelSequenceAsync refuses a hidden sub-sequence"),
		Focused->bIsComplete && Focused->Error.Contains(TEXT("hidden or read-only")));
	TestEqual(TEXT("Sequencer stays focused on the root sequence"),
		Sequencer->GetFocusedMovieSceneSequence(), static_cast<UMovieSceneSequence*>(RootSequence));

	FScriptCall Nodes(Subsystem, TEXT("GetOutlinerNodes"));
	TestTrue(TEXT("The outliner of a hidden root sequence is not listed"),
		Nodes.CallAndCaptureErrors().Contains(TEXT("hidden or read-only")));
	TestTrue(TEXT("No hidden outliner nodes are returned"),
		Nodes.Param<TArray<FLevelSequenceOutlinerNodeHandle>>(TEXT("ReturnValue")).IsEmpty());

	FScriptCall GetNetworkMask(Subsystem, TEXT("GetEmulatedNetworkMask"));
	TestTrue(TEXT("GetEmulatedNetworkMask refuses a hidden root sequence"),
		GetNetworkMask.CallAndCaptureErrors().Contains(TEXT("hidden or read-only")));

	FScriptCall SetNetworkMask(Subsystem, TEXT("SetEmulatedNetworkMask"));
	SetNetworkMask.Param<EMovieSceneServerClientMask>(TEXT("NetworkMask")) = EMovieSceneServerClientMask::Client;
	TestTrue(TEXT("SetEmulatedNetworkMask refuses a hidden root sequence"),
		SetNetworkMask.CallAndCaptureErrors().Contains(TEXT("hidden or read-only")));

	FScriptCall GetLimited(Subsystem, TEXT("IsViewportSelectionLimited"));
	TestTrue(TEXT("IsViewportSelectionLimited refuses a hidden root sequence"),
		GetLimited.CallAndCaptureErrors().Contains(TEXT("hidden or read-only")));

	FScriptCall SetLimited(Subsystem, TEXT("SetViewportSelectionLimited"));
	SetLimited.Param<bool>(TEXT("bLimited")) = true;
	TestTrue(TEXT("SetViewportSelectionLimited refuses a hidden root sequence"),
		SetLimited.CallAndCaptureErrors().Contains(TEXT("hidden or read-only")));

	FScriptCall Discard(Subsystem, TEXT("DiscardPreAnimatedState"));
	Discard.Param<TArray<FMovieSceneBindingProxy>>(TEXT("Bindings")) = { FMovieSceneBindingProxy(FGuid::NewGuid(), Fixture.Child.Get()) };
	TestTrue(TEXT("DiscardPreAnimatedState names the binding whose sequence is hidden by index"),
		Discard.CallAndCaptureErrors().Contains(TEXT("The level sequence of the binding at index 0 is hidden or read-only")));

	FScriptCall RefreshSections(Subsystem, TEXT("RefreshThumbnails"));
	RefreshSections.Param<TArray<UMovieSceneSection*>>(TEXT("Sections")) = { Fixture.SubSection };
	TestTrue(TEXT("RefreshThumbnails refuses a hidden root sequence"),
		RefreshSections.CallAndCaptureErrors().Contains(TEXT("hidden or read-only")));

	const FFrameTime TimeBefore = Sequencer->GetGlobalTime().Time;
	const TStrongObjectPtr<UAsyncFunctionResultVoid> Played(Subsystem->PlayAsync());
	TestTrue(TEXT("PlayAsync refuses to drive a hidden sequence"), Played->bIsComplete && Played->Error.Contains(TEXT("hidden or read-only")));
	TestFalse(TEXT("A refused PlayAsync does not start playback"), ULevelSequenceEditorBlueprintLibrary::IsPlaying());
	const TStrongObjectPtr<UAsyncFunctionResultVoid> Moved(Subsystem->SetPlayheadFrameAsync(10));
	TestTrue(TEXT("SetPlayheadFrameAsync refuses to drive a hidden sequence"), Moved->bIsComplete && Moved->Error.Contains(TEXT("hidden or read-only")));
	const TStrongObjectPtr<UAsyncFunctionResultVoid> PlayedTo(Subsystem->PlayToFrameAsync(10, 1.0));
	TestTrue(TEXT("PlayToFrameAsync refuses to drive a hidden sequence"), PlayedTo->bIsComplete && PlayedTo->Error.Contains(TEXT("hidden or read-only")));
	TestEqual(TEXT("Refused playback tools leave the playhead in place"), Sequencer->GetGlobalTime().Time, TimeBefore);

	// A hidden sequence that is also read-only reports only that it is hidden.
	UMovieScene* const MovieScene = RootSequence->GetMovieScene();
	MovieScene->SetReadOnly(true);
	FScriptCall AddByName(Subsystem, TEXT("AddActorsByName"));
	AddByName.Param<TArray<FString>>(TEXT("ActorNames")) = { TEXT("Unused") };
	const FString HiddenWriteError = AddByName.CallAndCaptureErrors();
	MovieScene->SetReadOnly(false);
	TestTrue(TEXT("A write to a hidden read-only sequence reports the hidden state"), HiddenWriteError.Contains(TEXT("hidden or read-only in this editor")));
	TestFalse(TEXT("A write to a hidden read-only sequence does not reveal its read-only flag"), HiddenWriteError.Contains(TEXT("sequence is read-only")));

	// A sequence embedded in a hidden asset is governed by that asset.
	const TStrongObjectPtr<ULevelSequence> Embedded(NewObject<ULevelSequence>(RootSequence, TEXT("Embedded")));
	Embedded->Initialize();
	const TStrongObjectPtr<UAsyncFunctionResultVoid> OpenedEmbedded(Subsystem->OpenLevelSequenceAsync(Embedded.Get()));
	TestTrue(TEXT("OpenLevelSequenceAsync refuses a sequence embedded in a hidden asset"),
		OpenedEmbedded->bIsComplete && OpenedEmbedded->Error.Contains(TEXT("hidden or read-only")));
	TestEqual(TEXT("The refused embedded open leaves the root sequence open"),
		ULevelSequenceEditorBlueprintLibrary::GetCurrentLevelSequence(), RootSequence);

	TStrongObjectPtr<ULevelSequence> Unlisted(NewObject<ULevelSequence>(Fixture.Package.Get(), TEXT("Unlisted"), RF_Transactional));
	Unlisted->Initialize();
	TestFalse(TEXT("The unlisted sequence is not an asset"), Unlisted->IsAsset());
	const TStrongObjectPtr<UAsyncFunctionResultVoid> OpenedUnlisted(Subsystem->OpenLevelSequenceAsync(Unlisted.Get()));
	TestTrue(TEXT("OpenLevelSequenceAsync refuses a non-asset sequence in a hidden package"),
		OpenedUnlisted->bIsComplete && OpenedUnlisted->Error.Contains(TEXT("hidden or read-only")));
	TestEqual(TEXT("The refused unlisted open leaves the root sequence open"),
		ULevelSequenceEditorBlueprintLibrary::GetCurrentLevelSequence(), RootSequence);

	// The root sequence's access check runs before the binding's own checks, so the hidden folder refuses the lock, the
	// unlock and the query, the first two before the binding's missing actor could
	const FMovieSceneBindingProxy HiddenCamera(MovieScene->AddPossessable(TEXT("HiddenCamera"), ACameraActor::StaticClass()), RootSequence);

	FScriptCall LockHiddenCamera(Subsystem, TEXT("SetLockCameraBindingToViewport"));
	LockHiddenCamera.Param<FMovieSceneBindingProxy>(TEXT("Binding")) = HiddenCamera;
	LockHiddenCamera.Param<bool>(TEXT("bLock")) = true;
	TestTrue(TEXT("SetLockCameraBindingToViewport refuses a hidden root sequence"),
		LockHiddenCamera.CallAndCaptureErrors().Contains(TEXT("root level sequence is hidden or read-only")));
	TestEqual(TEXT("SetLockCameraBindingToViewport raises only the hidden root sequence's error"), LockHiddenCamera.GetErrorCount(), 1);

	FScriptCall UnlockHiddenCamera(Subsystem, TEXT("SetLockCameraBindingToViewport"));
	UnlockHiddenCamera.Param<FMovieSceneBindingProxy>(TEXT("Binding")) = HiddenCamera;
	UnlockHiddenCamera.Param<bool>(TEXT("bLock")) = false;
	TestTrue(TEXT("SetLockCameraBindingToViewport refuses to unlock in a hidden root sequence"),
		UnlockHiddenCamera.CallAndCaptureErrors().Contains(TEXT("root level sequence is hidden or read-only")));
	TestEqual(TEXT("SetLockCameraBindingToViewport raises only the hidden root sequence's error when it unlocks"), UnlockHiddenCamera.GetErrorCount(), 1);

	FScriptCall QueryHiddenCamera(Subsystem, TEXT("IsCameraBindingLockedToViewport"));
	QueryHiddenCamera.Param<FMovieSceneBindingProxy>(TEXT("Binding")) = HiddenCamera;
	TestTrue(TEXT("IsCameraBindingLockedToViewport refuses a hidden root sequence"),
		QueryHiddenCamera.CallAndCaptureErrors().Contains(TEXT("root level sequence is hidden or read-only")));
	TestEqual(TEXT("IsCameraBindingLockedToViewport raises only the hidden root sequence's error"), QueryHiddenCamera.GetErrorCount(), 1);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLevelSequenceEditorNetworkEmulationSubSequenceTests,
	"AI.Sequencer.LevelSequenceEditorTools.NetworkEmulation.ExcludesSubSequence",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FLevelSequenceEditorNetworkEmulationSubSequenceTests::RunTest(const FString& Parameters)
{
	using namespace UE::LevelSequenceEditor::Tests;
	ULevelSequenceEditorSubsystem* const Subsystem = GetSubsystem();
	if (!TestNotNull(TEXT("Level sequence editor subsystem"), Subsystem))
	{
		return false;
	}

	FFixtureOptions Options;
	Options.KeyedActorOwner = EKeyedActorOwner::Child;
	const FOpenSequenceFixture Fixture(Options);
	if (!TestTrue(TEXT("The fixture sequence is open in Sequencer"), Fixture.IsOpen()))
	{
		return false;
	}
	const TSharedPtr<ISequencer> Sequencer = Fixture.Sequencer.Pin();
	const FResetEmulatedNetworkMaskOnExit ResetMaskOnExit;

	// The keyed actor moves linearly from X=0 at 0s to X=1200 at 4s, so 1 second in reads a quarter of that.
	Fixture.SubSection->SetNetworkMask(EMovieSceneServerClientMask::Server);
	const FFrameRate TickResolution = Fixture.Sequence->GetMovieScene()->GetTickResolution();
	Sequencer->SetLocalTimeDirectly(FFrameTime(TickResolution.AsFrameNumber(1.0)));

	Subsystem->SetEmulatedNetworkMask(EMovieSceneServerClientMask::Server);
	Sequencer->ForceEvaluate();
	TestEqual(TEXT("Emulating Server evaluates the Server-only sub-sequence"), Fixture.GetKeyedActorX(), KeyedUnitsPerSecond * 1.0);

	Subsystem->SetEmulatedNetworkMask(EMovieSceneServerClientMask::Client);
	Sequencer->ForceEvaluate();
	TestEqual(TEXT("Emulating Client excludes the Server-only sub-sequence"), Fixture.GetKeyedActorX(), 0.0);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLevelSequenceEditorNetworkEmulationAsyncTests,
	"AI.Sequencer.LevelSequenceEditorTools.NetworkEmulation.Async",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FLevelSequenceEditorNetworkEmulationAsyncTests::RunTest(const FString& Parameters)
{
	using namespace UE::LevelSequenceEditor::Tests;
	ULevelSequenceEditorSubsystem* Subsystem = GetSubsystem();
	if (!TestNotNull(TEXT("Level sequence editor subsystem"), Subsystem))
	{
		return false;
	}

	TSharedRef<FOpenSequenceFixture> Fixture = MakeShared<FOpenSequenceFixture>();
	if (!TestTrue(TEXT("The fixture sequence is open in Sequencer"), Fixture->IsOpen()))
	{
		return false;
	}

	const TStrongObjectPtr<UAsyncFunctionResultVoid> NoneResult(Subsystem->SetEmulatedNetworkMaskAsync(EMovieSceneServerClientMask::None));
	TestTrue(TEXT("SetEmulatedNetworkMaskAsync fails immediately on None"),
		NoneResult->bIsComplete && NoneResult->Error.Contains(TEXT("cannot set the emulation mask to None")));

	UAsyncFunctionResultVoid* Result = Subsystem->SetEmulatedNetworkMaskAsync(EMovieSceneServerClientMask::Server);
	FAutomationTestFramework::Get().EnqueueLatentCommand(MakeShared<FCheckAsyncResult>(this, Result,
		[this, Fixture, Subsystem](UAsyncFunctionResultVoid& Completed)
		{
			TestTrue(TEXT("SetEmulatedNetworkMaskAsync succeeds"), Completed.Error.IsEmpty());
			TestTrue(TEXT("SetEmulatedNetworkMaskAsync sets Server"), Subsystem->GetEmulatedNetworkMask() == EMovieSceneServerClientMask::Server);
			Subsystem->SetEmulatedNetworkMask(EMovieSceneServerClientMask::All);
		}));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLevelSequenceEditorReadOnlySequenceTests,
	"AI.Sequencer.LevelSequenceEditorTools.ScriptErrors.ReadOnlySequence",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FLevelSequenceEditorReadOnlySequenceTests::RunTest(const FString& Parameters)
{
	using namespace UE::LevelSequenceEditor::Tests;
	ULevelSequenceEditorSubsystem* Subsystem = GetSubsystem();
	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	if (!TestNotNull(TEXT("Level sequence editor subsystem"), Subsystem) || !TestNotNull(TEXT("Editor world"), World))
	{
		return false;
	}
	const FEditorWorldDirtyGuard DirtyGuard(World);
	AActor* Actor = World->SpawnActor<AActor>();
	ON_SCOPE_EXIT
	{
		if (Actor)
		{
			World->DestroyActor(Actor);
		}
	};
	FOpenSequenceFixture Fixture;
	if (!TestNotNull(TEXT("Actor"), Actor) || !TestTrue(TEXT("The fixture sequence is open in Sequencer"), Fixture.IsOpen()))
	{
		return false;
	}

	UMovieScene* MovieScene = Fixture.Sequence->GetMovieScene();
	const int32 BindingCount = static_cast<const UMovieScene*>(MovieScene)->GetBindings().Num();
	MovieScene->SetReadOnly(true);
	FScriptCall AddActors(Subsystem, TEXT("AddActors"));
	AddActors.Param<TArray<AActor*>>(TEXT("Actors")) = { Actor };
	const FString AddError = AddActors.CallAndCaptureErrors();
	FScriptCall CreateCamera(Subsystem, TEXT("CreateCameraBinding"));
	CreateCamera.Param<bool>(TEXT("bSpawnable")) = false;
	const FString CameraError = CreateCamera.CallAndCaptureErrors();
	FScriptCall AddSpawnable(Subsystem, TEXT("AddSpawnableFromClass"));
	AddSpawnable.Param<UMovieSceneSequence*>(TEXT("Sequence")) = Fixture.Sequence.Get();
	AddSpawnable.Param<UClass*>(TEXT("ClassToSpawn")) = ACameraActor::StaticClass();
	const FString SpawnableError = AddSpawnable.CallAndCaptureErrors();
	FScriptCall SortAll(Subsystem, TEXT("SortAllNodes"));
	const FString SortAllError = SortAll.CallAndCaptureErrors();
	FScriptCall SortByStartTime(Subsystem, TEXT("SortNodesByStartTime"));
	const FString SortByStartTimeError = SortByStartTime.CallAndCaptureErrors();
	FScriptCall Reorder(Subsystem, TEXT("ReorderNodes"));
	const FString ReorderError = Reorder.CallAndCaptureErrors();
	MovieScene->SetReadOnly(false);
	TestTrue(TEXT("AddSpawnableFromClass refuses a read-only sequence"), SpawnableError.Contains(TEXT("read-only")));
	TestFalse(TEXT("A refused AddSpawnableFromClass returns no binding"), AddSpawnable.Param<FMovieSceneBindingProxy>(TEXT("ReturnValue")).BindingID.IsValid());

	TestTrue(TEXT("AddActors refuses a read-only sequence"), AddError.Contains(TEXT("read-only")));
	TestTrue(TEXT("A refused AddActors returns no binding"), AddActors.Param<TArray<FMovieSceneBindingProxy>>(TEXT("ReturnValue")).IsEmpty());
	TestTrue(TEXT("CreateCameraBinding refuses a read-only sequence"), CameraError.Contains(TEXT("read-only")));
	TestFalse(TEXT("A refused CreateCameraBinding returns no binding"), CreateCamera.Param<FMovieSceneBindingProxy>(TEXT("ReturnValue")).BindingID.IsValid());
	TestEqual(TEXT("Refused binding writes add no binding"), static_cast<const UMovieScene*>(MovieScene)->GetBindings().Num(), BindingCount);

	TestTrue(TEXT("SortAllNodes refuses a read-only sequence"), SortAllError.Contains(TEXT("read-only")));
	TestTrue(TEXT("SortNodesByStartTime refuses a read-only sequence"), SortByStartTimeError.Contains(TEXT("read-only")));
	TestTrue(TEXT("ReorderNodes refuses a read-only sequence"), ReorderError.Contains(TEXT("read-only")));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLevelSequenceEditorForeignSubSectionTests,
	"AI.Sequencer.LevelSequenceEditorTools.ScriptErrors.ForeignSubSection",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FLevelSequenceEditorForeignSubSectionTests::RunTest(const FString& Parameters)
{
	using namespace UE::LevelSequenceEditor::Tests;
	ULevelSequenceEditorSubsystem* Subsystem = GetSubsystem();
	if (!TestNotNull(TEXT("Level sequence editor subsystem"), Subsystem))
	{
		return false;
	}
	FOpenSequenceFixture Fixture;
	if (!TestTrue(TEXT("The fixture sequence is open in Sequencer"), Fixture.IsOpen()))
	{
		return false;
	}

	// A sub-section of a sequence that is not open in Sequencer cannot be focused.
	TStrongObjectPtr<ULevelSequence> Unrelated(NewObject<ULevelSequence>(GetTransientPackage(), NAME_None, RF_Transient));
	Unrelated->Initialize();
	TStrongObjectPtr<ULevelSequence> UnrelatedChild(NewObject<ULevelSequence>(GetTransientPackage(), NAME_None, RF_Transient));
	UnrelatedChild->Initialize();
	UMovieSceneSubTrack* UnrelatedTrack = Unrelated->GetMovieScene()->AddTrack<UMovieSceneSubTrack>();
	UMovieSceneSubSection* UnrelatedSection = UnrelatedTrack
		? UnrelatedTrack->AddSequence(UnrelatedChild.Get(), FFrameNumber(0), Unrelated->GetMovieScene()->GetTickResolution().AsFrameNumber(1.0).Value)
		: nullptr;
	if (!TestNotNull(TEXT("Unrelated sub-section"), UnrelatedSection))
	{
		return false;
	}
	const TStrongObjectPtr<UAsyncFunctionResultVoid> Focused(Subsystem->FocusLevelSequenceAsync(UnrelatedSection));
	TestTrue(TEXT("FocusLevelSequenceAsync refuses a sub-section outside the open hierarchy"),
		Focused->bIsComplete && Focused->Error.Contains(TEXT("not part of the sequence hierarchy")));
	TestEqual(TEXT("A refused focus leaves the root sequence focused"),
		Fixture.Sequencer.Pin()->GetFocusedMovieSceneSequence(), static_cast<UMovieSceneSequence*>(Fixture.Sequence.Get()));
	return true;
}

namespace UE::LevelSequenceEditor::Tests
{
	struct FFocusChangeState
	{
		TUniquePtr<FOpenSequenceFixture> Fixture;
		TStrongObjectPtr<UAsyncFunctionResultVoid> Playhead;
		TStrongObjectPtr<UAsyncFunctionResultVoid> Playback;
		double Deadline = FPlatformTime::Seconds() + 10.0;
	};

	class FCheckFocusChange final : public IAutomationLatentCommand
	{
	public:
		FCheckFocusChange(FAutomationTestBase* InTest, TSharedRef<FFocusChangeState> InState)
			: Test(InTest), State(MoveTemp(InState))
		{
		}

		virtual bool Update() override
		{
			const bool bTimedOut = FPlatformTime::Seconds() >= State->Deadline;
			if (!bTimedOut && (!State->Playhead->bIsComplete || !State->Playback->bIsComplete))
			{
				return false;
			}
			Test->TestFalse(TEXT("Both operations finish within ten seconds"), bTimedOut);
			Test->TestTrue(TEXT("SetPlayheadFrameAsync fails when focus changes before the playhead moves"),
				State->Playhead->Error.Contains(TEXT("focused sequence changed before the playhead could move")));
			Test->TestTrue(TEXT("PlayToFrameAsync fails when focus changes before playback completes"),
				State->Playback->Error.Contains(TEXT("focused sequence changed before playback completed")));
			Test->TestFalse(TEXT("PlayToFrameAsync pauses playback when it fails"), ULevelSequenceEditorBlueprintLibrary::IsPlaying());
			State->Fixture.Reset();
			return true;
		}

	private:
		FAutomationTestBase* Test;
		TSharedRef<FFocusChangeState> State;
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLevelSequenceEditorAsyncFocusChangeTests,
	"AI.Sequencer.LevelSequenceEditorTools.ScriptErrors.AsyncFocusChange",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FLevelSequenceEditorAsyncFocusChangeTests::RunTest(const FString& Parameters)
{
	using namespace UE::LevelSequenceEditor::Tests;
	ULevelSequenceEditorSubsystem* Subsystem = GetSubsystem();
	if (!TestNotNull(TEXT("Level sequence editor subsystem"), Subsystem))
	{
		return false;
	}

	TSharedRef<FFocusChangeState> State = MakeShared<FFocusChangeState>();
	State->Fixture = MakeUnique<FOpenSequenceFixture>();
	if (!TestTrue(TEXT("The fixture sequence is open in Sequencer"), State->Fixture->IsOpen()))
	{
		return false;
	}

	State->Playhead.Reset(Subsystem->SetPlayheadFrameAsync(10));
	State->Playback.Reset(Subsystem->PlayToFrameAsync(60, 10.0));
	TestFalse(TEXT("SetPlayheadFrameAsync waits for a world tick"), State->Playhead->bIsComplete);
	TestFalse(TEXT("PlayToFrameAsync waits for a world tick"), State->Playback->bIsComplete);

	{
		const TSharedPtr<ISequencer> Sequencer = State->Fixture->Sequencer.Pin();
		Sequencer->FocusSequenceInstance(*State->Fixture->SubSection);
		TestEqual(TEXT("Sequencer focuses the sub-sequence"),
			Sequencer->GetFocusedMovieSceneSequence(), static_cast<UMovieSceneSequence*>(State->Fixture->Child.Get()));
	}

	FAutomationTestFramework::Get().EnqueueLatentCommand(MakeShared<FCheckFocusChange>(this, State));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLevelSequenceEditorPlayToFocusedFrameTests,
	"AI.Sequencer.LevelSequenceEditorTools.PlayToFrame.FocusedSubSequence",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FLevelSequenceEditorPlayToFocusedFrameTests::RunTest(const FString& Parameters)
{
	using namespace UE::LevelSequenceEditor::Tests;
	ULevelSequenceEditorSubsystem* Subsystem = GetSubsystem();
	if (!TestNotNull(TEXT("Level sequence editor subsystem"), Subsystem))
	{
		return false;
	}

	FFixtureOptions Options;
	Options.SubSectionStartSeconds = 1.0;
	Options.ChildTickResolution = FFrameRate(60000, 1);
	Options.KeyedActorOwner = EKeyedActorOwner::Child;
	TSharedRef<FOpenSequenceFixture> Fixture = MakeShared<FOpenSequenceFixture>(Options);
	const TSharedPtr<ISequencer> Sequencer = Fixture->Sequencer.Pin();
	if (!TestTrue(TEXT("The fixture sequence is open in Sequencer"), Fixture->IsOpen()))
	{
		return false;
	}
	Sequencer->FocusSequenceInstance(*Fixture->SubSection);
	if (!TestEqual(TEXT("Sequencer focuses the offset sub-sequence"),
		Sequencer->GetFocusedMovieSceneSequence(), static_cast<UMovieSceneSequence*>(Fixture->Child.Get())))
	{
		return false;
	}
	Sequencer->SetLocalTimeDirectly(FFrameTime(0));

	// Local frame 10 at 30 fps is a third of a second into the sub-sequence, where the keys put the actor at X=100.
	const int32 TargetFrame = 10;
	const double ExpectedX = KeyedUnitsPerSecond * TargetFrame / 30.0;
	UAsyncFunctionResultVoid* Result = Subsystem->PlayToFrameAsync(TargetFrame, 10.0);
	FAutomationTestFramework::Get().EnqueueLatentCommand(MakeShared<FCheckAsyncResult>(this, Result,
		[this, Fixture, TargetFrame, ExpectedX](UAsyncFunctionResultVoid& Completed)
		{
			const TSharedPtr<ISequencer> PinnedSequencer = Fixture->Sequencer.Pin();
			TestTrue(TEXT("Playing to a local frame of an offset sub-sequence succeeds"), Completed.Error.IsEmpty());
			TestFalse(TEXT("Playback is stopped"), ULevelSequenceEditorBlueprintLibrary::IsPlaying());
			if (TestTrue(TEXT("Sequencer is still open"), PinnedSequencer.IsValid()))
			{
				TestEqual(TEXT("Playback stops at the requested local frame"), GetLocalDisplayFrame(*PinnedSequencer), TargetFrame);
			}
			TestNearlyEqual(TEXT("The actor is posed as keyed at the requested local frame"), Fixture->GetKeyedActorX(), ExpectedX, 0.5);
		}));
	return true;
}

namespace UE::LevelSequenceEditor::Tests
{
	/** One way a PlayToFrameAsync call toward a distant frame is cut short. */
	struct FPlayToAbortScenario
	{
		FString Name;
		double TimeoutSeconds = 10.0;
		bool bLoop = false;
		TFunction<void(UAsyncFunctionResultVoid&, FOpenSequenceFixture&)> Interrupt;
		FString ExpectedError;
	};

	/**
	 * Runs one scenario at a time, since opening a fixture closes any other level sequence: starts the playback,
	 * interrupts it, then checks that the result reports the reason and that playback is left paused.
	 */
	class FRunPlayToAbortScenario final : public IAutomationLatentCommand
	{
	public:
		FRunPlayToAbortScenario(FAutomationTestBase* InTest, FPlayToAbortScenario InScenario)
			: Test(InTest)
			, Scenario(MoveTemp(InScenario))
		{
		}

		virtual bool Update() override
		{
			if (!Fixture)
			{
				return Start();
			}
			const bool bTimedOut = FPlatformTime::Seconds() >= Deadline;
			if (!bTimedOut && !Result->bIsComplete)
			{
				return false;
			}
			Test->TestFalse(*FString::Printf(TEXT("The %s case finishes within ten seconds"), *Scenario.Name), bTimedOut);
			Test->TestTrue(*FString::Printf(TEXT("The %s case reports why it failed"), *Scenario.Name), Result->Error.Contains(Scenario.ExpectedError));
			Test->TestFalse(*FString::Printf(TEXT("The %s case leaves playback paused"), *Scenario.Name), ULevelSequenceEditorBlueprintLibrary::IsPlaying());
			if (const TSharedPtr<ISequencer> Sequencer = Fixture->Sequencer.Pin())
			{
				// The paused pose must match the keyed motion at the time playback stopped.
				const double StoppedSeconds = Sequencer->GetLocalTime().AsSeconds();
				Test->TestNearlyEqual(*FString::Printf(TEXT("The %s case leaves the actor posed at the paused time"), *Scenario.Name),
					Fixture->GetKeyedActorX(), KeyedUnitsPerSecond * StoppedSeconds, 1.0);
				Test->TestTrue(*FString::Printf(TEXT("The %s case stops before the requested frame"), *Scenario.Name),
					GetLocalDisplayFrame(*Sequencer) < TargetFrame);
			}
			GetLevelSequenceEditorSettings()->SetLoopMode(PreviousLoopMode);
			Fixture.Reset();
			return true;
		}

	private:
		bool Start()
		{
			FFixtureOptions Options;
			Options.KeyedActorOwner = EKeyedActorOwner::Root;
			Fixture = MakeUnique<FOpenSequenceFixture>(Options);
			if (!Test->TestTrue(*FString::Printf(TEXT("The fixture sequence is open for the %s case"), *Scenario.Name), Fixture->IsOpen()))
			{
				Fixture.Reset();
				return true;
			}
			PreviousLoopMode = GetLevelSequenceEditorSettings()->GetLoopMode();
			GetLevelSequenceEditorSettings()->SetLoopMode(Scenario.bLoop ? ESequencerLoopMode::SLM_Loop : ESequencerLoopMode::SLM_NoLoop);
			// The fixture plays four seconds at 30 fps; in loop mode the range wraps before this frame, so only the deadline ends the wait.
			TargetFrame = Scenario.bLoop ? 1000 : 100;
			Result.Reset(GetSubsystem()->PlayToFrameAsync(TargetFrame, Scenario.TimeoutSeconds));
			Test->TestFalse(*FString::Printf(TEXT("The %s case is still waiting"), *Scenario.Name), Result->bIsComplete);
			Scenario.Interrupt(*Result, *Fixture);
			Deadline = FPlatformTime::Seconds() + 10.0;
			return false;
		}

		FAutomationTestBase* Test;
		FPlayToAbortScenario Scenario;
		TUniquePtr<FOpenSequenceFixture> Fixture;
		TStrongObjectPtr<UAsyncFunctionResultVoid> Result;
		ESequencerLoopMode PreviousLoopMode = ESequencerLoopMode::SLM_NoLoop;
		int32 TargetFrame = 0;
		double Deadline = 0.0;
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLevelSequenceEditorPlayToAbortTests,
	"AI.Sequencer.LevelSequenceEditorTools.PlayToFrame.Aborts",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FLevelSequenceEditorPlayToAbortTests::RunTest(const FString& Parameters)
{
	using namespace UE::LevelSequenceEditor::Tests;
	if (!TestNotNull(TEXT("Level sequence editor subsystem"), GetSubsystem()))
	{
		return false;
	}

	TArray<FPlayToAbortScenario> Scenarios;
	{
		FPlayToAbortScenario& Canceled = Scenarios.AddDefaulted_GetRef();
		Canceled.Name = TEXT("canceled tool call");
		Canceled.ExpectedError = TEXT("canceled");
		Canceled.Interrupt = [](UAsyncFunctionResultVoid& Result, FOpenSequenceFixture&)
		{
			UE::AsyncFunctionResult::FCancellationSource Source = MakeShared<UE::Tasks::FCancellationToken>();
			UE::AsyncFunctionResult::FAsyncFunctionResultContext Context;
			Context.CancellationToken = Source;
			Result.SetToolCallContext(MoveTemp(Context));
			Source->Cancel();
		};
	}
	{
		FPlayToAbortScenario& Looping = Scenarios.AddDefaulted_GetRef();
		Looping.Name = TEXT("deadline in loop mode");
		Looping.TimeoutSeconds = 0.25;
		Looping.bLoop = true;
		Looping.ExpectedError = TEXT("before the timeout");
		Looping.Interrupt = [](UAsyncFunctionResultVoid&, FOpenSequenceFixture&) {};
	}
	{
		FPlayToAbortScenario& Stopped = Scenarios.AddDefaulted_GetRef();
		Stopped.Name = TEXT("playback stopped elsewhere");
		Stopped.ExpectedError = TEXT("Playback stopped at frame");
		Stopped.Interrupt = [](UAsyncFunctionResultVoid&, FOpenSequenceFixture& Fixture)
		{
			Fixture.Sequencer.Pin()->Pause();
		};
	}
	{
		FPlayToAbortScenario& Closed = Scenarios.AddDefaulted_GetRef();
		Closed.Name = TEXT("Sequencer closed");
		Closed.ExpectedError = TEXT("focused sequence changed");
		Closed.Interrupt = [](UAsyncFunctionResultVoid&, FOpenSequenceFixture& Fixture)
		{
			ULevelSequenceEditorBlueprintLibrary::CloseLevelSequence();
			Fixture.bOpened = false;
		};
	}
	for (FPlayToAbortScenario& Scenario : Scenarios)
	{
		FAutomationTestFramework::Get().EnqueueLatentCommand(MakeShared<FRunPlayToAbortScenario>(this, MoveTemp(Scenario)));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLevelSequenceEditorSetPlayheadRootTimeTests,
	"AI.Sequencer.LevelSequenceEditorTools.SetPlayheadFrame.RootTime",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FLevelSequenceEditorSetPlayheadRootTimeTests::RunTest(const FString& Parameters)
{
	using namespace UE::LevelSequenceEditor::Tests;
	ULevelSequenceEditorSubsystem* Subsystem = GetSubsystem();
	if (!TestNotNull(TEXT("Level sequence editor subsystem"), Subsystem))
	{
		return false;
	}

	// The playhead frame is root time even while an offset sub-sequence with its own tick resolution is focused.
	FFixtureOptions Options;
	Options.SubSectionStartSeconds = 1.0;
	Options.ChildTickResolution = FFrameRate(60000, 1);
	Options.KeyedActorOwner = EKeyedActorOwner::Child;
	TSharedRef<FOpenSequenceFixture> Fixture = MakeShared<FOpenSequenceFixture>(Options);
	const TSharedPtr<ISequencer> Sequencer = Fixture->Sequencer.Pin();
	if (!TestTrue(TEXT("The fixture sequence is open in Sequencer"), Fixture->IsOpen()))
	{
		return false;
	}
	Sequencer->FocusSequenceInstance(*Fixture->SubSection);

	// Root frame 45 at 30 fps is 1.5 seconds, half a second into the sub-sequence.
	const int32 RootFrame = 45;
	const int32 ExpectedLocalFrame = 15;
	const double ExpectedX = KeyedUnitsPerSecond * 0.5;
	UAsyncFunctionResultVoid* Result = Subsystem->SetPlayheadFrameAsync(RootFrame);
	FAutomationTestFramework::Get().EnqueueLatentCommand(MakeShared<FCheckAsyncResult>(this, Result,
		[this, Fixture, RootFrame, ExpectedLocalFrame, ExpectedX](UAsyncFunctionResultVoid& Completed)
		{
			TestTrue(TEXT("Moving the playhead while a sub-sequence is focused succeeds"), Completed.Error.IsEmpty());
			const TSharedPtr<ISequencer> PinnedSequencer = Fixture->Sequencer.Pin();
			if (TestTrue(TEXT("Sequencer is still open"), PinnedSequencer.IsValid()))
			{
				const FQualifiedFrameTime GlobalTime = PinnedSequencer->GetGlobalTime();
				TestEqual(TEXT("The global playhead is at the requested root frame"),
					ConvertFrameTime(GlobalTime.Time, GlobalTime.Rate, PinnedSequencer->GetRootDisplayRate()).RoundToFrame().Value, RootFrame);
				TestEqual(TEXT("The focused sub-sequence is at the matching local frame"), GetLocalDisplayFrame(*PinnedSequencer), ExpectedLocalFrame);
			}
			TestNearlyEqual(TEXT("The actor is posed as keyed at that time"), Fixture->GetKeyedActorX(), ExpectedX, 0.5);
		}));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLevelSequenceEditorFocusHiddenParentTests,
	"AI.Sequencer.LevelSequenceEditorTools.ScriptErrors.FocusHiddenParent",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FLevelSequenceEditorFocusHiddenParentTests::RunTest(const FString& Parameters)
{
	using namespace UE::LevelSequenceEditor::Tests;
	ULevelSequenceEditorSubsystem* Subsystem = GetSubsystem();
	if (!TestNotNull(TEXT("Level sequence editor subsystem"), Subsystem))
	{
		return false;
	}

	// Root and leaf sequences live in a visible folder; the intermediate sequence between them lives in a hidden one.
	const FString Root = FString::Printf(TEXT("/Game/Automation/LevelSequenceEditorFocusParent/%s"), *FGuid::NewGuid().ToString());
	const FString VisibleFolder = Root + TEXT("/Visible");
	const FString HiddenFolder = Root + TEXT("/Hidden");
	auto MakeSequence = [](const FString& Folder, const TCHAR* Name, TStrongObjectPtr<UPackage>& OutPackage)
	{
		OutPackage.Reset(CreatePackage(*(Folder / Name)));
		ULevelSequence* NewSequence = NewObject<ULevelSequence>(OutPackage.Get(), Name, RF_Public | RF_Standalone | RF_Transactional);
		NewSequence->Initialize();
		NewSequence->GetMovieScene()->SetPlaybackRange(FFrameNumber(0), NewSequence->GetMovieScene()->GetTickResolution().AsFrameNumber(4.0).Value);
		return TStrongObjectPtr<ULevelSequence>(NewSequence);
	};
	TStrongObjectPtr<UPackage> RootPackage, MiddlePackage, LeafPackage;
	TStrongObjectPtr<ULevelSequence> RootSequence = MakeSequence(VisibleFolder, TEXT("Root"), RootPackage);
	TStrongObjectPtr<ULevelSequence> MiddleSequence = MakeSequence(HiddenFolder, TEXT("Middle"), MiddlePackage);
	TStrongObjectPtr<ULevelSequence> LeafSequence = MakeSequence(VisibleFolder, TEXT("Leaf"), LeafPackage);
	auto AddSubSection = [](ULevelSequence& Parent, ULevelSequence& Child)
	{
		UMovieScene* MovieScene = Parent.GetMovieScene();
		UMovieSceneSubTrack* Track = MovieScene->AddTrack<UMovieSceneSubTrack>();
		return Track ? Track->AddSequence(&Child, FFrameNumber(0), MovieScene->GetTickResolution().AsFrameNumber(4.0).Value) : nullptr;
	};
	UMovieSceneSubSection* MiddleSection = AddSubSection(*RootSequence, *MiddleSequence);
	UMovieSceneSubSection* LeafSection = AddSubSection(*MiddleSequence, *LeafSequence);
	ON_SCOPE_EXIT
	{
		ULevelSequenceEditorBlueprintLibrary::CloseLevelSequence();
		for (const TStrongObjectPtr<ULevelSequence>& Sequence : { RootSequence, MiddleSequence, LeafSequence })
		{
			Sequence->ClearFlags(RF_Public | RF_Standalone);
			Sequence->GetOutermost()->SetDirtyFlag(false);
		}
	};
	if (!TestNotNull(TEXT("Middle sub-section"), MiddleSection) || !TestNotNull(TEXT("Leaf sub-section"), LeafSection)
		|| !TestTrue(TEXT("The root sequence opens"), ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(RootSequence.Get())))
	{
		return false;
	}
	const TSharedPtr<ISequencer> Sequencer = ULevelSequenceEditorBlueprintLibrary::GetCurrentSequencer();
	if (!TestTrue(TEXT("Sequencer is open"), Sequencer.IsValid()))
	{
		return false;
	}
	Sequencer->FocusSequenceInstance(*MiddleSection);
	Sequencer->FocusSequenceInstance(*LeafSection);
	if (!TestEqual(TEXT("Sequencer focuses the leaf sequence"),
		Sequencer->GetFocusedMovieSceneSequence(), static_cast<UMovieSceneSequence*>(LeafSequence.Get())))
	{
		return false;
	}

	const FScopedFolderDenial Hidden(IAssetTools::Get().GetFolderPermissionList(), HiddenFolder);
	const TStrongObjectPtr<UAsyncFunctionResultVoid> Result(Subsystem->FocusParentSequenceAsync());
	TestTrue(TEXT("FocusParentSequenceAsync refuses to focus a hidden parent"),
		Result->bIsComplete && Result->Error.Contains(TEXT("hidden or read-only")));
	TestEqual(TEXT("A refused focus leaves the leaf sequence focused"),
		Sequencer->GetFocusedMovieSceneSequence(), static_cast<UMovieSceneSequence*>(LeafSequence.Get()));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLevelSequenceEditorBindingEditTests,
	"AI.Sequencer.LevelSequenceEditorTools.BindingEdits",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FLevelSequenceEditorBindingEditTests::RunTest(const FString& Parameters)
{
	using namespace UE::LevelSequenceEditor::Tests;
	ULevelSequenceEditorSubsystem* Subsystem = GetSubsystem();
	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	if (!TestNotNull(TEXT("Level sequence editor subsystem"), Subsystem) || !TestNotNull(TEXT("Editor world"), World))
	{
		return false;
	}

	const FEditorWorldDirtyGuard DirtyGuard(World);
	AActor* First = World->SpawnActor<AActor>();
	AActor* Second = World->SpawnActor<AActor>();
	ON_SCOPE_EXIT
	{
		for (AActor* Actor : { First, Second })
		{
			if (Actor)
			{
				World->DestroyActor(Actor);
			}
		}
	};
	if (!TestNotNull(TEXT("First actor"), First) || !TestNotNull(TEXT("Second actor"), Second))
	{
		return false;
	}

	FOpenSequenceFixture Fixture;
	const TSharedPtr<ISequencer> Sequencer = Fixture.Sequencer.Pin();
	if (!TestTrue(TEXT("The fixture sequence is open in Sequencer"), Fixture.IsOpen()))
	{
		return false;
	}
	const TArray<FMovieSceneBindingProxy> Bindings = Subsystem->AddActors({ First });
	if (!TestEqual(TEXT("One binding is added"), Bindings.Num(), 1))
	{
		return false;
	}
	const FMovieSceneBindingProxy Binding = Bindings[0];

	auto GetBoundActors = [&Sequencer, &Binding]()
	{
		Sequencer->ForceEvaluate();
		TSet<const UObject*> BoundObjects;
		for (const TWeakObjectPtr<>& BoundObject : Sequencer->FindObjectsInCurrentSequence(Binding.BindingID))
		{
			BoundObjects.Add(BoundObject.Get());
		}
		return BoundObjects;
	};
	auto HasExactly = [](const TSet<const UObject*>& Actual, const TSet<const UObject*>& Expected)
	{
		return Actual.Num() == Expected.Num() && Actual.Includes(Expected);
	};

	Subsystem->AddActorsToBinding({ Second }, Binding);
	TestTrue(TEXT("AddActorsToBinding binds both actors"), HasExactly(GetBoundActors(), { First, Second }));
	Subsystem->RemoveActorsFromBinding({ First }, Binding);
	TestTrue(TEXT("RemoveActorsFromBinding unbinds only the given actor"), HasExactly(GetBoundActors(), { Second }));
	Subsystem->ReplaceBindingWithActors({ First }, Binding);
	TestTrue(TEXT("ReplaceBindingWithActors swaps the bound actors"), HasExactly(GetBoundActors(), { First }));

	UMovieScene* MovieScene = Fixture.Sequence->GetMovieScene();
	MovieScene->SetReadOnly(true);
	{
		FScriptCall AddToReadOnly(Subsystem, TEXT("AddActorsToBinding"));
		AddToReadOnly.Param<TArray<AActor*>>(TEXT("Actors")) = { Second };
		AddToReadOnly.Param<FMovieSceneBindingProxy>(TEXT("ObjectBinding")) = Binding;
		TestTrue(TEXT("Binding edits refuse a read-only sequence"), AddToReadOnly.CallAndCaptureErrors().Contains(TEXT("read-only")));
	}
	MovieScene->SetReadOnly(false);
	TestTrue(TEXT("A refused edit leaves the binding unchanged"), HasExactly(GetBoundActors(), { First }));

	// The edit would land in the binding's own sequence, so a binding of another sequence is refused.
	const FGuid ForeignGuid = Fixture.Child->GetMovieScene()->AddPossessable(TEXT("ForeignBinding"), AActor::StaticClass());
	{
		FScriptCall AddToForeign(Subsystem, TEXT("AddActorsToBinding"));
		AddToForeign.Param<TArray<AActor*>>(TEXT("Actors")) = { Second };
		AddToForeign.Param<FMovieSceneBindingProxy>(TEXT("ObjectBinding")) = FMovieSceneBindingProxy(ForeignGuid, Fixture.Child.Get());
		TestTrue(TEXT("Binding edits refuse a binding of another sequence"),
			AddToForeign.CallAndCaptureErrors().Contains(TEXT("must be a possessable in the focused level sequence")));
		TestEqual(TEXT("A refused edit binds nothing in the other sequence"),
			Fixture.Child->GetBindingReferences()->GetReferences(ForeignGuid).Num(), 0);
	}
	const FMovieSceneBindingProxy Spawnable = Subsystem->CreateCameraBinding(true);
	if (TestTrue(TEXT("Spawnable camera binding created"), Spawnable.BindingID.IsValid()))
	{
		FScriptCall AddToSpawnable(Subsystem, TEXT("AddActorsToBinding"));
		AddToSpawnable.Param<TArray<AActor*>>(TEXT("Actors")) = { Second };
		AddToSpawnable.Param<FMovieSceneBindingProxy>(TEXT("ObjectBinding")) = Spawnable;
		TestTrue(TEXT("Actor edits refuse a binding that is not a possessable"),
			AddToSpawnable.CallAndCaptureErrors().Contains(TEXT("possessable binding")));
		TestTrue(TEXT("The spawnable binding stays a spawnable"),
			Subsystem->GetCustomBindingType(Spawnable).Get() == UMovieSceneSpawnableActorBinding::StaticClass());
		Sequencer->ForceEvaluate();
		TestFalse(TEXT("A refused edit does not bind the actor to the spawnable"),
			Sequencer->FindObjectsInCurrentSequence(Spawnable.BindingID).ContainsByPredicate(
				[Second](const TWeakObjectPtr<>& Object) { return Object.Get() == Second; }));
	}

	Subsystem->RemoveAllBindings(Binding);
	TestTrue(TEXT("RemoveAllBindings unbinds every actor"), GetBoundActors().IsEmpty());
	TestNotNull(TEXT("RemoveAllBindings keeps the binding"), MovieScene->FindBinding(Binding.BindingID));
	return true;
}

namespace UE::LevelSequenceEditor::Tests
{

/**
 * The camera binding lock test's actors, which the test's latent commands share. Destroying it destroys the actors, so
 * a run that stops early still cleans up.
 */
struct FCameraBindingLockState
{
	// Not copyable, since destroying a copy would destroy the test's actors
	UE_NONCOPYABLE(FCameraBindingLockState)
	FCameraBindingLockState() = default;

	~FCameraBindingLockState()
	{
		if (UWorld* const World = WeakWorld.Get())
		{
			for (AActor* const Actor : { static_cast<AActor*>(WeakCamera.Get()), WeakPlain.Get() })
			{
				if (Actor)
				{
					World->DestroyActor(Actor);
				}
			}
		}
	}

	TWeakObjectPtr<UWorld> WeakWorld;
	TWeakObjectPtr<ACameraActor> WeakCamera;
	TWeakObjectPtr<AActor> WeakPlain;
	double Deadline = 0.0;
};

/**
 * Whether a viewport lock on the actor finds it, which needs the engine to have filled in the actor's row in the
 * editor's data storage
 */
static bool IsTestActorLockResolved(AActor* const InActor)
{
	if (!InActor)
	{
		return false;
	}

	const FLevelViewportActorLock ActorLock(InActor);
	return ActorLock.HasValidLockedElement() && ActorLock.GetLockedActor() == InActor;
}

/**
 * Holds the camera binding lock test's round trip, which a latent command runs once a viewport lock finds the test's
 * actors or five seconds pass
 */
class FCameraBindingLockTestBase : public FAutomationTestBase
{
public:
	FCameraBindingLockTestBase(const FString& InName, const bool bInComplexTask)
		: FAutomationTestBase(InName, bInComplexTask)
	{
	}

protected:
	void RunLockRoundTrip(const FCameraBindingLockState& InState);
};

}

IMPLEMENT_CUSTOM_SIMPLE_AUTOMATION_TEST(FLevelSequenceEditorCameraBindingLockTests, UE::LevelSequenceEditor::Tests::FCameraBindingLockTestBase,
	"AI.Sequencer.LevelSequenceEditorTools.CameraBindingLock",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FLevelSequenceEditorCameraBindingLockTests::RunTest(const FString& Parameters)
{
	using namespace UE::LevelSequenceEditor::Tests;
	if (!TestNotNull(TEXT("Editor"), GEditor))
	{
		return false;
	}
	UWorld* const World = GEditor->GetEditorWorldContext().World();
	if (!TestNotNull(TEXT("Editor world"), World))
	{
		return false;
	}

	// The test's actors live in the editor world, which a Sequencer bound to a Play In Editor or Simulate world does
	// not resolve
	if (GEditor->PlayWorld)
	{
		AddInfo(TEXT("Skipped, Play In Editor or Simulate is running"));
		return true;
	}

	// Spawned transient into the persistent level, so neither a package of their own on a map that keeps actors in
	// separate packages nor the level's package is dirtied by them. Replacing a viewport's pilot commits a move the
	// user made while piloting, which is a change to keep, so the test leaves the level package's dirty flag alone.
	const TSharedRef<FCameraBindingLockState> State = MakeShared<FCameraBindingLockState>();
	State->WeakWorld = World;
	FActorSpawnParameters SpawnParameters;
	SpawnParameters.OverrideLevel = World->PersistentLevel;
	SpawnParameters.ObjectFlags |= RF_Transient;
	ACameraActor* const Camera = World->SpawnActor<ACameraActor>(SpawnParameters);
	AActor* const Plain = World->SpawnActor<AActor>(SpawnParameters);
	State->WeakCamera = Camera;
	State->WeakPlain = Plain;
	if (!TestNotNull(TEXT("Camera actor"), Camera) || !TestNotNull(TEXT("Plain actor"), Plain))
	{
		return false;
	}

	// A viewport lock reads its actor from the actor's row in the editor's data storage, which the engine fills in only
	// when it next ticks, so the round trip waits for both actors' rows, for at most five seconds
	State->Deadline = FPlatformTime::Seconds() + 5.0;
	FAutomationTestFramework& Framework = FAutomationTestFramework::Get();
	Framework.EnqueueLatentCommand(MakeShared<FFunctionLatentCommand>([State]()
	{
		return FPlatformTime::Seconds() >= State->Deadline
			|| (IsTestActorLockResolved(State->WeakCamera.Get()) && IsTestActorLockResolved(State->WeakPlain.Get()));
	}));
	Framework.EnqueueLatentCommand(MakeShared<FFunctionLatentCommand>([this, State]()
	{
		RunLockRoundTrip(*State);
		return true;
	}));
	return true;
}

void UE::LevelSequenceEditor::Tests::FCameraBindingLockTestBase::RunLockRoundTrip(const FCameraBindingLockState& InState)
{
	// Play In Editor or Simulate can start in a tick the wait lets through
	if (GEditor->PlayWorld)
	{
		AddInfo(TEXT("Skipped, Play In Editor or Simulate started before the round trip"));
		return;
	}

	ULevelSequenceEditorSubsystem* const Subsystem = GetSubsystem();
	UWorld* const World = InState.WeakWorld.Get();
	ACameraActor* const Camera = InState.WeakCamera.Get();
	AActor* const Plain = InState.WeakPlain.Get();
	if (!TestNotNull(TEXT("Level sequence editor subsystem"), Subsystem) || !TestNotNull(TEXT("Editor world"), World)
		|| !TestNotNull(TEXT("Camera actor"), Camera) || !TestNotNull(TEXT("Plain actor"), Plain))
	{
		return;
	}
	if (!TestTrue(TEXT("A viewport lock finds the test's actors within five seconds"), IsTestActorLockResolved(Camera) && IsTestActorLockResolved(Plain)))
	{
		return;
	}

	// Adding a camera actor pilots the current editing viewport to it, replacing any actor lock the user had, and
	// locking moves and can retype a viewport, so each level viewport's own locks, their history where it has one, and
	// its view are recorded once the fixture's sequence is open and restored on exit
	struct FSavedViewportLock
	{
		FLevelEditorViewportClient* ViewportClient;
		FLevelViewportActorLock ActorLock;
		FLevelViewportActorLock PreviousActorLock;
		FLevelViewportActorLock CinematicActorLock;
		FLevelViewportActorLock PreviousCinematicActorLock;
		bool bLockedCameraView;
		ELevelViewportType ViewportType;
		FViewportCameraTransform ViewTransformPerspective;
		FViewportCameraTransform ViewTransformOrthographic;
		float ViewFOV;
		float AspectRatio;
		TOptional<FViewportCameraTransform> PrePilotCameraTransform;
	};
	TArray<FSavedViewportLock> SavedViewportLocks;
	const TArray<FLevelEditorViewportClient*>& LevelViewportClients = GEditor->GetLevelViewportClients();
	// Every viewport lock on the test's actors is cleared before the round trip and before they are destroyed, so where
	// the restore relocks a viewport to a saved pilot it locks from no lock. That caches the current view as the one an
	// eject returns to only where the viewport then reports a perspective view, which its type decides once its view is
	// updated, as the restore does first, unless a Camera Cut lock still holding it shows it a camera, so such a
	// viewport gets its saved pre-pilot view cached again where it had one, and otherwise caches the view the test
	// leaves it with, as where its pilot was set while it showed an orthographic view. An actor preview viewport, which
	// has no view mode, is left alone, as the lock and unlock leave it.
	const auto ReleaseTestActorsFromViewports = [&LevelViewportClients, Camera, Plain]()
	{
		for (FLevelEditorViewportClient* const LevelVC : LevelViewportClients)
		{
			if (LevelVC && LevelVC->GetViewMode() != VMI_Unknown)
			{
				const AActor* const LockedActor = LevelVC->GetActorLock().GetLockedActor();
				if (LockedActor == Camera || LockedActor == Plain)
				{
					LevelVC->SetActorLock(nullptr);
				}
				const AActor* const CinematicActor = LevelVC->GetCinematicActorLock().GetLockedActor();
				if (CinematicActor == Camera || CinematicActor == Plain)
				{
					LevelVC->SetCinematicActorLock(nullptr);
				}
			}
		}
	};
	ON_SCOPE_EXIT
	{
		ReleaseTestActorsFromViewports();
		for (const FSavedViewportLock& Saved : SavedViewportLocks)
		{
			if (LevelViewportClients.Contains(Saved.ViewportClient))
			{
				FLevelEditorViewportClient* const ViewportClient = Saved.ViewportClient;
				ViewportClient->bLockedCameraView = Saved.bLockedCameraView;
				// The stored type, since GetViewportType reports a piloted camera's projection instead
				if (ViewportClient->ViewportType != Saved.ViewportType)
				{
					ViewportClient->SetViewportType(Saved.ViewportType);
				}

				// Only a lock change records the lock it replaces, so locking the saved previous pilot first and then
				// the saved pilot puts the history back too
				const FTypedElementHandle SavedActorElement = Saved.ActorLock.GetLockedElement();
				const FTypedElementHandle SavedPreviousActorElement = Saved.PreviousActorLock.GetLockedElement();
				const bool bRestorePreviousActorLock = Saved.PreviousActorLock.HasValidLockedElement() && ViewportClient->GetPreviousActorLock().GetLockedElement() != SavedPreviousActorElement;
				if (bRestorePreviousActorLock || ViewportClient->GetActorLock().GetLockedElement() != SavedActorElement)
				{
					// Until its view updates, a viewport goes on reporting the projection of the last camera a pilot
					// gave it, as after Pilot Camera
					ViewportClient->UpdateViewForLockedActor();

					// Locking a perspective viewport from no lock caches the current view as the one an eject returns
					// to, so the camera starts at the saved pre-pilot view
					if (Saved.ActorLock.HasValidLockedElement() && Saved.PrePilotCameraTransform.IsSet())
					{
						ViewportClient->SetViewLocation(Saved.PrePilotCameraTransform->GetLocation());
						ViewportClient->SetViewRotation(Saved.PrePilotCameraTransform->GetRotation());
					}

					if (bRestorePreviousActorLock)
					{
						ViewportClient->SetActorLock(Saved.PreviousActorLock);

						// Locking the same pilot again records nothing, so unlocking in between makes it the previous
						// one
						if (SavedPreviousActorElement == SavedActorElement)
						{
							ViewportClient->SetActorLock(nullptr);
						}
					}
					ViewportClient->SetActorLock(Saved.ActorLock);
				}

				// A Camera Cut lock of a Sequencer still open once the fixture opened, and its history, go back the
				// same way while their cameras exist, since the test's own evaluations release them
				const bool bRestorePreviousCinematicActorLock = Saved.PreviousCinematicActorLock.HasValidLockedElement() && ViewportClient->GetPreviousCinematicActorLock().GetLockedElement() != Saved.PreviousCinematicActorLock.GetLockedElement();
				const bool bRestoreCinematicActorLock = Saved.CinematicActorLock.HasValidLockedElement() && ViewportClient->GetCinematicActorLock().GetLockedElement() != Saved.CinematicActorLock.GetLockedElement();
				if (bRestorePreviousCinematicActorLock || bRestoreCinematicActorLock)
				{
					if (bRestorePreviousCinematicActorLock)
					{
						ViewportClient->SetCinematicActorLock(Saved.PreviousCinematicActorLock);
					}
					ViewportClient->SetCinematicActorLock(Saved.CinematicActorLock);
				}

				// The view follows the locks the viewport now has, as its next tick would make it, since a viewport
				// that is not on screen does not tick
				ViewportClient->UpdateViewForLockedActor();
			}
		}

		// Both views go back, since locking can switch a viewport to perspective and move that view while the
		// orthographic one waits. They go back once every viewport has its type, since with linked orthographic
		// viewports on, switching the current editing viewport to orthographic moves the other orthographic viewports
		// to its view.
		for (const FSavedViewportLock& Saved : SavedViewportLocks)
		{
			if (LevelViewportClients.Contains(Saved.ViewportClient))
			{
				FLevelEditorViewportClient* const ViewportClient = Saved.ViewportClient;
				ViewportClient->ViewTransformPerspective = Saved.ViewTransformPerspective;
				ViewportClient->ViewTransformOrthographic = Saved.ViewTransformOrthographic;
				ViewportClient->ViewFOV = Saved.ViewFOV;
				ViewportClient->AspectRatio = Saved.AspectRatio;
				ViewportClient->Invalidate();
			}
		}
	};

	const FOpenSequenceFixture Fixture;
	// Recorded only now, since opening the fixture's sequence closes any other level sequence editor, whose Camera Cut
	// track then lets go of its viewports and puts their views back when the user's setting asks for it
	for (FLevelEditorViewportClient* const LevelVC : LevelViewportClients)
	{
		if (LevelVC)
		{
			SavedViewportLocks.Add({ LevelVC, LevelVC->GetActorLock(), LevelVC->GetPreviousActorLock(), LevelVC->GetCinematicActorLock(), LevelVC->GetPreviousCinematicActorLock(), LevelVC->bLockedCameraView,
				LevelVC->ViewportType, LevelVC->ViewTransformPerspective, LevelVC->ViewTransformOrthographic, LevelVC->ViewFOV, LevelVC->AspectRatio,
				LevelVC->GetCachedPrePilotCameraTransform() });
		}
	}
	const TSharedPtr<ISequencer> Sequencer = Fixture.Sequencer.Pin();
	if (!TestTrue(TEXT("The fixture sequence is open in Sequencer"), Fixture.IsOpen()))
	{
		return;
	}
	ULevelSequence* const RootSequence = Fixture.Sequence.Get();
	UMovieScene* const RootMovieScene = RootSequence->GetMovieScene();
	// A Camera Cut lock gives a viewport its camera's field of view, so a field of view unlike the user's shows below
	// whether a released viewport gets the user's back where the user's setting puts views back. It is set before the
	// camera is added, since the Level Sequence Editor's default tracks for a camera actor include a field of view
	// track, keyed when the camera is added and applied by the evaluations that follow.
	const float CameraFieldOfView = 31.0f;
	UCameraComponent* const CameraComponent = Camera->GetCameraComponent();
	if (CameraComponent)
	{
		CameraComponent->SetFieldOfView(CameraFieldOfView);
	}
	const TArray<FMovieSceneBindingProxy> CameraBindings = Subsystem->AddActors({ Camera });
	const TArray<FMovieSceneBindingProxy> PlainBindings = Subsystem->AddActors({ Plain });
	if (!TestEqual(TEXT("One camera binding is added"), CameraBindings.Num(), 1) || !TestEqual(TEXT("One plain binding is added"), PlainBindings.Num(), 1))
	{
		return;
	}
	const FMovieSceneBindingProxy CameraBinding = CameraBindings[0];
	Sequencer->ForceEvaluate();

	const auto Lock = [Subsystem](const FMovieSceneBindingProxy& Binding, const bool bLock)
	{
		FScriptCall Call(Subsystem, TEXT("SetLockCameraBindingToViewport"));
		Call.Param<FMovieSceneBindingProxy>(TEXT("Binding")) = Binding;
		Call.Param<bool>(TEXT("bLock")) = bLock;
		return Call.CallAndCaptureErrors();
	};
	// A level viewport's own lock on the actor, even where a cinematic lock hides it. An actor preview viewport, which
	// has no view mode, does not count, as the lock and its query leave it alone.
	const auto IsAnyViewportPilotOn = [&LevelViewportClients](const AActor* const Actor)
	{
		return LevelViewportClients.ContainsByPredicate([Actor](const FLevelEditorViewportClient* const LevelVC)
		{
			return LevelVC && LevelVC->GetViewMode() != VMI_Unknown && LevelVC->GetActorLock().GetLockedActor() == Actor;
		});
	};
	const auto IsAnyViewportLockedTo = [&LevelViewportClients](const AActor* const Actor)
	{
		for (const FLevelEditorViewportClient* const LevelVC : LevelViewportClients)
		{
			if (LevelVC && LevelVC->GetViewMode() != VMI_Unknown && LevelVC->IsActorLocked(Actor))
			{
				return true;
			}
		}
		return false;
	};

	TestTrue(TEXT("A binding without a camera component is refused"), Lock(PlainBindings[0], true).Contains(TEXT("must have a camera component")));
	TestFalse(TEXT("A refused lock leaves the plain actor free"), IsAnyViewportPilotOn(Plain));
	TestTrue(TEXT("Unlocking a binding without a camera component raises nothing, since the camera lock button can pilot its first bound actor"), Lock(PlainBindings[0], false).IsEmpty());
	const FMovieSceneBindingProxy UnboundBinding(RootMovieScene->AddPossessable(TEXT("UnboundCamera"), ACameraActor::StaticClass()), RootSequence);
	const FString UnboundErrors = Lock(UnboundBinding, true);
	TestTrue(TEXT("A binding with no bound actor is refused"), UnboundErrors.Contains(TEXT("resolve to an actor")) && !UnboundErrors.Contains(TEXT("camera component")));
	TestTrue(TEXT("Unlocking a binding with no bound actor is refused"), Lock(UnboundBinding, false).Contains(TEXT("resolve to an actor")));
	{
		FScriptCall Query(Subsystem, TEXT("IsCameraBindingLockedToViewport"));
		Query.Param<FMovieSceneBindingProxy>(TEXT("Binding")) = UnboundBinding;
		TestTrue(TEXT("The query raises nothing for a binding with no bound actor"), Query.CallAndCaptureErrors().IsEmpty());
		TestFalse(TEXT("The query reports a binding with no bound actor as unlocked"), Query.Param<bool>(TEXT("ReturnValue")));
	}
	ULevelSequence* const Child = Fixture.Child.Get();
	const FGuid ForeignGuid = Child->GetMovieScene()->AddPossessable(TEXT("ForeignCamera"), ACameraActor::StaticClass());
	const FMovieSceneBindingProxy ForeignBinding(ForeignGuid, Child);
	TestTrue(TEXT("A binding of another sequence is refused"), Lock(ForeignBinding, true).Contains(TEXT("must belong to the focused level sequence")));
	TestTrue(TEXT("Unlocking a binding of another sequence is refused"), Lock(ForeignBinding, false).Contains(TEXT("must belong to the focused level sequence")));
	{
		FScriptCall Query(Subsystem, TEXT("IsCameraBindingLockedToViewport"));
		Query.Param<FMovieSceneBindingProxy>(TEXT("Binding")) = ForeignBinding;
		TestTrue(TEXT("The query refuses a binding of another sequence"), Query.CallAndCaptureErrors().Contains(TEXT("must belong to the focused level sequence")));
	}
	if (TestNotNull(TEXT("The fixture has a sub-section"), Fixture.SubSection))
	{
		// With the root sequence visible, a focused sub-sequence hidden by name still refuses the bindings that belong
		// to it
		Sequencer->FocusSequenceInstance(*Fixture.SubSection);
		IAssetTools& AssetTools = IAssetTools::Get();
		const TSharedRef<FNamePermissionList>& AssetPermissions = AssetTools.GetAssetPermissionList();
		const FName DenialOwner(*FGuid::NewGuid().ToString());
		AssetPermissions->AddDenyListItem(DenialOwner, Child->GetPackage()->GetFName());
		TestFalse(TEXT("The denial hides the sub-sequence"),
			AssetTools.IsAssetVisible(FAssetData(Child, FAssetData::ECreationFlags::SkipAssetRegistryTagsGathering)));
		TestTrue(TEXT("The denial leaves the root sequence visible"),
			AssetTools.IsAssetVisible(FAssetData(RootSequence, FAssetData::ECreationFlags::SkipAssetRegistryTagsGathering)));
		TestTrue(TEXT("SetLockCameraBindingToViewport refuses a binding of a hidden focused sub-sequence"),
			Lock(ForeignBinding, true).Contains(TEXT("focused level sequence is hidden or read-only")));
		TestTrue(TEXT("SetLockCameraBindingToViewport refuses to unlock a binding of a hidden focused sub-sequence"),
			Lock(ForeignBinding, false).Contains(TEXT("focused level sequence is hidden or read-only")));
		FScriptCall Query(Subsystem, TEXT("IsCameraBindingLockedToViewport"));
		Query.Param<FMovieSceneBindingProxy>(TEXT("Binding")) = ForeignBinding;
		TestTrue(TEXT("IsCameraBindingLockedToViewport refuses a binding of a hidden focused sub-sequence"),
			Query.CallAndCaptureErrors().Contains(TEXT("focused level sequence is hidden or read-only")));
		AssetPermissions->UnregisterOwner(DenialOwner);
		Sequencer->PopToSequenceInstance(MovieSceneSequenceID::Root);
	}
	if (CameraComponent)
	{
		CameraComponent->SetActive(false);
		TestTrue(TEXT("Locking to an inactive camera component is refused"), Lock(CameraBinding, true).Contains(TEXT("must be active")));
		CameraComponent->SetActive(true);
	}

	// Lock and unlock reach only the level editor's own viewports, and the lock goes to one that shows the camera's
	// world where there is one, so the other-viewport check below locks only those
	TArray<FLevelEditorViewportClient*> LevelEditorViewportClients;
	if (FLevelEditorModule* const LevelEditorModule = FModuleManager::GetModulePtr<FLevelEditorModule>(TEXT("LevelEditor")))
	{
		if (const TSharedPtr<ILevelEditor> LevelEditor = LevelEditorModule->GetFirstLevelEditor())
		{
			for (const TSharedPtr<SLevelViewport>& LevelViewport : LevelEditor->GetViewports())
			{
				if (LevelViewport.IsValid())
				{
					LevelEditorViewportClients.Add(&LevelViewport->GetLevelViewportClient());
				}
			}
		}
	}
	if (LevelEditorViewportClients.IsEmpty())
	{
		TestTrue(TEXT("Locking raises without a level editor viewport"), Lock(CameraBinding, true).Contains(TEXT("No level editor viewport")));
		TestTrue(TEXT("Unlocking raises nothing without a level editor viewport"), Lock(CameraBinding, false).IsEmpty());
		AddInfo(TEXT("Skipped the lock round trip, the level editor has no viewport"));
		return;
	}

	// Piloting a viewport to an actor spawned in the same engine tick, whose row in the editor's data storage the
	// engine fills in only when it next ticks, saves the view Eject from Item Pilot goes back to, as piloting any other
	// actor does. The viewport is picked by its stored type among those no cinematic lock holds, and its pilot is
	// released and its view updated first, since a viewport reports the projection of the camera a cinematic lock shows
	// it, and that of a camera it pilots while its camera view is on, as one the added binding piloted to the test
	// camera does, or last piloted until its view next updates.
	if (FLevelEditorViewportClient* const* const PerspectiveViewportClient = LevelEditorViewportClients.FindByPredicate([World](const FLevelEditorViewportClient* const LevelVC)
		{
			return LevelVC->GetWorld() == World && LevelVC->ViewportType == LVT_Perspective && !LevelVC->GetCinematicActorLock().HasValidLockedElement();
		}))
	{
		FActorSpawnParameters FreshSpawnParameters;
		FreshSpawnParameters.OverrideLevel = World->PersistentLevel;
		FreshSpawnParameters.ObjectFlags |= RF_Transient;
		AActor* const FreshActor = World->SpawnActor<AActor>(FreshSpawnParameters);
		if (TestNotNull(TEXT("Same-tick pilot actor"), FreshActor))
		{
			FLevelEditorViewportClient* const ViewportClient = *PerspectiveViewportClient;
			ViewportClient->SetActorLock(nullptr);
			ViewportClient->UpdateViewForLockedActor();
			if (IsTestActorLockResolved(FreshActor))
			{
				AddInfo(TEXT("Skipped the same-tick pilot check, the new actor's row was already filled in"));
			}
			else
			{
				ViewportClient->SetActorLock(FreshActor);
				const TOptional<FViewportCameraTransform> PrePilotView = ViewportClient->GetCachedPrePilotCameraTransform();
				TestTrue(TEXT("Piloting an actor spawned in the same engine tick saves the view Eject from Item Pilot goes back to"), PrePilotView.IsSet());
				// Piloting it again in the same engine tick, as a script that creates a camera binding and then locks
				// it does, keeps that view, even after the view moves
				ViewportClient->SetViewLocation(ViewportClient->GetViewLocation() + FVector(100.0));
				ViewportClient->SetActorLock(FreshActor);
				const TOptional<FViewportCameraTransform> RelockedPrePilotView = ViewportClient->GetCachedPrePilotCameraTransform();
				TestTrue(TEXT("Piloting it again in the same engine tick keeps that view"),
					PrePilotView.IsSet() && RelockedPrePilotView.IsSet() && RelockedPrePilotView->GetLocation().Equals(PrePilotView->GetLocation()));
				// Unlocking also clears a cinematic lock that resolves to no actor, as one on an actor spawned in the
				// same engine tick, which hides no pilot
				ViewportClient->SetActorLock(Camera);
				ViewportClient->SetCinematicActorLock(FreshActor);
				TestTrue(TEXT("Unlocking under a cinematic lock that resolves to no actor raises nothing"), Lock(CameraBinding, false).IsEmpty());
				TestTrue(TEXT("Unlocking clears a cinematic lock that resolves to no actor"), ViewportClient->GetCinematicActorLock().IsExplicitlyNull());
				TestFalse(TEXT("Unlocking under a cinematic lock that resolves to no actor releases the pilot"), ViewportClient->GetActorLock().GetLockedActor() == Camera);
				ViewportClient->SetCinematicActorLock(nullptr);
				ViewportClient->SetActorLock(nullptr);
			}
			World->DestroyActor(FreshActor);
		}
	}
	else
	{
		AddInfo(TEXT("Skipped the same-tick pilot check, no perspective level editor viewport without a cinematic lock shows the editor world"));
	}

	// Turning the camera cut lock off restores its saved state by default, which releases the viewports without an
	// evaluation and lets a hidden pilot get its camera view back afterwards, so the release checks would pass for a
	// lock that skips the evaluation or leaves a hidden pilot's release to it, and only the view modifier check, where
	// it can run, and the evaluation count further down would still catch the skipped evaluation. The round trip
	// discards that state instead, as turning the lock off does where the user's setting does not put views back, and
	// writes the setting directly, since its setter saves the user's config.
	USequencerSettings* const SequencerSettings = Sequencer->GetSequencerSettings();
	const FBoolProperty* const RestoreViewportProperty = FindFProperty<FBoolProperty>(USequencerSettings::StaticClass(), TEXT("bRestoreOriginalViewportOnCameraCutUnlock"));
	if (!TestNotNull(TEXT("Sequencer has settings"), SequencerSettings) || !TestNotNull(TEXT("The setting to restore viewports on a camera cut unlock exists"), RestoreViewportProperty))
	{
		return;
	}
	const bool bRestoreViewport = RestoreViewportProperty->GetPropertyValue_InContainer(SequencerSettings);
	RestoreViewportProperty->SetPropertyValue_InContainer(SequencerSettings, false);
	ON_SCOPE_EXIT
	{
		RestoreViewportProperty->SetPropertyValue_InContainer(SequencerSettings, bRestoreViewport);
	};

	// Start released and driven by the Camera Cut track, so only the lock call can lock the camera, clear its cinematic
	// lock and turn the camera cut lock off
	ReleaseTestActorsFromViewports();
	TestFalse(TEXT("The camera binding starts unlocked"), Subsystem->IsCameraBindingLockedToViewport(CameraBinding));
	TestFalse(TEXT("No level viewport starts locked to the camera"), IsAnyViewportLockedTo(Camera));
	// While the camera cut lock is on, the Camera Cut track registers its view modifier on every level viewport, and
	// while its section stays at the playhead only an evaluation with the lock off removes it. Its removal shows the
	// lock evaluated even on a single-pane layout, where the lock clears its own viewport's cinematic lock itself. A
	// view modifier names no owner, so a viewport that already had one is left out of the check.
	TArray<const FLevelEditorViewportClient*> PreModifiedViewportClients;
	for (const FLevelEditorViewportClient* const LevelVC : LevelViewportClients)
	{
		if (LevelVC && LevelVC->ViewModifiers.IsBound())
		{
			PreModifiedViewportClients.Add(LevelVC);
		}
	}
	const auto HasNewViewModifier = [&PreModifiedViewportClients](const FLevelEditorViewportClient* const LevelVC)
	{
		return LevelVC && LevelVC->ViewModifiers.IsBound() && !PreModifiedViewportClients.Contains(LevelVC);
	};
	const bool bCanTellViewModifiers = PreModifiedViewportClients.Num() < LevelViewportClients.Num();
	Sequencer->SetPerspectiveViewportCameraCutEnabled(true);
	Sequencer->ForceEvaluate();
	if (bCanTellViewModifiers)
	{
		TestTrue(TEXT("The camera cut lock registers the Camera Cut track's view modifier"), LevelViewportClients.ContainsByPredicate(HasNewViewModifier));
	}
	const bool bHasCinematicViewport = LevelViewportClients.ContainsByPredicate([World](const FLevelEditorViewportClient* const LevelVC)
	{
		return LevelVC && LevelVC->GetViewMode() != VMI_Unknown && LevelVC->GetWorld() == World && LevelVC->AllowsCinematicControl();
	});
	if (bHasCinematicViewport)
	{
		TestTrue(TEXT("The camera's Camera Cut section drives a level viewport"),
			LevelViewportClients.ContainsByPredicate([Camera](const FLevelEditorViewportClient* const LevelVC)
			{
				return LevelVC && LevelVC->GetCinematicActorLock().GetLockedActor() == Camera;
			}));
		TestFalse(TEXT("The Camera Cut track showing the camera is not a lock to the binding"), Subsystem->IsCameraBindingLockedToViewport(CameraBinding));
	}
	else
	{
		AddInfo(TEXT("Skipped the Camera Cut, hidden pilot and Pilot Camera checks, no level viewport takes cinematic control"));
	}

	// A lookup made while the camera component is inactive finds no view component and keeps that answer until a level
	// viewport next ticks. Locking a viewport to the camera drops that answer, so piloting one to the camera and back
	// first drops whatever an earlier lookup in this frame kept, and the lookup below leaves an answer the lock has to
	// drop for the locked viewport to view through the camera component.
	if (CameraComponent)
	{
		CameraComponent->SetActive(false);
		if (FLevelEditorViewportClient* const* const SeedViewportClient = LevelEditorViewportClients.FindByPredicate([World](const FLevelEditorViewportClient* const LevelVC)
			{
				return LevelVC->GetWorld() == World;
			}))
		{
			FLevelEditorViewportClient* const ViewportClient = *SeedViewportClient;
			const FLevelViewportActorLock SavedActorLock = ViewportClient->GetActorLock();
			ViewportClient->SetActorLock(Camera);
			ViewportClient->SetActorLock(SavedActorLock);
		}
		TestNull(TEXT("Piloting a viewport to the camera drops the view component an earlier lookup kept, so a lookup while the camera component is inactive finds none"), FLevelEditorViewportClient::FindViewComponentForActor(Camera));
		CameraComponent->SetActive(true);
	}
	// The lookup's setup pilots a viewport to the camera and back, so the lock call still has to start from no pilot
	TestFalse(TEXT("No level viewport pilots the camera before the lock call"), IsAnyViewportPilotOn(Camera));
	// The level viewports the Camera Cut track drives, which the lock releases apart from the one it pilots
	const TArray<FLevelEditorViewportClient*> DrivenViewportClients = LevelViewportClients.FilterByPredicate([Camera](const FLevelEditorViewportClient* const LevelVC)
	{
		return LevelVC && LevelVC->GetCinematicActorLock().GetLockedActor() == Camera;
	});
	const FString LockErrors = Lock(CameraBinding, true);
	TestTrue(TEXT("Locking the camera binding raises nothing"), LockErrors.IsEmpty());
	TestTrue(TEXT("The camera binding reports locked"), Subsystem->IsCameraBindingLockedToViewport(CameraBinding));
	TestTrue(TEXT("A level viewport is locked to the camera"), IsAnyViewportLockedTo(Camera));
	if (CameraComponent)
	{
		TestTrue(TEXT("The locked viewport views through the camera component even where a lookup earlier in the frame found none"),
			LevelViewportClients.ContainsByPredicate([Camera, CameraComponent](const FLevelEditorViewportClient* const LevelVC)
			{
				return LevelVC && LevelVC->GetActorLock().GetLockedActor() == Camera && LevelVC->GetCameraComponentForView() == CameraComponent;
			}));
	}
	TestFalse(TEXT("Locking a camera binding turns the camera cut lock off"), Sequencer->IsPerspectiveViewportCameraCutEnabled());
	if (bHasCinematicViewport)
	{
		TestFalse(TEXT("Locking a camera binding releases every Camera Cut lock on the camera"),
			LevelViewportClients.ContainsByPredicate([Camera](const FLevelEditorViewportClient* const LevelVC)
			{
				return LevelVC && LevelVC->GetCinematicActorLock().GetLockedActor() == Camera;
			}));
	}
	// The round trip discards the Camera Cut track's saved state, so the lock's evaluation releases a viewport without
	// putting its view back, and that viewport keeps the camera's field of view. A user field of view equal to the
	// camera's would let the check pass without the discard.
	for (const FLevelEditorViewportClient* const LevelVC : DrivenViewportClients)
	{
		if (LevelVC->GetActorLock().GetLockedActor() != Camera && LevelVC->FOVAngle != CameraFieldOfView)
		{
			TestEqual(TEXT("A level viewport the lock releases keeps the camera's field of view where the user's setting does not put views back"), LevelVC->ViewFOV, CameraFieldOfView);
		}
	}
	if (bCanTellViewModifiers)
	{
		TestFalse(TEXT("Locking a camera binding evaluates with the camera cut lock off, which removes the Camera Cut track's view modifier"), LevelViewportClients.ContainsByPredicate(HasNewViewModifier));
	}
	else
	{
		AddWarning(TEXT("Skipped the view modifier checks of the camera cut lock and of the lock's evaluation, every level viewport already had a view modifier, so the Camera Cut track's could not be told apart"));
	}

	// Unlocking gives a viewport it releases the user's field of view back and turns its camera view off, so the
	// viewports locked to the camera are listed first
	const TArray<FLevelEditorViewportClient*> LockedViewportClients = LevelViewportClients.FilterByPredicate([Camera](const FLevelEditorViewportClient* const LevelVC)
	{
		return LevelVC && LevelVC->GetActorLock().GetLockedActor() == Camera;
	});
	TestTrue(TEXT("Unlocking the camera binding raises nothing"), Lock(CameraBinding, false).IsEmpty());
	TestFalse(TEXT("The camera binding reports unlocked"), Subsystem->IsCameraBindingLockedToViewport(CameraBinding));
	TestFalse(TEXT("No level viewport is locked to the camera"), IsAnyViewportPilotOn(Camera));
	for (const FLevelEditorViewportClient* const LevelVC : LockedViewportClients)
	{
		TestEqual(TEXT("Unlocking gives the level viewport it releases the user's field of view back"), LevelVC->ViewFOV, LevelVC->FOVAngle);
		TestFalse(TEXT("Unlocking turns the camera view off in the level viewport it releases"), LevelVC->bLockedCameraView);
	}

	// A level viewport client another tool builds is in the editor's list of level viewport clients without being one
	// of the level editor's own viewports, so the query does not count its pilot and unlocking leaves it alone.
	// Building one sets the level editor's widget mode, which goes back afterwards.
	FEditorModeTools& LevelEditorModeTools = GLevelEditorModeTools();
	const UE::Widget::EWidgetMode SavedWidgetMode = LevelEditorModeTools.GetWidgetModeWithoutOverride();
	{
		const TSharedRef<FLevelEditorViewportClient> ToolViewportClient = MakeShared<FLevelEditorViewportClient>(nullptr);
		ToolViewportClient->SetActorLock(Camera);
		TestTrue(TEXT("A level viewport client another tool builds pilots the camera"), ToolViewportClient->GetActorLock().GetLockedActor() == Camera);
		TestFalse(TEXT("The camera binding reports unlocked while only another tool's level viewport client pilots the camera"), Subsystem->IsCameraBindingLockedToViewport(CameraBinding));
		TestTrue(TEXT("Unlocking while only another tool's level viewport client pilots the camera raises nothing"), Lock(CameraBinding, false).IsEmpty());
		TestTrue(TEXT("Unlocking leaves another tool's level viewport client piloting the camera"), ToolViewportClient->GetActorLock().GetLockedActor() == Camera);
		ToolViewportClient->SetActorLock(nullptr);
		LevelEditorModeTools.SetWidgetMode(SavedWidgetMode);
	}

	// Locking a level viewport to an actor drops the view component kept for that actor, and where a fresh lookup finds
	// another one, a level viewport already piloting the actor takes it at once, without waiting for its next tick. Two
	// level viewport clients built here stand in for two viewports, since each joins the editor's list of level
	// viewport clients as it is built, so the check runs on any layout and moves none of the user's viewports.
	if (CameraComponent)
	{
		const TSharedRef<FLevelEditorViewportClient> PilotingViewportClient = MakeShared<FLevelEditorViewportClient>(nullptr);
		const TSharedRef<FLevelEditorViewportClient> LockingViewportClient = MakeShared<FLevelEditorViewportClient>(nullptr);
		// LevelViewportClients is a reference to the editor's list, not a copy
		TestTrue(TEXT("A level viewport client built here is in the editor's list of level viewport clients"), LevelViewportClients.Contains(&PilotingViewportClient.Get()));
		CameraComponent->SetActive(false);
		PilotingViewportClient->SetActorLock(Camera);
		PilotingViewportClient->UpdateViewForLockedActor();
		TestTrue(TEXT("A level viewport piloting the camera while its camera component is inactive keeps its own field of view"), PilotingViewportClient->ViewFOV != CameraFieldOfView);
		CameraComponent->SetActive(true);
		TestTrue(TEXT("The level viewport client already piloting the camera counts as locked to it"), PilotingViewportClient->IsActorLocked(Camera));
		LockingViewportClient->SetActorLock(Camera);
		TestEqual(TEXT("Locking another level viewport to the camera gives the one already piloting it the camera component's field of view"), PilotingViewportClient->ViewFOV, CameraFieldOfView);
		LockingViewportClient->SetActorLock(nullptr);
		PilotingViewportClient->SetActorLock(nullptr);
		LevelEditorModeTools.SetWidgetMode(SavedWidgetMode);
	}

	// Only the level editor's own viewports that do not own the active viewport are locked, as a lock made during Play
	// In Editor leaves them, so a query or an unlock that stops at the active viewport misses them
	const FViewport* const ActiveViewport = GEditor->GetActiveViewport();
	bool bLockedOtherViewport = false;
	for (FLevelEditorViewportClient* const LevelVC : LevelEditorViewportClients)
	{
		if (LevelVC->GetWorld() == World && LevelVC->Viewport != ActiveViewport)
		{
			LevelVC->SetActorLock(Camera);
			bLockedOtherViewport = true;
		}
	}
	if (bLockedOtherViewport)
	{
		TestTrue(TEXT("The camera binding reports locked while a level viewport other than the active one is locked to the camera"), Subsystem->IsCameraBindingLockedToViewport(CameraBinding));
		TestTrue(TEXT("Unlocking the other level viewports raises nothing"), Lock(CameraBinding, false).IsEmpty());
		TestFalse(TEXT("Unlocking releases the level viewports other than the active one"), IsAnyViewportPilotOn(Camera));
	}
	else
	{
		AddInfo(TEXT("Skipped the other-viewport check, only the active level viewport can take a lock"));
	}

	// A cinematic lock on the plain actor stands in for a Camera Cut lock on another camera, hiding the locked
	// viewport's lock to this camera whether or not that viewport takes cinematic control
	TestTrue(TEXT("Locking the camera binding again raises nothing"), Lock(CameraBinding, true).IsEmpty());
	// The unlocks above turned the camera view off in every level viewport they released, so this lock has to turn it
	// back on
	TestTrue(TEXT("Locking again turns the camera view back on in the level viewport it locks"), LevelViewportClients.ContainsByPredicate([Camera](const FLevelEditorViewportClient* const LevelVC)
	{
		return LevelVC && LevelVC->GetActorLock().GetLockedActor() == Camera && LevelVC->bLockedCameraView;
	}));
	TArray<FLevelEditorViewportClient*> HiddenLockViewportClients;
	for (FLevelEditorViewportClient* const LevelVC : LevelViewportClients)
	{
		if (LevelVC && LevelVC->GetViewMode() != VMI_Unknown && LevelVC->IsActorLocked(Camera))
		{
			LevelVC->SetCinematicActorLock(Plain);
			HiddenLockViewportClients.Add(LevelVC);
		}
	}
	if (TestTrue(TEXT("A cinematic lock hides a level viewport's lock to the camera"), HiddenLockViewportClients.Num() > 0 && !IsAnyViewportLockedTo(Camera)))
	{
		TestTrue(TEXT("The camera binding reports locked while a cinematic lock hides the lock"), Subsystem->IsCameraBindingLockedToViewport(CameraBinding));
		TestTrue(TEXT("Unlocking under a cinematic lock raises nothing"), Lock(CameraBinding, false).IsEmpty());
		TestFalse(TEXT("Unlocking clears an actor lock that a cinematic lock hides"),
			LevelViewportClients.ContainsByPredicate([Camera](const FLevelEditorViewportClient* const LevelVC)
			{
				return LevelVC && LevelVC->GetActorLock().GetLockedActor() == Camera;
			}));
		TestFalse(TEXT("Unlocking leaves the cinematic lock driving the viewport"),
			HiddenLockViewportClients.ContainsByPredicate([Plain](const FLevelEditorViewportClient* const LevelVC)
			{
				return LevelVC->GetCinematicActorLock().GetLockedActor() != Plain;
			}));
		TestFalse(TEXT("The camera binding reports unlocked once the hidden lock is cleared"), Subsystem->IsCameraBindingLockedToViewport(CameraBinding));
	}
	for (FLevelEditorViewportClient* const LevelVC : HiddenLockViewportClients)
	{
		LevelVC->SetCinematicActorLock(nullptr);
	}

	// A level viewport that has its own pilot to show, with its camera view on, under a Camera Cut lock keeps that
	// pilot and its camera view when another viewport locks, since locking releases it before the evaluation that would
	// turn its camera view off. A pilot made under the lock stands in for one, since the Camera Cut track clears a
	// viewport's pilot each time it drives it. The check needs a level viewport the Camera Cut track drives that the
	// lock leaves out, so a single-pane layout skips it. The plain actor starts with neither a root component nor a
	// view component, and a viewport takes nothing from such a pilot, so locking leaves that viewport to the Camera Cut
	// track's release, which turns its camera view off. The check runs that way first, then again once the plain actor
	// has a root component.
	if (bHasCinematicViewport)
	{
		for (const bool bPilotHasRoot : { false, true })
		{
			if (bPilotHasRoot)
			{
				USceneComponent* const PlainRoot = NewObject<USceneComponent>(Plain);
				Plain->SetRootComponent(PlainRoot);
				PlainRoot->RegisterComponent();
			}

			// Once with the camera cut lock's saved state discarded, as the round trip runs, and once with it restored,
			// the default. Where the plain actor has a root component the early release must also keep that restore
			// away from the hidden pilot, and where it has none that restore is what releases the viewport.
			for (const bool bRestoreSavedState : { false, true })
			{
				// The assertions below do not say which pass they ran in, so the log names the pass first
				AddInfo(FString::Printf(TEXT("Hidden pilot pass, the plain actor %s root component and the camera cut lock's saved state is %s"),
					bPilotHasRoot ? TEXT("has a") : TEXT("has no"), bRestoreSavedState ? TEXT("restored") : TEXT("discarded")));
				RestoreViewportProperty->SetPropertyValue_InContainer(SequencerSettings, bRestoreSavedState);
				Sequencer->SetPerspectiveViewportCameraCutEnabled(true);
				Sequencer->ForceEvaluate();
				TArray<FLevelEditorViewportClient*> HiddenPilotViewportClients;
				for (FLevelEditorViewportClient* const LevelVC : LevelViewportClients)
				{
					if (LevelVC && LevelVC->GetCinematicActorLock().GetLockedActor() == Camera)
					{
						// A user field of view equal to the camera's would let the precondition pass without the cut
						if (bRestoreSavedState && LevelVC->FOVAngle != CameraFieldOfView)
						{
							TestEqual(TEXT("The Camera Cut track gives a level viewport it drives its camera's field of view"), LevelVC->ViewFOV, CameraFieldOfView);
						}
						LevelVC->SetActorLock(Plain);
						LevelVC->bLockedCameraView = true;
						HiddenPilotViewportClients.Add(LevelVC);
					}
				}
				TestTrue(TEXT("The Camera Cut track drives a level viewport again once the camera cut lock is back on"), HiddenPilotViewportClients.Num() > 0);
				TestFalse(TEXT("No level viewport pilots the camera before the lock made while a Camera Cut lock hides a pilot"), IsAnyViewportPilotOn(Camera));
				TestTrue(TEXT("Locking while a Camera Cut lock hides a pilot raises nothing"), Lock(CameraBinding, true).IsEmpty());
				// The checks below look only at the viewports the lock leaves out, so they would pass for a lock that
				// pilots none
				TestEqual(TEXT("Locking while a Camera Cut lock hides a pilot pilots one level viewport to the camera"),
					LevelViewportClients.FilterByPredicate([Camera](const FLevelEditorViewportClient* const LevelVC)
					{
						return LevelVC && LevelVC->GetViewMode() != VMI_Unknown && LevelVC->GetActorLock().GetLockedActor() == Camera;
					}).Num(), 1);
				const TArray<FLevelEditorViewportClient*> OtherViewportClients = HiddenPilotViewportClients.FilterByPredicate([Camera](const FLevelEditorViewportClient* const LevelVC)
				{
					return LevelVC->GetActorLock().GetLockedActor() != Camera;
				});
				if (HiddenPilotViewportClients.Num() > 1)
				{
					TestTrue(TEXT("Locking pilots at most one of the level viewports the Camera Cut track drove to the camera"), OtherViewportClients.Num() >= HiddenPilotViewportClients.Num() - 1);
				}
				else if (HiddenPilotViewportClients.Num() == 1 && OtherViewportClients.IsEmpty())
				{
					AddInfo(TEXT("Skipped the hidden pilot check, no level viewport the Camera Cut track drove is left out of the lock"));
				}
				for (const FLevelEditorViewportClient* const LevelVC : OtherViewportClients)
				{
					TestTrue(TEXT("Locking leaves another level viewport's hidden pilot in place"), LevelVC->GetActorLock().GetLockedActor() == Plain);
					if (bPilotHasRoot)
					{
						TestTrue(TEXT("Locking leaves the camera view on in a level viewport whose pilot a Camera Cut lock hid"), LevelVC->bLockedCameraView);
					}
					else
					{
						TestFalse(TEXT("Locking leaves a level viewport whose pilot has neither a root component nor a view component to the Camera Cut track's release, which turns its camera view off"), LevelVC->bLockedCameraView);
					}
					TestTrue(TEXT("Locking releases the Camera Cut lock that hid the pilot"), LevelVC->GetCinematicActorLock().IsExplicitlyNull());
					// A user field of view equal to the camera's would let the check pass without the reset
					if (bRestoreSavedState && LevelVC->FOVAngle != CameraFieldOfView)
					{
						TestEqual(TEXT("Locking gives a level viewport whose pilot a Camera Cut lock hid the user's field of view back"), LevelVC->ViewFOV, LevelVC->FOVAngle);
					}
				}
				TestTrue(TEXT("Unlocking after the hidden pilot check raises nothing"), Lock(CameraBinding, false).IsEmpty());
				for (FLevelEditorViewportClient* const LevelVC : HiddenPilotViewportClients)
				{
					if (LevelVC->GetActorLock().GetLockedActor() == Plain)
					{
						LevelVC->SetActorLock(nullptr);
						LevelVC->bLockedCameraView = false;
					}
					// Back to the user's field of view, so the restored pass's precondition sees the one the Camera Cut
					// track sets
					LevelVC->ViewFOV = LevelVC->FOVAngle;
				}
			}
		}
		RestoreViewportProperty->SetPropertyValue_InContainer(SequencerSettings, false);
	}

	// Pilot Camera, run as its key binding runs it
	const auto RunPilotCamera = [Sequencer]()
	{
		return Sequencer->GetCommandBindings()->ExecuteAction(FSequencerCommands::Get().TogglePilotCamera.ToSharedRef());
	};

	// While the camera cut lock is on, the Camera Cut track registers the view modifier a blend between cuts runs
	// through on every level viewport, and while its section stays at the playhead only an evaluation with the lock off
	// removes it, so the check is that Pilot Camera's evaluation removes it, which is what leaves no blend behind. A
	// view modifier names no owner, so a viewport that already had one is left out of the check.
	if (bHasCinematicViewport)
	{
		ReleaseTestActorsFromViewports();
		TArray<const FLevelEditorViewportClient*> ModifiedViewportClients;
		for (const FLevelEditorViewportClient* const LevelVC : LevelViewportClients)
		{
			if (LevelVC && LevelVC->ViewModifiers.IsBound())
			{
				ModifiedViewportClients.Add(LevelVC);
			}
		}
		const auto HasCameraCutViewModifier = [&ModifiedViewportClients](const FLevelEditorViewportClient* const LevelVC)
		{
			return LevelVC && LevelVC->ViewModifiers.IsBound() && !ModifiedViewportClients.Contains(LevelVC);
		};

		Sequencer->SetPerspectiveViewportCameraCutEnabled(true);
		Sequencer->ForceEvaluate();
		if (ModifiedViewportClients.Num() == LevelViewportClients.Num())
		{
			AddWarning(TEXT("Skipped the Pilot Camera checks, every level viewport already had a view modifier, so the Camera Cut track's could not be told apart"));
		}
		else if (TestTrue(TEXT("The Camera Cut track registers its view modifier on a level viewport"), LevelViewportClients.ContainsByPredicate(HasCameraCutViewModifier)))
		{
			// Pilot Camera turns the camera cut lock off at the first level viewport that takes cinematic control and
			// pilots the camera the Camera Cut track shows there, so the check looks at that viewport, since another
			// one can reach the same camera through its lock history
			const FLevelEditorViewportClient* const* const FirstCinematicViewportClient = LevelViewportClients.FindByPredicate([](const FLevelEditorViewportClient* const LevelVC)
			{
				return LevelVC && LevelVC->AllowsCinematicControl() && LevelVC->GetViewMode() != VMI_Unknown;
			});
			const FLevelEditorViewportClient* const PilotViewportClient = FirstCinematicViewportClient ? *FirstCinematicViewportClient : nullptr;
			// Pilot Camera reaches a level viewport whichever world it shows, and only one in the camera's world can
			// show the camera
			const bool bPilotViewportShowsCameraWorld = PilotViewportClient && PilotViewportClient->GetWorld() == World;
			if (bPilotViewportShowsCameraWorld)
			{
				TestTrue(TEXT("The Camera Cut track shows the camera in the level viewport Pilot Camera pilots"), PilotViewportClient->GetCinematicActorLock().GetLockedActor() == Camera);
			}
			TestTrue(TEXT("Pilot Camera runs"), RunPilotCamera());
			TestFalse(TEXT("Pilot Camera turns the camera cut lock off"), Sequencer->IsPerspectiveViewportCameraCutEnabled());
			if (bPilotViewportShowsCameraWorld)
			{
				TestTrue(TEXT("Pilot Camera pilots that level viewport to the camera the Camera Cut track showed there"), PilotViewportClient->GetActorLock().GetLockedActor() == Camera);
			}
			else
			{
				AddInfo(TEXT("Skipped the Pilot Camera pilot check, the first level viewport that takes cinematic control shows another world"));
			}
			TestFalse(TEXT("Pilot Camera removes the Camera Cut track's view modifier, so no blend between cuts stays on a level viewport"), LevelViewportClients.ContainsByPredicate(HasCameraCutViewModifier));
		}
	}

	// The checks below count the Sequencer's evaluations, each of which ends by announcing a time change
	ReleaseTestActorsFromViewports();
	const TSharedRef<int32> EvaluationCount = MakeShared<int32>(0);
	ISequencer::FOnGlobalTimeChanged& GlobalTimeChanged = Sequencer->OnGlobalTimeChanged();
	const FDelegateHandle EvaluationHandle = GlobalTimeChanged.AddLambda([EvaluationCount]()
	{
		++*EvaluationCount;
	});
	ON_SCOPE_EXIT
	{
		GlobalTimeChanged.Remove(EvaluationHandle);
	};

	// A level viewport client another tool builds is held by the Camera Cut track on any layout once it takes cinematic
	// control, and with the user's setting putting views back, a lock that releases the viewports that track holds
	// frees it at once. A lock on a viewport that shows the camera's world evaluates and frees it here, since the
	// camera cut lock is on and the camera's Camera Cut section is at the playhead, so the checks further down that
	// count no evaluation, or find that client still held, each pin a rule.
	{
		const TSharedRef<FLevelEditorViewportClient> CinematicViewportClient = MakeShared<FLevelEditorViewportClient>(nullptr);
		CinematicViewportClient->SetAllowCinematicControl(true);
		RestoreViewportProperty->SetPropertyValue_InContainer(SequencerSettings, true);
		Sequencer->SetPerspectiveViewportCameraCutEnabled(true);
		Sequencer->ForceEvaluate();
		TestTrue(TEXT("An evaluation of the test sequence is counted"), *EvaluationCount > 0);
		TestTrue(TEXT("The Camera Cut track holds a level viewport client another tool builds that takes cinematic control"), CinematicViewportClient->GetCinematicActorLock().GetLockedActor() == Camera);
		const int32 EvaluationCountBeforeLock = *EvaluationCount;
		TestTrue(TEXT("Locking while the camera cut lock is on raises nothing"), Lock(CameraBinding, true).IsEmpty());
		TestTrue(TEXT("A lock on a level viewport that shows the camera's world evaluates while the camera cut lock is on"), *EvaluationCount > EvaluationCountBeforeLock);
		TestFalse(TEXT("A lock on a level viewport that shows the camera's world releases a viewport the Camera Cut track holds"), CinematicViewportClient->GetCinematicActorLock().GetLockedActor() == Camera);
		TestTrue(TEXT("Unlocking after that lock raises nothing"), Lock(CameraBinding, false).IsEmpty());

		// Pilot Camera evaluates here as well, on any layout, since the client built above takes cinematic control, so
		// the count of none it gets past the Camera Cut sections further down pins a rule too. It leaves level
		// viewports piloting the test's actors, the camera the Camera Cut track showed or one from a viewport's lock
		// history, so they are released again.
		Sequencer->SetPerspectiveViewportCameraCutEnabled(true);
		Sequencer->ForceEvaluate();
		const int32 EvaluationCountBeforePilot = *EvaluationCount;
		TestTrue(TEXT("Pilot Camera runs while the camera's Camera Cut section is at the playhead"), RunPilotCamera());
		TestTrue(TEXT("Pilot Camera evaluates while the Camera Cut track is being evaluated"), *EvaluationCount > EvaluationCountBeforePilot);
		ReleaseTestActorsFromViewports();

		// Where no level editor viewport shows the camera's world, the lock goes to the one that owns the active
		// viewport, or to the first of them where no viewport is active, and releases no other viewport and evaluates
		// nothing. A level viewport flagged as the Simulate viewport reports the play world, and no play world exists
		// here, so flagging every level editor viewport for the length of the lock call leaves none that shows the
		// camera's world. The client built above is not flagged, so the Camera Cut track holds it throughout.
		Sequencer->SetPerspectiveViewportCameraCutEnabled(true);
		Sequencer->ForceEvaluate();
		TestTrue(TEXT("The Camera Cut track holds that level viewport client again once the camera cut lock is back on"), CinematicViewportClient->GetCinematicActorLock().GetLockedActor() == Camera);
		FString OtherWorldLockErrors;
		{
			for (FLevelEditorViewportClient* const LevelVC : LevelEditorViewportClients)
			{
				LevelVC->SetIsSimulateInEditorViewport(true);
			}
			ON_SCOPE_EXIT
			{
				for (FLevelEditorViewportClient* const LevelVC : LevelEditorViewportClients)
				{
					LevelVC->SetIsSimulateInEditorViewport(false);
				}
			};
			*EvaluationCount = 0;
			OtherWorldLockErrors = Lock(CameraBinding, true);
		}
		const TArray<FLevelEditorViewportClient*> PilotingViewportClients = LevelEditorViewportClients.FilterByPredicate([Camera](const FLevelEditorViewportClient* const LevelVC)
		{
			return LevelVC->GetActorLock().GetLockedActor() == Camera;
		});
		// The level editor viewport the lock goes to here: the one that owns the active viewport, or the first of them
		// where no viewport is active. Outside Play In Editor, which the round trip skips, the active viewport is one
		// of the level editor's own, and only focus or input changes which, so the one read above still holds and its
		// owner is in this list. The else branch pins what the lock does should none qualify all the same.
		const auto TakesOtherWorldLock = [ActiveViewport](const FLevelEditorViewportClient* const LevelVC)
		{
			return LevelVC->GetViewMode() != VMI_Unknown && (!ActiveViewport || LevelVC->Viewport == ActiveViewport);
		};
		if (FLevelEditorViewportClient* const* const OtherWorldViewportClient = LevelEditorViewportClients.FindByPredicate(TakesOtherWorldLock))
		{
			TestTrue(TEXT("Locking raises nothing where no level editor viewport shows the camera's world"), OtherWorldLockErrors.IsEmpty());
			TestTrue(TEXT("Where no level editor viewport shows the camera's world, the lock goes only to the one that owns the active viewport, or to the first where no viewport is active"),
				PilotingViewportClients.Num() == 1 && PilotingViewportClients[0] == *OtherWorldViewportClient);
			TestTrue(TEXT("The camera binding reports locked after a lock on a level viewport that shows another world"), Subsystem->IsCameraBindingLockedToViewport(CameraBinding));
			TestFalse(TEXT("A lock on a level viewport that shows another world turns the camera cut lock off"), Sequencer->IsPerspectiveViewportCameraCutEnabled());
		}
		else
		{
			TestTrue(TEXT("Locking raises where no level editor viewport shows the camera's world or owns the active viewport"), OtherWorldLockErrors.Contains(TEXT("No level editor viewport")));
			TestTrue(TEXT("A lock that finds no level editor viewport pilots none"), PilotingViewportClients.IsEmpty());
			TestTrue(TEXT("A lock that finds no level editor viewport leaves the camera cut lock on"), Sequencer->IsPerspectiveViewportCameraCutEnabled());
		}
		TestEqual(TEXT("A lock on a level viewport that shows another world evaluates nothing"), *EvaluationCount, 0);
		TestTrue(TEXT("A lock on a level viewport that shows another world releases no other viewport the Camera Cut track holds"), CinematicViewportClient->GetCinematicActorLock().GetLockedActor() == Camera);
		TestTrue(TEXT("Unlocking after a lock on a level viewport that shows another world raises nothing"), Lock(CameraBinding, false).IsEmpty());
		TestFalse(TEXT("Unlocking releases the level viewport that lock piloted"), IsAnyViewportPilotOn(Camera));
		RestoreViewportProperty->SetPropertyValue_InContainer(SequencerSettings, false);
		CinematicViewportClient->SetCinematicActorLock(nullptr);
		LevelEditorModeTools.SetWidgetMode(SavedWidgetMode);
	}

	// A second past the playback range no Camera Cut section is evaluated while the camera cut lock stays on, so there
	// only the lock's test for an evaluated Camera Cut section keeps it from evaluating
	const FFrameNumber PastPlaybackRange = RootMovieScene->GetPlaybackRange().GetUpperBoundValue() + RootMovieScene->GetTickResolution().AsFrameNumber(1.0);
	const UMovieSceneTrack* const CameraCutTrack = RootMovieScene->GetCameraCutTrack();
	TestFalse(TEXT("No Camera Cut section reaches a second past the playback range"), CameraCutTrack && CameraCutTrack->GetAllSections().ContainsByPredicate([PastPlaybackRange](const UMovieSceneSection* const Section)
	{
		return Section->GetRange().Contains(PastPlaybackRange);
	}));
	Sequencer->SetPerspectiveViewportCameraCutEnabled(true);
	Sequencer->SetLocalTimeDirectly(FFrameTime(PastPlaybackRange));
	*EvaluationCount = 0;
	TestTrue(TEXT("Locking past the Camera Cut sections raises nothing"), Lock(CameraBinding, true).IsEmpty());
	TestEqual(TEXT("Locking evaluates nothing while no Camera Cut section is being evaluated"), *EvaluationCount, 0);
	TestTrue(TEXT("Unlocking past the Camera Cut sections raises nothing"), Lock(CameraBinding, false).IsEmpty());

	// Pilot Camera turns the camera cut lock off only at a level viewport that takes cinematic control, and there the
	// same test keeps it from evaluating
	if (bHasCinematicViewport)
	{
		Sequencer->SetPerspectiveViewportCameraCutEnabled(true);
		*EvaluationCount = 0;
		TestTrue(TEXT("Pilot Camera runs past the Camera Cut sections"), RunPilotCamera());
		TestFalse(TEXT("Pilot Camera turns the camera cut lock off past the Camera Cut sections"), Sequencer->IsPerspectiveViewportCameraCutEnabled());
		TestEqual(TEXT("Pilot Camera evaluates nothing while no Camera Cut section is being evaluated"), *EvaluationCount, 0);
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLevelSequenceEditorToolsToHideTests,
	"AI.Sequencer.LevelSequenceEditorTools.ToolsToHide",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FLevelSequenceEditorToolsToHideTests::RunTest(const FString& Parameters)
{
	using namespace UE::LevelSequenceEditor::Tests;
	ULevelSequenceEditorSubsystem* Subsystem = GetSubsystem();
	if (!TestNotNull(TEXT("Level sequence editor subsystem"), Subsystem))
	{
		return false;
	}

	TStrongObjectPtr<ULevelSequenceEditorTestPermissionProvider> Provider(NewObject<ULevelSequenceEditorTestPermissionProvider>());
	const TScriptInterface<IToolsetPermissionProvider> ProviderInterface(Provider.Get());
	TestTrue(TEXT("An unrestricted host sees every tool"), IToolsetProvider::Execute_GetToolsToHide(Subsystem, ProviderInterface).IsEmpty());

	Provider->bRestricted = true;
	const TArray<FName> Hidden = IToolsetProvider::Execute_GetToolsToHide(Subsystem, ProviderInterface);
	TestEqual(TEXT("A restricted host hides the template and spawnable tools"), Hidden.Num(), 3);
	for (const FName Name : { FName(TEXT("ChangeActorTemplateClass")), FName(TEXT("AddSpawnableFromClass")), FName(TEXT("AddSpawnableFromInstance")) })
	{
		TestTrue(FString::Printf(TEXT("A restricted host hides %s"), *Name.ToString()), Hidden.Contains(Name));
		TestNotNull(FString::Printf(TEXT("%s names a subsystem function"), *Name.ToString()), Subsystem->FindFunction(Name));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLevelSequenceEditorPackageSaveTests,
	"AI.Sequencer.LevelSequenceEditorTools.ScriptErrors.PackageSave",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FLevelSequenceEditorPackageSaveTests::RunTest(const FString& Parameters)
{
	using namespace UE::LevelSequenceEditor::Tests;
	ULevelSequenceEditorSubsystem* const Subsystem = GetSubsystem();
	if (!TestNotNull(TEXT("Level sequence editor subsystem"), Subsystem))
	{
		return false;
	}
	FOpenSequenceFixture Fixture;
	if (!TestTrue(TEXT("The fixture sequence is open in Sequencer"), Fixture.IsOpen()))
	{
		return false;
	}
	const TSharedPtr<ISequencer> Sequencer = Fixture.Sequencer.Pin();
	const FGuid RootGuid = Fixture.Sequence->GetMovieScene()->AddPossessable(TEXT("RootBinding"), ACameraActor::StaticClass());
	const FMovieSceneBindingProxy RootBinding(RootGuid, Fixture.Sequence.Get());
	// The hierarchy is compiled before the save, as it is once Sequencer has evaluated the open sequence.
	Sequencer->ForceEvaluate();

	FScriptCall NodesBeforeSave(Subsystem, TEXT("GetOutlinerNodes"));
	TestTrue(TEXT("The outliner is listed outside a package save"), NodesBeforeSave.CallAndCaptureErrors().IsEmpty());
	const TArray<FLevelSequenceOutlinerNodeHandle> NodeHandles = NodesBeforeSave.Param<TArray<FLevelSequenceOutlinerNodeHandle>>(TEXT("ReturnValue"));
	if (!TestFalse(TEXT("The outliner lists the fixture's nodes"), NodeHandles.IsEmpty()))
	{
		return false;
	}

	// GetSubSequenceHierarchy lists the path to the focused sequence; focusing recompiles the hierarchy.
	Sequencer->FocusSequenceInstance(*Fixture.SubSection);
	Sequencer->ForceEvaluate();

	const UE::Automation::FScopedFakePackageSave FakeSave(Fixture.Package.Get());

	FScriptCall Hierarchy(GetLibrary(), TEXT("GetSubSequenceHierarchy"));
	TestTrue(TEXT("GetSubSequenceHierarchy reads the compiled hierarchy during a package save without an error"),
		Hierarchy.CallAndCaptureErrors().IsEmpty());
	const TArray<UMovieSceneSubSection*> Sections = Hierarchy.Param<TArray<UMovieSceneSubSection*>>(TEXT("ReturnValue"));
	TestTrue(TEXT("GetSubSequenceHierarchy finds the loaded sub-section during a package save"),
		Sections.Num() == 1 && Sections[0] == Fixture.SubSection);

	FScriptCall Nodes(Subsystem, TEXT("GetOutlinerNodes"));
	TestTrue(TEXT("GetOutlinerNodes refuses during a package save"),
		Nodes.CallAndCaptureErrors().Contains(TEXT("cannot be used while a package is saving")));
	TestTrue(TEXT("A refused GetOutlinerNodes returns no nodes"),
		Nodes.Param<TArray<FLevelSequenceOutlinerNodeHandle>>(TEXT("ReturnValue")).IsEmpty());

	FScriptCall Label(Subsystem, TEXT("GetNodeLabel"));
	Label.Param<FLevelSequenceOutlinerNodeHandle>(TEXT("Node")) = NodeHandles[0];
	TestTrue(TEXT("GetNodeLabel refuses during a package save"),
		Label.CallAndCaptureErrors().Contains(TEXT("cannot be used while a package is saving")));
	TestTrue(TEXT("A refused GetNodeLabel returns no label"), Label.Param<FString>(TEXT("ReturnValue")).IsEmpty());

	FScriptCall Expand(Subsystem, TEXT("SetNodeExpanded"));
	Expand.Param<TArray<FLevelSequenceOutlinerNodeHandle>>(TEXT("Nodes")) = { NodeHandles[0] };
	Expand.Param<bool>(TEXT("bExpanded")) = true;
	TestTrue(TEXT("SetNodeExpanded refuses during a package save"),
		Expand.CallAndCaptureErrors().Contains(TEXT("cannot be used while a package is saving")));

	FScriptCall Resolve(Subsystem, TEXT("GetBoundObjectsForBinding"));
	Resolve.Param<FMovieSceneBindingProxy>(TEXT("Binding")) = RootBinding;
	TestTrue(TEXT("GetBoundObjectsForBinding refuses during a package save"),
		Resolve.CallAndCaptureErrors().Contains(TEXT("cannot be resolved while a package is saving")));
	TestTrue(TEXT("A refused GetBoundObjectsForBinding returns no objects"), Resolve.Param<TArray<UObject*>>(TEXT("ReturnValue")).IsEmpty());

	FScriptCall Camera(Subsystem, TEXT("IsCameraBindingLockedToViewport"));
	Camera.Param<FMovieSceneBindingProxy>(TEXT("Binding")) = RootBinding;
	TestTrue(TEXT("IsCameraBindingLockedToViewport refuses during a package save"),
		Camera.CallAndCaptureErrors().Contains(TEXT("camera binding cannot be resolved while a package is saving")));

	FScriptCall Keys(Subsystem, TEXT("GetCurveEditorSelectedKeys"));
	TestTrue(TEXT("GetCurveEditorSelectedKeys refuses during a package save"),
		Keys.CallAndCaptureErrors().Contains(TEXT("Curve editor keys cannot be read while a package is saving")));
	TestTrue(TEXT("A refused GetCurveEditorSelectedKeys returns no keys"), Keys.Param<TArray<int32>>(TEXT("ReturnValue")).IsEmpty());
	return true;
}

#endif
