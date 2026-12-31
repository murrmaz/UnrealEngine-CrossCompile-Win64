// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Animation/SkeletalMeshActor.h"
#include "Channels/MovieSceneBoolChannel.h"
#include "Channels/MovieSceneDoubleChannel.h"
#include "Channels/MovieSceneFloatChannel.h"
#include "Channels/MovieSceneTimeWarpChannel.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "ConstraintChannel.h"
#include "Constraints/ControlRigTransformableHandle.h"
#include "ConstraintsScripting.h"
#include "ControlRig.h"
#include "ControlRigAssetReference.h"
#include "ControlRigSequencerEditorLibrary.h"
#include "Editor.h"
#include "EditorModeManager.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMeshActor.h"
#include "HAL/FileManager.h"
#include "ISequencer.h"
#include "LevelSequence.h"
#include "LevelSequenceEditorBlueprintLibrary.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "MovieScene.h"
#include "MovieSceneBindingProxy.h"
#include "MovieSceneObjectBindingID.h"
#include "Rigs/RigHierarchy.h"
#include "Sections/MovieScene3DAttachSection.h"
#include "Sections/MovieScene3DTransformSection.h"
#include "Sections/MovieSceneConstrainedSection.h"
#include "Sequencer/MovieSceneControlRigParameterSection.h"
#include "Sequencer/MovieSceneControlRigParameterTrack.h"
#include "Sequencer/MovieSceneControlRigSpaceChannel.h"
#include "Tests/USDAnimTestUtils.h"
#include "Tracks/MovieScene3DAttachTrack.h"
#include "Tracks/MovieScene3DTransformTrack.h"
#include "Transform/TransformConstraint.h"
#include "Transform/TransformableHandle.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "USDAnimChannelUtils.h"
#include "USDAnimEvaluator.h"
#include "USDAnimExporter.h"
#include "USDAnimImporter.h"
#include "USDAnimReader.h"
#include "USDAnimRigUtils.h"
#include "USDAnimTypes.h"
#include "USDAnimWriter.h"
#include "Variants/MovieSceneTimeWarpCurve.h"
#include "Variants/MovieSceneTimeWarpVariant.h"

namespace UE::SequencerAnimUSD::Tests::ImportTestsPrivate
{
	FPairingIdentity MakeIdentity(const FGuid& Guid, const TCHAR* ActorLabel, const TCHAR* BindingName)
	{
		FPairingIdentity Identity;
		Identity.BindingGuid = Guid;
		Identity.ActorLabel = ActorLabel;
		Identity.BindingName = BindingName;
		return Identity;
	}

	/** Frame 0 to frame 30 of a 30 fps, 24000 ticks per second file, inserted at frame 10 of the same rates. */
	FImportTimes MakeTimes(FFrameRate TargetTickResolution = FFrameRate(24000, 1))
	{
		const FFrameNumber Start = FFrameRate::TransformTime(FFrameTime(10), FFrameRate(30, 1), TargetTickResolution).RoundToFrame();
		return FImportTimes::Make(FFrameRate(24000, 1), FFrameRate(30, 1), 0, 24000, TargetTickResolution, FFrameRate(30, 1), Start);
	}

	FMovieSceneFloatValue LinearKey(float Value)
	{
		FMovieSceneFloatValue Key(Value);
		Key.InterpMode = RCIM_Linear;
		return Key;
	}

	template<typename ChannelType>
	TArray<int32> GetKeyTimes(const ChannelType& Channel)
	{
		TArray<int32> Times;
		for (const FFrameNumber& Time : Channel.GetTimes())
		{
			Times.Add(Time.Value);
		}
		return Times;
	}

	TArray<double> GetFloatValues(const FMovieSceneFloatChannel& Channel)
	{
		TArray<double> Values;
		for (const FMovieSceneFloatValue& Value : Channel.GetValues())
		{
			Values.Add(Value.Value);
		}
		return Values;
	}

	TArray<double> GetDoubleValues(const FMovieSceneDoubleChannel& Channel)
	{
		TArray<double> Values;
		for (const FMovieSceneDoubleValue& Value : Channel.GetValues())
		{
			Values.Add(Value.Value);
		}
		return Values;
	}

	bool ValuesNearlyEqual(const TArray<double>& Expected, const TArray<double>& Actual)
	{
		if (Expected.Num() != Actual.Num())
		{
			return false;
		}
		for (int32 Index = 0; Index < Expected.Num(); ++Index)
		{
			if (!FMath::IsNearlyEqual(Expected[Index], Actual[Index], 1.e-3))
			{
				return false;
			}
		}
		return true;
	}

	FString Describe(const TArray<int32>& Times, const TArray<double>& Values)
	{
		TArray<FString> Keys;
		for (int32 Index = 0; Index < Times.Num(); ++Index)
		{
			Keys.Add(FString::Printf(TEXT("%d:%g"), Times[Index], Values.IsValidIndex(Index) ? Values[Index] : 0.0));
		}
		return FString::Join(Keys, TEXT(", "));
	}

	/** The Transform section in Sections on Track, or null. */
	UMovieScene3DTransformSection* FindTransformSection(const TArray<UMovieSceneSection*>& Sections, const UMovieSceneTrack* Track)
	{
		for (UMovieSceneSection* Section : Sections)
		{
			if (Section && Section->GetTypedOuter<UMovieSceneTrack>() == Track)
			{
				return Cast<UMovieScene3DTransformSection>(Section);
			}
		}
		return nullptr;
	}

	/** A skeletal mesh actor possessed by the sequence, with a Control Rig track once AddRigTrack has run. */
	struct FRigActor
	{
		ASkeletalMeshActor* Actor = nullptr;
		FGuid Binding;
		UMovieSceneControlRigParameterTrack* Track = nullptr;
		UControlRig* ControlRig = nullptr;

		/** The track's first section, which holds its space channels. */
		UMovieSceneControlRigParameterSection* GetFirstSection() const
		{
			return Track && !Track->GetAllSections().IsEmpty() ? Cast<UMovieSceneControlRigParameterSection>(Track->GetAllSections()[0]) : nullptr;
		}
	};

	/** Spawns the actor and possesses it; BindingName names its binding, the actor label when null. */
	FRigActor SpawnRigActor(UWorld& World, ULevelSequence& Sequence, USkeletalMesh& Mesh, const TCHAR* Label, const TCHAR* BindingName = nullptr)
	{
		FRigActor RigActor;
		RigActor.Actor = World.SpawnActor<ASkeletalMeshActor>();
		if (RigActor.Actor)
		{
			RigActor.Actor->SetActorLabel(Label);
			RigActor.Actor->GetSkeletalMeshComponent()->SetSkeletalMeshAsset(&Mesh);
			RigActor.Binding = Sequence.GetMovieScene()->AddPossessable(BindingName ? FString(BindingName) : RigActor.Actor->GetActorLabel(), RigActor.Actor->GetClass());
			Sequence.BindPossessableObject(RigActor.Binding, *RigActor.Actor, &World);
		}
		return RigActor;
	}

	/** A movable static mesh actor possessed by the sequence, with a Transform track of one infinite section. */
	struct FPropActor
	{
		AStaticMeshActor* Actor = nullptr;
		FGuid Binding;
		UMovieScene3DTransformSection* Section = nullptr;
	};

	/** Spawns the actor, possesses it and, unless bAddTransformTrack is false, adds its Transform track; BindingName names its binding, the actor label when null. */
	FPropActor SpawnPropActor(UWorld& World, ULevelSequence& Sequence, const TCHAR* Label, const TCHAR* BindingName = nullptr, bool bAddTransformTrack = true)
	{
		FPropActor Prop;
		Prop.Actor = World.SpawnActor<AStaticMeshActor>();
		if (!Prop.Actor)
		{
			return Prop;
		}
		Prop.Actor->SetActorLabel(Label);
		Prop.Actor->GetStaticMeshComponent()->SetMobility(EComponentMobility::Movable);
		UMovieScene* MovieScene = Sequence.GetMovieScene();
		Prop.Binding = MovieScene->AddPossessable(BindingName ? FString(BindingName) : Prop.Actor->GetActorLabel(), Prop.Actor->GetClass());
		Sequence.BindPossessableObject(Prop.Binding, *Prop.Actor, &World);
		if (!bAddTransformTrack)
		{
			return Prop;
		}
		UMovieScene3DTransformTrack* Track = MovieScene->AddTrack<UMovieScene3DTransformTrack>(Prop.Binding);
		Prop.Section = Track ? Cast<UMovieScene3DTransformSection>(Track->CreateNewSection()) : nullptr;
		if (Track && Prop.Section)
		{
			Track->AddSection(*Prop.Section);
			Prop.Section->SetRange(TRange<FFrameNumber>::All());
		}
		return Prop;
	}

	/** Keys one location channel of a Transform section (0 X, 1 Y, 2 Z) linearly at a display frame. */
	void KeyLocation(UMovieScene3DTransformSection& Section, int32 Axis, int32 Frame, double Value)
	{
		const UMovieScene* MovieScene = Section.GetTypedOuter<UMovieScene>();
		FMovieSceneDoubleChannel* Channel = Section.GetChannelProxy().GetChannel<FMovieSceneDoubleChannel>(Axis);
		if (MovieScene && Channel)
		{
			FMovieSceneDoubleValue Key(Value);
			Key.InterpMode = RCIM_Linear;
			Channel->GetData().AddKey(FFrameRate::TransformTime(FFrameTime(Frame), MovieScene->GetDisplayRate(), MovieScene->GetTickResolution()).RoundToFrame(), Key);
		}
	}

	/** One location channel of a Transform section (0 X, 1 Y, 2 Z) evaluated at display frames. */
	TArray<double> EvaluateLocation(UMovieScene3DTransformSection& Section, int32 Axis, const TArray<int32>& Frames)
	{
		TArray<double> Values;
		const UMovieScene* MovieScene = Section.GetTypedOuter<UMovieScene>();
		const FMovieSceneDoubleChannel* Channel = Section.GetChannelProxy().GetChannel<FMovieSceneDoubleChannel>(Axis);
		for (const int32 Frame : Frames)
		{
			double Value = 0.0;
			if (MovieScene && Channel)
			{
				Channel->Evaluate(FFrameRate::TransformTime(FFrameTime(Frame), MovieScene->GetDisplayRate(), MovieScene->GetTickResolution()), Value);
			}
			Values.Add(Value);
		}
		return Values;
	}

	/** Whether the constraint's active channel on Section has it active at a display frame; no value is inactive, as Sequencer evaluates it. */
	bool IsConstraintActiveAt(UMovieSceneSection* Section, const UTickableConstraint& Constraint, int32 Frame)
	{
		IMovieSceneConstrainedSection* ConstrainedSection = Cast<IMovieSceneConstrainedSection>(Section);
		const FConstraintAndActiveChannel* Channel = ConstrainedSection ? ConstrainedSection->GetConstraintChannel(Constraint.ConstraintID) : nullptr;
		const UMovieScene* MovieScene = Section ? Section->GetTypedOuter<UMovieScene>() : nullptr;
		bool bActive = false;
		if (Channel && MovieScene)
		{
			Channel->ActiveChannel.Evaluate(FFrameRate::TransformTime(FFrameTime(Frame), MovieScene->GetDisplayRate(), MovieScene->GetTickResolution()), bActive);
		}
		return bActive;
	}

	/** The child's only constraint when it is a parent constraint; null otherwise. */
	UTickableParentConstraint* FindOnlyParentConstraint(UWorld& World, UObject* Child, FName Attachment)
	{
		const TArray<UTickableConstraint*> ChildConstraints = UControlRigSequencerEditorLibrary::GetConstraintsForObject(&World, Child, Attachment);
		return ChildConstraints.Num() == 1 ? Cast<UTickableParentConstraint>(ChildConstraints[0]) : nullptr;
	}

	bool IsComponentParent(const UTickableTransformConstraint& Constraint, const USceneComponent* Component)
	{
		const UTransformableComponentHandle* Handle = Cast<UTransformableComponentHandle>(Constraint.ParentTRSHandle);
		return Handle && Handle->Component.Get() == Component;
	}

	bool IsControlParent(const UTickableTransformConstraint& Constraint, const UControlRig* ControlRig, FName Control)
	{
		const UTransformableControlHandle* Handle = Cast<UTransformableControlHandle>(Constraint.ParentTRSHandle);
		return Handle && Handle->ControlRig.Get() == ControlRig && Handle->ControlName == Control;
	}

	int32 CountFileConstraints(const FUSDAnimFile& File)
	{
		int32 Count = 0;
		for (const FUSDAnimCharacter& Character : File.Characters)
		{
			for (const FUSDAnimComponent& Component : Character.Components)
			{
				for (const FUSDAnimTrack& Track : Component.Tracks)
				{
					for (const FUSDAnimSection& Section : Track.Sections)
					{
						Count += Section.Constraints.Num();
					}
				}
			}
		}
		return Count;
	}

	/** Adds a Control Rig track of Rig on the actor's binding; Sequencer must be open on the sequence. */
	void AddRigTrack(UWorld& World, ULevelSequence& Sequence, UObject& Rig, FRigActor& RigActor)
	{
		RigActor.Track = Cast<UMovieSceneControlRigParameterTrack>(UControlRigSequencerEditorLibrary::FindOrCreateControlRigTrackFromReference(
			&World, &Sequence, FControlRigAssetStrongReference(&Rig), FMovieSceneBindingProxy(RigActor.Binding, &Sequence)));
		RigActor.ControlRig = RigActor.Track ? RigActor.Track->GetControlRig() : nullptr;
	}

	/** A control's type, or Bool when the rig has no such control. */
	ERigControlType GetControlType(const UControlRig& ControlRig, FName Control)
	{
		const FRigControlElement* Element = ControlRig.FindControl(Control);
		return Element ? ControlRig.GetHierarchy()->GetControlSettingsTopology(Element).ControlType : ERigControlType::Bool;
	}

	/** Keys a transform control's local transform at a display frame. */
	void KeyLocalTransform(ULevelSequence* Sequence, UControlRig* ControlRig, FName Control, int32 Frame, const FTransform& Transform)
	{
		switch (GetControlType(*ControlRig, Control))
		{
		case ERigControlType::EulerTransform:
			UControlRigSequencerEditorLibrary::SetLocalControlRigEulerTransform(Sequence, ControlRig, Control, FFrameNumber(Frame), FEulerTransform(Transform));
			break;
		case ERigControlType::Transform:
			UControlRigSequencerEditorLibrary::SetLocalControlRigTransform(Sequence, ControlRig, Control, FFrameNumber(Frame), Transform);
			break;
		case ERigControlType::TransformNoScale:
			UControlRigSequencerEditorLibrary::SetLocalControlRigTransformNoScale(Sequence, ControlRig, Control, FFrameNumber(Frame), FTransformNoScale(Transform));
			break;
		default:
			break;
		}
	}

	/** Keys a transform control's local location, with no rotation and unit scale, at a display frame. */
	void KeyLocalLocation(ULevelSequence* Sequence, UControlRig* ControlRig, FName Control, int32 Frame, const FVector& Location)
	{
		KeyLocalTransform(Sequence, ControlRig, Control, Frame, FTransform(Location));
	}

	/** A transform control's local location at a display frame. */
	FVector GetLocalLocation(ULevelSequence* Sequence, UControlRig* ControlRig, FName Control, int32 Frame)
	{
		switch (GetControlType(*ControlRig, Control))
		{
		case ERigControlType::EulerTransform:
			return UControlRigSequencerEditorLibrary::GetLocalControlRigEulerTransform(Sequence, ControlRig, Control, FFrameNumber(Frame)).ToFTransform().GetLocation();
		case ERigControlType::Transform:
			return UControlRigSequencerEditorLibrary::GetLocalControlRigTransform(Sequence, ControlRig, Control, FFrameNumber(Frame)).GetLocation();
		case ERigControlType::TransformNoScale:
			return UControlRigSequencerEditorLibrary::GetLocalControlRigTransformNoScale(Sequence, ControlRig, Control, FFrameNumber(Frame)).ToFTransform().GetLocation();
		default:
			return FVector::ZeroVector;
		}
	}

	/** Whether the section's space channel of the control has a World key. */
	bool HasWorldSpaceKey(UMovieSceneControlRigParameterSection* Section, FName Control)
	{
		FSpaceControlNameAndChannel* Space = Section ? Section->GetSpaceChannel(Control) : nullptr;
		if (!Space)
		{
			return false;
		}
		for (const FMovieSceneControlRigSpaceBaseKey& Key : Space->SpaceCurve.GetData().GetValues())
		{
			if (Key.SpaceType == EMovieSceneControlRigSpaceType::World)
			{
				return true;
			}
		}
		return false;
	}

	/** Whether the file has a control of that name whose space channel, in the first section of its Control Rig track, switches to World. */
	bool FileHasWorldSpace(const FUSDAnimFile& File, const FString& Control)
	{
		for (const FUSDAnimCharacter& Character : File.Characters)
		{
			for (const FUSDAnimComponent& Component : Character.Components)
			{
				for (const FUSDAnimTrack& Track : Component.Tracks)
				{
					if (Track.Kind != EUSDAnimTrackKind::ControlRig || Track.Sections.IsEmpty())
					{
						continue;
					}
					for (const FUSDAnimControl& FileControl : Track.Sections[0].Controls)
					{
						const bool bSwitchesToWorld = FileControl.SpaceChannel.Values.ContainsByPredicate([](const FUSDAnimSpace& Space)
						{
							return Space.Type == EUSDAnimSpaceType::World;
						});
						if (FileControl.Name == Control && FileControl.bHasSpaceChannel && bSwitchesToWorld)
						{
							return true;
						}
					}
				}
			}
		}
		return false;
	}

	/** Whether two lists of transforms have the same locations, within a hundredth of a unit. */
	bool LocationsNearlyEqual(const TArray<FTransform>& Expected, const TArray<FTransform>& Actual)
	{
		if (Expected.Num() != Actual.Num())
		{
			return false;
		}
		for (int32 Index = 0; Index < Expected.Num(); ++Index)
		{
			if (!Expected[Index].GetLocation().Equals(Actual[Index].GetLocation(), 0.01))
			{
				return false;
			}
		}
		return true;
	}

	FString DescribeLocations(const TArray<FTransform>& Transforms)
	{
		TArray<FString> Locations;
		for (const FTransform& Transform : Transforms)
		{
			Locations.Add(Transform.GetLocation().ToString());
		}
		return FString::Join(Locations, TEXT(" | "));
	}

	/** Whether two lists of transforms have the same rotations, within a tenth of a degree. */
	bool RotationsNearlyEqual(const TArray<FTransform>& Expected, const TArray<FTransform>& Actual)
	{
		if (Expected.Num() != Actual.Num())
		{
			return false;
		}
		for (int32 Index = 0; Index < Expected.Num(); ++Index)
		{
			if (FMath::RadiansToDegrees(Expected[Index].GetRotation().GetNormalized().AngularDistance(Actual[Index].GetRotation().GetNormalized())) > 0.1)
			{
				return false;
			}
		}
		return true;
	}

	FString DescribeRotations(const TArray<FTransform>& Transforms)
	{
		TArray<FString> Rotations;
		for (const FTransform& Transform : Transforms)
		{
			Rotations.Add(Transform.Rotator().ToString());
		}
		return FString::Join(Rotations, TEXT(" | "));
	}

	/** The actor's world transforms at display frames, from the sequence evaluated without Sequencer; empty when it can't be evaluated. */
	TArray<FTransform> EvaluateActorWorld(UWorld& World, ULevelSequence& Sequence, const AActor& Actor, const TArray<int32>& Frames)
	{
		TArray<FTransform> Transforms;
		const FSequenceEvaluator Evaluator(&World, &Sequence);
		const UMovieScene* MovieScene = Sequence.GetMovieScene();
		if (!Evaluator.IsValid() || !MovieScene)
		{
			return Transforms;
		}
		for (const int32 Frame : Frames)
		{
			Evaluator.EvaluateAtTick(FFrameRate::TransformTime(FFrameTime(Frame), MovieScene->GetDisplayRate(), MovieScene->GetTickResolution()));
			Transforms.Add(Actor.GetActorTransform());
		}
		return Transforms;
	}

	/** The ranges of the binding's attach sections, ordered by start. */
	TArray<TRange<FFrameNumber>> GetAttachRanges(UMovieScene& MovieScene, const FGuid& Binding)
	{
		TArray<TRange<FFrameNumber>> Ranges;
		if (const UMovieScene3DAttachTrack* Track = MovieScene.FindTrack<UMovieScene3DAttachTrack>(Binding))
		{
			for (const UMovieSceneSection* Section : Track->GetAllSections())
			{
				Ranges.Add(Section->GetRange());
			}
		}
		Ranges.Sort([](const TRange<FFrameNumber>& A, const TRange<FFrameNumber>& B)
		{
			if (!A.HasLowerBound() || !B.HasLowerBound())
			{
				return !A.HasLowerBound() && B.HasLowerBound();
			}
			return A.GetLowerBoundValue() < B.GetLowerBoundValue();
		});
		return Ranges;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDPairingTest,
	"Plugins.SequencerAnimUSD.Import.Pairing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

/** Pairs file characters with bindings by GUID and label, label, name and GUID, then with the Selected target by contents and the last selected binding left. */
bool FSequencerAnimUSDPairingTest::RunTest(const FString& Parameters)
{
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests::ImportTestsPrivate;

	const FGuid HeroGuid = FGuid::NewGuid();
	const FGuid SwordGuid = FGuid::NewGuid();
	const FGuid OtherGuid = FGuid::NewGuid();
	TArray<FString> Warnings;
	{
		const TArray<FPairing> Pairings = PairCharacters(
			{ MakeIdentity(HeroGuid, TEXT("Hero"), TEXT("Hero")), MakeIdentity(SwordGuid, TEXT("Sword"), TEXT("Sword")) },
			{ MakeIdentity(OtherGuid, TEXT("Sword"), TEXT("Sword Binding")), MakeIdentity(HeroGuid, TEXT("Hero"), TEXT("Hero")) },
			false, Warnings);
		TestEqual(TEXT("Hero pairs with its own binding"), Pairings[0].CandidateIndex, 1);
		TestEqual(TEXT("Hero is paired by GUID and label"), Pairings[0].MatchedBy, FString(TEXT("binding GUID and actor label")));
		TestEqual(TEXT("Sword pairs by its label"), Pairings[1].CandidateIndex, 0);
		TestEqual(TEXT("Sword is paired by label"), Pairings[1].MatchedBy, FString(TEXT("actor label")));
		TestTrue(TEXT("No warnings"), Warnings.IsEmpty());
	}
	{
		// Two bindings with the same label tie; the binding name decides
		Warnings.Reset();
		const TArray<FPairing> Pairings = PairCharacters(
			{ MakeIdentity(FGuid::NewGuid(), TEXT("Prop"), TEXT("Prop 2")) },
			{ MakeIdentity(FGuid::NewGuid(), TEXT("Prop"), TEXT("Prop 1")), MakeIdentity(FGuid::NewGuid(), TEXT("Prop"), TEXT("Prop 2")) },
			false, Warnings);
		TestEqual(TEXT("The tie goes to the binding name"), Pairings[0].CandidateIndex, 1);
		TestEqual(TEXT("Paired by binding name"), Pairings[0].MatchedBy, FString(TEXT("binding name")));
		TestEqual(TEXT("The label tie is reported"), Warnings.Num(), 1);
	}
	{
		// Nothing matches: only the Selected target pairs the last character with the last binding
		Warnings.Reset();
		const TArray<FPairingIdentity> Characters = { MakeIdentity(HeroGuid, TEXT("Hero"), TEXT("Hero")) };
		const TArray<FPairingIdentity> Candidates = { MakeIdentity(OtherGuid, TEXT("Villain"), TEXT("Villain")) };
		TestEqual(TEXT("Match leaves it unpaired"), PairCharacters(Characters, Candidates, false, Warnings)[0].CandidateIndex, static_cast<int32>(INDEX_NONE));
		TestEqual(TEXT("Selected pairs it"), PairCharacters(Characters, Candidates, true, Warnings)[0].CandidateIndex, 0);
	}

	const FString Rig = TEXT("/Game/Rigs/Biped_CtrlRig.Biped_CtrlRig");
	const FString SkeletalMeshActorClass = TEXT("/Script/Engine.SkeletalMeshActor");
	const FString StaticMeshActorClass = TEXT("/Script/Engine.StaticMeshActor");
	{
		// Nothing matches by name: with Selected, Hero pairs by its Control Rig and the Sword by its actor class
		Warnings.Reset();
		FPairingIdentity FileHero = MakeIdentity(HeroGuid, TEXT("Hero"), TEXT("Hero"));
		FileHero.RigAssets = { Rig };
		FileHero.ActorClassPath = SkeletalMeshActorClass;
		FPairingIdentity FileSword = MakeIdentity(SwordGuid, TEXT("Sword"), TEXT("Sword"));
		FileSword.ActorClassPath = StaticMeshActorClass;
		FPairingIdentity Axe = MakeIdentity(FGuid::NewGuid(), TEXT("Axe"), TEXT("Axe"));
		Axe.ActorClassPath = StaticMeshActorClass;
		FPairingIdentity Villain = MakeIdentity(OtherGuid, TEXT("Villain"), TEXT("Villain"));
		Villain.RigAssets = { Rig };
		Villain.ActorClassPath = SkeletalMeshActorClass;
		const TArray<FPairing> Pairings = PairCharacters({ FileHero, FileSword }, { Axe, Villain }, true, Warnings);
		TestEqual(TEXT("Hero pairs with the Villain"), Pairings[0].CandidateIndex, 1);
		TestEqual(TEXT("Hero is paired by its Control Rig"), Pairings[0].MatchedBy, FString(TEXT("Control Rig")));
		TestEqual(TEXT("The Sword pairs with the Axe"), Pairings[1].CandidateIndex, 0);
		TestEqual(TEXT("The Sword is paired by its actor class"), Pairings[1].MatchedBy, FString(TEXT("actor class")));
		TestTrue(TEXT("Pairing by contents warns of nothing"), Warnings.IsEmpty());
		const TArray<FPairing> MatchPairings = PairCharacters({ FileHero, FileSword }, { Axe, Villain }, false, Warnings);
		TestTrue(TEXT("Match doesn't pair by contents"), MatchPairings[0].CandidateIndex == INDEX_NONE && MatchPairings[1].CandidateIndex == INDEX_NONE);
	}
	{
		// Two guards with the same rig tie on it; their skeletal meshes tell them apart
		Warnings.Reset();
		FPairingIdentity TallGuard = MakeIdentity(FGuid::NewGuid(), TEXT("Guard 1"), TEXT("Guard 1"));
		TallGuard.RigAssets = { Rig };
		TallGuard.SkeletalMeshPaths = { TEXT("/Game/Meshes/Tall.Tall") };
		FPairingIdentity ShortGuard = MakeIdentity(FGuid::NewGuid(), TEXT("Guard 2"), TEXT("Guard 2"));
		ShortGuard.RigAssets = { Rig };
		ShortGuard.SkeletalMeshPaths = { TEXT("/Game/Meshes/Short.Short") };
		FPairingIdentity ShortTarget = MakeIdentity(FGuid::NewGuid(), TEXT("Short Soldier"), TEXT("Short Soldier"));
		ShortTarget.RigAssets = { Rig };
		ShortTarget.SkeletalMeshPaths = { TEXT("/Game/Meshes/Short.Short") };
		FPairingIdentity TallTarget = MakeIdentity(FGuid::NewGuid(), TEXT("Tall Soldier"), TEXT("Tall Soldier"));
		TallTarget.RigAssets = { Rig };
		TallTarget.SkeletalMeshPaths = { TEXT("/Game/Meshes/Tall.Tall") };
		const TArray<FPairing> Pairings = PairCharacters({ TallGuard, ShortGuard }, { ShortTarget, TallTarget }, true, Warnings);
		TestEqual(TEXT("The tall guard pairs with the tall soldier"), Pairings[0].CandidateIndex, 1);
		TestEqual(TEXT("The short guard pairs with the short soldier"), Pairings[1].CandidateIndex, 0);
		TestEqual(TEXT("They're paired by skeletal mesh"), Pairings[1].MatchedBy, FString(TEXT("skeletal mesh")));
		TestEqual(TEXT("Both Control Rig ties are reported"), Warnings.Num(), 2);
	}
	{
		// Another mesh on the same skeleton pairs by the skeleton
		Warnings.Reset();
		FPairingIdentity FileHero = MakeIdentity(HeroGuid, TEXT("Hero"), TEXT("Hero"));
		FileHero.SkeletalMeshPaths = { TEXT("/Game/Meshes/Hero.Hero") };
		FileHero.SkeletonPaths = { TEXT("/Game/Meshes/Biped_Skeleton.Biped_Skeleton") };
		FileHero.ActorClassPath = TEXT("/Game/Blueprints/BP_Hero.BP_Hero_C");
		FPairingIdentity Villain = MakeIdentity(OtherGuid, TEXT("Villain"), TEXT("Villain"));
		Villain.SkeletalMeshPaths = { TEXT("/Game/Meshes/Villain.Villain") };
		Villain.SkeletonPaths = { TEXT("/Game/Meshes/Biped_Skeleton.Biped_Skeleton") };
		Villain.ActorClassPath = TEXT("/Game/Blueprints/BP_Villain.BP_Villain_C");
		FPairingIdentity Lamp = MakeIdentity(FGuid::NewGuid(), TEXT("Lamp"), TEXT("Lamp"));
		Lamp.ActorClassPath = StaticMeshActorClass;
		const TArray<FPairing> Pairings = PairCharacters({ FileHero }, { Lamp, Villain }, true, Warnings);
		TestEqual(TEXT("Hero pairs with the Villain"), Pairings[0].CandidateIndex, 1);
		TestEqual(TEXT("Hero is paired by its skeleton"), Pairings[0].MatchedBy, FString(TEXT("skeleton")));
	}
	{
		// Two props of one class onto two of that class: nothing tells them apart, so neither pairs
		Warnings.Reset();
		FPairingIdentity Cup = MakeIdentity(FGuid::NewGuid(), TEXT("Cup"), TEXT("Cup"));
		Cup.ActorClassPath = StaticMeshActorClass;
		FPairingIdentity Plate = MakeIdentity(FGuid::NewGuid(), TEXT("Plate"), TEXT("Plate"));
		Plate.ActorClassPath = StaticMeshActorClass;
		FPairingIdentity Bowl = MakeIdentity(FGuid::NewGuid(), TEXT("Bowl"), TEXT("Bowl"));
		Bowl.ActorClassPath = StaticMeshActorClass;
		FPairingIdentity Fork = MakeIdentity(FGuid::NewGuid(), TEXT("Fork"), TEXT("Fork"));
		Fork.ActorClassPath = StaticMeshActorClass;
		const TArray<FPairing> Pairings = PairCharacters({ Cup, Plate }, { Bowl, Fork }, true, Warnings);
		TestTrue(TEXT("Neither prop pairs"), Pairings[0].CandidateIndex == INDEX_NONE && Pairings[1].CandidateIndex == INDEX_NONE);
		TestEqual(TEXT("Both actor class ties are reported"), Warnings.Num(), 2);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDInsertKeysTest,
	"Plugins.SequencerAnimUSD.Import.InsertKeys",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

/** Replaces and inserts file keys into Sequencer channels at a target frame, with the boundary keys Insert adds. */
bool FSequencerAnimUSDInsertKeysTest::RunTest(const FString& Parameters)
{
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests;
	using namespace UE::SequencerAnimUSD::Tests::ImportTestsPrivate;

	const FImportTimes Times = MakeTimes();
	TestEqual(TEXT("Import start (frame 10)"), Times.Start.Value, 8000);
	TestEqual(TEXT("Inserted length (31 frames)"), Times.Length.Value, 24800);

	// Keys at the export start and end, and one after the export range that Insert leaves out
	const FUSDAnimChannel FileCurve = MakeCurveChannel(TEXT("Location.X"), EUSDAnimChannelType::Float, {
		{ 0, 100.0, RCIM_Linear, RCTM_User, 1.0f, 1.0f },
		{ 24000, 130.0, RCIM_Linear },
		{ 40000, 999.0, RCIM_Linear } });
	{
		FMovieSceneFloatChannel Channel;
		ReplaceChannelKeys(FileCurve, Channel, Times);
		TestTrue(TEXT("Replace keeps every key, moved to the import start"), GetKeyTimes(Channel) == TArray<int32>({ 8000, 32000, 48000 }));
		TestTrue(TEXT("Replace keeps the values"), ValuesNearlyEqual({ 100.0, 130.0, 999.0 }, GetFloatValues(Channel)));
	}
	{
		// Target keys at frames 0 and 20; the value at frame 10 is 10
		FMovieSceneFloatChannel Channel;
		Channel.GetData().AddKey(FFrameNumber(0), LinearKey(0.0f));
		Channel.GetData().AddKey(FFrameNumber(16000), LinearKey(20.0f));
		InsertChannelKeys(FileCurve, Channel, Times);
		const TArray<int32> KeyTimes = GetKeyTimes(Channel);
		const TArray<double> Values = GetFloatValues(Channel);
		const TArray<int32> ExpectedTimes = { 0, 8000, 32000, 32800, 40800 };
		if (!TestTrue(TEXT("Insert moves the later key and puts the file's range in the gap"), KeyTimes == ExpectedTimes))
		{
			AddInfo(FString::Printf(TEXT("Keys: %s"), *Describe(KeyTimes, Values)));
		}
		TestTrue(TEXT("Insert values: the file's keys, then the channel's value at the import start"), ValuesNearlyEqual({ 0.0, 100.0, 130.0, 10.0, 20.0 }, Values));
		TestTrue(TEXT("An inserted key keeps its interpolation"), Channel.GetNumKeys() > 1 && Channel.GetValues()[1].InterpMode == RCIM_Linear);
	}
	{
		// The file's last key in the export range is at frame 20 and its next one at frame 50, after the range
		const FUSDAnimChannel FileTail = MakeCurveChannel(TEXT("Location.Y"), EUSDAnimChannelType::Float, {
			{ 0, 100.0, RCIM_Linear },
			{ 16000, 120.0, RCIM_Linear },
			{ 40000, 140.0, RCIM_Linear } });
		FMovieSceneFloatChannel Channel;
		Channel.GetData().AddKey(FFrameNumber(0), LinearKey(0.0f));
		Channel.GetData().AddKey(FFrameNumber(16000), LinearKey(20.0f));
		InsertChannelKeys(FileTail, Channel, Times);
		const TArray<int32> KeyTimes = GetKeyTimes(Channel);
		const TArray<double> Values = GetFloatValues(Channel);
		if (!TestTrue(TEXT("Insert adds a key at the last exported frame"), KeyTimes == TArray<int32>({ 0, 8000, 24000, 32000, 32800, 40800 })))
		{
			AddInfo(FString::Printf(TEXT("Keys: %s"), *Describe(KeyTimes, Values)));
		}
		TestTrue(TEXT("That key has the file's value at its last exported frame"), ValuesNearlyEqual({ 0.0, 100.0, 120.0, 126.6667, 10.0, 20.0 }, Values));
		float Value = 0.0f;
		Channel.Evaluate(FFrameTime(28000), Value);
		TestEqual(TEXT("File frame 25 plays unchanged at frame 35"), Value, 123.3333f, 1.e-2f);
	}
	{
		// Weighted keys: the boundary key at an export start between keys has the value at the file's tick resolution
		const FUSDAnimChannel FileWeighted = MakeCurveChannel(TEXT("Location.Z"), EUSDAnimChannelType::Float, {
			{ 0, 0.0, RCIM_Cubic, RCTM_User, 0.0f, 0.0f, RCTWM_WeightedBoth, 0.1f, 0.1f },
			{ 16000, 10.0, RCIM_Cubic, RCTM_User, 0.0f, 0.0f, RCTWM_WeightedBoth, 0.1f, 0.1f } });
		const FImportTimes FromFrame5 = FImportTimes::Make(FFrameRate(24000, 1), FFrameRate(30, 1), 4000, 24000, FFrameRate(24000, 1), FFrameRate(30, 1), FFrameNumber(8000));
		FMovieSceneFloatChannel Channel;
		InsertChannelKeys(FileWeighted, Channel, FromFrame5);
		const TArray<int32> KeyTimes = GetKeyTimes(Channel);
		if (TestTrue(TEXT("Weighted insert times: the start boundary, the file's key and the end boundary"), KeyTimes == TArray<int32>({ 8000, 20000, 28000 })))
		{
			// 1.431 at the default 60000 ticks per second
			TestEqual(TEXT("The start boundary key has the weighted curve's value at file frame 5"), Channel.GetValues()[0].Value, 2.118f, 1.e-2f);
		}
		else
		{
			AddInfo(FString::Printf(TEXT("Keys: %s"), *Describe(KeyTimes, GetFloatValues(Channel))));
		}
	}
	{
		// The file's last key, at frame 20, is Cubic with a leave tangent and holds after it: the segment up to the boundary key holds too
		const FUSDAnimChannel FileHeld = MakeCurveChannel(TEXT("Held"), EUSDAnimChannelType::Float, {
			{ 0, 100.0, RCIM_Linear },
			{ 16000, 120.0, RCIM_Cubic, RCTM_User, 0.01f, 0.01f } });
		FMovieSceneFloatChannel Channel;
		InsertChannelKeys(FileHeld, Channel, Times);
		const TArray<int32> KeyTimes = GetKeyTimes(Channel);
		if (!TestTrue(TEXT("A held tail gets a boundary key at the last exported frame"), KeyTimes == TArray<int32>({ 8000, 24000, 32000 })))
		{
			AddInfo(FString::Printf(TEXT("Keys: %s"), *Describe(KeyTimes, GetFloatValues(Channel))));
		}
		float Value = 0.0f;
		Channel.Evaluate(FFrameTime(28000), Value);
		TestEqual(TEXT("The file's held value plays up to the boundary key"), Value, 120.0f, 1.e-3f);
	}
	{
		// A file channel with only a default that matches the target still keys Start and the end boundary when target keys move
		FUSDAnimChannel DefaultOnly;
		DefaultOnly.Type = EUSDAnimChannelType::Float;
		DefaultOnly.bHasDefaultValue = true;
		DefaultOnly.DefaultValue = 0.0;
		FMovieSceneFloatChannel Channel;
		Channel.SetDefault(0.0f);
		Channel.GetData().AddKey(FFrameNumber(16000), LinearKey(0.0f));
		InsertChannelKeys(DefaultOnly, Channel, Times);
		const TArray<int32> KeyTimes = GetKeyTimes(Channel);
		if (!TestTrue(TEXT("A matching default keys Start and the end boundary when keys move"), KeyTimes == TArray<int32>({ 8000, 32800, 40800 })))
		{
			AddInfo(FString::Printf(TEXT("Keys: %s"), *Describe(KeyTimes, GetFloatValues(Channel))));
		}
	}
	{
		// A default that matches the target at Start holds the gap the moved keys leave, instead of the curve from the key before Start
		FUSDAnimChannel DefaultOnly;
		DefaultOnly.Type = EUSDAnimChannelType::Float;
		DefaultOnly.bHasDefaultValue = true;
		DefaultOnly.DefaultValue = 50.0;
		FMovieSceneFloatChannel Channel;
		Channel.GetData().AddKey(FFrameNumber(4000), LinearKey(0.0f));
		Channel.GetData().AddKey(FFrameNumber(12000), LinearKey(100.0f));
		InsertChannelKeys(DefaultOnly, Channel, Times);
		const TArray<int32> KeyTimes = GetKeyTimes(Channel);
		if (TestTrue(TEXT("Moved keys: Start, the end boundary and the moved keys"), KeyTimes == TArray<int32>({ 4000, 8000, 32800, 36800 })))
		{
			TestEqual(TEXT("Moved keys: Start has the file's default"), Channel.GetValues()[1].Value, 50.0f, 1.e-3f);
			TestEqual(TEXT("Moved keys: the end boundary has the target's value at Start"), Channel.GetValues()[2].Value, 50.0f, 1.e-3f);
		}
		else
		{
			AddInfo(FString::Printf(TEXT("Keys: %s"), *Describe(KeyTimes, GetFloatValues(Channel))));
		}
	}
	{
		// Bool: the file's value at its export start and the channel's value at the import start become keys
		const FUSDAnimChannel FileBool = MakeDiscreteChannel(TEXT("IK"), EUSDAnimChannelType::Bool, { 4000, 20000 }, { 0.0, 1.0 });
		FMovieSceneBoolChannel Channel;
		Channel.GetData().AddKey(FFrameNumber(0), true);
		Channel.GetData().AddKey(FFrameNumber(16000), false);
		InsertChannelKeys(FileBool, Channel, Times);
		TestTrue(TEXT("Bool insert times"), GetKeyTimes(Channel) == TArray<int32>({ 0, 8000, 12000, 28000, 32800, 40800 }));
		const TArray<bool> ExpectedValues = { true, false, false, true, true, false };
		TestTrue(TEXT("Bool insert values"), TArray<bool>(Channel.GetValues()) == ExpectedValues);
	}
	{
		// A constraint that's always active in the file is active only over the inserted range
		FUSDAnimChannel Active;
		Active.Type = EUSDAnimChannelType::Bool;
		Active.bHasDefaultValue = true;
		Active.DefaultValue = 1.0;
		FMovieSceneConstraintChannel Channel;
		InsertChannelKeys(Active, Channel, Times);
		TestTrue(TEXT("Constraint insert times"), GetKeyTimes(Channel) == TArray<int32>({ 8000, 32800 }));
		const TArray<bool> ExpectedValues = { true, false };
		TestTrue(TEXT("Constraint insert values"), TArray<bool>(Channel.GetValues()) == ExpectedValues);
	}
	{
		// A finer target tick rate stretches the times and scales the tangents, which are per tick
		const FImportTimes FineTimes = MakeTimes(FFrameRate(60000, 1));
		FMovieSceneFloatChannel Channel;
		ReplaceChannelKeys(FileCurve, Channel, FineTimes);
		TestTrue(TEXT("Rescaled times"), GetKeyTimes(Channel) == TArray<int32>({ 20000, 80000, 120000 }));
		TestEqual(TEXT("Rescaled leave tangent"), Channel.GetValues()[0].Tangent.LeaveTangent, 0.4f, 1.e-6f);
	}
	{
		// Moving keys keeps their tangents, which Sequencer's SetKeyTimes would recompute for Auto keys
		FMovieSceneDoubleChannel Channel;
		FMovieSceneDoubleValue Key(5.0);
		Key.InterpMode = RCIM_Cubic;
		Key.TangentMode = RCTM_Auto;
		Key.Tangent.ArriveTangent = 0.25f;
		Key.Tangent.LeaveTangent = 0.25f;
		Channel.GetData().AddKey(FFrameNumber(8000), Key);
		Channel.GetData().AddKey(FFrameNumber(16000), FMovieSceneDoubleValue(7.0));
		ShiftChannelKeys(Channel, FFrameNumber(8000), FFrameNumber(800));
		TestTrue(TEXT("Shifted times"), GetKeyTimes(Channel) == TArray<int32>({ 8800, 16800 }));
		TestEqual(TEXT("Shifted Auto key keeps its tangent"), Channel.GetValues()[0].Tangent.LeaveTangent, 0.25f);
	}
	{
		// Constraint keys move in their data, so the key-moved event that Sequencer's switch-key handlers bind doesn't fire
		FMovieSceneConstraintChannel Channel;
		Channel.GetData().AddKey(FFrameNumber(8000), true);
		Channel.GetData().AddKey(FFrameNumber(16000), false);
		int32 NumMovedEvents = 0;
		Channel.OnKeyMovedEvent().AddLambda([&NumMovedEvents](FMovieSceneChannel*, const TArray<FKeyMoveEventItem>&)
		{
			++NumMovedEvents;
		});
		ShiftChannelKeys(Channel, FFrameNumber(8000), FFrameNumber(800));
		TestTrue(TEXT("Shifted constraint key times"), GetKeyTimes(Channel) == TArray<int32>({ 8800, 16800 }));
		TestEqual(TEXT("Shifting constraint keys fires no key-moved event"), NumMovedEvents, 0);
	}

	// Replace writes over frames 10 to 41 (ticks 8000 to 32800) and moves nothing
	const auto AddReplaceTargetKeys = [](FMovieSceneFloatChannel& Channel)
	{
		Channel.GetData().AddKey(FFrameNumber(0), LinearKey(0.0f));
		Channel.GetData().AddKey(FFrameNumber(12000), LinearKey(15.0f));
		Channel.GetData().AddKey(FFrameNumber(16000), LinearKey(20.0f));
		Channel.GetData().AddKey(FFrameNumber(40000), LinearKey(50.0f));
	};
	{
		FMovieSceneFloatChannel Channel;
		AddReplaceTargetKeys(Channel);
		ReplaceRangeKeys(FileCurve, Channel, Times);
		const TArray<int32> KeyTimes = GetKeyTimes(Channel);
		const TArray<double> Values = GetFloatValues(Channel);
		if (!TestTrue(TEXT("Replace removes the range's keys and moves nothing"), KeyTimes == TArray<int32>({ 0, 8000, 32000, 32800, 40000 })))
		{
			AddInfo(FString::Printf(TEXT("Keys: %s"), *Describe(KeyTimes, Values)));
		}
		TestTrue(TEXT("Replace values: the file's keys, then the target's own value at the range end"), ValuesNearlyEqual({ 0.0, 100.0, 130.0, 41.0, 50.0 }, Values));
		if (Channel.GetValues().Num() == 5)
		{
			TestEqual(TEXT("The end key keeps the target's slope"), Channel.GetValues()[3].Tangent.LeaveTangent, 0.00125f, 1.e-6f);
		}
	}
	{
		FMovieSceneFloatChannel Channel;
		ReplaceRangeKeys(FileCurve, Channel, Times);
		TestTrue(TEXT("Replace onto an empty channel adds no end key"), GetKeyTimes(Channel) == TArray<int32>({ 8000, 32000 }));
	}
	{
		FMovieSceneFloatChannel Channel;
		AddReplaceTargetKeys(Channel);
		PrepareReplaceRange(Channel, Times);
		TestTrue(TEXT("Prepare keeps the end value and empties the range"), GetKeyTimes(Channel) == TArray<int32>({ 0, 32800, 40000 }));
		TestTrue(TEXT("Prepare's end key has the target's value there"), ValuesNearlyEqual({ 0.0, 41.0, 50.0 }, GetFloatValues(Channel)));
	}
	{
		const FUSDAnimChannel FileBool = MakeDiscreteChannel(TEXT("IK"), EUSDAnimChannelType::Bool, { 4000, 20000 }, { 0.0, 1.0 });
		FMovieSceneBoolChannel Channel;
		Channel.GetData().AddKey(FFrameNumber(0), true);
		Channel.GetData().AddKey(FFrameNumber(16000), false);
		Channel.GetData().AddKey(FFrameNumber(40000), true);
		ReplaceRangeKeys(FileBool, Channel, Times);
		TestTrue(TEXT("Bool replace times"), GetKeyTimes(Channel) == TArray<int32>({ 0, 8000, 12000, 28000, 32800, 40000 }));
		const TArray<bool> ExpectedValues = { true, false, false, true, false, true };
		TestTrue(TEXT("Bool replace values"), TArray<bool>(Channel.GetValues()) == ExpectedValues);
	}
	{
		FUSDAnimChannel Active;
		Active.Type = EUSDAnimChannelType::Bool;
		Active.bHasDefaultValue = true;
		Active.DefaultValue = 1.0;
		FMovieSceneConstraintChannel Channel;
		ReplaceRangeKeys(Active, Channel, Times);
		TestTrue(TEXT("Constraint replace times"), GetKeyTimes(Channel) == TArray<int32>({ 8000, 32800 }));
		const TArray<bool> ExpectedValues = { true, false };
		TestTrue(TEXT("Constraint replace values"), TArray<bool>(Channel.GetValues()) == ExpectedValues);
	}
	{
		// A file channel with only a default that matches the target at the range start still replaces the target's keys in the range
		FUSDAnimChannel DefaultOnly;
		DefaultOnly.Type = EUSDAnimChannelType::Float;
		DefaultOnly.bHasDefaultValue = true;
		DefaultOnly.DefaultValue = 0.0;
		FMovieSceneFloatChannel Channel;
		Channel.GetData().AddKey(FFrameNumber(8000), LinearKey(0.0f));
		Channel.GetData().AddKey(FFrameNumber(16000), LinearKey(10.0f));
		Channel.GetData().AddKey(FFrameNumber(40000), LinearKey(10.0f));
		bool bWritten = false;
		ReplaceRangeKeys(DefaultOnly, Channel, Times, &bWritten);
		TestTrue(TEXT("A matching default over keys in the range writes"), bWritten);
		const TArray<int32> KeyTimes = GetKeyTimes(Channel);
		if (!TestTrue(TEXT("It keys the default at the range start and the target's value at the range end"), KeyTimes == TArray<int32>({ 8000, 32800, 40000 })))
		{
			AddInfo(FString::Printf(TEXT("Keys: %s"), *Describe(KeyTimes, GetFloatValues(Channel))));
		}
		float Value = -1.0f;
		Channel.Evaluate(FFrameTime(16000), Value);
		TestEqual(TEXT("The range holds the file's default"), Value, 0.0f, 1.e-4f);
	}
	{
		// The same for a bool channel
		FUSDAnimChannel DefaultFalse;
		DefaultFalse.Type = EUSDAnimChannelType::Bool;
		DefaultFalse.bHasDefaultValue = true;
		DefaultFalse.DefaultValue = 0.0;
		FMovieSceneBoolChannel Channel;
		Channel.GetData().AddKey(FFrameNumber(0), false);
		Channel.GetData().AddKey(FFrameNumber(16000), true);
		Channel.GetData().AddKey(FFrameNumber(40000), false);
		ReplaceRangeKeys(DefaultFalse, Channel, Times);
		TestTrue(TEXT("A matching bool default over keys in the range: times"), GetKeyTimes(Channel) == TArray<int32>({ 0, 8000, 32800, 40000 }));
		const TArray<bool> ExpectedValues = { false, false, true, false };
		TestTrue(TEXT("A matching bool default over keys in the range: values"), TArray<bool>(Channel.GetValues()) == ExpectedValues);
	}

	// Fit: file frames 0 to 30 scaled to frames 10 to 70, twice as long
	const FImportTimes Fitted = FImportTimes::MakeFitted(FFrameRate(24000, 1), FFrameRate(30, 1), 0, 24000, FFrameRate(24000, 1), FFrameRate(30, 1), FFrameNumber(8000), FFrameNumber(56000));
	TestEqual(TEXT("Fit scale"), Fitted.Scale, 2.0, 1.e-9);
	TestEqual(TEXT("Fit length runs to the end of the fit end frame"), Fitted.Length.Value, 48800);
	TestEqual(TEXT("The last exported frame lands on the fit end"), Fitted.ToTarget(24000).Value, 56000);
	TestEqual(TEXT("Fit halves tangents"), Fitted.GetTangentScale(), 0.5, 1.e-9);
	{
		FMovieSceneFloatChannel Channel;
		ReplaceChannelKeys(FileCurve, Channel, Fitted);
		TestTrue(TEXT("Fitted times"), GetKeyTimes(Channel) == TArray<int32>({ 8000, 56000, 88000 }));
		if (Channel.GetValues().Num() == 3)
		{
			TestEqual(TEXT("Fitted leave tangent"), Channel.GetValues()[0].Tangent.LeaveTangent, 0.5f, 1.e-6f);
		}
	}
	{
		// A weight is a handle length in seconds and value: its time part doubles and its value part doesn't
		const FUSDAnimChannel FileWeighted = MakeCurveChannel(TEXT("Weighted"), EUSDAnimChannelType::Float, {
			{ 0, 0.0, RCIM_Cubic, RCTM_User, 0.0f, 0.0f, RCTWM_WeightedBoth, 0.1f, 0.1f },
			{ 12000, 10.0, RCIM_Cubic, RCTM_User, 1.0f / 24000.0f, 1.0f / 24000.0f, RCTWM_WeightedBoth, 0.1f, 0.1f } });
		FMovieSceneFloatChannel Channel;
		ReplaceChannelKeys(FileWeighted, Channel, Fitted);
		if (TestEqual(TEXT("Weighted keys"), Channel.GetValues().Num(), 2))
		{
			TestEqual(TEXT("A flat tangent's weight doubles"), Channel.GetValues()[0].Tangent.LeaveTangentWeight, 0.2f, 1.e-5f);
			TestEqual(TEXT("A 45 degree tangent's weight scales by sqrt(2.5)"), Channel.GetValues()[1].Tangent.ArriveTangentWeight, 0.15811f, 1.e-4f);
		}
	}
	{
		// The fit puts a file key inside the last exported frame at the range end, so it is left out
		const FUSDAnimChannel FileLate = MakeCurveChannel(TEXT("Late"), EUSDAnimChannelType::Float, {
			{ 0, 100.0, RCIM_Linear },
			{ 24000, 130.0, RCIM_Linear },
			{ 24400, 135.0, RCIM_Linear } });
		FMovieSceneFloatChannel Channel;
		InsertChannelKeys(FileLate, Channel, Fitted);
		TestTrue(TEXT("A key the fit puts at the range end is left out"), GetKeyTimes(Channel) == TArray<int32>({ 8000, 56000 }));
	}
	{
		// Without Fit, a key in the last file tick of the export range keeps the target tick it rounds to, the range end
		const FUSDAnimChannel FileLastTick = MakeCurveChannel(TEXT("LastTick"), EUSDAnimChannelType::Float, {
			{ 0, 100.0, RCIM_Linear },
			{ 24000, 130.0, RCIM_Linear },
			{ 24799, 135.0, RCIM_Linear } });
		const FImportTimes Coarse = FImportTimes::Make(FFrameRate(24000, 1), FFrameRate(30, 1), 0, 24000, FFrameRate(30, 1), FFrameRate(30, 1), FFrameNumber(10));
		FMovieSceneFloatChannel Channel;
		InsertChannelKeys(FileLastTick, Channel, Coarse);
		TestTrue(TEXT("Without Fit, a key in the export range's last tick is kept"), GetKeyTimes(Channel) == TArray<int32>({ 10, 40, 41 }));
	}
	{
		// 31 keys a frame apart compressed into 4 target ticks keep the first key on each tick
		TArray<FTestKey> DenseKeys;
		for (int32 Frame = 0; Frame <= 30; ++Frame)
		{
			DenseKeys.Add({ Frame * 800, static_cast<double>(Frame), RCIM_Linear });
		}
		const FUSDAnimChannel FileDense = MakeCurveChannel(TEXT("Dense"), EUSDAnimChannelType::Float, DenseKeys);
		const FImportTimes Compressed = FImportTimes::MakeFitted(FFrameRate(24000, 1), FFrameRate(30, 1), 0, 24000, FFrameRate(30, 1), FFrameRate(30, 1), FFrameNumber(10), FFrameNumber(13));
		FMovieSceneFloatChannel Channel;
		const int32 NumDropped = ReplaceChannelKeys(FileDense, Channel, Compressed);
		TestTrue(TEXT("Compressed keys keep one per tick"), GetKeyTimes(Channel) == TArray<int32>({ 10, 11, 12, 13 }));
		TestEqual(TEXT("The other compressed keys are counted as dropped"), NumDropped, 27);
	}
	{
		// A source range narrower than the export range gives a created section only its keys, plus the boundary keys
		FImportTimes Clipped = FImportTimes::Make(FFrameRate(24000, 1), FFrameRate(30, 1), 4000, 16000, FFrameRate(24000, 1), FFrameRate(30, 1), FFrameNumber(8000));
		Clipped.bClipToRange = true;
		const FUSDAnimChannel FileSpread = MakeCurveChannel(TEXT("Spread"), EUSDAnimChannelType::Float, {
			{ 0, 0.0, RCIM_Linear },
			{ 8000, 80.0, RCIM_Linear },
			{ 16000, 160.0, RCIM_Linear },
			{ 24000, 240.0, RCIM_Linear } });
		FMovieSceneFloatChannel Channel;
		ReplaceChannelKeys(FileSpread, Channel, Clipped);
		TestTrue(TEXT("Clipped times"), GetKeyTimes(Channel) == TArray<int32>({ 8000, 12000, 20000 }));
		TestTrue(TEXT("Clipped values: the file's value at the range start, then its keys"), ValuesNearlyEqual({ 40.0, 80.0, 160.0 }, GetFloatValues(Channel)));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDBlendKeysTest,
	"Plugins.SequencerAnimUSD.Import.BlendKeys",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

/** Blends target curves with what Replace writes over frames 10 to 41, checked against both curves at and between keys. */
bool FSequencerAnimUSDBlendKeysTest::RunTest(const FString& Parameters)
{
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests;
	using namespace UE::SequencerAnimUSD::Tests::ImportTestsPrivate;

	// S = 8000, L = 32000 (the last exported frame), E = 32800
	const FImportTimes Times = MakeTimes();
	const FFrameRate TickResolution(24000, 1);
	const auto MakeSettings = [](bool bAdditive, double Weight, bool bRotation = false)
	{
		FBlendSettings Settings;
		Settings.bAdditive = bAdditive;
		Settings.Weight = Weight;
		Settings.bRotation = bRotation;
		return Settings;
	};
	// A channel with the keys, default and extrapolation of Keys, at the target's tick resolution
	const auto CopyCurve = [TickResolution](const FUSDAnimChannel& Keys, FMovieSceneFloatChannel& OutChannel)
	{
		OutChannel.SetTickResolution(TickResolution);
		CopyToChannel(Keys, OutChannel);
	};
	const auto MakeTarget = [&CopyCurve](const TArray<FTestKey>& Keys, FMovieSceneFloatChannel& OutChannel)
	{
		CopyCurve(MakeCurveChannel(TEXT("Target"), EUSDAnimChannelType::Float, Keys), OutChannel);
	};
	// Writes File over the range as Replace does, then blends; OutCurrent and OutIncoming are the channel before and after Replace
	const auto ReplaceAndBlend = [&CopyCurve](const FUSDAnimChannel& File, FMovieSceneFloatChannel& Channel, const FImportTimes& BlendTimes, const FBlendSettings& Settings,
		FMovieSceneFloatChannel& OutCurrent, FMovieSceneFloatChannel& OutIncoming)
	{
		FUSDAnimChannel Current;
		CopyFromChannel(Channel, Current);
		CopyCurve(Current, OutCurrent);
		bool bWritten = false;
		ReplaceRangeKeys(File, Channel, BlendTimes, &bWritten);
		FUSDAnimChannel Incoming;
		CopyFromChannel(Channel, Incoming);
		CopyCurve(Incoming, OutIncoming);
		BlendRangeKeys(Current, Channel, BlendTimes, Settings);
		return bWritten;
	};
	// The formula on Current and Incoming, with Incoming held at its value at the last exported frame after it
	const auto Expected = [](const FMovieSceneFloatChannel& Current, const FMovieSceneFloatChannel& Incoming, const FImportTimes& BlendTimes, const FBlendSettings& Settings, int32 Tick)
	{
		const FFrameNumber Last = BlendTimes.ToTarget(BlendTimes.FileEnd);
		float CurrentValue = 0.0f;
		float CurrentStart = 0.0f;
		float IncomingValue = 0.0f;
		float IncomingStart = 0.0f;
		Current.Evaluate(FFrameTime(Tick), CurrentValue);
		Current.Evaluate(FFrameTime(BlendTimes.Start), CurrentStart);
		Incoming.Evaluate(FFrameTime(FMath::Min(FFrameNumber(Tick), Last)), IncomingValue);
		Incoming.Evaluate(FFrameTime(BlendTimes.Start), IncomingStart);
		if (Settings.bAdditive)
		{
			return CurrentValue + Settings.Weight * (IncomingValue - IncomingStart);
		}
		const double Turns = Settings.bRotation ? 360.0 * FMath::RoundToDouble((CurrentStart - IncomingStart) / 360.0) : 0.0;
		return CurrentValue + (IncomingValue + Turns - CurrentValue) * Settings.Weight;
	};
	// The blend every Step ticks from From to To against the formula
	const auto CheckBlend = [this, &Expected](const FString& Name, const FMovieSceneFloatChannel& Result, const FMovieSceneFloatChannel& Current, const FMovieSceneFloatChannel& Incoming,
		const FImportTimes& BlendTimes, const FBlendSettings& Settings, int32 From, int32 To, int32 Step)
	{
		for (int32 Tick = From; Tick <= To; Tick += Step)
		{
			float Value = 0.0f;
			Result.Evaluate(FFrameTime(Tick), Value);
			const double Want = Expected(Current, Incoming, BlendTimes, Settings, Tick);
			if (!FMath::IsNearlyEqual(static_cast<double>(Value), Want, 1.e-3))
			{
				AddError(FString::Printf(TEXT("%s: at tick %d the blend is %f, not %f"), *Name, Tick, Value, Want));
				return false;
			}
		}
		return true;
	};
	const auto ValueAt = [](const FMovieSceneFloatChannel& Channel, int32 Tick)
	{
		float Value = 0.0f;
		Channel.Evaluate(FFrameTime(Tick), Value);
		return Value;
	};
	const auto KeyAt = [](const FMovieSceneFloatChannel& Channel, int32 Tick)
	{
		return GetKeyTimes(Channel).Find(Tick);
	};

	const TArray<FTestKey> CubicTarget = {
		{ 0, 0.0, RCIM_Cubic, RCTM_User, 0.001f, 0.001f },
		{ 16000, 20.0, RCIM_Cubic, RCTM_User, 0.002f, 0.002f },
		{ 40000, 50.0, RCIM_Cubic, RCTM_User, 0.0f, 0.0f } };
	const FUSDAnimChannel CubicFile = MakeCurveChannel(TEXT("Location.X"), EUSDAnimChannelType::Float, {
		{ 0, 100.0, RCIM_Cubic, RCTM_User, 0.0005f, 0.0005f },
		{ 12000, 110.0, RCIM_Cubic, RCTM_User, 0.0f, 0.0f },
		{ 24000, 130.0, RCIM_Cubic, RCTM_User, 0.001f, 0.001f } });
	{
		// Cubic curves: weighted Replace, Additive, weight 1 (Replace's keys), weight 0 and an extrapolating weight
		const TPair<FString, FBlendSettings> Cases[] = {
			{ TEXT("Weighted Replace"), MakeSettings(false, 0.5) },
			{ TEXT("Additive"), MakeSettings(true, 1.0) },
			{ TEXT("Replace at weight 1"), MakeSettings(false, 1.0) },
			{ TEXT("Replace at weight 0"), MakeSettings(false, 0.0) },
			{ TEXT("Additive at weight 0"), MakeSettings(true, 0.0) },
			{ TEXT("Replace at weight 1.5"), MakeSettings(false, 1.5) } };
		for (const TPair<FString, FBlendSettings>& Case : Cases)
		{
			FMovieSceneFloatChannel Channel;
			FMovieSceneFloatChannel Current;
			FMovieSceneFloatChannel Incoming;
			MakeTarget(CubicTarget, Channel);
			TestTrue(Case.Key + TEXT(": Replace writes the range"), ReplaceAndBlend(CubicFile, Channel, Times, Case.Value, Current, Incoming));
			CheckBlend(Case.Key, Channel, Current, Incoming, Times, Case.Value, 8000, 32000, 100);
			if (!Case.Value.bAdditive && Case.Value.Weight == 0.0)
			{
				// Replace at weight 0 keeps the target's own keys
				TestTrue(Case.Key + TEXT(": the target's keys stay"), GetKeyTimes(Channel) == TArray<int32>({ 0, 16000, 40000 }) && GetFloatValues(Channel) == TArray<double>({ 0.0, 20.0, 50.0 }));
				continue;
			}
			const int32 FirstKey = KeyAt(Channel, 0);
			const int32 LastKey = KeyAt(Channel, 40000);
			const int32 EndKey = KeyAt(Channel, 32800);
			if (TestTrue(Case.Key + TEXT(": the keys at 0, 32800 and 40000 are there"), FirstKey != INDEX_NONE && LastKey != INDEX_NONE && EndKey != INDEX_NONE))
			{
				TestEqual(Case.Key + TEXT(": the key before the range stays"), Channel.GetValues()[FirstKey].Value, 0.0f, 1.e-4f);
				TestEqual(Case.Key + TEXT(": the key after the range stays"), Channel.GetValues()[LastKey].Value, 50.0f, 1.e-4f);
				TestEqual(Case.Key + TEXT(": the end key has the target's value there"), Channel.GetValues()[EndKey].Value, ValueAt(Current, 32800), 1.e-3f);
			}
			if (Case.Value.bAdditive)
			{
				TestEqual(Case.Key + TEXT(": nothing jumps at the range start"), ValueAt(Channel, 8000), ValueAt(Current, 8000), 1.e-3f);
				for (int32 Tick = 0; Tick < 8000; Tick += 100)
				{
					if (!FMath::IsNearlyEqual(ValueAt(Channel, Tick), ValueAt(Current, Tick), 1.e-3f))
					{
						AddError(FString::Printf(TEXT("%s: before the range, tick %d is %f, not the target's %f"), *Case.Key, Tick, ValueAt(Channel, Tick), ValueAt(Current, Tick)));
						break;
					}
				}
			}
		}
	}
	const FUSDAnimChannel ConstantFile = MakeCurveChannel(TEXT("Location.Y"), EUSDAnimChannelType::Float, {
		{ 0, 100.0, RCIM_Constant },
		{ 12000, 120.0, RCIM_Constant },
		{ 24000, 130.0, RCIM_Constant } });
	{
		// A linear target and a file that steps at 20000: a Constant key one tick before the step holds the blend
		const FBlendSettings Settings = MakeSettings(false, 0.5);
		FMovieSceneFloatChannel Channel;
		FMovieSceneFloatChannel Current;
		FMovieSceneFloatChannel Incoming;
		MakeTarget({ { 0, 0.0, RCIM_Linear }, { 16000, 20.0, RCIM_Linear }, { 40000, 50.0, RCIM_Linear } }, Channel);
		ReplaceAndBlend(ConstantFile, Channel, Times, Settings, Current, Incoming);
		CheckBlend(TEXT("A step"), Channel, Current, Incoming, Times, Settings, 8000, 32000, 100);
		CheckBlend(TEXT("A step, one tick before it"), Channel, Current, Incoming, Times, Settings, 19999, 20000, 1);
		const int32 HoldKey = KeyAt(Channel, 19999);
		const int32 StartKey = KeyAt(Channel, 8000);
		if (TestTrue(TEXT("A step: keys at 8000 and 19999"), HoldKey != INDEX_NONE && StartKey != INDEX_NONE))
		{
			TestTrue(TEXT("A step: the key before it holds its value"), Channel.GetValues()[HoldKey].InterpMode == RCIM_Constant);
			TestTrue(TEXT("A linear and a constant segment blend linearly"), Channel.GetValues()[StartKey].InterpMode == RCIM_Linear);
		}
	}
	{
		// Both curves constant: Constant keys, with no key before a step
		const FBlendSettings Settings = MakeSettings(false, 0.5);
		FMovieSceneFloatChannel Channel;
		FMovieSceneFloatChannel Current;
		FMovieSceneFloatChannel Incoming;
		MakeTarget({ { 0, 0.0, RCIM_Constant }, { 16000, 20.0, RCIM_Constant } }, Channel);
		ReplaceAndBlend(ConstantFile, Channel, Times, Settings, Current, Incoming);
		CheckBlend(TEXT("Both constant"), Channel, Current, Incoming, Times, Settings, 8000, 32000, 100);
		TestEqual(TEXT("Both constant: no key before a step"), KeyAt(Channel, 19999), static_cast<int32>(INDEX_NONE));
		bool bAllConstant = true;
		for (const int32 Tick : { 8000, 16000, 20000 })
		{
			const int32 Index = KeyAt(Channel, Tick);
			bAllConstant &= Index != INDEX_NONE && Channel.GetValues()[Index].InterpMode == RCIM_Constant;
		}
		TestTrue(TEXT("Both constant: the keys in the range are Constant"), bAllConstant);
	}
	{
		// A rotation turned around once: weighted Replace blends within half a turn
		const FUSDAnimChannel RotationFile = MakeCurveChannel(TEXT("Rotation.X"), EUSDAnimChannelType::Float, { { 0, 10.0, RCIM_Linear }, { 24000, 10.0, RCIM_Linear } });
		const TArray<FTestKey> RotationTarget = { { 0, 350.0, RCIM_Linear }, { 40000, 350.0, RCIM_Linear } };
		FMovieSceneFloatChannel Turned;
		FMovieSceneFloatChannel Current;
		FMovieSceneFloatChannel Incoming;
		MakeTarget(RotationTarget, Turned);
		ReplaceAndBlend(RotationFile, Turned, Times, MakeSettings(false, 0.5, true), Current, Incoming);
		TestEqual(TEXT("A rotation blends the short way round"), ValueAt(Turned, 8000), 360.0f, 1.e-3f);
		FMovieSceneFloatChannel Plain;
		MakeTarget(RotationTarget, Plain);
		ReplaceAndBlend(RotationFile, Plain, Times, MakeSettings(false, 0.5), Current, Incoming);
		TestEqual(TEXT("Another channel blends the values as they are"), ValueAt(Plain, 8000), 180.0f, 1.e-3f);
	}
	{
		// Weighted file tangents: the blend matches at the keys
		const FBlendSettings Settings = MakeSettings(false, 0.5);
		const FUSDAnimChannel WeightedFile = MakeCurveChannel(TEXT("Location.Z"), EUSDAnimChannelType::Float, {
			{ 0, 0.0, RCIM_Cubic, RCTM_User, 0.0f, 0.0f, RCTWM_WeightedBoth, 0.1f, 0.1f },
			{ 16000, 10.0, RCIM_Cubic, RCTM_User, 0.0f, 0.0f, RCTWM_WeightedBoth, 0.1f, 0.1f } });
		FMovieSceneFloatChannel Channel;
		FMovieSceneFloatChannel Current;
		FMovieSceneFloatChannel Incoming;
		MakeTarget({ { 0, 0.0, RCIM_Linear }, { 40000, 40.0, RCIM_Linear } }, Channel);
		ReplaceAndBlend(WeightedFile, Channel, Times, Settings, Current, Incoming);
		for (const int32 Tick : { 8000, 24000, 32000 })
		{
			CheckBlend(FString::Printf(TEXT("Weighted tangents, key %d"), Tick), Channel, Current, Incoming, Times, Settings, Tick, Tick, 1);
		}
	}
	{
		// A target key between the last exported frame and the range end blends with Incoming's value at that frame
		const FBlendSettings Settings = MakeSettings(false, 0.5);
		TArray<FTestKey> LateTarget = CubicTarget;
		LateTarget.Insert(FTestKey{ 32400, 41.0, RCIM_Cubic, RCTM_User, 0.0f, 0.0f }, 2);
		FMovieSceneFloatChannel Channel;
		FMovieSceneFloatChannel Current;
		FMovieSceneFloatChannel Incoming;
		MakeTarget(LateTarget, Channel);
		ReplaceAndBlend(CubicFile, Channel, Times, Settings, Current, Incoming);
		TestTrue(TEXT("After the last exported frame: the target's key is kept"), KeyAt(Channel, 32400) != INDEX_NONE);
		CheckBlend(TEXT("After the last exported frame"), Channel, Current, Incoming, Times, Settings, 32400, 32400, 1);
	}
	{
		// Review Focus 1: a target that cycles into the range blends at the times its keys repeat at
		const FBlendSettings Settings = MakeSettings(false, 0.5);
		FUSDAnimChannel CycleKeys = MakeCurveChannel(TEXT("Target"), EUSDAnimChannelType::Float, {
			{ 0, 0.0, RCIM_Linear }, { 2000, 10.0, RCIM_Linear }, { 4000, 0.0, RCIM_Linear } });
		CycleKeys.PostInfinityExtrap = RCCE_Cycle;
		const FUSDAnimChannel LinearFile = MakeCurveChannel(TEXT("Location.X"), EUSDAnimChannelType::Float, { { 0, 100.0, RCIM_Linear }, { 24000, 130.0, RCIM_Linear } });
		FMovieSceneFloatChannel Channel;
		FMovieSceneFloatChannel Current;
		FMovieSceneFloatChannel Incoming;
		CopyCurve(CycleKeys, Channel);
		ReplaceAndBlend(LinearFile, Channel, Times, Settings, Current, Incoming);
		TestTrue(TEXT("A cycling target: keys where its keys repeat"), KeyAt(Channel, 10000) != INDEX_NONE && KeyAt(Channel, 12000) != INDEX_NONE && KeyAt(Channel, 14000) != INDEX_NONE);
		CheckBlend(TEXT("A cycling target"), Channel, Current, Incoming, Times, Settings, 8000, 32000, 100);
	}
	{
		// Extrapolation None cycles too, as Sequencer evaluates it
		const FBlendSettings Settings = MakeSettings(false, 0.5);
		FUSDAnimChannel NoneKeys = MakeCurveChannel(TEXT("Target"), EUSDAnimChannelType::Float, {
			{ 0, 0.0, RCIM_Linear }, { 2000, 10.0, RCIM_Linear }, { 4000, 0.0, RCIM_Linear } });
		NoneKeys.PostInfinityExtrap = RCCE_None;
		const FUSDAnimChannel LinearFile = MakeCurveChannel(TEXT("Location.X"), EUSDAnimChannelType::Float, { { 0, 100.0, RCIM_Linear }, { 24000, 130.0, RCIM_Linear } });
		FMovieSceneFloatChannel Channel;
		FMovieSceneFloatChannel Current;
		FMovieSceneFloatChannel Incoming;
		CopyCurve(NoneKeys, Channel);
		ReplaceAndBlend(LinearFile, Channel, Times, Settings, Current, Incoming);
		TestTrue(TEXT("Extrapolation None: keys where its keys repeat"), KeyAt(Channel, 10000) != INDEX_NONE && KeyAt(Channel, 12000) != INDEX_NONE);
		CheckBlend(TEXT("Extrapolation None"), Channel, Current, Incoming, Times, Settings, 8000, 32000, 100);
	}
	{
		// A target with only a default has that value everywhere
		const FBlendSettings Settings = MakeSettings(false, 0.5);
		FMovieSceneFloatChannel Channel;
		FMovieSceneFloatChannel Current;
		FMovieSceneFloatChannel Incoming;
		Channel.SetTickResolution(TickResolution);
		Channel.SetDefault(5.0f);
		ReplaceAndBlend(CubicFile, Channel, Times, Settings, Current, Incoming);
		CheckBlend(TEXT("A default only"), Channel, Current, Incoming, Times, Settings, 8000, 32000, 100);
	}
	{
		// Review Focus 2: a target with no keys and no default keeps what Replace wrote
		FMovieSceneFloatChannel Channel;
		FMovieSceneFloatChannel Current;
		FMovieSceneFloatChannel Incoming;
		Channel.SetTickResolution(TickResolution);
		ReplaceAndBlend(CubicFile, Channel, Times, MakeSettings(false, 0.5), Current, Incoming);
		TestTrue(TEXT("No value: Replace's key times"), GetKeyTimes(Channel) == GetKeyTimes(Incoming));
		TestTrue(TEXT("No value: Replace's values"), ValuesNearlyEqual(GetFloatValues(Incoming), GetFloatValues(Channel)));
	}
	{
		// Review Focus 3: Fit doubles the range, which ends at frame 70 (tick 56000)
		const FImportTimes Fitted = FImportTimes::MakeFitted(FFrameRate(24000, 1), FFrameRate(30, 1), 0, 24000, FFrameRate(24000, 1), FFrameRate(30, 1), FFrameNumber(8000), FFrameNumber(56000));
		const FBlendSettings Settings = MakeSettings(true, 1.0);
		const FUSDAnimChannel LinearFile = MakeCurveChannel(TEXT("Location.X"), EUSDAnimChannelType::Float, { { 0, 100.0, RCIM_Linear }, { 24000, 130.0, RCIM_Linear } });
		FMovieSceneFloatChannel Channel;
		FMovieSceneFloatChannel Current;
		FMovieSceneFloatChannel Incoming;
		MakeTarget({ { 0, 0.0, RCIM_Linear }, { 40000, 40.0, RCIM_Linear }, { 80000, 80.0, RCIM_Linear } }, Channel);
		ReplaceAndBlend(LinearFile, Channel, Fitted, Settings, Current, Incoming);
		CheckBlend(TEXT("Fit"), Channel, Current, Incoming, Fitted, Settings, 8000, 56000, 400);
	}
	{
		// A file channel whose only default matches the target, which has no keys in the range, writes nothing
		FUSDAnimChannel DefaultOnly;
		DefaultOnly.Type = EUSDAnimChannelType::Float;
		DefaultOnly.bHasDefaultValue = true;
		DefaultOnly.DefaultValue = 0.0;
		FMovieSceneFloatChannel Channel;
		Channel.SetDefault(0.0f);
		Channel.GetData().AddKey(FFrameNumber(40000), LinearKey(0.0f));
		bool bWritten = true;
		ReplaceRangeKeys(DefaultOnly, Channel, Times, &bWritten);
		TestFalse(TEXT("Replace reports that it wrote nothing"), bWritten);
	}
	{
		// Bool: Additive and weight 0 leave the target's keys, Replace above weight 0 writes the file's
		const FUSDAnimChannel FileBool = MakeDiscreteChannel(TEXT("IK"), EUSDAnimChannelType::Bool, { 4000, 20000 }, { 0.0, 1.0 });
		const auto MakeBoolTarget = [](FMovieSceneBoolChannel& OutChannel)
		{
			OutChannel.GetData().AddKey(FFrameNumber(0), true);
			OutChannel.GetData().AddKey(FFrameNumber(16000), false);
			OutChannel.GetData().AddKey(FFrameNumber(40000), true);
		};
		FMovieSceneBoolChannel Additive;
		MakeBoolTarget(Additive);
		BlendDiscreteRangeKeys(FileBool, Additive, Times, MakeSettings(true, 1.0));
		TestTrue(TEXT("Additive leaves a bool channel"), GetKeyTimes(Additive) == TArray<int32>({ 0, 16000, 40000 }));
		FMovieSceneBoolChannel Unweighted;
		MakeBoolTarget(Unweighted);
		BlendDiscreteRangeKeys(FileBool, Unweighted, Times, MakeSettings(false, 0.0));
		TestTrue(TEXT("Replace at weight 0 leaves a bool channel"), GetKeyTimes(Unweighted) == TArray<int32>({ 0, 16000, 40000 }));
		FMovieSceneBoolChannel Weighted;
		MakeBoolTarget(Weighted);
		BlendDiscreteRangeKeys(FileBool, Weighted, Times, MakeSettings(false, 0.5));
		TestTrue(TEXT("Replace above weight 0 writes the file's bool keys"), GetKeyTimes(Weighted) == TArray<int32>({ 0, 8000, 12000, 28000, 32800, 40000 }));
		const TArray<bool> ExpectedValues = { true, false, false, true, false, true };
		TestTrue(TEXT("Replace above weight 0 takes the file's values"), TArray<bool>(Weighted.GetValues()) == ExpectedValues);
	}
	return true;
}

namespace UE::SequencerAnimUSD::Tests::ImportTestsPrivate
{
	/** Checks Out[Axis](t) == sum of R(Axis, j) * In[j](t) + T[Axis] from From to To in steps of Step ticks, to 1e-3; kept times compare with In[Axis](t). */
	void CheckMoved(FAutomationTestBase& Test, const TCHAR* Name, TConstArrayView<const FUSDAnimChannel*> In, TConstArrayView<FUSDAnimChannel> Out,
		const FQuat& Rotation, const FVector& Translation, int32 From, int32 To, int32 Step, TFunctionRef<bool(int32)> IsKept)
	{
		const FFrameRate TickResolution(24000, 1);
		TArray<FMovieSceneDoubleChannel> InCurves;
		TArray<FMovieSceneDoubleChannel> OutCurves;
		InCurves.SetNum(3);
		OutCurves.SetNum(3);
		for (int32 Axis = 0; Axis < 3; ++Axis)
		{
			InCurves[Axis].SetTickResolution(TickResolution);
			OutCurves[Axis].SetTickResolution(TickResolution);
			CopyToChannel(*In[Axis], InCurves[Axis]);
			CopyToChannel(Out[Axis], OutCurves[Axis]);
		}
		for (int32 Axis = 0; Axis < 3; ++Axis)
		{
			for (int32 Time = From; Time <= To; Time += Step)
			{
				FVector Source = FVector::ZeroVector;
				for (int32 Term = 0; Term < 3; ++Term)
				{
					double Value = 0.0;
					InCurves[Term].Evaluate(FFrameTime(Time), Value);
					Source[Term] = Value;
				}
				const double Expected = IsKept(Time) ? Source[Axis] : (Rotation.RotateVector(Source) + Translation)[Axis];
				double Actual = 0.0;
				OutCurves[Axis].Evaluate(FFrameTime(Time), Actual);
				if (!FMath::IsNearlyEqual(Expected, Actual, 1.e-3))
				{
					Test.AddError(FString::Printf(TEXT("%s: axis %d at tick %d is %f, expected %f"), Name, Axis, Time, Actual, Expected));
					return;
				}
			}
		}
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDMoveKeysTest,
	"Plugins.SequencerAnimUSD.Import.MoveKeys",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

/**
 * Moves a control's three location channels by turns, a tilt and a half turn, and checks the written curves against the source curves moved, at and
 * between keys: key times, steps, linear and constant segments, a one-term sum keeping its keys, kept times, extrapolation, defaults and the offset.
 */
bool FSequencerAnimUSDMoveKeysTest::RunTest(const FString& Parameters)
{
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests;
	using namespace UE::SequencerAnimUSD::Tests::ImportTestsPrivate;

	const FFrameRate TickResolution(24000, 1);
	const auto NeverKept = [](int32)
	{
		return false;
	};
	const auto Key = [](int32 Time, double Value, ERichCurveInterpMode InterpMode, float Tangent)
	{
		FTestKey TestKey;
		TestKey.Time = Time;
		TestKey.Value = Value;
		TestKey.InterpMode = InterpMode;
		TestKey.ArriveTangent = Tangent;
		TestKey.LeaveTangent = Tangent;
		return TestKey;
	};
	const auto AboutZ = [](double Degrees)
	{
		return FQuat(FVector::ZAxisVector, FMath::DegreesToRadians(Degrees));
	};
	const FUSDAnimChannel X = MakeCurveChannel(TEXT("Box.Location.X"), EUSDAnimChannelType::Float,
		{ Key(0, 0.0, RCIM_Cubic, 0.002f), Key(12000, 100.0, RCIM_Cubic, 0.01f), Key(24000, 300.0, RCIM_Cubic, 0.0f) });
	const FUSDAnimChannel Y = MakeCurveChannel(TEXT("Box.Location.Y"), EUSDAnimChannelType::Float,
		{ Key(0, 0.0, RCIM_Linear, 0.0f), Key(6000, 20.0, RCIM_Linear, 0.0f), Key(24000, 0.0, RCIM_Linear, 0.0f) });
	const FUSDAnimChannel Z = MakeCurveChannel(TEXT("Box.Location.Z"), EUSDAnimChannelType::Float,
		{ Key(0, 5.0, RCIM_Linear, 0.0f), Key(24000, 5.0, RCIM_Linear, 0.0f) });
	const TArray<const FUSDAnimChannel*> In = { &X, &Y, &Z };
	TArray<FUSDAnimChannel> Out;
	Out.SetNum(3);

	// M1: a turn mixes X and Y at the keys of both; Z keeps its keys
	{
		const FQuat Rotation = AboutZ(30.0);
		const FVector Translation(100.0, 50.0, 0.0);
		MoveLocationChannels(In, Rotation, Translation, TickResolution, true, NeverKept, Out);
		CheckMoved(*this, TEXT("M1 turn"), In, Out, Rotation, Translation, 0, 24000, 100, NeverKept);
		TestTrue(TEXT("M1 X is keyed at the keys of X and Y"), Out[0].Times == TArray<int32>({ 0, 6000, 12000, 24000 }));
		TestTrue(TEXT("M1 Y is keyed at the keys of X and Y"), Out[1].Times == TArray<int32>({ 0, 6000, 12000, 24000 }));
		TestTrue(TEXT("M1 Z keeps its keys"), Out[2].Times == Z.Times);
		TestTrue(TEXT("M1 Z keeps its values"), Out[2].Values == Z.Values);
	}
	// M1b: a quarter turn takes each of X and Y from the other alone
	{
		const FQuat Rotation = AboutZ(90.0);
		MoveLocationChannels(In, Rotation, FVector::ZeroVector, TickResolution, true, NeverKept, Out);
		CheckMoved(*this, TEXT("M1b quarter turn"), In, Out, Rotation, FVector::ZeroVector, 0, 24000, 100, NeverKept);
		TestTrue(TEXT("M1b X is keyed at Y's keys"), Out[0].Times == Y.Times);
		TestTrue(TEXT("M1b Y is keyed at X's keys"), Out[1].Times == X.Times);
	}
	// M2: a tilt about X leaves X as it is
	{
		const FQuat Rotation(FVector::XAxisVector, FMath::DegreesToRadians(30.0));
		MoveLocationChannels(In, Rotation, FVector::ZeroVector, TickResolution, true, NeverKept, Out);
		CheckMoved(*this, TEXT("M2 tilt"), In, Out, Rotation, FVector::ZeroVector, 0, 24000, 100, NeverKept);
		TestTrue(TEXT("M2 X keeps its keys"), Out[0].Times == X.Times);
		TestTrue(TEXT("M2 X keeps its tangents"), Out[0].ArriveTangents == X.ArriveTangents);
	}
	// M3: a step in X holds the sum one tick before it
	{
		const FUSDAnimChannel StepX = MakeCurveChannel(TEXT("Box.Location.X"), EUSDAnimChannelType::Float,
			{ Key(0, 0.0, RCIM_Constant, 0.0f), Key(12000, 10.0, RCIM_Constant, 0.0f), Key(24000, 10.0, RCIM_Constant, 0.0f) });
		const FUSDAnimChannel RampY = MakeCurveChannel(TEXT("Box.Location.Y"), EUSDAnimChannelType::Float,
			{ Key(0, 0.0, RCIM_Linear, 0.0f), Key(24000, 24.0, RCIM_Linear, 0.0f) });
		const TArray<const FUSDAnimChannel*> StepIn = { &StepX, &RampY, &Z };
		const FQuat Rotation = AboutZ(30.0);
		MoveLocationChannels(StepIn, Rotation, FVector::ZeroVector, TickResolution, true, NeverKept, Out);
		CheckMoved(*this, TEXT("M3 step"), StepIn, Out, Rotation, FVector::ZeroVector, 0, 24000, 100, NeverKept);
		CheckMoved(*this, TEXT("M3 step edges"), StepIn, Out, Rotation, FVector::ZeroVector, 11999, 12000, 1, NeverKept);
		const int32 HeldIndex = Out[1].Times.Find(11999);
		TestTrue(TEXT("M3 Y has a Constant key one tick before the step"), HeldIndex != INDEX_NONE && Out[1].InterpModes[HeldIndex] == static_cast<uint8>(RCIM_Constant));
	}
	// M4: linear and constant segments sum to linear ones
	{
		const FUSDAnimChannel LinearX = MakeCurveChannel(TEXT("Box.Location.X"), EUSDAnimChannelType::Float,
			{ Key(0, 0.0, RCIM_Linear, 0.0f), Key(24000, 10.0, RCIM_Linear, 0.0f) });
		const FUSDAnimChannel ConstantY = MakeCurveChannel(TEXT("Box.Location.Y"), EUSDAnimChannelType::Float,
			{ Key(0, 3.0, RCIM_Constant, 0.0f), Key(24000, 3.0, RCIM_Constant, 0.0f) });
		const TArray<const FUSDAnimChannel*> MixedIn = { &LinearX, &ConstantY, &Z };
		const FQuat Rotation = AboutZ(45.0);
		MoveLocationChannels(MixedIn, Rotation, FVector::ZeroVector, TickResolution, true, NeverKept, Out);
		CheckMoved(*this, TEXT("M4 linear and constant"), MixedIn, Out, Rotation, FVector::ZeroVector, 0, 24000, 100, NeverKept);
		TestTrue(TEXT("M4 X's first key is Linear"), !Out[0].InterpModes.IsEmpty() && Out[0].InterpModes[0] == static_cast<uint8>(RCIM_Linear));
	}
	// M5: no turn keeps every key and only offsets the values
	{
		const FVector Translation(1.0, 2.0, 3.0);
		MoveLocationChannels(In, FQuat::Identity, Translation, TickResolution, true, NeverKept, Out);
		CheckMoved(*this, TEXT("M5 one term"), In, Out, FQuat::Identity, Translation, 0, 24000, 100, NeverKept);
		for (int32 Axis = 0; Axis < 3; ++Axis)
		{
			TestTrue(FString::Printf(TEXT("M5 axis %d keeps its key times"), Axis), Out[Axis].Times == In[Axis]->Times);
			TestTrue(FString::Printf(TEXT("M5 axis %d keeps its interpolation"), Axis), Out[Axis].InterpModes == In[Axis]->InterpModes);
			TestTrue(FString::Printf(TEXT("M5 axis %d keeps its tangents"), Axis), Out[Axis].LeaveTangents == In[Axis]->LeaveTangents);
		}
	}
	// M6: a half turn negates X and Y on their own keys
	{
		const FQuat Rotation = AboutZ(180.0);
		MoveLocationChannels(In, Rotation, FVector::ZeroVector, TickResolution, true, NeverKept, Out);
		CheckMoved(*this, TEXT("M6 half turn"), In, Out, Rotation, FVector::ZeroVector, 0, 24000, 100, NeverKept);
		TestTrue(TEXT("M6 X keeps its key times"), Out[0].Times == X.Times);
		TestTrue(TEXT("M6 X's values and tangents are negated"), Out[0].Values.Num() == 3 && FMath::IsNearlyEqual(Out[0].Values[1], -100.0, 1.e-6)
			&& FMath::IsNearlyEqual(Out[0].ArriveTangents[1], -0.01f, 1.e-6f));
	}
	// M7: kept times keep each channel's own value
	{
		const auto KeptBetween = [](int32 Time)
		{
			return Time >= 6000 && Time <= 12000;
		};
		const FQuat Rotation = AboutZ(90.0);
		MoveLocationChannels(In, Rotation, FVector::ZeroVector, TickResolution, true, KeptBetween, Out);
		for (const int32 Time : { 0, 6000, 12000, 24000 })
		{
			CheckMoved(*this, TEXT("M7 kept"), In, Out, Rotation, FVector::ZeroVector, Time, Time, 1, KeptBetween);
		}
	}
	// M8: a sum cycles only when its channels cycle over the same keys
	{
		FUSDAnimChannel CycleX = MakeCurveChannel(TEXT("Box.Location.X"), EUSDAnimChannelType::Float, { Key(0, 0.0, RCIM_Linear, 0.0f), Key(12000, 10.0, RCIM_Linear, 0.0f) });
		FUSDAnimChannel CycleY = CycleX;
		CycleX.PostInfinityExtrap = RCCE_Cycle;
		CycleY.PostInfinityExtrap = RCCE_Cycle;
		const TArray<const FUSDAnimChannel*> CycleIn = { &CycleX, &CycleY, &Z };
		MoveLocationChannels(CycleIn, AboutZ(30.0), FVector::ZeroVector, TickResolution, true, NeverKept, Out);
		TestTrue(TEXT("M8 X cycles"), Out[0].PostInfinityExtrap == RCCE_Cycle);
		CycleY = MakeCurveChannel(TEXT("Box.Location.Y"), EUSDAnimChannelType::Float, { Key(0, 0.0, RCIM_Linear, 0.0f), Key(6000, 10.0, RCIM_Linear, 0.0f) });
		CycleY.PostInfinityExtrap = RCCE_Cycle;
		MoveLocationChannels(CycleIn, AboutZ(30.0), FVector::ZeroVector, TickResolution, true, NeverKept, Out);
		TestTrue(TEXT("M8 X holds after cycles over other keys"), Out[0].PostInfinityExtrap == RCCE_Constant);
	}
	// M9: defaults move as values do
	{
		FUSDAnimChannel DefaultX;
		DefaultX.Name = TEXT("Box.Location.X");
		DefaultX.bHasDefaultValue = true;
		DefaultX.DefaultValue = 4.0;
		FUSDAnimChannel DefaultY = DefaultX;
		DefaultY.Name = TEXT("Box.Location.Y");
		DefaultY.DefaultValue = 0.0;
		FUSDAnimChannel NoDefaultZ;
		NoDefaultZ.Name = TEXT("Box.Location.Z");
		const TArray<const FUSDAnimChannel*> DefaultIn = { &DefaultX, &DefaultY, &NoDefaultZ };
		MoveLocationChannels(DefaultIn, AboutZ(90.0), FVector::ZeroVector, TickResolution, true, NeverKept, Out);
		TestTrue(TEXT("M9 Y takes X's default and has no keys"), Out[1].bHasDefaultValue && FMath::IsNearlyEqual(Out[1].DefaultValue, 4.0, 1.e-6) && Out[1].Times.IsEmpty());
	}
	// M10: an offset keeps tangents and kept keys
	{
		FUSDAnimChannel Channel = MakeCurveChannel(TEXT("Box.Rotation.Z"), EUSDAnimChannelType::Float,
			{ Key(0, 10.0, RCIM_Cubic, 0.001f), Key(12000, 20.0, RCIM_Cubic, 0.001f) });
		OffsetChannel(Channel, 90.0, [](int32 Time)
		{
			return Time == 12000;
		});
		TestTrue(TEXT("M10 values"), Channel.Values == TArray<double>({ 100.0, 20.0 }));
		TestTrue(TEXT("M10 tangents"), Channel.ArriveTangents == TArray<float>({ 0.001f, 0.001f }));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDImportTransformTrackTest,
	"Plugins.SequencerAnimUSD.Import.TransformTrack",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

/** Exports a keyed Transform track, imports it onto the binding after deleting the track, then inserts it again. */
bool FSequencerAnimUSDImportTransformTrackTest::RunTest(const FString& Parameters)
{
#if USE_USD_SDK
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests::ImportTestsPrivate;

	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	TestNotNull(TEXT("Editor world"), World);
	if (!World)
	{
		return false;
	}
	const Tests::FEditorWorldDirtyGuard DirtyGuard(World);
	AStaticMeshActor* Actor = World->SpawnActor<AStaticMeshActor>();
	TestNotNull(TEXT("Actor spawned"), Actor);
	if (!Actor)
	{
		return false;
	}
	ON_SCOPE_EXIT
	{
		World->DestroyActor(Actor);
	};
	Actor->SetActorLabel(TEXT("USDAnimImportActor"));
	Actor->GetStaticMeshComponent()->SetMobility(EComponentMobility::Movable);

	// Location.X goes linearly from 0 to 100 over one second at 30 fps
	const TStrongObjectPtr<ULevelSequence> Sequence(NewObject<ULevelSequence>(GetTransientPackage(), NAME_None, RF_Transient));
	Sequence->Initialize();
	UMovieScene* MovieScene = Sequence->GetMovieScene();
	MovieScene->SetDisplayRate(FFrameRate(30, 1));
	const FFrameNumber OneSecond = MovieScene->GetTickResolution().AsFrameNumber(1.0);
	MovieScene->SetPlaybackRange(FFrameNumber(0), OneSecond.Value);
	const FGuid BindingGuid = MovieScene->AddPossessable(Actor->GetActorLabel(), Actor->GetClass());
	Sequence->BindPossessableObject(BindingGuid, *Actor, World);

	UMovieScene3DTransformTrack* Track = MovieScene->AddTrack<UMovieScene3DTransformTrack>(BindingGuid);
	TestNotNull(TEXT("Transform track"), Track);
	if (!Track)
	{
		return false;
	}
	UMovieScene3DTransformSection* Section = Cast<UMovieScene3DTransformSection>(Track->CreateNewSection());
	TestNotNull(TEXT("Transform section"), Section);
	if (!Section)
	{
		return false;
	}
	Track->AddSection(*Section);
	Section->SetRange(TRange<FFrameNumber>::All());
	FMovieSceneDoubleChannel* LocationX = Section->GetChannelProxy().GetChannel<FMovieSceneDoubleChannel>(0);
	TestNotNull(TEXT("Location.X channel"), LocationX);
	if (!LocationX)
	{
		return false;
	}
	FMovieSceneDoubleValue StartValue(0.0);
	StartValue.InterpMode = RCIM_Linear;
	FMovieSceneDoubleValue EndValue(100.0);
	EndValue.InterpMode = RCIM_Linear;
	LocationX->GetData().AddKey(FFrameNumber(0), StartValue);
	LocationX->GetData().AddKey(OneSecond, EndValue);

	FExportRequest ExportRequest;
	ExportRequest.World = World;
	ExportRequest.Sequence = Sequence.Get();
	ExportRequest.Bindings = { BindingGuid };
	const FString FilePath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDImport-"), TEXT(".usda"));
	ON_SCOPE_EXIT
	{
		IFileManager::Get().Delete(*FilePath);
	};
	const FUSDAnimResult ExportResult = ExportToFile(ExportRequest, FilePath);
	if (!TestTrue(TEXT("Export succeeded"), ExportResult.bSuccess))
	{
		return false;
	}

	FImportRequest ImportRequest;
	ImportRequest.World = World;
	ImportRequest.Sequence = Sequence.Get();
	ImportRequest.TargetBindings = { BindingGuid };
	ImportRequest.Options.ImportTime = EUSDAnimImportTime::SpecifiedFrame;
	ImportRequest.Options.SpecifiedFrame = FFrameNumber(0);
	ImportRequest.Options.bImportRelative = false;

	// The same file with a section timecode
	const FString TimecodePath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDImport-"), TEXT(".usda"));
	ON_SCOPE_EXIT
	{
		IFileManager::Get().Delete(*TimecodePath);
	};
	{
		FUSDAnimFile TimecodeFile;
		FUSDAnimMessages TimecodeMessages;
		bool bTimecodeFile = ReadFile(FilePath, TimecodeFile, TimecodeMessages) && TimecodeFile.Characters.Num() == 1 && TimecodeFile.Characters[0].Components.Num() == 1
			&& TimecodeFile.Characters[0].Components[0].Tracks.Num() == 1 && TimecodeFile.Characters[0].Components[0].Tracks[0].Sections.Num() == 1;
		if (bTimecodeFile)
		{
			FUSDAnimSection& FileSection = TimecodeFile.Characters[0].Components[0].Tracks[0].Sections[0];
			FileSection.bHasTimecode = true;
			FileSection.Timecode = FTimecode(1, 2, 3, 4, false);
			bTimecodeFile = WriteFile(TimecodeFile, TimecodePath, TimecodeMessages);
		}
		if (!TestTrue(TEXT("The file with a section timecode is written"), bTimecodeFile))
		{
			return false;
		}
	}

	// The preview reports the track it would create and changes nothing
	MovieScene->RemoveTrack(*Track);
	FImportRequest PreviewRequest = ImportRequest;
	PreviewRequest.bPreviewOnly = true;
	const FUSDAnimResult Preview = ImportFromFile(PreviewRequest, FilePath);
	TestTrue(TEXT("Preview succeeded"), Preview.bSuccess);
	TestTrue(TEXT("Preview pairs the character"), Preview.Match.Characters.Num() == 1 && Preview.Match.Characters[0].TargetBinding == BindingGuid);
	TestTrue(TEXT("Preview will create the Transform track"), Preview.Match.Entries.ContainsByPredicate([](const FUSDAnimMatchEntry& Entry)
	{
		return Entry.Label == TEXT("Transform") && Entry.Status == EUSDAnimMatchStatus::WillCreate;
	}));
	TestNull(TEXT("Preview adds no track"), MovieScene->FindTrack<UMovieScene3DTransformTrack>(BindingGuid));

	// A section the import creates takes the file's timecode
	{
		const FUSDAnimResult TimecodeImport = ImportFromFile(ImportRequest, TimecodePath);
		TestTrue(TEXT("The import with a timecode succeeded"), TimecodeImport.bSuccess);
		UMovieScene3DTransformTrack* TimecodeTrack = MovieScene->FindTrack<UMovieScene3DTransformTrack>(BindingGuid);
		const UMovieSceneSection* TimecodeSection = TimecodeTrack && TimecodeTrack->GetAllSections().Num() == 1 ? TimecodeTrack->GetAllSections()[0] : nullptr;
		TestTrue(TEXT("The created section takes the file's timecode"), TimecodeSection && TimecodeSection->TimecodeSource.Timecode == FTimecode(1, 2, 3, 4, false));
		if (TimecodeTrack)
		{
			MovieScene->RemoveTrack(*TimecodeTrack);
		}

		// At 60 fps the timecode labels the same time: 01:02:03:04 at 30 fps is 01:02:03:08
		MovieScene->SetDisplayRate(FFrameRate(60, 1));
		const FUSDAnimResult RateImport = ImportFromFile(ImportRequest, TimecodePath);
		MovieScene->SetDisplayRate(FFrameRate(30, 1));
		TestTrue(TEXT("The import at 60 fps succeeded"), RateImport.bSuccess);
		UMovieScene3DTransformTrack* RateTrack = MovieScene->FindTrack<UMovieScene3DTransformTrack>(BindingGuid);
		const UMovieSceneSection* RateSection = RateTrack && RateTrack->GetAllSections().Num() == 1 ? RateTrack->GetAllSections()[0] : nullptr;
		TestTrue(TEXT("At 60 fps the created section's timecode counts 60 fps frames"), RateSection && RateSection->TimecodeSource.Timecode == FTimecode(1, 2, 3, 8, false));
		if (RateTrack)
		{
			MovieScene->RemoveTrack(*RateTrack);
		}
	}

	// Onto the binding without its track: the track and section are created with every key
	const FUSDAnimResult Imported = ImportFromFile(ImportRequest, FilePath);
	for (const FString& Error : Imported.Messages.Errors)
	{
		AddError(Error);
	}
	TestTrue(TEXT("Import succeeded"), Imported.bSuccess);
	UMovieScene3DTransformTrack* ImportedTrack = MovieScene->FindTrack<UMovieScene3DTransformTrack>(BindingGuid);
	TestNotNull(TEXT("Imported track"), ImportedTrack);
	if (!ImportedTrack || !TestEqual(TEXT("Imported sections"), ImportedTrack->GetAllSections().Num(), 1))
	{
		return false;
	}
	UMovieScene3DTransformSection* ImportedSection = Cast<UMovieScene3DTransformSection>(ImportedTrack->GetAllSections()[0]);
	TestNotNull(TEXT("Imported section"), ImportedSection);
	if (!ImportedSection)
	{
		return false;
	}
	FMovieSceneDoubleChannel* ImportedX = ImportedSection->GetChannelProxy().GetChannel<FMovieSceneDoubleChannel>(0);
	TestNotNull(TEXT("Imported Location.X"), ImportedX);
	if (!ImportedX)
	{
		return false;
	}
	if (!TestTrue(TEXT("Imported key times"), GetKeyTimes(*ImportedX) == TArray<int32>({ 0, OneSecond.Value })))
	{
		return false;
	}
	TestTrue(TEXT("Imported key values"), ValuesNearlyEqual({ 0.0, 100.0 }, GetDoubleValues(*ImportedX)));
	TestTrue(TEXT("Imported interpolation"), ImportedX->GetValues()[0].InterpMode == RCIM_Linear);
	TestTrue(TEXT("Imported range"), ImportedSection->GetRange() == TRange<FFrameNumber>::All());

	// Again at frame 0, from the file with a timecode: the section's keys move 31 frames later and the file's keys go in front of them
	ImportedSection->TimecodeSource = FMovieSceneTimecodeSource(FTimecode(5, 0, 0, 0, false));
	const FUSDAnimResult Inserted = ImportFromFile(ImportRequest, TimecodePath);
	TestTrue(TEXT("Insert succeeded"), Inserted.bSuccess);
	TestEqual(TEXT("Insert reuses the section"), ImportedTrack->GetAllSections().Num(), 1);
	TestTrue(TEXT("An existing section keeps its own timecode"), ImportedSection->TimecodeSource.Timecode == FTimecode(5, 0, 0, 0, false));
	const int32 Length = OneSecond.Value + FFrameRate::TransformTime(FFrameTime(1), FFrameRate(30, 1), MovieScene->GetTickResolution()).RoundToFrame().Value;
	const TArray<int32> ExpectedTimes = { 0, OneSecond.Value, Length, Length + OneSecond.Value };
	const TArray<int32> InsertedTimes = GetKeyTimes(*ImportedX);
	if (!TestTrue(TEXT("Inserted key times"), InsertedTimes == ExpectedTimes))
	{
		AddInfo(FString::Printf(TEXT("Keys: %s"), *Describe(InsertedTimes, GetDoubleValues(*ImportedX))));
	}
	TestTrue(TEXT("Inserted key values"), ValuesNearlyEqual({ 0.0, 100.0, 0.0, 100.0 }, GetDoubleValues(*ImportedX)));
	FMovieSceneDoubleChannel* ImportedY = ImportedSection->GetChannelProxy().GetChannel<FMovieSceneDoubleChannel>(1);
	TestTrue(TEXT("An unanimated channel gets no keys"), ImportedY && ImportedY->GetNumKeys() == 0);

	// Baked keys inserted at frame 15, where Location.X is 50: after the inserted range the section resumes from 50, then plays its own keys
	FImportRequest BakedRequest = ImportRequest;
	BakedRequest.Options.SpecifiedFrame = FFrameNumber(15);
	BakedRequest.Options.bPreferBakedTransforms = true;
	const FUSDAnimResult BakedInsert = ImportFromFile(BakedRequest, FilePath);
	TestTrue(TEXT("Baked insert succeeded"), BakedInsert.bSuccess);
	const int32 BakedStart = FFrameRate::TransformTime(FFrameTime(15), FFrameRate(30, 1), MovieScene->GetTickResolution()).RoundToFrame().Value;
	const TArray<int32> BakedTimes = GetKeyTimes(*ImportedX);
	const int32 EndKeyIndex = BakedTimes.Find(BakedStart + Length);
	if (TestTrue(TEXT("The baked insert keys where the inserted range ends"), EndKeyIndex != INDEX_NONE))
	{
		TestEqual(TEXT("That key has the section's value at frame 15 from before the insert"), ImportedX->GetValues()[EndKeyIndex].Value, 50.0, 1.e-3);
	}
	else
	{
		AddInfo(FString::Printf(TEXT("Keys: %s"), *Describe(BakedTimes, GetDoubleValues(*ImportedX))));
	}
	return true;
#else
	return true;
#endif // USE_USD_SDK
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDImportRelativeTest,
	"Plugins.SequencerAnimUSD.Import.Relative",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

/** Imports a Transform track exported at the origin onto the actor standing at X = 500: relative onto the cleared binding, relative again with Insert, then absolute. */
bool FSequencerAnimUSDImportRelativeTest::RunTest(const FString& Parameters)
{
#if USE_USD_SDK
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests::ImportTestsPrivate;

	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	TestNotNull(TEXT("Editor world"), World);
	if (!World)
	{
		return false;
	}
	const Tests::FEditorWorldDirtyGuard DirtyGuard(World);
	AStaticMeshActor* Actor = World->SpawnActor<AStaticMeshActor>();
	TestNotNull(TEXT("Actor spawned"), Actor);
	if (!Actor)
	{
		return false;
	}
	ON_SCOPE_EXIT
	{
		World->DestroyActor(Actor);
	};
	Actor->SetActorLabel(TEXT("USDAnimRelativeActor"));
	Actor->GetStaticMeshComponent()->SetMobility(EComponentMobility::Movable);

	// Location.X goes linearly from 0 to 100 over one second at 30 fps
	const TStrongObjectPtr<ULevelSequence> Sequence(NewObject<ULevelSequence>(GetTransientPackage(), NAME_None, RF_Transient));
	Sequence->Initialize();
	UMovieScene* MovieScene = Sequence->GetMovieScene();
	MovieScene->SetDisplayRate(FFrameRate(30, 1));
	const FFrameNumber OneSecond = MovieScene->GetTickResolution().AsFrameNumber(1.0);
	MovieScene->SetPlaybackRange(FFrameNumber(0), OneSecond.Value);
	const FGuid BindingGuid = MovieScene->AddPossessable(Actor->GetActorLabel(), Actor->GetClass());
	Sequence->BindPossessableObject(BindingGuid, *Actor, World);
	UMovieScene3DTransformTrack* Track = MovieScene->AddTrack<UMovieScene3DTransformTrack>(BindingGuid);
	UMovieScene3DTransformSection* Section = Track ? Cast<UMovieScene3DTransformSection>(Track->CreateNewSection()) : nullptr;
	TestNotNull(TEXT("Transform section"), Section);
	if (!Track || !Section)
	{
		return false;
	}
	Track->AddSection(*Section);
	Section->SetRange(TRange<FFrameNumber>::All());
	FMovieSceneDoubleChannel* LocationX = Section->GetChannelProxy().GetChannel<FMovieSceneDoubleChannel>(0);
	TestNotNull(TEXT("Location.X channel"), LocationX);
	if (!LocationX)
	{
		return false;
	}
	FMovieSceneDoubleValue StartValue(0.0);
	StartValue.InterpMode = RCIM_Linear;
	FMovieSceneDoubleValue EndValue(100.0);
	EndValue.InterpMode = RCIM_Linear;
	LocationX->GetData().AddKey(FFrameNumber(0), StartValue);
	LocationX->GetData().AddKey(OneSecond, EndValue);

	FExportRequest ExportRequest;
	ExportRequest.World = World;
	ExportRequest.Sequence = Sequence.Get();
	ExportRequest.Bindings = { BindingGuid };
	const FString FilePath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDRelative-"), TEXT(".usda"));
	ON_SCOPE_EXIT
	{
		IFileManager::Get().Delete(*FilePath);
	};
	if (!TestTrue(TEXT("Export succeeded"), ExportToFile(ExportRequest, FilePath).bSuccess))
	{
		return false;
	}

	FImportRequest ImportRequest;
	ImportRequest.World = World;
	ImportRequest.Sequence = Sequence.Get();
	ImportRequest.TargetBindings = { BindingGuid };
	ImportRequest.Options.ImportTime = EUSDAnimImportTime::SpecifiedFrame;
	ImportRequest.Options.SpecifiedFrame = FFrameNumber(0);
	TestTrue(TEXT("Import Relative is on by default"), ImportRequest.Options.bImportRelative);

	const auto ImportedLocationX = [this, MovieScene, &BindingGuid](const FUSDAnimResult& Imported) -> FMovieSceneDoubleChannel*
	{
		for (const FString& Error : Imported.Messages.Errors)
		{
			AddError(Error);
		}
		TestTrue(TEXT("Import succeeded"), Imported.bSuccess);
		UMovieScene3DTransformTrack* ImportedTrack = MovieScene->FindTrack<UMovieScene3DTransformTrack>(BindingGuid);
		UMovieSceneSection* ImportedSection = ImportedTrack && ImportedTrack->GetAllSections().Num() == 1 ? ImportedTrack->GetAllSections()[0] : nullptr;
		return ImportedSection ? ImportedSection->GetChannelProxy().GetChannel<FMovieSceneDoubleChannel>(0) : nullptr;
	};

	// Onto the cleared binding, with the actor standing at X = 500: the keys start from there
	MovieScene->RemoveTrack(*Track);
	Actor->SetActorLocation(FVector(500.0, 0.0, 0.0));
	FMovieSceneDoubleChannel* RelativeX = ImportedLocationX(ImportFromFile(ImportRequest, FilePath));
	TestNotNull(TEXT("Relative Location.X"), RelativeX);
	if (!RelativeX)
	{
		return false;
	}
	TestTrue(TEXT("Relative key times"), GetKeyTimes(*RelativeX) == TArray<int32>({ 0, OneSecond.Value }));
	TestTrue(TEXT("Relative key values"), ValuesNearlyEqual({ 500.0, 600.0 }, GetDoubleValues(*RelativeX)));
	TestTrue(TEXT("Relative keys keep their interpolation"), RelativeX->GetNumKeys() > 0 && RelativeX->GetValues()[0].InterpMode == RCIM_Linear);

	// Inserted at frame 0 of that section: the inserted keys start from its value there, 500
	FMovieSceneDoubleChannel* InsertedX = ImportedLocationX(ImportFromFile(ImportRequest, FilePath));
	TestNotNull(TEXT("Inserted Location.X"), InsertedX);
	if (!InsertedX)
	{
		return false;
	}
	const int32 Length = OneSecond.Value + FFrameRate::TransformTime(FFrameTime(1), FFrameRate(30, 1), MovieScene->GetTickResolution()).RoundToFrame().Value;
	const TArray<int32> InsertedTimes = GetKeyTimes(*InsertedX);
	if (!TestTrue(TEXT("Inserted key times"), InsertedTimes == TArray<int32>({ 0, OneSecond.Value, Length, Length + OneSecond.Value })))
	{
		AddInfo(FString::Printf(TEXT("Keys: %s"), *Describe(InsertedTimes, GetDoubleValues(*InsertedX))));
	}
	TestTrue(TEXT("Inserted key values"), ValuesNearlyEqual({ 500.0, 600.0, 500.0, 600.0 }, GetDoubleValues(*InsertedX)));

	// With Import Relative off, the file's values as they are
	UMovieScene3DTransformTrack* ImportedTrack = MovieScene->FindTrack<UMovieScene3DTransformTrack>(BindingGuid);
	if (ImportedTrack)
	{
		MovieScene->RemoveTrack(*ImportedTrack);
	}
	ImportRequest.Options.bImportRelative = false;
	FMovieSceneDoubleChannel* AbsoluteX = ImportedLocationX(ImportFromFile(ImportRequest, FilePath));
	TestNotNull(TEXT("Absolute Location.X"), AbsoluteX);
	TestTrue(TEXT("Absolute key values"), AbsoluteX && ValuesNearlyEqual({ 0.0, 100.0 }, GetDoubleValues(*AbsoluteX)));
	return true;
#else
	return true;
#endif // USE_USD_SDK
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDImportAnimLayersTest,
	"Plugins.SequencerAnimUSD.Import.AnimLayers",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

/**
 * Exports a Transform track with an Override anim layer from Sequencer, then imports it after deleting the layer and the track. Imports it again as
 * if from another sequence, which gives the binding a new layer.
 */
bool FSequencerAnimUSDImportAnimLayersTest::RunTest(const FString& Parameters)
{
#if USE_USD_SDK
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests::ImportTestsPrivate;

	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	TestNotNull(TEXT("Editor world"), World);
	if (!World)
	{
		return false;
	}
	const Tests::FEditorWorldDirtyGuard DirtyGuard(World);
	ULevelSequence* PreviousSequence = ULevelSequenceEditorBlueprintLibrary::GetCurrentLevelSequence();
	AStaticMeshActor* Actor = World->SpawnActor<AStaticMeshActor>();
	TestNotNull(TEXT("Actor spawned"), Actor);
	if (!Actor)
	{
		return false;
	}
	Actor->SetActorLabel(TEXT("USDAnimLayerActor"));
	Actor->GetStaticMeshComponent()->SetMobility(EComponentMobility::Movable);

	// Sequencer edits the sequence as an asset, so it lives in a package
	UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Game/Automation/SequencerAnimUSD/%s/Sequence"), *FGuid::NewGuid().ToString()));
	const TStrongObjectPtr<ULevelSequence> Sequence(NewObject<ULevelSequence>(Package, TEXT("Sequence"), RF_Public | RF_Standalone | RF_Transactional));
	const FString FilePath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDLayers-"), TEXT(".usda"));
	ON_SCOPE_EXIT
	{
		ULevelSequenceEditorBlueprintLibrary::CloseLevelSequence();
		if (PreviousSequence)
		{
			ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(PreviousSequence);
		}
		World->DestroyActor(Actor);
		Sequence->ClearFlags(RF_Public | RF_Standalone);
		Package->SetDirtyFlag(false);
		IFileManager::Get().Delete(*FilePath);
	};

	// Location.X goes linearly from 0 to 100 over one second at 30 fps
	Sequence->Initialize();
	UMovieScene* MovieScene = Sequence->GetMovieScene();
	MovieScene->SetDisplayRate(FFrameRate(30, 1));
	const FFrameNumber OneSecond = MovieScene->GetTickResolution().AsFrameNumber(1.0);
	MovieScene->SetPlaybackRange(FFrameNumber(0), OneSecond.Value);
	const FGuid BindingGuid = MovieScene->AddPossessable(Actor->GetActorLabel(), Actor->GetClass());
	Sequence->BindPossessableObject(BindingGuid, *Actor, World);
	UMovieScene3DTransformTrack* Track = MovieScene->AddTrack<UMovieScene3DTransformTrack>(BindingGuid);
	UMovieScene3DTransformSection* BaseSection = Track ? Cast<UMovieScene3DTransformSection>(Track->CreateNewSection()) : nullptr;
	TestNotNull(TEXT("Transform section"), BaseSection);
	if (!Track || !BaseSection)
	{
		return false;
	}
	Track->AddSection(*BaseSection);
	BaseSection->SetRange(TRange<FFrameNumber>::All());
	FMovieSceneDoubleChannel* BaseX = BaseSection->GetChannelProxy().GetChannel<FMovieSceneDoubleChannel>(0);
	TestNotNull(TEXT("Location.X channel"), BaseX);
	if (!BaseX)
	{
		return false;
	}
	FMovieSceneDoubleValue StartValue(0.0);
	StartValue.InterpMode = RCIM_Linear;
	FMovieSceneDoubleValue EndValue(100.0);
	EndValue.InterpMode = RCIM_Linear;
	BaseX->GetData().AddKey(FFrameNumber(0), StartValue);
	BaseX->GetData().AddKey(OneSecond, EndValue);
	Package->SetDirtyFlag(false);
	if (!TestTrue(TEXT("The sequence opens in Sequencer"), ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(Sequence.Get())))
	{
		return false;
	}

	// An Override layer "Polish" on the binding, at half weight, with a Location.X key of 25
	const FMovieSceneBindingProxy Binding(BindingGuid, Sequence.Get());
	const int32 LayerIndex = UControlRigSequencerEditorLibrary::AddAnimLayerFromControlsAndObjects({}, { Binding });
	if (!TestEqual(TEXT("The layer follows the Base layer"), LayerIndex, 1))
	{
		return false;
	}
	FControlRigAnimLayerProperties Properties = UControlRigSequencerEditorLibrary::GetAnimLayerProperties(LayerIndex);
	Properties.Name = TEXT("Polish");
	Properties.Type = EControlRigAnimLayerType::Override;
	UControlRigSequencerEditorLibrary::SetAnimLayerProperties(LayerIndex, Properties);
	UMovieScene3DTransformSection* LayerSection = FindTransformSection(UControlRigSequencerEditorLibrary::GetAnimLayerSections(LayerIndex), Track);
	FMovieSceneDoubleChannel* LayerX = LayerSection ? LayerSection->GetChannelProxy().GetChannel<FMovieSceneDoubleChannel>(0) : nullptr;
	TestNotNull(TEXT("Layer Location.X channel"), LayerX);
	if (!LayerSection || !LayerX)
	{
		return false;
	}
	LayerX->GetData().AddKey(FFrameNumber(0), FMovieSceneDoubleValue(25.0));
	LayerSection->GetWeightChannel()->SetDefault(0.5f);

	FExportRequest ExportRequest;
	ExportRequest.World = World;
	ExportRequest.Sequence = Sequence.Get();
	ExportRequest.Bindings = { BindingGuid };
	const FUSDAnimResult ExportResult = ExportToFile(ExportRequest, FilePath);
	if (!TestTrue(TEXT("Export succeeded"), ExportResult.bSuccess))
	{
		return false;
	}
	FUSDAnimFile File;
	FUSDAnimMessages ReadMessages;
	if (!TestTrue(TEXT("The file reads back"), ReadFile(FilePath, File, ReadMessages)))
	{
		return false;
	}
	Tests::TestValidates(*this, TEXT("Validating the export"), FilePath);
	const int32 FileLayerIndex = File.Layers.IndexOfByPredicate([](const FUSDAnimLayer& Layer)
	{
		return Layer.Name == TEXT("Polish");
	});
	TestEqual(TEXT("The file has the Base and Polish layers"), File.Layers.Num(), 2);
	if (!TestTrue(TEXT("The file's Polish layer is Override and keyed"), File.Layers.IsValidIndex(FileLayerIndex)
		&& File.Layers[FileLayerIndex].Type == EUSDAnimLayerType::Override && File.Layers[FileLayerIndex].bKeyed))
	{
		return false;
	}
	const bool bHasLayeredSection = File.Characters.Num() == 1 && File.Characters[0].Components.ContainsByPredicate([FileLayerIndex](const FUSDAnimComponent& Component)
	{
		return Component.Tracks.ContainsByPredicate([FileLayerIndex](const FUSDAnimTrack& FileTrack)
		{
			return FileTrack.Sections.ContainsByPredicate([FileLayerIndex](const FUSDAnimSection& FileSection)
			{
				return FileSection.LayerIndex == FileLayerIndex;
			});
		});
	});
	TestTrue(TEXT("A section points at the Polish layer"), bHasLayeredSection);

	// Deleting the only layer above Base removes the Base layer and the anim layer data too
	TestTrue(TEXT("The layer is deleted"), UControlRigSequencerEditorLibrary::DeleteAnimLayer(LayerIndex));
	MovieScene->RemoveTrack(*Track);
	TestTrue(TEXT("The sequence has no anim layers"), UControlRigSequencerEditorLibrary::GetAnimLayers(false).IsEmpty());

	FImportRequest ImportRequest;
	ImportRequest.World = World;
	ImportRequest.Sequence = Sequence.Get();
	ImportRequest.TargetBindings = { BindingGuid };
	ImportRequest.Options.ImportTime = EUSDAnimImportTime::SpecifiedFrame;
	ImportRequest.Options.SpecifiedFrame = FFrameNumber(0);
	ImportRequest.Options.bImportRelative = false;
	FImportRequest PreviewRequest = ImportRequest;
	PreviewRequest.bPreviewOnly = true;
	const FUSDAnimResult Preview = ImportFromFile(PreviewRequest, FilePath);
	TestTrue(TEXT("Preview succeeded"), Preview.bSuccess);
	TestTrue(TEXT("Preview will create the Polish layer"), Preview.Match.Entries.ContainsByPredicate([](const FUSDAnimMatchEntry& Entry)
	{
		return Entry.Label == TEXT("Anim layer Polish") && Entry.Status == EUSDAnimMatchStatus::WillCreate;
	}));
	TestTrue(TEXT("Preview adds no anim layers"), UControlRigSequencerEditorLibrary::GetAnimLayers(false).IsEmpty());

	const FUSDAnimResult Imported = ImportFromFile(ImportRequest, FilePath);
	for (const FString& Error : Imported.Messages.Errors)
	{
		AddError(Error);
	}
	TestTrue(TEXT("Import succeeded"), Imported.bSuccess);
	if (!TestEqual(TEXT("The Base and Polish layers are back"), UControlRigSequencerEditorLibrary::GetAnimLayers(false).Num(), 2))
	{
		return false;
	}
	const FControlRigAnimLayerProperties ImportedProperties = UControlRigSequencerEditorLibrary::GetAnimLayerProperties(1);
	TestEqual(TEXT("Layer name"), ImportedProperties.Name, FString(TEXT("Polish")));
	TestTrue(TEXT("Layer type"), ImportedProperties.Type == EControlRigAnimLayerType::Override);
	TestEqual(TEXT("Layer weight"), ImportedProperties.Weight, 0.5, 1.e-3);
	TestTrue(TEXT("The Polish layer is keyed"), ImportedProperties.bKeyed);

	UMovieScene3DTransformTrack* ImportedTrack = MovieScene->FindTrack<UMovieScene3DTransformTrack>(BindingGuid);
	TestNotNull(TEXT("Imported track"), ImportedTrack);
	if (!ImportedTrack)
	{
		return false;
	}
	UMovieScene3DTransformSection* ImportedBase = FindTransformSection(UControlRigSequencerEditorLibrary::GetAnimLayerSections(0), ImportedTrack);
	UMovieScene3DTransformSection* ImportedLayer = FindTransformSection(UControlRigSequencerEditorLibrary::GetAnimLayerSections(1), ImportedTrack);
	TestNotNull(TEXT("The Base layer holds the track's first section"), ImportedBase);
	TestNotNull(TEXT("The Polish layer holds a section of the track"), ImportedLayer);
	if (!ImportedBase || !ImportedLayer)
	{
		return false;
	}
	TestTrue(TEXT("The Base section is first in the track"), ImportedTrack->GetAllSections().Num() == 2 && ImportedTrack->GetAllSections()[0] == ImportedBase);
	FMovieSceneDoubleChannel* ImportedBaseX = ImportedBase->GetChannelProxy().GetChannel<FMovieSceneDoubleChannel>(0);
	FMovieSceneDoubleChannel* ImportedLayerX = ImportedLayer->GetChannelProxy().GetChannel<FMovieSceneDoubleChannel>(0);
	TestTrue(TEXT("Base keys"), ImportedBaseX && GetKeyTimes(*ImportedBaseX) == TArray<int32>({ 0, OneSecond.Value })
		&& ValuesNearlyEqual({ 0.0, 100.0 }, GetDoubleValues(*ImportedBaseX)));
	TestTrue(TEXT("Layer keys"), ImportedLayerX && GetKeyTimes(*ImportedLayerX) == TArray<int32>({ 0 })
		&& ValuesNearlyEqual({ 25.0 }, GetDoubleValues(*ImportedLayerX)));
	TestTrue(TEXT("The layer section is Override"), ImportedLayer->GetBlendType() == EMovieSceneBlendType::Override);

	// The same file as if exported from another sequence, such as a duplicate that keeps the binding GUIDs: the binding gets a new layer
	FUSDAnimFile OtherSequenceFile = File;
	OtherSequenceFile.Header.SequencePath = TEXT("/Game/Automation/SequencerAnimUSD/Duplicate.Duplicate");
	const FUSDAnimResult FromOtherSequence = ImportFile(ImportRequest, OtherSequenceFile);
	for (const FString& Error : FromOtherSequence.Messages.Errors)
	{
		AddError(Error);
	}
	TestTrue(TEXT("Import from another sequence succeeded"), FromOtherSequence.bSuccess);
	if (!TestEqual(TEXT("Importing from another sequence adds a layer"), UControlRigSequencerEditorLibrary::GetAnimLayers(false).Num(), 3))
	{
		return false;
	}
	TestEqual(TEXT("The Polish layer keeps its name"), UControlRigSequencerEditorLibrary::GetAnimLayerProperties(1).Name, FString(TEXT("Polish")));
	TestEqual(TEXT("The new layer is named after the binding"), UControlRigSequencerEditorLibrary::GetAnimLayerProperties(2).Name, FString(TEXT("USDAnimLayerActor Polish")));
	TestTrue(TEXT("The Polish layer keeps its keys"), ImportedLayerX && GetKeyTimes(*ImportedLayerX) == TArray<int32>({ 0 })
		&& ValuesNearlyEqual({ 25.0 }, GetDoubleValues(*ImportedLayerX)));
	// The binding's track was in the sequence, so it keeps keying the Polish layer, not the file's keyed layer that the import added
	TestTrue(TEXT("The Polish layer stays keyed"), UControlRigSequencerEditorLibrary::GetAnimLayerProperties(1).bKeyed);
	TestFalse(TEXT("The new layer isn't keyed"), UControlRigSequencerEditorLibrary::GetAnimLayerProperties(2).bKeyed);
	return true;
#else
	return true;
#endif // USE_USD_SDK
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDImportSpacesTest,
	"Plugins.SequencerAnimUSD.Import.Spaces",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

/**
 * Exports a BasicControls rig whose Box control switches to World at frame 10. Imports it onto a rig without spaces, undoes that with the playhead
 * in the World range, imports it again, imports it with space creation off, and inserts it into the exported rig at frame 3. Last, inserts it at
 * frame 3 again with a time warp curve on the exported rig's section and undoes that.
 */
bool FSequencerAnimUSDImportSpacesTest::RunTest(const FString& Parameters)
{
#if USE_USD_SDK
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests::ImportTestsPrivate;

	USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Game/Tests/Animation/ControlRig/BasicIKChain.BasicIKChain"), nullptr, LOAD_NoWarn | LOAD_Quiet);
	UObject* Rig = LoadObject<UObject>(nullptr, TEXT("/Game/Animation/ControlRig/BasicControls_CtrlRig.BasicControls_CtrlRig"), nullptr, LOAD_NoWarn | LOAD_Quiet);
	if (!Mesh || !Rig)
	{
		AddWarning(TEXT("The BasicIKChain mesh and BasicControls_CtrlRig do not load; skipping"));
		return true;
	}
	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	TestNotNull(TEXT("Editor world"), World);
	if (!World)
	{
		return false;
	}
	const Tests::FEditorWorldDirtyGuard DirtyGuard(World);
	ULevelSequence* PreviousSequence = ULevelSequenceEditorBlueprintLibrary::GetCurrentLevelSequence();
	// FControlRigEditMode::ModeName, which adding a Control Rig track turns on
	const FEditorModeID AnimationMode(TEXT("EditMode.ControlRig"));
	const bool bAnimationModeWasActive = GLevelEditorModeTools().IsModeActive(AnimationMode);

	// Sequencer edits the sequence as an asset, so it lives in a package
	UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Game/Automation/SequencerAnimUSD/%s/Sequence"), *FGuid::NewGuid().ToString()));
	const TStrongObjectPtr<ULevelSequence> Sequence(NewObject<ULevelSequence>(Package, TEXT("Sequence"), RF_Public | RF_Standalone | RF_Transactional));
	Sequence->Initialize();
	UMovieScene* MovieScene = Sequence->GetMovieScene();
	MovieScene->SetDisplayRate(FFrameRate(30, 1));
	MovieScene->SetPlaybackRange(FFrameNumber(0), MovieScene->GetTickResolution().AsFrameNumber(1.0).Value);
	FRigActor Source = SpawnRigActor(*World, *Sequence, *Mesh, TEXT("USDAnimSpaceSource"));
	FRigActor Target = SpawnRigActor(*World, *Sequence, *Mesh, TEXT("USDAnimSpaceTarget"));
	FRigActor BakedTarget = SpawnRigActor(*World, *Sequence, *Mesh, TEXT("USDAnimSpaceBakedTarget"));
	const FString FilePath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDSpaces-"), TEXT(".usda"));
	ON_SCOPE_EXIT
	{
		ULevelSequenceEditorBlueprintLibrary::CloseLevelSequence();
		if (PreviousSequence)
		{
			ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(PreviousSequence);
		}
		if (!bAnimationModeWasActive && GLevelEditorModeTools().IsModeActive(AnimationMode))
		{
			GLevelEditorModeTools().DeactivateMode(AnimationMode);
		}
		for (ASkeletalMeshActor* Actor : { Source.Actor, Target.Actor, BakedTarget.Actor })
		{
			if (Actor)
			{
				World->DestroyActor(Actor);
			}
		}
		Sequence->ClearFlags(RF_Public | RF_Standalone);
		Package->SetDirtyFlag(false);
		IFileManager::Get().Delete(*FilePath);
	};
	TestTrue(TEXT("Three actors spawned"), Source.Actor && Target.Actor && BakedTarget.Actor);
	if (!Source.Actor || !Target.Actor || !BakedTarget.Actor)
	{
		return false;
	}
	Package->SetDirtyFlag(false);
	if (!TestTrue(TEXT("The sequence opens in Sequencer"), ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(Sequence.Get())))
	{
		return false;
	}
	for (FRigActor* RigActor : { &Source, &Target, &BakedTarget })
	{
		AddRigTrack(*World, *Sequence, *Rig, *RigActor);
	}
	TestTrue(TEXT("Each actor has a BasicControls track"), Source.ControlRig && Target.ControlRig && BakedTarget.ControlRig);
	if (!Source.ControlRig || !Target.ControlRig || !BakedTarget.ControlRig)
	{
		return false;
	}
	const FName MainSRT(TEXT("MainSRT"));
	const FName Box(TEXT("Box"));
	const bool bTransformControls = IsTransformControl(GetControlType(*Source.ControlRig, MainSRT)) && IsTransformControl(GetControlType(*Source.ControlRig, Box));
	if (!TestTrue(TEXT("BasicControls_CtrlRig has MainSRT and Box transform controls, and Box has a parent"),
		bTransformControls && Source.ControlRig->GetHierarchy()->GetFirstParent(FRigElementKey(Box, ERigElementType::Control)).IsValid()))
	{
		return false;
	}

	// Each rig: MainSRT moved 50 along Y, so Box's parent space isn't the world's, and Box keyed at frames 0 and 30, the targets' elsewhere than the source's
	ULevelSequence* LevelSequence = Sequence.Get();
	for (const FRigActor* RigActor : { &Source, &Target, &BakedTarget })
	{
		const bool bSource = RigActor == &Source;
		KeyLocalLocation(LevelSequence, RigActor->ControlRig, MainSRT, 0, FVector(0.0, 50.0, 0.0));
		KeyLocalLocation(LevelSequence, RigActor->ControlRig, Box, 0, bSource ? FVector(10.0, 0.0, 0.0) : FVector(-20.0, 0.0, 0.0));
		KeyLocalLocation(LevelSequence, RigActor->ControlRig, Box, 30, bSource ? FVector(30.0, 0.0, 20.0) : FVector(-40.0, 0.0, 10.0));
	}
	const FVector SourceLocal20Before = GetLocalLocation(LevelSequence, Source.ControlRig, Box, 20);
	TestTrue(TEXT("Switching the source's Box to World at frame 10 succeeds"), UControlRigSequencerEditorLibrary::SetControlRigSpace(LevelSequence, Source.ControlRig, Box,
		UControlRigSequencerEditorLibrary::GetWorldSpaceReferenceKey(), FFrameNumber(10)));
	TestTrue(TEXT("The source has a World space key"), HasWorldSpaceKey(Source.GetFirstSection(), Box));
	const FVector SourceLocal20 = GetLocalLocation(LevelSequence, Source.ControlRig, Box, 20);
	TestFalse(TEXT("The switch to World changes Box's local value at frame 20"), SourceLocal20.Equals(SourceLocal20Before, 0.01));

	const TArray<FFrameNumber> Frames = { FFrameNumber(0), FFrameNumber(5), FFrameNumber(20), FFrameNumber(30) };
	const TArray<FTransform> SourceWorld = UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(LevelSequence, Source.ControlRig, Box, Frames);
	const TArray<FTransform> TargetWorldBefore = UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(LevelSequence, Target.ControlRig, Box, Frames);
	if (!TestEqual(TEXT("A source world transform per frame"), SourceWorld.Num(), Frames.Num())
		|| !TestEqual(TEXT("A target world transform per frame"), TargetWorldBefore.Num(), Frames.Num()))
	{
		return false;
	}
	const TArray<FTransform> BakedWorldBefore = UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(LevelSequence, BakedTarget.ControlRig, Box, Frames);
	TestFalse(TEXT("The target's Box starts away from the file's world pose"), LocationsNearlyEqual(SourceWorld, TargetWorldBefore));
	TestFalse(TEXT("The baked target's Box starts away from the file's world pose"), LocationsNearlyEqual(SourceWorld, BakedWorldBefore));
	const auto Shifted = [&Frames](int32 Offset)
	{
		TArray<FFrameNumber> ShiftedFrames;
		for (const FFrameNumber& Frame : Frames)
		{
			ShiftedFrames.Add(FFrameNumber(Frame.Value + Offset));
		}
		return ShiftedFrames;
	};

	FExportRequest ExportRequest;
	ExportRequest.World = World;
	ExportRequest.Sequence = LevelSequence;
	ExportRequest.Bindings = { Source.Binding };
	if (!TestTrue(TEXT("Export succeeded"), ExportToFile(ExportRequest, FilePath).bSuccess))
	{
		return false;
	}
	FUSDAnimFile File;
	FUSDAnimMessages ReadMessages;
	if (!TestTrue(TEXT("The file reads back"), ReadFile(FilePath, File, ReadMessages)))
	{
		return false;
	}
	Tests::TestValidates(*this, TEXT("Validating the export"), FilePath);
	TestTrue(TEXT("The file's Box switches to World"), FileHasWorldSpace(File, Box.ToString()));
	const int32 InsertedFrames = FFrameRate::TransformTime(FFrameTime(File.Header.ExportEnd - File.Header.ExportStart), File.Header.TickResolution,
		File.Header.DisplayRate).RoundToFrame().Value + 1;

	FImportRequest ImportRequest;
	ImportRequest.World = World;
	ImportRequest.Sequence = LevelSequence;
	ImportRequest.TargetBindings = { Target.Binding };
	ImportRequest.Options.ImportTime = EUSDAnimImportTime::SpecifiedFrame;
	ImportRequest.Options.SpecifiedFrame = FFrameNumber(0);
	const auto Import = [this, &FilePath](const FImportRequest& Request)
	{
		const FUSDAnimResult Imported = ImportFromFile(Request, FilePath);
		for (const FString& Error : Imported.Messages.Errors)
		{
			AddError(Error);
		}
		return TestTrue(TEXT("Import succeeded"), Imported.bSuccess);
	};
	const auto TestWorld = [this, LevelSequence, Box](const TCHAR* What, const FRigActor& RigActor, const TArray<FFrameNumber>& AtFrames, const TArray<FTransform>& Expected)
	{
		const TArray<FTransform> Actual = UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(LevelSequence, RigActor.ControlRig, Box, AtFrames);
		if (!TestTrue(What, LocationsNearlyEqual(Expected, Actual)))
		{
			AddInfo(FString::Printf(TEXT("Expected %s; got %s"), *DescribeLocations(Expected), *DescribeLocations(Actual)));
		}
	};

	// Onto a rig without spaces: the import adds Box's space channel, and Box follows the file's world pose
	if (!Import(ImportRequest))
	{
		return false;
	}
	TestTrue(TEXT("The import adds a space channel with the World key"), HasWorldSpaceKey(Target.GetFirstSection(), Box));
	TestWorld(TEXT("The imported Box follows the file's world pose"), Target, Frames, SourceWorld);
	TestTrue(TEXT("The imported Box has the file's World value at frame 20"), GetLocalLocation(LevelSequence, Target.ControlRig, Box, 20).Equals(SourceLocal20, 0.01));

	// Undone with the playhead in the World range, Box is back in its parent's space
	if (const TSharedPtr<ISequencer> Sequencer = ULevelSequenceEditorBlueprintLibrary::GetCurrentSequencer())
	{
		Sequencer->SetGlobalTime(FFrameRate::TransformTime(FFrameTime(20), MovieScene->GetDisplayRate(), MovieScene->GetTickResolution()));
	}
	TestTrue(TEXT("Undo succeeds"), GEditor && GEditor->UndoTransaction());
	UMovieSceneControlRigParameterSection* UndoneSection = Target.GetFirstSection();
	TestFalse(TEXT("Undo removes the space channel"), UndoneSection && UndoneSection->GetSpaceChannel(Box));
	TestWorld(TEXT("After undo, Box has its own world pose again"), Target, Frames, TargetWorldBefore);

	// Imported again: Box's own keys after the inserted range stay in its parent's space
	if (!Import(ImportRequest))
	{
		return false;
	}
	TestWorld(TEXT("Imported again, Box follows the file's world pose"), Target, Frames, SourceWorld);
	TestWorld(TEXT("Imported again, Box's own keys after the inserted range keep their world pose"), Target, Shifted(InsertedFrames), TargetWorldBefore);

	// With space creation off, Box is keyed from its baked world transforms
	FImportRequest BakedRequest = ImportRequest;
	BakedRequest.TargetBindings = { BakedTarget.Binding };
	BakedRequest.Options.bCreateSpaces = false;
	if (!Import(BakedRequest))
	{
		return false;
	}
	UMovieSceneControlRigParameterSection* BakedSection = BakedTarget.GetFirstSection();
	TestFalse(TEXT("With space creation off, no space channel is added"), BakedSection && BakedSection->GetSpaceChannel(Box));
	TestWorld(TEXT("Keyed from baked data, Box follows the file's world pose"), BakedTarget, Frames, SourceWorld);

	// Inserted into the source at frame 3, which already has the space channel
	FImportRequest InsertRequest = ImportRequest;
	InsertRequest.TargetBindings = { Source.Binding };
	InsertRequest.Options.SpecifiedFrame = FFrameNumber(3);
	if (!Import(InsertRequest))
	{
		return false;
	}
	TestWorld(TEXT("Inserted at frame 3, the file's world pose starts there"), Source, Shifted(3), SourceWorld);
	TestWorld(TEXT("Inserted at frame 3, the source's later keys move after the inserted range"), Source,
		{ FFrameNumber(20 + InsertedFrames), FFrameNumber(30 + InsertedFrames) }, { SourceWorld[2], SourceWorld[3] });
	TestWorld(TEXT("Inserted at frame 3, the source's key at frame 0 stays"), Source, { FFrameNumber(0) }, { SourceWorld[0] });

	// Inserted at frame 3 again with a time warp curve on the source's section, then undone: the curve's keys go back
	UMovieSceneControlRigParameterSection* SourceSection = Source.GetFirstSection();
	FMovieSceneTimeWarpVariant* SourceTimeWarp = SourceSection ? SourceSection->GetTimeWarp() : nullptr;
	TestNotNull(TEXT("The source's section has a time warp"), SourceTimeWarp);
	if (!SourceSection || !SourceTimeWarp)
	{
		return false;
	}
	UMovieSceneTimeWarpCurve* TimeWarpCurve = NewObject<UMovieSceneTimeWarpCurve>(LevelSequence, NAME_None, RF_Transactional);
	TimeWarpCurve->InitializeDefaults(SourceSection);
	SourceTimeWarp->Set(TimeWarpCurve);
	SourceSection->InvalidateChannelProxy();
	const TArray<int32> CurveTimes = GetKeyTimes(TimeWarpCurve->Channel);
	const int32 OriginBefore = SourceSection->HasStartFrame() ? SourceSection->GetInclusiveStartFrame().Value : 0;
	if (!Import(InsertRequest))
	{
		return false;
	}
	TestTrue(TEXT("Insert moves the time warp curve's later keys"), GetKeyTimes(TimeWarpCurve->Channel) != CurveTimes);
	// The curve's key times count from the section start: those at or after frame 3 move by the inserted length, and all keep their sequence times
	const int32 OriginAfter = SourceSection->HasStartFrame() ? SourceSection->GetInclusiveStartFrame().Value : 0;
	const int32 InsertTick = FFrameRate::TransformTime(FFrameTime(3), MovieScene->GetDisplayRate(), MovieScene->GetTickResolution()).RoundToFrame().Value;
	const int32 InsertLength = FFrameRate::TransformTime(FFrameTime(InsertedFrames), MovieScene->GetDisplayRate(), MovieScene->GetTickResolution()).RoundToFrame().Value;
	TArray<int32> ExpectedCurveTimes;
	for (const int32 Time : CurveTimes)
	{
		ExpectedCurveTimes.Add(Time + (OriginBefore + Time >= InsertTick ? InsertLength : 0) - (OriginAfter - OriginBefore));
	}
	TestTrue(TEXT("Insert moves the time warp curve's keys at or after the import frame, counted from the section start"), GetKeyTimes(TimeWarpCurve->Channel) == ExpectedCurveTimes);
	TestTrue(TEXT("Undo of the Insert succeeds"), GEditor && GEditor->UndoTransaction());
	TestTrue(TEXT("Undo puts the time warp curve's keys back"), GetKeyTimes(TimeWarpCurve->Channel) == CurveTimes);
	return true;
#else
	return true;
#endif // USE_USD_SDK
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDImportRotationOrdersTest,
	"Plugins.SequencerAnimUSD.Import.RotationOrders",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

/**
 * Exports a BasicControls rig whose Box control has a rotation order override. Imports it onto a rig track that's in the sequence, where Box
 * keeps its order and is keyed from baked data, and onto a binding without one, where the track the import creates gives Box the file's order.
 */
bool FSequencerAnimUSDImportRotationOrdersTest::RunTest(const FString& Parameters)
{
#if USE_USD_SDK
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests::ImportTestsPrivate;

	USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Game/Tests/Animation/ControlRig/BasicIKChain.BasicIKChain"), nullptr, LOAD_NoWarn | LOAD_Quiet);
	UObject* Rig = LoadObject<UObject>(nullptr, TEXT("/Game/Animation/ControlRig/BasicControls_CtrlRig.BasicControls_CtrlRig"), nullptr, LOAD_NoWarn | LOAD_Quiet);
	if (!Mesh || !Rig)
	{
		AddWarning(TEXT("The BasicIKChain mesh and BasicControls_CtrlRig do not load; skipping"));
		return true;
	}
	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	TestNotNull(TEXT("Editor world"), World);
	if (!World)
	{
		return false;
	}
	const Tests::FEditorWorldDirtyGuard DirtyGuard(World);
	ULevelSequence* PreviousSequence = ULevelSequenceEditorBlueprintLibrary::GetCurrentLevelSequence();
	// FControlRigEditMode::ModeName, which adding a Control Rig track turns on
	const FEditorModeID AnimationMode(TEXT("EditMode.ControlRig"));
	const bool bAnimationModeWasActive = GLevelEditorModeTools().IsModeActive(AnimationMode);

	// Sequencer edits the sequence as an asset, so it lives in a package
	UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Game/Automation/SequencerAnimUSD/%s/Sequence"), *FGuid::NewGuid().ToString()));
	const TStrongObjectPtr<ULevelSequence> Sequence(NewObject<ULevelSequence>(Package, TEXT("Sequence"), RF_Public | RF_Standalone | RF_Transactional));
	Sequence->Initialize();
	UMovieScene* MovieScene = Sequence->GetMovieScene();
	MovieScene->SetDisplayRate(FFrameRate(30, 1));
	MovieScene->SetPlaybackRange(FFrameNumber(0), MovieScene->GetTickResolution().AsFrameNumber(1.0).Value);
	FRigActor Source = SpawnRigActor(*World, *Sequence, *Mesh, TEXT("USDAnimOrderSource"));
	FRigActor Target = SpawnRigActor(*World, *Sequence, *Mesh, TEXT("USDAnimOrderTarget"));
	FRigActor Created = SpawnRigActor(*World, *Sequence, *Mesh, TEXT("USDAnimOrderCreated"));
	const FString FilePath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDRotationOrders-"), TEXT(".usda"));
	ON_SCOPE_EXIT
	{
		ULevelSequenceEditorBlueprintLibrary::CloseLevelSequence();
		if (PreviousSequence)
		{
			ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(PreviousSequence);
		}
		if (!bAnimationModeWasActive && GLevelEditorModeTools().IsModeActive(AnimationMode))
		{
			GLevelEditorModeTools().DeactivateMode(AnimationMode);
		}
		for (ASkeletalMeshActor* Actor : { Source.Actor, Target.Actor, Created.Actor })
		{
			if (Actor)
			{
				World->DestroyActor(Actor);
			}
		}
		Sequence->ClearFlags(RF_Public | RF_Standalone);
		Package->SetDirtyFlag(false);
		IFileManager::Get().Delete(*FilePath);
	};
	TestTrue(TEXT("Three actors spawned"), Source.Actor && Target.Actor && Created.Actor);
	if (!Source.Actor || !Target.Actor || !Created.Actor)
	{
		return false;
	}
	Package->SetDirtyFlag(false);
	if (!TestTrue(TEXT("The sequence opens in Sequencer"), ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(Sequence.Get())))
	{
		return false;
	}
	for (FRigActor* RigActor : { &Source, &Target })
	{
		AddRigTrack(*World, *Sequence, *Rig, *RigActor);
	}
	TestTrue(TEXT("The source and the target have a BasicControls track"), Source.Track && Source.ControlRig && Target.Track && Target.ControlRig);
	if (!Source.Track || !Source.ControlRig || !Target.Track || !Target.ControlRig)
	{
		return false;
	}
	const FName Box(TEXT("Box"));
	if (!TestTrue(TEXT("BasicControls_CtrlRig has a Box transform control"), IsTransformControl(GetControlType(*Source.ControlRig, Box))))
	{
		return false;
	}

	// The source's Box gets an order override that differs from the target's order, and the two are keyed differently, turned on all three axes;
	// no order is the plain FRotator order, which is XYZ
	const TOptional<EEulerRotationOrder> TargetOverride = Target.Track->GetControlRotationOrderOverride(Box);
	const EEulerRotationOrder TargetOrder = TargetOverride.IsSet() ? TargetOverride.GetValue()
		: Target.Track->GetControlRotationOrderAssetDefault(Box).Get(EEulerRotationOrder::XYZ);
	const EEulerRotationOrder FileOrder = TargetOrder == EEulerRotationOrder::ZYX ? EEulerRotationOrder::XZY : EEulerRotationOrder::ZYX;
	ULevelSequence* LevelSequence = Sequence.Get();
	KeyLocalTransform(LevelSequence, Source.ControlRig, Box, 0, FTransform(FRotator(20.0, 30.0, 40.0), FVector(10.0, 0.0, 0.0)));
	KeyLocalTransform(LevelSequence, Source.ControlRig, Box, 30, FTransform(FRotator(-15.0, 60.0, 25.0), FVector(30.0, 0.0, 20.0)));
	KeyLocalTransform(LevelSequence, Target.ControlRig, Box, 0, FTransform(FRotator(10.0, -20.0, 5.0), FVector(0.0, 0.0, 0.0)));
	KeyLocalTransform(LevelSequence, Target.ControlRig, Box, 30, FTransform(FRotator(-5.0, 15.0, -30.0), FVector(-20.0, 0.0, 0.0)));
	UControlRigSequencerEditorLibrary::SetControlRigRotationOrderOverride(LevelSequence, Source.ControlRig, Box, FileOrder);
	const TOptional<EEulerRotationOrder> SourceOverride = Source.Track->GetControlRotationOrderOverride(Box);
	if (!TestTrue(TEXT("The source's Box has the override"), SourceOverride.IsSet() && SourceOverride.GetValue() == FileOrder))
	{
		return false;
	}
	const TArray<FFrameNumber> Frames = { FFrameNumber(0), FFrameNumber(15), FFrameNumber(30) };
	const TArray<FTransform> SourceWorld = UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(LevelSequence, Source.ControlRig, Box, Frames);
	TestFalse(TEXT("The source's Box is turned"), SourceWorld.IsEmpty() || SourceWorld[0].GetRotation().Equals(FQuat::Identity, 1.e-3));

	FExportRequest ExportRequest;
	ExportRequest.World = World;
	ExportRequest.Sequence = LevelSequence;
	ExportRequest.Bindings = { Source.Binding };
	if (!TestTrue(TEXT("Export succeeded"), ExportToFile(ExportRequest, FilePath).bSuccess))
	{
		return false;
	}
	Tests::TestValidates(*this, TEXT("Validating the export"), FilePath);

	FImportRequest ImportRequest;
	ImportRequest.World = World;
	ImportRequest.Sequence = LevelSequence;
	ImportRequest.Options.ImportTime = EUSDAnimImportTime::SpecifiedFrame;
	ImportRequest.Options.SpecifiedFrame = FFrameNumber(0);
	const auto Import = [this, &FilePath](const FImportRequest& Request)
	{
		const FUSDAnimResult Imported = ImportFromFile(Request, FilePath);
		for (const FString& Error : Imported.Messages.Errors)
		{
			AddError(Error);
		}
		return TestTrue(TEXT("Import succeeded"), Imported.bSuccess);
	};

	// Onto the target's track: Box keeps its order, and its baked keys give it the file's world pose
	ImportRequest.TargetBindings = { Target.Binding };
	if (!Import(ImportRequest))
	{
		return false;
	}
	const TOptional<EEulerRotationOrder> KeptOverride = Target.Track->GetControlRotationOrderOverride(Box);
	TestTrue(TEXT("The target's Box keeps its rotation order"), KeptOverride.IsSet() == TargetOverride.IsSet()
		&& (!KeptOverride.IsSet() || KeptOverride.GetValue() == TargetOverride.GetValue()));
	const TArray<FTransform> TargetWorld = UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(LevelSequence, Target.ControlRig, Box, Frames);
	if (!TestTrue(TEXT("Keyed from baked data, the target's Box follows the file's world pose"), LocationsNearlyEqual(SourceWorld, TargetWorld)))
	{
		AddInfo(FString::Printf(TEXT("Expected %s; got %s"), *DescribeLocations(SourceWorld), *DescribeLocations(TargetWorld)));
	}
	if (!TestTrue(TEXT("Keyed from baked data, the target's Box has the file's world rotation"), RotationsNearlyEqual(SourceWorld, TargetWorld)))
	{
		AddInfo(FString::Printf(TEXT("Expected %s; got %s"), *DescribeRotations(SourceWorld), *DescribeRotations(TargetWorld)));
	}

	// Onto a binding without a Control Rig track: the track the import creates gives Box the file's order
	ImportRequest.TargetBindings = { Created.Binding };
	if (!Import(ImportRequest))
	{
		return false;
	}
	UMovieSceneControlRigParameterTrack* CreatedTrack = MovieScene->FindTrack<UMovieSceneControlRigParameterTrack>(Created.Binding);
	TestNotNull(TEXT("The import creates a Control Rig track"), CreatedTrack);
	if (!CreatedTrack)
	{
		return false;
	}
	const TOptional<EEulerRotationOrder> CreatedOverride = CreatedTrack->GetControlRotationOrderOverride(Box);
	TestTrue(TEXT("The created track's Box has the file's rotation order"), CreatedOverride.IsSet() && CreatedOverride.GetValue() == FileOrder);
	return true;
#else
	return true;
#endif // USE_USD_SDK
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDImportConstraintsTest,
	"Plugins.SequencerAnimUSD.Import.Constraints",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

/**
 * Exports Hero, whose Box control is parent-constrained to a Prop actor from frame 10 to 20, and Sword, parent-constrained to Hero's MainSRT control
 * from frame 5. Imports both onto a second Hero and Sword with keys of their own, imports Hero with constraint creation off, and imports both back onto
 * themselves, where the constraints already exist. Last, with Import Relative, imports Sword onto a Sword standing elsewhere, and a Sword that MainSRT
 * holds from the export start to frame 20 onto another. Then, at frame 10, imports Sword onto a Sword whose own constraint to MainSRT the file turns
 * off there, onto a Sword that the Prop holds across the inserted range, and onto Swords that the Prop grabs and lets go of exactly at frame 10.
 */
bool FSequencerAnimUSDImportConstraintsTest::RunTest(const FString& Parameters)
{
#if USE_USD_SDK
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests::ImportTestsPrivate;

	USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Game/Tests/Animation/ControlRig/BasicIKChain.BasicIKChain"), nullptr, LOAD_NoWarn | LOAD_Quiet);
	UObject* Rig = LoadObject<UObject>(nullptr, TEXT("/Game/Animation/ControlRig/BasicControls_CtrlRig.BasicControls_CtrlRig"), nullptr, LOAD_NoWarn | LOAD_Quiet);
	if (!Mesh || !Rig)
	{
		AddWarning(TEXT("The BasicIKChain mesh and BasicControls_CtrlRig do not load; skipping"));
		return true;
	}
	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	TestNotNull(TEXT("Editor world"), World);
	if (!World)
	{
		return false;
	}
	const Tests::FEditorWorldDirtyGuard DirtyGuard(World);
	ULevelSequence* PreviousSequence = ULevelSequenceEditorBlueprintLibrary::GetCurrentLevelSequence();
	// FControlRigEditMode::ModeName, which adding a Control Rig track turns on
	const FEditorModeID AnimationMode(TEXT("EditMode.ControlRig"));
	const bool bAnimationModeWasActive = GLevelEditorModeTools().IsModeActive(AnimationMode);

	// Sequencer edits the sequence as an asset, so it lives in a package
	UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Game/Automation/SequencerAnimUSD/%s/Sequence"), *FGuid::NewGuid().ToString()));
	const TStrongObjectPtr<ULevelSequence> Sequence(NewObject<ULevelSequence>(Package, TEXT("Sequence"), RF_Public | RF_Standalone | RF_Transactional));
	Sequence->Initialize();
	UMovieScene* MovieScene = Sequence->GetMovieScene();
	MovieScene->SetDisplayRate(FFrameRate(30, 1));
	MovieScene->SetPlaybackRange(FFrameNumber(0), MovieScene->GetTickResolution().AsFrameNumber(1.0).Value);
	// The second Hero and Sword have the first ones' binding names, so the file's characters pair with them
	FRigActor Hero = SpawnRigActor(*World, *Sequence, *Mesh, TEXT("USDAnimConstraintHero"));
	FRigActor TargetHero = SpawnRigActor(*World, *Sequence, *Mesh, TEXT("USDAnimConstraintTargetHero"), TEXT("USDAnimConstraintHero"));
	FRigActor BakedHero = SpawnRigActor(*World, *Sequence, *Mesh, TEXT("USDAnimConstraintBakedHero"));
	FPropActor Prop = SpawnPropActor(*World, *Sequence, TEXT("USDAnimConstraintProp"));
	FPropActor Sword = SpawnPropActor(*World, *Sequence, TEXT("USDAnimConstraintSword"));
	FPropActor TargetSword = SpawnPropActor(*World, *Sequence, TEXT("USDAnimConstraintTargetSword"), TEXT("USDAnimConstraintSword"));
	FPropActor RelativeSword = SpawnPropActor(*World, *Sequence, TEXT("USDAnimConstraintRelativeSword"), TEXT("USDAnimConstraintSword"));
	FPropActor HeldSword = SpawnPropActor(*World, *Sequence, TEXT("USDAnimConstraintHeldSword"));
	FPropActor RelativeHeldSword = SpawnPropActor(*World, *Sequence, TEXT("USDAnimConstraintRelativeHeldSword"), TEXT("USDAnimConstraintHeldSword"));
	FPropActor FreedSword = SpawnPropActor(*World, *Sequence, TEXT("USDAnimConstraintFreedSword"), TEXT("USDAnimConstraintSword"));
	FPropActor CarriedSword = SpawnPropActor(*World, *Sequence, TEXT("USDAnimConstraintCarriedSword"), TEXT("USDAnimConstraintSword"));
	FPropActor GrabbedSword = SpawnPropActor(*World, *Sequence, TEXT("USDAnimConstraintGrabbedSword"), TEXT("USDAnimConstraintSword"));
	FPropActor ReleasedSword = SpawnPropActor(*World, *Sequence, TEXT("USDAnimConstraintReleasedSword"), TEXT("USDAnimConstraintSword"));
	FPropActor BakedSword = SpawnPropActor(*World, *Sequence, TEXT("USDAnimConstraintBakedSword"), TEXT("USDAnimConstraintSword"));
	TArray<TWeakObjectPtr<UTickableConstraint>> Constraints;
	const FString AllPath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDConstraints-"), TEXT(".usda"));
	const FString HeroPath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDConstraintHero-"), TEXT(".usda"));
	const FString HeldPath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDConstraintHeld-"), TEXT(".usda"));
	ON_SCOPE_EXIT
	{
		for (const TWeakObjectPtr<UTickableConstraint>& Constraint : Constraints)
		{
			if (UTickableConstraint* Live = Constraint.Get())
			{
				UConstraintsScriptingLibrary::RemoveThisConstraint(World, Live);
			}
		}
		ULevelSequenceEditorBlueprintLibrary::CloseLevelSequence();
		if (PreviousSequence)
		{
			ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(PreviousSequence);
		}
		if (!bAnimationModeWasActive && GLevelEditorModeTools().IsModeActive(AnimationMode))
		{
			GLevelEditorModeTools().DeactivateMode(AnimationMode);
		}
		for (AActor* Actor : TArray<AActor*>{ Hero.Actor, TargetHero.Actor, BakedHero.Actor, Prop.Actor, Sword.Actor, TargetSword.Actor, RelativeSword.Actor,
			HeldSword.Actor, RelativeHeldSword.Actor, FreedSword.Actor, CarriedSword.Actor, GrabbedSword.Actor, ReleasedSword.Actor, BakedSword.Actor })
		{
			if (Actor)
			{
				World->DestroyActor(Actor);
			}
		}
		Sequence->ClearFlags(RF_Public | RF_Standalone);
		Package->SetDirtyFlag(false);
		IFileManager::Get().Delete(*AllPath);
		IFileManager::Get().Delete(*HeroPath);
		IFileManager::Get().Delete(*HeldPath);
	};
	const bool bSpawned = Hero.Actor && TargetHero.Actor && BakedHero.Actor && Prop.Actor && Sword.Actor && TargetSword.Actor && RelativeSword.Actor
		&& HeldSword.Actor && RelativeHeldSword.Actor && FreedSword.Actor && CarriedSword.Actor && GrabbedSword.Actor && ReleasedSword.Actor && BakedSword.Actor;
	const bool bHaveSections = Prop.Section && Sword.Section && TargetSword.Section && RelativeSword.Section && HeldSword.Section && RelativeHeldSword.Section
		&& FreedSword.Section && CarriedSword.Section && GrabbedSword.Section && ReleasedSword.Section && BakedSword.Section;
	TestTrue(TEXT("Every actor spawned with its tracks"), bSpawned && bHaveSections);
	if (!bSpawned || !Prop.Actor || !RelativeHeldSword.Actor || !Prop.Section || !Sword.Section || !TargetSword.Section || !RelativeSword.Section
		|| !HeldSword.Section || !RelativeHeldSword.Section || !FreedSword.Section || !CarriedSword.Section || !GrabbedSword.Section || !ReleasedSword.Section)
	{
		return false;
	}

	// The Prop moves along X at Y = 200 and the Sword along Z; the target Sword has keys of its own
	KeyLocation(*Prop.Section, 0, 0, 0.0);
	KeyLocation(*Prop.Section, 0, 30, 100.0);
	KeyLocation(*Prop.Section, 1, 0, 200.0);
	KeyLocation(*Sword.Section, 2, 0, 0.0);
	KeyLocation(*Sword.Section, 2, 30, 50.0);
	KeyLocation(*TargetSword.Section, 0, 0, -100.0);
	KeyLocation(*TargetSword.Section, 2, 0, 10.0);
	KeyLocation(*TargetSword.Section, 2, 30, 20.0);
	// The Swords that Import Relative imports onto stand elsewhere; the held Sword's has no Transform track, so the import creates it with every file key
	const FVector Elsewhere(300.0, -200.0, 100.0);
	for (int32 Axis = 0; Axis < 3; ++Axis)
	{
		KeyLocation(*RelativeSword.Section, Axis, 0, Elsewhere[Axis]);
		KeyLocation(*FreedSword.Section, Axis, 0, Elsewhere[Axis]);
		KeyLocation(*CarriedSword.Section, Axis, 0, Elsewhere[Axis]);
		KeyLocation(*GrabbedSword.Section, Axis, 0, Elsewhere[Axis]);
		KeyLocation(*ReleasedSword.Section, Axis, 0, Elsewhere[Axis]);
	}
	if (UMovieSceneTrack* HeldTargetTrack = RelativeHeldSword.Section->GetTypedOuter<UMovieSceneTrack>())
	{
		MovieScene->RemoveTrack(*HeldTargetTrack);
	}
	RelativeHeldSword.Actor->SetActorLocation(Elsewhere);
	Package->SetDirtyFlag(false);
	if (!TestTrue(TEXT("The sequence opens in Sequencer"), ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(Sequence.Get())))
	{
		return false;
	}
	const TSharedPtr<ISequencer> Sequencer = ULevelSequenceEditorBlueprintLibrary::GetCurrentSequencer();
	TestTrue(TEXT("Sequencer is open"), Sequencer.IsValid());
	if (!Sequencer.IsValid())
	{
		return false;
	}
	for (FRigActor* RigActor : { &Hero, &TargetHero, &BakedHero })
	{
		AddRigTrack(*World, *Sequence, *Rig, *RigActor);
	}
	TestTrue(TEXT("Each Hero has a BasicControls track"), Hero.ControlRig && TargetHero.ControlRig && BakedHero.ControlRig);
	if (!Hero.ControlRig || !TargetHero.ControlRig || !BakedHero.ControlRig)
	{
		return false;
	}
	const FName MainSRT(TEXT("MainSRT"));
	const FName Box(TEXT("Box"));
	if (!TestTrue(TEXT("BasicControls_CtrlRig has MainSRT and Box transform controls"),
		IsTransformControl(GetControlType(*Hero.ControlRig, MainSRT)) && IsTransformControl(GetControlType(*Hero.ControlRig, Box))))
	{
		return false;
	}

	// Hero moves MainSRT up and Box along X; the other Heroes have keys of their own
	ULevelSequence* LevelSequence = Sequence.Get();
	KeyLocalLocation(LevelSequence, Hero.ControlRig, MainSRT, 0, FVector(0.0, 50.0, 0.0));
	KeyLocalLocation(LevelSequence, Hero.ControlRig, MainSRT, 30, FVector(0.0, 50.0, 40.0));
	KeyLocalLocation(LevelSequence, Hero.ControlRig, Box, 0, FVector(10.0, 0.0, 0.0));
	KeyLocalLocation(LevelSequence, Hero.ControlRig, Box, 30, FVector(30.0, 0.0, 20.0));
	for (const FRigActor* RigActor : { &TargetHero, &BakedHero })
	{
		KeyLocalLocation(LevelSequence, RigActor->ControlRig, MainSRT, 0, FVector(0.0, -50.0, 0.0));
		KeyLocalLocation(LevelSequence, RigActor->ControlRig, Box, 0, FVector(-10.0, 0.0, 0.0));
		KeyLocalLocation(LevelSequence, RigActor->ControlRig, Box, 30, FVector(-30.0, 0.0, -20.0));
	}

	// Box follows the Prop from frame 10 to 20, and the Sword follows Hero's MainSRT from frame 5, keyed as the Constraints panel keys them
	const auto MovePlayhead = [&Sequencer, MovieScene](int32 Frame)
	{
		Sequencer->SetGlobalTime(FFrameRate::TransformTime(FFrameTime(Frame), MovieScene->GetDisplayRate(), MovieScene->GetTickResolution()));
	};
	MovePlayhead(10);
	UTickableConstraint* SourceBoxConstraint = UControlRigSequencerEditorLibrary::AddConstraintBetween(World, ETransformConstraintType::Parent, Hero.ControlRig, Box,
		Prop.Actor, NAME_None, true, EControlRigConstraintCreationTime::CurrentFrame);
	Constraints.Add(SourceBoxConstraint);
	TestTrue(TEXT("Box's constraint is keyed off at frame 20"), SourceBoxConstraint && UControlRigSequencerEditorLibrary::SetConstraintActiveKey(SourceBoxConstraint, false, FFrameNumber(20)));
	MovePlayhead(5);
	UTickableConstraint* SourceSwordConstraint = UControlRigSequencerEditorLibrary::AddConstraintBetween(World, ETransformConstraintType::Parent, Sword.Actor, NAME_None,
		Hero.ControlRig, MainSRT, true, EControlRigConstraintCreationTime::CurrentFrame);
	Constraints.Add(SourceSwordConstraint);
	// The held Sword follows MainSRT from frame 0, the export start, to frame 20
	MovePlayhead(0);
	UTickableConstraint* SourceHeldConstraint = UControlRigSequencerEditorLibrary::AddConstraintBetween(World, ETransformConstraintType::Parent, HeldSword.Actor, NAME_None,
		Hero.ControlRig, MainSRT, true, EControlRigConstraintCreationTime::CurrentFrame);
	Constraints.Add(SourceHeldConstraint);
	TestTrue(TEXT("The held Sword's constraint is keyed off at frame 20"), SourceHeldConstraint && UControlRigSequencerEditorLibrary::SetConstraintActiveKey(SourceHeldConstraint, false, FFrameNumber(20)));
	const UTickableParentConstraint* SourceBoxParent = Cast<UTickableParentConstraint>(SourceBoxConstraint);
	const UTickableParentConstraint* SourceSwordParent = Cast<UTickableParentConstraint>(SourceSwordConstraint);
	TestTrue(TEXT("Both source constraints are parent constraints"), SourceBoxParent && SourceSwordParent);
	if (!SourceBoxParent || !SourceSwordParent)
	{
		return false;
	}
	UMovieSceneControlRigParameterSection* HeroSection = Hero.GetFirstSection();
	TestTrue(TEXT("The source Box constraint is active from frame 10 to 20"), !IsConstraintActiveAt(HeroSection, *SourceBoxParent, 5)
		&& IsConstraintActiveAt(HeroSection, *SourceBoxParent, 15) && !IsConstraintActiveAt(HeroSection, *SourceBoxParent, 25));
	TestTrue(TEXT("The source Sword constraint is active from frame 5"), !IsConstraintActiveAt(Sword.Section, *SourceSwordParent, 2)
		&& IsConstraintActiveAt(Sword.Section, *SourceSwordParent, 15));
	TestTrue(TEXT("The source held Sword constraint is active from frame 0 to 20"), SourceHeldConstraint && IsConstraintActiveAt(HeldSword.Section, *SourceHeldConstraint, 0)
		&& IsConstraintActiveAt(HeldSword.Section, *SourceHeldConstraint, 15) && !IsConstraintActiveAt(HeldSword.Section, *SourceHeldConstraint, 25));

	const TArray<FFrameNumber> Frames = { FFrameNumber(0), FFrameNumber(5), FFrameNumber(15), FFrameNumber(25), FFrameNumber(30) };
	const TArray<int32> KeyFrames = { 0, 4, 5, 9, 10, 15, 19, 20, 25, 30 };
	const TArray<FTransform> HeroBoxWorld = UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(LevelSequence, Hero.ControlRig, Box, Frames);
	const TArray<FTransform> SwordWorld = UControlRigSequencerEditorLibrary::GetActorWorldTransforms(LevelSequence, Sword.Actor, Frames);
	const TArray<FTransform> HeldSwordWorld = UControlRigSequencerEditorLibrary::GetActorWorldTransforms(LevelSequence, HeldSword.Actor, Frames);
	const TArray<FTransform> TargetBoxWorldBefore = UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(LevelSequence, TargetHero.ControlRig, Box, Frames);
	const TArray<FTransform> TargetSwordWorldBefore = UControlRigSequencerEditorLibrary::GetActorWorldTransforms(LevelSequence, TargetSword.Actor, Frames);
	// The Sword's channel values at frames 0, 2 and 15, which the file holds; its constraint holds it from frame 5
	TArray<TArray<double>> SwordChannels;
	for (int32 Axis = 0; Axis < 3; ++Axis)
	{
		SwordChannels.Add(EvaluateLocation(*Sword.Section, Axis, { 0, 2, 15 }));
	}
	if (!TestTrue(TEXT("A world transform per frame"), HeroBoxWorld.Num() == Frames.Num() && SwordWorld.Num() == Frames.Num() && HeldSwordWorld.Num() == Frames.Num()
		&& TargetBoxWorldBefore.Num() == Frames.Num() && TargetSwordWorldBefore.Num() == Frames.Num()))
	{
		return false;
	}
	TArray<FVector> HeroBoxKeys;
	for (const int32 Frame : KeyFrames)
	{
		HeroBoxKeys.Add(GetLocalLocation(LevelSequence, Hero.ControlRig, Box, Frame));
	}
	const auto Shifted = [&Frames](int32 Offset)
	{
		TArray<FFrameNumber> ShiftedFrames;
		for (const FFrameNumber& Frame : Frames)
		{
			ShiftedFrames.Add(FFrameNumber(Frame.Value + Offset));
		}
		return ShiftedFrames;
	};

	// One file with Hero and Sword, and one with Hero alone
	FExportRequest ExportRequest;
	ExportRequest.World = World;
	ExportRequest.Sequence = LevelSequence;
	ExportRequest.Bindings = { Hero.Binding, Sword.Binding };
	if (!TestTrue(TEXT("Export of Hero and Sword succeeded"), ExportToFile(ExportRequest, AllPath).bSuccess))
	{
		return false;
	}
	ExportRequest.Bindings = { Hero.Binding };
	if (!TestTrue(TEXT("Export of Hero succeeded"), ExportToFile(ExportRequest, HeroPath).bSuccess))
	{
		return false;
	}
	ExportRequest.Bindings = { Hero.Binding, HeldSword.Binding };
	if (!TestTrue(TEXT("Export of Hero and the held Sword succeeded"), ExportToFile(ExportRequest, HeldPath).bSuccess))
	{
		return false;
	}
	Tests::TestValidates(*this, TEXT("Validating the export of Hero and Sword"), AllPath);
	Tests::TestValidates(*this, TEXT("Validating the export of Hero"), HeroPath);
	Tests::TestValidates(*this, TEXT("Validating the export of Hero and the held Sword"), HeldPath);
	FUSDAnimFile File;
	FUSDAnimMessages ReadMessages;
	if (!TestTrue(TEXT("The file reads back"), ReadFile(AllPath, File, ReadMessages)))
	{
		return false;
	}
	TestEqual(TEXT("The file has both constraints"), CountFileConstraints(File), 2);
	const int32 InsertedFrames = FFrameRate::TransformTime(FFrameTime(File.Header.ExportEnd - File.Header.ExportStart), File.Header.TickResolution,
		File.Header.DisplayRate).RoundToFrame().Value + 1;

	const auto Import = [this](const FImportRequest& Request, const FString& Path)
	{
		const FUSDAnimResult Imported = ImportFromFile(Request, Path);
		for (const FString& Error : Imported.Messages.Errors)
		{
			AddError(Error);
		}
		return TestTrue(TEXT("Import succeeded"), Imported.bSuccess);
	};
	const auto TestBoxWorld = [this, LevelSequence, Box](const TCHAR* What, const FRigActor& RigActor, const TArray<FFrameNumber>& AtFrames, const TArray<FTransform>& Expected)
	{
		const TArray<FTransform> Actual = UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(LevelSequence, RigActor.ControlRig, Box, AtFrames);
		if (!TestTrue(What, LocationsNearlyEqual(Expected, Actual)))
		{
			AddInfo(FString::Printf(TEXT("Expected %s; got %s"), *DescribeLocations(Expected), *DescribeLocations(Actual)));
		}
	};
	const auto TestActorWorld = [this, LevelSequence](const TCHAR* What, AActor* Actor, const TArray<FFrameNumber>& AtFrames, const TArray<FTransform>& Expected)
	{
		const TArray<FTransform> Actual = UControlRigSequencerEditorLibrary::GetActorWorldTransforms(LevelSequence, Actor, AtFrames);
		if (!TestTrue(What, LocationsNearlyEqual(Expected, Actual)))
		{
			AddInfo(FString::Printf(TEXT("Expected %s; got %s"), *DescribeLocations(Expected), *DescribeLocations(Actual)));
		}
	};
	const auto TestSameConstraint = [this](const TCHAR* What, const UTickableParentConstraint& Expected, const UTickableParentConstraint& Actual)
	{
		TestTrue(FString::Printf(TEXT("%s keeps the file's offset settings"), What),
			Actual.bMaintainOffset == Expected.bMaintainOffset && Actual.bDynamicOffset == Expected.bDynamicOffset);
		// A dynamic offset follows the child's keys, so only a static one is compared
		if (!Expected.bDynamicOffset)
		{
			TestTrue(FString::Printf(TEXT("%s has the file's offset"), What), Actual.OffsetTransform.Equals(Expected.OffsetTransform, 0.01));
		}
	};

	// Onto the second Hero and Sword: both constraints are made again with the file's settings and active keys, and leave the children's keys as they are
	FImportRequest ImportRequest;
	ImportRequest.World = World;
	ImportRequest.Sequence = LevelSequence;
	ImportRequest.TargetBindings = { TargetHero.Binding, TargetSword.Binding };
	ImportRequest.Options.ImportTime = EUSDAnimImportTime::SpecifiedFrame;
	ImportRequest.Options.SpecifiedFrame = FFrameNumber(0);
	ImportRequest.Options.bImportRelative = false;
	if (!Import(ImportRequest, AllPath))
	{
		return false;
	}
	UTickableParentConstraint* TargetBoxConstraint = FindOnlyParentConstraint(*World, TargetHero.ControlRig, Box);
	UTickableParentConstraint* TargetSwordConstraint = FindOnlyParentConstraint(*World, TargetSword.Actor, NAME_None);
	Constraints.Add(TargetBoxConstraint);
	Constraints.Add(TargetSwordConstraint);
	TestNotNull(TEXT("The import gives the target Box one parent constraint"), TargetBoxConstraint);
	TestNotNull(TEXT("The import gives the target Sword one parent constraint"), TargetSwordConstraint);
	if (!TargetBoxConstraint || !TargetSwordConstraint)
	{
		return false;
	}
	TestTrue(TEXT("The target Box's parent is the Prop"), IsComponentParent(*TargetBoxConstraint, Prop.Actor->GetRootComponent()));
	TestTrue(TEXT("The target Sword's parent is the target Hero's MainSRT"), IsControlParent(*TargetSwordConstraint, TargetHero.ControlRig, MainSRT));
	TestSameConstraint(TEXT("The target Box constraint"), *SourceBoxParent, *TargetBoxConstraint);
	TestSameConstraint(TEXT("The target Sword constraint"), *SourceSwordParent, *TargetSwordConstraint);
	UMovieSceneControlRigParameterSection* TargetHeroSection = TargetHero.GetFirstSection();
	TestTrue(TEXT("The target Box constraint is active from frame 10 to 20"), !IsConstraintActiveAt(TargetHeroSection, *TargetBoxConstraint, 5)
		&& IsConstraintActiveAt(TargetHeroSection, *TargetBoxConstraint, 15) && !IsConstraintActiveAt(TargetHeroSection, *TargetBoxConstraint, 25));
	TestFalse(TEXT("The target Box constraint is inactive after the inserted range"), IsConstraintActiveAt(TargetHeroSection, *TargetBoxConstraint, 15 + InsertedFrames));
	TestTrue(TEXT("The target Sword constraint is active from frame 5"), !IsConstraintActiveAt(TargetSword.Section, *TargetSwordConstraint, 2)
		&& IsConstraintActiveAt(TargetSword.Section, *TargetSwordConstraint, 15));
	TestFalse(TEXT("The target Sword constraint is inactive after the inserted range"), IsConstraintActiveAt(TargetSword.Section, *TargetSwordConstraint, 15 + InsertedFrames));

	bool bSameBoxKeys = true;
	for (int32 Index = 0; Index < KeyFrames.Num(); ++Index)
	{
		bSameBoxKeys &= GetLocalLocation(LevelSequence, TargetHero.ControlRig, Box, KeyFrames[Index]).Equals(HeroBoxKeys[Index], 0.01);
	}
	TestTrue(TEXT("The target Box has the file's keys"), bSameBoxKeys);
	for (int32 Axis = 0; Axis < 3; ++Axis)
	{
		TestTrue(FString::Printf(TEXT("The target Sword has the file's location keys on axis %d"), Axis),
			ValuesNearlyEqual(EvaluateLocation(*Sword.Section, Axis, KeyFrames), EvaluateLocation(*TargetSword.Section, Axis, KeyFrames)));
	}
	TestBoxWorld(TEXT("The target Box follows the file's world pose"), TargetHero, Frames, HeroBoxWorld);
	TestActorWorld(TEXT("The target Sword follows the file's world pose"), TargetSword.Actor, Frames, SwordWorld);
	TestBoxWorld(TEXT("After the inserted range, the target Box has its own world pose"), TargetHero, Shifted(InsertedFrames), TargetBoxWorldBefore);
	TestActorWorld(TEXT("After the inserted range, the target Sword has its own world pose"), TargetSword.Actor, Shifted(InsertedFrames), TargetSwordWorldBefore);

	// With constraint creation off, Box is keyed from its baked world transforms instead
	FImportRequest BakedRequest = ImportRequest;
	BakedRequest.TargetBindings = { BakedHero.Binding };
	BakedRequest.Options.bCreateConstraints = false;
	if (!Import(BakedRequest, HeroPath))
	{
		return false;
	}
	TestTrue(TEXT("With constraint creation off, Box gets no constraint"), UControlRigSequencerEditorLibrary::GetConstraintsForObject(World, BakedHero.ControlRig, Box).IsEmpty());
	TestBoxWorld(TEXT("Keyed from baked data, Box follows the file's world pose"), BakedHero, Frames, HeroBoxWorld);

	// A control the control filter leaves out gets none of the file's constraints either
	FImportRequest FilteredRequest = BakedRequest;
	FilteredRequest.Options.bCreateConstraints = true;
	FilteredRequest.Options.ControlFilter = { MainSRT };
	if (!Import(FilteredRequest, HeroPath))
	{
		return false;
	}
	const TArray<UTickableConstraint*> FilteredBoxConstraints = UControlRigSequencerEditorLibrary::GetConstraintsForObject(World, BakedHero.ControlRig, Box);
	for (UTickableConstraint* Made : FilteredBoxConstraints)
	{
		Constraints.Add(Made);
	}
	TestTrue(TEXT("Box, which the control filter leaves out, gets no constraint"), FilteredBoxConstraints.IsEmpty());

	// Preferring baked data, a Sword keyed from its baked world transforms gets none of its constraints, which would apply on top of them
	FImportRequest PreferBakedRequest = ImportRequest;
	PreferBakedRequest.TargetBindings = { BakedSword.Binding };
	PreferBakedRequest.Options.bPreferBakedTransforms = true;
	if (!Import(PreferBakedRequest, AllPath))
	{
		return false;
	}
	const TArray<UTickableConstraint*> BakedSwordConstraints = UControlRigSequencerEditorLibrary::GetConstraintsForObject(World, BakedSword.Actor, NAME_None);
	for (UTickableConstraint* Made : BakedSwordConstraints)
	{
		Constraints.Add(Made);
	}
	TestTrue(TEXT("The Sword keyed from baked transforms gets no constraint"), BakedSwordConstraints.IsEmpty());
	TestActorWorld(TEXT("Keyed from baked transforms, the Sword follows the file's world pose"), BakedSword.Actor, Frames, SwordWorld);

	// Back onto Hero and Sword: their constraints are reused, and take the file's active keys over the inserted range
	FImportRequest ReuseRequest = ImportRequest;
	ReuseRequest.TargetBindings = { Hero.Binding, Sword.Binding };
	if (!Import(ReuseRequest, AllPath))
	{
		return false;
	}
	const TArray<UTickableConstraint*> HeroBoxConstraints = UControlRigSequencerEditorLibrary::GetConstraintsForObject(World, Hero.ControlRig, Box);
	const TArray<UTickableConstraint*> SwordConstraints = UControlRigSequencerEditorLibrary::GetConstraintsForObject(World, Sword.Actor, NAME_None);
	TestTrue(TEXT("Hero's Box keeps its one constraint"), HeroBoxConstraints.Num() == 1 && HeroBoxConstraints[0] == SourceBoxConstraint);
	TestTrue(TEXT("The Sword keeps its one constraint"), SwordConstraints.Num() == 1 && SwordConstraints[0] == SourceSwordConstraint);
	TestTrue(TEXT("Hero's Box constraint is active from frame 10 to 20, in the inserted range and after it"),
		IsConstraintActiveAt(HeroSection, *SourceBoxParent, 15) && !IsConstraintActiveAt(HeroSection, *SourceBoxParent, 25)
		&& IsConstraintActiveAt(HeroSection, *SourceBoxParent, 15 + InsertedFrames) && !IsConstraintActiveAt(HeroSection, *SourceBoxParent, 25 + InsertedFrames));
	TestBoxWorld(TEXT("Back on Hero, Box follows the file's world pose"), Hero, Frames, HeroBoxWorld);
	TestActorWorld(TEXT("Back on the Sword, it follows the file's world pose"), Sword.Actor, Frames, SwordWorld);
	TestActorWorld(TEXT("After the inserted range, the Sword keeps its own world pose"), Sword.Actor, Shifted(InsertedFrames), SwordWorld);

	// With Import Relative, the Sword starts where its target stands, and its keys under the constraint keep the file's offset from MainSRT
	FImportRequest RelativeRequest = ImportRequest;
	RelativeRequest.TargetBindings = { TargetHero.Binding, RelativeSword.Binding };
	RelativeRequest.Options.bImportRelative = true;
	if (!Import(RelativeRequest, AllPath))
	{
		return false;
	}
	MovePlayhead(60);
	UTickableParentConstraint* RelativeSwordConstraint = FindOnlyParentConstraint(*World, RelativeSword.Actor, NAME_None);
	Constraints.Add(RelativeSwordConstraint);
	TestNotNull(TEXT("Import Relative gives the Sword its constraint"), RelativeSwordConstraint);
	TestActorWorld(TEXT("With Import Relative, the Sword starts where it stands"), RelativeSword.Actor, { FFrameNumber(0) },
		{ FTransform(SwordWorld[0].GetLocation() + Elsewhere) });
	TestActorWorld(TEXT("With Import Relative, the constrained Sword follows the file's world pose"), RelativeSword.Actor,
		{ FFrameNumber(5), FFrameNumber(15), FFrameNumber(25), FFrameNumber(30) }, { SwordWorld[1], SwordWorld[2], SwordWorld[3], SwordWorld[4] });

	// The held Sword starts constrained, so Import Relative keeps every key, also those after MainSRT lets it go
	RelativeRequest.TargetBindings = { TargetHero.Binding, RelativeHeldSword.Binding };
	if (!Import(RelativeRequest, HeldPath))
	{
		return false;
	}
	UTickableParentConstraint* RelativeHeldConstraint = FindOnlyParentConstraint(*World, RelativeHeldSword.Actor, NAME_None);
	Constraints.Add(RelativeHeldConstraint);
	TestNotNull(TEXT("Import Relative gives the held Sword its constraint"), RelativeHeldConstraint);
	TestActorWorld(TEXT("With Import Relative, the held Sword follows the file's world pose"), RelativeHeldSword.Actor, Frames, HeldSwordWorld);

	// From frame 0 the freed Sword follows the target Hero's MainSRT, and the carried and released Swords the Prop, which lets go of the released
	// Sword at frame 10 and grabs the grabbed Sword there, all keyed as the Constraints panel keys them
	const FFrameNumber ImportFrame(10);
	MovePlayhead(0);
	UTickableConstraint* FreedConstraint = UControlRigSequencerEditorLibrary::AddConstraintBetween(World, ETransformConstraintType::Parent, FreedSword.Actor, NAME_None,
		TargetHero.ControlRig, MainSRT, true, EControlRigConstraintCreationTime::CurrentFrame);
	UTickableConstraint* CarriedConstraint = UControlRigSequencerEditorLibrary::AddConstraintBetween(World, ETransformConstraintType::Parent, CarriedSword.Actor, NAME_None,
		Prop.Actor, NAME_None, true, EControlRigConstraintCreationTime::CurrentFrame);
	UTickableConstraint* ReleaseConstraint = UControlRigSequencerEditorLibrary::AddConstraintBetween(World, ETransformConstraintType::Parent, ReleasedSword.Actor, NAME_None,
		Prop.Actor, NAME_None, true, EControlRigConstraintCreationTime::CurrentFrame);
	MovePlayhead(ImportFrame.Value);
	UTickableConstraint* GrabConstraint = UControlRigSequencerEditorLibrary::AddConstraintBetween(World, ETransformConstraintType::Parent, GrabbedSword.Actor, NAME_None,
		Prop.Actor, NAME_None, true, EControlRigConstraintCreationTime::CurrentFrame);
	for (UTickableConstraint* TargetConstraint : { FreedConstraint, CarriedConstraint, ReleaseConstraint, GrabConstraint })
	{
		Constraints.Add(TargetConstraint);
	}
	TestTrue(TEXT("Each target Sword has its own constraint"), FreedConstraint && CarriedConstraint && ReleaseConstraint && GrabConstraint);
	if (!FreedConstraint || !CarriedConstraint || !ReleaseConstraint || !GrabConstraint)
	{
		return false;
	}
	TestTrue(TEXT("The released Sword's constraint is keyed off at frame 10"), UControlRigSequencerEditorLibrary::SetConstraintActiveKey(ReleaseConstraint, false, ImportFrame));
	TestTrue(TEXT("The freed and carried Swords' own constraints are active at frame 10"), IsConstraintActiveAt(FreedSword.Section, *FreedConstraint, ImportFrame.Value)
		&& IsConstraintActiveAt(CarriedSword.Section, *CarriedConstraint, ImportFrame.Value));
	TestTrue(TEXT("The Prop grabs the grabbed Sword and lets go of the released one exactly at frame 10"),
		!IsConstraintActiveAt(GrabbedSword.Section, *GrabConstraint, ImportFrame.Value - 1) && IsConstraintActiveAt(GrabbedSword.Section, *GrabConstraint, ImportFrame.Value)
		&& IsConstraintActiveAt(ReleasedSword.Section, *ReleaseConstraint, ImportFrame.Value - 1) && !IsConstraintActiveAt(ReleasedSword.Section, *ReleaseConstraint, ImportFrame.Value));
	// GetActorWorldTransforms doesn't evaluate constraints for a single frame at the playhead
	MovePlayhead(0);
	FImportRequest HeldTargetRequest = RelativeRequest;
	HeldTargetRequest.Options.SpecifiedFrame = ImportFrame;
	const int32 EndFrame = ImportFrame.Value + InsertedFrames;
	// The file's frames 5 to 30, where its constraint holds the Sword, at the import frame
	const TArray<FFrameNumber> FileHeldFrames = { FFrameNumber(15), FFrameNumber(25), FFrameNumber(35), FFrameNumber(40) };
	const TArray<FTransform> FileHeldWorld = { SwordWorld[1], SwordWorld[2], SwordWorld[3], SwordWorld[4] };
	const auto KeepConstraints = [&Constraints, World](AActor* Actor)
	{
		for (UTickableConstraint* ActorConstraint : UControlRigSequencerEditorLibrary::GetConstraintsForObject(World, Actor, NAME_None))
		{
			Constraints.AddUnique(ActorConstraint);
		}
	};

	// The file's constraint matches the freed Sword's and is off at the export start, so the Sword starts free where its constraint held it
	const TArray<FTransform> FreedWorld = UControlRigSequencerEditorLibrary::GetActorWorldTransforms(LevelSequence, FreedSword.Actor, { ImportFrame });
	HeldTargetRequest.TargetBindings = { TargetHero.Binding, FreedSword.Binding };
	if (!Import(HeldTargetRequest, AllPath))
	{
		return false;
	}
	const TArray<UTickableConstraint*> FreedConstraints = UControlRigSequencerEditorLibrary::GetConstraintsForObject(World, FreedSword.Actor, NAME_None);
	TestTrue(TEXT("The freed Sword keeps its one constraint"), FreedConstraints.Num() == 1 && FreedConstraints[0] == FreedConstraint);
	TestFalse(TEXT("The file's active keys turn the freed Sword's constraint off at the import frame"), IsConstraintActiveAt(FreedSword.Section, *FreedConstraint, ImportFrame.Value));
	TestActorWorld(TEXT("With Import Relative, the freed Sword starts where its constraint held it"), FreedSword.Actor, { ImportFrame }, FreedWorld);
	TestActorWorld(TEXT("With Import Relative, the freed Sword follows the file's world pose once its constraint is back on"), FreedSword.Actor, FileHeldFrames, FileHeldWorld);

	// The Prop holds the carried Sword across the inserted range, so its keys there are offsets from the Prop, starting from its own
	const TArray<FTransform> CarriedWorld = UControlRigSequencerEditorLibrary::GetActorWorldTransforms(LevelSequence, CarriedSword.Actor, { ImportFrame });
	TArray<double> CarriedAtImport;
	for (int32 Axis = 0; Axis < 3; ++Axis)
	{
		CarriedAtImport.Add(EvaluateLocation(*CarriedSword.Section, Axis, { ImportFrame.Value })[0]);
	}
	HeldTargetRequest.TargetBindings = { TargetHero.Binding, CarriedSword.Binding };
	if (!Import(HeldTargetRequest, AllPath))
	{
		return false;
	}
	KeepConstraints(CarriedSword.Actor);
	TestTrue(TEXT("The Prop still holds the carried Sword at the import frame"), IsConstraintActiveAt(CarriedSword.Section, *CarriedConstraint, ImportFrame.Value));
	TestActorWorld(TEXT("With Import Relative, the carried Sword starts where the Prop holds it"), CarriedSword.Actor, { ImportFrame }, CarriedWorld);
	// Before the file's constraint, the keys move to the carried Sword's own value; under it, they keep the file's offsets from MainSRT
	const TArray<int32> CarriedFrames = { ImportFrame.Value + 2, ImportFrame.Value + 15 };
	for (int32 Axis = 0; Axis < 3; ++Axis)
	{
		const TArray<double> Expected = { CarriedAtImport[Axis] + SwordChannels[Axis][1] - SwordChannels[Axis][0], SwordChannels[Axis][2] };
		const TArray<double> Actual = EvaluateLocation(*CarriedSword.Section, Axis, CarriedFrames);
		TestTrue(FString::Printf(TEXT("With Import Relative, the carried Sword's channel %d in the range (%s, expected %s)"), Axis,
			*Describe(CarriedFrames, Actual), *Describe(CarriedFrames, Expected)), ValuesNearlyEqual(Expected, Actual));
	}

	// Insert moves the grab at the import frame to the end of the inserted range, so the grabbed Sword starts free where the Prop held it
	const TArray<FTransform> GrabbedWorld = UControlRigSequencerEditorLibrary::GetActorWorldTransforms(LevelSequence, GrabbedSword.Actor, { ImportFrame });
	HeldTargetRequest.TargetBindings = { TargetHero.Binding, GrabbedSword.Binding };
	if (!Import(HeldTargetRequest, AllPath))
	{
		return false;
	}
	KeepConstraints(GrabbedSword.Actor);
	TestTrue(TEXT("Insert moves the grab to the end of the inserted range"), !IsConstraintActiveAt(GrabbedSword.Section, *GrabConstraint, ImportFrame.Value)
		&& !IsConstraintActiveAt(GrabbedSword.Section, *GrabConstraint, EndFrame - 1) && IsConstraintActiveAt(GrabbedSword.Section, *GrabConstraint, EndFrame));
	TestActorWorld(TEXT("With Import Relative, the grabbed Sword starts free where the Prop held it"), GrabbedSword.Actor, { ImportFrame }, GrabbedWorld);
	TestActorWorld(TEXT("With Import Relative, the grabbed Sword follows the file's world pose under the file's constraint"), GrabbedSword.Actor, FileHeldFrames, FileHeldWorld);

	// Insert moves the release at the import frame to the end of the inserted range, so the Prop holds the released Sword across it, from the
	// offset the Sword had just before the frame
	const TArray<FTransform> ReleasedWorld = UControlRigSequencerEditorLibrary::GetActorWorldTransforms(LevelSequence, ReleasedSword.Actor, { ImportFrame });
	HeldTargetRequest.TargetBindings = { TargetHero.Binding, ReleasedSword.Binding };
	if (!Import(HeldTargetRequest, AllPath))
	{
		return false;
	}
	KeepConstraints(ReleasedSword.Actor);
	TestTrue(TEXT("Insert moves the release to the end of the inserted range"), IsConstraintActiveAt(ReleasedSword.Section, *ReleaseConstraint, ImportFrame.Value)
		&& IsConstraintActiveAt(ReleasedSword.Section, *ReleaseConstraint, EndFrame - 1) && !IsConstraintActiveAt(ReleasedSword.Section, *ReleaseConstraint, EndFrame));
	TestActorWorld(TEXT("With Import Relative, the released Sword starts where the Prop holds it"), ReleasedSword.Actor, { ImportFrame }, ReleasedWorld);

	// Frames 0 to 5, before the Prop grabs Box at frame 10 with the single true key the Constraints panel keys: the constraint is inactive there
	FImportRequest EarlyRequest;
	EarlyRequest.World = World;
	EarlyRequest.Sequence = LevelSequence;
	EarlyRequest.TargetBindings = { TargetHero.Binding };
	EarlyRequest.Options.ImportTime = EUSDAnimImportTime::SpecifiedFrame;
	EarlyRequest.Options.SpecifiedFrame = FFrameNumber(0);
	EarlyRequest.Options.bImportRelative = false;
	EarlyRequest.Options.bUseSourceRange = true;
	EarlyRequest.Options.SourceStartFrame = FFrameNumber(0);
	EarlyRequest.Options.SourceEndFrame = FFrameNumber(5);
	EarlyRequest.bPreviewOnly = true;
	const FUSDAnimResult EarlyPreview = ImportFromFile(EarlyRequest, HeroPath);
	const FUSDAnimMatchEntry* EarlyBox = EarlyPreview.Match.Entries.FindByPredicate([](const FUSDAnimMatchEntry& Entry)
	{
		return Entry.Label.StartsWith(TEXT("Constraint Box ->"));
	});
	TestTrue(TEXT("A source range before Box's constraint is keyed skips it"), EarlyBox && EarlyBox->Status == EUSDAnimMatchStatus::Skipped
		&& EarlyBox->Detail == TEXT("outside the source range"));
	return true;
#else
	return true;
#endif // USE_USD_SDK
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDImportCharacterTargetsTest,
	"Plugins.SequencerAnimUSD.Import.CharacterTargets",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

/**
 * Exports Hero, with a Control Rig track, and a Sword prop, then previews importing them onto a Villain and an Axe, which share no GUID, label
 * or name with them: they pair by Control Rig and by actor class. Chosen targets then leave the Sword out, put Hero on a binding that isn't
 * selected, and lose a binding to an earlier character. Last, an import with chosen targets alone puts the Sword's keys on the Axe.
 */
bool FSequencerAnimUSDImportCharacterTargetsTest::RunTest(const FString& Parameters)
{
#if USE_USD_SDK
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests::ImportTestsPrivate;

	USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Game/Tests/Animation/ControlRig/BasicIKChain.BasicIKChain"), nullptr, LOAD_NoWarn | LOAD_Quiet);
	UObject* Rig = LoadObject<UObject>(nullptr, TEXT("/Game/Animation/ControlRig/BasicControls_CtrlRig.BasicControls_CtrlRig"), nullptr, LOAD_NoWarn | LOAD_Quiet);
	if (!Mesh || !Rig)
	{
		AddWarning(TEXT("The BasicIKChain mesh and BasicControls_CtrlRig do not load; skipping"));
		return true;
	}
	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	TestNotNull(TEXT("Editor world"), World);
	if (!World)
	{
		return false;
	}
	const Tests::FEditorWorldDirtyGuard DirtyGuard(World);
	ULevelSequence* PreviousSequence = ULevelSequenceEditorBlueprintLibrary::GetCurrentLevelSequence();
	// FControlRigEditMode::ModeName, which adding a Control Rig track turns on
	const FEditorModeID AnimationMode(TEXT("EditMode.ControlRig"));
	const bool bAnimationModeWasActive = GLevelEditorModeTools().IsModeActive(AnimationMode);

	// Sequencer edits the sequence as an asset, so it lives in a package
	UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Game/Automation/SequencerAnimUSD/%s/Sequence"), *FGuid::NewGuid().ToString()));
	const TStrongObjectPtr<ULevelSequence> Sequence(NewObject<ULevelSequence>(Package, TEXT("Sequence"), RF_Public | RF_Standalone | RF_Transactional));
	Sequence->Initialize();
	UMovieScene* MovieScene = Sequence->GetMovieScene();
	MovieScene->SetDisplayRate(FFrameRate(30, 1));
	MovieScene->SetPlaybackRange(FFrameNumber(0), MovieScene->GetTickResolution().AsFrameNumber(1.0).Value);
	FRigActor Hero = SpawnRigActor(*World, *Sequence, *Mesh, TEXT("USDAnimTargetsHero"));
	FRigActor Villain = SpawnRigActor(*World, *Sequence, *Mesh, TEXT("USDAnimTargetsVillain"));
	FPropActor Sword = SpawnPropActor(*World, *Sequence, TEXT("USDAnimTargetsSword"));
	FPropActor Axe = SpawnPropActor(*World, *Sequence, TEXT("USDAnimTargetsAxe"));
	const FString FilePath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDTargets-"), TEXT(".usda"));
	ON_SCOPE_EXIT
	{
		ULevelSequenceEditorBlueprintLibrary::CloseLevelSequence();
		if (PreviousSequence)
		{
			ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(PreviousSequence);
		}
		if (!bAnimationModeWasActive && GLevelEditorModeTools().IsModeActive(AnimationMode))
		{
			GLevelEditorModeTools().DeactivateMode(AnimationMode);
		}
		for (AActor* Actor : TArray<AActor*>{ Hero.Actor, Villain.Actor, Sword.Actor, Axe.Actor })
		{
			if (Actor)
			{
				World->DestroyActor(Actor);
			}
		}
		Sequence->ClearFlags(RF_Public | RF_Standalone);
		Package->SetDirtyFlag(false);
		IFileManager::Get().Delete(*FilePath);
	};
	const bool bSpawned = Hero.Actor && Villain.Actor && Sword.Actor && Axe.Actor;
	TestTrue(TEXT("Every actor spawned with its tracks"), bSpawned && Sword.Section && Axe.Section);
	if (!bSpawned || !Sword.Section || !Axe.Section)
	{
		return false;
	}

	// The Sword moves along X; the Axe has no keys
	KeyLocation(*Sword.Section, 0, 0, 0.0);
	KeyLocation(*Sword.Section, 0, 30, 100.0);
	Package->SetDirtyFlag(false);
	if (!TestTrue(TEXT("The sequence opens in Sequencer"), ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(Sequence.Get())))
	{
		return false;
	}
	AddRigTrack(*World, *Sequence, *Rig, Hero);
	AddRigTrack(*World, *Sequence, *Rig, Villain);
	TestTrue(TEXT("Hero and the Villain have a BasicControls track"), Hero.ControlRig && Villain.ControlRig);
	if (!Hero.ControlRig || !Villain.ControlRig)
	{
		return false;
	}
	ULevelSequence* LevelSequence = Sequence.Get();
	const FName Box(TEXT("Box"));
	if (!TestTrue(TEXT("BasicControls_CtrlRig has a Box transform control"), IsTransformControl(GetControlType(*Hero.ControlRig, Box))))
	{
		return false;
	}
	KeyLocalLocation(LevelSequence, Hero.ControlRig, Box, 0, FVector(10.0, 0.0, 0.0));
	KeyLocalLocation(LevelSequence, Hero.ControlRig, Box, 30, FVector(30.0, 0.0, 20.0));
	const FVector VillainBoxBefore = GetLocalLocation(LevelSequence, Villain.ControlRig, Box, 15);

	FExportRequest ExportRequest;
	ExportRequest.World = World;
	ExportRequest.Sequence = LevelSequence;
	ExportRequest.Bindings = { Hero.Binding, Sword.Binding };
	if (!TestTrue(TEXT("Export of Hero and the Sword succeeded"), ExportToFile(ExportRequest, FilePath).bSuccess))
	{
		return false;
	}

	const auto TestTarget = [this](const FString& What, const FUSDAnimResult& Result, int32 FileCharacterIndex, const FGuid& Binding, const TCHAR* MatchedBy)
	{
		const FUSDAnimCharacterMatch* Match = Result.Match.Characters.IsValidIndex(FileCharacterIndex) ? &Result.Match.Characters[FileCharacterIndex] : nullptr;
		TestTrue(FString::Printf(TEXT("%s has the expected target"), *What), Match && Match->TargetBinding == Binding);
		TestEqual(FString::Printf(TEXT("%s's pairing"), *What), Match ? Match->MatchedBy : FString(), FString(MatchedBy));
	};

	// File character 0 is Hero and 1 the Sword, in export order
	FImportRequest Request;
	Request.World = World;
	Request.Sequence = LevelSequence;
	Request.TargetBindings = { Villain.Binding, Axe.Binding };
	Request.Options.ImportTime = EUSDAnimImportTime::SpecifiedFrame;
	Request.Options.SpecifiedFrame = FFrameNumber(0);
	Request.Options.bImportRelative = false;
	Request.bPreviewOnly = true;
	const FUSDAnimResult ByContents = ImportFromFile(Request, FilePath);
	TestTrue(TEXT("The preview onto the Villain and the Axe succeeds"), ByContents.bSuccess);
	TestTarget(TEXT("Hero"), ByContents, 0, Villain.Binding, TEXT("Control Rig"));
	TestTarget(TEXT("The Sword"), ByContents, 1, Axe.Binding, TEXT("actor class"));

	// No binding leaves the Sword out
	FImportRequest LeaveOutRequest = Request;
	LeaveOutRequest.CharacterTargets.Add(1, FGuid());
	const FUSDAnimResult LeftOut = ImportFromFile(LeaveOutRequest, FilePath);
	TestTarget(TEXT("Hero, next to a left-out Sword"), LeftOut, 0, Villain.Binding, TEXT("Control Rig"));
	TestTarget(TEXT("The left-out Sword"), LeftOut, 1, FGuid(), TEXT("left out"));
	const FUSDAnimMatchEntry* SwordEntry = LeftOut.Match.Entries.FindByPredicate([](const FUSDAnimMatchEntry& Entry)
	{
		return Entry.FileCharacterIndex == 1;
	});
	TestTrue(TEXT("The left-out Sword's entry is skipped"), SwordEntry && SwordEntry->Status == EUSDAnimMatchStatus::Skipped);

	// A chosen binding needn't be selected
	FImportRequest ChosenHeroRequest = Request;
	ChosenHeroRequest.CharacterTargets.Add(0, Hero.Binding);
	const FUSDAnimResult ChosenHero = ImportFromFile(ChosenHeroRequest, FilePath);
	TestTarget(TEXT("Hero, chosen onto itself"), ChosenHero, 0, Hero.Binding, TEXT("chosen"));
	TestTrue(TEXT("Hero's target is marked as chosen"), ChosenHero.Match.Characters.IsValidIndex(0) && ChosenHero.Match.Characters[0].bChosenTarget);
	TestTarget(TEXT("The Sword, next to a chosen Hero"), ChosenHero, 1, Axe.Binding, TEXT("actor class"));

	// A binding chosen for two characters goes to the first
	FImportRequest SharedRequest = Request;
	SharedRequest.CharacterTargets.Add(0, Villain.Binding);
	SharedRequest.CharacterTargets.Add(1, Villain.Binding);
	const FUSDAnimResult Shared = ImportFromFile(SharedRequest, FilePath);
	TestTarget(TEXT("Hero, chosen onto the Villain first"), Shared, 0, Villain.Binding, TEXT("chosen"));
	TestTarget(TEXT("The Sword, chosen onto the Villain second"), Shared, 1, FGuid(), TEXT("its chosen binding is already another character's target"));

	// Chosen targets alone, with no selected bindings: Hero is left out and the Sword goes onto the Axe
	FImportRequest ImportRequest = Request;
	ImportRequest.bPreviewOnly = false;
	ImportRequest.TargetBindings.Reset();
	ImportRequest.CharacterTargets.Add(0, FGuid());
	ImportRequest.CharacterTargets.Add(1, Axe.Binding);
	const FUSDAnimResult Imported = ImportFromFile(ImportRequest, FilePath);
	for (const FString& Error : Imported.Messages.Errors)
	{
		AddError(Error);
	}
	TestTrue(TEXT("The import with chosen targets succeeds"), Imported.bSuccess);
	const TArray<int32> Frames = { 0, 10, 20 };
	TestTrue(TEXT("The Axe has the Sword's keys"), ValuesNearlyEqual(EvaluateLocation(*Sword.Section, 0, Frames), EvaluateLocation(*Axe.Section, 0, Frames)));
	TestTrue(TEXT("The Villain keeps its pose"), GetLocalLocation(LevelSequence, Villain.ControlRig, Box, 15).Equals(VillainBoxBefore, 0.01));
	return true;
#else
	return true;
#endif // USE_USD_SDK
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDImportAttachmentsTest,
	"Plugins.SequencerAnimUSD.Import.Attachments",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

/**
 * Exports a Prop attached to a Parent actor from frame 10 to 20, with the Parent after it in the file, then imports both onto a second Prop
 * with the Prop's binding name and onto the Parent itself. The preview lists the attach section under the Prop's Attach track. With
 * attachments off the import adds no Attach track; with them on, the attach section comes back with the file's parent, range and rules.
 * Import Relative moves the second Prop's keys, except the one under the attach section. Then, at frame 10, imports onto Props attached to
 * the Parent later than that frame and across it, whose attach sections move with their keys, split at the frame when the file's attach
 * section takes the inserted range, and with attachments off onto one attached across it, which stays attached.
 */
bool FSequencerAnimUSDImportAttachmentsTest::RunTest(const FString& Parameters)
{
#if USE_USD_SDK
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests::ImportTestsPrivate;

	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	TestNotNull(TEXT("Editor world"), World);
	if (!World)
	{
		return false;
	}
	const Tests::FEditorWorldDirtyGuard DirtyGuard(World);
	const TStrongObjectPtr<ULevelSequence> Sequence(NewObject<ULevelSequence>(GetTransientPackage(), NAME_None, RF_Transient));
	Sequence->Initialize();
	UMovieScene* MovieScene = Sequence->GetMovieScene();
	MovieScene->SetDisplayRate(FFrameRate(30, 1));
	MovieScene->SetPlaybackRange(FFrameNumber(0), MovieScene->GetTickResolution().AsFrameNumber(1.0).Value);
	FPropActor Prop = SpawnPropActor(*World, *Sequence, TEXT("USDAnimAttachProp"));
	FPropActor Parent = SpawnPropActor(*World, *Sequence, TEXT("USDAnimAttachParent"));
	FPropActor TargetProp = SpawnPropActor(*World, *Sequence, TEXT("USDAnimAttachTargetProp"), TEXT("USDAnimAttachProp"));
	FPropActor LaterProp = SpawnPropActor(*World, *Sequence, TEXT("USDAnimAttachLaterProp"), TEXT("USDAnimAttachProp"));
	FPropActor SpanningProp = SpawnPropActor(*World, *Sequence, TEXT("USDAnimAttachSpanningProp"), TEXT("USDAnimAttachProp"));
	FPropActor HeldProp = SpawnPropActor(*World, *Sequence, TEXT("USDAnimAttachHeldProp"), TEXT("USDAnimAttachProp"));
	const FString FilePath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDAttach-"), TEXT(".usda"));
	ON_SCOPE_EXIT
	{
		for (AActor* Actor : TArray<AActor*>{ Prop.Actor, Parent.Actor, TargetProp.Actor, LaterProp.Actor, SpanningProp.Actor, HeldProp.Actor })
		{
			if (Actor)
			{
				World->DestroyActor(Actor);
			}
		}
		IFileManager::Get().Delete(*FilePath);
	};
	TestTrue(TEXT("Every actor spawned with its Transform track"), Prop.Section && Parent.Section && TargetProp.Section && LaterProp.Section && SpanningProp.Section
		&& HeldProp.Section);
	if (!Prop.Section || !Parent.Section || !TargetProp.Section || !LaterProp.Actor || !LaterProp.Section || !SpanningProp.Actor || !SpanningProp.Section
		|| !HeldProp.Actor || !HeldProp.Section)
	{
		return false;
	}

	// The Prop is attached to the Parent from frame 10 to 20, with a rule of each kind
	const FFrameRate DisplayRate = MovieScene->GetDisplayRate();
	const FFrameRate TickResolution = MovieScene->GetTickResolution();
	const auto ToTicks = [DisplayRate, TickResolution](int32 Frame)
	{
		return FFrameRate::TransformTime(FFrameTime(Frame), DisplayRate, TickResolution).RoundToFrame();
	};
	UMovieScene3DAttachTrack* AttachTrack = MovieScene->AddTrack<UMovieScene3DAttachTrack>(Prop.Binding);
	UMovieScene3DAttachSection* SourceSection = AttachTrack ? Cast<UMovieScene3DAttachSection>(AttachTrack->AddConstraint(ToTicks(10), (ToTicks(20) - ToTicks(10)).Value,
		NAME_None, NAME_None, UE::MovieScene::FRelativeObjectBindingID(Parent.Binding))) : nullptr;
	TestNotNull(TEXT("The Prop's attach section"), SourceSection);
	if (!SourceSection)
	{
		return false;
	}
	SourceSection->AttachmentLocationRule = EAttachmentRule::KeepWorld;
	SourceSection->AttachmentRotationRule = EAttachmentRule::SnapToTarget;
	SourceSection->AttachmentScaleRule = EAttachmentRule::KeepRelative;
	SourceSection->DetachmentLocationRule = EDetachmentRule::KeepWorld;
	SourceSection->DetachmentRotationRule = EDetachmentRule::KeepRelative;
	SourceSection->DetachmentScaleRule = EDetachmentRule::KeepWorld;
	// The Prop moves along X, with its frame 15 key under the attach section; the target Prop stands at X = 500
	KeyLocation(*Prop.Section, 0, 0, 0.0);
	KeyLocation(*Prop.Section, 0, 15, 40.0);
	KeyLocation(*Prop.Section, 0, 25, 80.0);
	KeyLocation(*TargetProp.Section, 0, 0, 500.0);
	// The Parent stands at Y = 300, so a location relative to it isn't the world one
	KeyLocation(*Parent.Section, 1, 0, 300.0);

	FExportRequest ExportRequest;
	ExportRequest.World = World;
	ExportRequest.Sequence = Sequence.Get();
	ExportRequest.Bindings = { Prop.Binding, Parent.Binding };
	if (!TestTrue(TEXT("Export of the Prop and the Parent succeeded"), ExportToFile(ExportRequest, FilePath).bSuccess))
	{
		return false;
	}
	Tests::TestValidates(*this, TEXT("Validating the export"), FilePath);

	FImportRequest Request;
	Request.World = World;
	Request.Sequence = Sequence.Get();
	Request.TargetBindings = { TargetProp.Binding, Parent.Binding };
	Request.Options.ImportTime = EUSDAnimImportTime::SpecifiedFrame;
	Request.Options.SpecifiedFrame = FFrameNumber(0);
	const auto Import = [this](const FImportRequest& ImportRequest, const FString& Path)
	{
		const FUSDAnimResult Result = ImportFromFile(ImportRequest, Path);
		for (const FString& Error : Result.Messages.Errors)
		{
			AddError(Error);
		}
		return Result;
	};

	// The preview lists the Parent's tracks after the Prop's Attach track
	FImportRequest PreviewRequest = Request;
	PreviewRequest.bPreviewOnly = true;
	const FUSDAnimResult Preview = Import(PreviewRequest, FilePath);
	TestTrue(TEXT("The preview succeeds"), Preview.bSuccess);
	const TArray<FUSDAnimMatchEntry>& Entries = Preview.Match.Entries;
	const int32 AttachEntry = Entries.IndexOfByPredicate([](const FUSDAnimMatchEntry& Entry)
	{
		return Entry.Label == TEXT("Attach to USDAnimAttachParent");
	});
	int32 OwnerEntry = INDEX_NONE;
	for (int32 Index = AttachEntry - 1; Index >= 0 && OwnerEntry == INDEX_NONE; --Index)
	{
		if (Entries[Index].Depth < Entries[AttachEntry].Depth)
		{
			OwnerEntry = Index;
		}
	}
	TestTrue(TEXT("The preview lists the attach section under the Attach track"), Entries.IsValidIndex(AttachEntry) && Entries.IsValidIndex(OwnerEntry)
		&& Entries[OwnerEntry].Label == TEXT("Attach") && Entries[AttachEntry].Status == EUSDAnimMatchStatus::WillCreate);

	FImportRequest NoAttachmentsRequest = Request;
	NoAttachmentsRequest.Options.bImportAttachments = false;
	TestTrue(TEXT("The import with attachments off succeeds"), Import(NoAttachmentsRequest, FilePath).bSuccess);
	TestNull(TEXT("With attachments off, the target Prop gets no Attach track"), MovieScene->FindTrack<UMovieScene3DAttachTrack>(TargetProp.Binding));

	TestTrue(TEXT("The import succeeds"), Import(Request, FilePath).bSuccess);
	const UMovieScene3DAttachTrack* TargetTrack = MovieScene->FindTrack<UMovieScene3DAttachTrack>(TargetProp.Binding);
	const UMovieScene3DAttachSection* TargetSection = TargetTrack && TargetTrack->GetAllSections().Num() == 1 ? Cast<UMovieScene3DAttachSection>(TargetTrack->GetAllSections()[0]) : nullptr;
	TestNotNull(TEXT("The import gives the target Prop one attach section"), TargetSection);
	if (!TargetSection)
	{
		return false;
	}
	TestEqual(TEXT("The attach section starts at frame 10"), TargetSection->GetInclusiveStartFrame().Value, ToTicks(10).Value);
	TestEqual(TEXT("The attach section ends at frame 20"), TargetSection->GetExclusiveEndFrame().Value, ToTicks(20).Value);
	TestTrue(TEXT("The attach parent is the Parent"), TargetSection->GetConstraintBindingID().GetGuid() == Parent.Binding);
	TestTrue(TEXT("The attach rules are the file's"), TargetSection->AttachmentLocationRule == SourceSection->AttachmentLocationRule
		&& TargetSection->AttachmentRotationRule == SourceSection->AttachmentRotationRule && TargetSection->AttachmentScaleRule == SourceSection->AttachmentScaleRule);
	TestTrue(TEXT("The detach rules are the file's"), TargetSection->DetachmentLocationRule == SourceSection->DetachmentLocationRule
		&& TargetSection->DetachmentRotationRule == SourceSection->DetachmentRotationRule && TargetSection->DetachmentScaleRule == SourceSection->DetachmentScaleRule);
	TestTrue(TEXT("Import Relative moves the target Prop's keys, except the one under the attach section"),
		ValuesNearlyEqual({ 500.0, 40.0, 580.0 }, EvaluateLocation(*TargetProp.Section, 0, { 0, 15, 25 })));

	// Three more Props stand at X = 500 relative to the Parent while attached to it: later than frame 10, across it, and across it for an import
	// with attachments off
	FUSDAnimFile File;
	FUSDAnimMessages ReadMessages;
	if (!TestTrue(TEXT("The file reads back"), ReadFile(FilePath, File, ReadMessages)))
	{
		return false;
	}
	const int32 InsertedFrames = FFrameRate::TransformTime(FFrameTime(File.Header.ExportEnd - File.Header.ExportStart), File.Header.TickResolution,
		File.Header.DisplayRate).RoundToFrame().Value + 1;
	const auto AttachToParent = [MovieScene, &ToTicks, &Parent](const FPropActor& Attached, int32 StartFrame, int32 EndFrame)
	{
		UMovieScene3DAttachTrack* Track = MovieScene->AddTrack<UMovieScene3DAttachTrack>(Attached.Binding);
		return Track ? Cast<UMovieScene3DAttachSection>(Track->AddConstraint(ToTicks(StartFrame), (ToTicks(EndFrame) - ToTicks(StartFrame)).Value,
			NAME_None, NAME_None, UE::MovieScene::FRelativeObjectBindingID(Parent.Binding))) : nullptr;
	};
	const auto TickRange = [&ToTicks](int32 StartFrame, int32 EndFrame)
	{
		return TRange<FFrameNumber>(ToTicks(StartFrame), ToTicks(EndFrame));
	};
	const auto TestWorld = [this](const TCHAR* What, const TArray<FTransform>& Expected, const TArray<FTransform>& Actual)
	{
		if (!TestTrue(What, LocationsNearlyEqual(Expected, Actual)))
		{
			AddInfo(FString::Printf(TEXT("Expected %s; got %s"), *DescribeLocations(Expected), *DescribeLocations(Actual)));
		}
	};
	KeyLocation(*LaterProp.Section, 0, 0, 500.0);
	KeyLocation(*SpanningProp.Section, 0, 0, 500.0);
	KeyLocation(*HeldProp.Section, 0, 0, 500.0);
	const bool bAttached = AttachToParent(LaterProp, 40, 50) && AttachToParent(SpanningProp, 5, 15) && AttachToParent(HeldProp, 5, 15);
	TestTrue(TEXT("The three Props are attached to the Parent"), bAttached);
	if (!bAttached)
	{
		return false;
	}
	FImportRequest InsertRequest = Request;
	InsertRequest.Options.SpecifiedFrame = FFrameNumber(10);

	// The later Prop's attach section moves with its keys, after the inserted range and the file's attach section
	const TArray<int32> LaterFrames = { 40, 45, 49 };
	const TArray<FTransform> LaterWorld = EvaluateActorWorld(*World, *Sequence, *LaterProp.Actor, LaterFrames);
	InsertRequest.TargetBindings = { LaterProp.Binding, Parent.Binding };
	TestTrue(TEXT("The import onto the later Prop succeeds"), Import(InsertRequest, FilePath).bSuccess);
	TestTrue(TEXT("Insert moves the later Prop's attach section after the inserted range"), GetAttachRanges(*MovieScene, LaterProp.Binding)
		== TArray<TRange<FFrameNumber>>({ TickRange(20, 30), TickRange(40 + InsertedFrames, 50 + InsertedFrames) }));
	TestWorld(TEXT("After the inserted range, the later Prop is attached where it was"), LaterWorld,
		EvaluateActorWorld(*World, *Sequence, *LaterProp.Actor, { 40 + InsertedFrames, 45 + InsertedFrames, 49 + InsertedFrames }));

	// The spanning Prop's attach section is split at frame 10: the Prop starts free where it was, the file's attach section takes the inserted
	// range, and the rest of its own moves after it
	const TArray<int32> SpanningFrames = { 10, 12, 14 };
	const TArray<FTransform> SpanningWorld = EvaluateActorWorld(*World, *Sequence, *SpanningProp.Actor, SpanningFrames);
	if (!TestEqual(TEXT("The spanning Prop evaluates at each frame"), SpanningWorld.Num(), SpanningFrames.Num()))
	{
		return false;
	}
	InsertRequest.TargetBindings = { SpanningProp.Binding, Parent.Binding };
	TestTrue(TEXT("The import onto the spanning Prop succeeds"), Import(InsertRequest, FilePath).bSuccess);
	TestTrue(TEXT("Insert splits the spanning Prop's attach section around the file's"), GetAttachRanges(*MovieScene, SpanningProp.Binding)
		== TArray<TRange<FFrameNumber>>({ TickRange(5, 10), TickRange(20, 30), TickRange(10 + InsertedFrames, 15 + InsertedFrames) }));
	TestWorld(TEXT("With Import Relative, the spanning Prop starts free where it was attached"), { SpanningWorld[0] },
		EvaluateActorWorld(*World, *Sequence, *SpanningProp.Actor, { 10 }));
	TestWorld(TEXT("After the inserted range, the spanning Prop is attached where it was"), SpanningWorld,
		EvaluateActorWorld(*World, *Sequence, *SpanningProp.Actor, { 10 + InsertedFrames, 12 + InsertedFrames, 14 + InsertedFrames }));

	// With attachments off, the held Prop's attach section grows across the inserted range, so it starts where it is attached
	const TArray<FTransform> HeldWorld = EvaluateActorWorld(*World, *Sequence, *HeldProp.Actor, { 10 });
	FImportRequest HeldRequest = InsertRequest;
	HeldRequest.TargetBindings = { HeldProp.Binding, Parent.Binding };
	HeldRequest.Options.bImportAttachments = false;
	TestTrue(TEXT("The import onto the held Prop succeeds"), Import(HeldRequest, FilePath).bSuccess);
	TestTrue(TEXT("Insert grows the held Prop's attach section across the inserted range"), GetAttachRanges(*MovieScene, HeldProp.Binding)
		== TArray<TRange<FFrameNumber>>({ TickRange(5, 15 + InsertedFrames) }));
	TestWorld(TEXT("With Import Relative, the held Prop starts where it is attached"), HeldWorld, EvaluateActorWorld(*World, *Sequence, *HeldProp.Actor, { 10 }));
	return true;
#else
	return true;
#endif // USE_USD_SDK
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDImportControlMapTest,
	"Plugins.SequencerAnimUSD.Import.ControlMap",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

/**
 * Exports a BasicControls rig with MainSRT and Box keyed and previews control name maps: a swap, one entry, a missing target, an entry the file
 * lacks, another case and a filter. Imports the swap onto a second rig, then previews a map with a source range.
 */
bool FSequencerAnimUSDImportControlMapTest::RunTest(const FString& Parameters)
{
#if USE_USD_SDK
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests::ImportTestsPrivate;

	USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Game/Tests/Animation/ControlRig/BasicIKChain.BasicIKChain"), nullptr, LOAD_NoWarn | LOAD_Quiet);
	UObject* Rig = LoadObject<UObject>(nullptr, TEXT("/Game/Animation/ControlRig/BasicControls_CtrlRig.BasicControls_CtrlRig"), nullptr, LOAD_NoWarn | LOAD_Quiet);
	if (!Mesh || !Rig)
	{
		AddWarning(TEXT("The BasicIKChain mesh and BasicControls_CtrlRig do not load; skipping"));
		return true;
	}
	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	TestNotNull(TEXT("Editor world"), World);
	if (!World)
	{
		return false;
	}
	const Tests::FEditorWorldDirtyGuard DirtyGuard(World);
	ULevelSequence* PreviousSequence = ULevelSequenceEditorBlueprintLibrary::GetCurrentLevelSequence();
	// FControlRigEditMode::ModeName, which adding a Control Rig track turns on
	const FEditorModeID AnimationMode(TEXT("EditMode.ControlRig"));
	const bool bAnimationModeWasActive = GLevelEditorModeTools().IsModeActive(AnimationMode);

	// Sequencer edits the sequence as an asset, so it lives in a package
	UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Game/Automation/SequencerAnimUSD/%s/Sequence"), *FGuid::NewGuid().ToString()));
	const TStrongObjectPtr<ULevelSequence> Sequence(NewObject<ULevelSequence>(Package, TEXT("Sequence"), RF_Public | RF_Standalone | RF_Transactional));
	Sequence->Initialize();
	UMovieScene* MovieScene = Sequence->GetMovieScene();
	MovieScene->SetDisplayRate(FFrameRate(30, 1));
	MovieScene->SetPlaybackRange(FFrameNumber(0), MovieScene->GetTickResolution().AsFrameNumber(1.0).Value);
	FRigActor Source = SpawnRigActor(*World, *Sequence, *Mesh, TEXT("USDAnimMapSource"));
	FRigActor Target = SpawnRigActor(*World, *Sequence, *Mesh, TEXT("USDAnimMapTarget"));
	const FString FilePath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDControlMap-"), TEXT(".usda"));
	ON_SCOPE_EXIT
	{
		ULevelSequenceEditorBlueprintLibrary::CloseLevelSequence();
		if (PreviousSequence)
		{
			ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(PreviousSequence);
		}
		if (!bAnimationModeWasActive && GLevelEditorModeTools().IsModeActive(AnimationMode))
		{
			GLevelEditorModeTools().DeactivateMode(AnimationMode);
		}
		for (ASkeletalMeshActor* Actor : { Source.Actor, Target.Actor })
		{
			if (Actor)
			{
				World->DestroyActor(Actor);
			}
		}
		Sequence->ClearFlags(RF_Public | RF_Standalone);
		Package->SetDirtyFlag(false);
		IFileManager::Get().Delete(*FilePath);
	};
	TestTrue(TEXT("Two actors spawned"), Source.Actor && Target.Actor);
	if (!Source.Actor || !Target.Actor)
	{
		return false;
	}
	Package->SetDirtyFlag(false);
	if (!TestTrue(TEXT("The sequence opens in Sequencer"), ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(Sequence.Get())))
	{
		return false;
	}
	for (FRigActor* RigActor : { &Source, &Target })
	{
		AddRigTrack(*World, *Sequence, *Rig, *RigActor);
	}
	TestTrue(TEXT("Each actor has a BasicControls track"), Source.ControlRig && Target.ControlRig);
	if (!Source.ControlRig || !Target.ControlRig)
	{
		return false;
	}
	const FName MainSRT(TEXT("MainSRT"));
	const FName Box(TEXT("Box"));
	if (!TestTrue(TEXT("BasicControls_CtrlRig has MainSRT and Box transform controls"),
		IsTransformControl(GetControlType(*Source.ControlRig, MainSRT)) && IsTransformControl(GetControlType(*Source.ControlRig, Box))))
	{
		return false;
	}

	ULevelSequence* LevelSequence = Sequence.Get();
	KeyLocalLocation(LevelSequence, Source.ControlRig, MainSRT, 0, FVector(0.0, 50.0, 0.0));
	KeyLocalLocation(LevelSequence, Source.ControlRig, Box, 0, FVector(10.0, 0.0, 0.0));
	KeyLocalLocation(LevelSequence, Source.ControlRig, Box, 30, FVector(30.0, 0.0, 20.0));
	FExportRequest ExportRequest;
	ExportRequest.World = World;
	ExportRequest.Sequence = LevelSequence;
	ExportRequest.Bindings = { Source.Binding };
	if (!TestTrue(TEXT("Export succeeded"), ExportToFile(ExportRequest, FilePath).bSuccess))
	{
		return false;
	}

	FImportRequest Request;
	Request.World = World;
	Request.Sequence = LevelSequence;
	Request.TargetBindings = { Target.Binding };
	Request.Options.ImportTime = EUSDAnimImportTime::SpecifiedFrame;
	Request.Options.SpecifiedFrame = FFrameNumber(0);
	const auto Run = [this, &FilePath](const FImportRequest& RunRequest)
	{
		const FUSDAnimResult Result = ImportFromFile(RunRequest, FilePath);
		for (const FString& Error : Result.Messages.Errors)
		{
			AddError(Error);
		}
		return Result;
	};
	const auto Preview = [&Run, &Request](const TMap<FName, FName>& Map, const TArray<FName>& Filter)
	{
		FImportRequest PreviewRequest = Request;
		PreviewRequest.bPreviewOnly = true;
		PreviewRequest.Options.ControlNameMap = Map;
		PreviewRequest.Options.ControlFilter = Filter;
		return Run(PreviewRequest);
	};
	const auto TestEntry = [this](const TCHAR* What, const FUSDAnimResult& Result, FName Control, EUSDAnimMatchStatus Expected, const TCHAR* ExpectedDetail)
	{
		const FString Prefix = Control.ToString() + TEXT(" (");
		const FUSDAnimMatchEntry* Entry = Result.Match.Entries.FindByPredicate([&Prefix](const FUSDAnimMatchEntry& Candidate)
		{
			return Candidate.Depth == 4 && Candidate.Label.StartsWith(Prefix, ESearchCase::CaseSensitive);
		});
		if (!Entry)
		{
			AddError(FString::Printf(TEXT("%s: the preview has no entry for %s"), What, *Control.ToString()));
			return;
		}
		const UEnum* StatusEnum = StaticEnum<EUSDAnimMatchStatus>();
		if (!TestTrue(What, Entry->Status == Expected))
		{
			AddInfo(FString::Printf(TEXT("Expected %s; got %s (%s)"), *StatusEnum->GetNameStringByValue(static_cast<int64>(Expected)),
				*StatusEnum->GetNameStringByValue(static_cast<int64>(Entry->Status)), *Entry->Detail));
		}
		if (ExpectedDetail)
		{
			TestEqual(FString::Printf(TEXT("%s: detail"), What), Entry->Detail, FString(ExpectedDetail));
		}
	};
	const auto HasLine = [](const TArray<FString>& Lines, std::initializer_list<const TCHAR*> Parts)
	{
		return Lines.ContainsByPredicate([&Parts](const FString& Line)
		{
			for (const TCHAR* Part : Parts)
			{
				if (!Line.Contains(Part))
				{
					return false;
				}
			}
			return true;
		});
	};

	const TMap<FName, FName> Swap = { { Box, MainSRT }, { MainSRT, Box } };
	const FUSDAnimResult SwapPreview = Preview(Swap, {});
	TestEntry(TEXT("Swap: the file's Box is mapped"), SwapPreview, Box, EUSDAnimMatchStatus::Mapped, TEXT("mapped Box -> MainSRT"));
	TestEntry(TEXT("Swap: the file's MainSRT is mapped"), SwapPreview, MainSRT, EUSDAnimMatchStatus::Mapped, TEXT("mapped MainSRT -> Box"));

	const FUSDAnimResult OneEntry = Preview({ { Box, MainSRT } }, {});
	TestEntry(TEXT("One entry: the file's Box is mapped"), OneEntry, Box, EUSDAnimMatchStatus::Mapped, nullptr);
	TestEntry(TEXT("One entry: the file's MainSRT is skipped"), OneEntry, MainSRT, EUSDAnimMatchStatus::Skipped, nullptr);
	TestTrue(TEXT("One entry: a warning names both file controls"), HasLine(OneEntry.Messages.Warnings, { TEXT("'MainSRT'"), TEXT("'Box'") }));

	const FUSDAnimResult MissingTarget = Preview({ { Box, FName(TEXT("NoSuchControl")) } }, {});
	TestEntry(TEXT("A map target that isn't on the rig: Box is missing"), MissingTarget, Box, EUSDAnimMatchStatus::Missing, nullptr);
	TestTrue(TEXT("A map target that isn't on the rig: a warning names it"), HasLine(MissingTarget.Messages.Warnings, { TEXT("NoSuchControl") }));
	TestEntry(TEXT("A map target that isn't on the rig: MainSRT still matches"), MissingTarget, MainSRT, EUSDAnimMatchStatus::Matched, nullptr);

	const FUSDAnimResult NotInFile = Preview({ { FName(TEXT("Nope")), Box } }, {});
	TestTrue(TEXT("An entry the file doesn't have: a note names it"), HasLine(NotInFile.Messages.Infos, { TEXT("'Nope'") }));
	TestEntry(TEXT("An entry the file doesn't have: Box matches"), NotInFile, Box, EUSDAnimMatchStatus::Matched, nullptr);
	TestEntry(TEXT("An entry the file doesn't have: MainSRT matches"), NotInFile, MainSRT, EUSDAnimMatchStatus::Matched, nullptr);

	const FUSDAnimResult OtherCase = Preview({ { FName(TEXT("box")), MainSRT } }, {});
	TestEntry(TEXT("A map name in another case applies"), OtherCase, Box, EUSDAnimMatchStatus::Mapped, nullptr);

	const FUSDAnimResult Filtered = Preview(Swap, { MainSRT });
	TestEntry(TEXT("Filtered swap: the file's Box goes to MainSRT, which is in the filter"), Filtered, Box, EUSDAnimMatchStatus::Mapped, nullptr);
	TestEntry(TEXT("Filtered swap: the file's MainSRT goes to Box, which isn't"), Filtered, MainSRT, EUSDAnimMatchStatus::Skipped,
		TEXT("not in the control filter or selection"));

	// Only Selected Controls with no control selected and an empty filter imports none of the rig's controls
	Target.ControlRig->ClearControlSelection();
	FImportRequest NoneSelectedRequest = Request;
	NoneSelectedRequest.bPreviewOnly = true;
	NoneSelectedRequest.Options.bOnlySelectedControls = true;
	const FUSDAnimResult NoneSelected = Run(NoneSelectedRequest);
	TestEntry(TEXT("Nothing selected: the file's Box is skipped"), NoneSelected, Box, EUSDAnimMatchStatus::Skipped, TEXT("not in the control filter or selection"));
	TestEntry(TEXT("Nothing selected: the file's MainSRT is skipped"), NoneSelected, MainSRT, EUSDAnimMatchStatus::Skipped, TEXT("not in the control filter or selection"));
	TestTrue(TEXT("Nothing selected: a warning says so"), HasLine(NoneSelected.Messages.Warnings, { TEXT("has no controls selected") }));

	FImportRequest SwapRequest = Request;
	SwapRequest.Options.ControlNameMap = Swap;
	if (!TestTrue(TEXT("The swap imports"), Run(SwapRequest).bSuccess))
	{
		return false;
	}
	TestTrue(TEXT("The target's MainSRT has the file's Box animation"),
		GetLocalLocation(LevelSequence, Target.ControlRig, MainSRT, 30).Equals(FVector(30.0, 0.0, 20.0), 0.01));
	TestTrue(TEXT("The target's Box has the file's MainSRT value"),
		GetLocalLocation(LevelSequence, Target.ControlRig, Box, 0).Equals(FVector(0.0, 50.0, 0.0), 0.01));

	// Box in a section from frame 0 to 15, MainSRT in one from frame 20: MainSRT, mapped to Box, is outside frames 0 to 10 and takes nothing
	UMovieSceneControlRigParameterSection* FirstSection = Source.GetFirstSection();
	UMovieSceneControlRigParameterSection* LaterSection = Source.Track ? Cast<UMovieSceneControlRigParameterSection>(Source.Track->CreateNewSection()) : nullptr;
	if (!TestTrue(TEXT("The source rig track has a second section"), FirstSection && LaterSection) || !FirstSection || !LaterSection)
	{
		return false;
	}
	const auto ToTicks = [MovieScene](int32 Frame)
	{
		return FFrameRate::TransformTime(FFrameTime(Frame), MovieScene->GetDisplayRate(), MovieScene->GetTickResolution()).RoundToFrame();
	};
	FirstSection->SetRange(TRange<FFrameNumber>(ToTicks(0), ToTicks(15)));
	FirstSection->SetControlNameMask(MainSRT, false, true);
	LaterSection->SetRowIndex(1);
	LaterSection->SetRange(TRange<FFrameNumber>(ToTicks(20), ToTicks(31)));
	Source.Track->AddSection(*LaterSection);
	LaterSection->SetControlNameMask(Box, false, true);
	if (!TestTrue(TEXT("The two-section export succeeded"), ExportToFile(ExportRequest, FilePath).bSuccess))
	{
		return false;
	}
	FImportRequest RangeRequest = Request;
	RangeRequest.bPreviewOnly = true;
	RangeRequest.Options.ControlNameMap.Add(MainSRT, Box);
	RangeRequest.Options.bUseSourceRange = true;
	RangeRequest.Options.SourceStartFrame = FFrameNumber(0);
	RangeRequest.Options.SourceEndFrame = FFrameNumber(10);
	const FUSDAnimResult RangePreview = Run(RangeRequest);
	TestEntry(TEXT("Source range: the file's Box keeps Box"), RangePreview, Box, EUSDAnimMatchStatus::Matched, nullptr);
	TestEntry(TEXT("Source range: the file's MainSRT is outside it"), RangePreview, MainSRT, EUSDAnimMatchStatus::Skipped, TEXT("outside the source range"));
	return true;
#else
	return true;
#endif // USE_USD_SDK
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDImportMirroredFramesTest,
	"Plugins.SequencerAnimUSD.Import.MirroredFrames",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

/**
 * Splits mirrored matrices with a frame's scale signs: frames mirrored on Z and on all three axes, a mirrored local value and a matrix with a
 * zero axis. Then imports from baked data a BasicControls Box whose offset is mirrored on Z, and a prop whose Transform track keys scale Z to -1.
 */
bool FSequencerAnimUSDImportMirroredFramesTest::RunTest(const FString& Parameters)
{
#if USE_USD_SDK
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests::ImportTestsPrivate;

	const FTransform Local(FRotator(10.0, 20.0, 30.0), FVector(1.0, 2.0, 3.0), FVector(1.0, 2.0, 3.0));
	for (const FVector& FrameScale : { FVector(1.0, 1.0, -1.0), FVector(-1.0, -1.0, -1.0) })
	{
		const FTransform Frame(FRotator(0.0, 45.0, 0.0), FVector(5.0, 0.0, 0.0), FrameScale);
		const FMatrix Matrix = (Local * Frame).ToMatrixWithScale();
		const FTransform SplitLocal = SplitWithScaleSigns(Matrix, Frame.GetScale3D()).GetRelativeTransform(Frame);
		const FString Axes = FrameScale.ToString();
		TestTrue(FString::Printf(TEXT("Frame scale %s: the split keeps the local scale"), *Axes), SplitLocal.GetScale3D().Equals(Local.GetScale3D(), 1.e-4));
		TestTrue(FString::Printf(TEXT("Frame scale %s: the split keeps the local rotation"), *Axes),
			FMath::Abs(SplitLocal.GetRotation() | Local.GetRotation()) > 1.0 - 1.e-6);
		TestTrue(FString::Printf(TEXT("Frame scale %s: the split keeps the local location"), *Axes), SplitLocal.GetLocation().Equals(Local.GetLocation(), 1.e-4));
		TestTrue(FString::Printf(TEXT("Frame scale %s: FTransform(FMatrix) gives a mirrored local value"), *Axes),
			FTransform(Matrix).GetRelativeTransform(Frame).GetScale3D().GetMin() < 0.0);
	}
	{
		const FTransform MirroredLocal(FRotator(10.0, 20.0, 30.0), FVector(1.0, 2.0, 3.0), FVector(1.0, 1.0, -1.0));
		const FMatrix Matrix = (MirroredLocal * FTransform(FRotator(0.0, 45.0, 0.0), FVector(5.0, 0.0, 0.0))).ToMatrixWithScale();
		const FTransform Split = SplitWithScaleSigns(Matrix, FVector::OneVector);
		TestTrue(TEXT("A mirrored local value splits back into its matrix"), Split.ToMatrixWithScale().Equals(Matrix, 1.e-4));
		TestTrue(TEXT("A mirror the frame doesn't have stays on X"), Split.GetScale3D().X < 0.0);
	}
	{
		const FMatrix Degenerate = FTransform(FRotator(0.0, 30.0, 0.0), FVector(1.0, 2.0, 3.0), FVector(0.0, 1.0, 1.0)).ToMatrixWithScale();
		const FTransform Split = SplitWithScaleSigns(Degenerate, FVector(1.0, 1.0, -1.0));
		TestFalse(TEXT("A matrix with a zero axis splits without NaN"), Split.ContainsNaN());
		TestTrue(TEXT("A matrix with a zero axis splits as FTransform(FMatrix) does"), Split.Equals(FTransform(Degenerate), 1.e-4));
	}

	USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Game/Tests/Animation/ControlRig/BasicIKChain.BasicIKChain"), nullptr, LOAD_NoWarn | LOAD_Quiet);
	UObject* Rig = LoadObject<UObject>(nullptr, TEXT("/Game/Animation/ControlRig/BasicControls_CtrlRig.BasicControls_CtrlRig"), nullptr, LOAD_NoWarn | LOAD_Quiet);
	if (!Mesh || !Rig)
	{
		AddWarning(TEXT("The BasicIKChain mesh and BasicControls_CtrlRig do not load; skipping the rig and prop imports"));
		return true;
	}
	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	TestNotNull(TEXT("Editor world"), World);
	if (!World)
	{
		return false;
	}
	const Tests::FEditorWorldDirtyGuard DirtyGuard(World);
	ULevelSequence* PreviousSequence = ULevelSequenceEditorBlueprintLibrary::GetCurrentLevelSequence();
	// FControlRigEditMode::ModeName, which adding a Control Rig track turns on
	const FEditorModeID AnimationMode(TEXT("EditMode.ControlRig"));
	const bool bAnimationModeWasActive = GLevelEditorModeTools().IsModeActive(AnimationMode);

	// Sequencer edits the sequence as an asset, so it lives in a package
	UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Game/Automation/SequencerAnimUSD/%s/Sequence"), *FGuid::NewGuid().ToString()));
	const TStrongObjectPtr<ULevelSequence> Sequence(NewObject<ULevelSequence>(Package, TEXT("Sequence"), RF_Public | RF_Standalone | RF_Transactional));
	Sequence->Initialize();
	UMovieScene* MovieScene = Sequence->GetMovieScene();
	MovieScene->SetDisplayRate(FFrameRate(30, 1));
	MovieScene->SetPlaybackRange(FFrameNumber(0), MovieScene->GetTickResolution().AsFrameNumber(1.0).Value);
	FRigActor Source = SpawnRigActor(*World, *Sequence, *Mesh, TEXT("USDAnimMirrorSource"));
	FRigActor Target = SpawnRigActor(*World, *Sequence, *Mesh, TEXT("USDAnimMirrorTarget"));
	FPropActor SourceProp = SpawnPropActor(*World, *Sequence, TEXT("USDAnimMirrorSourceProp"));
	FPropActor TargetProp = SpawnPropActor(*World, *Sequence, TEXT("USDAnimMirrorTargetProp"));
	const FString RigPath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDMirrorRig-"), TEXT(".usda"));
	const FString PropPath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDMirrorProp-"), TEXT(".usda"));
	ON_SCOPE_EXIT
	{
		ULevelSequenceEditorBlueprintLibrary::CloseLevelSequence();
		if (PreviousSequence)
		{
			ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(PreviousSequence);
		}
		if (!bAnimationModeWasActive && GLevelEditorModeTools().IsModeActive(AnimationMode))
		{
			GLevelEditorModeTools().DeactivateMode(AnimationMode);
		}
		for (AActor* Actor : TArray<AActor*>{ Source.Actor, Target.Actor, SourceProp.Actor, TargetProp.Actor })
		{
			if (Actor)
			{
				World->DestroyActor(Actor);
			}
		}
		Sequence->ClearFlags(RF_Public | RF_Standalone);
		Package->SetDirtyFlag(false);
		IFileManager::Get().Delete(*RigPath);
		IFileManager::Get().Delete(*PropPath);
	};
	TestTrue(TEXT("Every actor spawned"), Source.Actor && Target.Actor && SourceProp.Section && TargetProp.Section);
	if (!Source.Actor || !Target.Actor || !SourceProp.Section || !TargetProp.Section)
	{
		return false;
	}
	// The source prop keys scale Z to -1 and yaw to 30 before the sequence opens; its baked world matrix is mirrored on Z
	KeyLocation(*SourceProp.Section, 8, 0, -1.0);
	KeyLocation(*SourceProp.Section, 5, 0, 30.0);
	KeyLocation(*SourceProp.Section, 0, 0, 0.0);
	KeyLocation(*SourceProp.Section, 0, 30, 30.0);
	Package->SetDirtyFlag(false);
	if (!TestTrue(TEXT("The sequence opens in Sequencer"), ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(Sequence.Get())))
	{
		return false;
	}
	for (FRigActor* RigActor : { &Source, &Target })
	{
		AddRigTrack(*World, *Sequence, *Rig, *RigActor);
	}
	TestTrue(TEXT("Each rig actor has a BasicControls track"), Source.ControlRig && Target.ControlRig);
	if (!Source.ControlRig || !Target.ControlRig)
	{
		return false;
	}
	const FName Box(TEXT("Box"));
	const FRigElementKey BoxKey(Box, ERigElementType::Control);
	if (!TestTrue(TEXT("BasicControls_CtrlRig has a Box transform control"), IsTransformControl(GetControlType(*Source.ControlRig, Box))))
	{
		return false;
	}
	ULevelSequence* LevelSequence = Sequence.Get();
	const auto KeyLocal = [LevelSequence](const FRigActor& RigActor, FName Control, int32 Frame, const FTransform& Transform)
	{
		switch (GetControlType(*RigActor.ControlRig, Control))
		{
		case ERigControlType::EulerTransform:
			UControlRigSequencerEditorLibrary::SetLocalControlRigEulerTransform(LevelSequence, RigActor.ControlRig, Control, FFrameNumber(Frame), FEulerTransform(Transform));
			break;
		case ERigControlType::Transform:
			UControlRigSequencerEditorLibrary::SetLocalControlRigTransform(LevelSequence, RigActor.ControlRig, Control, FFrameNumber(Frame), Transform);
			break;
		case ERigControlType::TransformNoScale:
			UControlRigSequencerEditorLibrary::SetLocalControlRigTransformNoScale(LevelSequence, RigActor.ControlRig, Control, FFrameNumber(Frame), FTransformNoScale(Transform));
			break;
		default:
			break;
		}
	};
	const auto GetLocal = [LevelSequence](const FRigActor& RigActor, FName Control, int32 Frame)
	{
		switch (GetControlType(*RigActor.ControlRig, Control))
		{
		case ERigControlType::EulerTransform:
			return UControlRigSequencerEditorLibrary::GetLocalControlRigEulerTransform(LevelSequence, RigActor.ControlRig, Control, FFrameNumber(Frame)).ToFTransform();
		case ERigControlType::Transform:
			return UControlRigSequencerEditorLibrary::GetLocalControlRigTransform(LevelSequence, RigActor.ControlRig, Control, FFrameNumber(Frame));
		case ERigControlType::TransformNoScale:
			return UControlRigSequencerEditorLibrary::GetLocalControlRigTransformNoScale(LevelSequence, RigActor.ControlRig, Control, FFrameNumber(Frame)).ToFTransform();
		default:
			return FTransform::Identity;
		}
	};

	// Box's offset is mirrored on Z on both rigs, also after each construction, and the source's Box is keyed with a rotation
	TArray<TPair<TWeakObjectPtr<UControlRig>, FDelegateHandle>> MirrorHandles;
	ON_SCOPE_EXIT
	{
		for (const TPair<TWeakObjectPtr<UControlRig>, FDelegateHandle>& Handle : MirrorHandles)
		{
			if (UControlRig* ControlRig = Handle.Key.Get())
			{
				ControlRig->OnPostConstruction_AnyThread().Remove(Handle.Value);
			}
		}
	};
	for (const FRigActor* RigActor : { &Source, &Target })
	{
		URigHierarchy* Hierarchy = RigActor->ControlRig->GetHierarchy();
		const FRigControlElement* BoxElement = Hierarchy->Find<FRigControlElement>(BoxKey);
		if (!BoxElement)
		{
			AddError(TEXT("The rig has no Box element"));
			return false;
		}
		const FTransform Mirrored = FTransform(FQuat::Identity, FVector::ZeroVector, FVector(1.0, 1.0, -1.0)) * Hierarchy->GetControlOffsetTransform(BoxElement, ERigTransformType::InitialLocal);
		const auto MirrorBox = [BoxKey, Mirrored](UControlRig* ControlRig, const FName&)
		{
			URigHierarchy* RigHierarchy = ControlRig ? ControlRig->GetHierarchy() : nullptr;
			if (RigHierarchy)
			{
				RigHierarchy->SetControlOffsetTransform(BoxKey, Mirrored, true);
				RigHierarchy->SetControlOffsetTransform(BoxKey, Mirrored, false);
			}
		};
		MirrorBox(RigActor->ControlRig, NAME_None);
		MirrorHandles.Emplace(RigActor->ControlRig, RigActor->ControlRig->OnPostConstruction_AnyThread().AddLambda(MirrorBox));
	}
	const FRotator BoxRotation(20.0, 30.0, 40.0);
	KeyLocal(Source, Box, 0, FTransform(BoxRotation, FVector(10.0, 0.0, 0.0)));
	KeyLocal(Source, Box, 30, FTransform(FRotator(-15.0, 60.0, 25.0), FVector(30.0, 0.0, 20.0)));
	TestTrue(TEXT("The source's Box is keyed with its rotation"),
		GetLocal(Source, Box, 0).GetRotation().GetNormalized().AngularDistance(BoxRotation.Quaternion()) < FMath::DegreesToRadians(0.1));
	const TArray<FFrameNumber> Frames = { FFrameNumber(0), FFrameNumber(15), FFrameNumber(25) };
	const TArray<FTransform> SourceWorld = UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(LevelSequence, Source.ControlRig, Box, Frames);
	UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(LevelSequence, Target.ControlRig, Box, Frames);
	for (const FRigActor* RigActor : { &Source, &Target })
	{
		const FVector OffsetScale = RigActor->ControlRig->GetHierarchy()->GetGlobalControlOffsetTransform(BoxKey, true).GetScale3D();
		if (!TestTrue(TEXT("Box's offset stays mirrored after evaluation"), OffsetScale.Z < 0.0))
		{
			AddInfo(FString::Printf(TEXT("Box's offset scale: %s"), *OffsetScale.ToString()));
			return false;
		}
	}

	FExportRequest ExportRequest;
	ExportRequest.World = World;
	ExportRequest.Sequence = LevelSequence;
	ExportRequest.Bindings = { Source.Binding };
	if (!TestTrue(TEXT("The rig exports"), ExportToFile(ExportRequest, RigPath).bSuccess))
	{
		return false;
	}
	FImportRequest Request;
	Request.World = World;
	Request.Sequence = LevelSequence;
	Request.TargetBindings = { Target.Binding };
	Request.Options.ImportTime = EUSDAnimImportTime::SpecifiedFrame;
	Request.Options.SpecifiedFrame = FFrameNumber(0);
	Request.Options.bPreferBakedTransforms = true;
	Request.Options.bImportRelative = false;
	const auto Import = [this](const FImportRequest& ImportRequest, const FString& Path)
	{
		const FUSDAnimResult Result = ImportFromFile(ImportRequest, Path);
		for (const FString& Error : Result.Messages.Errors)
		{
			AddError(Error);
		}
		return TestTrue(TEXT("Import succeeded"), Result.bSuccess);
	};
	if (!Import(Request, RigPath))
	{
		return false;
	}
	for (const FFrameNumber& Frame : Frames)
	{
		const FTransform SourceLocal = GetLocal(Source, Box, Frame.Value);
		const FTransform TargetLocal = GetLocal(Target, Box, Frame.Value);
		TestTrue(FString::Printf(TEXT("Frame %d: Box keyed from baked data has positive scale"), Frame.Value),
			TargetLocal.GetScale3D().Equals(FVector::OneVector, 1.e-3));
		if (!TestTrue(FString::Printf(TEXT("Frame %d: Box keyed from baked data has the file's rotation"), Frame.Value),
			SourceLocal.GetRotation().GetNormalized().AngularDistance(TargetLocal.GetRotation().GetNormalized()) < FMath::DegreesToRadians(0.1)))
		{
			AddInfo(FString::Printf(TEXT("Source %s; target %s"), *SourceLocal.Rotator().ToString(), *TargetLocal.Rotator().ToString()));
		}
	}
	const TArray<FTransform> TargetWorld = UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(LevelSequence, Target.ControlRig, Box, Frames);
	if (!TestTrue(TEXT("Box keyed from baked data follows the file's world pose"), LocationsNearlyEqual(SourceWorld, TargetWorld)))
	{
		AddInfo(FString::Printf(TEXT("Expected %s; got %s"), *DescribeLocations(SourceWorld), *DescribeLocations(TargetWorld)));
	}

	// The mirrored Box as a relative anchor, on a target posed as the file is at the import frame: no half turn
	{
		FImportRequest AnchorRequest = Request;
		AnchorRequest.Options.bPreferBakedTransforms = false;
		AnchorRequest.Options.RelativeAnchor = Box;
		AnchorRequest.bPreviewOnly = true;
		const FUSDAnimResult Preview = ImportFromFile(AnchorRequest, RigPath);
		const auto HasDetail = [&Preview](const TCHAR* Text)
		{
			return Preview.Match.Entries.ContainsByPredicate([Text](const FUSDAnimMatchEntry& Entry)
			{
				return Entry.Detail.Contains(Text);
			});
		};
		TestTrue(TEXT("The mirrored Box is the anchor"), HasDetail(TEXT("relative to Box")));
		TestFalse(TEXT("The mirrored anchor doesn't turn the rig"), HasDetail(TEXT("turned 180")));
	}

	ExportRequest.Bindings = { SourceProp.Binding };
	if (!TestTrue(TEXT("The prop exports"), ExportToFile(ExportRequest, PropPath).bSuccess))
	{
		return false;
	}
	FUSDAnimFile PropFile;
	FUSDAnimMessages ReadMessages;
	const bool bPropFileReads = ReadFile(PropPath, PropFile, ReadMessages);
	const TArray<FTransform>* PropBaked = bPropFileReads && !PropFile.Characters.IsEmpty() ? &PropFile.Characters[0].BakedTransforms : nullptr;
	if (!TestTrue(TEXT("The prop's baked world matrix is mirrored"), PropBaked && !PropBaked->IsEmpty() && (*PropBaked)[0].ToMatrixWithScale().Determinant() < 0.0))
	{
		return false;
	}
	FImportRequest PropRequest = Request;
	PropRequest.TargetBindings = { TargetProp.Binding };
	if (!Import(PropRequest, PropPath))
	{
		return false;
	}
	const TArray<int32> PropFrames = { 0, 15, 25 };
	TestTrue(TEXT("The prop keyed from baked data keeps scale X at 1"), ValuesNearlyEqual({ 1.0, 1.0, 1.0 }, EvaluateLocation(*TargetProp.Section, 6, PropFrames)));
	TestTrue(TEXT("The prop keyed from baked data keeps scale Y at 1"), ValuesNearlyEqual({ 1.0, 1.0, 1.0 }, EvaluateLocation(*TargetProp.Section, 7, PropFrames)));
	TestTrue(TEXT("The prop keyed from baked data keeps scale Z at -1"), ValuesNearlyEqual({ -1.0, -1.0, -1.0 }, EvaluateLocation(*TargetProp.Section, 8, PropFrames)));
	TestTrue(TEXT("The prop keyed from baked data keeps its yaw"), ValuesNearlyEqual({ 30.0, 30.0, 30.0 }, EvaluateLocation(*TargetProp.Section, 5, PropFrames)));
	TestTrue(TEXT("The prop keyed from baked data has no roll"), ValuesNearlyEqual({ 0.0, 0.0, 0.0 }, EvaluateLocation(*TargetProp.Section, 3, PropFrames)));
	TestTrue(TEXT("The prop keyed from baked data has no pitch"), ValuesNearlyEqual({ 0.0, 0.0, 0.0 }, EvaluateLocation(*TargetProp.Section, 4, PropFrames)));
	return true;
#else
	return true;
#endif // USE_USD_SDK
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDImportReplaceTest,
	"Plugins.SequencerAnimUSD.Import.Replace",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

/**
 * Exports a BasicControls Box keyed at frames 0 and 30 that switches to World at frame 10, and replaces the range from frame 10 of a target's Box
 * with it: the target's keys before the range stay, the ones after it don't move, MainSRT (left out by the filter) keeps its keys, and the space
 * channel goes back to Parent at the range end. A second target keeps its own World key after the range, and its section grows to hold the range.
 * Then a Prop attached to a Parent from frame 10 to 20 replaces the same range of a Prop attached across it, whose attach section is taken out of
 * the range, and with attachments off of one whose attach section stays.
 */
bool FSequencerAnimUSDImportReplaceTest::RunTest(const FString& Parameters)
{
#if USE_USD_SDK
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests::ImportTestsPrivate;

	USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Game/Tests/Animation/ControlRig/BasicIKChain.BasicIKChain"), nullptr, LOAD_NoWarn | LOAD_Quiet);
	UObject* Rig = LoadObject<UObject>(nullptr, TEXT("/Game/Animation/ControlRig/BasicControls_CtrlRig.BasicControls_CtrlRig"), nullptr, LOAD_NoWarn | LOAD_Quiet);
	if (!Mesh || !Rig)
	{
		AddWarning(TEXT("The BasicIKChain mesh and BasicControls_CtrlRig do not load; skipping"));
		return true;
	}
	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	TestNotNull(TEXT("Editor world"), World);
	if (!World)
	{
		return false;
	}
	const Tests::FEditorWorldDirtyGuard DirtyGuard(World);
	ULevelSequence* PreviousSequence = ULevelSequenceEditorBlueprintLibrary::GetCurrentLevelSequence();
	// FControlRigEditMode::ModeName, which adding a Control Rig track turns on
	const FEditorModeID AnimationMode(TEXT("EditMode.ControlRig"));
	const bool bAnimationModeWasActive = GLevelEditorModeTools().IsModeActive(AnimationMode);

	// Sequencer edits the sequence as an asset, so it lives in a package
	UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Game/Automation/SequencerAnimUSD/%s/Sequence"), *FGuid::NewGuid().ToString()));
	const TStrongObjectPtr<ULevelSequence> Sequence(NewObject<ULevelSequence>(Package, TEXT("Sequence"), RF_Public | RF_Standalone | RF_Transactional));
	Sequence->Initialize();
	UMovieScene* MovieScene = Sequence->GetMovieScene();
	MovieScene->SetDisplayRate(FFrameRate(30, 1));
	MovieScene->SetPlaybackRange(FFrameNumber(0), MovieScene->GetTickResolution().AsFrameNumber(1.0).Value);
	FRigActor Source = SpawnRigActor(*World, *Sequence, *Mesh, TEXT("USDAnimReplaceSource"));
	FRigActor Target = SpawnRigActor(*World, *Sequence, *Mesh, TEXT("USDAnimReplaceTarget"));
	FRigActor SpaceTarget = SpawnRigActor(*World, *Sequence, *Mesh, TEXT("USDAnimReplaceSpaceTarget"));
	FRigActor FreshSpaceTarget = SpawnRigActor(*World, *Sequence, *Mesh, TEXT("USDAnimReplaceFreshSpaceTarget"));
	FPropActor Prop = SpawnPropActor(*World, *Sequence, TEXT("USDAnimReplaceProp"));
	FPropActor Parent = SpawnPropActor(*World, *Sequence, TEXT("USDAnimReplaceParent"));
	FPropActor SpanningProp = SpawnPropActor(*World, *Sequence, TEXT("USDAnimReplaceSpanningProp"), TEXT("USDAnimReplaceProp"));
	FPropActor KeptProp = SpawnPropActor(*World, *Sequence, TEXT("USDAnimReplaceKeptProp"), TEXT("USDAnimReplaceProp"));
	const FString RigPath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDReplaceRig-"), TEXT(".usda"));
	const FString PropPath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDReplaceProp-"), TEXT(".usda"));
	ON_SCOPE_EXIT
	{
		ULevelSequenceEditorBlueprintLibrary::CloseLevelSequence();
		if (PreviousSequence)
		{
			ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(PreviousSequence);
		}
		if (!bAnimationModeWasActive && GLevelEditorModeTools().IsModeActive(AnimationMode))
		{
			GLevelEditorModeTools().DeactivateMode(AnimationMode);
		}
		for (AActor* Actor : TArray<AActor*>{ Source.Actor, Target.Actor, SpaceTarget.Actor, FreshSpaceTarget.Actor, Prop.Actor, Parent.Actor, SpanningProp.Actor, KeptProp.Actor })
		{
			if (Actor)
			{
				World->DestroyActor(Actor);
			}
		}
		Sequence->ClearFlags(RF_Public | RF_Standalone);
		Package->SetDirtyFlag(false);
		IFileManager::Get().Delete(*RigPath);
		IFileManager::Get().Delete(*PropPath);
	};
	TestTrue(TEXT("Every actor spawned"), Source.Actor && Target.Actor && SpaceTarget.Actor && FreshSpaceTarget.Actor && Prop.Section && Parent.Section && SpanningProp.Section && KeptProp.Section);
	if (!Source.Actor || !Target.Actor || !SpaceTarget.Actor || !FreshSpaceTarget.Actor || !Prop.Section || !Parent.Section || !SpanningProp.Section || !KeptProp.Section)
	{
		return false;
	}
	Package->SetDirtyFlag(false);
	if (!TestTrue(TEXT("The sequence opens in Sequencer"), ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(Sequence.Get())))
	{
		return false;
	}
	for (FRigActor* RigActor : { &Source, &Target, &SpaceTarget, &FreshSpaceTarget })
	{
		AddRigTrack(*World, *Sequence, *Rig, *RigActor);
	}
	TestTrue(TEXT("Each rig actor has a BasicControls track"), Source.ControlRig && Target.ControlRig && SpaceTarget.ControlRig && FreshSpaceTarget.ControlRig);
	if (!Source.ControlRig || !Target.ControlRig || !SpaceTarget.ControlRig || !FreshSpaceTarget.ControlRig)
	{
		return false;
	}
	const FName MainSRT(TEXT("MainSRT"));
	const FName Box(TEXT("Box"));
	if (!TestTrue(TEXT("BasicControls_CtrlRig has MainSRT and Box transform controls"),
		IsTransformControl(GetControlType(*Source.ControlRig, MainSRT)) && IsTransformControl(GetControlType(*Source.ControlRig, Box))))
	{
		return false;
	}
	const auto ToTicks = [MovieScene](int32 Frame)
	{
		return FFrameRate::TransformTime(FFrameTime(Frame), MovieScene->GetDisplayRate(), MovieScene->GetTickResolution()).RoundToFrame();
	};
	const auto HasSpaceKey = [&ToTicks](UMovieSceneControlRigParameterSection* Section, FName Control, int32 Frame, EMovieSceneControlRigSpaceType Type)
	{
		FSpaceControlNameAndChannel* Space = Section ? Section->GetSpaceChannel(Control) : nullptr;
		if (!Space)
		{
			return false;
		}
		TMovieSceneChannelData<FMovieSceneControlRigSpaceBaseKey> Data = Space->SpaceCurve.GetData();
		const int32 Index = Data.FindKey(ToTicks(Frame));
		return Index != INDEX_NONE && Data.GetValues()[Index].SpaceType == Type;
	};

	// The source's Box switches to World at frame 10; the targets have keys before, in and after the range
	ULevelSequence* LevelSequence = Sequence.Get();
	KeyLocalLocation(LevelSequence, Source.ControlRig, MainSRT, 0, FVector(0.0, 50.0, 0.0));
	KeyLocalLocation(LevelSequence, Source.ControlRig, Box, 0, FVector(10.0, 0.0, 0.0));
	KeyLocalLocation(LevelSequence, Source.ControlRig, Box, 30, FVector(30.0, 0.0, 20.0));
	TestTrue(TEXT("Switching the source's Box to World at frame 10 succeeds"), UControlRigSequencerEditorLibrary::SetControlRigSpace(LevelSequence, Source.ControlRig, Box,
		UControlRigSequencerEditorLibrary::GetWorldSpaceReferenceKey(), FFrameNumber(10)));
	KeyLocalLocation(LevelSequence, Target.ControlRig, Box, 0, FVector(5.0, 0.0, 0.0));
	KeyLocalLocation(LevelSequence, Target.ControlRig, Box, 15, FVector(7.0, 0.0, 0.0));
	KeyLocalLocation(LevelSequence, Target.ControlRig, Box, 60, FVector(9.0, 0.0, 0.0));
	KeyLocalLocation(LevelSequence, Target.ControlRig, MainSRT, 0, FVector(0.0, 0.0, 0.0));
	KeyLocalLocation(LevelSequence, Target.ControlRig, MainSRT, 40, FVector(0.0, 10.0, 0.0));
	KeyLocalLocation(LevelSequence, SpaceTarget.ControlRig, Box, 0, FVector(5.0, 0.0, 0.0));
	KeyLocalLocation(LevelSequence, FreshSpaceTarget.ControlRig, Box, 0, FVector(5.0, 0.0, 0.0));
	TestTrue(TEXT("Switching the space target's Box to World at frame 50 succeeds"), UControlRigSequencerEditorLibrary::SetControlRigSpace(LevelSequence, SpaceTarget.ControlRig, Box,
		UControlRigSequencerEditorLibrary::GetWorldSpaceReferenceKey(), FFrameNumber(50)));
	UMovieSceneControlRigParameterSection* SpaceSection = SpaceTarget.GetFirstSection();
	TestNotNull(TEXT("The space target's section"), SpaceSection);
	if (!SpaceSection)
	{
		return false;
	}
	SpaceSection->SetRange(TRange<FFrameNumber>(ToTicks(0), ToTicks(30)));

	FExportRequest ExportRequest;
	ExportRequest.World = World;
	ExportRequest.Sequence = LevelSequence;
	ExportRequest.Bindings = { Source.Binding };
	if (!TestTrue(TEXT("The rig exports"), ExportToFile(ExportRequest, RigPath).bSuccess))
	{
		return false;
	}
	FUSDAnimFile File;
	FUSDAnimMessages ReadMessages;
	if (!TestTrue(TEXT("The rig file reads back"), ReadFile(RigPath, File, ReadMessages)))
	{
		return false;
	}
	const int32 InsertedFrames = FFrameRate::TransformTime(FFrameTime(File.Header.ExportEnd - File.Header.ExportStart), File.Header.TickResolution,
		File.Header.DisplayRate).RoundToFrame().Value + 1;
	const int32 RangeEnd = 10 + InsertedFrames;
	TArray<FVector> SourceLocals;
	for (const int32 Frame : { 0, 5, 20, 30 })
	{
		SourceLocals.Add(GetLocalLocation(LevelSequence, Source.ControlRig, Box, Frame));
	}
	const FVector TargetBoxAtEnd = GetLocalLocation(LevelSequence, Target.ControlRig, Box, RangeEnd);
	const FVector TargetBoxAt60 = GetLocalLocation(LevelSequence, Target.ControlRig, Box, 60);
	const FVector TargetMainSRTAt40 = GetLocalLocation(LevelSequence, Target.ControlRig, MainSRT, 40);

	FImportRequest Request;
	Request.World = World;
	Request.Sequence = LevelSequence;
	Request.TargetBindings = { Target.Binding };
	Request.Options.ImportTime = EUSDAnimImportTime::SpecifiedFrame;
	Request.Options.SpecifiedFrame = FFrameNumber(10);
	Request.Options.Merge = EUSDAnimImportMerge::Replace;
	Request.Options.ControlFilter = { Box };
	Request.Options.bImportRelative = false;
	const auto Import = [this](const FImportRequest& ImportRequest, const FString& Path)
	{
		const FUSDAnimResult Result = ImportFromFile(ImportRequest, Path);
		for (const FString& Error : Result.Messages.Errors)
		{
			AddError(Error);
		}
		return TestTrue(TEXT("Import succeeded"), Result.bSuccess);
	};
	if (!Import(Request, RigPath))
	{
		return false;
	}
	const int32 SourceFrames[] = { 0, 5, 20, 30 };
	for (int32 Index = 0; Index < SourceLocals.Num(); ++Index)
	{
		const int32 Frame = 10 + SourceFrames[Index];
		TestTrue(FString::Printf(TEXT("Frame %d has the file's Box value"), Frame), GetLocalLocation(LevelSequence, Target.ControlRig, Box, Frame).Equals(SourceLocals[Index], 0.01));
	}
	TestTrue(TEXT("At the range end Box has its own value from before"), GetLocalLocation(LevelSequence, Target.ControlRig, Box, RangeEnd).Equals(TargetBoxAtEnd, 0.01));
	TestTrue(TEXT("Box's key after the range doesn't move"), GetLocalLocation(LevelSequence, Target.ControlRig, Box, 60).Equals(TargetBoxAt60, 0.01));
	TestTrue(TEXT("MainSRT, left out by the filter, keeps its keys where they are"),
		GetLocalLocation(LevelSequence, Target.ControlRig, MainSRT, 40).Equals(TargetMainSRTAt40, 0.01));
	TestTrue(TEXT("The target's space channel takes the file's World switch"), HasSpaceKey(Target.GetFirstSection(), Box, 20, EMovieSceneControlRigSpaceType::World));
	TestTrue(TEXT("The target's space channel goes back to Parent at the range end"), HasSpaceKey(Target.GetFirstSection(), Box, RangeEnd, EMovieSceneControlRigSpaceType::Parent));

	FImportRequest SpaceRequest = Request;
	SpaceRequest.TargetBindings = { SpaceTarget.Binding };
	if (!Import(SpaceRequest, RigPath))
	{
		return false;
	}
	TestTrue(TEXT("The space target's own World key after the range doesn't move"), HasSpaceKey(SpaceSection, Box, 50, EMovieSceneControlRigSpaceType::World));
	TestTrue(TEXT("The space target's section grows to hold the range"), SpaceSection->GetRange().HasUpperBound() && SpaceSection->GetRange().GetUpperBoundValue() >= ToTicks(RangeEnd));

	// A target without space keys keeps its Parent space before a range that starts in World
	FImportRequest FreshSpaceRequest = Request;
	FreshSpaceRequest.TargetBindings = { FreshSpaceTarget.Binding };
	FreshSpaceRequest.Options.SpecifiedFrame = FFrameNumber(70);
	FreshSpaceRequest.Options.bUseSourceRange = true;
	FreshSpaceRequest.Options.SourceStartFrame = FFrameNumber(15);
	FreshSpaceRequest.Options.SourceEndFrame = FFrameNumber(30);
	if (!Import(FreshSpaceRequest, RigPath))
	{
		return false;
	}
	UMovieSceneControlRigParameterSection* FreshSection = FreshSpaceTarget.GetFirstSection();
	FSpaceControlNameAndChannel* FreshSpace = FreshSection ? FreshSection->GetSpaceChannel(Box) : nullptr;
	TestNotNull(TEXT("The fresh space target's Box has a space channel"), FreshSpace);
	if (FreshSpace)
	{
		TMovieSceneChannelData<FMovieSceneControlRigSpaceBaseKey> FreshData = FreshSpace->SpaceCurve.GetData();
		const int32 BeforeIndex = FreshData.FindKey(ToTicks(70) - 1);
		TestTrue(TEXT("The fresh space target's Parent space is keyed just before the range"),
			BeforeIndex != INDEX_NONE && FreshData.GetValues()[BeforeIndex].SpaceType == EMovieSceneControlRigSpaceType::Parent);
		TestTrue(TEXT("The fresh space target's range starts in World"), HasSpaceKey(FreshSection, Box, 70, EMovieSceneControlRigSpaceType::World));
	}

	// The Prop is attached to the Parent from frame 10 to 20
	UMovieScene3DAttachTrack* AttachTrack = MovieScene->AddTrack<UMovieScene3DAttachTrack>(Prop.Binding);
	const bool bPropAttached = AttachTrack && AttachTrack->AddConstraint(ToTicks(10), (ToTicks(20) - ToTicks(10)).Value, NAME_None, NAME_None,
		UE::MovieScene::FRelativeObjectBindingID(Parent.Binding));
	TestTrue(TEXT("The Prop is attached to the Parent"), bPropAttached);
	KeyLocation(*Prop.Section, 0, 0, 0.0);
	KeyLocation(*Prop.Section, 0, 30, 30.0);
	ExportRequest.Bindings = { Prop.Binding, Parent.Binding };
	if (!bPropAttached || !TestTrue(TEXT("The Prop and the Parent export"), ExportToFile(ExportRequest, PropPath).bSuccess))
	{
		return false;
	}
	const auto AttachToParent = [MovieScene, &ToTicks, &Parent](const FPropActor& Attached, int32 StartFrame, int32 EndFrame)
	{
		UMovieScene3DAttachTrack* Track = MovieScene->AddTrack<UMovieScene3DAttachTrack>(Attached.Binding);
		return Track && Track->AddConstraint(ToTicks(StartFrame), (ToTicks(EndFrame) - ToTicks(StartFrame)).Value, NAME_None, NAME_None,
			UE::MovieScene::FRelativeObjectBindingID(Parent.Binding));
	};
	const auto TickRange = [&ToTicks](int32 StartFrame, int32 EndFrame)
	{
		return TRange<FFrameNumber>(ToTicks(StartFrame), ToTicks(EndFrame));
	};
	KeyLocation(*SpanningProp.Section, 0, 0, 500.0);
	KeyLocation(*KeptProp.Section, 0, 0, 500.0);
	if (!TestTrue(TEXT("The target Props are attached to the Parent"), AttachToParent(SpanningProp, 5, 60) && AttachToParent(KeptProp, 5, 15)))
	{
		return false;
	}
	FImportRequest PropRequest;
	PropRequest.World = World;
	PropRequest.Sequence = LevelSequence;
	PropRequest.TargetBindings = { SpanningProp.Binding, Parent.Binding };
	PropRequest.Options.ImportTime = EUSDAnimImportTime::SpecifiedFrame;
	PropRequest.Options.SpecifiedFrame = FFrameNumber(10);
	PropRequest.Options.Merge = EUSDAnimImportMerge::Replace;
	PropRequest.Options.bImportRelative = false;
	if (!Import(PropRequest, PropPath))
	{
		return false;
	}
	if (!TestTrue(TEXT("Replace takes the spanning Prop's attach section out of the range, which the file's fills"), GetAttachRanges(*MovieScene, SpanningProp.Binding)
		== TArray<TRange<FFrameNumber>>({ TickRange(5, 10), TickRange(20, 30), TickRange(RangeEnd, 60) })))
	{
		for (const TRange<FFrameNumber>& Range : GetAttachRanges(*MovieScene, SpanningProp.Binding))
		{
			AddInfo(FString::Printf(TEXT("Attach range %d to %d"), Range.HasLowerBound() ? Range.GetLowerBoundValue().Value : -1, Range.HasUpperBound() ? Range.GetUpperBoundValue().Value : -1));
		}
	}
	FImportRequest KeptRequest = PropRequest;
	KeptRequest.TargetBindings = { KeptProp.Binding, Parent.Binding };
	KeptRequest.Options.bImportAttachments = false;
	if (!Import(KeptRequest, PropPath))
	{
		return false;
	}
	TestTrue(TEXT("With attachments off, Replace leaves an attach section across the range as it is"), GetAttachRanges(*MovieScene, KeptProp.Binding)
		== TArray<TRange<FFrameNumber>>({ TickRange(5, 15) }));
	return true;
#else
	return true;
#endif // USE_USD_SDK
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDImportAdditiveTest,
	"Plugins.SequencerAnimUSD.Import.Additive",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

/**
 * Exports a BasicControls Box keyed at frames 0 and 30 and imports it from frame 10, with Additive and with Replace at weight 0.5, onto targets whose
 * Box has keys before, in and after the range: each frame in the range takes the blend, the end key and the key after the range keep the target's
 * values, and MainSRT (left out by the filter) and the section weight are untouched. A target whose Box is masked blends with its keys under the
 * mask. An actor root imports the same with Additive whether Import Relative is on or off. A file Box in World space and under a constraint blends from
 * baked data while the target keeps its spaces and gets no constraint; a target Box in World space blends from baked data and keeps its switch; an
 * attached prop keeps the target's attach section, blends from baked transforms, and without them keeps its keys.
 */
bool FSequencerAnimUSDImportAdditiveTest::RunTest(const FString& Parameters)
{
#if USE_USD_SDK
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests::ImportTestsPrivate;

	USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Game/Tests/Animation/ControlRig/BasicIKChain.BasicIKChain"), nullptr, LOAD_NoWarn | LOAD_Quiet);
	UObject* Rig = LoadObject<UObject>(nullptr, TEXT("/Game/Animation/ControlRig/BasicControls_CtrlRig.BasicControls_CtrlRig"), nullptr, LOAD_NoWarn | LOAD_Quiet);
	if (!Mesh || !Rig)
	{
		AddWarning(TEXT("The BasicIKChain mesh and BasicControls_CtrlRig do not load; skipping"));
		return true;
	}
	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	TestNotNull(TEXT("Editor world"), World);
	if (!World)
	{
		return false;
	}
	const Tests::FEditorWorldDirtyGuard DirtyGuard(World);
	ULevelSequence* PreviousSequence = ULevelSequenceEditorBlueprintLibrary::GetCurrentLevelSequence();
	// FControlRigEditMode::ModeName, which adding a Control Rig track turns on
	const FEditorModeID AnimationMode(TEXT("EditMode.ControlRig"));
	const bool bAnimationModeWasActive = GLevelEditorModeTools().IsModeActive(AnimationMode);

	// Sequencer edits the sequence as an asset, so it lives in a package
	UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Game/Automation/SequencerAnimUSD/%s/Sequence"), *FGuid::NewGuid().ToString()));
	const TStrongObjectPtr<ULevelSequence> Sequence(NewObject<ULevelSequence>(Package, TEXT("Sequence"), RF_Public | RF_Standalone | RF_Transactional));
	Sequence->Initialize();
	UMovieScene* MovieScene = Sequence->GetMovieScene();
	MovieScene->SetDisplayRate(FFrameRate(30, 1));
	MovieScene->SetPlaybackRange(FFrameNumber(0), MovieScene->GetTickResolution().AsFrameNumber(1.0).Value);
	FRigActor Source = SpawnRigActor(*World, *Sequence, *Mesh, TEXT("USDAnimAdditiveSource"));
	FRigActor Target = SpawnRigActor(*World, *Sequence, *Mesh, TEXT("USDAnimAdditiveTarget"));
	FRigActor HalfTarget = SpawnRigActor(*World, *Sequence, *Mesh, TEXT("USDAnimAdditiveHalfTarget"));
	FRigActor MaskedTarget = SpawnRigActor(*World, *Sequence, *Mesh, TEXT("USDAnimAdditiveMaskedTarget"));
	FPropActor SourceProp = SpawnPropActor(*World, *Sequence, TEXT("USDAnimAdditiveProp"));
	FPropActor RelativeProp = SpawnPropActor(*World, *Sequence, TEXT("USDAnimAdditiveRelativeProp"), TEXT("USDAnimAdditiveProp"));
	FPropActor AbsoluteProp = SpawnPropActor(*World, *Sequence, TEXT("USDAnimAdditiveAbsoluteProp"), TEXT("USDAnimAdditiveProp"));
	FRigActor SpaceTarget = SpawnRigActor(*World, *Sequence, *Mesh, TEXT("USDAnimAdditiveSpaceTarget"));
	FRigActor KeptSpaceTarget = SpawnRigActor(*World, *Sequence, *Mesh, TEXT("USDAnimAdditiveKeptSpaceTarget"));
	FPropActor ConstraintParent = SpawnPropActor(*World, *Sequence, TEXT("USDAnimAdditiveConstraintParent"));
	FPropActor AttachParent = SpawnPropActor(*World, *Sequence, TEXT("USDAnimAdditiveAttachParent"));
	FPropActor AttachedProp = SpawnPropActor(*World, *Sequence, TEXT("USDAnimAdditiveAttachedProp"), TEXT("USDAnimAdditiveProp"));
	FPropActor BakedProp = SpawnPropActor(*World, *Sequence, TEXT("USDAnimAdditiveBakedProp"), TEXT("USDAnimAdditiveProp"));
	FPropActor UnattachedProp = SpawnPropActor(*World, *Sequence, TEXT("USDAnimAdditiveUnattachedProp"), TEXT("USDAnimAdditiveProp"));
	const TArray<FRigActor*> RigActors = { &Source, &Target, &HalfTarget, &MaskedTarget, &SpaceTarget, &KeptSpaceTarget };
	const TArray<FPropActor*> Props = { &SourceProp, &RelativeProp, &AbsoluteProp, &ConstraintParent, &AttachParent, &AttachedProp, &BakedProp, &UnattachedProp };
	TArray<TWeakObjectPtr<UTickableConstraint>> Constraints;
	const FString RigPath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDAdditiveRig-"), TEXT(".usda"));
	const FString PropPath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDAdditiveProp-"), TEXT(".usda"));
	const FString MixedPath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDAdditiveMixed-"), TEXT(".usda"));
	const FString AttachPath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDAdditiveAttach-"), TEXT(".usda"));
	const FString AttachBakedPath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDAdditiveAttachBaked-"), TEXT(".usda"));
	const TArray<FString> Paths = { RigPath, PropPath, MixedPath, AttachPath, AttachBakedPath };
	ON_SCOPE_EXIT
	{
		for (const TWeakObjectPtr<UTickableConstraint>& Constraint : Constraints)
		{
			if (UTickableConstraint* Live = Constraint.Get())
			{
				UConstraintsScriptingLibrary::RemoveThisConstraint(World, Live);
			}
		}
		ULevelSequenceEditorBlueprintLibrary::CloseLevelSequence();
		if (PreviousSequence)
		{
			ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(PreviousSequence);
		}
		if (!bAnimationModeWasActive && GLevelEditorModeTools().IsModeActive(AnimationMode))
		{
			GLevelEditorModeTools().DeactivateMode(AnimationMode);
		}
		for (const FRigActor* RigActor : RigActors)
		{
			if (RigActor->Actor)
			{
				World->DestroyActor(RigActor->Actor);
			}
		}
		for (const FPropActor* Prop : Props)
		{
			if (Prop->Actor)
			{
				World->DestroyActor(Prop->Actor);
			}
		}
		Sequence->ClearFlags(RF_Public | RF_Standalone);
		Package->SetDirtyFlag(false);
		for (const FString& Path : Paths)
		{
			IFileManager::Get().Delete(*Path);
		}
	};
	bool bSpawned = true;
	for (const FRigActor* RigActor : RigActors)
	{
		bSpawned &= RigActor->Actor != nullptr;
	}
	for (const FPropActor* Prop : Props)
	{
		bSpawned &= Prop->Section != nullptr;
	}
	if (!TestTrue(TEXT("Every actor spawned"), bSpawned))
	{
		return false;
	}
	if (!SourceProp.Section || !RelativeProp.Section || !AbsoluteProp.Section || !AttachedProp.Section || !BakedProp.Section || !UnattachedProp.Section)
	{
		return false;
	}
	Package->SetDirtyFlag(false);
	if (!TestTrue(TEXT("The sequence opens in Sequencer"), ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(Sequence.Get())))
	{
		return false;
	}
	for (FRigActor* RigActor : RigActors)
	{
		AddRigTrack(*World, *Sequence, *Rig, *RigActor);
	}
	TestTrue(TEXT("Each rig actor has a BasicControls track"), Source.ControlRig && Target.ControlRig && HalfTarget.ControlRig && MaskedTarget.ControlRig
		&& SpaceTarget.ControlRig && KeptSpaceTarget.ControlRig);
	if (!Source.ControlRig || !Target.ControlRig || !HalfTarget.ControlRig || !MaskedTarget.ControlRig || !SpaceTarget.ControlRig || !KeptSpaceTarget.ControlRig)
	{
		return false;
	}
	const FName MainSRT(TEXT("MainSRT"));
	const FName Box(TEXT("Box"));
	if (!TestTrue(TEXT("BasicControls_CtrlRig has MainSRT and Box transform controls"),
		IsTransformControl(GetControlType(*Source.ControlRig, MainSRT)) && IsTransformControl(GetControlType(*Source.ControlRig, Box))))
	{
		return false;
	}

	// The source's Box moves from frame 0 to 30, and its section's weight is keyed; the targets' Box has keys before, in and after the range
	ULevelSequence* LevelSequence = Sequence.Get();
	KeyLocalLocation(LevelSequence, Source.ControlRig, MainSRT, 0, FVector(0.0, 50.0, 0.0));
	KeyLocalLocation(LevelSequence, Source.ControlRig, Box, 0, FVector(10.0, 0.0, 0.0));
	KeyLocalLocation(LevelSequence, Source.ControlRig, Box, 30, FVector(30.0, 0.0, 20.0));
	UMovieSceneControlRigParameterSection* SourceSection = Source.GetFirstSection();
	UMovieSceneControlRigParameterSection* TargetSection = Target.GetFirstSection();
	UMovieSceneControlRigParameterSection* MaskedSection = MaskedTarget.GetFirstSection();
	TestTrue(TEXT("The rig actors' first sections"), SourceSection && TargetSection && MaskedSection);
	if (!SourceSection || !TargetSection || !MaskedSection)
	{
		return false;
	}
	SourceSection->Weight.GetData().AddKey(FFrameNumber(0), FMovieSceneFloatValue(1.0f));
	for (const FRigActor* RigActor : { &Target, &HalfTarget, &MaskedTarget })
	{
		KeyLocalLocation(LevelSequence, RigActor->ControlRig, Box, 0, FVector(5.0, 0.0, 0.0));
		KeyLocalLocation(LevelSequence, RigActor->ControlRig, Box, 15, FVector(7.0, 0.0, 0.0));
		KeyLocalLocation(LevelSequence, RigActor->ControlRig, Box, 60, FVector(9.0, 0.0, 0.0));
		KeyLocalLocation(LevelSequence, RigActor->ControlRig, MainSRT, 40, FVector(0.0, 10.0, 0.0));
	}

	FExportRequest ExportRequest;
	ExportRequest.World = World;
	ExportRequest.Sequence = LevelSequence;
	ExportRequest.Bindings = { Source.Binding };
	if (!TestTrue(TEXT("The rig exports"), ExportToFile(ExportRequest, RigPath).bSuccess))
	{
		return false;
	}
	// The rig file's Box in world space at its frames 0 and 5
	const TArray<FTransform> RigFileBoxWorld = UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(LevelSequence, Source.ControlRig, Box, { FFrameNumber(0), FFrameNumber(5) });
	FUSDAnimFile File;
	FUSDAnimMessages ReadMessages;
	if (!TestTrue(TEXT("The rig file reads back"), ReadFile(RigPath, File, ReadMessages)))
	{
		return false;
	}
	bool bFileHasWeight = false;
	for (const FUSDAnimCharacter& Character : File.Characters)
	{
		for (const FUSDAnimComponent& Component : Character.Components)
		{
			for (const FUSDAnimTrack& Track : Component.Tracks)
			{
				bFileHasWeight |= Track.Kind == EUSDAnimTrackKind::ControlRig && !Track.Sections.IsEmpty() && Track.Sections[0].bHasWeight;
			}
		}
	}
	TestTrue(TEXT("The file has the source section's weight keys"), bFileHasWeight);
	const int32 InsertedFrames = FFrameRate::TransformTime(FFrameTime(File.Header.ExportEnd - File.Header.ExportStart), File.Header.TickResolution,
		File.Header.DisplayRate).RoundToFrame().Value + 1;
	const int32 RangeEnd = 10 + InsertedFrames;
	const int32 LastFrame = RangeEnd - 1;
	const TArray<int32> RangeFrames = { 10, 15, 25, LastFrame };
	// The source's Box at the file frames that land on RangeFrames, and the targets' Box from before the import
	TArray<FVector> SourceBox;
	for (const int32 Frame : RangeFrames)
	{
		SourceBox.Add(GetLocalLocation(LevelSequence, Source.ControlRig, Box, Frame - 10));
	}
	const auto RecordBox = [LevelSequence, Box, &RangeFrames, RangeEnd](const FRigActor& RigActor)
	{
		TMap<int32, FVector> Values;
		for (const int32 Frame : RangeFrames)
		{
			Values.Add(Frame, GetLocalLocation(LevelSequence, RigActor.ControlRig, Box, Frame));
		}
		Values.Add(RangeEnd, GetLocalLocation(LevelSequence, RigActor.ControlRig, Box, RangeEnd));
		Values.Add(60, GetLocalLocation(LevelSequence, RigActor.ControlRig, Box, 60));
		return Values;
	};
	const TMap<int32, FVector> TargetBefore = RecordBox(Target);
	const TMap<int32, FVector> HalfBefore = RecordBox(HalfTarget);
	const TMap<int32, FVector> MaskedBefore = RecordBox(MaskedTarget);
	const FVector TargetMainSRTAt40 = GetLocalLocation(LevelSequence, Target.ControlRig, MainSRT, 40);
	// Box keeps its keys under the mask (Review Focus 4)
	MaskedSection->SetControlNameMask(Box, false, true);

	FImportRequest Request;
	Request.World = World;
	Request.Sequence = LevelSequence;
	Request.TargetBindings = { Target.Binding };
	Request.Options.ImportTime = EUSDAnimImportTime::SpecifiedFrame;
	Request.Options.SpecifiedFrame = FFrameNumber(10);
	Request.Options.Merge = EUSDAnimImportMerge::Additive;
	Request.Options.ControlFilter = { Box };
	Request.Options.bImportRelative = false;
	const auto Import = [this](const FImportRequest& ImportRequest, const FString& Path, const TCHAR* Note)
	{
		const FUSDAnimResult Result = ImportFromFile(ImportRequest, Path);
		for (const FString& Error : Result.Messages.Errors)
		{
			AddError(Error);
		}
		const bool bNoted = Result.Messages.Infos.ContainsByPredicate([Note](const FString& Info)
		{
			return Info.Contains(Note);
		});
		TestTrue(FString::Printf(TEXT("The result notes '%s'"), Note), bNoted);
		return TestTrue(TEXT("Import succeeded"), Result.bSuccess);
	};
	const auto CheckBox = [this, LevelSequence, Box](const TCHAR* What, const FRigActor& RigActor, int32 Frame, const FVector& Expected)
	{
		const FVector Actual = GetLocalLocation(LevelSequence, RigActor.ControlRig, Box, Frame);
		TestTrue(FString::Printf(TEXT("%s at frame %d (%s, expected %s)"), What, Frame, *Actual.ToString(), *Expected.ToString()), Actual.Equals(Expected, 0.01));
	};

	if (!Import(Request, RigPath, TEXT("Merge: Additive, weight 1")))
	{
		return false;
	}
	for (int32 Index = 0; Index < RangeFrames.Num(); ++Index)
	{
		CheckBox(TEXT("Additive adds the file's change to the target's Box"), Target, RangeFrames[Index], TargetBefore.FindRef(RangeFrames[Index]) + (SourceBox[Index] - SourceBox[0]));
	}
	CheckBox(TEXT("Additive: the end key keeps the target's value"), Target, RangeEnd, TargetBefore.FindRef(RangeEnd));
	CheckBox(TEXT("Additive: the key after the range doesn't move"), Target, 60, TargetBefore.FindRef(60));
	TestTrue(TEXT("Additive: MainSRT, left out by the filter, keeps its keys"), GetLocalLocation(LevelSequence, Target.ControlRig, MainSRT, 40).Equals(TargetMainSRTAt40, 0.01));
	TestEqual(TEXT("Additive: the section keeps its own weight"), TargetSection->Weight.GetNumKeys(), 0);

	FImportRequest HalfRequest = Request;
	HalfRequest.TargetBindings = { HalfTarget.Binding };
	HalfRequest.Options.Merge = EUSDAnimImportMerge::Replace;
	HalfRequest.Options.MergeWeight = 0.5f;
	if (!Import(HalfRequest, RigPath, TEXT("Merge: Replace, weight 0.5")))
	{
		return false;
	}
	for (int32 Index = 0; Index < RangeFrames.Num(); ++Index)
	{
		const FVector Before = HalfBefore.FindRef(RangeFrames[Index]);
		CheckBox(TEXT("Replace at weight 0.5 goes halfway to the file's Box"), HalfTarget, RangeFrames[Index], Before + (SourceBox[Index] - Before) * 0.5);
	}
	CheckBox(TEXT("Replace at weight 0.5: the end key keeps the target's value"), HalfTarget, RangeEnd, HalfBefore.FindRef(RangeEnd));
	CheckBox(TEXT("Replace at weight 0.5: the key after the range doesn't move"), HalfTarget, 60, HalfBefore.FindRef(60));

	FImportRequest MaskedRequest = Request;
	MaskedRequest.TargetBindings = { MaskedTarget.Binding };
	if (!Import(MaskedRequest, RigPath, TEXT("Merge: Additive")))
	{
		return false;
	}
	TestTrue(TEXT("A masked control is unmasked"), MaskedSection->GetControlNameMask(Box));
	for (const int32 Index : { 0, 2 })
	{
		CheckBox(TEXT("A masked control blends with its keys under the mask"), MaskedTarget, RangeFrames[Index], MaskedBefore.FindRef(RangeFrames[Index]) + (SourceBox[Index] - SourceBox[0]));
	}

	// An actor root: Import Relative moves the file by a constant, which Additive's change doesn't have
	KeyLocation(*SourceProp.Section, 0, 0, 0.0);
	KeyLocation(*SourceProp.Section, 0, 30, 30.0);
	for (const FPropActor* Prop : { &RelativeProp, &AbsoluteProp })
	{
		KeyLocation(*Prop->Section, 0, 0, 100.0);
		KeyLocation(*Prop->Section, 0, 60, 100.0);
	}
	for (const FPropActor* Prop : { &SourceProp, &RelativeProp, &AbsoluteProp })
	{
		Prop->Section->MarkAsChanged();
	}
	ExportRequest.Bindings = { SourceProp.Binding };
	if (!TestTrue(TEXT("The prop exports"), ExportToFile(ExportRequest, PropPath).bSuccess))
	{
		return false;
	}
	FImportRequest PropRequest;
	PropRequest.World = World;
	PropRequest.Sequence = LevelSequence;
	PropRequest.TargetBindings = { RelativeProp.Binding };
	PropRequest.Options.ImportTime = EUSDAnimImportTime::SpecifiedFrame;
	PropRequest.Options.SpecifiedFrame = FFrameNumber(10);
	PropRequest.Options.Merge = EUSDAnimImportMerge::Additive;
	PropRequest.Options.bImportRelative = true;
	if (!Import(PropRequest, PropPath, TEXT("Merge: Additive")))
	{
		return false;
	}
	PropRequest.TargetBindings = { AbsoluteProp.Binding };
	PropRequest.Options.bImportRelative = false;
	if (!Import(PropRequest, PropPath, TEXT("Merge: Additive")))
	{
		return false;
	}
	const TArray<double> SourceX = EvaluateLocation(*SourceProp.Section, 0, { 0, 15, LastFrame - 10 });
	const TArray<double> RelativeX = EvaluateLocation(*RelativeProp.Section, 0, { 10, 25, LastFrame });
	const TArray<double> AbsoluteX = EvaluateLocation(*AbsoluteProp.Section, 0, { 10, 25, LastFrame });
	TestTrue(TEXT("Import Relative makes no difference to Additive"), ValuesNearlyEqual(AbsoluteX, RelativeX));
	if (SourceX.Num() == 3)
	{
		TestTrue(TEXT("Additive adds the prop's change"), ValuesNearlyEqual({ 100.0 + SourceX[0], 100.0 + SourceX[1], 100.0 + SourceX[2] }, AbsoluteX));
	}

	// The source's Box follows ConstraintParent from frame 5 to 15 and switches to World at frame 10
	const TSharedPtr<ISequencer> Sequencer = ULevelSequenceEditorBlueprintLibrary::GetCurrentSequencer();
	TestTrue(TEXT("Sequencer is open"), Sequencer.IsValid());
	if (!Sequencer.IsValid())
	{
		return false;
	}
	Sequencer->SetGlobalTime(FFrameRate::TransformTime(FFrameTime(5), MovieScene->GetDisplayRate(), MovieScene->GetTickResolution()));
	UTickableConstraint* BoxConstraint = UControlRigSequencerEditorLibrary::AddConstraintBetween(World, ETransformConstraintType::Parent, Source.ControlRig, Box,
		ConstraintParent.Actor, NAME_None, true, EControlRigConstraintCreationTime::CurrentFrame);
	Constraints.Add(BoxConstraint);
	TestTrue(TEXT("Box's constraint is keyed off at frame 15"), BoxConstraint && UControlRigSequencerEditorLibrary::SetConstraintActiveKey(BoxConstraint, false, FFrameNumber(15)));
	TestTrue(TEXT("Switching the source's Box to World at frame 10 succeeds"), UControlRigSequencerEditorLibrary::SetControlRigSpace(LevelSequence, Source.ControlRig, Box,
		UControlRigSequencerEditorLibrary::GetWorldSpaceReferenceKey(), FFrameNumber(10)));
	ExportRequest.Bindings = { Source.Binding };
	if (!TestTrue(TEXT("The rig with a constraint and a space switch exports"), ExportToFile(ExportRequest, MixedPath).bSuccess))
	{
		return false;
	}
	// The mixed file's Box in world space at its frames 0, 5 and 15
	const TArray<FTransform> MixedBoxWorld = UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(LevelSequence, Source.ControlRig, Box,
		{ FFrameNumber(0), FFrameNumber(5), FFrameNumber(15) });
	for (const FRigActor* RigActor : { &SpaceTarget, &KeptSpaceTarget })
	{
		KeyLocalLocation(LevelSequence, RigActor->ControlRig, Box, 0, FVector(5.0, 0.0, 0.0));
		KeyLocalLocation(LevelSequence, RigActor->ControlRig, Box, 60, FVector(9.0, 0.0, 0.0));
	}
	TestTrue(TEXT("Switching the kept space target's Box to World at frame 25 succeeds"), UControlRigSequencerEditorLibrary::SetControlRigSpace(LevelSequence, KeptSpaceTarget.ControlRig, Box,
		UControlRigSequencerEditorLibrary::GetWorldSpaceReferenceKey(), FFrameNumber(25)));
	const FVector SpaceBoxAt10 = GetLocalLocation(LevelSequence, SpaceTarget.ControlRig, Box, 10);
	const FVector SpaceBoxAt60 = GetLocalLocation(LevelSequence, SpaceTarget.ControlRig, Box, 60);
	const TArray<FTransform> SpaceWorldBefore = UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(LevelSequence, SpaceTarget.ControlRig, Box, { FFrameNumber(15), FFrameNumber(25) });
	const TArray<FTransform> KeptWorldBefore = UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(LevelSequence, KeptSpaceTarget.ControlRig, Box, { FFrameNumber(15) });
	// Over a still parent, blending from baked data adds the file's world change since its first frame to the target's world pose
	const auto AddWorldChange = [](const TArray<FTransform>& Before, const TArray<FTransform>& FileWorld, const TArray<int32>& FileIndices)
	{
		TArray<FTransform> Expected;
		for (int32 Index = 0; Index < Before.Num() && FileIndices.IsValidIndex(Index) && FileWorld.IsValidIndex(FileIndices[Index]) && !FileWorld.IsEmpty(); ++Index)
		{
			Expected.Add(FTransform(Before[Index].GetLocation() + FileWorld[FileIndices[Index]].GetLocation() - FileWorld[0].GetLocation()));
		}
		return Expected;
	};

	// A preview entry whose label starts with Label, with the status and a detail containing Detail
	const auto CheckEntry = [this](const FUSDAnimResult& Result, const TCHAR* Label, EUSDAnimMatchStatus Status, const TCHAR* Detail)
	{
		const bool bFound = Result.Match.Entries.ContainsByPredicate([Label, Status, Detail](const FUSDAnimMatchEntry& Entry)
		{
			return Entry.Label.StartsWith(Label) && Entry.Status == Status && Entry.Detail.Contains(Detail);
		});
		if (!TestTrue(FString::Printf(TEXT("The preview has '%s' %s with '%s'"), Label, *UEnum::GetValueAsString(Status), Detail), bFound))
		{
			for (const FUSDAnimMatchEntry& Entry : Result.Match.Entries)
			{
				AddInfo(FString::Printf(TEXT("%d %s: %s, %s"), Entry.Depth, *Entry.Label, *UEnum::GetValueAsString(Entry.Status), *Entry.Detail));
			}
		}
	};

	// A file control in another space and under a constraint blends from baked data; the target keeps its spaces and gets no constraint
	FImportRequest SpaceRequest = Request;
	SpaceRequest.TargetBindings = { SpaceTarget.Binding };
	SpaceRequest.bPreviewOnly = true;
	const FUSDAnimResult SpacePreview = ImportFromFile(SpaceRequest, MixedPath);
	CheckEntry(SpacePreview, TEXT("Box ("), EUSDAnimMatchStatus::UsesBaked, TEXT("spaces"));
	CheckEntry(SpacePreview, TEXT("Spaces of Box"), EUSDAnimMatchStatus::Skipped, TEXT("kept: the merge blends"));
	CheckEntry(SpacePreview, TEXT("Constraint Box -> "), EUSDAnimMatchStatus::Skipped, TEXT("kept: the merge blends"));
	SpaceRequest.bPreviewOnly = false;
	if (!Import(SpaceRequest, MixedPath, TEXT("Merge: Additive")))
	{
		return false;
	}
	UMovieSceneControlRigParameterSection* SpaceSection = SpaceTarget.GetFirstSection();
	TestNotNull(TEXT("The space target's section"), SpaceSection);
	if (!SpaceSection)
	{
		return false;
	}
	TestFalse(TEXT("A blending merge keeps the target's spaces"), HasWorldSpaceKey(SpaceSection, Box));
	TestTrue(TEXT("A blending merge creates none of the file's constraints"), SpaceSection->GetConstraintsChannels().IsEmpty());
	CheckBox(TEXT("Blending from baked data: nothing jumps at the range start"), SpaceTarget, 10, SpaceBoxAt10);
	CheckBox(TEXT("Blending from baked data: the key after the range doesn't move"), SpaceTarget, 60, SpaceBoxAt60);
	{
		const TArray<FTransform> Expected = AddWorldChange(SpaceWorldBefore, MixedBoxWorld, { 1, 2 });
		const TArray<FTransform> Actual = UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(LevelSequence, SpaceTarget.ControlRig, Box, { FFrameNumber(15), FFrameNumber(25) });
		if (!TestTrue(TEXT("Blending from baked data adds the file's world change inside the range"), LocationsNearlyEqual(Expected, Actual)))
		{
			AddInfo(FString::Printf(TEXT("Expected %s; got %s"), *DescribeLocations(Expected), *DescribeLocations(Actual)));
		}
	}

	// A target control in another space inside the range blends from baked data and keeps its space switch
	FImportRequest KeptRequest = Request;
	KeptRequest.TargetBindings = { KeptSpaceTarget.Binding };
	KeptRequest.bPreviewOnly = true;
	CheckEntry(ImportFromFile(KeptRequest, RigPath), TEXT("Box ("), EUSDAnimMatchStatus::UsesBaked, TEXT("target"));
	KeptRequest.bPreviewOnly = false;
	if (!Import(KeptRequest, RigPath, TEXT("Merge: Additive")))
	{
		return false;
	}
	TestTrue(TEXT("A blending merge keeps the target's World switch"), HasWorldSpaceKey(KeptSpaceTarget.GetFirstSection(), Box));
	{
		const TArray<FTransform> Expected = AddWorldChange(KeptWorldBefore, RigFileBoxWorld, { 1 });
		const TArray<FTransform> Actual = UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(LevelSequence, KeptSpaceTarget.ControlRig, Box, { FFrameNumber(15) });
		if (!TestTrue(TEXT("Before its World switch, the kept space target's Box adds the file's world change"), LocationsNearlyEqual(Expected, Actual)))
		{
			AddInfo(FString::Printf(TEXT("Expected %s; got %s"), *DescribeLocations(Expected), *DescribeLocations(Actual)));
		}
	}

	// The source prop is attached to AttachParent from frame 10 to 20, and the target props to it from frame 5 to 15
	const auto ToTicks = [MovieScene](int32 Frame)
	{
		return FFrameRate::TransformTime(FFrameTime(Frame), MovieScene->GetDisplayRate(), MovieScene->GetTickResolution()).RoundToFrame();
	};
	const auto AttachToParent = [MovieScene, &ToTicks, &AttachParent](const FPropActor& Attached, int32 StartFrame, int32 EndFrame)
	{
		UMovieScene3DAttachTrack* Track = MovieScene->AddTrack<UMovieScene3DAttachTrack>(Attached.Binding);
		return Track && Track->AddConstraint(ToTicks(StartFrame), (ToTicks(EndFrame) - ToTicks(StartFrame)).Value, NAME_None, NAME_None,
			UE::MovieScene::FRelativeObjectBindingID(AttachParent.Binding));
	};
	const TArray<TRange<FFrameNumber>> TargetAttachRanges = { TRange<FFrameNumber>(ToTicks(5), ToTicks(15)) };
	if (!TestTrue(TEXT("The props are attached to AttachParent"), AttachToParent(SourceProp, 10, 20) && AttachToParent(AttachedProp, 5, 15) && AttachToParent(BakedProp, 5, 15)))
	{
		return false;
	}
	for (const FPropActor* Prop : { &AttachedProp, &BakedProp })
	{
		KeyLocation(*Prop->Section, 0, 0, 500.0);
		KeyLocation(*Prop->Section, 0, 60, 600.0);
		Prop->Section->MarkAsChanged();
	}
	ExportRequest.Bindings = { SourceProp.Binding, AttachParent.Binding };
	FExportRequest NoTransformsRequest = ExportRequest;
	NoTransformsRequest.Options.bExportTransforms = false;
	if (!TestTrue(TEXT("The attached prop exports without component transforms"), ExportToFile(NoTransformsRequest, AttachPath).bSuccess)
		|| !TestTrue(TEXT("The attached prop exports"), ExportToFile(ExportRequest, AttachBakedPath).bSuccess))
	{
		return false;
	}

	// Review Focus 5: an attached component without baked transforms can't blend, and keeps its keys and attach section
	FImportRequest AttachRequest = PropRequest;
	AttachRequest.TargetBindings = { AttachedProp.Binding, AttachParent.Binding };
	AttachRequest.bPreviewOnly = true;
	const FUSDAnimResult AttachPreview = ImportFromFile(AttachRequest, AttachPath);
	CheckEntry(AttachPreview, TEXT("Attach to "), EUSDAnimMatchStatus::Skipped, TEXT("kept: the merge blends"));
	CheckEntry(AttachPreview, TEXT("Transform"), EUSDAnimMatchStatus::Skipped, TEXT("can't blend: no baked data"));
	AttachRequest.bPreviewOnly = false;
	const TArray<double> AttachedBefore = EvaluateLocation(*AttachedProp.Section, 0, { 20, 60 });
	AttachedProp.Section->SetMask(FMovieSceneTransformMask(EMovieSceneTransformChannel::Translation));
	if (!Import(AttachRequest, AttachPath, TEXT("Merge: Additive")))
	{
		return false;
	}
	TestTrue(TEXT("A component that can't blend keeps its keys"), ValuesNearlyEqual(AttachedBefore, EvaluateLocation(*AttachedProp.Section, 0, { 20, 60 })));
	TestTrue(TEXT("A blending merge keeps the target's attach section"), GetAttachRanges(*MovieScene, AttachedProp.Binding) == TargetAttachRanges);
	TestTrue(TEXT("A component that can't blend keeps its transform mask"), AttachedProp.Section->GetMask().GetChannels() == EMovieSceneTransformChannel::Translation);

	// With baked transforms, the attached component blends from them and still keeps its attach section
	FImportRequest BakedRequest = PropRequest;
	BakedRequest.TargetBindings = { BakedProp.Binding, AttachParent.Binding };
	BakedRequest.bPreviewOnly = true;
	CheckEntry(ImportFromFile(BakedRequest, AttachBakedPath), TEXT("Transform"), EUSDAnimMatchStatus::UsesBaked, TEXT("attach"));
	BakedRequest.bPreviewOnly = false;
	if (!Import(BakedRequest, AttachBakedPath, TEXT("Merge: Additive")))
	{
		return false;
	}
	TestTrue(TEXT("Blending from baked transforms keeps the target's attach section"), GetAttachRanges(*MovieScene, BakedProp.Binding) == TargetAttachRanges);

	// A binding without an Attach track gets none when the merge keeps every file attach section out
	KeyLocation(*UnattachedProp.Section, 0, 0, 500.0);
	KeyLocation(*UnattachedProp.Section, 0, 60, 600.0);
	UnattachedProp.Section->MarkAsChanged();
	FImportRequest UnattachedRequest = PropRequest;
	UnattachedRequest.TargetBindings = { UnattachedProp.Binding, AttachParent.Binding };
	UnattachedRequest.bPreviewOnly = true;
	const FUSDAnimResult UnattachedPreview = ImportFromFile(UnattachedRequest, AttachBakedPath);
	TestTrue(TEXT("The preview keeps the Attach track out"), UnattachedPreview.Match.Entries.ContainsByPredicate([](const FUSDAnimMatchEntry& Entry)
	{
		return Entry.Label == TEXT("Attach") && Entry.Status == EUSDAnimMatchStatus::Skipped;
	}));
	UnattachedRequest.bPreviewOnly = false;
	if (!Import(UnattachedRequest, AttachBakedPath, TEXT("Merge: Additive")))
	{
		return false;
	}
	TestNull(TEXT("A blending merge that keeps every attach section creates no Attach track"), MovieScene->FindTrack<UMovieScene3DAttachTrack>(UnattachedProp.Binding));
	return true;
#else
	return true;
#endif // USE_USD_SDK
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDImportRelativeAnchorTest,
	"Plugins.SequencerAnimUSD.Import.RelativeAnchor",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

/**
 * Imports a BasicControls walk at frame 10 onto targets turned 90 degrees, relative to MainSRT or Box: details, warnings, the anchor by name, selection,
 * map and filter, and controls keyed from baked data for spaces, constraints and tilts, with Insert, Replace and Additive.
 */
bool FSequencerAnimUSDImportRelativeAnchorTest::RunTest(const FString& Parameters)
{
#if USE_USD_SDK
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests::ImportTestsPrivate;

	USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Game/Tests/Animation/ControlRig/BasicIKChain.BasicIKChain"), nullptr, LOAD_NoWarn | LOAD_Quiet);
	UObject* Rig = LoadObject<UObject>(nullptr, TEXT("/Game/Animation/ControlRig/BasicControls_CtrlRig.BasicControls_CtrlRig"), nullptr, LOAD_NoWarn | LOAD_Quiet);
	if (!Mesh || !Rig)
	{
		AddWarning(TEXT("The BasicIKChain mesh and BasicControls_CtrlRig do not load; skipping"));
		return true;
	}
	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	TestNotNull(TEXT("Editor world"), World);
	if (!World)
	{
		return false;
	}
	const Tests::FEditorWorldDirtyGuard DirtyGuard(World);
	ULevelSequence* PreviousSequence = ULevelSequenceEditorBlueprintLibrary::GetCurrentLevelSequence();
	// FControlRigEditMode::ModeName, which adding a Control Rig track turns on
	const FEditorModeID AnimationMode(TEXT("EditMode.ControlRig"));
	const bool bAnimationModeWasActive = GLevelEditorModeTools().IsModeActive(AnimationMode);

	// Sequencer edits the sequence as an asset, so it lives in a package
	UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Game/Automation/SequencerAnimUSD/%s/Sequence"), *FGuid::NewGuid().ToString()));
	const TStrongObjectPtr<ULevelSequence> Sequence(NewObject<ULevelSequence>(Package, TEXT("Sequence"), RF_Public | RF_Standalone | RF_Transactional));
	Sequence->Initialize();
	UMovieScene* MovieScene = Sequence->GetMovieScene();
	MovieScene->SetDisplayRate(FFrameRate(30, 1));
	MovieScene->SetPlaybackRange(FFrameNumber(0), MovieScene->GetTickResolution().AsFrameNumber(4.0).Value);
	ULevelSequence* LevelSequence = Sequence.Get();

	// The rig actors the test spawns, within the reserved size
	TArray<FRigActor> RigActors;
	RigActors.Reserve(32);
	FPropActor Prop = SpawnPropActor(*World, *Sequence, TEXT("USDAnimAnchorProp"));
	TArray<TWeakObjectPtr<UTickableConstraint>> Constraints;
	const FString RigPath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDAnchorRig-"), TEXT(".usda"));
	const FString NoBakePath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDAnchorNoBake-"), TEXT(".usda"));
	const FString BoxWorldPath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDAnchorBoxWorld-"), TEXT(".usda"));
	const TArray<FString> Paths = { RigPath, NoBakePath, BoxWorldPath };
	ON_SCOPE_EXIT
	{
		for (const TWeakObjectPtr<UTickableConstraint>& Constraint : Constraints)
		{
			if (UTickableConstraint* Live = Constraint.Get())
			{
				UConstraintsScriptingLibrary::RemoveThisConstraint(World, Live);
			}
		}
		ULevelSequenceEditorBlueprintLibrary::CloseLevelSequence();
		if (PreviousSequence)
		{
			ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(PreviousSequence);
		}
		if (!bAnimationModeWasActive && GLevelEditorModeTools().IsModeActive(AnimationMode))
		{
			GLevelEditorModeTools().DeactivateMode(AnimationMode);
		}
		for (const FRigActor& RigActor : RigActors)
		{
			if (RigActor.ControlRig)
			{
				RigActor.ControlRig->ClearControlSelection();
			}
			if (RigActor.Actor)
			{
				World->DestroyActor(RigActor.Actor);
			}
		}
		if (Prop.Actor)
		{
			World->DestroyActor(Prop.Actor);
		}
		Sequence->ClearFlags(RF_Public | RF_Standalone);
		Package->SetDirtyFlag(false);
		for (const FString& Path : Paths)
		{
			IFileManager::Get().Delete(*Path);
		}
	};
	if (!TestTrue(TEXT("The prop spawned"), Prop.Actor != nullptr))
	{
		return false;
	}
	if (!TestTrue(TEXT("The sequence opens in Sequencer"), ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(LevelSequence)))
	{
		return false;
	}
	// Moves the playhead; poses are read at other frames
	const auto MovePlayhead = [MovieScene](int32 Frame)
	{
		if (const TSharedPtr<ISequencer> Sequencer = ULevelSequenceEditorBlueprintLibrary::GetCurrentSequencer())
		{
			Sequencer->SetGlobalTime(FFrameRate::TransformTime(FFrameTime(Frame), MovieScene->GetDisplayRate(), MovieScene->GetTickResolution()));
		}
	};
	MovePlayhead(100);

	const FName MainSRT(TEXT("MainSRT"));
	const FName Box(TEXT("Box"));
	const auto GetLocal = [LevelSequence](const FRigActor& RigActor, FName Control, int32 Frame)
	{
		switch (GetControlType(*RigActor.ControlRig, Control))
		{
		case ERigControlType::EulerTransform:
			return UControlRigSequencerEditorLibrary::GetLocalControlRigEulerTransform(LevelSequence, RigActor.ControlRig, Control, FFrameNumber(Frame)).ToFTransform();
		case ERigControlType::Transform:
			return UControlRigSequencerEditorLibrary::GetLocalControlRigTransform(LevelSequence, RigActor.ControlRig, Control, FFrameNumber(Frame));
		case ERigControlType::TransformNoScale:
			return UControlRigSequencerEditorLibrary::GetLocalControlRigTransformNoScale(LevelSequence, RigActor.ControlRig, Control, FFrameNumber(Frame)).ToFTransform();
		default:
			return FTransform::Identity;
		}
	};
	const auto KeyLocal = [LevelSequence](const FRigActor& RigActor, FName Control, int32 Frame, const FTransform& Transform)
	{
		switch (GetControlType(*RigActor.ControlRig, Control))
		{
		case ERigControlType::EulerTransform:
			UControlRigSequencerEditorLibrary::SetLocalControlRigEulerTransform(LevelSequence, RigActor.ControlRig, Control, FFrameNumber(Frame), FEulerTransform(Transform));
			break;
		case ERigControlType::Transform:
			UControlRigSequencerEditorLibrary::SetLocalControlRigTransform(LevelSequence, RigActor.ControlRig, Control, FFrameNumber(Frame), Transform);
			break;
		case ERigControlType::TransformNoScale:
			UControlRigSequencerEditorLibrary::SetLocalControlRigTransformNoScale(LevelSequence, RigActor.ControlRig, Control, FFrameNumber(Frame), FTransformNoScale(Transform));
			break;
		default:
			break;
		}
	};
	// A control's global transform in its rig's space at a display frame
	const auto RigGlobal = [LevelSequence](const FRigActor& RigActor, FName Control, int32 Frame)
	{
		const FTransform ControlWorld = UControlRigSequencerEditorLibrary::GetControlRigWorldTransform(LevelSequence, RigActor.ControlRig, Control, FFrameNumber(Frame));
		const FTransform ComponentWorld = UControlRigSequencerEditorLibrary::GetSkeletalMeshComponentWorldTransform(LevelSequence, RigActor.Actor->GetSkeletalMeshComponent(), FFrameNumber(Frame));
		return ControlWorld.GetRelativeTransform(ComponentWorld);
	};
	const auto Rigid = [](const FTransform& Transform)
	{
		return FTransform(Transform.GetRotation(), Transform.GetLocation());
	};
	const auto CheckPose = [this](const FString& What, const FTransform& Actual, const FTransform& Expected)
	{
		TestTrue(FString::Printf(TEXT("%s: location %s, expected %s"), *What, *Actual.GetLocation().ToString(), *Expected.GetLocation().ToString()),
			Actual.GetLocation().Equals(Expected.GetLocation(), 0.01));
		TestTrue(FString::Printf(TEXT("%s: rotation %s, expected %s"), *What, *Actual.Rotator().ToString(), *Expected.Rotator().ToString()),
			FMath::RadiansToDegrees(Actual.GetRotation().GetNormalized().AngularDistance(Expected.GetRotation().GetNormalized())) <= 0.01);
	};
	const auto AddRigActor = [this, World, &Sequence, Mesh, Rig, &RigActors](const TCHAR* Label, bool bWithTrack) -> FRigActor*
	{
		if (RigActors.Num() == RigActors.Max())
		{
			AddError(TEXT("Too many rig actors for the reserved array"));
			return nullptr;
		}
		FRigActor& RigActor = RigActors.Add_GetRef(SpawnRigActor(*World, *Sequence, *Mesh, Label));
		if (bWithTrack)
		{
			AddRigTrack(*World, *Sequence, *Rig, RigActor);
		}
		if (!RigActor.Actor || (bWithTrack && !RigActor.ControlRig))
		{
			AddError(FString::Printf(TEXT("Rig actor '%s' couldn't be set up"), Label));
			return nullptr;
		}
		return &RigActor;
	};
	const FTransform Turned(FRotator(0.0, 90.0, 0.0), FVector(100.0, 50.0, 0.0));
	const auto AddTarget = [&AddRigActor, &KeyLocal, &GetLocal, &CheckPose, MainSRT, &Turned](const TCHAR* Label) -> FRigActor*
	{
		FRigActor* Target = AddRigActor(Label, true);
		if (Target)
		{
			KeyLocal(*Target, MainSRT, 0, Turned);
			CheckPose(FString::Printf(TEXT("%s MainSRT is keyed"), Label), GetLocal(*Target, MainSRT, 10), Turned);
		}
		return Target;
	};
	const auto Import = [World, LevelSequence](const FRigActor& Target, const FString& Path, TFunctionRef<void(FUSDAnimImportOptions&)> Configure, bool bPreview)
	{
		FImportRequest Request;
		Request.World = World;
		Request.Sequence = LevelSequence;
		Request.TargetBindings = { Target.Binding };
		Request.Options.ImportTime = EUSDAnimImportTime::SpecifiedFrame;
		Request.Options.SpecifiedFrame = FFrameNumber(10);
		Request.Options.bImportRelative = false;
		Request.bPreviewOnly = bPreview;
		Configure(Request.Options);
		return ImportFromFile(Request, Path);
	};
	const auto AnchorMainSRT = [MainSRT](FUSDAnimImportOptions& Options)
	{
		Options.RelativeAnchor = MainSRT;
	};
	const auto HasDetail = [](const FUSDAnimResult& Result, const FString& Label, const FString& Text)
	{
		return Result.Match.Entries.ContainsByPredicate([&Label, &Text](const FUSDAnimMatchEntry& Entry)
		{
			return (Label.IsEmpty() || Entry.Label.Contains(Label)) && Entry.Detail.Contains(Text);
		});
	};
	const auto HasStatus = [](const FUSDAnimResult& Result, const FString& Label, EUSDAnimMatchStatus Status, const FString& Text)
	{
		return Result.Match.Entries.ContainsByPredicate([&Label, Status, &Text](const FUSDAnimMatchEntry& Entry)
		{
			return Entry.Depth == 4 && Entry.Label.Contains(Label) && Entry.Status == Status && Entry.Detail.Contains(Text);
		});
	};
	const auto HasWarning = [](const FUSDAnimResult& Result, const FString& Text)
	{
		return Result.Messages.Warnings.ContainsByPredicate([&Text](const FString& Warning)
		{
			return Warning.Contains(Text);
		});
	};
	// Logs the result's report entries and warnings when a check failed
	const auto DumpOnFailure = [this](bool bPassed, const FUSDAnimResult& Result)
	{
		if (bPassed)
		{
			return;
		}
		for (const FUSDAnimMatchEntry& Entry : Result.Match.Entries)
		{
			AddInfo(FString::Printf(TEXT("Entry %d %s [%s] %s"), Entry.Depth, *Entry.Label,
				*StaticEnum<EUSDAnimMatchStatus>()->GetNameStringByValue(static_cast<int64>(Entry.Status)), *Entry.Detail));
		}
		for (const FString& Warning : Result.Messages.Warnings)
		{
			AddInfo(FString::Printf(TEXT("Warning %s"), *Warning));
		}
	};

	// The sources: MainSRT walks 300 cm along X from frame 0 to 30, with Box 10 cm ahead of it; one switches Box to World at frame 15
	FRigActor* Source = AddRigActor(TEXT("USDAnimAnchorSource"), true);
	FRigActor* BoxWorldSource = AddRigActor(TEXT("USDAnimAnchorBoxWorldSource"), true);
	if (!Source || !BoxWorldSource)
	{
		AddError(TEXT("The source rig actors spawned with their tracks"));
		return false;
	}
	if (!TestTrue(TEXT("BasicControls_CtrlRig has MainSRT and Box transform controls"),
		IsTransformControl(GetControlType(*Source->ControlRig, MainSRT)) && IsTransformControl(GetControlType(*Source->ControlRig, Box))))
	{
		return false;
	}
	for (const FRigActor* RigActor : { Source, BoxWorldSource })
	{
		KeyLocal(*RigActor, MainSRT, 0, FTransform::Identity);
		KeyLocal(*RigActor, MainSRT, 30, FTransform(FVector(300.0, 0.0, 0.0)));
		KeyLocal(*RigActor, Box, 0, FTransform(FVector(10.0, 0.0, 0.0)));
		KeyLocal(*RigActor, Box, 30, FTransform(FVector(10.0, 0.0, 0.0)));
	}
	const FRigElementKey WorldSpace = UControlRigSequencerEditorLibrary::GetWorldSpaceReferenceKey();
	const auto HasSpaceKey = [LevelSequence](const FRigActor& RigActor, FName Control, const FRigElementKey& Space)
	{
		return UControlRigSequencerEditorLibrary::GetControlRigSpaceKeys(LevelSequence, RigActor.ControlRig, Control).ContainsByPredicate([&Space](const FControlRigSpaceKey& Key)
		{
			return Key.Space == Space;
		});
	};
	TestTrue(TEXT("Box switches to World at frame 15"), UControlRigSequencerEditorLibrary::SetControlRigSpace(LevelSequence, BoxWorldSource->ControlRig, Box, WorldSpace, FFrameNumber(15)));
	TestTrue(TEXT("Box has a World space key"), HasSpaceKey(*BoxWorldSource, Box, WorldSpace));
	const auto Export = [this, World, LevelSequence](const FRigActor& RigActor, const FString& Path, bool bBakeControls)
	{
		FExportRequest ExportRequest;
		ExportRequest.World = World;
		ExportRequest.Sequence = LevelSequence;
		ExportRequest.Bindings = { RigActor.Binding };
		ExportRequest.Options.bBakeControls = bBakeControls;
		ExportRequest.Options.bUseCustomFrameRange = true;
		ExportRequest.Options.StartFrame = FFrameNumber(0);
		ExportRequest.Options.EndFrame = FFrameNumber(30);
		return TestTrue(FString::Printf(TEXT("%s exports"), *FPaths::GetCleanFilename(Path)), ExportToFile(ExportRequest, Path).bSuccess);
	};
	if (!Export(*Source, RigPath, true) || !Export(*Source, NoBakePath, false) || !Export(*BoxWorldSource, BoxWorldPath, true))
	{
		return false;
	}
	// The move a target's anchor at frame 10 gives the source's poses, as the marking menu's relative paste computes it
	const auto MoveFor = [&RigGlobal, &Rigid](const FRigActor& FileSource, FName Anchor, const FTransform& TargetAnchor)
	{
		return Rigid(RigGlobal(FileSource, Anchor, 0)).Inverse() * Rigid(TargetAnchor);
	};

	// P1: the preview names the anchor and the move
	if (FRigActor* Target = AddTarget(TEXT("USDAnimAnchorP1")))
	{
		const FUSDAnimResult Preview = Import(*Target, RigPath, AnchorMainSRT, true);
		DumpOnFailure(TestTrue(TEXT("P1 the track's detail names the anchor's move"),
			HasDetail(Preview, FString(), TEXT("relative to MainSRT: moved")) && HasDetail(Preview, FString(), TEXT("turned 90.0 degrees"))), Preview);
	}
	// P2: an anchor the rig doesn't have
	if (FRigActor* Target = AddTarget(TEXT("USDAnimAnchorP2")))
	{
		const FUSDAnimResult Result = Import(*Target, RigPath, [](FUSDAnimImportOptions& Options)
		{
			Options.RelativeAnchor = TEXT("NoSuchControl");
		}, false);
		TestTrue(TEXT("P2 warns of the missing anchor"), HasWarning(Result, TEXT("isn't imported relative to its anchor: the rig has no control 'NoSuchControl'")));
		CheckPose(TEXT("P2 MainSRT keeps the file's pose"), RigGlobal(*Target, MainSRT, 40), RigGlobal(*Source, MainSRT, 30));
	}
	// P3: a file without baked controls
	if (FRigActor* Target = AddTarget(TEXT("USDAnimAnchorP3")))
	{
		TestTrue(TEXT("P3 warns of the missing baked data"), HasWarning(Import(*Target, NoBakePath, AnchorMainSRT, false), TEXT("the file has no baked transform for 'MainSRT'")));
	}
	// P4: a track the import creates
	if (FRigActor* Target = AddRigActor(TEXT("USDAnimAnchorP4"), false))
	{
		TestTrue(TEXT("P4 warns that there is no pose to start from"), HasWarning(Import(*Target, RigPath, AnchorMainSRT, false), TEXT("the import creates the track, so there is no pose to start from")));
	}
	// P5: the selection picks the anchor; a rig without a selection isn't relative (Review Focus 3)
	if (FRigActor* Target = AddTarget(TEXT("USDAnimAnchorP5")))
	{
		Target->ControlRig->SelectControl(MainSRT, true);
		const FUSDAnimResult Result = Import(*Target, RigPath, [](FUSDAnimImportOptions& Options)
		{
			Options.bRelativeToSelectedControl = true;
		}, true);
		TestTrue(TEXT("P5 the selected control is the anchor"), HasDetail(Result, FString(), TEXT("relative to MainSRT")));
		Target->ControlRig->ClearControlSelection();
	}
	if (FRigActor* Target = AddTarget(TEXT("USDAnimAnchorP5None")))
	{
		Target->ControlRig->ClearControlSelection();
		const FUSDAnimResult Result = Import(*Target, RigPath, [](FUSDAnimImportOptions& Options)
		{
			Options.bRelativeToSelectedControl = true;
		}, false);
		TestTrue(TEXT("P5 warns that no control is selected"), HasWarning(Result, TEXT("no control is selected")));
		CheckPose(TEXT("P5 MainSRT keeps the file's pose"), RigGlobal(*Target, MainSRT, 40), RigGlobal(*Source, MainSRT, 30));
	}
	// P6: the anchor through the control name map (Review Focus 1)
	if (FRigActor* Target = AddTarget(TEXT("USDAnimAnchorP6")))
	{
		FUSDAnimFile File;
		FUSDAnimMessages ReadMessages;
		if (TestTrue(TEXT("P6 the file reads"), ReadFile(RigPath, File, ReadMessages)))
		{
			// The file's Box is named BoxFile, in its sections and its baked data
			for (FUSDAnimCharacter& Character : File.Characters)
			{
				for (FUSDAnimComponent& Component : Character.Components)
				{
					for (FUSDAnimTrack& Track : Component.Tracks)
					{
						for (FUSDAnimSection& Section : Track.Sections)
						{
							for (FUSDAnimControl& Control : Section.Controls)
							{
								if (Control.Name == TEXT("Box"))
								{
									Control.Name = TEXT("BoxFile");
									for (FUSDAnimChannel& Channel : Control.Channels)
									{
										Channel.Name = Channel.Name.Replace(TEXT("Box."), TEXT("BoxFile."));
									}
								}
							}
						}
					}
					for (FUSDAnimBakedRig& BakedRig : Component.BakedRigs)
					{
						for (FUSDAnimBakedControl& Baked : BakedRig.Controls)
						{
							Baked.Name = Baked.Name == TEXT("Box") ? FString(TEXT("BoxFile")) : Baked.Name;
						}
					}
				}
			}
			FImportRequest Request;
			Request.World = World;
			Request.Sequence = LevelSequence;
			Request.TargetBindings = { Target->Binding };
			Request.Options.ImportTime = EUSDAnimImportTime::SpecifiedFrame;
			Request.Options.SpecifiedFrame = FFrameNumber(10);
			Request.Options.bImportRelative = false;
			Request.Options.RelativeAnchor = Box;
			Request.Options.ControlNameMap.Add(FName(TEXT("BoxFile")), Box);
			Request.bPreviewOnly = true;
			TestTrue(TEXT("P6 the mapped anchor moves the rig"), HasDetail(ImportFile(Request, File), FString(), TEXT("relative to Box: moved")));
		}
	}
	// P7: a source range starting mid-file (Review Focus 2)
	if (FRigActor* Target = AddTarget(TEXT("USDAnimAnchorP7")))
	{
		const FTransform Before = RigGlobal(*Target, MainSRT, 10);
		const FUSDAnimResult Result = Import(*Target, RigPath, [MainSRT](FUSDAnimImportOptions& Options)
		{
			Options.RelativeAnchor = MainSRT;
			Options.bUseSourceRange = true;
			Options.SourceStartFrame = FFrameNumber(10);
			Options.SourceEndFrame = FFrameNumber(30);
		}, false);
		DumpOnFailure(TestTrue(TEXT("P7 imports"), Result.bSuccess), Result);
		CheckPose(TEXT("P7 MainSRT starts where it stood"), RigGlobal(*Target, MainSRT, 10), Before);
	}
	// P8: back onto the exported pose there is no move, and Replace leaves the keys as they were
	{
		const TArray<FTransform> Before = { RigGlobal(*Source, MainSRT, 0), RigGlobal(*Source, MainSRT, 15), RigGlobal(*Source, MainSRT, 30) };
		const FUSDAnimResult Result = Import(*Source, RigPath, [MainSRT](FUSDAnimImportOptions& Options)
		{
			Options.RelativeAnchor = MainSRT;
			Options.SpecifiedFrame = FFrameNumber(0);
			Options.Merge = EUSDAnimImportMerge::Replace;
		}, false);
		DumpOnFailure(TestTrue(TEXT("P8 no move"), HasDetail(Result, FString(), TEXT("relative to MainSRT: no move"))), Result);
		CheckPose(TEXT("P8 frame 0"), RigGlobal(*Source, MainSRT, 0), Before[0]);
		CheckPose(TEXT("P8 frame 15"), RigGlobal(*Source, MainSRT, 15), Before[1]);
		CheckPose(TEXT("P8 frame 30"), RigGlobal(*Source, MainSRT, 30), Before[2]);
	}

	// R1: the walk turns with the target and goes along Y from where MainSRT stands; Box keeps the file's keys
	if (FRigActor* Target = AddTarget(TEXT("USDAnimAnchorR1")))
	{
		const FTransform Move = MoveFor(*Source, MainSRT, RigGlobal(*Target, MainSRT, 10));
		const FTransform Before = RigGlobal(*Target, MainSRT, 10);
		const FUSDAnimResult Result = Import(*Target, RigPath, AnchorMainSRT, false);
		CheckPose(TEXT("R1 MainSRT at frame 10"), RigGlobal(*Target, MainSRT, 10), Before);
		CheckPose(TEXT("R1 MainSRT at frame 25"), RigGlobal(*Target, MainSRT, 25), RigGlobal(*Source, MainSRT, 15) * Move);
		CheckPose(TEXT("R1 MainSRT at frame 40"), RigGlobal(*Target, MainSRT, 40), RigGlobal(*Source, MainSRT, 30) * Move);
		CheckPose(TEXT("R1 Box at frame 40"), RigGlobal(*Target, Box, 40), RigGlobal(*Source, Box, 30) * Move);
		DumpOnFailure(TestTrue(TEXT("R1 MainSRT is rewritten"), HasStatus(Result, TEXT("MainSRT"), EUSDAnimMatchStatus::Matched, TEXT("relative: moved"))), Result);
		TestFalse(TEXT("R1 Box keeps the file's keys"), HasDetail(Result, TEXT("Box"), TEXT("relative:")));
	}
	// R2, R3: Box as the anchor, by name and as the last selected control
	for (const bool bBySelection : { false, true })
	{
		FRigActor* Target = AddTarget(bBySelection ? TEXT("USDAnimAnchorR3") : TEXT("USDAnimAnchorR2"));
		if (!Target)
		{
			continue;
		}
		KeyLocal(*Target, Box, 0, FTransform(FVector(20.0, 0.0, 0.0)));
		const FTransform Before = RigGlobal(*Target, Box, 10);
		const FTransform Move = MoveFor(*Source, Box, Before);
		if (bBySelection)
		{
			Target->ControlRig->SelectControl(MainSRT, true);
			Target->ControlRig->SelectControl(Box, true);
		}
		Import(*Target, RigPath, [bBySelection, Box](FUSDAnimImportOptions& Options)
		{
			Options.RelativeAnchor = bBySelection ? FName() : Box;
			Options.bRelativeToSelectedControl = bBySelection;
		}, false);
		Target->ControlRig->ClearControlSelection();
		const FString Case = bBySelection ? TEXT("R3") : TEXT("R2");
		CheckPose(Case + TEXT(" Box starts where it stood"), RigGlobal(*Target, Box, 10), Before);
		CheckPose(Case + TEXT(" MainSRT at frame 40"), RigGlobal(*Target, MainSRT, 40), RigGlobal(*Source, MainSRT, 30) * Move);
	}
	// R4: Box switched to World in the file is keyed from baked data, moved
	if (FRigActor* Target = AddTarget(TEXT("USDAnimAnchorR4")))
	{
		const FTransform Move = MoveFor(*BoxWorldSource, MainSRT, RigGlobal(*Target, MainSRT, 10));
		const FUSDAnimResult Result = Import(*Target, BoxWorldPath, AnchorMainSRT, false);
		DumpOnFailure(TestTrue(TEXT("R4 Box uses baked data"), HasStatus(Result, TEXT("Box"), EUSDAnimMatchStatus::UsesBaked, TEXT("relative: keyed from baked data"))), Result);
		CheckPose(TEXT("R4 Box at frame 35"), RigGlobal(*Target, Box, 35), RigGlobal(*BoxWorldSource, Box, 25) * Move);
	}
	// R6: a constraint of the target's own holds MainSRT through the gap, so its keys there stay the file's
	if (FRigActor* Target = AddTarget(TEXT("USDAnimAnchorR6")))
	{
		MovePlayhead(0);
		UTickableConstraint* Held = UControlRigSequencerEditorLibrary::AddConstraintBetween(World, ETransformConstraintType::Parent, Target->ControlRig, MainSRT,
			Prop.Actor, NAME_None, true, EControlRigConstraintCreationTime::CurrentFrame);
		Constraints.Add(Held);
		MovePlayhead(100);
		if (TestNotNull(TEXT("R6 the target's constraint"), Held))
		{
			const FUSDAnimResult Result = Import(*Target, RigPath, AnchorMainSRT, false);
			for (const int32 Frame : { 15, 25 })
			{
				const FVector Actual = GetLocalLocation(LevelSequence, Target->ControlRig, MainSRT, Frame);
				const FVector Expected = GetLocalLocation(LevelSequence, Source->ControlRig, MainSRT, Frame - 10);
				DumpOnFailure(TestTrue(FString::Printf(TEXT("R6 MainSRT keeps the file's value at frame %d: %s, expected %s"), Frame, *Actual.ToString(), *Expected.ToString()),
					Actual.Equals(Expected, 0.01)), Result);
			}
		}
	}
	// R7, R8: a tilted target needs baked keys; without Sequencer open the track isn't relative
	for (const bool bClosed : { false, true })
	{
		FRigActor* Target = AddRigActor(bClosed ? TEXT("USDAnimAnchorR8") : TEXT("USDAnimAnchorR7"), true);
		if (!Target)
		{
			continue;
		}
		const FTransform Tilted(FRotator(30.0, 90.0, 0.0), FVector(100.0, 50.0, 0.0));
		KeyLocal(*Target, MainSRT, 0, Tilted);
		CheckPose(bClosed ? TEXT("R8 MainSRT is keyed") : TEXT("R7 MainSRT is keyed"), GetLocal(*Target, MainSRT, 10), Tilted);
		const FTransform Move = MoveFor(*Source, MainSRT, RigGlobal(*Target, MainSRT, 10));
		if (bClosed)
		{
			ULevelSequenceEditorBlueprintLibrary::CloseLevelSequence();
		}
		const FUSDAnimResult Result = Import(*Target, RigPath, AnchorMainSRT, false);
		if (bClosed)
		{
			ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(LevelSequence);
			MovePlayhead(100);
			DumpOnFailure(TestTrue(TEXT("R8 warns that baked keys need Sequencer"),
				HasWarning(Result, TEXT("control 'MainSRT' would be keyed from baked data, but keying baked transforms needs the sequence open in Sequencer"))), Result);
			CheckPose(TEXT("R8 MainSRT keeps the file's pose"), RigGlobal(*Target, MainSRT, 40), RigGlobal(*Source, MainSRT, 30));
		}
		else
		{
			DumpOnFailure(TestTrue(TEXT("R7 MainSRT uses baked data"), HasStatus(Result, TEXT("MainSRT"), EUSDAnimMatchStatus::UsesBaked, TEXT("relative: keyed from baked data"))), Result);
			CheckPose(TEXT("R7 MainSRT at frame 40"), RigGlobal(*Target, MainSRT, 40), RigGlobal(*Source, MainSRT, 30) * Move);
		}
	}
	// R9: an anchor the filter leaves out still moves the rest of the rig (Review Focus 4)
	if (FRigActor* Target = AddTarget(TEXT("USDAnimAnchorR9")))
	{
		const FTransform Move = MoveFor(*Source, Box, RigGlobal(*Target, Box, 10));
		const FTransform BoxBefore = GetLocal(*Target, Box, 25);
		Import(*Target, RigPath, [Box, MainSRT](FUSDAnimImportOptions& Options)
		{
			Options.RelativeAnchor = Box;
			Options.ControlFilter = { MainSRT };
		}, false);
		CheckPose(TEXT("R9 MainSRT at frame 10"), RigGlobal(*Target, MainSRT, 10), RigGlobal(*Source, MainSRT, 0) * Move);
		CheckPose(TEXT("R9 Box keeps the target's keys"), GetLocal(*Target, Box, 25), BoxBefore);
	}
	// R10: Replace moves the range, and its end key is the target's own (Review Focus 5)
	if (FRigActor* Target = AddTarget(TEXT("USDAnimAnchorR10")))
	{
		KeyLocal(*Target, MainSRT, 60, FTransform(FRotator(0.0, 90.0, 0.0), FVector(100.0, 50.0, 80.0)));
		const FTransform Move = MoveFor(*Source, MainSRT, RigGlobal(*Target, MainSRT, 10));
		const FTransform EndBefore = RigGlobal(*Target, MainSRT, 41);
		Import(*Target, RigPath, [MainSRT](FUSDAnimImportOptions& Options)
		{
			Options.RelativeAnchor = MainSRT;
			Options.Merge = EUSDAnimImportMerge::Replace;
		}, false);
		CheckPose(TEXT("R10 MainSRT at frame 40"), RigGlobal(*Target, MainSRT, 40), RigGlobal(*Source, MainSRT, 30) * Move);
		CheckPose(TEXT("R10 the end key is the target's own"), RigGlobal(*Target, MainSRT, 41), EndBefore);
	}
	// R11: Additive adds the file's change, turned with the move
	if (FRigActor* Target = AddTarget(TEXT("USDAnimAnchorR11")))
	{
		KeyLocal(*Target, MainSRT, 40, Turned);
		const FTransform Move = MoveFor(*Source, MainSRT, RigGlobal(*Target, MainSRT, 10));
		const FTransform OffsetGlobal = Target->ControlRig->GetHierarchy()->GetGlobalControlOffsetTransform(FRigElementKey(MainSRT, ERigElementType::Control), false);
		const FQuat LocalTurn = (OffsetGlobal * Move * OffsetGlobal.Inverse()).GetRotation();
		const FVector Change = GetLocalLocation(LevelSequence, Source->ControlRig, MainSRT, 30) - GetLocalLocation(LevelSequence, Source->ControlRig, MainSRT, 0);
		const FVector Expected = GetLocalLocation(LevelSequence, Target->ControlRig, MainSRT, 40) + LocalTurn.RotateVector(Change);
		Import(*Target, RigPath, [MainSRT](FUSDAnimImportOptions& Options)
		{
			Options.RelativeAnchor = MainSRT;
			Options.Merge = EUSDAnimImportMerge::Additive;
		}, false);
		const FVector Actual = GetLocalLocation(LevelSequence, Target->ControlRig, MainSRT, 40);
		TestTrue(FString::Printf(TEXT("R11 MainSRT at frame 40 is %s, expected %s"), *Actual.ToString(), *Expected.ToString()), Actual.Equals(Expected, 0.01));
	}
	// R12: a target Box in World through the range is keyed from baked data, moved
	if (FRigActor* Target = AddTarget(TEXT("USDAnimAnchorR12")))
	{
		TestTrue(TEXT("R12 the target's Box switches to World at frame 0"), UControlRigSequencerEditorLibrary::SetControlRigSpace(LevelSequence, Target->ControlRig, Box, WorldSpace, FFrameNumber(0)));
		TestTrue(TEXT("R12 the target's Box has a World space key"), HasSpaceKey(*Target, Box, WorldSpace));
		const FTransform Move = MoveFor(*Source, MainSRT, RigGlobal(*Target, MainSRT, 10));
		const FUSDAnimResult Result = Import(*Target, RigPath, AnchorMainSRT, false);
		DumpOnFailure(TestTrue(TEXT("R12 Box uses baked data"), HasStatus(Result, TEXT("Box"), EUSDAnimMatchStatus::UsesBaked, TEXT("relative: keyed from baked data"))), Result);
		CheckPose(TEXT("R12 Box at frame 40"), RigGlobal(*Target, Box, 40), RigGlobal(*Source, Box, 30) * Move);
	}
	return true;
#else
	return true;
#endif // USE_USD_SDK
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDImportSourceRangeTest,
	"Plugins.SequencerAnimUSD.Import.SourceRange",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

/**
 * Exports a Prop keyed along X with a second section from frame 25 and imports parts of it: inserted, created, fitted, at selection ranges, and
 * from baked data, with a bake interval and squeezed onto one tick per frame. Bad ranges fail; sections and tracks outside the range are skipped.
 */
bool FSequencerAnimUSDImportSourceRangeTest::RunTest(const FString& Parameters)
{
#if USE_USD_SDK
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests::ImportTestsPrivate;

	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	TestNotNull(TEXT("Editor world"), World);
	if (!World)
	{
		return false;
	}
	const Tests::FEditorWorldDirtyGuard DirtyGuard(World);
	const TStrongObjectPtr<ULevelSequence> Sequence(NewObject<ULevelSequence>(GetTransientPackage(), NAME_None, RF_Transient));
	Sequence->Initialize();
	UMovieScene* MovieScene = Sequence->GetMovieScene();
	MovieScene->SetDisplayRate(FFrameRate(30, 1));
	const auto ToTicks = [MovieScene](int32 Frame)
	{
		return FFrameRate::TransformTime(FFrameTime(Frame), MovieScene->GetDisplayRate(), MovieScene->GetTickResolution()).RoundToFrame();
	};
	MovieScene->SetPlaybackRange(FFrameNumber(0), ToTicks(30).Value);
	// A sequence with one tick per frame
	const TStrongObjectPtr<ULevelSequence> CoarseSequence(NewObject<ULevelSequence>(GetTransientPackage(), NAME_None, RF_Transient));
	CoarseSequence->Initialize();
	UMovieScene* CoarseMovieScene = CoarseSequence->GetMovieScene();
	CoarseMovieScene->SetDisplayRate(FFrameRate(30, 1));
	CoarseMovieScene->SetTickResolutionDirectly(FFrameRate(30, 1));
	CoarseMovieScene->SetPlaybackRange(FFrameNumber(0), 31);
	FPropActor Source = SpawnPropActor(*World, *Sequence, TEXT("USDAnimRangeSource"));
	FPropActor InsertProp = SpawnPropActor(*World, *Sequence, TEXT("USDAnimRangeInsert"));
	FPropActor CreatedProp = SpawnPropActor(*World, *Sequence, TEXT("USDAnimRangeCreated"), nullptr, false);
	FPropActor FitProp = SpawnPropActor(*World, *Sequence, TEXT("USDAnimRangeFit"));
	FPropActor SelectionProp = SpawnPropActor(*World, *Sequence, TEXT("USDAnimRangeSelection"));
	FPropActor BakedProp = SpawnPropActor(*World, *Sequence, TEXT("USDAnimRangeBaked"));
	FPropActor IntervalProp = SpawnPropActor(*World, *Sequence, TEXT("USDAnimRangeInterval"));
	FPropActor InclusiveProp = SpawnPropActor(*World, *Sequence, TEXT("USDAnimRangeInclusive"));
	FPropActor BoundedSource = SpawnPropActor(*World, *Sequence, TEXT("USDAnimRangeBoundedSource"));
	FPropActor NoTrackProp = SpawnPropActor(*World, *Sequence, TEXT("USDAnimRangeNoTrack"), nullptr, false);
	FPropActor SqueezedProp = SpawnPropActor(*World, *CoarseSequence, TEXT("USDAnimRangeSqueezed"));
	const FString FilePath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDRange-"), TEXT(".usda"));
	ON_SCOPE_EXIT
	{
		for (AActor* Actor : TArray<AActor*>{ Source.Actor, InsertProp.Actor, CreatedProp.Actor, FitProp.Actor, SelectionProp.Actor, BakedProp.Actor,
			IntervalProp.Actor, InclusiveProp.Actor, BoundedSource.Actor, NoTrackProp.Actor, SqueezedProp.Actor })
		{
			if (Actor)
			{
				World->DestroyActor(Actor);
			}
		}
		IFileManager::Get().Delete(*FilePath);
	};
	TestTrue(TEXT("Every Prop spawned"), Source.Section && InsertProp.Section && CreatedProp.Actor && FitProp.Section && SelectionProp.Section && BakedProp.Section
		&& IntervalProp.Section && InclusiveProp.Section && BoundedSource.Section && NoTrackProp.Actor && SqueezedProp.Section);
	if (!Source.Section || !InsertProp.Section || !CreatedProp.Actor || !FitProp.Section || !SelectionProp.Section || !BakedProp.Section
		|| !IntervalProp.Section || !InclusiveProp.Section || !BoundedSource.Section || !NoTrackProp.Actor || !SqueezedProp.Section)
	{
		return false;
	}

	// The source moves along X, with a second section on row 1 from frame 25
	for (const int32 Frame : { 0, 10, 20, 30 })
	{
		KeyLocation(*Source.Section, 0, Frame, Frame * 10.0);
	}
	UMovieScene3DTransformTrack* SourceTrack = MovieScene->FindTrack<UMovieScene3DTransformTrack>(Source.Binding);
	UMovieScene3DTransformSection* RowOneSection = SourceTrack ? Cast<UMovieScene3DTransformSection>(SourceTrack->CreateNewSection()) : nullptr;
	TestNotNull(TEXT("The source's row 1 section"), RowOneSection);
	if (!SourceTrack || !RowOneSection)
	{
		return false;
	}
	RowOneSection->SetRowIndex(1);
	RowOneSection->SetRange(TRange<FFrameNumber>(ToTicks(25), ToTicks(31)));
	SourceTrack->AddSection(*RowOneSection);
	KeyLocation(*RowOneSection, 0, 25, 7.0);
	for (const FPropActor* Prop : { &InsertProp, &FitProp, &SelectionProp, &InclusiveProp })
	{
		KeyLocation(*Prop->Section, 0, 0, 0.0);
		KeyLocation(*Prop->Section, 0, 30, 300.0);
	}

	FExportRequest ExportRequest;
	ExportRequest.World = World;
	ExportRequest.Sequence = Sequence.Get();
	ExportRequest.Bindings = { Source.Binding };
	ExportRequest.Options.BakeFrameStep = 2;
	if (!TestTrue(TEXT("Export succeeded"), ExportToFile(ExportRequest, FilePath).bSuccess))
	{
		return false;
	}
	FUSDAnimHeader Header;
	FUSDAnimMessages HeaderMessages;
	if (!TestTrue(TEXT("The header reads"), ReadHeader(FilePath, Header, HeaderMessages)) || !TestEqual(TEXT("The export range ends at frame 30"), Header.ExportEnd, ToTicks(30).Value))
	{
		return false;
	}

	FImportRequest Request;
	Request.World = World;
	Request.Sequence = Sequence.Get();
	Request.Options.ImportTime = EUSDAnimImportTime::SpecifiedFrame;
	Request.Options.bImportRelative = false;
	Request.Options.bUseSourceRange = true;
	const auto MakeRequest = [&Request](const FPropActor& Target, int32 SourceStart, int32 SourceEnd, int32 ImportFrame)
	{
		FImportRequest RangeRequest = Request;
		RangeRequest.TargetBindings = { Target.Binding };
		RangeRequest.Options.SourceStartFrame = FFrameNumber(SourceStart);
		RangeRequest.Options.SourceEndFrame = FFrameNumber(SourceEnd);
		RangeRequest.Options.SpecifiedFrame = FFrameNumber(ImportFrame);
		return RangeRequest;
	};
	const auto Import = [this, &FilePath](const FImportRequest& ImportRequest)
	{
		const FUSDAnimResult Result = ImportFromFile(ImportRequest, FilePath);
		for (const FString& Error : Result.Messages.Errors)
		{
			AddError(Error);
		}
		return TestTrue(TEXT("Import succeeded"), Result.bSuccess);
	};
	const auto Preview = [&FilePath](FImportRequest PreviewRequest)
	{
		PreviewRequest.bPreviewOnly = true;
		return ImportFromFile(PreviewRequest, FilePath);
	};
	const auto HasLine = [](const TArray<FString>& Lines, const TCHAR* Part)
	{
		return Lines.ContainsByPredicate([Part](const FString& Line)
		{
			return Line.Contains(Part);
		});
	};
	const auto TestX = [this](const TCHAR* What, UMovieScene3DTransformSection& Section, const TArray<int32>& Frames, const TArray<double>& Expected)
	{
		const TArray<double> Actual = EvaluateLocation(Section, 0, Frames);
		if (!TestTrue(What, ValuesNearlyEqual(Expected, Actual)))
		{
			TArray<FString> Values;
			for (const double Value : Actual)
			{
				Values.Add(FString::Printf(TEXT("%g"), Value));
			}
			AddInfo(FString::Printf(TEXT("Got %s"), *FString::Join(Values, TEXT(", "))));
		}
	};

	// Frames 10 to 20 inserted at frame 5: 11 frames, so the target's key at frame 30 moves to 41 and frame 16 has its value at frame 5
	if (Import(MakeRequest(InsertProp, 10, 20, 5)))
	{
		TestX(TEXT("The source range inserts at frame 5"), *InsertProp.Section, { 0, 5, 15, 16, 41 }, { 0.0, 100.0, 200.0, 50.0, 300.0 });
	}

	// Onto a Prop without a Transform track, the created section holds only the range
	if (Import(MakeRequest(CreatedProp, 10, 20, 5)))
	{
		const UMovieScene3DTransformTrack* CreatedTrack = MovieScene->FindTrack<UMovieScene3DTransformTrack>(CreatedProp.Binding);
		UMovieScene3DTransformSection* CreatedSection = CreatedTrack && CreatedTrack->GetAllSections().Num() == 1 ? Cast<UMovieScene3DTransformSection>(CreatedTrack->GetAllSections()[0]) : nullptr;
		TestNotNull(TEXT("The import creates one Transform section, without the section outside the range"), CreatedSection);
		const FMovieSceneDoubleChannel* CreatedX = CreatedSection ? CreatedSection->GetChannelProxy().GetChannel<FMovieSceneDoubleChannel>(0) : nullptr;
		TestNotNull(TEXT("The created section has a Location.X channel"), CreatedX);
		if (CreatedSection && CreatedX)
		{
			TestTrue(TEXT("The created section is clipped to the range"), CreatedSection->GetRange() == TRange<FFrameNumber>(ToTicks(5), ToTicks(16)));
			TestTrue(TEXT("The created section has only the range's keys"), GetKeyTimes(*CreatedX) == TArray<int32>({ ToTicks(5).Value, ToTicks(15).Value }));
		}
	}

	// Frames 0 to 10 fitted from frame 5 to frame 25: twice as long, so the target's key at frame 30 moves to 51
	FImportRequest FitRequest = MakeRequest(FitProp, 0, 10, 5);
	FitRequest.Options.bFitToRange = true;
	FitRequest.Options.FitEndFrame = FFrameNumber(25);
	if (Import(FitRequest))
	{
		TestX(TEXT("Fit stretches the range to the fit end"), *FitProp.Section, { 5, 15, 25, 26, 51 }, { 0.0, 50.0, 100.0, 50.0, 300.0 });
	}

	// At Selection Range with Fit: frames 0 to 10 go to the selection, frames 40 to 50
	MovieScene->SetSelectionRange(TRange<FFrameNumber>(ToTicks(40), ToTicks(51)));
	FImportRequest SelectionRequest = MakeRequest(SelectionProp, 0, 10, 0);
	SelectionRequest.Options.ImportTime = EUSDAnimImportTime::SelectionRange;
	SelectionRequest.Options.bFitToRange = true;
	if (Import(SelectionRequest))
	{
		TestX(TEXT("At Selection Range fits the range to the selection"), *SelectionProp.Section, { 40, 50, 51 }, { 0.0, 100.0, 300.0 });
	}
	MovieScene->SetSelectionRange(TRange<FFrameNumber>::Empty());
	SelectionRequest.Options.SpecifiedFrame = FFrameNumber(60);
	SelectionRequest.Options.FitEndFrame = FFrameNumber(70);
	const FUSDAnimResult NoSelection = Preview(SelectionRequest);
	TestTrue(TEXT("Without a selection range the preview succeeds"), NoSelection.bSuccess);
	TestTrue(TEXT("Without a selection range the import uses the specified frame"), HasLine(NoSelection.Messages.Infos, TEXT("no selection range")));

	// Bad ranges
	const FUSDAnimResult Reversed = Preview(MakeRequest(InsertProp, 20, 10, 5));
	TestTrue(TEXT("A source range that starts after its end fails"), !Reversed.bSuccess && HasLine(Reversed.Messages.Errors, TEXT("starts at frame 20, after its end")));
	FImportRequest OneFrameRequest = MakeRequest(FitProp, 10, 10, 5);
	OneFrameRequest.Options.bFitToRange = true;
	OneFrameRequest.Options.FitEndFrame = FFrameNumber(20);
	const FUSDAnimResult OneFrame = Preview(OneFrameRequest);
	TestTrue(TEXT("Fit of a one-frame source range fails"), !OneFrame.bSuccess && HasLine(OneFrame.Messages.Errors, TEXT("more than one frame")));
	FImportRequest EarlyFitRequest = MakeRequest(FitProp, 0, 10, 5);
	EarlyFitRequest.Options.bFitToRange = true;
	EarlyFitRequest.Options.FitEndFrame = FFrameNumber(3);
	const FUSDAnimResult EarlyFit = Preview(EarlyFitRequest);
	TestTrue(TEXT("A fit end before the import frame fails"), !EarlyFit.bSuccess && HasLine(EarlyFit.Messages.Errors, TEXT("isn't after the import frame")));
	const FUSDAnimResult Clamped = Preview(MakeRequest(InsertProp, -5, 40, 5));
	TestTrue(TEXT("A source range outside the export range is clamped"), Clamped.bSuccess && HasLine(Clamped.Messages.Warnings, TEXT("clamped")));

	// The preview skips the row 1 section, which is outside frames 10 to 20
	const FUSDAnimResult Skipping = Preview(MakeRequest(InsertProp, 10, 20, 5));
	const FUSDAnimMatchEntry* RowOneEntry = Skipping.Match.Entries.FindByPredicate([](const FUSDAnimMatchEntry& Entry)
	{
		return Entry.Label.StartsWith(TEXT("Section row 1"));
	});
	TestTrue(TEXT("The preview skips the section outside the source range"), RowOneEntry && RowOneEntry->Status == EUSDAnimMatchStatus::Skipped
		&& RowOneEntry->Detail == TEXT("outside the source range"));

	// Frames 11 to 19 from baked data baked every other frame: the samples at frames 12 to 18 land on frames 1 to 7
	FImportRequest BakedRequest = MakeRequest(BakedProp, 11, 19, 0);
	BakedRequest.Options.bPreferBakedTransforms = true;
	if (Import(BakedRequest))
	{
		const FMovieSceneDoubleChannel* BakedX = BakedProp.Section->GetChannelProxy().GetChannel<FMovieSceneDoubleChannel>(0);
		TArray<int32> KeysInRange;
		if (BakedX)
		{
			for (const int32 Time : GetKeyTimes(*BakedX))
			{
				if (Time >= ToTicks(0).Value && Time < ToTicks(9).Value)
				{
					KeysInRange.Add(Time);
				}
			}
		}
		TestTrue(TEXT("Baked keys start at the first sample inside the source range"),
			KeysInRange == TArray<int32>({ ToTicks(1).Value, ToTicks(3).Value, ToTicks(5).Value, ToTicks(7).Value }));
	}
	const auto GetXKeyTimesBefore = [](UMovieScene3DTransformSection& Section, FFrameNumber End)
	{
		TArray<int32> KeyTimes;
		const FMovieSceneDoubleChannel* X = Section.GetChannelProxy().GetChannel<FMovieSceneDoubleChannel>(0);
		if (X)
		{
			for (const int32 Time : GetKeyTimes(*X))
			{
				if (Time >= 0 && Time < End.Value)
				{
					KeyTimes.Add(Time);
				}
			}
		}
		return KeyTimes;
	};

	// Frames 13 to 19 baked every other frame, kept every 4 frames: the samples at frames 14 and 18 land on frames 1 and 5
	FImportRequest IntervalRequest = MakeRequest(IntervalProp, 13, 19, 0);
	IntervalRequest.Options.bPreferBakedTransforms = true;
	IntervalRequest.Options.BakedKeyReduction = EUSDAnimBakedKeyReduction::Bake;
	IntervalRequest.Options.BakeInterval = 4;
	if (Import(IntervalRequest))
	{
		TestTrue(TEXT("The bake interval counts from the first sample in the source range"),
			GetXKeyTimesBefore(*IntervalProp.Section, ToTicks(7)) == TArray<int32>({ ToTicks(1).Value, ToTicks(5).Value }));
	}

	// Frames 0 to 20 fitted into frames 0 to 1 of the sequence with a tick per frame: each tick gets one baked key
	FImportRequest SqueezedRequest = MakeRequest(SqueezedProp, 0, 20, 0);
	SqueezedRequest.Sequence = CoarseSequence.Get();
	SqueezedRequest.Options.bFitToRange = true;
	SqueezedRequest.Options.FitEndFrame = FFrameNumber(1);
	SqueezedRequest.Options.bPreferBakedTransforms = true;
	SqueezedRequest.Options.BakedKeyReduction = EUSDAnimBakedKeyReduction::None;
	if (Import(SqueezedRequest))
	{
		TestTrue(TEXT("Baked samples squeezed onto one tick key it once"), GetXKeyTimesBefore(*SqueezedProp.Section, FFrameNumber(2)) == TArray<int32>({ 0, 1 }));
	}

	// A selection range with an inclusive end, frames 40 to 50: frames 0 to 10 fit to it as to the exclusive one
	MovieScene->SetSelectionRange(TRange<FFrameNumber>(TRangeBound<FFrameNumber>::Inclusive(ToTicks(40)), TRangeBound<FFrameNumber>::Inclusive(ToTicks(50))));
	FImportRequest InclusiveRequest = MakeRequest(InclusiveProp, 0, 10, 0);
	InclusiveRequest.Options.ImportTime = EUSDAnimImportTime::SelectionRange;
	InclusiveRequest.Options.bFitToRange = true;
	if (Import(InclusiveRequest))
	{
		TestX(TEXT("At Selection Range fits to a selection with an inclusive end"), *InclusiveProp.Section, { 40, 50, 51 }, { 0.0, 100.0, 300.0 });
	}
	MovieScene->SetSelectionRange(TRange<FFrameNumber>::Empty());

	// A file whose only Transform section ends at frame 10: frames 20 to 30 create no Transform track
	BoundedSource.Section->SetRange(TRange<FFrameNumber>(ToTicks(0), ToTicks(10)));
	KeyLocation(*BoundedSource.Section, 0, 0, 0.0);
	KeyLocation(*BoundedSource.Section, 0, 9, 90.0);
	ExportRequest.Bindings = { BoundedSource.Binding };
	if (!TestTrue(TEXT("The bounded export succeeded"), ExportToFile(ExportRequest, FilePath).bSuccess))
	{
		return false;
	}
	const FUSDAnimResult NoTrackPreview = Preview(MakeRequest(NoTrackProp, 20, 30, 0));
	const FUSDAnimMatchEntry* TrackEntry = NoTrackPreview.Match.Entries.FindByPredicate([](const FUSDAnimMatchEntry& Entry)
	{
		return Entry.Depth == 2;
	});
	TestTrue(TEXT("The preview skips a track with no section in the source range"), TrackEntry && TrackEntry->Status == EUSDAnimMatchStatus::Skipped
		&& TrackEntry->Detail == TEXT("outside the source range"));
	if (Import(MakeRequest(NoTrackProp, 20, 30, 0)))
	{
		TestNull(TEXT("No Transform track is created for it"), MovieScene->FindTrack<UMovieScene3DTransformTrack>(NoTrackProp.Binding));
	}
	return true;
#else
	return true;
#endif // USE_USD_SDK
}

#endif // WITH_DEV_AUTOMATION_TESTS
