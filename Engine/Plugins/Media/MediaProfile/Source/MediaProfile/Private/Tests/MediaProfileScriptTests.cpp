// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Blueprint/ScriptExceptionCapture.h"
#include "Containers/Array.h"
#include "Delegates/IDelegateInstance.h"
#include "Editor.h"
#include "Engine/Engine.h"
#include "Engine/SystemTimeTimecodeProvider.h"
#include "FileMediaOutput.h"
#include "FileMediaSource.h"
#include "MediaAssets/ProxyMediaSource.h"
#include "MediaOutput.h"
#include "MediaPlayer.h"
#include "MediaSource.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "Profile/IMediaProfileManager.h"
#include "Profile/MediaProfile.h"
#include "Profile/MediaProfilePlaybackManager.h"
#include "Profile/MediaProfileSettings.h"
#include "Templates/Function.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"

namespace UE::MediaProfile::Tests
{
	/** Runs InCall in a script frame, as a Python call does, and returns the errors it raised. */
	FString CaptureRaisedErrors(TFunction<void()>&& InCall)
	{
		FScopedScriptExceptionCapture Capture;
		FScopedScriptExceptionCapture::CallWithinScriptContext(MoveTemp(InCall));
		return Capture.GetCapturedMessage();
	}

	/** Sets the timecode provider a media profile applies, as a script does through its properties. */
	void SetTimecodeProvider(UMediaProfile& InProfile, UTimecodeProvider* InTimecodeProvider)
	{
		const FBoolProperty* OverrideProperty = FindFProperty<FBoolProperty>(UMediaProfile::StaticClass(), TEXT("bOverrideTimecodeProvider"));
		const FObjectProperty* ProviderProperty = FindFProperty<FObjectProperty>(UMediaProfile::StaticClass(), TEXT("TimecodeProvider"));
		if (OverrideProperty != nullptr && ProviderProperty != nullptr)
		{
			OverrideProperty->SetPropertyValue_InContainer(&InProfile, InTimecodeProvider != nullptr);
			ProviderProperty->SetObjectPropertyValue_InContainer(&InProfile, InTimecodeProvider);
		}
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMediaProfileScriptEditsTest, "Plugins.MediaProfile.ScriptEdits", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMediaProfileScriptEditsTest::RunTest(const FString& Parameters)
{
	using namespace UE::MediaProfile::Tests;

	// A raised script error is also logged.
	AddExpectedErrorPlain(TEXT("is out of range: the media profile has"), EAutomationExpectedErrorFlags::Contains, 4);
	AddExpectedErrorPlain(TEXT("was given."), EAutomationExpectedErrorFlags::Contains, 2);

	// Transactional, as a profile asset is, so that its changes can be undone.
	const TStrongObjectPtr<UMediaProfile> Profile(NewObject<UMediaProfile>(GetTransientPackage(), NAME_None, RF_Transactional));
	UFileMediaSource* SourceA = NewObject<UFileMediaSource>(Profile.Get(), TEXT("SourceA"));
	UFileMediaSource* SourceB = NewObject<UFileMediaSource>(Profile.Get(), TEXT("SourceB"));
	UFileMediaSource* SourceC = NewObject<UFileMediaSource>(Profile.Get(), TEXT("SourceC"));
	UFileMediaSource* SourceD = NewObject<UFileMediaSource>(Profile.Get(), TEXT("SourceD"));
	UFileMediaOutput* OutputA = NewObject<UFileMediaOutput>(Profile.Get(), TEXT("OutputA"));
	UFileMediaOutput* OutputB = NewObject<UFileMediaOutput>(Profile.Get(), TEXT("OutputB"));

	// The items are added with the functions the Media Profile editor uses; the script functions change them.
	const int32 FirstSource = Profile->NumMediaSources();
	Profile->AddMediaSource(SourceA);
	Profile->AddMediaSource(SourceB);
	Profile->AddMediaSource(SourceC);
	const int32 NumSources = Profile->NumMediaSources();
	TestEqual(TEXT("Three sources were added"), NumSources, FirstSource + 3);
	TestTrue(TEXT("A source is read at its index"), Profile->GetMediaSource(FirstSource + 1) == SourceB);
	TestTrue(TEXT("Reading past the end gives no source"), Profile->GetMediaSource(NumSources) == nullptr);
	TestEqual(TEXT("A source's label is its name until it is set"), Profile->GetLabelForMediaSource(FirstSource), SourceA->GetName());

	// Labels
	FString RaisedErrors = CaptureRaisedErrors([&Profile, FirstSource]()
	{
		Profile->SetLabelForMediaSourceWithUndo(FirstSource, TEXT("Camera"));
		Profile->SetLabelForMediaSourceWithUndo(FirstSource + 1, TEXT("Camera"));
		Profile->SetLabelForMediaSourceWithUndo(FirstSource + 2, TEXT("Camera"));
	});
	TestTrue(TEXT("Setting labels raises nothing"), RaisedErrors.IsEmpty());
	TestEqual(TEXT("A label that was set is read back"), Profile->GetLabelForMediaSource(FirstSource), FString(TEXT("Camera")));
	TestEqual(TEXT("A label another source has gets a number"), Profile->GetLabelForMediaSource(FirstSource + 1), FString(TEXT("Camera_1")));
	TestEqual(TEXT("and the next number when that one is taken too"), Profile->GetLabelForMediaSource(FirstSource + 2), FString(TEXT("Camera_2")));

	Profile->SetLabelForMediaSourceWithUndo(FirstSource, TEXT("Camera"));
	TestEqual(TEXT("Setting the label a source already has leaves it"), Profile->GetLabelForMediaSource(FirstSource), FString(TEXT("Camera")));

	// Set, and undo it
	Profile->SetMediaSourceWithUndo(FirstSource + 1, SourceD);
	TestTrue(TEXT("A source that was set is read back"), Profile->GetMediaSource(FirstSource + 1) == SourceD);
	TestEqual(TEXT("A label the user set stays when the source is replaced"), Profile->GetLabelForMediaSource(FirstSource + 1), FString(TEXT("Camera_1")));
	if (GEditor != nullptr && GEditor->Trans != nullptr)
	{
		TestTrue(TEXT("Setting a source can be undone"), GEditor->UndoTransaction());
		TestTrue(TEXT("Undo puts the previous source back"), Profile->GetMediaSource(FirstSource + 1) == SourceB);
	}
	else
	{
		AddInfo(TEXT("No transaction buffer: undo is not checked."));
	}

	// Refusals
	RaisedErrors = CaptureRaisedErrors([&Profile, NumSources, SourceD]() { Profile->SetMediaSourceWithUndo(NumSources, SourceD); });
	TestTrue(TEXT("Setting a source past the end raises"), RaisedErrors.Contains(TEXT("is out of range")));
	RaisedErrors = CaptureRaisedErrors([&Profile]() { Profile->SetLabelForMediaSourceWithUndo(-1, TEXT("Nowhere")); });
	TestTrue(TEXT("Labelling a source at a negative index raises"), RaisedErrors.Contains(TEXT("is out of range")));
	RaisedErrors = CaptureRaisedErrors([&Profile, FirstSource]() { Profile->SetMediaSourceWithUndo(FirstSource, nullptr); });
	TestTrue(TEXT("Setting no source raises"), RaisedErrors.Contains(TEXT("No media source was given.")));
	TestTrue(TEXT("A refused change leaves the source as it was"), Profile->GetMediaSource(FirstSource) == SourceA);

	// Outputs: the same functions on the other list
	const int32 FirstOutput = Profile->NumMediaOutputs();
	Profile->AddMediaOutput(OutputA);
	const int32 NumOutputs = Profile->NumMediaOutputs();
	TestEqual(TEXT("One output was added"), NumOutputs, FirstOutput + 1);
	Profile->SetMediaOutputWithUndo(FirstOutput, OutputA);
	TestEqual(TEXT("Setting the output an index already has leaves its label"), Profile->GetLabelForMediaOutput(FirstOutput), OutputA->GetName());
	Profile->SetLabelForMediaOutputWithUndo(FirstOutput, TEXT("Program"));
	TestEqual(TEXT("An output label that was set is read back"), Profile->GetLabelForMediaOutput(FirstOutput), FString(TEXT("Program")));
	Profile->SetMediaOutputWithUndo(FirstOutput, OutputB);
	TestTrue(TEXT("An output that was set is read back"), Profile->GetMediaOutput(FirstOutput) == OutputB);
	RaisedErrors = CaptureRaisedErrors([&Profile, NumOutputs, OutputB]() { Profile->SetMediaOutputWithUndo(NumOutputs, OutputB); });
	TestTrue(TEXT("Setting an output past the end raises"), RaisedErrors.Contains(TEXT("is out of range")));
	RaisedErrors = CaptureRaisedErrors([&Profile, NumOutputs]() { Profile->SetLabelForMediaOutputWithUndo(NumOutputs, TEXT("Nowhere")); });
	TestTrue(TEXT("Labelling an output past the end raises"), RaisedErrors.Contains(TEXT("is out of range")));
	RaisedErrors = CaptureRaisedErrors([&Profile, FirstOutput]() { Profile->SetMediaOutputWithUndo(FirstOutput, nullptr); });
	TestTrue(TEXT("Setting no output raises"), RaisedErrors.Contains(TEXT("No media output was given.")));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMediaProfileScriptPlaybackTest, "Plugins.MediaProfile.ScriptPlayback", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMediaProfileScriptPlaybackTest::RunTest(const FString& Parameters)
{
	using namespace UE::MediaProfile::Tests;

	// A raised script error is also logged.
	AddExpectedErrorPlain(TEXT("is not a media source of media profile"), EAutomationExpectedErrorFlags::Contains, 5);

	const TStrongObjectPtr<UMediaProfile> Profile(NewObject<UMediaProfile>(GetTransientPackage()));
	UFileMediaSource* Source = NewObject<UFileMediaSource>(Profile.Get(), TEXT("Source"));
	UFileMediaSource* OtherSource = NewObject<UFileMediaSource>(GetTransientPackage(), TEXT("OtherSource"));
	Profile->AddMediaSource(Source);

	UMediaProfilePlaybackManager* Manager = Profile->GetPlaybackManager();
	if (Manager == nullptr)
	{
		AddError(TEXT("The profile has no playback manager."));
		return false;
	}

	// A source of the profile that was never opened
	bool bIsOpen = true;
	UMediaPlayer* Player = nullptr;
	FString RaisedErrors = CaptureRaisedErrors([Manager, Source, &bIsOpen, &Player]()
	{
		bIsOpen = Manager->IsSourceOpenForScript(Source);
		Player = Manager->GetSourceMediaPlayerForScript(Source);
		Manager->CloseSourceForScript(Source);
	});
	TestTrue(TEXT("Asking about a source that was never opened, and closing it, raise nothing"), RaisedErrors.IsEmpty());
	TestFalse(TEXT("A source that was never opened is not open"), bIsOpen);
	TestTrue(TEXT("A source that was never opened has no media player"), Player == nullptr);

	// A source that is not in the profile, and no source
	for (UMediaSource* NotInProfile : { static_cast<UMediaSource*>(OtherSource), static_cast<UMediaSource*>(nullptr) })
	{
		UAsyncFunctionResultVoid* Result = nullptr;
		RaisedErrors = CaptureRaisedErrors([Manager, NotInProfile, &Result]() { Result = Manager->OpenSourceAsync(NotInProfile); });
		TestTrue(TEXT("Opening a source that is not in the profile raises"), RaisedErrors.Contains(TEXT("is not a media source of media profile")));
		TestTrue(TEXT("and returns nothing to wait for"), Result == nullptr);
	}
	RaisedErrors = CaptureRaisedErrors([Manager, OtherSource]() { Manager->CloseSourceForScript(OtherSource); });
	TestTrue(TEXT("Closing a source that is not in the profile raises"), RaisedErrors.Contains(OtherSource->GetName()));
	RaisedErrors = CaptureRaisedErrors([Manager, OtherSource]() { Manager->IsSourceOpenForScript(OtherSource); });
	TestTrue(TEXT("Asking whether a source that is not in the profile is open raises"), RaisedErrors.Contains(OtherSource->GetName()));
	RaisedErrors = CaptureRaisedErrors([Manager, OtherSource]() { Manager->GetSourceMediaPlayerForScript(OtherSource); });
	TestTrue(TEXT("Asking for the media player of a source that is not in the profile raises"), RaisedErrors.Contains(OtherSource->GetName()));
	TestTrue(TEXT("A source that is not in the profile has no media texture"), Manager->GetSourceMediaTexture(OtherSource) == nullptr);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMediaProfileScriptListsTest, "Plugins.MediaProfile.ScriptLists", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMediaProfileScriptListsTest::RunTest(const FString& Parameters)
{
	using namespace UE::MediaProfile::Tests;

	// A raised script error is also logged.
	AddExpectedErrorPlain(TEXT("is out of range: the media profile has"), EAutomationExpectedErrorFlags::Contains, 5);
	AddExpectedErrorPlain(TEXT("the most it can have."), EAutomationExpectedErrorFlags::Contains, 2);

	// Transactional, as a profile asset is, so that its changes can be undone.
	const TStrongObjectPtr<UMediaProfile> Profile(NewObject<UMediaProfile>(GetTransientPackage(), NAME_None, RF_Transactional));
	UFileMediaSource* SourceA = NewObject<UFileMediaSource>(Profile.Get(), TEXT("SourceA"));
	UFileMediaSource* SourceB = NewObject<UFileMediaSource>(Profile.Get(), TEXT("SourceB"));
	UFileMediaSource* SourceC = NewObject<UFileMediaSource>(Profile.Get(), TEXT("SourceC"));
	UFileMediaOutput* OutputA = NewObject<UFileMediaOutput>(Profile.Get(), TEXT("OutputA"));
	UFileMediaOutput* OutputB = NewObject<UFileMediaOutput>(Profile.Get(), TEXT("OutputB"));

	struct FRemovedItem
	{
		UClass* Type = nullptr;
		int32 Index = INDEX_NONE;
		UObject* Item = nullptr;
	};
	TArray<FRemovedItem> RemovedItems;
	const FDelegateHandle RemovingHandle = UMediaProfile::OnMediaItemRemoving().AddLambda([&RemovedItems, &Profile](UMediaProfile* InProfile, UClass* InType, int32 InIndex)
	{
		if (InProfile == Profile.Get())
		{
			UObject* Item = InType == UMediaSource::StaticClass() ? static_cast<UObject*>(InProfile->GetMediaSource(InIndex)) : InProfile->GetMediaOutput(InIndex);
			RemovedItems.Add({ InType, InIndex, Item });
		}
	});
	int32 NumChangesAnnounced = 0;
	const FDelegateHandle ChangedHandle = UMediaProfile::OnMediaItemsChanged().AddLambda([&NumChangesAnnounced, &Profile](UMediaProfile* InProfile)
	{
		NumChangesAnnounced += InProfile == Profile.Get() ? 1 : 0;
	});
	ON_SCOPE_EXIT
	{
		UMediaProfile::OnMediaItemRemoving().Remove(RemovingHandle);
		UMediaProfile::OnMediaItemsChanged().Remove(ChangedHandle);
	};

	const bool bCanUndo = GEditor != nullptr && GEditor->Trans != nullptr;
	if (!bCanUndo)
	{
		AddInfo(TEXT("No transaction buffer: undo is not checked."));
	}
	const auto SourcesAre = [&Profile](std::initializer_list<UMediaSource*> InExpected)
	{
		int32 Index = 0;
		for (const UMediaSource* Expected : InExpected)
		{
			if (Profile->GetMediaSource(Index++) != Expected)
			{
				return false;
			}
		}
		return Profile->NumMediaSources() == Index;
	};

	// Add
	TestEqual(TEXT("A new profile has no source"), Profile->NumMediaSources(), 0);
	FString RaisedErrors = CaptureRaisedErrors([this, &Profile, SourceA, SourceB, SourceC]()
	{
		TestEqual(TEXT("The first source is added at index 0"), Profile->AddMediaSourceWithUndo(SourceA), 0);
		TestEqual(TEXT("The next one at index 1"), Profile->AddMediaSourceWithUndo(SourceB), 1);
		TestEqual(TEXT("and the next at index 2"), Profile->AddMediaSourceWithUndo(SourceC), 2);
	});
	TestTrue(TEXT("Adding sources raises nothing"), RaisedErrors.IsEmpty());
	TestEqual(TEXT("Each add was announced"), NumChangesAnnounced, 3);
	TestTrue(TEXT("The sources are in the order they were added"), SourcesAre({ SourceA, SourceB, SourceC }));
	TestEqual(TEXT("An added source is labelled with its name"), Profile->GetLabelForMediaSource(1), SourceB->GetName());

	TestEqual(TEXT("Adding no source adds an empty slot"), Profile->AddMediaSourceWithUndo(nullptr), 3);
	TestTrue(TEXT("The empty slot is the last one"), SourcesAre({ SourceA, SourceB, SourceC, nullptr }));
	if (bCanUndo)
	{
		TestTrue(TEXT("Adding can be undone"), GEditor->UndoTransaction());
	}
	else
	{
		Profile->RemoveMediaSource(3);
	}
	TestTrue(TEXT("Undo takes the added slot away"), SourcesAre({ SourceA, SourceB, SourceC }));

	// Move
	Profile->SetLabelForMediaSourceWithUndo(0, TEXT("Camera"));
	TestTrue(TEXT("Moving the first source to the end says it moved"), Profile->MoveMediaSourceWithUndo(0, 2));
	TestTrue(TEXT("The sources after it moved up by one"), SourcesAre({ SourceB, SourceC, SourceA }));
	TestEqual(TEXT("The label moved with its source"), Profile->GetLabelForMediaSource(2), FString(TEXT("Camera")));
	if (bCanUndo)
	{
		TestTrue(TEXT("Moving can be undone"), GEditor->UndoTransaction());
	}
	else
	{
		Profile->MoveMediaSource(2, 0);
	}
	TestTrue(TEXT("Undo puts the order back"), SourcesAre({ SourceA, SourceB, SourceC }));

	// Remove
	Profile->RemoveMediaSourceWithUndo(1);
	TestTrue(TEXT("The removed source is gone and the next one took its index"), SourcesAre({ SourceA, SourceC }));
	if (RemovedItems.Num() == 1)
	{
		TestTrue(TEXT("The removal was announced with the type, the index and the source still in place"),
			RemovedItems[0].Type == UMediaSource::StaticClass() && RemovedItems[0].Index == 1 && RemovedItems[0].Item == SourceB);
	}
	else
	{
		AddError(FString::Printf(TEXT("One removal should have been announced, not %d."), RemovedItems.Num()));
	}
	if (bCanUndo)
	{
		TestTrue(TEXT("Removing can be undone"), GEditor->UndoTransaction());
		TestTrue(TEXT("Undo puts the removed source back at its index"), SourcesAre({ SourceA, SourceB, SourceC }));
		TestEqual(TEXT("and its label"), Profile->GetLabelForMediaSource(1), SourceB->GetName());
	}

	// Refusals
	const int32 NumSources = Profile->NumMediaSources();
	NumChangesAnnounced = 0;
	Profile->MoveMediaSourceWithUndo(0, 1);
	Profile->RemoveMediaSourceWithUndo(1);
	Profile->AddMediaSourceWithUndo(SourceA);
	TestEqual(TEXT("A move, a remove and an add were each announced"), NumChangesAnnounced, 3);
	NumChangesAnnounced = 0;
	RaisedErrors = CaptureRaisedErrors([&Profile, NumSources]() { Profile->RemoveMediaSourceWithUndo(NumSources); });
	TestTrue(TEXT("Removing a source past the end raises"), RaisedErrors.Contains(TEXT("is out of range")));
	RaisedErrors = CaptureRaisedErrors([this, &Profile, NumSources]()
	{
		TestFalse(TEXT("Moving a source past the end says it did not move"), Profile->MoveMediaSourceWithUndo(0, NumSources));
	});
	TestTrue(TEXT("Moving a source past the end raises"), RaisedErrors.Contains(TEXT("is out of range")));
	RaisedErrors = CaptureRaisedErrors([&Profile]() { Profile->MoveMediaSourceWithUndo(-1, 0); });
	TestTrue(TEXT("Moving a source from a negative index raises"), RaisedErrors.Contains(TEXT("is out of range")));
	TestEqual(TEXT("A refused change leaves the sources as they were"), Profile->NumMediaSources(), NumSources);
	TestEqual(TEXT("A refused change is not announced"), NumChangesAnnounced, 0);

	for (int32 Slot = Profile->NumMediaSources(); Slot < UMediaProfile::MaxNumMediaItems; ++Slot)
	{
		Profile->AddMediaSourceWithUndo(nullptr);
	}
	RaisedErrors = CaptureRaisedErrors([this, &Profile]()
	{
		TestEqual(TEXT("Adding to a full profile gives no index"), Profile->AddMediaSourceWithUndo(nullptr), static_cast<int32>(INDEX_NONE));
	});
	TestTrue(TEXT("Adding a source to a full profile raises"), RaisedErrors.Contains(TEXT("the most it can have")));
	TestEqual(TEXT("A full profile stays at the maximum"), Profile->NumMediaSources(), UMediaProfile::MaxNumMediaItems);

	// Outputs: the same functions on the other list
	RemovedItems.Reset();
	TestEqual(TEXT("The first output is added at index 0"), Profile->AddMediaOutputWithUndo(OutputA), 0);
	TestEqual(TEXT("The next one at index 1"), Profile->AddMediaOutputWithUndo(OutputB), 1);
	TestTrue(TEXT("Moving the second output to the front says it moved"), Profile->MoveMediaOutputWithUndo(1, 0));
	TestTrue(TEXT("The outputs changed places"), Profile->GetMediaOutput(0) == OutputB && Profile->GetMediaOutput(1) == OutputA);
	Profile->RemoveMediaOutputWithUndo(0);
	TestTrue(TEXT("The removed output is gone"), Profile->NumMediaOutputs() == 1 && Profile->GetMediaOutput(0) == OutputA);
	TestTrue(TEXT("The output removal was announced"),
		RemovedItems.Num() == 1 && RemovedItems[0].Type == UMediaOutput::StaticClass() && RemovedItems[0].Index == 0 && RemovedItems[0].Item == OutputB);
	RaisedErrors = CaptureRaisedErrors([&Profile]() { Profile->RemoveMediaOutputWithUndo(1); });
	TestTrue(TEXT("Removing an output past the end raises"), RaisedErrors.Contains(TEXT("is out of range")));
	RaisedErrors = CaptureRaisedErrors([&Profile]() { Profile->MoveMediaOutputWithUndo(0, 1); });
	TestTrue(TEXT("Moving an output past the end raises"), RaisedErrors.Contains(TEXT("is out of range")));
	for (int32 Slot = Profile->NumMediaOutputs(); Slot < UMediaProfile::MaxNumMediaItems; ++Slot)
	{
		Profile->AddMediaOutputWithUndo(nullptr);
	}
	RaisedErrors = CaptureRaisedErrors([&Profile]() { Profile->AddMediaOutputWithUndo(nullptr); });
	TestTrue(TEXT("Adding an output to a full profile raises"), RaisedErrors.Contains(TEXT("the most it can have")));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMediaProfileMakeCurrentTest, "Plugins.MediaProfile.MakeCurrent", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMediaProfileMakeCurrentTest::RunTest(const FString& Parameters)
{
	// The default media proxies are content of the MediaFrameworkUtilities plugin, and a play session keeps the project's proxies.
	if (!FPackageName::MountPointExists(TEXT("/MediaFrameworkUtilities/")) || GEditor == nullptr || GEditor->IsPlaySessionInProgress())
	{
		AddInfo(TEXT("Skipped: the MediaFrameworkUtilities plugin is not enabled, or a play session is in progress."));
		return true;
	}

	IMediaProfileManager& Manager = IMediaProfileManager::Get();
	UMediaProfileSettings* Settings = GetMutableDefault<UMediaProfileSettings>();
	const TStrongObjectPtr<UMediaProfile> PreviousProfile(Manager.GetCurrentMediaProfile());
	ON_SCOPE_EXIT
	{
		Manager.SetCurrentMediaProfile(nullptr);
		// The test changes the proxies in memory only, so the project's file still has the ones to put back.
		Settings->ReloadConfig();
		Manager.SetCurrentMediaProfile(PreviousProfile.Get());
	};

	Manager.SetCurrentMediaProfile(nullptr);
	constexpr bool bSilent = true;
	Settings->FillDefaultMediaSourceProxies(1, bSilent);
	Settings->FillDefaultMediaOutputProxies(1, bSilent);

	const TStrongObjectPtr<UMediaProfile> LargerProfile(NewObject<UMediaProfile>());
	for (int32 Index = 0; Index < 3; ++Index)
	{
		LargerProfile->AddMediaSource(NewObject<UFileMediaSource>(LargerProfile.Get()));
	}
	for (int32 Index = 0; Index < 2; ++Index)
	{
		LargerProfile->AddMediaOutput(NewObject<UFileMediaOutput>(LargerProfile.Get()));
	}

	Manager.SetCurrentMediaProfile(LargerProfile.Get());
	TestTrue(TEXT("The profile is the current one"), Manager.GetCurrentMediaProfile() == LargerProfile.Get());
	TestEqual(TEXT("A profile with more sources than the project had proxies keeps them"), LargerProfile->NumMediaSources(), 3);
	TestEqual(TEXT("And its outputs"), LargerProfile->NumMediaOutputs(), 2);
	TestEqual(TEXT("The source proxies took the profile's number"), Manager.GetAllMediaSourceProxy().Num(), 3);
	TestEqual(TEXT("The output proxies took the profile's number"), Manager.GetAllMediaOutputProxy().Num(), 2);
	TestEqual(TEXT("The settings hold the same source proxies"), Settings->LoadMediaSourceProxies().Num(), 3);
	TestEqual(TEXT("The settings hold the same output proxies"), Settings->LoadMediaOutputProxies().Num(), 2);

	const TStrongObjectPtr<UMediaProfile> EmptyProfile(NewObject<UMediaProfile>());
	Manager.SetCurrentMediaProfile(EmptyProfile.Get());
	TestEqual(TEXT("A profile with fewer sources than the project had proxies gets no empty slot"), EmptyProfile->NumMediaSources(), 0);
	TestEqual(TEXT("Nor for outputs"), EmptyProfile->NumMediaOutputs(), 0);
	TestEqual(TEXT("The source proxies followed"), Manager.GetAllMediaSourceProxy().Num(), 0);
	TestEqual(TEXT("The output proxies followed"), Manager.GetAllMediaOutputProxy().Num(), 0);
	TestEqual(TEXT("The profile that was the current one keeps its sources"), LargerProfile->NumMediaSources(), 3);
	TestEqual(TEXT("The profile that was the current one keeps its outputs"), LargerProfile->NumMediaOutputs(), 2);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMediaProfileScriptApplyTest, "Plugins.MediaProfile.ScriptApply", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMediaProfileScriptApplyTest::RunTest(const FString& Parameters)
{
	using namespace UE::MediaProfile::Tests;

	// Making a media profile current gives the project the default media proxies, which are content of the MediaFrameworkUtilities plugin.
	if (!FPackageName::MountPointExists(TEXT("/MediaFrameworkUtilities/")) || GEditor == nullptr || GEditor->IsPlaySessionInProgress())
	{
		AddInfo(TEXT("Skipped: the MediaFrameworkUtilities plugin is not enabled, or a play session is in progress."));
		return true;
	}

	// A raised script error is also logged.
	AddExpectedErrorPlain(TEXT("is not the current media profile"), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedErrorPlain(TEXT("of each at most"), EAutomationExpectedErrorFlags::Contains, 1);

	IMediaProfileManager& Manager = IMediaProfileManager::Get();
	UMediaProfileSettings* Settings = GetMutableDefault<UMediaProfileSettings>();
	const TStrongObjectPtr<UMediaProfile> PreviousProfile(Manager.GetCurrentMediaProfile());
	ON_SCOPE_EXIT
	{
		Manager.SetCurrentMediaProfile(nullptr);
		// The test changes the proxies in memory only, so the project's file still has the ones to put back.
		Settings->ReloadConfig();
		Manager.SetCurrentMediaProfile(PreviousProfile.Get());
	};

	Manager.SetCurrentMediaProfile(nullptr);

	const TStrongObjectPtr<UMediaProfile> Profile(NewObject<UMediaProfile>());
	UFileMediaSource* Source = NewObject<UFileMediaSource>(Profile.Get());
	Profile->AddMediaSource(Source);
	USystemTimeTimecodeProvider* Provider = NewObject<USystemTimeTimecodeProvider>(Profile.Get());

	FString RaisedErrors = CaptureRaisedErrors([&Profile]() { Profile->ApplyForScript(); });
	TestTrue(TEXT("Applying a profile that is not the current one raises"), RaisedErrors.Contains(TEXT("is not the current media profile")));

	Manager.SetCurrentMediaProfile(Profile.Get());
	UTimecodeProvider* const EngineProvider = GEngine->GetTimecodeProvider();

	SetTimecodeProvider(*Profile, Provider);
	TestTrue(TEXT("A timecode provider set on the current profile does not reach the engine by itself"), GEngine->GetTimecodeProvider() == EngineProvider);
	RaisedErrors = CaptureRaisedErrors([&Profile]() { Profile->ApplyForScript(); });
	TestTrue(TEXT("Applying the current profile raises nothing"), RaisedErrors.IsEmpty());
	TestTrue(TEXT("Applying the current profile gives the engine its timecode provider"), GEngine->GetTimecodeProvider() == Provider);

	const TArray<UProxyMediaSource*> SourceProxies = Manager.GetAllMediaSourceProxy();
	TestTrue(TEXT("The source proxy still leads to the profile's source"), SourceProxies.Num() == 1 && SourceProxies[0] != nullptr && SourceProxies[0]->GetMediaSource() == Source);

	SetTimecodeProvider(*Profile, nullptr);
	RaisedErrors = CaptureRaisedErrors([&Profile]() { Profile->ApplyForScript(); });
	TestTrue(TEXT("Applying the profile without its timecode provider raises nothing"), RaisedErrors.IsEmpty());
	TestTrue(TEXT("and gives the engine back the timecode provider it had"), GEngine->GetTimecodeProvider() == EngineProvider);

	// Added without the proxies following, as a write of the profile's list of sources does.
	Profile->AddMediaSource(NewObject<UFileMediaSource>(Profile.Get()));
	RaisedErrors = CaptureRaisedErrors([&Profile]() { Profile->ApplyForScript(); });
	TestTrue(TEXT("Applying a profile with more sources than there are proxies raises nothing"), RaisedErrors.IsEmpty());
	TestEqual(TEXT("It keeps its sources"), Profile->NumMediaSources(), 2);
	TestEqual(TEXT("The source proxies took its number"), Manager.GetAllMediaSourceProxy().Num(), 2);

	// A removal leaves the manager with the proxies it had.
	const TArray<UProxyMediaSource*> TwoSourceProxies = Manager.GetAllMediaSourceProxy();
	Profile->RemoveMediaSource(1);
	RaisedErrors = CaptureRaisedErrors([&Profile]() { Profile->ApplyForScript(); });
	TestTrue(TEXT("Applying a profile after a source was removed raises nothing"), RaisedErrors.IsEmpty());
	TestEqual(TEXT("It has one source less"), Profile->NumMediaSources(), 1);
	TestEqual(TEXT("The source proxies followed"), Manager.GetAllMediaSourceProxy().Num(), 1);
	TestTrue(TEXT("The proxy that is no longer used leads to no source"), TwoSourceProxies.Num() == 2 && TwoSourceProxies[1] != nullptr && TwoSourceProxies[1]->GetMediaSource() == nullptr);

	// A list longer than a profile can have, which only a write of the list makes. There are no default proxies for it.
	while (Profile->NumMediaSources() <= UMediaProfile::MaxNumMediaItems)
	{
		Profile->AddMediaSource(NewObject<UFileMediaSource>(Profile.Get()));
	}
	RaisedErrors = CaptureRaisedErrors([&Profile]() { Profile->ApplyForScript(); });
	TestTrue(TEXT("Applying a profile with more sources than a profile can have raises"), RaisedErrors.Contains(TEXT("of each at most")));
	TestEqual(TEXT("It keeps its sources"), Profile->NumMediaSources(), UMediaProfile::MaxNumMediaItems + 1);
	TestEqual(TEXT("and the source proxies are the ones it was applied with"), Manager.GetAllMediaSourceProxy().Num(), 1);

	Manager.SetCurrentMediaProfile(nullptr);
	Manager.SetCurrentMediaProfile(Profile.Get());
	TestEqual(TEXT("Made current, it is cut to the most a profile can have"), Profile->NumMediaSources(), UMediaProfile::MaxNumMediaItems);

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
