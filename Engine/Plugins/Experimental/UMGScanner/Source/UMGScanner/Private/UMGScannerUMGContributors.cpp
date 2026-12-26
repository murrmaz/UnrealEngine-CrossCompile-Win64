// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "UMGScannerUMGContributors.h"

#include "Blueprint/UserWidget.h"
#include "Components/Button.h"
#include "Components/CheckBox.h"
#include "Components/ComboBoxKey.h"
#include "Components/ComboBoxString.h"
#include "Components/EditableText.h"
#include "Components/EditableTextBox.h"
#include "Components/InputComponent.h"
#include "Components/ListView.h"
#include "Components/ListViewBase.h"
#include "Components/MultiLineEditableText.h"
#include "Components/MultiLineEditableTextBox.h"
#include "Components/RichTextBlock.h"
#include "Components/Slider.h"
#include "Components/SpinBox.h"
#include "Components/TextBlock.h"
#include "Containers/Set.h"
#include "Engine/World.h"
#include "GameFramework/PlayerController.h"
#include "GameFramework/PlayerInput.h"
#include "UMGScannerStepReader.h"
#include "UObject/UnrealType.h"

#include <type_traits>

namespace UE::UMGScanner
{
namespace
{
	/**
	 * An action that runs FunctionName, broadcasting FiredDelegate, with GetValue's result as its argument
	 * unless a property binding drives the value (BindingDelegate).
	 * GetValue isn't called for a bound value: reading it would run the binding's Blueprint code.
	 */
	template <typename WidgetType, typename GetValueType>
	FWidgetAction MakeValueEntry(
		const WidgetType& Widget,
		const FName FunctionName,
		const FName FiredDelegate,
		const FName BindingDelegate,
		GetValueType&& GetValue)
	{
		FWidgetAction Action;
		Action.Name = FunctionName;
		Action.FiredDelegate = FiredDelegate;
		if (BindingDelegate.IsNone() || !IsPropertyBound(Widget, BindingDelegate))
		{
			Action.Argument = MakeArgument(*WidgetType::StaticClass(), FunctionName, GetValue());
		}
		return Action;
	}

	/** SetText on an editable text widget, with its current text unless it holds a password. A read-only one takes no text. */
	template <typename TextEntryType>
	FWidgetContributor MakeTextEntryContributor(const FName BindingDelegate)
	{
		FWidgetContributor Contributor;
		Contributor.Scan = [BindingDelegate](FWidgetScan& Scan)
		{
			const TextEntryType& TextEntry = static_cast<const TextEntryType&>(Scan.GetWidget());
			if (TextEntry.GetIsReadOnly())
			{
				return;
			}
			bool bIsPassword = false;
			if constexpr (std::is_same_v<TextEntryType, UEditableText> || std::is_same_v<TextEntryType, UEditableTextBox>)
			{
				bIsPassword = TextEntry.GetIsPassword();
			}
			const FName SetText = GET_FUNCTION_NAME_CHECKED(TextEntryType, SetText);
			const FName OnTextCommitted = GET_MEMBER_NAME_CHECKED(TextEntryType, OnTextCommitted);
			if (bIsPassword)
			{
				FWidgetAction Action;
				Action.Name = SetText;
				Action.FiredDelegate = OnTextCommitted;
				Scan.AddAction(MoveTemp(Action));
				return;
			}
			Scan.AddAction(MakeValueEntry(TextEntry, SetText, OnTextCommitted, BindingDelegate, [&TextEntry]() { return TextEntry.GetText(); }));
		};
		return Contributor;
	}

	/** The component holding the input actions a user widget listens for (ListenForInputAction, Blueprint input action events). Null without any. */
	const UInputComponent* FindInputComponent(const UWidget& Widget)
	{
		// UUserWidget keeps its input component in a protected property.
		static const FObjectProperty* const ComponentProperty = FindFProperty<FObjectProperty>(UUserWidget::StaticClass(), TEXT("InputComponent"));
		return ComponentProperty && Widget.IsA<UUserWidget>()
			? Cast<UInputComponent>(ComponentProperty->GetObjectPropertyValue_InContainer(&Widget))
			: nullptr;
	}

	/** The input actions a user widget listens for, with the player's keys, and its Blueprint OnKeyDown override. */
	void ScanInput(FWidgetScan& Scan)
	{
		const UWidget& Widget = Scan.GetWidget();
		const APlayerController* Controller = Widget.GetOwningPlayer();
		const UInputComponent* InputComponent = FindInputComponent(Widget);
		if (InputComponent && Controller)
		{
			// The player runs these bindings whether or not the widget can be reached, unless its input mode suppresses legacy input.
			const bool bProcessed = Controller->IsInputComponentInStack(InputComponent) && !Controller->ShouldSuppressLegacyInputDelegates();
			const UWorld* World = Controller->GetWorld();
			const bool bPaused = World && World->IsPaused();
			for (int32 Index = 0; Index < InputComponent->GetNumActionBindings(); ++Index)
			{
				const FInputActionBinding& Binding = InputComponent->GetActionBinding(Index);
				const bool bBindingProcessed = bProcessed && (!bPaused || Binding.bExecuteWhenPaused);
				FWidgetAction Action;
				Action.Name = Binding.GetActionName();
				Action.bAvailable = bBindingProcessed;
				Action.HandlerObject = Binding.ActionDelegate.GetUObject();
				if (Controller->PlayerInput)
				{
					for (const FInputActionKeyMapping& Mapping : Controller->PlayerInput->GetKeysForAction(Action.Name))
					{
						FUMGScannerActionTrigger& Trigger = Action.Triggers.AddDefaulted_GetRef();
						Trigger.Key = Mapping.Key.ToString();
						Trigger.bAvailable = bBindingProcessed;
					}
				}
				Scan.AddAction(MoveTemp(Action));
			}
		}

		// The keys an override handles are only in its graph. A native declaration is no override.
		const FName OnKeyDown = GET_FUNCTION_NAME_CHECKED(UUserWidget, OnKeyDown);
		const UFunction* Event = Widget.IsA<UUserWidget>() ? Widget.GetClass()->FindFunctionByName(OnKeyDown) : nullptr;
		if (Event && !Event->GetOwnerClass()->HasAnyClassFlags(CLASS_Native))
		{
			FWidgetAction KeyDown;
			KeyDown.Name = OnKeyDown;
			KeyDown.HandlerObject = &Widget;
			KeyDown.HandlerFunction = OnKeyDown;
			Scan.AddAction(MoveTemp(KeyDown));
		}
	}

	/** The input actions a user widget listens for. Their handler's function can't be read, so only its object is. */
	void ReadInputConnections(const UWidget& Widget, FScanContext&, TArray<FUMGScannerConnection>& OutConnections)
	{
		const UInputComponent* InputComponent = FindInputComponent(Widget);
		for (int32 Index = 0; InputComponent && Index < InputComponent->GetNumActionBindings(); ++Index)
		{
			const FInputActionBinding& Binding = InputComponent->GetActionBinding(Index);
			FUMGScannerConnection& Connection = OutConnections.AddDefaulted_GetRef();
			Connection.Kind = EUMGScannerConnectionKind::Delegate;
			Connection.Name = Binding.GetActionName();
			if (const UObject* Owner = Binding.ActionDelegate.GetUObject())
			{
				Connection.Handler = MakeHandlerInfo(*Owner, NAME_None);
			}
		}
	}
}

void RegisterUMGContributors(TArray<FScannerExtensionHandle>& OutHandles)
{
	{
		FWidgetContributor Text;
		Text.ReadText = [](const UWidget& Widget)
		{
			const UTextBlock& TextBlock = static_cast<const UTextBlock&>(Widget);
			if (!TextBlock.TextDelegate.IsBound())
			{
				return TextBlock.GetText();
			}
			// GetText would call the binding, and GetAccessibleText can call a custom accessible text. The Slate text block's default
			// accessible text is the value it last painted.
#if WITH_ACCESSIBILITY
			if (const TSharedPtr<SWidget> SlateText = TextBlock.GetCachedWidget())
			{
				return SlateText->GetDefaultAccessibleText().Get(FText::GetEmpty());
			}
#endif
			return FText::GetEmpty();
		};
		OutHandles.Add(RegisterWidgetContributor(*UTextBlock::StaticClass(), MoveTemp(Text)));
	}
	{
		FWidgetContributor RichText;
		RichText.ReadText = [](const UWidget& Widget)
		{
			return static_cast<const URichTextBlock&>(Widget).GetText();
		};
		OutHandles.Add(RegisterWidgetContributor(*URichTextBlock::StaticClass(), MoveTemp(RichText)));
	}
	{
		FWidgetContributor Button;
		Button.Scan = [](FWidgetScan& Scan)
		{
			FWidgetAction Click;
			Click.Name = GET_MEMBER_NAME_CHECKED(UButton, OnClicked);
			Click.FiredDelegate = Click.Name;
			Scan.AddAction(MoveTemp(Click));
		};
		Button.bLabelledByTexts = true;
		Button.bExcludedFromParentLabel = true;
		OutHandles.Add(RegisterWidgetContributor(*UButton::StaticClass(), MoveTemp(Button)));
	}
	{
		FWidgetContributor CheckBox;
		CheckBox.Scan = [](FWidgetScan& Scan)
		{
			const UCheckBox& Widget = static_cast<const UCheckBox&>(Scan.GetWidget());
			// The member is deprecated for direct access, but it is the property a designer binding sets.
			PRAGMA_DISABLE_DEPRECATION_WARNINGS
			const FName BindingDelegate = GET_MEMBER_NAME_CHECKED(UCheckBox, CheckedStateDelegate);
			PRAGMA_ENABLE_DEPRECATION_WARNINGS
			Scan.AddAction(MakeValueEntry(
				Widget,
				GET_FUNCTION_NAME_CHECKED(UCheckBox, SetIsChecked),
				GET_MEMBER_NAME_CHECKED(UCheckBox, OnCheckStateChanged),
				BindingDelegate,
				[&Widget]()
				{
					return Widget.IsChecked();
				}));
		};
		OutHandles.Add(RegisterWidgetContributor(*UCheckBox::StaticClass(), MoveTemp(CheckBox)));
	}
	{
		FWidgetContributor Slider;
		Slider.Scan = [](FWidgetScan& Scan)
		{
			const USlider& Widget = static_cast<const USlider&>(Scan.GetWidget());
			// A locked slider takes no input.
			if (!Widget.IsLocked())
			{
				Scan.AddAction(MakeValueEntry(
					Widget,
					GET_FUNCTION_NAME_CHECKED(USlider, SetValue),
					GET_MEMBER_NAME_CHECKED(USlider, OnValueChanged),
					GET_MEMBER_NAME_CHECKED(USlider, ValueDelegate),
					[&Widget]()
					{
						return Widget.GetValue();
					}));
			}
		};
		OutHandles.Add(RegisterWidgetContributor(*USlider::StaticClass(), MoveTemp(Slider)));
	}
	{
		FWidgetContributor SpinBox;
		SpinBox.Scan = [](FWidgetScan& Scan)
		{
			const USpinBox& Widget = static_cast<const USpinBox&>(Scan.GetWidget());
			Scan.AddAction(MakeValueEntry(
				Widget,
				GET_FUNCTION_NAME_CHECKED(USpinBox, SetValue),
				GET_MEMBER_NAME_CHECKED(USpinBox, OnValueChanged),
				GET_MEMBER_NAME_CHECKED(USpinBox, ValueDelegate),
				[&Widget]()
				{
					return Widget.GetValue();
				}));
		};
		OutHandles.Add(RegisterWidgetContributor(*USpinBox::StaticClass(), MoveTemp(SpinBox)));
	}
	// The multi-line text widgets have no designer text binding.
	OutHandles.Add(RegisterWidgetContributor(*UEditableText::StaticClass(),
		MakeTextEntryContributor<UEditableText>(GET_MEMBER_NAME_CHECKED(UEditableText, TextDelegate))));
	OutHandles.Add(RegisterWidgetContributor(*UEditableTextBox::StaticClass(),
		MakeTextEntryContributor<UEditableTextBox>(GET_MEMBER_NAME_CHECKED(UEditableTextBox, TextDelegate))));
	OutHandles.Add(RegisterWidgetContributor(*UMultiLineEditableText::StaticClass(), MakeTextEntryContributor<UMultiLineEditableText>(NAME_None)));
	OutHandles.Add(RegisterWidgetContributor(*UMultiLineEditableTextBox::StaticClass(),
		MakeTextEntryContributor<UMultiLineEditableTextBox>(NAME_None)));
	{
		FWidgetContributor ComboBox;
		ComboBox.Scan = [](FWidgetScan& Scan)
		{
			const UComboBoxString& Widget = static_cast<const UComboBoxString&>(Scan.GetWidget());
			Scan.AddAction(MakeValueEntry(
				Widget,
				GET_FUNCTION_NAME_CHECKED(UComboBoxString, SetSelectedIndex),
				GET_MEMBER_NAME_CHECKED(UComboBoxString, OnSelectionChanged),
				NAME_None,
				[&Widget]()
				{
					return Widget.GetSelectedIndex();
				}));
		};
		OutHandles.Add(RegisterWidgetContributor(*UComboBoxString::StaticClass(), MoveTemp(ComboBox)));
	}
	{
		FWidgetContributor ComboBoxKey;
		ComboBoxKey.Scan = [](FWidgetScan& Scan)
		{
			const UComboBoxKey& Widget = static_cast<const UComboBoxKey&>(Scan.GetWidget());
			Scan.AddAction(MakeValueEntry(
				Widget,
				GET_FUNCTION_NAME_CHECKED(UComboBoxKey, SetSelectedOption),
				GET_MEMBER_NAME_CHECKED(UComboBoxKey, OnSelectionChanged),
				NAME_None,
				[&Widget]()
				{
					return Widget.GetSelectedOption();
				}));
		};
		OutHandles.Add(RegisterWidgetContributor(*UComboBoxKey::StaticClass(), MoveTemp(ComboBoxKey)));
	}
	{
		// A list's entries are labelled on their own.
		FWidgetContributor List;
		List.bExcludedFromParentLabel = true;
		OutHandles.Add(RegisterWidgetContributor(*UListViewBase::StaticClass(), FWidgetContributor(List)));

		// Items with no entry widget are counted on the list.
		List.Scan = [](FWidgetScan& Scan)
		{
			const UListView& ListView = static_cast<const UListView&>(Scan.GetWidget());
			TSet<const UObject*> RealizedItems;
			for (const UUserWidget* Entry : ListView.GetDisplayedEntryWidgets())
			{
				RealizedItems.Add(GetEntryItem(*Entry));
			}
			for (const UObject* Item : ListView.GetListItems())
			{
				if (Item && !RealizedItems.Contains(Item))
				{
					Scan.SetItemCount(ListView.GetNumItems());
					return;
				}
			}
		};
		OutHandles.Add(RegisterWidgetContributor(*UListView::StaticClass(), MoveTemp(List)));
	}
	{
		// An extension, because a closer class's contributor would replace one on UUserWidget.
		FScanExtension Input;
		Input.Scan = &ScanInput;
		Input.ReadConnections = &ReadInputConnections;
		OutHandles.Add(RegisterScanExtension(MoveTemp(Input)));
	}
}
}
