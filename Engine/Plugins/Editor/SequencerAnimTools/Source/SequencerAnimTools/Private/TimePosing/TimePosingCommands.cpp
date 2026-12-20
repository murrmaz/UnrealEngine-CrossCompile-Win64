// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "TimePosing/TimePosingCommands.h"

#include "Framework/Commands/UIAction.h"
#include "Framework/Commands/UICommandList.h"
#include "TimePosing/TimePosingSettings.h"
#include "TimePosing/TimePosingTypes.h"
#include "UObject/UnrealType.h"

#define LOCTEXT_NAMESPACE "TimePosingCommands"

namespace UE::AIE::TimePosing
{
	namespace Private
	{
		bool IsLinkMode(ETimePosingLinkMode InLinkMode)
		{
			const UTimePosingSettings* Settings = GetDefault<UTimePosingSettings>();
			return Settings != nullptr && Settings->LinkMode == InLinkMode;
		}

		void SetLinkMode(ETimePosingLinkMode InLinkMode)
		{
			if (UTimePosingSettings* Settings = GetMutableDefault<UTimePosingSettings>())
			{
				Settings->LinkMode = InLinkMode;

				// Menu edits bypass the details panel, which is what normally notifies and saves.
				FPropertyChangedEvent Event(UTimePosingSettings::StaticClass()->FindPropertyByName(GET_MEMBER_NAME_CHECKED(UTimePosingSettings, LinkMode)), EPropertyChangeType::ValueSet);
				Settings->PostEditChangeProperty(Event);
				Settings->SaveConfig();
			}
		}
	}

	void MapLinkModeActions(FUICommandList& InCommandList)
	{
		const FTimePosingCommands& Commands = FTimePosingCommands::Get();
		const TPair<TSharedPtr<FUICommandInfo>, ETimePosingLinkMode> LinkModeCommands[] =
		{
			{ Commands.LinkToCurrentFrame, ETimePosingLinkMode::CurrentFrame },
			{ Commands.LinkAroundRange,    ETimePosingLinkMode::AroundRange },
			{ Commands.KeepRangeFixed,     ETimePosingLinkMode::Fixed },
		};
		for (const TPair<TSharedPtr<FUICommandInfo>, ETimePosingLinkMode>& LinkModeCommand : LinkModeCommands)
		{
			InCommandList.MapAction(
				LinkModeCommand.Key,
				FExecuteAction::CreateStatic(&Private::SetLinkMode, LinkModeCommand.Value),
				FCanExecuteAction(),
				FIsActionChecked::CreateStatic(&Private::IsLinkMode, LinkModeCommand.Value));
		}
	}

	void FTimePosingCommands::RegisterCommands()
	{
		UI_COMMAND(ActivateTimePosingTool,
			"Time Posing",
			"Apply transforms to a falloff-weighted range of keys instead of a single key.",
			EUserInterfaceActionType::RadioButton,
			FInputChord());

		UI_COMMAND(LinkToCurrentFrame,
			"Link Time Posing to Current Frame",
			"Slide the four Time Posing anchors with the current time, preserving the gaps between them.",
			EUserInterfaceActionType::RadioButton,
			FInputChord());

		UI_COMMAND(LinkAroundRange,
			"Link Time Posing Around Range",
			"Pin the outer anchors to the selection range, or the playback range if there is none. The middle anchors stay around the current time; dragging them sets their distance from it.",
			EUserInterfaceActionType::RadioButton,
			FInputChord());

		UI_COMMAND(KeepRangeFixed,
			"Keep Time Posing Range Fixed",
			"Leave the four Time Posing anchors where they were placed when the current time changes.",
			EUserInterfaceActionType::RadioButton,
			FInputChord());
	}
}

#undef LOCTEXT_NAMESPACE
