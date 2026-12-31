// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Framework/Application/SlateApplication.h"
#include "Misc/AutomationTest.h"
#include "SlateCoreDelegates.h"
#include "Styling/SlateTypes.h"
#include "Widgets/DeclarativeSyntaxSupport.h"
#include "Widgets/Input/SCheckBox.h"

#if WITH_DEV_AUTOMATION_TESTS

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSlateCheckBoxStateTest, "Slate.CheckBox.ReportsItsCheckedState",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)

bool FSlateCheckBoxStateTest::RunTest(const FString& /*Parameters*/)
{
	if (!FSlateApplication::IsInitialized())
	{
		AddWarning(TEXT("Skipped: requires an initialized Slate application."));
		return true;
	}

	const TSharedRef<SCheckBox> CheckBox = SNew(SCheckBox);
	int32 NumReported = 0;
	const FDelegateHandle Handle = FSlateCoreDelegates::OnWidgetStateChanged().AddLambda([&NumReported, &CheckBox](const SWidget& Widget, const FSlateWidgetStateChangedArgs& Args)
	{
		if (&Widget == &CheckBox.Get() && Args.State == UE::SlateCore::WidgetState::Checked)
		{
			++NumReported;
		}
	});

	CheckBox->SetIsChecked(ECheckBoxState::Checked);
	TestEqual(TEXT("SetIsChecked is reported"), NumReported, 1);
	CheckBox->SetIsChecked(ECheckBoxState::Checked);
	TestEqual(TEXT("SetIsChecked to the same state is not"), NumReported, 1);

	FSlateCoreDelegates::OnWidgetStateChanged().Remove(Handle);
	return true;
}

#endif
