// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Ghosts/GhostMenuHelpers.h"

#include "AnimationGhostingSettings.h"
#include "Framework/Application/SlateApplication.h"
#include "Ghosts/SequencerGhostManager.h"
#include "Ghosts/SequencerGhostOptions.h"
#include "ISequencer.h"
#include "LevelEditorSequencerIntegration.h"
#include "LevelEditorViewport.h"
#include "MovieSceneCommonHelpers.h"
#include "MovieSceneMarkedFrame.h"
#include "Styling/AppStyle.h"
#include "ToolMenus.h"
#include "UnrealClient.h"
#include "Widgets/Colors/SColorBlock.h"
#include "Widgets/Colors/SColorPicker.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Input/SSpinBox.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SScrollBox.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/Text/STextBlock.h"

#define LOCTEXT_NAMESPACE "GhostMenuHelpers"

namespace UE
{
namespace SequencerAnimTools
{
namespace GhostMenu
{

namespace Private
{

const FName GhostsToolbarOwnerName("SequencerGhostsToolbar");

void NotifyPropertyChanged(UObject* Settings, FName PropertyName, EPropertyChangeType::Type ChangeType = EPropertyChangeType::Unspecified)
{
	FPropertyChangedEvent Event(Settings->GetClass()->FindPropertyByName(PropertyName), ChangeType);
	Settings->PostEditChangeProperty(Event);
}

// True for digits with an optional leading sign.
bool IsFrameToken(const FString& Token)
{
	const int32 FirstDigit = (Token.StartsWith(TEXT("-")) || Token.StartsWith(TEXT("+"))) ? 1 : 0;
	if (Token.Len() <= FirstDigit)
	{
		return false;
	}
	for (int32 Index = FirstDigit; Index < Token.Len(); ++Index)
	{
		if (!FChar::IsDigit(Token[Index]))
		{
			return false;
		}
	}
	return true;
}

// Spin-box bound to a numeric UObject property, following the motion trail menu widget pattern
// but with explicit min/max so 0..1 opacities aren't spinnable to 100.
template<typename NumericType>
TSharedRef<SWidget> CreateNumericPropertyWidget(UObject* Settings, FName PropertyName, NumericType MinValue, NumericType MaxValue, TAttribute<bool> Enabled = true)
{
	// clang-format off
	return
		SNew(SBox)
		.HAlign(HAlign_Right)
		[
			SNew(SBox)
				.Padding(FMargin(0.0f, 0.0f, 0.0f, 0.0f))
				.WidthOverride(100.0f)
				[
					SNew(SBorder)
						.BorderImage(FAppStyle::Get().GetBrush("Menu.WidgetBorder"))
						.Padding(FMargin(1.0f))
						[
							SNew(SSpinBox<NumericType>)
								.IsEnabled(Enabled)
								.MinValue(MinValue)
								.MaxValue(MaxValue)
								.MinDesiredWidth(50)
								.Value_Lambda(
									[Settings, PropertyName]() -> NumericType
									{
										FTrackInstancePropertyBindings Binding(PropertyName, PropertyName.ToString());
										return Binding.GetCurrentValue<NumericType>(*Settings);
									}
								)
								.OnValueChanged_Lambda(
									[Settings, PropertyName](NumericType InValue)
									{
										FTrackInstancePropertyBindings Binding(PropertyName, PropertyName.ToString());
										Binding.CallFunction<NumericType>(*Settings, InValue);
										NotifyPropertyChanged(Settings, PropertyName, EPropertyChangeType::Interactive);
									}
								)
								.OnValueCommitted_Lambda(
									[Settings, PropertyName](NumericType InValue, ETextCommit::Type)
									{
										FTrackInstancePropertyBindings Binding(PropertyName, PropertyName.ToString());
										Binding.CallFunction<NumericType>(*Settings, InValue);
										NotifyPropertyChanged(Settings, PropertyName, EPropertyChangeType::ValueSet);
									}
								)
						]
				]
		];
	// clang-format on
}

template<typename NumericType>
FToolMenuEntry CreateNumericProperty(UObject* Settings, FName PropertyName, const FText& Label, const FText& Tooltip, NumericType MinValue, NumericType MaxValue, TAttribute<bool> Enabled = true)
{
	constexpr bool bNoIndent = false;
	constexpr bool bSearchable = true;
	constexpr bool bNoPadding = false;
	return FToolMenuEntry::InitWidget(
		PropertyName, CreateNumericPropertyWidget<NumericType>(Settings, PropertyName, MinValue, MaxValue, Enabled), Label, bNoIndent, bSearchable, bNoPadding, Tooltip);
}

// Color swatch + picker bound to an FLinearColor UObject property; the motion trail color row
// pattern generalized to any settings object.
TSharedRef<SWidget> CreateColorPropertyWidget(UObject* Settings, FName PropertyName)
{
	// clang-format off
	return
		SNew(SBox)
		.HAlign(HAlign_Right)
		[
			SNew(SBox)
				.Padding(FMargin(0.0f, 0.0f, 0.0f, 0.0f))
				.WidthOverride(100.0f)
				[
					SNew(SBorder)
						.BorderImage(FAppStyle::Get().GetBrush("Menu.WidgetBorder"))
						.Padding(FMargin(1.0f))
						[
							SNew(SColorBlock).IsEnabled(true)
								.Color_Lambda([Settings, PropertyName]()
									{
										FTrackInstancePropertyBindings Binding(PropertyName, PropertyName.ToString());
										return Binding.GetCurrentValue<FLinearColor>(*Settings);
									}
								)
								.OnMouseButtonDown_Lambda([Settings, PropertyName](const FGeometry&, const FPointerEvent&)
									{
										FColorPickerArgs PickerArgs;
										PickerArgs.bUseAlpha = false;
										FTrackInstancePropertyBindings Binding(PropertyName, PropertyName.ToString());
										PickerArgs.InitialColor = Binding.GetCurrentValue<FLinearColor>(*Settings);
										PickerArgs.OnColorCommitted = FOnLinearColorValueChanged::CreateLambda([Settings, PropertyName](FLinearColor Color)
											{
												FTrackInstancePropertyBindings Binding(PropertyName, PropertyName.ToString());
												Binding.CallFunction<FLinearColor>(*Settings, Color);
												NotifyPropertyChanged(Settings, PropertyName, EPropertyChangeType::Interactive);
											});
										PickerArgs.OnColorPickerWindowClosed = FOnWindowClosed::CreateLambda([Settings, PropertyName](const TSharedRef<SWindow>&)
											{
												NotifyPropertyChanged(Settings, PropertyName, EPropertyChangeType::ValueSet);
											});
										OpenColorPicker(PickerArgs);
										return FReply::Handled();
									})
						]
				]
		];
	// clang-format on
}

FToolMenuEntry CreateColorProperty(UObject* Settings, FName PropertyName, const FText& Label, const FText& Tooltip)
{
	constexpr bool bNoIndent = false;
	constexpr bool bSearchable = true;
	constexpr bool bNoPadding = false;
	return FToolMenuEntry::InitWidget(
		PropertyName, CreateColorPropertyWidget(Settings, PropertyName), Label, bNoIndent, bSearchable, bNoPadding, Tooltip);
}

// Check entry that flips a bool UObject property through PostEditChangeProperty.
FToolMenuEntry CreateBoolProperty(UObject* Settings, FName PropertyName, FName EntryName, const FText& Label, const FText& Tooltip)
{
	FUIAction Action;
	Action.ExecuteAction = FExecuteAction::CreateLambda(
		[Settings, PropertyName]()
		{
			FTrackInstancePropertyBindings Binding(PropertyName, PropertyName.ToString());
			const bool bValue = Binding.GetCurrentValue<bool>(*Settings);
			Binding.CallFunction<bool>(*Settings, !bValue);
			NotifyPropertyChanged(Settings, PropertyName);
		});
	Action.GetActionCheckState = FGetActionCheckState::CreateLambda(
		[Settings, PropertyName]() -> ECheckBoxState
		{
			FTrackInstancePropertyBindings Binding(PropertyName, PropertyName.ToString());
			return Binding.GetCurrentValue<bool>(*Settings) ? ECheckBoxState::Checked : ECheckBoxState::Unchecked;
		});

	return FToolMenuEntry::InitMenuEntry(EntryName, Label, Tooltip, FSlateIcon(), Action, EUserInterfaceActionType::Check);
}

// True if any open sequencer's focused sequence has marks.
bool HasAnyMarkedFrames()
{
	for (const TWeakPtr<ISequencer>& WeakSequencer : FLevelEditorSequencerIntegration::Get().GetSequencers())
	{
		if (const TSharedPtr<ISequencer> Sequencer = WeakSequencer.Pin(); Sequencer && Sequencer->GetMarkedFrames().Num() > 0)
		{
			return true;
		}
	}
	return false;
}

// Display rate frame at the current time of the first open sequencer.
TOptional<int32> GetCurrentDisplayFrame()
{
	for (const TWeakPtr<ISequencer>& WeakSequencer : FLevelEditorSequencerIntegration::Get().GetSequencers())
	{
		if (const TSharedPtr<ISequencer> Sequencer = WeakSequencer.Pin())
		{
			return FFrameRate::TransformTime(Sequencer->GetLocalTime().Time, Sequencer->GetFocusedTickResolution(), Sequencer->GetFocusedDisplayRate()).RoundToFrame().Value;
		}
	}
	return TOptional<int32>();
}

// Text box listing the custom frames; committing it replaces them with the numbers typed.
TSharedRef<SWidget> CreateCustomFramesWidget(USequencerGhostToolOptions* Options)
{
	// clang-format off
	return
		SNew(SBox)
		.HAlign(HAlign_Right)
		[
			SNew(SBox)
				.WidthOverride(140.0f)
				[
					SNew(SEditableTextBox)
						.ToolTipText(LOCTEXT("CustomFramesTooltip", "The frames that get ghosts with Show on Custom Frames, separated by commas or spaces"))
						.Text_Lambda([Options]()
							{
								return FText::FromString(FString::JoinBy(Options->CustomFrames, TEXT(", "), [](int32 Frame) { return FString::FromInt(Frame); }));
							})
						.OnTextCommitted_Lambda([Options](const FText& Text, ETextCommit::Type CommitType)
							{
								// Escape leaves the custom frames as they are.
								if (CommitType == ETextCommit::OnCleared)
								{
									return;
								}
								static const TCHAR* Delimiters[] = { TEXT(","), TEXT(" "), TEXT(";") };
								TArray<FString> Tokens;
								Text.ToString().ParseIntoArray(Tokens, Delimiters, UE_ARRAY_COUNT(Delimiters));
								TArray<int32> Frames;
								for (const FString& Token : Tokens)
								{
									if (IsFrameToken(Token))
									{
										Frames.Add(FCString::Atoi(*Token));
									}
								}
								Options->SetCustomFrames(Frames);
							})
				]
		];
	// clang-format on
}


FToolMenuEntry CreateGhostTimingRadio(USequencerGhostToolOptions* Options, EGhostTiming Timing, FName EntryName, const FText& Label, const FText& Tooltip,
	FCanExecuteAction CanExecute = FCanExecuteAction())
{
	FUIAction Action;
	Action.ExecuteAction = FExecuteAction::CreateLambda(
		[Options, Timing]()
		{
			Options->GhostTiming = Timing;
			NotifyPropertyChanged(Options, GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, GhostTiming));
		});
	Action.CanExecuteAction = CanExecute;
	Action.GetActionCheckState = FGetActionCheckState::CreateLambda(
		[Options, Timing]() -> ECheckBoxState
		{
			return Options->GhostTiming == Timing ? ECheckBoxState::Checked : ECheckBoxState::Unchecked;
		});

	return FToolMenuEntry::InitMenuEntry(EntryName, Label, Tooltip, FSlateIcon(), Action, EUserInterfaceActionType::RadioButton);
}

FToolMenuEntry CreateColorModeRadio(USequencerGhostToolOptions* Options, EGhostColorMode Mode, FName EntryName, const FText& Label, const FText& Tooltip)
{
	FUIAction Action;
	Action.ExecuteAction = FExecuteAction::CreateLambda(
		[Options, Mode]()
		{
			Options->ColorMode = Mode;
			NotifyPropertyChanged(Options, GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, ColorMode));
		});
	Action.GetActionCheckState = FGetActionCheckState::CreateLambda(
		[Options, Mode]() -> ECheckBoxState
		{
			return Options->ColorMode == Mode ? ECheckBoxState::Checked : ECheckBoxState::Unchecked;
		});

	return FToolMenuEntry::InitMenuEntry(EntryName, Label, Tooltip, FSlateIcon(), Action, EUserInterfaceActionType::RadioButton);
}

void CreateColorModeSection(UToolMenu* InMenu, USequencerGhostToolOptions* Options)
{
	FToolMenuSection& Section = InMenu->AddSection("GhostColorMode", LOCTEXT("GhostColorMode", "Color Mode"));

	Section.AddEntry(CreateColorModeRadio(Options, EGhostColorMode::Default,
		"ColorModeDefault", LOCTEXT("ColorModeDefault", "Default"),
		LOCTEXT("ColorModeDefaultTooltip", "Color ghosts with the Pre/Post colors, or the original materials' color")));
	Section.AddEntry(CreateColorModeRadio(Options, EGhostColorMode::TimePosing,
		"ColorModeTimePosing", LOCTEXT("ColorModeTimePosing", "Time Posing"),
		LOCTEXT("ColorModeTimePosingTooltip", "Color ghosts by the Time Posing weight at their frame: Center color in the full-weight band, blending from the timeline background to the Falloff color by weight in the falloff. While Time Posing is on, only frames inside its window get ghosts; while it is off, the Default colors.")));
}

void CreateTimesSection(UToolMenu* InMenu, USequencerGhostToolOptions* Options)
{
	FToolMenuSection& Section = InMenu->AddSection("GhostTimes", LOCTEXT("GhostTimes", "Times"));

	Section.AddEntry(CreateGhostTimingRadio(Options, EGhostTiming::FrameStep,
		"DrawEveryCustomFrame", LOCTEXT("DrawEveryCustomFrame", "Every Nth Frame"),
		LOCTEXT("DrawEveryCustomFrameTooltip", "Draw a ghost every Nth frame within the frames before and after the current frame, set below")));

	// The step and the range apply to the frame step radio only.
	TAttribute<bool> FrameStepEnabled = TAttribute<bool>::CreateLambda(
		[Options]() { return Options->GhostTiming == EGhostTiming::FrameStep; });
	Section.AddEntry(CreateNumericProperty<int32>(Options,
		GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, CustomFrameStep),
		LOCTEXT("CustomFrameStep", "Nth Frame"),
		LOCTEXT("CustomFrameStepTooltip", "Number of frames between ghosts with Every Nth Frame; 1 draws a ghost on every frame"),
		1, 100, FrameStepEnabled));
	Section.AddEntry(CreateNumericProperty<int32>(Options,
		GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, GhostFramesBefore),
		LOCTEXT("GhostFramesBefore", "Frames Before To Draw"),
		LOCTEXT("GhostFramesBeforeTooltip", "How many frames before the current frame get ghosts with Every Nth Frame"),
		0, 100, FrameStepEnabled));
	Section.AddEntry(CreateNumericProperty<int32>(Options,
		GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, GhostFramesAfter),
		LOCTEXT("GhostFramesAfter", "Frames After To Draw"),
		LOCTEXT("GhostFramesAfterTooltip", "How many frames after the current frame get ghosts with Every Nth Frame"),
		0, 100, FrameStepEnabled));

	Section.AddSeparator("KeysSeparator");
	Section.AddEntry(CreateGhostTimingRadio(Options, EGhostTiming::OnKeys,
		"ShowOnKeys", LOCTEXT("ShowOnKeys", "Show on Keys"),
		LOCTEXT("ShowOnKeysTooltip", "Draw ghosts on every frame where the ghosted controls have keys, up to Max Num Ghosts. Skeletal meshes without ghosted controls use their Control Rig keys.")));
	Section.AddEntry(CreateGhostTimingRadio(Options, EGhostTiming::OnMarks,
		"ShowOnMarks", LOCTEXT("ShowOnMarks", "Show on Marks"),
		LOCTEXT("ShowOnMarksTooltip", "Draw ghosts on every frame with a Sequencer mark, up to Max Num Ghosts. Disabled when the sequence has no marks."),
		FCanExecuteAction::CreateStatic(&HasAnyMarkedFrames)));

	Section.AddEntry(CreateGhostTimingRadio(Options, EGhostTiming::CustomFrames,
		"ShowOnCustomFrames", LOCTEXT("ShowOnCustomFrames", "Show on Custom Frames"),
		LOCTEXT("ShowOnCustomFramesTooltip", "Draw ghosts on the frames listed below, wherever the current time is, up to Max Num Ghosts.")));
	Section.AddEntry(FToolMenuEntry::InitWidget("CustomFrames", CreateCustomFramesWidget(Options), LOCTEXT("CustomFrames", "Custom Frames"),
		/*bNoIndent*/ false, /*bSearchable*/ true, /*bNoPadding*/ false,
		LOCTEXT("CustomFramesTooltip", "The frames that get ghosts with Show on Custom Frames, separated by commas or spaces")));
	Section.AddEntry(FToolMenuEntry::InitMenuEntry(
		"AddCurrentCustomFrame",
		LOCTEXT("AddCurrentCustomFrame", "Add Current Frame"),
		LOCTEXT("AddCurrentCustomFrameTooltip", "Add the current frame to the custom frames"),
		FSlateIcon(),
		FUIAction(FExecuteAction::CreateLambda([Options]()
			{
				if (const TOptional<int32> CurrentFrame = GetCurrentDisplayFrame())
				{
					Options->AddCustomFrame(CurrentFrame.GetValue());
				}
			})),
		EUserInterfaceActionType::Button));
	Section.AddEntry(FToolMenuEntry::InitMenuEntry(
		"ClearCustomFrames",
		LOCTEXT("ClearCustomFrames", "Clear Custom Frames"),
		LOCTEXT("ClearCustomFramesTooltip", "Remove every custom frame"),
		FSlateIcon(),
		FUIAction(FExecuteAction::CreateLambda([Options]()
			{
				Options->ClearCustomFrames();
			})),
		EUserInterfaceActionType::Button));

	Section.AddSeparator("LimitSeparator");
	Section.AddEntry(CreateNumericProperty<int32>(Options,
		GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, MaxNumGhosts),
		LOCTEXT("MaxNumGhosts", "Max Num Ghosts"),
		LOCTEXT("MaxNumGhostsTooltip", "The most ghost frames drawn in total; when there are more, the ones nearest the current frame are kept"),
		1, 200));
}

void CreatePinnedSection(UToolMenu* InMenu, USequencerGhostToolOptions* Options)
{
	FToolMenuSection& Section = InMenu->AddSection("PinnedSection", LOCTEXT("PinnedSection", "Pinned"));

	FUIAction PinSelectedAction(
		FExecuteAction::CreateLambda([Options]()
			{
				const FScopedGhostPinTransaction PinTransaction(LOCTEXT("PinGhostsTransaction", "Pin Ghosts"));
				// Pinning implies the user wants ghosts visible.
				if (!Options->bShowGhosts)
				{
					Options->bShowGhosts = true;
					NotifyPropertyChanged(Options, GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, bShowGhosts));
				}
				Options->PinSelection();
			}));
	Section.AddEntry(FToolMenuEntry::InitMenuEntry(
		"PinSelected",
		LOCTEXT("PinSelected", "Pin Selected"),
		LOCTEXT("PinSelectedTooltip", "Pin ghosts for the selected items"),
		FSlateIcon(),
		PinSelectedAction,
		EUserInterfaceActionType::Button));

	FUIAction PinSelectedWithSettingsAction(
		FExecuteAction::CreateLambda([Options]()
			{
				const FScopedGhostPinTransaction PinTransaction(LOCTEXT("PinGhostsWithSettingsTransaction", "Pin Ghosts With Current Settings"));
				if (!Options->bShowGhosts)
				{
					Options->bShowGhosts = true;
					NotifyPropertyChanged(Options, GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, bShowGhosts));
				}
				Options->PinSelectionWithCurrentSettings();
			}));
	Section.AddEntry(FToolMenuEntry::InitMenuEntry(
		"PinSelectedWithCurrentSettings",
		LOCTEXT("PinSelectedWithCurrentSettings", "Pin Selected With Current Settings"),
		LOCTEXT("PinSelectedWithCurrentSettingsTooltip", "Pin new ghosts for the selected items that keep the current time, color mode, ghost posing, show, original material and color settings, whatever the settings are changed to later. An item can be pinned this way several times."),
		FSlateIcon(),
		PinSelectedWithSettingsAction,
		EUserInterfaceActionType::Button));

	FUIAction PinSelectedWithPoseAction(
		FExecuteAction::CreateLambda([Options]()
			{
				const FScopedGhostPinTransaction PinTransaction(LOCTEXT("PinGhostsWithPoseTransaction", "Pin Ghosts With Current Pose"));
				if (!Options->bShowGhosts)
				{
					Options->bShowGhosts = true;
					NotifyPropertyChanged(Options, GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, bShowGhosts));
				}
				Options->PinSelectionWithCurrentPose();
			}));
	Section.AddEntry(FToolMenuEntry::InitMenuEntry(
		"PinSelectedWithCurrentPose",
		LOCTEXT("PinSelectedWithCurrentPose", "Pin Selected With Current Pose"),
		LOCTEXT("PinSelectedWithCurrentPoseTooltip", "Pin new ghosts for the selected items that keep the current settings, as Pin Selected With Current Settings does. Skeletal meshes also keep their current poses at those ghost frames and stay fixed when the animation changes."),
		FSlateIcon(),
		PinSelectedWithPoseAction,
		EUserInterfaceActionType::Button));

	FUIAction UnpinAllAction(
		FExecuteAction::CreateLambda([Options]()
			{
				const FScopedGhostPinTransaction PinTransaction(LOCTEXT("UnpinAllGhostsTransaction", "Unpin All Ghosts"));
				Options->DeleteAllPinned();
			}));
	Section.AddEntry(FToolMenuEntry::InitMenuEntry(
		"UnpinAll",
		LOCTEXT("UnpinAll", "Unpin All"),
		LOCTEXT("UnpinAllTooltip", "Unpin all ghosted items"),
		FSlateIcon(),
		UnpinAllAction,
		EUserInterfaceActionType::Button));

	if (Options->GetNumPinned() > 0)
	{
		FToolMenuSection& PinnedItems = InMenu->AddSection("PinnedGhosts", LOCTEXT("PinnedGhosts", "Pinned Ghosts"));

		// One row per pinned item; the list scrolls once it is taller than its box.
		const TSharedRef<SScrollBox> PinnedList = SNew(SScrollBox);
		for (int32 Index = 0; Index < Options->GetNumPinned(); ++Index)
		{
			if (const USequencerGhostToolOptions::FPinnedGhost* Pinned = Options->GetPinnedGhost(Index))
			{
				const FText Label = Pinned->KeptPoses.IsValid()
					? FText::Format(LOCTEXT("PinnedGhostKeptPose", "{0} (Kept Pose)"), Pinned->Name)
					: Pinned->KeptSettings.IsValid()
					? FText::Format(LOCTEXT("PinnedGhostKeptSettings", "{0} (Kept Settings)"), Pinned->Name)
					: Pinned->Name;
				PinnedList->AddSlot()
				[
					SNew(SButton)
					.ButtonStyle(FAppStyle::Get(), "Menu.Button")
					.ToolTipText(LOCTEXT("PinnedGhostTooltip", "Click to unpin this item"))
					.OnClicked_Lambda([Options, GhostGuid = Pinned->GhostGuid]()
					{
						{
							const FScopedGhostPinTransaction PinTransaction(LOCTEXT("UnpinGhostTransaction", "Unpin Ghost"));
							Options->DeletePinnedByGuid(GhostGuid);
						}
						FSlateApplication::Get().DismissAllMenus();
						return FReply::Handled();
					})
					[
						SNew(SHorizontalBox)
						+ SHorizontalBox::Slot()
						.AutoWidth()
						.VAlign(VAlign_Center)
						.Padding(12.f, 2.f, 6.f, 2.f)
						[
							SNew(SImage)
							.Image(FAppStyle::Get().GetBrush("Icons.Pinned"))
							.ColorAndOpacity(FSlateColor::UseForeground())
						]
						+ SHorizontalBox::Slot()
						.VAlign(VAlign_Center)
						[
							SNew(STextBlock)
							.Text(Label)
							.ColorAndOpacity(FSlateColor::UseForeground())
						]
					]
				];
			}
		}

		PinnedItems.AddEntry(FToolMenuEntry::InitWidget(
			"PinnedGhostList",
			SNew(SBox)
			.MaxDesiredHeight(200.f)
			[
				PinnedList
			],
			FText::GetEmpty(),
			/*bNoIndent*/ true,
			/*bSearchable*/ false));
	}
}

void CreateGhostRenderSection(UToolMenu* InMenu, UAnimationGhostingSettings* RenderSettings)
{
	FToolMenuSection& Section = InMenu->AddSection("GhostRender", LOCTEXT("GhostRender", "Ghost Render"));

	Section.AddEntry(CreateBoolProperty(RenderSettings,
		GET_MEMBER_NAME_CHECKED(UAnimationGhostingSettings, bShowGhostedObject),
		"ShowGhostedObject",
		LOCTEXT("ShowGhostedObject", "Show Ghosted Object"),
		LOCTEXT("ShowGhostedObjectTooltip", "Draw the ghost fill; the outline can be shown independently")));
	Section.AddEntry(CreateBoolProperty(RenderSettings,
		GET_MEMBER_NAME_CHECKED(UAnimationGhostingSettings, bUseOriginalMaterials),
		"UseOriginalMaterials",
		LOCTEXT("UseOriginalMaterials", "Use Original Materials"),
		LOCTEXT("UseOriginalMaterialsTooltip", "Draw ghosts with the object's own materials instead of the flat Pre/Post color fill. Control shapes still fade; opaque materials draw solid.")));

	Section.AddEntry(CreateColorProperty(RenderSettings,
		GET_MEMBER_NAME_CHECKED(UAnimationGhostingSettings, PreColor),
		LOCTEXT("PreColor", "Pre Color"),
		LOCTEXT("PreColorTooltip", "Color of ghosts before the current frame")));
	Section.AddEntry(CreateColorProperty(RenderSettings,
		GET_MEMBER_NAME_CHECKED(UAnimationGhostingSettings, PostColor),
		LOCTEXT("PostColor", "Post Color"),
		LOCTEXT("PostColorTooltip", "Color of ghosts after the current frame")));

	Section.AddEntry(CreateBoolProperty(RenderSettings,
		GET_MEMBER_NAME_CHECKED(UAnimationGhostingSettings, bShowOutline),
		"ShowOutline",
		LOCTEXT("ShowOutline", "Show Outline"),
		LOCTEXT("ShowOutlineTooltip", "Draw an outline (silhouette) around ghosted objects, in the Pre/Post color")));
	Section.AddEntry(CreateNumericProperty<float>(RenderSettings,
		GET_MEMBER_NAME_CHECKED(UAnimationGhostingSettings, OutlineWidth),
		LOCTEXT("OutlineWidth", "Outline Width"),
		LOCTEXT("OutlineWidthTooltip", "Thickness of the ghost outline in screen pixels"),
		0.0f, 100.0f));
	Section.AddEntry(CreateBoolProperty(RenderSettings,
		GET_MEMBER_NAME_CHECKED(UAnimationGhostingSettings, bAutoEnableCustomStencil),
		"AutoEnableCustomStencil",
		LOCTEXT("AutoEnableCustomStencil", "Auto Enable Custom Stencil"),
		LOCTEXT("AutoEnableCustomStencilTooltip", "Set r.CustomDepth to 3 (Enabled with Stencil) for the session when ghosts are shown and it is not 3. Ghosts need it to draw.")));

	// Start/end opacity set the outline; the fill is a fraction of it.
	FToolMenuSection& OpacitySection = InMenu->AddSection("GhostOpacity", LOCTEXT("GhostOpacity", "Opacity"));
	OpacitySection.AddEntry(CreateNumericProperty<float>(RenderSettings,
		GET_MEMBER_NAME_CHECKED(UAnimationGhostingSettings, FillOpacity),
		LOCTEXT("FillOpacity", "Fill Opacity"),
		LOCTEXT("FillOpacityTooltip", "Opacity of the ghost fill, as a fraction of the outline opacity"),
		0.0f, 1.0f));
	OpacitySection.AddEntry(CreateNumericProperty<float>(RenderSettings,
		GET_MEMBER_NAME_CHECKED(UAnimationGhostingSettings, StartingOpacity),
		LOCTEXT("StartingOpacity", "Starting Opacity"),
		LOCTEXT("StartingOpacityTooltip", "Opacity of the ghosts nearest the current frame"),
		0.0f, 1.0f));
	OpacitySection.AddEntry(CreateNumericProperty<float>(RenderSettings,
		GET_MEMBER_NAME_CHECKED(UAnimationGhostingSettings, EndOpacity),
		LOCTEXT("EndOpacity", "End Opacity"),
		LOCTEXT("EndOpacityTooltip", "Opacity of the ghosts farthest from the current frame"),
		0.0f, 1.0f));
}

void CreateAdvancedSubMenu(UToolMenu* InSubMenu, USequencerGhostToolOptions* Options, UAnimationGhostingSettings* RenderSettings)
{
	CreateGhostRenderSection(InSubMenu, RenderSettings);

	FToolMenuSection& OptionsSection = InSubMenu->AddSection("GhostOptions", LOCTEXT("GhostOptions", "Ghost Options"));
	OptionsSection.AddEntry(CreateBoolProperty(Options,
		GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, bAllowGhostPosing),
		"AllowGhostPosing",
		LOCTEXT("AllowGhostPosing", "Allow Ghost Posing"),
		LOCTEXT("AllowGhostPosingTooltip", "Select and move control ghosts to key the control at the ghost frame")));
	OptionsSection.AddEntry(FToolMenuEntry::InitMenuEntry(
		"ResetGhostSettings",
		LOCTEXT("ResetGhostSettings", "Reset Settings to Defaults"),
		LOCTEXT("ResetGhostSettingsTooltip", "Set every ghost setting back to its default, including the custom frames. Auto Enable Custom Stencil is not changed. Pinned ghosts stay pinned, and ghosts pinned with kept settings keep them."),
		FSlateIcon(),
		FUIAction(FExecuteAction::CreateLambda([]()
			{
				USequencerGhostToolOptions::ResetSettingsToDefaults();
			})),
		EUserInterfaceActionType::Button));

	FToolMenuSection& Section = InSubMenu->AddSection("GhostAdvanced", LOCTEXT("GhostAdvanced", "Advanced"));

	// Turning the option off also unpins the selection.
	FUIAction ShowOnSelectionAction;
	ShowOnSelectionAction.ExecuteAction = FExecuteAction::CreateLambda([Options]()
		{
			Options->bShowGhostsOnSelection = !Options->bShowGhostsOnSelection;
			NotifyPropertyChanged(Options, GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, bShowGhostsOnSelection));
			if (!Options->bShowGhostsOnSelection)
			{
				const FScopedGhostPinTransaction PinTransaction(LOCTEXT("UnpinSelectedGhostsTransaction", "Unpin Selected Ghosts"));
				Options->UnPinSelection();
			}
		});
	ShowOnSelectionAction.GetActionCheckState = FGetActionCheckState::CreateLambda([Options]()
		{
			return Options->bShowGhostsOnSelection ? ECheckBoxState::Checked : ECheckBoxState::Unchecked;
		});
	Section.AddEntry(FToolMenuEntry::InitMenuEntry(
		"ShowGhostsOnSelection",
		LOCTEXT("ShowGhostsOnSelection", "Show Ghosts on Selection"),
		LOCTEXT("ShowGhostsOnSelectionTooltip", "Show ghosts on selected sequencer items in addition to pinned ones. Turning it off while ghosts are shown also unpins the selected items."),
		FSlateIcon(), ShowOnSelectionAction, EUserInterfaceActionType::Check));

	Section.AddEntry(CreateBoolProperty(Options,
		GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, bScreenSpaceExpand),
		"ScreenSpaceExpand",
		LOCTEXT("ScreenSpaceExpand", "Screen Space Expand"),
		LOCTEXT("ScreenSpaceExpandTooltip", "Move each ghost sideways on screen by Expand Offset pixels per ghost: left for ghosts before the current frame, right for ghosts after it. Spreads out the ghosts of an animation that stays in place.")));

	// The offset goes up to half the width of the active level viewport.
	const FViewport* ActiveViewport = GCurrentLevelEditingViewportClient ? GCurrentLevelEditingViewportClient->Viewport : nullptr;
	const int32 MaxExpandPixels = ActiveViewport && ActiveViewport->GetSizeXY().X > 1 ? ActiveViewport->GetSizeXY().X / 2 : 960;
	TAttribute<bool> ExpandEnabled = TAttribute<bool>::CreateLambda(
		[Options]() { return Options->bScreenSpaceExpand; });
	Section.AddEntry(CreateNumericProperty<int32>(Options,
		GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, ScreenSpaceExpandPixels),
		LOCTEXT("ScreenSpaceExpandPixels", "Expand Offset"),
		LOCTEXT("ScreenSpaceExpandPixelsTooltip", "Screen pixels between one ghost and the next with Screen Space Expand, up to half the viewport width"),
		0, MaxExpandPixels, ExpandEnabled));
}

} // namespace Private

void PopulateGhostMenu(UToolMenu* InMenu)
{
	if (!InMenu)
	{
		return;
	}

	USequencerGhostToolOptions* Options = USequencerGhostToolOptions::GetGhostOptions();
	UAnimationGhostingSettings* RenderSettings = UAnimationGhostingSettings::Get();

	Private::CreateTimesSection(InMenu, Options);
	Private::CreatePinnedSection(InMenu, Options);
	Private::CreateColorModeSection(InMenu, Options);

	FToolMenuSection& OptionsSection = InMenu->AddSection("GhostOptions", LOCTEXT("GhostOptions", "Ghost Options"));
	OptionsSection.AddSubMenu(
		"Advanced",
		LOCTEXT("Advanced", "Advanced"),
		LOCTEXT("AdvancedTooltip", "Ghost render, opacity and other ghost options"),
		FNewToolMenuDelegate::CreateLambda([Options, RenderSettings](UToolMenu* InSubMenu)
			{
				Private::CreateAdvancedSubMenu(InSubMenu, Options, RenderSettings);
			}));
}

FToolUIAction MakeGhostToggleAction()
{
	FToolUIAction CheckboxMenuAction;
	CheckboxMenuAction.ExecuteAction = FToolMenuExecuteAction::CreateLambda(
		[](const FToolMenuContext& Context)
		{
			USequencerGhostToolOptions* Options = USequencerGhostToolOptions::GetGhostOptions();

			const FModifierKeysState ModifierKeys = FSlateApplication::Get().GetModifierKeys();
			const bool bAltDown = ModifierKeys.IsAltDown();
			const bool bControlDown = ModifierKeys.IsControlDown();
			const bool bShiftDown = ModifierKeys.IsShiftDown();
			const bool bModifierDown = bAltDown || bControlDown || bShiftDown;

			auto HandleModifier = [Options, bAltDown, bControlDown, bShiftDown]()
			{
				const FScopedGhostPinTransaction PinTransaction(bAltDown
					? LOCTEXT("UnpinSelectedGhostsTransaction", "Unpin Selected Ghosts")
					: LOCTEXT("PinGhostsTransaction", "Pin Ghosts"));
				if (bAltDown)
				{
					Options->UnPinSelection();
					return;
				}
				if (bControlDown)
				{
					Options->DeleteAllPinned();
					Options->PinSelection();
					return;
				}
				if (bShiftDown)
				{
					Options->PinSelection();
				}
			};

			const bool bCurrentlyVisible = Options->bShowGhosts;
			if (bCurrentlyVisible && bModifierDown)
			{
				HandleModifier();
				return;
			}

			Options->bShowGhosts = !bCurrentlyVisible;
			Private::NotifyPropertyChanged(Options, GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, bShowGhosts));

			// The ghost manager can refuse activation (no sequencer open).
			if (Options->bShowGhosts)
			{
				if (bModifierDown)
				{
					HandleModifier();
				}
				else if (Options->GetNumPinned() == 0 && !Options->bShowGhostsOnSelection)
				{
					const FScopedGhostPinTransaction PinTransaction(LOCTEXT("PinGhostsTransaction", "Pin Ghosts"));
					Options->PinSelection();
				}
			}
		});
	CheckboxMenuAction.GetActionCheckState = FToolMenuGetActionCheckState::CreateLambda(
		[](const FToolMenuContext& Context) -> ECheckBoxState
		{
			return USequencerGhostToolOptions::GetGhostOptions()->bShowGhosts ? ECheckBoxState::Checked : ECheckBoxState::Unchecked;
		});

	return CheckboxMenuAction;
}

void RegisterGhostsToolbarEntry()
{
	FToolMenuOwnerScoped ScopeOwner(Private::GhostsToolbarOwnerName);

	UToolMenu* const Menu = UToolMenus::Get()->ExtendMenu("LevelEditor.ViewportToolbar.Transform");
	FToolMenuSection& PreviewToolsSection = Menu->FindOrAddSection("PreviewTools", LOCTEXT("PreviewToolsLabel", "Preview Tools"));

	FToolMenuEntry GhostsSubmenu = FToolMenuEntry::InitSubMenu(
		"SequencerGhosts",
		LOCTEXT("GhostsLabel", "Ghosts"),
		LOCTEXT("GhostsTooltip", "Toggle onion-skin ghosts around the current frame.\nHotkeys:\nUse SHIFT to add selected items to pin list\nUse CTRL to reset pin list to just the selected item\nUse ALT to remove selected item from pin list"),
		FNewToolMenuDelegate::CreateLambda([](UToolMenu* Submenu)
			{
				PopulateGhostMenu(Submenu);
			}),
		MakeGhostToggleAction(),
		EUserInterfaceActionType::ToggleButton,
		false,
		FSlateIcon(TEXT("ControlRigEditorStyle"), TEXT("ControlRig.Ghosts")));
	GhostsSubmenu.SetShowInToolbarTopLevel(true);

	PreviewToolsSection.AddEntry(GhostsSubmenu);
}

void UnregisterGhostsToolbarEntry()
{
	if (UToolMenus* ToolMenus = UToolMenus::TryGet())
	{
		ToolMenus->UnregisterOwnerByName(Private::GhostsToolbarOwnerName);
	}
}

} // namespace GhostMenu
} // namespace SequencerAnimTools
} // namespace UE

#undef LOCTEXT_NAMESPACE
