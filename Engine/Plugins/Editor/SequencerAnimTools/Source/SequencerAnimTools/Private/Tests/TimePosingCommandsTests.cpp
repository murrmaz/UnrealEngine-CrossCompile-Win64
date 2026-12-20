// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "TimePosing/TimePosingCommands.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Framework/Commands/UICommandInfo.h"
#include "Framework/Commands/UICommandList.h"
#include "ISequencer.h"
#include "LevelSequence.h"
#include "LevelSequenceEditorBlueprintLibrary.h"
#include "Misc/AutomationTest.h"
#include "Misc/Guid.h"
#include "Misc/ScopeExit.h"
#include "Styling/SlateTypes.h"
#include "Tests/ScopedConfigRestore.h"
#include "TimePosing/CurveEditor/CurveEditorTimePosingToolExtension.h"
#include "TimePosing/Sequencer/TimePosingSequencerExtension.h"
#include "TimePosing/TimePosingSettings.h"
#include "TimePosing/TimePosingTypes.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

namespace UE::AIE::TimePosing::Tests
{
	/** Checks that InCommandBindings maps each link mode command, and that running it sets and checks that mode. */
	void TestLinkModeCommands(FAutomationTestBase& InTest, const FUICommandList& InCommandBindings, const TCHAR* InPlaceName)
	{
		UTimePosingSettings* Settings = GetMutableDefault<UTimePosingSettings>();
		const FTimePosingCommands& Commands = FTimePosingCommands::Get();
		const TPair<TSharedPtr<FUICommandInfo>, ETimePosingLinkMode> LinkModeCommands[] =
		{
			{ Commands.LinkToCurrentFrame, ETimePosingLinkMode::CurrentFrame },
			{ Commands.LinkAroundRange,    ETimePosingLinkMode::AroundRange },
			{ Commands.KeepRangeFixed,     ETimePosingLinkMode::Fixed },
		};
		for (const TPair<TSharedPtr<FUICommandInfo>, ETimePosingLinkMode>& LinkModeCommand : LinkModeCommands)
		{
			if (!LinkModeCommand.Key.IsValid())
			{
				InTest.AddError(TEXT("A link mode command is not registered"));
				continue;
			}

			const TSharedRef<const FUICommandInfo> Command = LinkModeCommand.Key.ToSharedRef();
			const FString CommandName = Command->GetCommandName().ToString();
			if (!InTest.TestTrue(*FString::Printf(TEXT("%s binds %s"), InPlaceName, *CommandName), InCommandBindings.IsActionMapped(Command)))
			{
				continue;
			}

			Settings->LinkMode = LinkModeCommand.Value == ETimePosingLinkMode::Fixed ? ETimePosingLinkMode::CurrentFrame : ETimePosingLinkMode::Fixed;
			InTest.TestTrue(*FString::Printf(TEXT("%s is unchecked under another mode"), *CommandName), InCommandBindings.GetCheckState(Command) == ECheckBoxState::Unchecked);
			InTest.TestTrue(*FString::Printf(TEXT("%s can run"), *CommandName), InCommandBindings.CanExecuteAction(Command));
			InTest.TestTrue(*FString::Printf(TEXT("%s runs"), *CommandName), InCommandBindings.ExecuteAction(Command));
			InTest.TestTrue(*FString::Printf(TEXT("%s sets the link mode"), *CommandName), Settings->LinkMode == LinkModeCommand.Value);
			InTest.TestTrue(*FString::Printf(TEXT("%s is checked"), *CommandName), InCommandBindings.GetCheckState(Command) == ECheckBoxState::Checked);
		}
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTimePosingCurveEditorBindsLinkModesTest,
	"Editor.SequencerAnimTools.TimePosing.CurveEditorBindsLinkModes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FTimePosingCurveEditorBindsLinkModesTest::RunTest(const FString& Parameters)
{
	using namespace UE::AIE::TimePosing;

	if (!FTimePosingCommands::IsRegistered())
	{
		AddError(TEXT("The Time Posing commands are not registered"));
		return false;
	}

	FScopedConfigRestore RestoreSettings(GetMutableDefault<UTimePosingSettings>());

	// A marking menu over the Curve Editor looks commands up in the list the Curve Editor hands its tool extensions.
	const TSharedRef<FUICommandList> CommandBindings = MakeShared<FUICommandList>();
	FCurveEditorTimePosingToolExtension Extension{TWeakPtr<FCurveEditor>()};
	Extension.BindCommands(CommandBindings);

	TestTrue(TEXT("The Curve Editor binds the Time Posing toggle"), CommandBindings->IsActionMapped(FTimePosingCommands::Get().ActivateTimePosingTool));
	Tests::TestLinkModeCommands(*this, *CommandBindings, TEXT("The Curve Editor"));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTimePosingSequencerBindsCommandsTest,
	"Editor.SequencerAnimTools.TimePosing.SequencerBindsCommands",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FTimePosingSequencerBindsCommandsTest::RunTest(const FString& Parameters)
{
	using namespace UE::AIE::TimePosing;

	if (!FTimePosingCommands::IsRegistered())
	{
		AddError(TEXT("The Time Posing commands are not registered"));
		return false;
	}

	FScopedConfigRestore RestoreSettings(GetMutableDefault<UTimePosingSettings>());

	const TWeakObjectPtr<ULevelSequence> PreviousSequence = ULevelSequenceEditorBlueprintLibrary::GetCurrentLevelSequence();
	const FString PackageName = FString::Printf(TEXT("/Game/Automation/SequencerAnimTools/%s/Sequence"), *FGuid::NewGuid().ToString());
	const TStrongObjectPtr<UPackage> Package(CreatePackage(*PackageName));
	const TStrongObjectPtr<ULevelSequence> Sequence(NewObject<ULevelSequence>(Package.Get(), TEXT("Sequence"), RF_Public | RF_Standalone | RF_Transactional));
	Sequence->Initialize();
	Package->SetDirtyFlag(false);

	const bool bOpened = ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(Sequence.Get());
	const TSharedPtr<ISequencer> Sequencer = bOpened ? ULevelSequenceEditorBlueprintLibrary::GetCurrentSequencer() : nullptr;
	ON_SCOPE_EXIT
	{
		if (FTimePosingSequencerExtension* Extension = FTimePosingSequencerExtension::Find(Sequencer))
		{
			Extension->SetActive(false);
		}
		if (bOpened)
		{
			ULevelSequenceEditorBlueprintLibrary::CloseLevelSequence();
		}
		if (ULevelSequence* Previous = PreviousSequence.Get())
		{
			ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(Previous);
		}
		Sequence->ClearFlags(RF_Public | RF_Standalone);
		Package->SetDirtyFlag(false);
	};

	// A marking menu over the Sequencer panel looks commands up in the Sequencer's own list.
	const TSharedPtr<FUICommandList> CommandBindings = Sequencer ? Sequencer->GetCommandBindings(ESequencerCommandBindings::Sequencer) : nullptr;
	if (!CommandBindings)
	{
		AddError(TEXT("The sequence did not open in Sequencer"));
		return false;
	}

	const TSharedRef<const FUICommandInfo> Toggle = FTimePosingCommands::Get().ActivateTimePosingTool.ToSharedRef();
	if (TestTrue(TEXT("Sequencer binds the Time Posing toggle"), CommandBindings->IsActionMapped(Toggle)))
	{
		TestTrue(TEXT("The toggle can run"), CommandBindings->CanExecuteAction(Toggle));
		TestTrue(TEXT("The toggle turns Time Posing on"), CommandBindings->ExecuteAction(Toggle) && FTimePosingSequencerExtension::FindActive(Sequencer) != nullptr);
		TestTrue(TEXT("The toggle is checked while Time Posing is on"), CommandBindings->GetCheckState(Toggle) == ECheckBoxState::Checked);
		TestTrue(TEXT("The toggle turns Time Posing off"), CommandBindings->ExecuteAction(Toggle) && FTimePosingSequencerExtension::FindActive(Sequencer) == nullptr);
	}

	Tests::TestLinkModeCommands(*this, *CommandBindings, TEXT("Sequencer"));
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
