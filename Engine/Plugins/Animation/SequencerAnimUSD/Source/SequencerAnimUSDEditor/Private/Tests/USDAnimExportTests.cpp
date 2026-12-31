// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Channels/MovieSceneDoubleChannel.h"
#include "Components/StaticMeshComponent.h"
#include "Editor.h"
#include "Engine/StaticMeshActor.h"
#include "HAL/FileManager.h"
#include "LevelSequence.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "MovieScene.h"
#include "Sections/MovieScene3DTransformSection.h"
#include "Tests/USDAnimTestUtils.h"
#include "Tracks/MovieScene3DTransformTrack.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "USDAnimExporter.h"
#include "USDAnimReader.h"
#include "USDAnimTypes.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDExportTransformTrackTest,
	"Plugins.SequencerAnimUSD.Export.TransformTrack",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

/** Exports an actor with a keyed Transform track, then reads back its source keys and the baked actor transform. */
bool FSequencerAnimUSDExportTransformTrackTest::RunTest(const FString& Parameters)
{
#if USE_USD_SDK
	using namespace UE::SequencerAnimUSD;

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
	Actor->SetActorLabel(TEXT("USDAnimExportActor"));
	Actor->GetStaticMeshComponent()->SetMobility(EComponentMobility::Movable);
	const FVector StartLocation(5.0, 6.0, 7.0);
	Actor->SetActorLocation(StartLocation);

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
	Section->TimecodeSource = FMovieSceneTimecodeSource(FTimecode(1, 0, 0, 0, false));

	FExportRequest Request;
	Request.World = World;
	Request.Sequence = Sequence.Get();
	Request.Bindings = { BindingGuid };
	const FString FilePath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDExport-"), TEXT(".usda"));
	ON_SCOPE_EXIT
	{
		IFileManager::Get().Delete(*FilePath);
	};

	const FUSDAnimResult Result = ExportToFile(Request, FilePath);
	for (const FString& Error : Result.Messages.Errors)
	{
		AddError(Error);
	}
	TestTrue(TEXT("Export succeeded"), Result.bSuccess);
	// With no Sequencer open on the sequence, the export evaluates it with a transient player, which puts the level back after
	TestTrue(TEXT("The export puts the actor back where it stood"), Actor->GetActorLocation().Equals(StartLocation, 1.e-3));
	TestEqual(TEXT("Baked frames (0 to 30 inclusive)"), Result.Header.BakeFrameCount, 31);
	if (!TestEqual(TEXT("Written characters"), Result.Header.CharacterNames.Num(), 1))
	{
		return false;
	}

	FUSDAnimFile File;
	FUSDAnimMessages ReadMessages;
	if (!TestTrue(TEXT("File reads back"), ReadFile(FilePath, File, ReadMessages)))
	{
		for (const FString& Error : ReadMessages.Errors)
		{
			AddError(Error);
		}
		return false;
	}
	Tests::TestValidates(*this, TEXT("Validating the export"), FilePath);
	if (!TestEqual(TEXT("Characters"), File.Characters.Num(), 1) || !TestEqual(TEXT("Components"), File.Characters[0].Components.Num(), 1))
	{
		return false;
	}
	const FUSDAnimCharacter& Character = File.Characters[0];
	TestTrue(TEXT("Binding"), Character.BindingGuid == BindingGuid);
	TestEqual(TEXT("Actor label"), Character.ActorLabel, FString(TEXT("USDAnimExportActor")));
	const FUSDAnimComponent& Component = Character.Components[0];
	TestTrue(TEXT("Component is the actor root"), Component.Kind == EUSDAnimComponentKind::ActorRoot);
	if (!TestEqual(TEXT("Tracks"), Component.Tracks.Num(), 1) || !TestEqual(TEXT("Sections"), Component.Tracks[0].Sections.Num(), 1))
	{
		return false;
	}
	TestTrue(TEXT("Track is a Transform track"), Component.Tracks[0].Kind == EUSDAnimTrackKind::Transform);
	const FUSDAnimSection& ExportedSection = Component.Tracks[0].Sections[0];
	if (!TestEqual(TEXT("Transform channels"), ExportedSection.Channels.Num(), 9))
	{
		return false;
	}
	const FUSDAnimChannel& ExportedX = ExportedSection.Channels[0];
	TestEqual(TEXT("Location.X name"), ExportedX.Name, FString(TEXT("Location.X")));
	TestTrue(TEXT("Location.X key times"), ExportedX.Times == TArray<int32>({ 0, OneSecond.Value }));
	TestTrue(TEXT("Location.X key values"), ExportedX.Values == TArray<double>({ 0.0, 100.0 }));
	TestFalse(TEXT("A section with no start frame writes no timecode"), ExportedSection.bHasTimecode);

	// A section with a start frame writes its TimecodeSource, unless it is the default FTimecode()
	const auto ExportSectionTimecode = [&Request](bool& bOutHasTimecode, FTimecode& OutTimecode)
	{
		const FString TimecodePath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDExport-"), TEXT(".usda"));
		const FUSDAnimResult TimecodeResult = ExportToFile(Request, TimecodePath);
		FUSDAnimFile TimecodeFile;
		FUSDAnimMessages TimecodeMessages;
		const bool bRead = TimecodeResult.bSuccess && ReadFile(TimecodePath, TimecodeFile, TimecodeMessages) && TimecodeFile.Characters.Num() == 1
			&& TimecodeFile.Characters[0].Components.Num() == 1 && TimecodeFile.Characters[0].Components[0].Tracks.Num() == 1
			&& TimecodeFile.Characters[0].Components[0].Tracks[0].Sections.Num() == 1;
		IFileManager::Get().Delete(*TimecodePath);
		if (bRead)
		{
			const FUSDAnimSection& TimecodeSection = TimecodeFile.Characters[0].Components[0].Tracks[0].Sections[0];
			bOutHasTimecode = TimecodeSection.bHasTimecode;
			OutTimecode = TimecodeSection.Timecode;
		}
		return bRead;
	};
	Section->SetRange(TRange<FFrameNumber>::AtLeast(FFrameNumber(0)));
	bool bHasTimecode = false;
	FTimecode Timecode;
	if (TestTrue(TEXT("The section with a start frame exports"), ExportSectionTimecode(bHasTimecode, Timecode)))
	{
		TestTrue(TEXT("A section with a start frame writes its timecode"), bHasTimecode && Timecode == FTimecode(1, 0, 0, 0, false));
	}
	Section->TimecodeSource = FMovieSceneTimecodeSource();
	bHasTimecode = true;
	if (TestTrue(TEXT("The section with the default timecode exports"), ExportSectionTimecode(bHasTimecode, Timecode)))
	{
		TestFalse(TEXT("A section with the default timecode writes none"), bHasTimecode);
	}
	Section->SetRange(TRange<FFrameNumber>::All());

	// The character carries the actor's baked world transform, read back from its prim: Location.X is 50 halfway through
	if (TestEqual(TEXT("Baked transforms read back (0 to 30 inclusive)"), Character.BakedTransforms.Num(), 31))
	{
		TestEqual(TEXT("Baked Location.X at frame 15"), Character.BakedTransforms[15].GetLocation().X, 50.0, 1.e-3);
	}
	return true;
#else
	return true;
#endif // USE_USD_SDK
}

#endif // WITH_DEV_AUTOMATION_TESTS
