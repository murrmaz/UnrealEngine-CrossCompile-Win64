// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Sequencer/AnimLayers/AnimLayers.h"
#include "Tests/ControlRigEditorSequencerTestUtilities.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "ControlRigSequencerEditorLibrary.h"
#include "LevelSequence.h"
#include "LevelSequenceEditorBlueprintLibrary.h"
#include "Misc/AutomationTest.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FControlRigEditorSequencerAnimLayersNoSequencerTest,
	"AI.ControlRigEditorSequencer.AnimLayers.NoSequencer",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FControlRigEditorSequencerAnimLayersNoSequencerTest::RunTest(const FString& Parameters)
{
	using namespace UE::ControlRigEditor::Tests;

	const UE::ControlRigEditor::Tests::FRestoreOpenSequence RestoreOpenSequence;
	ULevelSequenceEditorBlueprintLibrary::CloseLevelSequence();
	TStrongObjectPtr<UAnimLayer> Layer(NewObject<UAnimLayer>());

	TestTrue(TEXT("SetWeight requires Sequencer"), IsSingleError(CaptureScriptErrors([&Layer]() { Layer->SetWeight(0.5); }),
		TEXT("SetWeight: No level sequence is open in Sequencer")));
	TestTrue(TEXT("SelectWeightChannel requires Sequencer"), IsSingleError(CaptureScriptErrors([&Layer]() { Layer->SelectWeightChannel(true); }),
		TEXT("SelectWeightChannel: No level sequence is open in Sequencer")));
	TestTrue(TEXT("AddSelectedInSequencer requires Sequencer"), IsSingleError(CaptureScriptErrors([this, &Layer]()
		{
			TestFalse(TEXT("Nothing added"), Layer->AddSelectedInSequencer());
		}), TEXT("AddSelectedInSequencer: No level sequence is open in Sequencer")));
	TestTrue(TEXT("RemoveSelectedInSequencer requires Sequencer"), IsSingleError(CaptureScriptErrors([this, &Layer]()
		{
			TestFalse(TEXT("Nothing removed"), Layer->RemoveSelectedInSequencer());
		}), TEXT("RemoveSelectedInSequencer: No level sequence is open in Sequencer")));

	TestTrue(TEXT("GetWeight returns the cached weight without Sequencer"), CaptureScriptErrors([this, &Layer]()
		{
			TestEqual(TEXT("Default weight"), Layer->GetWeight(), 1.0);
		}).IsEmpty());

	TestTrue(TEXT("AddAnimLayerFromControlsAndObjects requires Sequencer"), IsSingleError(CaptureScriptErrors([this]()
		{
			TestEqual(TEXT("No layer added"), UControlRigSequencerEditorLibrary::AddAnimLayerFromControlsAndObjects({}, {}), INDEX_NONE);
		}), TEXT("AddAnimLayerFromControlsAndObjects: No level sequence is open in Sequencer")));
	TestTrue(TEXT("AddControlsAndObjectsToAnimLayer requires Sequencer"), IsSingleError(CaptureScriptErrors([this]()
		{
			TestFalse(TEXT("Nothing added"), UControlRigSequencerEditorLibrary::AddControlsAndObjectsToAnimLayer(1, {}, {}));
		}), TEXT("AddControlsAndObjectsToAnimLayer: No level sequence is open in Sequencer")));
	TestTrue(TEXT("GetAnimLayerSections requires Sequencer"), IsSingleError(CaptureScriptErrors([this]()
		{
			TestTrue(TEXT("No sections"), UControlRigSequencerEditorLibrary::GetAnimLayerSections(0).IsEmpty());
		}), TEXT("GetAnimLayerSections: No level sequence is open in Sequencer")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FControlRigEditorSequencerAnimLayersValidationTest,
	"AI.ControlRigEditorSequencer.AnimLayers.Validation",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FControlRigEditorSequencerAnimLayersValidationTest::RunTest(const FString& Parameters)
{
	using namespace UE::ControlRigEditor::Tests;

	TStrongObjectPtr<UAnimLayer> Layer(NewObject<UAnimLayer>());
	Layer->SetName(FText::FromString(TEXT("Original")));

	TestTrue(TEXT("SetName rejects an empty name"), IsSingleError(CaptureScriptErrors([&Layer]() { Layer->SetName(FText::GetEmpty()); }),
		TEXT("SetName: The anim layer name cannot be empty")));
	TestEqual(TEXT("Name is unchanged"), Layer->GetName().ToString(), FString(TEXT("Original")));

	TestTrue(TEXT("SetType rejects an invalid type"), IsSingleError(CaptureScriptErrors([&Layer]() { Layer->SetType(static_cast<EAnimLayerType>(7)); }),
		TEXT("is not a valid anim layer type")));
	TestTrue(TEXT("SetType rejects Base on a layer that is not the Base layer"), IsSingleError(CaptureScriptErrors([&Layer]() { Layer->SetType(EAnimLayerType::Base); }),
		TEXT("SetType: Only the Base layer can have the Base type")));

	TestTrue(TEXT("SetSelected rejects an empty layer"), IsSingleError(CaptureScriptErrors([&Layer]() { Layer->SetSelected(true, true); }),
		TEXT("SetSelected: The anim layer has no controls or objects")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FControlRigEditorSequencerAnimLayersBaseLayerTest,
	"AI.ControlRigEditorSequencer.AnimLayers.BaseLayer",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FControlRigEditorSequencerAnimLayersBaseLayerTest::RunTest(const FString& Parameters)
{
	using namespace UE::ControlRigEditor::Tests;

	FControlRigSequenceFixture Fixture;
	if (!TestTrue(TEXT("Fixture is valid"), Fixture.IsValid()))
	{
		return false;
	}

	const TArray<UAnimLayer*> Layers = UControlRigSequencerEditorLibrary::GetAnimLayers(true);
	if (!TestTrue(TEXT("Base layer exists"), Layers.Num() > 0 && Layers[0] != nullptr))
	{
		return false;
	}
	UAnimLayer* BaseLayer = Layers[0];
	TestTrue(TEXT("Base layer type"), BaseLayer->GetType() == EAnimLayerType::Base);

	TestTrue(TEXT("The Base layer's type cannot be changed"), IsSingleError(CaptureScriptErrors([BaseLayer]() { BaseLayer->SetType(EAnimLayerType::Additive); }),
		TEXT("SetType: The Base layer's type cannot be changed")));
	TestTrue(TEXT("Base layer type is unchanged"), BaseLayer->GetType() == EAnimLayerType::Base);

	Fixture.ControlRig->SelectControl(Fixture.ControlName, true);
	TestTrue(TEXT("Items cannot be removed from the Base layer"), IsSingleError(CaptureScriptErrors([BaseLayer]() { BaseLayer->RemoveSelectedInSequencer(); }),
		TEXT("RemoveSelectedInSequencer: Items cannot be removed from the Base layer")));

	TestTrue(TEXT("State setters succeed on the Base layer"), CaptureScriptErrors([this, BaseLayer]()
		{
			BaseLayer->SetName(FText::FromString(TEXT("Base_Renamed")));
			TestEqual(TEXT("Renamed"), BaseLayer->GetName().ToString(), FString(TEXT("Base_Renamed")));
			BaseLayer->SetLock(true);
			TestTrue(TEXT("Locked"), BaseLayer->GetLock());
			BaseLayer->SetLock(false);
			TestFalse(TEXT("Unlocked"), BaseLayer->GetLock());
			BaseLayer->SetActive(false);
			TestFalse(TEXT("Muted"), BaseLayer->GetActive());
			BaseLayer->SetActive(true);
			TestTrue(TEXT("Unmuted"), BaseLayer->GetActive());
			BaseLayer->SelectWeightChannel(true);
		}).IsEmpty());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FControlRigEditorSequencerAnimLayersAddedLayerTest,
	"AI.ControlRigEditorSequencer.AnimLayers.AddedLayer",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FControlRigEditorSequencerAnimLayersAddedLayerTest::RunTest(const FString& Parameters)
{
	using namespace UE::ControlRigEditor::Tests;

	FControlRigSequenceFixture Fixture;
	if (!TestTrue(TEXT("Fixture is valid"), Fixture.IsValid()))
	{
		return false;
	}

	UControlRigSequencerEditorLibrary::GetAnimLayers(true);
	Fixture.ControlRig->SelectControl(Fixture.ControlName, true);
	const int32 NewIndex = UControlRigSequencerEditorLibrary::AddAnimLayerFromSelection();
	const TArray<UAnimLayer*> Layers = UControlRigSequencerEditorLibrary::GetAnimLayers(false);
	if (!TestTrue(TEXT("A layer was added from the selected control"), Layers.IsValidIndex(NewIndex) && NewIndex > 0 && Layers[NewIndex] != nullptr))
	{
		return false;
	}
	UAnimLayer* Layer = Layers[NewIndex];

	TestTrue(TEXT("Type, weight, and selection setters succeed"), CaptureScriptErrors([this, Layer, &Fixture]()
		{
			Layer->SetType(EAnimLayerType::Override);
			TestTrue(TEXT("Override"), Layer->GetType() == EAnimLayerType::Override);
			Layer->SetType(EAnimLayerType::Additive);
			TestTrue(TEXT("Additive"), Layer->GetType() == EAnimLayerType::Additive);
			Layer->SetWeight(0.25);
			TestEqual(TEXT("Weight"), Layer->GetWeight(), 0.25, static_cast<double>(UE_KINDA_SMALL_NUMBER));
			Layer->SetKeyed();
			TestTrue(TEXT("Keyed"), Layer->GetKeyed() == ECheckBoxState::Checked);
			Layer->SetSelected(true, true);
			TestTrue(TEXT("Layer control is selected"), Fixture.ControlRig->IsControlSelected(Fixture.ControlName));
			TestFalse(TEXT("Adding an already-added control adds nothing"), Layer->AddSelectedInSequencer());
		}).IsEmpty());

	TestTrue(TEXT("Base type is rejected on an added layer"), IsSingleError(CaptureScriptErrors([Layer]() { Layer->SetType(EAnimLayerType::Base); }),
		TEXT("SetType: Only the Base layer can have the Base type")));
	TestTrue(TEXT("Type is unchanged"), Layer->GetType() == EAnimLayerType::Additive);

	Fixture.ControlRig->ClearControlSelection();
	if (TSharedPtr<ISequencer> Sequencer = ULevelSequenceEditorBlueprintLibrary::GetCurrentSequencer())
	{
		Sequencer->EmptySelection();
	}
	TestTrue(TEXT("AddSelectedInSequencer rejects an empty selection"), IsSingleError(CaptureScriptErrors([Layer]() { Layer->AddSelectedInSequencer(); }),
		TEXT("AddSelectedInSequencer: Nothing is selected in Sequencer")));
	TestTrue(TEXT("RemoveSelectedInSequencer rejects an empty selection"), IsSingleError(CaptureScriptErrors([Layer]() { Layer->RemoveSelectedInSequencer(); }),
		TEXT("RemoveSelectedInSequencer: Nothing is selected in Sequencer")));
	return true;
}

namespace UE::ControlRigEditor::Tests
{
	/** The section in Sections whose track is Track, or null. */
	static UMovieSceneSection* FindSectionOnTrack(const TArray<UMovieSceneSection*>& Sections, const UMovieSceneTrack* Track)
	{
		UMovieSceneSection* const* Found = Sections.FindByPredicate([Track](const UMovieSceneSection* Section)
		{
			return Section && Section->GetTypedOuter<UMovieSceneTrack>() == Track;
		});
		return Found ? *Found : nullptr;
	}

	/** A control of the fixture's rig other than its ControlName, or NAME_None. */
	static FName FindOtherControl(const FControlRigSequenceFixture& Fixture)
	{
		for (const FRigControlElement* Control : Fixture.ControlRig->GetAvailableControls())
		{
			if (Control && Control->GetFName() != Fixture.ControlName)
			{
				return Control->GetFName();
			}
		}
		return NAME_None;
	}

	/** Clears the control selection and Sequencer's selection. */
	static void ClearControlAndSequencerSelection(const FControlRigSequenceFixture& Fixture)
	{
		Fixture.ControlRig->ClearControlSelection();
		if (const TSharedPtr<ISequencer> Sequencer = ULevelSequenceEditorBlueprintLibrary::GetCurrentSequencer())
		{
			Sequencer->EmptySelection();
		}
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FControlRigEditorSequencerAnimLayersExplicitItemsTest,
	"AI.ControlRigEditorSequencer.AnimLayers.ExplicitItems",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FControlRigEditorSequencerAnimLayersExplicitItemsTest::RunTest(const FString& Parameters)
{
	using namespace UE::ControlRigEditor::Tests;

	FControlRigSequenceFixture Fixture;
	if (!TestTrue(TEXT("Fixture is valid"), Fixture.IsValid()))
	{
		return false;
	}
	FBoundSkeletalCube Cube(Fixture, FTransform::Identity);
	FBoundSkeletalCube SecondCube(Fixture, FTransform::Identity);
	UMovieScene3DTransformSection* CubeSection = Cube.IsValid() ? AddTransformSection(Fixture, Cube.Binding.BindingID) : nullptr;
	const bool bSecondCubeHasSection = SecondCube.IsValid() && AddTransformSection(Fixture, SecondCube.Binding.BindingID);
	const FName OtherControl = FindOtherControl(Fixture);
	TestNotNull(TEXT("Cube Transform section"), CubeSection);
	TestTrue(TEXT("Second cube Transform section"), bSecondCubeHasSection);
	if (!CubeSection || !bSecondCubeHasSection || !TestTrue(TEXT("The rig has a second control"), OtherControl != NAME_None))
	{
		return false;
	}
	const UMovieSceneTrack* CubeTrack = CubeSection->GetTypedOuter<UMovieSceneTrack>();
	ClearControlAndSequencerSelection(Fixture);

	FControlRigAnimLayerControls Controls;
	Controls.ControlRig = Fixture.ControlRig;
	Controls.ControlNames = { Fixture.ControlName };
	Fixture.ControlRig->SelectControl(OtherControl, true);
	const int32 NewIndex = UControlRigSequencerEditorLibrary::AddAnimLayerFromControlsAndObjects({ Controls }, { Cube.Binding });
	TestEqual(TEXT("The new layer follows the Base layer"), NewIndex, 1);
	TestEqual(TEXT("Two layers"), UControlRigSequencerEditorLibrary::GetAnimLayers(false).Num(), 2);
	TestFalse(TEXT("The selection is unchanged: the given control isn't selected"), Fixture.ControlRig->IsControlSelected(Fixture.ControlName));
	TestTrue(TEXT("The selection is unchanged: the selected control stays selected"), Fixture.ControlRig->IsControlSelected(OtherControl));

	TArray<UMovieSceneSection*> Sections = UControlRigSequencerEditorLibrary::GetAnimLayerSections(1);
	TestEqual(TEXT("One section per track"), Sections.Num(), 2);
	UMovieSceneControlRigParameterSection* LayerSection = Cast<UMovieSceneControlRigParameterSection>(FindSectionOnTrack(Sections, Fixture.Track));
	TestNotNull(TEXT("The layer has a Control Rig section"), LayerSection);
	TestNotNull(TEXT("The layer has a Transform section on the cube's track"), FindSectionOnTrack(Sections, CubeTrack));
	if (!LayerSection)
	{
		return false;
	}
	TestTrue(TEXT("The given control is in the layer section"), LayerSection->GetControlNameMask(Fixture.ControlName));
	TestFalse(TEXT("Other controls are masked"), LayerSection->GetControlNameMask(OtherControl));
	TestTrue(TEXT("The layer section is additive"), LayerSection->GetBlendType() == EMovieSceneBlendType::Additive);

	const TArray<UMovieSceneSection*> BaseSections = UControlRigSequencerEditorLibrary::GetAnimLayerSections(0);
	TestTrue(TEXT("The Base layer holds the rig's first section"), BaseSections.Contains(Fixture.Section));
	TestTrue(TEXT("The Base layer holds the cube's first section"), BaseSections.Contains(CubeSection));
	TestFalse(TEXT("The Base layer doesn't hold the new layer's Control Rig section"), BaseSections.Contains(LayerSection));

	TestFalse(TEXT("Adding what the layer holds adds nothing"), UControlRigSequencerEditorLibrary::AddControlsAndObjectsToAnimLayer(1, { Controls }, { Cube.Binding }));
	TestEqual(TEXT("No section was added"), UControlRigSequencerEditorLibrary::GetAnimLayerSections(1).Num(), 2);

	FControlRigAnimLayerControls OtherControls;
	OtherControls.ControlRig = Fixture.ControlRig;
	OtherControls.ControlNames = { OtherControl };
	TestTrue(TEXT("A new control is added"), UControlRigSequencerEditorLibrary::AddControlsAndObjectsToAnimLayer(1, { OtherControls }, {}));
	TestTrue(TEXT("Both controls are in the layer section"), LayerSection->GetControlNameMask(Fixture.ControlName) && LayerSection->GetControlNameMask(OtherControl));

	TestTrue(TEXT("A new object is added"), UControlRigSequencerEditorLibrary::AddControlsAndObjectsToAnimLayer(1, {}, { SecondCube.Binding }));
	TestEqual(TEXT("The new object has a section"), UControlRigSequencerEditorLibrary::GetAnimLayerSections(1).Num(), 3);

	const int32 EmptyIndex = UControlRigSequencerEditorLibrary::AddAnimLayerFromControlsAndObjects({}, {});
	TestEqual(TEXT("An empty layer is added"), EmptyIndex, 2);
	TestEqual(TEXT("Empty layer name"), UControlRigSequencerEditorLibrary::GetAnimLayerProperties(EmptyIndex).Name, FString(TEXT("Empty Layer 2")));
	TestTrue(TEXT("The empty layer has no sections"), UControlRigSequencerEditorLibrary::GetAnimLayerSections(EmptyIndex).IsEmpty());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FControlRigEditorSequencerAnimLayersExplicitItemsValidationTest,
	"AI.ControlRigEditorSequencer.AnimLayers.ExplicitItemsValidation",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FControlRigEditorSequencerAnimLayersExplicitItemsValidationTest::RunTest(const FString& Parameters)
{
	using namespace UE::ControlRigEditor::Tests;

	FControlRigSequenceFixture Fixture;
	if (!TestTrue(TEXT("Fixture is valid"), Fixture.IsValid()))
	{
		return false;
	}
	FBoundSkeletalCube Cube(Fixture, FTransform::Identity);
	UMovieScene* MovieScene = Fixture.Sequence->GetMovieScene();
	const FGuid UnboundGuid = MovieScene->AddPossessable(TEXT("Unbound"), ASkeletalMeshActor::StaticClass());
	const bool bHasTransformSections = Cube.IsValid() && AddTransformSection(Fixture, Cube.Binding.BindingID) && AddTransformSection(Fixture, UnboundGuid);
	if (!TestTrue(TEXT("Cube and unbound Transform sections"), bHasTransformSections))
	{
		return false;
	}
	ClearControlAndSequencerSelection(Fixture);

	FControlRigAnimLayerControls Controls;
	Controls.ControlRig = Fixture.ControlRig;
	Controls.ControlNames = { Fixture.ControlName };

	TestTrue(TEXT("Adding to a layer requires anim layers"), IsSingleError(CaptureScriptErrors([]()
		{
			UControlRigSequencerEditorLibrary::AddControlsAndObjectsToAnimLayer(1, {}, {});
		}), TEXT("AddControlsAndObjectsToAnimLayer: The level sequence has no anim layers")));
	TestTrue(TEXT("Getting sections requires anim layers"), IsSingleError(CaptureScriptErrors([]()
		{
			UControlRigSequencerEditorLibrary::GetAnimLayerSections(0);
		}), TEXT("GetAnimLayerSections: The level sequence has no anim layers")));

	const auto ExpectAddLayerError = [this](const TCHAR* What, const TArray<FControlRigAnimLayerControls>& InControls, const TArray<FMovieSceneBindingProxy>& InObjects, const TCHAR* Error)
	{
		TestTrue(What, IsSingleError(CaptureScriptErrors([this, &InControls, &InObjects]()
			{
				TestEqual(TEXT("No layer added"), UControlRigSequencerEditorLibrary::AddAnimLayerFromControlsAndObjects(InControls, InObjects), INDEX_NONE);
			}), Error));
	};

	FControlRigAnimLayerControls NullRig;
	ExpectAddLayerError(TEXT("A null rig is rejected"), { NullRig }, {}, TEXT("The Control Rig at index 0 is null"));
	ExpectAddLayerError(TEXT("A repeated rig is rejected"), { Controls, Controls }, {}, TEXT("The Control Rig at index 1 is repeated"));
	TStrongObjectPtr<UFKControlRig> UntrackedRig(NewObject<UFKControlRig>());
	FControlRigAnimLayerControls Untracked;
	Untracked.ControlRig = UntrackedRig.Get();
	Untracked.ControlNames = { Fixture.ControlName };
	ExpectAddLayerError(TEXT("A rig without a track is rejected"), { Untracked }, {}, TEXT("has no track in the level sequence"));
	FControlRigAnimLayerControls NoControls;
	NoControls.ControlRig = Fixture.ControlRig;
	ExpectAddLayerError(TEXT("A rig without controls is rejected"), { NoControls }, {}, TEXT("No controls were given for Control Rig"));
	FControlRigAnimLayerControls UnknownControl;
	UnknownControl.ControlRig = Fixture.ControlRig;
	UnknownControl.ControlNames = { TEXT("NoSuchControl") };
	ExpectAddLayerError(TEXT("An unknown control is rejected"), { UnknownControl }, {}, TEXT("Control 'NoSuchControl' does not exist on Control Rig"));
	// The cube's binding, through a sequence that isn't focused
	const TStrongObjectPtr<ULevelSequence> OtherSequence(NewObject<ULevelSequence>(GetTransientPackage()));
	OtherSequence->Initialize();
	ExpectAddLayerError(TEXT("A binding from another sequence is rejected"), {}, { FMovieSceneBindingProxy(Cube.Binding.BindingID, OtherSequence.Get()) },
		TEXT("The binding at index 0 does not belong to the sequence focused in Sequencer"));
	ExpectAddLayerError(TEXT("A repeated binding is rejected"), {}, { Cube.Binding, Cube.Binding }, TEXT("The binding at index 1 is repeated"));
	ExpectAddLayerError(TEXT("A binding without a blendable track is rejected"), {}, { Fixture.Binding }, TEXT("has no blendable property track"));
	ExpectAddLayerError(TEXT("A binding without a bound object is rejected"), {}, { FMovieSceneBindingProxy(UnboundGuid, Fixture.Sequence.Get()) }, TEXT("has no bound object"));
	TestTrue(TEXT("Rejected calls add no anim layers"), UControlRigSequencerEditorLibrary::GetAnimLayers(false).IsEmpty());

	const int32 LayerIndex = UControlRigSequencerEditorLibrary::AddAnimLayerFromControlsAndObjects({ Controls }, {});
	if (!TestEqual(TEXT("A layer is added"), LayerIndex, 1))
	{
		return false;
	}
	TestTrue(TEXT("An out of range index is rejected"), IsSingleError(CaptureScriptErrors([&Controls]()
		{
			UControlRigSequencerEditorLibrary::AddControlsAndObjectsToAnimLayer(5, { Controls }, {});
		}), TEXT("AddControlsAndObjectsToAnimLayer: Anim layer index 5 is out of range")));
	TestTrue(TEXT("The Base layer is rejected"), IsSingleError(CaptureScriptErrors([this, &Controls]()
		{
			TestFalse(TEXT("Nothing added"), UControlRigSequencerEditorLibrary::AddControlsAndObjectsToAnimLayer(0, { Controls }, {}));
		}), TEXT("AddControlsAndObjectsToAnimLayer: Items cannot be added to the Base layer")));
	TestTrue(TEXT("Empty arrays are rejected"), IsSingleError(CaptureScriptErrors([LayerIndex]()
		{
			UControlRigSequencerEditorLibrary::AddControlsAndObjectsToAnimLayer(LayerIndex, {}, {});
		}), TEXT("AddControlsAndObjectsToAnimLayer: Controls and Objects are both empty")));
	TestTrue(TEXT("Invalid items are rejected"), IsSingleError(CaptureScriptErrors([LayerIndex, &UnknownControl]()
		{
			UControlRigSequencerEditorLibrary::AddControlsAndObjectsToAnimLayer(LayerIndex, { UnknownControl }, {});
		}), TEXT("AddControlsAndObjectsToAnimLayer: Control 'NoSuchControl' does not exist on Control Rig")));
	TestTrue(TEXT("Getting the sections of an out of range layer is rejected"), IsSingleError(CaptureScriptErrors([]()
		{
			UControlRigSequencerEditorLibrary::GetAnimLayerSections(9);
		}), TEXT("GetAnimLayerSections: Anim layer index 9 is out of range")));
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
