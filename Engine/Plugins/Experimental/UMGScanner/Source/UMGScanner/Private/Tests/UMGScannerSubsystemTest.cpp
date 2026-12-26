// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS

#include "UMGScannerSubsystem.h"

#include "Algo/AllOf.h"
#include "Blueprint/WidgetTree.h"
#include "Components/Button.h"
#include "Components/ComboBoxString.h"
#include "Components/EditableTextBox.h"
#include "Components/NamedSlot.h"
#include "Components/Slider.h"
#include "Components/TextBlock.h"
#include "Components/VerticalBox.h"
#include "Components/WidgetSwitcher.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/Engine.h"
#include "Engine/Level.h"
#include "Engine/LocalPlayer.h"
#include "Engine/World.h"
#include "GameFramework/PlayerController.h"
#include "GameFramework/PlayerInput.h"
#include "GameFramework/PlayerState.h"
#include "GameFramework/WorldSettings.h"
#include "InputCoreTypes.h"
#include "Misc/AutomationTest.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "ToolsetCore/ToolsetProvider.h"
#include "UMGScannerExtensions.h"
#include "UMGScannerTestPermissionProvider.h"
#include "UMGScannerTestWidgets.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "WHRefCache.h"
#include "Widgets/SWidget.h"

BEGIN_DEFINE_SPEC(
	FUMGScannerSubsystemTest,
	"Editor.UMG.UMGScanner",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter | EAutomationTestFlags::CriticalPriority)

/** The screen's Slate widget is kept alive here, because a ref resolves only while it exists. */
TStrongObjectPtr<UUMGScannerTestWidget> Screen;
TSharedPtr<SWidget> ScreenSlate;
FString ScreenRef;

/** Contributors and extensions a test registers, removed after it even when it fails early. */
TArray<UE::UMGScanner::FScannerExtensionHandle> Handles;

/** Adds a sub widget named Name, with an empty tree, under the screen's box. */
void AddSubWidget(const FName Name)
{
	UWidgetTree* Tree = Screen->WidgetTree;
	UUMGScannerTestSubWidget* Sub = NewObject<UUMGScannerTestSubWidget>(Tree, Name);
	Sub->WidgetTree = NewObject<UWidgetTree>(Sub, TEXT("WidgetTree"));
	Cast<UVerticalBox>(Tree->RootWidget)->AddChildToVerticalBox(Sub);
}

/** Rebuilds the screen's Slate widget, which gives widgets added after BeforeEach theirs. */
void RebuildScreen()
{
	ScreenSlate.Reset();
	ScreenSlate = Screen->TakeWidget();
	ScreenRef = UE::WidgetHelper::FWidgetRefCache::Get().GetOrAssignRef(ScreenSlate.ToSharedRef(), "t").ToString();
}

const FUMGScannerAction* FindAction(const FUMGScannerActionList& List, const FName OwnerName) const
{
	return List.Actions.FindByPredicate([&List, OwnerName](const FUMGScannerAction& Action)
	{
		return List.Widgets[Action.OwnerIndex].Name == TOptional<FName>(OwnerName);
	});
}

END_DEFINE_SPEC(FUMGScannerSubsystemTest)

void FUMGScannerSubsystemTest::Define()
{
	BeforeEach([this]()
	{
		// A user widget with a button, a nested user widget holding a button, and a switcher whose second page is inactive.
		Screen.Reset(NewObject<UUMGScannerTestWidget>(GetTransientPackage(), TEXT("Screen")));
		UWidgetTree* Tree = NewObject<UWidgetTree>(Screen.Get(), TEXT("WidgetTree"));
		Screen->WidgetTree = Tree;
		UVerticalBox* Box = Tree->ConstructWidget<UVerticalBox>();
		Tree->RootWidget = Box;
		UButton* PlayButton = Tree->ConstructWidget<UButton>(UButton::StaticClass(), TEXT("PlayButton"));
		UTextBlock* PlayText = Tree->ConstructWidget<UTextBlock>();
		PlayText->SetText(INVTEXT("Play"));
		PlayButton->AddChild(PlayText);
		Box->AddChildToVerticalBox(PlayButton);
		UTextBlock* Title = Tree->ConstructWidget<UTextBlock>();
		Title->SetText(INVTEXT("Title"));
		Box->AddChildToVerticalBox(Title);

		UUMGScannerTestWidget* Nested = NewObject<UUMGScannerTestWidget>(Tree, TEXT("Nested"));
		Nested->WidgetTree = NewObject<UWidgetTree>(Nested, TEXT("WidgetTree"));
		Nested->WidgetTree->RootWidget = Nested->WidgetTree->ConstructWidget<UButton>(UButton::StaticClass(), TEXT("InnerButton"));
		Box->AddChildToVerticalBox(Nested);

		UWidgetSwitcher* Pages = Tree->ConstructWidget<UWidgetSwitcher>(UWidgetSwitcher::StaticClass(), TEXT("Pages"));
		Pages->AddChild(Tree->ConstructWidget<UButton>(UButton::StaticClass(), TEXT("FirstPage")));
		Pages->AddChild(Tree->ConstructWidget<UButton>(UButton::StaticClass(), TEXT("SecondPage")));
		Pages->SetActiveWidgetIndex(0);
		Box->AddChildToVerticalBox(Pages);

		RebuildScreen();
	});

	AfterEach([this]()
	{
		for (const UE::UMGScanner::FScannerExtensionHandle Handle : Handles)
		{
			UE::UMGScanner::UnregisterScannerExtension(Handle);
		}
		Handles.Reset();
		ScreenSlate.Reset();
		Screen.Reset();
	});

	It("Lists the asked widget's own tree, and a widget-bound button by the delegate it runs", [this]()
	{
		const FUMGScannerActionList List = UUMGScannerSubsystem::Get()->GetActions(ScreenRef);

		// The unnamed vertical box has no label, authored name or item count, so it is not listed. The screen has no ancestors.
		if (TestEqual(TEXT("Widget count"), List.Widgets.Num(), 6))
		{
			TestEqual(TEXT("The screen is the root"), List.Widgets[0].Name, TOptional<FName>(TEXT("Screen")));
			TestEqual(TEXT("The screen has no parent"), List.Widgets[0].ParentIndex, static_cast<int32>(INDEX_NONE));
			TestEqual(TEXT("The button follows"), List.Widgets[1].Name, TOptional<FName>(TEXT("PlayButton")));
			TestEqual(TEXT("The button's parent"), List.Widgets[1].ParentIndex, 0);
			TestEqual(TEXT("The button's depth"), List.Widgets[1].Depth, 1);
			TestEqual(TEXT("The button is labelled by its text"), List.Widgets[1].Label.Get(FText::GetEmpty()).ToString(), FString(TEXT("Play")));
			TestTrue(TEXT("Navigation reaches the button"), List.Widgets[1].bSupportsKeyboardFocus);
			TestFalse(TEXT("The screen is a container, so its texts don't label it"), List.Widgets[0].Label.IsSet());
		}
		if (TestEqual(TEXT("The own buttons' clicks"), List.Actions.Num(), 3))
		{
			TestEqual(TEXT("Owned by the button"), List.Actions[0].OwnerIndex, 1);
			TestEqual(TEXT("It is OnClicked"), List.Actions[0].Name.Name, GET_MEMBER_NAME_CHECKED(UButton, OnClicked));
			TestEqual(TEXT("No triggers"), List.Actions[0].Triggers.Num(), 0);
		}
	});

	It("Gives each listed widget a ref that resolves back to its Slate widget", [this]()
	{
		const FUMGScannerActionList List = UUMGScannerSubsystem::Get()->GetActions(ScreenRef);

		TestTrue(TEXT("Every widget has a ref"), Algo::AllOf(List.Widgets, [](const FUMGScannerWidgetInfo& Info) { return !Info.Ref.IsEmpty(); }));
		const FUMGScannerWidgetInfo* PlayButton = List.Widgets.FindByPredicate([](const FUMGScannerWidgetInfo& Info)
		{
			return Info.Name == TOptional<FName>(TEXT("PlayButton"));
		});
		if (TestNotNull(TEXT("The button is listed"), PlayButton))
		{
			TestEqual(TEXT("The button's class"), PlayButton->Class, FPackageName::GetShortName(UButton::StaticClass()->GetPathName()));
			const UWidget* Button = Screen->WidgetTree->FindWidget(TEXT("PlayButton"));
			TestTrue(TEXT("The ref resolves to the button's Slate widget"),
				UE::WidgetHelper::FWidgetRefCache::Get().ResolveRef(FStringView(PlayButton->Ref)) == Button->GetCachedWidget());
		}
	});

	It("Counts the actions inside a nested user widget instead of listing them", [this]()
	{
		const FUMGScannerActionList List = UUMGScannerSubsystem::Get()->GetActions(ScreenRef);

		const FUMGScannerWidgetInfo* Nested = List.Widgets.FindByPredicate([](const FUMGScannerWidgetInfo& Owner)
		{
			return Owner.Name == TOptional<FName>(TEXT("Nested"));
		});
		if (TestNotNull(TEXT("The nested widget is an owner"), Nested))
		{
			TestEqual(TEXT("Its action count"), Nested->NestedActionCount, 1);
		}
		TestFalse(TEXT("Its button is not listed"), List.Widgets.ContainsByPredicate([](const FUMGScannerWidgetInfo& Owner)
		{
			return Owner.Name == TOptional<FName>(TEXT("InnerButton"));
		}));
		TestEqual(TEXT("The screen's own owners have no count"), List.Widgets[0].NestedActionCount, 0);
	});

	It("Lists the actions inside a nested user widget when asked to", [this]()
	{
		const FUMGScannerActionList List = UUMGScannerSubsystem::Get()->GetActions(ScreenRef, -1, true);

		TestNotNull(TEXT("The inner button's action is listed"), FindAction(List, TEXT("InnerButton")));
		TestTrue(TEXT("Nothing is counted"), Algo::AllOf(List.Widgets, [](const FUMGScannerWidgetInfo& Owner)
		{
			return Owner.NestedActionCount == 0;
		}));
	});

	It("Lists a button authored in the screen's tree but slotted into a nested widget's named slot", [this]()
	{
		UWidgetTree* Tree = Screen->WidgetTree;
		UUMGScannerTestWidget* Host = NewObject<UUMGScannerTestWidget>(Tree, TEXT("Host"));
		Host->WidgetTree = NewObject<UWidgetTree>(Host, TEXT("WidgetTree"));
		Host->WidgetTree->RootWidget = Host->WidgetTree->ConstructWidget<UNamedSlot>(UNamedSlot::StaticClass(), TEXT("Content"));
		Cast<UVerticalBox>(Tree->RootWidget)->AddChildToVerticalBox(Host);
		Host->SetContentForSlot(TEXT("Content"), Tree->ConstructWidget<UButton>(UButton::StaticClass(), TEXT("SlottedButton")));

		const FUMGScannerActionList List = UUMGScannerSubsystem::Get()->GetActions(ScreenRef);

		TestNotNull(TEXT("The slotted button is listed"), FindAction(List, TEXT("SlottedButton")));
		const FUMGScannerWidgetInfo* HostOwner = List.Widgets.FindByPredicate([](const FUMGScannerWidgetInfo& Owner)
		{
			return Owner.Name == TOptional<FName>(TEXT("Host"));
		});
		if (TestNotNull(TEXT("The host is an owner"), HostOwner))
		{
			TestEqual(TEXT("The host counts nothing"), HostOwner->NestedActionCount, 0);
		}
	});

	It("Lists a button with no label and no authored name as its own owner", [this]()
	{
		// A generated name is never reported, and the button holds no text.
		UWidgetTree* Tree = Screen->WidgetTree;
		UButton* Anonymous = Tree->ConstructWidget<UButton>(UButton::StaticClass());
		Cast<UVerticalBox>(Tree->RootWidget)->AddChildToVerticalBox(Anonymous);
		RebuildScreen();

		const FUMGScannerActionList List = UUMGScannerSubsystem::Get()->GetActions(ScreenRef);

		const FUMGScannerAction* Action = List.Actions.FindByPredicate([&List](const FUMGScannerAction& Candidate)
		{
			const FUMGScannerWidgetInfo& Owner = List.Widgets[Candidate.OwnerIndex];
			return !Owner.Name.IsSet() && !Owner.Label.IsSet() && Owner.Class == FPackageName::GetShortName(UButton::StaticClass()->GetPathName());
		});
		if (TestNotNull(TEXT("The unnamed button's action"), Action))
		{
			const FUMGScannerWidgetInfo& Owner = List.Widgets[Action->OwnerIndex];
			TestFalse(TEXT("The owner has its own ref"), Owner.Ref.IsEmpty());
			TestEqual(TEXT("The owner sits under the screen"), Owner.ParentIndex, 0);
			TestTrue(TEXT("The ref resolves to the button's Slate widget"),
				UE::WidgetHelper::FWidgetRefCache::Get().ResolveRef(FStringView(Owner.Ref)) == Anonymous->GetCachedWidget());
		}
	});

	It("Labels a button by all its texts, hidden ones included, but not by a button inside it", [this]()
	{
		UWidgetTree* Tree = Screen->WidgetTree;
		UButton* PlayButton = Cast<UButton>(Tree->FindWidget(TEXT("PlayButton")));
		UVerticalBox* Texts = Tree->ConstructWidget<UVerticalBox>();
		for (const FText& Text : { INVTEXT("Play"), INVTEXT("Hidden"), INVTEXT("8.5K") })
		{
			UTextBlock* TextBlock = Tree->ConstructWidget<UTextBlock>();
			TextBlock->SetText(Text);
			Texts->AddChildToVerticalBox(TextBlock);
		}
		Texts->GetChildAt(1)->SetVisibility(ESlateVisibility::Collapsed);
		UButton* Info = Tree->ConstructWidget<UButton>(UButton::StaticClass(), TEXT("Info"));
		UTextBlock* InfoText = Tree->ConstructWidget<UTextBlock>();
		InfoText->SetText(INVTEXT("Info"));
		Info->AddChild(InfoText);
		Texts->AddChildToVerticalBox(Info);
		PlayButton->SetContent(Texts);

		const FUMGScannerActionList List = UUMGScannerSubsystem::Get()->GetActions(ScreenRef);

		TestEqual(TEXT("The texts, in tree order"), List.Widgets[1].Label.Get(FText::GetEmpty()).ToString(), FString(TEXT("Play, Hidden, 8.5K")));
	});

	It("Labels a button by its bound text's last painted value, without running the binding", [this]()
	{
		UButton* PlayButton = Cast<UButton>(Screen->WidgetTree->FindWidget(TEXT("PlayButton")));
		const TStrongObjectPtr<UUMGScannerTestListener> Listener(NewObject<UUMGScannerTestListener>());
		Cast<UTextBlock>(PlayButton->GetContent())->TextDelegate.BindDynamic(Listener.Get(), &UUMGScannerTestListener::ReadText);
		RebuildScreen();
		// The prepass runs the binding, as painting would.
		ScreenSlate->SlatePrepass();
		const int32 ReadsBeforeScan = Listener->TextReads;

		const FUMGScannerActionList List = UUMGScannerSubsystem::Get()->GetActions(ScreenRef);

		TestEqual(TEXT("The painted text labels the button"), List.Widgets[1].Label.Get(FText::GetEmpty()).ToString(), FString(TEXT("Bound")));
		TestEqual(TEXT("The scan didn't run the binding"), Listener->TextReads, ReadsBeforeScan);
	});

	It("Lists value entry with the widget's current value, and nothing for a read-only text box", [this]()
	{
		UWidgetTree* Tree = Screen->WidgetTree;
		UVerticalBox* Box = Cast<UVerticalBox>(Tree->RootWidget);
		USlider* Volume = Tree->ConstructWidget<USlider>(USlider::StaticClass(), TEXT("Volume"));
		Volume->SetValue(0.25f);
		Box->AddChildToVerticalBox(Volume);
		UEditableTextBox* PlayerName = Tree->ConstructWidget<UEditableTextBox>(UEditableTextBox::StaticClass(), TEXT("PlayerName"));
		PlayerName->SetText(INVTEXT("Name"));
		Box->AddChildToVerticalBox(PlayerName);
		UEditableTextBox* ReadOnly = Tree->ConstructWidget<UEditableTextBox>(UEditableTextBox::StaticClass(), TEXT("ReadOnly"));
		ReadOnly->SetIsReadOnly(true);
		Box->AddChildToVerticalBox(ReadOnly);
		UComboBoxString* Region = Tree->ConstructWidget<UComboBoxString>(UComboBoxString::StaticClass(), TEXT("Region"));
		Region->AddOption(TEXT("EU"));
		Region->AddOption(TEXT("NA"));
		Region->SetSelectedIndex(1);
		Box->AddChildToVerticalBox(Region);
		RebuildScreen();

		const FUMGScannerActionList List = UUMGScannerSubsystem::Get()->GetActions(ScreenRef);

		const FUMGScannerAction* SetValue = FindAction(List, TEXT("Volume"));
		if (TestNotNull(TEXT("The slider's action"), SetValue) && TestTrue(TEXT("The slider's value"), SetValue->Name.Argument.IsSet()))
		{
			TestEqual(TEXT("It is SetValue"), SetValue->Name.Name, FName(TEXT("SetValue")));
			TestEqual(TEXT("With the current value"), SetValue->Name.Argument->GetValueFloat(TEXT("InValue")).GetValue(), 0.25f);
		}
		const FUMGScannerAction* SetText = FindAction(List, TEXT("PlayerName"));
		if (TestNotNull(TEXT("The text box's action"), SetText) && TestTrue(TEXT("The text box's text"), SetText->Name.Argument.IsSet()))
		{
			TestEqual(TEXT("It is SetText"), SetText->Name.Name, FName(TEXT("SetText")));
			TestEqual(TEXT("With the current text"), SetText->Name.Argument->GetValueText(TEXT("InText")).GetValue().ToString(),
				FString(TEXT("Name")));
		}
		TestNull(TEXT("A read-only text box takes no text"), FindAction(List, TEXT("ReadOnly")));
		const FUMGScannerAction* SetSelectedIndex = FindAction(List, TEXT("Region"));
		if (TestNotNull(TEXT("The combo box's action"), SetSelectedIndex)
			&& TestTrue(TEXT("The combo box's index"), SetSelectedIndex->Name.Argument.IsSet()))
		{
			TestEqual(TEXT("It is SetSelectedIndex"), SetSelectedIndex->Name.Name, FName(TEXT("SetSelectedIndex")));
			TestEqual(TEXT("With the current index"), SetSelectedIndex->Name.Argument->GetValueInt32(TEXT("Index")).GetValue(), 1);
		}
	});

	It("Reports the listener of the delegate a click fires as its handler, not a listener of another delegate", [this]()
	{
		UButton* PlayButton = Cast<UButton>(Screen->WidgetTree->FindWidget(TEXT("PlayButton")));
		const TStrongObjectPtr<UUMGScannerTestListener> Listener(NewObject<UUMGScannerTestListener>());
		PlayButton->OnHovered.AddDynamic(Listener.Get(), &UUMGScannerTestListener::HandleHovered);
		PlayButton->OnClicked.AddDynamic(Listener.Get(), &UUMGScannerTestListener::HandleClicked);

		const FUMGScannerActionList List = UUMGScannerSubsystem::Get()->GetActions(ScreenRef);

		const FUMGScannerAction* Click = FindAction(List, TEXT("PlayButton"));
		if (!TestNotNull(TEXT("The click"), Click))
		{
			return;
		}
		if (TestTrue(TEXT("The click has a handler"), Click->ExpectedOutcome.Handler.IsSet()))
		{
			TestEqual(TEXT("It is the click listener"), Click->ExpectedOutcome.Handler->FunctionName,
				TOptional<FName>(GET_FUNCTION_NAME_CHECKED(UUMGScannerTestListener, HandleClicked)));
		}
		// The button's wiring as a whole is on the widget, the hover listener included.
		TestTrue(TEXT("The widget lists its hover listener"),
			List.Widgets[Click->OwnerIndex].Connections.ContainsByPredicate([](const FUMGScannerConnection& Connection)
		{
			return Connection.Name == GET_MEMBER_NAME_CHECKED(UButton, OnHovered)
				&& Connection.Handler
				&& Connection.Handler->FunctionName == TOptional<FName>(GET_FUNCTION_NAME_CHECKED(UUMGScannerTestListener, HandleHovered));
		}));
	});

	It("Reports a switcher's inactive page unavailable", [this]()
	{
		const FUMGScannerActionList List = UUMGScannerSubsystem::Get()->GetActions(ScreenRef);

		const FUMGScannerAction* First = FindAction(List, TEXT("FirstPage"));
		const FUMGScannerAction* Second = FindAction(List, TEXT("SecondPage"));
		if (TestNotNull(TEXT("The active page's action"), First))
		{
			TestTrue(TEXT("The active page is available"), First->Availability.bAvailable);
		}
		if (TestNotNull(TEXT("The inactive page's action"), Second))
		{
			TestFalse(TEXT("The inactive page is unavailable"), Second->Availability.bAvailable);
		}
	});

	It("Reports a button unavailable when it or an ancestor takes no input, but not under a self hit-test invisible ancestor", [this]()
	{
		UWidget* Pages = Screen->WidgetTree->FindWidget(TEXT("Pages"));
		UWidget* FirstPage = Screen->WidgetTree->FindWidget(TEXT("FirstPage"));
		auto IsFirstPageAvailable = [this]()
		{
			const FUMGScannerAction* First = FindAction(UUMGScannerSubsystem::Get()->GetActions(ScreenRef), TEXT("FirstPage"));
			return First && First->Availability.bAvailable;
		};

		Pages->SetVisibility(ESlateVisibility::SelfHitTestInvisible);
		TestTrue(TEXT("Available while its ancestor's children take input"), IsFirstPageAvailable());

		FirstPage->SetVisibility(ESlateVisibility::SelfHitTestInvisible);
		TestFalse(TEXT("Unavailable when the button itself isn't hit-testable"), IsFirstPageAvailable());
		FirstPage->SetVisibility(ESlateVisibility::Visible);

		Pages->SetVisibility(ESlateVisibility::HitTestInvisible);
		TestFalse(TEXT("Unavailable once nothing below takes input"), IsFirstPageAvailable());
	});

	It("Asks the contributor of the closest registered class", [this]()
	{
		using namespace UE::UMGScanner;
		const FName OpenName(TEXT("Open"));
		FWidgetContributor Base;
		Base.Scan = [OpenName](FWidgetScan& Scan)
		{
			FWidgetAction Open;
			Open.Name = OpenName;
			Scan.AddAction(MoveTemp(Open));
		};
		Handles.Add(RegisterWidgetContributor(*UUMGScannerTestWidget::StaticClass(), MoveTemp(Base)));
		AddExpectedMessagePlain(TEXT("already has a contributor"), ELogVerbosity::Warning);
		TestFalse(TEXT("A class takes one contributor"),
			RegisterWidgetContributor(*UUMGScannerTestWidget::StaticClass(), FWidgetContributor()).IsValid());
		AddSubWidget(TEXT("Sub"));
		RebuildScreen();

		const FUMGScannerActionList Inherited = UUMGScannerSubsystem::Get()->GetActions(ScreenRef, -1, true);
		const FUMGScannerAction* SubOpen = FindAction(Inherited, TEXT("Sub"));
		TestTrue(TEXT("A subclass without a contributor uses its base's"), SubOpen && SubOpen->Name.Name == OpenName);

		const FScannerExtensionHandle SubHandle = RegisterWidgetContributor(*UUMGScannerTestSubWidget::StaticClass(), FWidgetContributor());
		Handles.Add(SubHandle);
		const FUMGScannerActionList Replaced = UUMGScannerSubsystem::Get()->GetActions(ScreenRef, -1, true);
		TestNull(TEXT("The closer contributor replaces the base's"), FindAction(Replaced, TEXT("Sub")));
		TestNotNull(TEXT("The base keeps its own"), FindAction(Replaced, TEXT("Nested")));

		UnregisterScannerExtension(SubHandle);
		const FUMGScannerActionList Restored = UUMGScannerSubsystem::Get()->GetActions(ScreenRef, -1, true);
		const FUMGScannerAction* RestoredOpen = FindAction(Restored, TEXT("Sub"));
		TestTrue(TEXT("Unregistering the closer one restores the base's"), RestoredOpen && RestoredOpen->Name.Name == OpenName);
	});

	It("Folds a trigger widget and a SameAs action into the keyed action they name", [this]()
	{
		using namespace UE::UMGScanner;
		static const uint8 BackKey = 0;
		FWidgetContributor Keyed;
		Keyed.Scan = [](FWidgetScan& Scan)
		{
			FWidgetAction Back;
			Back.Name = TEXT("Back");
			Back.Key = &BackKey;
			// As an input binding the router doesn't process.
			Back.bAvailable = false;
			Scan.AddAction(MoveTemp(Back));
		};
		Handles.Add(RegisterWidgetContributor(*UUMGScannerTestSubWidget::StaticClass(), MoveTemp(Keyed)));
		// An extension, because the buttons that point at the key are plain UButtons whose contributor is UMG's.
		FScanExtension Pointers;
		Pointers.Scan = [](FWidgetScan& Scan)
		{
			if (Scan.GetWidget().GetFName() == TEXT("PlayButton"))
			{
				Scan.AddTriggerFor(&BackKey, false);
			}
			else if (Scan.GetWidget().GetFName() == TEXT("FirstPage"))
			{
				FWidgetAction Press;
				Press.Name = TEXT("Press");
				Press.SameAs = &BackKey;
				Scan.AddAction(MoveTemp(Press));
			}
		};
		Handles.Add(RegisterScanExtension(MoveTemp(Pointers)));
		AddSubWidget(TEXT("Sub"));
		RebuildScreen();

		const FUMGScannerActionList List = UUMGScannerSubsystem::Get()->GetActions(ScreenRef);

		const FUMGScannerAction* Back = FindAction(List, TEXT("Sub"));
		if (!TestNotNull(TEXT("The keyed action"), Back))
		{
			return;
		}
		auto FindTriggerOn = [&List, Back](const FName OwnerName)
		{
			return Back->Triggers.FindByPredicate([&List, OwnerName](const FUMGScannerActionTrigger& Trigger)
			{
				return Trigger.DisplayWidgetOwnerIndex && List.Widgets[*Trigger.DisplayWidgetOwnerIndex].Name == TOptional<FName>(OwnerName);
			});
		};
		const FUMGScannerActionTrigger* ThroughBinding = FindTriggerOn(TEXT("PlayButton"));
		const FUMGScannerActionTrigger* OwnPress = FindTriggerOn(TEXT("FirstPage"));
		if (TestNotNull(TEXT("The trigger widget runs it"), ThroughBinding))
		{
			TestFalse(TEXT("The trigger widget runs it through the unprocessed binding"), ThroughBinding->bAvailable);
		}
		if (TestNotNull(TEXT("The SameAs widget runs it"), OwnPress))
		{
			TestTrue(TEXT("The SameAs widget's press works without the binding"), OwnPress->bAvailable);
		}
		TestTrue(TEXT("The action is available through the SameAs press"), Back->Availability.bAvailable);
		TestFalse(TEXT("The SameAs action is folded away"), List.Actions.ContainsByPredicate([](const FUMGScannerAction& Action)
		{
			return Action.Name.Name == TEXT("Press");
		}));
	});

	It("Lists the input actions a user widget listens for, with the player's keys, available while the player processes them", [this]()
	{
		const TStrongObjectPtr<ULocalPlayer> LocalPlayer(NewObject<ULocalPlayer>(GEngine));
		UWorld* World = UWorld::CreateWorld(EWorldType::Game, false);
		ON_SCOPE_EXIT
		{
			World->DestroyWorld(false);
		};
		APlayerController* Controller = NewObject<APlayerController>(World->PersistentLevel);
		LocalPlayer->PlayerController = Controller;
		Controller->PlayerInput = NewObject<UPlayerInput>(Controller);
		Controller->PlayerInput->AddActionMapping(FInputActionKeyMapping(TEXT("UMGScannerListened"), EKeys::K));
		Controller->PlayerInput->AddActionMapping(FInputActionKeyMapping(TEXT("UMGScannerBound"), EKeys::Gamepad_FaceButton_Top));
		Screen->SetPlayerContext(FLocalPlayerContext(LocalPlayer.Get()));
		Screen->ListenForActions(TEXT("UMGScannerListened"), TEXT("UMGScannerBound"));

		auto TestAction = [this](const FUMGScannerActionList& List, const FName Name, const FKey& Key, const bool bAvailable)
		{
			const FUMGScannerAction* Action = List.Actions.FindByPredicate([Name](const FUMGScannerAction& Candidate)
			{
				return Candidate.Name.Name == Name;
			});
			if (!TestNotNull(*Name.ToString(), Action))
			{
				return;
			}
			TestEqual(TEXT("The screen owns it"), Action->OwnerIndex, 0);
			TestEqual(TEXT("Its availability"), Action->Availability.bAvailable, bAvailable);
			if (TestEqual(TEXT("One key"), Action->Triggers.Num(), 1))
			{
				TestEqual(TEXT("The mapped key"), Action->Triggers[0].Key, TOptional<FString>(Key.ToString()));
				TestEqual(TEXT("The key's availability"), Action->Triggers[0].bAvailable, bAvailable);
			}
			if (TestTrue(TEXT("It has a handler"), Action->ExpectedOutcome.Handler.IsSet()))
			{
				TestEqual(TEXT("The handler's object"), Action->ExpectedOutcome.Handler->ObjectName, Screen->GetFName());
			}
			TestTrue(TEXT("The screen lists the binding as a connection"),
				List.Widgets[0].Connections.ContainsByPredicate([Name](const FUMGScannerConnection& Connection) { return Connection.Name == Name; }));
		};

		const FUMGScannerActionList Processed = UUMGScannerSubsystem::Get()->GetActions(ScreenRef);
		TestAction(Processed, TEXT("UMGScannerListened"), EKeys::K, true);
		TestAction(Processed, TEXT("UMGScannerBound"), EKeys::Gamepad_FaceButton_Top, true);

		Controller->SetForceSuppressionOfLegacyInputDelegates(true);
		const FUMGScannerActionList Suppressed = UUMGScannerSubsystem::Get()->GetActions(ScreenRef);
		TestAction(Suppressed, TEXT("UMGScannerBound"), EKeys::Gamepad_FaceButton_Top, false);
		Controller->SetForceSuppressionOfLegacyInputDelegates(false);

		World->GetWorldSettings()->SetPauserPlayerState(NewObject<APlayerState>(World->PersistentLevel));
		const FUMGScannerActionList Paused = UUMGScannerSubsystem::Get()->GetActions(ScreenRef);
		TestAction(Paused, TEXT("UMGScannerBound"), EKeys::Gamepad_FaceButton_Top, false);
		World->GetWorldSettings()->SetPauserPlayerState(nullptr);

		Screen->StopProcessingActions();
		const FUMGScannerActionList Stopped = UUMGScannerSubsystem::Get()->GetActions(ScreenRef);
		TestAction(Stopped, TEXT("UMGScannerListened"), EKeys::K, false);
	});

	It("Lists a Blueprint OnKeyDown override by its handler, without keys", [this]()
	{
		// A Blueprint class that overrides OnKeyDown, without the editor's compiler.
		const FName OnKeyDown = GET_FUNCTION_NAME_CHECKED(UUserWidget, OnKeyDown);
		UClass* Parent = UUMGScannerTestWidget::StaticClass();
		UBlueprintGeneratedClass* Class = NewObject<UBlueprintGeneratedClass>(GetTransientPackage(), NAME_None, RF_Transient);
		Class->SetSuperStruct(Parent);
		Class->ClassFlags |= Parent->ClassFlags & CLASS_Inherit;
		Class->AddFunctionToFunctionMap(NewObject<UFunction>(Class, OnKeyDown, RF_Transient), OnKeyDown);
		Class->Bind();
		Class->StaticLink(true);
		Class->AssembleReferenceTokenStream();
		Class->GetDefaultObject();
		Class->UpdateCustomPropertyListForPostConstruction();
		UUserWidget* KeyPanel = NewObject<UUserWidget>(Screen->WidgetTree, Class, TEXT("KeyPanel"));
		Cast<UVerticalBox>(Screen->WidgetTree->RootWidget)->AddChildToVerticalBox(KeyPanel);

		const FUMGScannerActionList List = UUMGScannerSubsystem::Get()->GetActions(ScreenRef);

		const FUMGScannerAction* Action = FindAction(List, TEXT("KeyPanel"));
		if (TestNotNull(TEXT("The override is listed"), Action))
		{
			TestEqual(TEXT("Its name"), Action->Name.Name, OnKeyDown);
			TestEqual(TEXT("No keys"), Action->Triggers.Num(), 0);
			TestTrue(TEXT("Its handler is the override"),
				Action->ExpectedOutcome.Handler && Action->ExpectedOutcome.Handler->FunctionName == TOptional<FName>(OnKeyDown));
		}
	});

	It("Reads only MaxDepth levels below the asked widget", [this]()
	{
		auto HasClickOn = [this](const FUMGScannerActionList& List, const FName OwnerName)
		{
			return FindAction(List, OwnerName) != nullptr;
		};

		const FUMGScannerActionList Alone = UUMGScannerSubsystem::Get()->GetActions(ScreenRef, 0);
		TestEqual(TEXT("At depth 0, the screen alone has no actions"), Alone.Actions.Num(), 0);

		// The screen's box is level 1, so its buttons are level 2 and the switcher's pages level 3.
		const FUMGScannerActionList TwoLevels = UUMGScannerSubsystem::Get()->GetActions(ScreenRef, 2);
		TestTrue(TEXT("A button on level 2 is read"), HasClickOn(TwoLevels, TEXT("PlayButton")));
		TestFalse(TEXT("A switcher page on level 3 is not"), HasClickOn(TwoLevels, TEXT("FirstPage")));
	});

	It("Lists a password box's SetText without its text", [this]()
	{
		UWidgetTree* Tree = Screen->WidgetTree;
		UEditableTextBox* Password = Tree->ConstructWidget<UEditableTextBox>(UEditableTextBox::StaticClass(), TEXT("Password"));
		Password->SetText(INVTEXT("Secret"));
		Password->SetIsPassword(true);
		Cast<UVerticalBox>(Tree->RootWidget)->AddChildToVerticalBox(Password);
		RebuildScreen();

		const FUMGScannerActionList List = UUMGScannerSubsystem::Get()->GetActions(ScreenRef);

		const FUMGScannerAction* SetText = FindAction(List, TEXT("Password"));
		if (TestNotNull(TEXT("The password box's action"), SetText))
		{
			TestFalse(TEXT("Its text isn't read"), SetText->Name.Argument.IsSet());
		}
	});

	It("Makes a widget's actions unavailable when one of its states blocks them", [this]()
	{
		using namespace UE::UMGScanner;
		FWidgetContributor Locked;
		Locked.Scan = [](FWidgetScan& Scan)
		{
			FWidgetAction Open;
			Open.Name = TEXT("Open");
			Scan.AddAction(MoveTemp(Open));
		};
		Locked.ReadStates = [](const UWidget&, FScanContext&, TArray<FUMGScannerWidgetState>& OutStates)
		{
			OutStates.Add({ TEXT("IsLocked"), true, true });
		};
		Handles.Add(RegisterWidgetContributor(*UUMGScannerTestSubWidget::StaticClass(), MoveTemp(Locked)));
		AddSubWidget(TEXT("Sub"));
		RebuildScreen();

		const FUMGScannerActionList List = UUMGScannerSubsystem::Get()->GetActions(ScreenRef);

		const FUMGScannerAction* Open = FindAction(List, TEXT("Sub"));
		if (TestNotNull(TEXT("The locked widget's action"), Open))
		{
			TestFalse(TEXT("It is unavailable"), Open->Availability.bAvailable);
			TestTrue(TEXT("The state is reported"), Open->Availability.States.ContainsByPredicate([](const FUMGScannerWidgetState& State)
			{
				return State.Name == TEXT("IsLocked") && State.bValue && State.bBlocksActions;
			}));
		}
	});

	It("Lists nothing for a ref that doesn't resolve", [this]()
	{
		// RaiseScriptError reaches script and MCP callers only, so a direct C++ call just gets an empty list.
		const FUMGScannerActionList List = UUMGScannerSubsystem::Get()->GetActions(TEXT("t_does_not_exist"));
		TestEqual(TEXT("No widgets"), List.Widgets.Num(), 0);
		TestEqual(TEXT("No actions"), List.Actions.Num(), 0);
	});

	It("Hides the toolset from restricted hosts", [this]()
	{
		const UObject* Subsystem = UUMGScannerSubsystem::StaticClass()->GetDefaultObject();
		const TStrongObjectPtr<UUMGScannerTestPermissionProvider> Permissions(NewObject<UUMGScannerTestPermissionProvider>());
		TestFalse(TEXT("Visible to an unrestricted host"), IToolsetProvider::Execute_IsToolsetHidden(Subsystem, Permissions.Get()));
		Permissions->bRestricted = true;
		TestTrue(TEXT("Hidden from a restricted host"), IToolsetProvider::Execute_IsToolsetHidden(Subsystem, Permissions.Get()));
	});
}

#endif // WITH_DEV_AUTOMATION_TESTS
