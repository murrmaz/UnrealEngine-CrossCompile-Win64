// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#include "RenderCooker/TextureBuildData.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "UMGEditorTestFlags.h"
#include "UMGEditorTestScriptCall.h"
#include "UMGEditorTestWidgets.h"

#include "Animation/MovieScene2DTransformSection.h"
#include "Animation/MovieScene2DTransformTrack.h"
#include "Animation/MovieSceneWidgetMaterialTrack.h"
#include "Animation/WidgetAnimation.h"
#include "AssetRegistry/AssetData.h"
#include "AssetScriptingUtils.h"
#include "Blueprint/UserWidget.h"
#include "Blueprint/WidgetTree.h"
#include "BlueprintEditorLibrary.h"
#include "Components/Border.h"
#include "Components/Button.h"
#include "Components/CanvasPanel.h"
#include "Components/CanvasPanelSlot.h"
#include "Components/ContentWidget.h"
#include "Components/ExpandableArea.h"
#include "Components/HorizontalBox.h"
#include "Components/HorizontalBoxSlot.h"
#include "Components/Image.h"
#include "Components/NamedSlot.h"
#include "Components/NamedSlotInterface.h"
#include "Components/Overlay.h"
#include "Components/OverlaySlot.h"
#include "Components/PanelSlot.h"
#include "Components/PanelWidget.h"
#include "Components/SafeZone.h"
#include "Components/SafeZoneSlot.h"
#include "Components/TextBlock.h"
#include "Components/VerticalBox.h"
#include "Components/VerticalBoxSlot.h"
#include "Containers/Ticker.h"
#include "EdGraphSchema_K2.h"
#include "Editor/EditorEngine.h"
#include "Editor/TransBuffer.h"
#include "Editor/UnrealEdEngine.h"
#include "Engine/Blueprint.h"
#include "HAL/PlatformTime.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformApplicationMisc.h"
#include "IAssetTools.h"
#include "ISequencer.h"
#include "ImageCore.h"
#include "ImageUtils.h"
#include "Engine/Texture2D.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformTime.h"
#include "Internationalization/Culture.h"
#include "Internationalization/Internationalization.h"
#include "Internationalization/TextLocalizationManager.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "MovieScene.h"
#include "Misc/App.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/FileHelper.h"
#include "Misc/NamePermissionList.h"
#include "Misc/ObjectThumbnail.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "ObjectTools.h"
#include "Misc/NamePermissionList.h"
#include "Misc/PackageName.h"
#include "Misc/ITransaction.h"
#include "Misc/ScopeExit.h"
#include "Preferences/UnrealEdOptions.h"
#include "ScopedTransaction.h"
#include "Settings/WidgetDesignerSettings.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "IAssetTools.h"
#include "IHasClipboardExtensibility.h"
#include "UMGEditorModule.h"
#include "UMGEditorProjectSettings.h"
#include "Settings/LevelEditorPlaySettings.h"
#include "UMGDesignerEditorSubsystem.h"
#include "UObject/ObjectRedirector.h"
#include "Slate/SObjectWidget.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "UObject/PropertyAccessUtil.h"
#include "UObject/UnrealType.h"
#include "UnrealEdGlobals.h"
#include "WidgetBlueprint.h"
#include "WidgetBlueprintEditor.h"
#include "WidgetBlueprintEditorSubsystem.h"
#include "WidgetBlueprintEditorUtils.h"
#include "WidgetPaletteFavorites.h"

namespace UE::UMGEditor::Tests::EditorSubsystemPrivate
{
	inline int32& NextAssetIndex()
	{
		static int32 Index = 0;
		return Index;
	}

	inline int32 GetUndoQueueLength()
	{
		const UTransBuffer* TransBuffer = GEditor ? Cast<UTransBuffer>(GEditor->Trans) : nullptr;
		return TransBuffer ? TransBuffer->GetQueueLength() : INDEX_NONE;
	}

	/** Starts a case from an empty undo queue so entry counts are exact. */
	inline void ResetUndo()
	{
		GEditor->ResetTransaction(FText::GetEmpty());
	}

	/** Counts the undo entries created since construction. */
	struct FUndoProbe
	{
		FUndoProbe()
			: Before(GetUndoQueueLength())
		{
		}

		int32 NewEntries() const
		{
			return GetUndoQueueLength() - Before;
		}

		int32 Before;
	};

	/**
	 * Creates a fresh, uniquely named widget blueprint in the sandbox. The root is left unset unless
	 * RootClass is given, so cases build the exact tree they need through AddNamed.
	 */
	inline UWidgetBlueprint* CreateBlueprint(
		const TCHAR* Prefix,
		TSubclassOf<UWidget> RootClass = nullptr,
		TSubclassOf<UUserWidget> ParentClass = UUserWidget::StaticClass())
	{
		const FString AssetName = FString::Printf(TEXT("WBP_%s_%d"), Prefix, NextAssetIndex()++);
		UPackage* Package = CreatePackage(*(TestMountPoint + AssetName));
		return UWidgetBlueprintEditorSubsystem::CreateWidgetBlueprint(
			Package, FName(*AssetName), BPTYPE_Normal, ParentClass, RootClass);
	}

	/** Builds the widget with a fixed name and adds it through the production AddWidget path. */
	inline UWidget* AddNamed(UWidgetBlueprint* Blueprint, TSubclassOf<UWidget> WidgetClass, const TCHAR* Name, UWidget* Parent)
	{
		if (!Blueprint || !Blueprint->WidgetTree)
		{
			return nullptr;
		}
		UWidget* Widget = Blueprint->WidgetTree->ConstructWidget<UWidget>(WidgetClass, FName(Name));
		FText Error;
		if (!UWidgetBlueprintEditorSubsystem::AddWidget(Blueprint, Widget, Parent, INDEX_NONE, Error))
		{
			return nullptr;
		}
		return Widget;
	}

	inline UWidget* AddToSlot(UWidgetBlueprint* Blueprint, UWidget* Host, FName SlotName, TSubclassOf<UWidget> WidgetClass, const TCHAR* Name)
	{
		if (!Blueprint || !Blueprint->WidgetTree)
		{
			return nullptr;
		}
		UWidget* Widget = Blueprint->WidgetTree->ConstructWidget<UWidget>(WidgetClass, FName(Name));
		UWidgetBlueprintEditorSubsystem::AddNewContentToNamedSlot(Blueprint, Cast<INamedSlotInterface>(Host), SlotName, Widget);
		return Widget;
	}

	/** Renders "Name(Child,Child,Slot=Content)": panel children in order, then named slot content. */
	inline FString Describe(UWidget* Widget)
	{
		if (!Widget)
		{
			return TEXT("<null>");
		}

		TArray<FString> Parts;
		if (UPanelWidget* Panel = Cast<UPanelWidget>(Widget))
		{
			for (int32 ChildIndex = 0; ChildIndex < Panel->GetChildrenCount(); ++ChildIndex)
			{
				Parts.Add(Describe(Panel->GetChildAt(ChildIndex)));
			}
		}
		if (INamedSlotInterface* NamedSlotHost = Cast<INamedSlotInterface>(Widget))
		{
			TArray<FName> SlotNames;
			NamedSlotHost->GetSlotNames(SlotNames);
			for (const FName& SlotName : SlotNames)
			{
				if (UWidget* Content = NamedSlotHost->GetContentForSlot(SlotName))
				{
					Parts.Add(FString::Printf(TEXT("%s=%s"), *SlotName.ToString(), *Describe(Content)));
				}
			}
		}

		FString Result = Widget->GetFName().ToString();
		if (!Parts.IsEmpty())
		{
			Result += TEXT("(") + FString::Join(Parts, TEXT(",")) + TEXT(")");
		}
		return Result;
	}

	inline FString DescribeTree(UWidgetBlueprint* Blueprint)
	{
		return (Blueprint && Blueprint->WidgetTree) ? Describe(Blueprint->WidgetTree->RootWidget) : FString(TEXT("<null>"));
	}

	inline UWidget* Find(UWidgetBlueprint* Blueprint, const TCHAR* Name)
	{
		return (Blueprint && Blueprint->WidgetTree) ? Blueprint->WidgetTree->FindWidget(FName(Name)) : nullptr;
	}

	inline UPanelWidget* FindPanel(UWidgetBlueprint* Blueprint, const TCHAR* Name)
	{
		return Cast<UPanelWidget>(Find(Blueprint, Name));
	}

	/** The subsystem under test. */
	inline UWidgetBlueprintEditorSubsystem* Utils()
	{
		return UWidgetBlueprintEditorSubsystem::Get();
	}

	/** The rename result as the pass/fail flag. */
	inline bool Rename(UWidgetBlueprint* Blueprint, UWidget* Widget, const FString& NewDisplayName)
	{
		return static_cast<bool>(Utils()->RenameWidget(Blueprint, Widget, NewDisplayName));
	}

	/** The wrappers WrapWidgets created, without their info records. */
	inline TArray<UWidget*> Wrap(UWidgetBlueprint* Blueprint, const TArray<UWidget*>& Widgets, TSubclassOf<UPanelWidget> WrapperClass)
	{
		TArray<UWidget*> Wrappers;
		for (const FUMGWidgetInfo& Info : Utils()->WrapWidgets(Blueprint, Widgets, WrapperClass))
		{
			Wrappers.Add(Info.Widget);
		}
		return Wrappers;
	}
}

namespace OpTest = UE::UMGEditor::Tests::EditorSubsystemPrivate;

// ============================================================================
// CreateWidgetBlueprint
// ============================================================================

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_CreateWidgetBlueprint,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.CreateWidgetBlueprint", UE::UMGEditor::Tests::Flags)
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_CreateWidgetBlueprint)

void FWidgetBlueprintEditorSubsystemSpec_CreateWidgetBlueprint::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	It("returns null for a null outer, a None name or a null parent class", [this]()
	{
		UPackage* Package = CreatePackage(*(UE::UMGEditor::Tests::TestMountPoint + TEXT("WBP_CreateRejected")));
		TestNull(TEXT("null outer"), UWidgetBlueprintEditorSubsystem::CreateWidgetBlueprint(nullptr, FName("X"), BPTYPE_Normal, UUserWidget::StaticClass()));
		TestNull(TEXT("None name"), UWidgetBlueprintEditorSubsystem::CreateWidgetBlueprint(Package, NAME_None, BPTYPE_Normal, UUserWidget::StaticClass()));
		TestNull(TEXT("null parent class"), UWidgetBlueprintEditorSubsystem::CreateWidgetBlueprint(Package, FName("X"), BPTYPE_Normal, TSubclassOf<UUserWidget>()));
	});

	It("creates a compiled blueprint with no root when no root class is given", [this]()
	{
		OpTest::ResetUndo();
		const OpTest::FUndoProbe Probe;
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("CreateNoRoot"));
		TestNotNull(TEXT("blueprint"), Blueprint);
		if (!Blueprint)
		{
			return;
		}
		TestTrue(TEXT("parent class"), Blueprint->ParentClass == UUserWidget::StaticClass());
		TestNotNull(TEXT("generated class"), Blueprint->GeneratedClass.Get());
		TestNotNull(TEXT("widget tree"), Blueprint->WidgetTree.Get());
		TestNull(TEXT("no root"), Blueprint->WidgetTree->RootWidget.Get());
		TestTrue(TEXT("is a WidgetBlueprint"), Blueprint->GetClass() == UWidgetBlueprint::StaticClass());
		TestEqual(TEXT("undo entries created by CreateWidgetBlueprint"), Probe.NewEntries(), 0);
	});

	It("creates the requested panel root", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("CreateRoot"), UVerticalBox::StaticClass());
		TestNotNull(TEXT("blueprint"), Blueprint);
		if (Blueprint)
		{
			TestTrue(TEXT("root is a vertical box"), Blueprint->WidgetTree->RootWidget && Blueprint->WidgetTree->RootWidget->GetClass() == UVerticalBox::StaticClass());
		}
	});

	It("ignores a root class that is not a panel", [this]()
	{
		// Pinned as-is: the root class is filtered through TSubclassOf<UPanelWidget>, so a text block leaves the root unset.
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("CreateNonPanelRoot"), UTextBlock::StaticClass());
		TestNotNull(TEXT("blueprint"), Blueprint);
		if (Blueprint)
		{
			TestNull(TEXT("no root"), Blueprint->WidgetTree->RootWidget.Get());
		}
	});

	It("honors a custom parent class", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("CreateParent"), nullptr, UUMGEditorTestWidgetWithBindings::StaticClass());
		TestNotNull(TEXT("blueprint"), Blueprint);
		if (Blueprint)
		{
			TestTrue(TEXT("parent class"), Blueprint->ParentClass == UUMGEditorTestWidgetWithBindings::StaticClass());
		}
	});

	It("still creates the blueprint when bRegisterAndCompile is false", [this]()
	{
		UPackage* Package = CreatePackage(*(UE::UMGEditor::Tests::TestMountPoint + TEXT("WBP_CreateNoCompile")));
		UWidgetBlueprint* Blueprint = UWidgetBlueprintEditorSubsystem::CreateWidgetBlueprint(
			Package, FName("WBP_CreateNoCompile"), BPTYPE_Normal, UUserWidget::StaticClass(), UCanvasPanel::StaticClass(), NAME_None, false);
		TestNotNull(TEXT("blueprint"), Blueprint);
		if (Blueprint)
		{
			TestTrue(TEXT("root is a canvas"), Blueprint->WidgetTree->RootWidget && Blueprint->WidgetTree->RootWidget->IsA<UCanvasPanel>());
		}
	});
}

// ============================================================================
// CreateNativeBaseClass
// ============================================================================

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_CreateNativeBaseClass,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.CreateNativeBaseClass", UE::UMGEditor::Tests::Flags)
	UUnrealEdOptions::FIsCPPAllowed SavedIsCPPAllowed;

	/** Calls CreateNativeBaseClass from script and returns the error it raised. */
	FString CallCreateNativeBaseClass(UWidgetBlueprint* Blueprint, const FString& ClassName, const FString& ModuleName)
	{
		UE::UMGEditor::Tests::FScriptCall Call(OpTest::Utils(), GET_FUNCTION_NAME_CHECKED(UWidgetBlueprintEditorSubsystem, CreateNativeBaseClass));
		Call.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		Call.Param<FString>(TEXT("ClassName")) = ClassName;
		Call.Param<FString>(TEXT("ModuleName")) = ModuleName;
		return Call.CallAndCaptureErrors();
	}

	/** The files of every class this spec tries to create; a refused call writes none. */
	TArray<FString> FindSpecSourceFiles() const
	{
		TArray<FString> Files;
		IFileManager::Get().FindFilesRecursive(Files, *FPaths::GameSourceDir(), TEXT("*NativeBaseSpec*"), true, false);
		return Files;
	}
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_CreateNativeBaseClass)

void FWidgetBlueprintEditorSubsystemSpec_CreateNativeBaseClass::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	// Hosts such as UEFN disallow C++, which would hide every other refusal.
	BeforeEach([this]()
	{
		UUnrealEdOptions* Options = GUnrealEd->GetUnrealEdOptions();
		SavedIsCPPAllowed = Options->OnIsCPPAllowed();
		Options->OnIsCPPAllowed().BindLambda([]() { return true; });
	});

	AfterEach([this]()
	{
		GUnrealEd->GetUnrealEdOptions()->OnIsCPPAllowed() = SavedIsCPPAllowed;
	});

	It("is a Python and AI tool, not a Blueprint function", [this]()
	{
		const UFunction* Function = UWidgetBlueprintEditorSubsystem::StaticClass()->FindFunctionByName(
			GET_FUNCTION_NAME_CHECKED(UWidgetBlueprintEditorSubsystem, CreateNativeBaseClass));
		if (TestNotNull(TEXT("CreateNativeBaseClass"), Function))
		{
			TestTrue(TEXT("PythonCallable"), Function->HasMetaData(TEXT("PythonCallable")));
			TestTrue(TEXT("AICallable"), Function->HasMetaData(TEXT("AICallable")));
			TestEqual(TEXT("access mode"), Function->GetMetaData(TEXT("AIAccessMode")), FString(TEXT("Execute")));
			TestFalse(TEXT("not BlueprintCallable"), Function->HasAnyFunctionFlags(FUNC_BlueprintCallable));
		}
	});

	It("raises before writing anything when the blueprint or the class request is invalid", [this]()
	{
		const TArray<FNativeClassModule> Modules = GEditor->GetEditorSubsystem<UNativeClassEditorSubsystem>()->GetNativeClassModules();
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("NativeBase"));
		UWidgetBlueprint* ChildBlueprint = OpTest::CreateBlueprint(TEXT("NativeBaseChild"), nullptr, Blueprint->GeneratedClass.Get());

		TestEqual(TEXT("a null blueprint"), CallCreateNativeBaseClass(nullptr, TEXT("NativeBaseSpecA"), TEXT("Any")),
			FString(TEXT("CreateNativeBaseClass: WidgetBlueprint is required.")));
		TestTrue(TEXT("a Blueprint parent"), CallCreateNativeBaseClass(ChildBlueprint, TEXT("NativeBaseSpecB"), TEXT("Any"))
			.Contains(TEXT("is a Blueprint class")));
		if (!Modules.IsEmpty())
		{
			TestTrue(TEXT("an unknown module"), CallCreateNativeBaseClass(Blueprint, TEXT("NativeBaseSpecC"), TEXT("NoSuchModule_NativeBaseSpec"))
				.StartsWith(TEXT("CreateNativeBaseClass: No project module is named 'NoSuchModule_NativeBaseSpec'")));
			TestTrue(TEXT("a name with a space"), CallCreateNativeBaseClass(Blueprint, TEXT("NativeBaseSpec D"), Modules[0].ModuleName)
				.StartsWith(TEXT("CreateNativeBaseClass: Invalid ClassName 'NativeBaseSpec D'")));
		}
		TestTrue(TEXT("the blueprint keeps its parent"), Blueprint->ParentClass == UUserWidget::StaticClass());
		TestTrue(TEXT("no file was written"), FindSpecSourceFiles().IsEmpty());
	});

	It("raises before writing anything when the blueprint is hidden or read-only", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("NativeBaseRestricted"));
		const FName PermissionOwner(TEXT("WidgetBlueprintEditorSubsystemSpec_CreateNativeBaseClass"));
		const FString FolderPath = FPackageName::GetLongPackagePath(Blueprint->GetPackage()->GetName());
		const FString Expected = FString::Printf(TEXT("CreateNativeBaseClass: %s is hidden or read-only in this editor."), *Blueprint->GetName());
		for (const bool bHidden : { true, false })
		{
			const TSharedRef<FPathPermissionList> Folders = bHidden
				? IAssetTools::Get().GetFolderPermissionList()
				: IAssetTools::Get().GetWritableFolderPermissionList();
			Folders->AddDenyListItem(PermissionOwner, FolderPath);
			const FString Error = CallCreateNativeBaseClass(Blueprint, TEXT("NativeBaseSpecE"), TEXT("Any"));
			Folders->UnregisterOwner(PermissionOwner);
			TestEqual(bHidden ? TEXT("a hidden blueprint") : TEXT("a read-only blueprint"), Error, Expected);
		}
		TestTrue(TEXT("the blueprint keeps its parent"), Blueprint->ParentClass == UUserWidget::StaticClass());
		TestTrue(TEXT("no file was written"), FindSpecSourceFiles().IsEmpty());
	});

	It("reparents the blueprint to an added class in one undo step", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("NativeBaseReparent"));
		OpTest::ResetUndo();
		const OpTest::FUndoProbe Probe;

		TValueOrError<UClass*, FString> NewParentClass = UWidgetBlueprintEditorSubsystem::ReparentToNativeClass(
			Blueprint, TEXT("UMGEditor"), TEXT("UMGEditorTestWidgetCountingPreConstruct"));
		TestTrue(TEXT("returns the class"),
			NewParentClass.HasValue() && NewParentClass.GetValue() == UUMGEditorTestWidgetCountingPreConstruct::StaticClass());
		TestTrue(TEXT("parent class"), Blueprint->ParentClass == UUMGEditorTestWidgetCountingPreConstruct::StaticClass());
		TestTrue(TEXT("compiled against the new parent"),
			Blueprint->GeneratedClass && Blueprint->GeneratedClass->IsChildOf(UUMGEditorTestWidgetCountingPreConstruct::StaticClass()));
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 1);

		TestTrue(TEXT("a second call keeps the parent"), UWidgetBlueprintEditorSubsystem::ReparentToNativeClass(
			Blueprint, TEXT("UMGEditor"), TEXT("UMGEditorTestWidgetCountingPreConstruct")).HasValue());
		TestEqual(TEXT("undo entries after a second call"), Probe.NewEntries(), 1);

		GEditor->UndoTransaction();
		TestTrue(TEXT("undo restores the parent"), Blueprint->ParentClass == UUserWidget::StaticClass());
		TestTrue(TEXT("compiles after the undo"), UBlueprintEditorLibrary::CompileBlueprint(Blueprint));
	});

	It("explains a class that is not loaded and leaves the blueprint unchanged", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("NativeBaseMissing"));
		OpTest::ResetUndo();
		const OpTest::FUndoProbe Probe;

		TValueOrError<UClass*, FString> NewParentClass = UWidgetBlueprintEditorSubsystem::ReparentToNativeClass(
			Blueprint, TEXT("UMGEditor"), TEXT("NativeBaseSpecMissing"));
		TestTrue(TEXT("explains the missing class"),
			NewParentClass.HasError() && NewParentClass.GetError().StartsWith(TEXT("NativeBaseSpecMissing is not loaded")));
		TestTrue(TEXT("the blueprint keeps its parent"), Blueprint->ParentClass == UUserWidget::StaticClass());
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 0);
	});

	It("refuses a null blueprint", [this]()
	{
		TValueOrError<UClass*, FString> NewParentClass = UWidgetBlueprintEditorSubsystem::ReparentToNativeClass(
			nullptr, TEXT("UMGEditor"), TEXT("UMGEditorTestWidgetCountingPreConstruct"));
		TestTrue(TEXT("explains the null blueprint"),
			NewParentClass.HasError() && NewParentClass.GetError() == TEXT("WidgetBlueprint is required."));
	});

	It("refuses a class that does not derive from the blueprint's current parent", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("NativeBaseParentChanged"), nullptr,
			UUMGEditorTestWidgetCountingPreConstruct::StaticClass());
		OpTest::ResetUndo();
		const OpTest::FUndoProbe Probe;

		TValueOrError<UClass*, FString> NewParentClass = UWidgetBlueprintEditorSubsystem::ReparentToNativeClass(
			Blueprint, TEXT("UMG"), TEXT("UserWidget"));
		TestTrue(TEXT("names the current parent"),
			NewParentClass.HasError() && NewParentClass.GetError().Contains(TEXT("the current parent of WBP_NativeBaseParentChanged")));
		TestTrue(TEXT("the blueprint keeps its parent"), Blueprint->ParentClass == UUMGEditorTestWidgetCountingPreConstruct::StaticClass());
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 0);
	});

	It("refuses to reparent while Blueprint execution is paused at a breakpoint", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("NativeBaseAtBreakpoint"));
		OpTest::ResetUndo();
		const OpTest::FUndoProbe Probe;
		{
			// The debugger sets this flag while a breakpoint holds the game thread in its nested Slate loop.
			TGuardValue<bool> PausedAtBreakpoint(GIntraFrameDebuggingGameThread, true);
			TValueOrError<UClass*, FString> NewParentClass = UWidgetBlueprintEditorSubsystem::ReparentToNativeClass(
				Blueprint, TEXT("UMGEditor"), TEXT("UMGEditorTestWidgetCountingPreConstruct"));
			TestTrue(TEXT("explains the breakpoint"), NewParentClass.HasError()
				&& NewParentClass.GetError() == TEXT("Not supported while Blueprint execution is paused at a breakpoint."));
		}
		TestTrue(TEXT("the blueprint keeps its parent"), Blueprint->ParentClass == UUserWidget::StaticClass());
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 0);

		TestTrue(TEXT("reparents once execution resumes"), UWidgetBlueprintEditorSubsystem::ReparentToNativeClass(
			Blueprint, TEXT("UMGEditor"), TEXT("UMGEditorTestWidgetCountingPreConstruct")).HasValue());
	});
}

// ============================================================================
// CanAddToParent
// ============================================================================

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_CanAddToParent,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.CanAddToParent", UE::UMGEditor::Tests::Flags)
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_CanAddToParent)

void FWidgetBlueprintEditorSubsystemSpec_CanAddToParent::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	It("accepts a null parent while the tree has no root", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("CanAddEmpty"));
		FText Error;
		TestTrue(TEXT("result"), UWidgetBlueprintEditorSubsystem::CanAddToParent(Blueprint, nullptr, Error));
		TestTrue(TEXT("error untouched"), Error.IsEmpty());
	});

	It("rejects a null parent once a root exists", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("CanAddRooted"));
		OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		FText Error;
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::CanAddToParent(Blueprint, nullptr, Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Parent widget is null. A valid parent widget is required because the widget blueprint already has a root widget."));
	});

	It("rejects a parent that is not a panel", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("CanAddLeaf"));
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		UWidget* Text = OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Leaf"), Root);
		FText Error;
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::CanAddToParent(Blueprint, Text, Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Widget can't have children."));
	});

	It("rejects a single-child panel that is already full", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("CanAddFull"));
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		UWidget* Border = OpTest::AddNamed(Blueprint, UBorder::StaticClass(), TEXT("Border"), Root);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Child"), Border);
		FText Error;
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::CanAddToParent(Blueprint, Border, Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Widget can't accept additional children."));
	});

	It("rejects a parent from another blueprint, even when a widget of the same name is in the tree", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("CanAddOwner"));
		OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		UWidgetBlueprint* Other = OpTest::CreateBlueprint(TEXT("CanAddOther"));
		UWidget* OtherRoot = OpTest::AddNamed(Other, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		FText Error;
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::CanAddToParent(Blueprint, OtherRoot, Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Parent widget is not in the widget blueprint's widget tree."));
	});

	It("accepts a panel with room and creates no undo entry", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("CanAddRoom"));
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		UWidget* EmptyBorder = OpTest::AddNamed(Blueprint, UBorder::StaticClass(), TEXT("EmptyBorder"), Root);
		OpTest::ResetUndo();
		const OpTest::FUndoProbe Probe;
		FText Error;
		TestTrue(TEXT("canvas"), UWidgetBlueprintEditorSubsystem::CanAddToParent(Blueprint, Root, Error));
		TestTrue(TEXT("empty border"), UWidgetBlueprintEditorSubsystem::CanAddToParent(Blueprint, EmptyBorder, Error));
		TestTrue(TEXT("error untouched"), Error.IsEmpty());
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 0);
	});
}

// ============================================================================
// AddWidget
// ============================================================================

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_AddWidget,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.AddWidget", UE::UMGEditor::Tests::Flags)
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_AddWidget)

void FWidgetBlueprintEditorSubsystemSpec_AddWidget::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	It("rejects a null blueprint", [this]()
	{
		FText Error;
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::AddWidget(nullptr, nullptr, nullptr, INDEX_NONE, Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Can't add widget without a valid WidgetBlueprint to add to."));
	});

	It("rejects a null widget", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AddNullWidget"));
		FText Error;
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::AddWidget(Blueprint, nullptr, nullptr, INDEX_NONE, Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("The widget instance to add is not valid."));
	});

	It("sets the root in one undo entry and undo clears it", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AddRoot"));
		UWidget* Root = Blueprint->WidgetTree->ConstructWidget<UWidget>(UCanvasPanel::StaticClass(), FName("Root"));
		OpTest::ResetUndo();
		const OpTest::FUndoProbe Probe;
		FText Error;
		TestTrue(TEXT("result"), UWidgetBlueprintEditorSubsystem::AddWidget(Blueprint, Root, nullptr, INDEX_NONE, Error));
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 1);
		TestTrue(TEXT("root set"), Blueprint->WidgetTree->RootWidget == Root);
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Root"));

		TestTrue(TEXT("undo"), GEditor->UndoTransaction());
		TestNull(TEXT("root cleared by undo"), Blueprint->WidgetTree->RootWidget.Get());
	});

	It("appends to a panel, inserts at an index, and undo removes the last add", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AddChild"));
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("A"), Root);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("B"), Root);
		UWidget* Inserted = Blueprint->WidgetTree->ConstructWidget<UWidget>(UImage::StaticClass(), FName("Inserted"));

		OpTest::ResetUndo();
		const OpTest::FUndoProbe Probe;
		FText Error;
		TestTrue(TEXT("insert result"), UWidgetBlueprintEditorSubsystem::AddWidget(Blueprint, Inserted, Root, 1, Error));
		TestEqual(TEXT("insert undo entries"), Probe.NewEntries(), 1);
		TestEqual(TEXT("after insert"), OpTest::DescribeTree(Blueprint), TEXT("Root(A,Inserted,B)"));
		// Built late on purpose: the compile after the first add trashes widgets that are not yet in the tree.
		UWidget* Appended = Blueprint->WidgetTree->ConstructWidget<UWidget>(UImage::StaticClass(), FName("Appended"));
		TestTrue(TEXT("append result"), UWidgetBlueprintEditorSubsystem::AddWidget(Blueprint, Appended, Root, INDEX_NONE, Error));
		TestEqual(TEXT("total undo entries"), Probe.NewEntries(), 2);
		TestEqual(TEXT("after append"), OpTest::DescribeTree(Blueprint), TEXT("Root(A,Inserted,B,Appended)"));
		TestTrue(TEXT("slot is a canvas slot"), Appended->Slot && Appended->Slot->IsA<UCanvasPanelSlot>());

		TestTrue(TEXT("undo"), GEditor->UndoTransaction());
		TestEqual(TEXT("after undo"), OpTest::DescribeTree(Blueprint), TEXT("Root(A,Inserted,B)"));
	});

	It("rejects a second root and discards the transient widget with no undo entry", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AddSecondRoot"));
		OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		UWidget* Extra = Blueprint->WidgetTree->ConstructWidget<UWidget>(UTextBlock::StaticClass(), FName("Extra"));
		OpTest::ResetUndo();
		const OpTest::FUndoProbe Probe;
		FText Error;
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::AddWidget(Blueprint, Extra, nullptr, INDEX_NONE, Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Parent widget is null. A valid parent widget is required because the widget blueprint already has a root widget."));
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Root"));
		TestTrue(TEXT("rejected widget moved to the transient package"), Extra->GetOutermost() == GetTransientPackage());
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 0);
	});

	It("rejects a non-panel parent and a full panel", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AddRejected"));
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		UWidget* Text = OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Leaf"), Root);
		UWidget* Border = OpTest::AddNamed(Blueprint, UBorder::StaticClass(), TEXT("Border"), Root);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Child"), Border);
		UWidget* ToLeaf = Blueprint->WidgetTree->ConstructWidget<UWidget>(UImage::StaticClass(), FName("ToLeaf"));
		UWidget* ToBorder = Blueprint->WidgetTree->ConstructWidget<UWidget>(UImage::StaticClass(), FName("ToBorder"));

		OpTest::ResetUndo();
		const OpTest::FUndoProbe Probe;
		FText Error;
		TestFalse(TEXT("leaf parent"), UWidgetBlueprintEditorSubsystem::AddWidget(Blueprint, ToLeaf, Text, INDEX_NONE, Error));
		TestEqual(TEXT("leaf error"), Error.ToString(), TEXT("Widget can't have children."));
		TestFalse(TEXT("full parent"), UWidgetBlueprintEditorSubsystem::AddWidget(Blueprint, ToBorder, Border, INDEX_NONE, Error));
		TestEqual(TEXT("full error"), Error.ToString(), TEXT("Widget can't accept additional children."));
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Root(Leaf,Border(Child))"));
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 0);
	});
}

// ============================================================================
// CreateWidgetFromAsset and CreateWidgetFromClass
// ============================================================================

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_CreateWidgetFromAsset,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.CreateWidgetFromAsset", UE::UMGEditor::Tests::Flags)
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_CreateWidgetFromAsset)

void FWidgetBlueprintEditorSubsystemSpec_CreateWidgetFromAsset::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	It("rejects a null blueprint", [this]()
	{
		FText Error;
		UWidget* Result = UWidgetBlueprintEditorSubsystem::CreateWidgetFromAsset(nullptr, FAssetData(), nullptr, Error);
		TestNull(TEXT("result"), Result);
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Widget blueprint is invalid. Can't construct a widget without a widget blueprint"));
	});

	It("rejects an asset class that is not a widget, blueprint or image", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AssetUnsupported"));
		const FAssetData ActorAsset(TEXT("/Script/Engine"), TEXT("/Script/Engine.Actor"), FTopLevelAssetPath(TEXT("/Script/CoreUObject"), TEXT("Class")));
		FText Error;
		UWidget* Result = UWidgetBlueprintEditorSubsystem::CreateWidgetFromAsset(Blueprint, ActorAsset, nullptr, Error);
		TestNull(TEXT("result"), Result);
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Can't construct a widget using the passed class because it is unsupported."));
	});

	It("creates a widget from a code class asset in the blueprint's tree", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AssetCodeClass"));
		const FAssetData TextAsset(TEXT("/Script/UMG"), TEXT("/Script/UMG.TextBlock"), FTopLevelAssetPath(TEXT("/Script/CoreUObject"), TEXT("Class")));
		FText Error;
		UWidget* Result = UWidgetBlueprintEditorSubsystem::CreateWidgetFromAsset(Blueprint, TextAsset, nullptr, Error);
		TestNotNull(TEXT("result"), Result);
		if (Result)
		{
			TestTrue(TEXT("class"), Result->GetClass() == UTextBlock::StaticClass());
			TestTrue(TEXT("outer is the blueprint's tree"), Result->GetOuter() == Blueprint->WidgetTree);
			TestNull(TEXT("not attached to the tree yet"), OpTest::Find(Blueprint, *Result->GetName()));
		}
		TestTrue(TEXT("error untouched"), Error.IsEmpty());
	});

	It("returns null without an error when a blueprint is dropped into itself", [this]()
	{
		// Pinned as-is: the self-reference check leaves the widget null and does not set OutErrorMessage.
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AssetSelf"));
		FText Error;
		UWidget* Result = UWidgetBlueprintEditorSubsystem::CreateWidgetFromAsset(Blueprint, FAssetData(Blueprint), nullptr, Error);
		TestNull(TEXT("result"), Result);
		TestTrue(TEXT("error untouched"), Error.IsEmpty());
	});

	It("creates a user widget from another widget blueprint asset", [this]()
	{
		UWidgetBlueprint* Host = OpTest::CreateBlueprint(TEXT("AssetHost"));
		UWidgetBlueprint* Other = OpTest::CreateBlueprint(TEXT("AssetOther"), UCanvasPanel::StaticClass());
		FText Error;
		UWidget* Result = UWidgetBlueprintEditorSubsystem::CreateWidgetFromAsset(Host, FAssetData(Other), nullptr, Error);
		TestNotNull(TEXT("result"), Result);
		if (Result)
		{
			TestTrue(TEXT("is a user widget of the other blueprint's class"), Result->GetClass() == Other->GeneratedClass.Get());
			TestTrue(TEXT("outer is the host's tree"), Result->GetOuter() == Host->WidgetTree);
		}
	});

	It("builds into an explicitly supplied widget tree", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AssetExplicitTree"));
		UWidgetBlueprint* TreeOwner = OpTest::CreateBlueprint(TEXT("AssetTreeOwner"));
		const FAssetData TextAsset(TEXT("/Script/UMG"), TEXT("/Script/UMG.TextBlock"), FTopLevelAssetPath(TEXT("/Script/CoreUObject"), TEXT("Class")));
		FText Error;
		UWidget* Result = UWidgetBlueprintEditorSubsystem::CreateWidgetFromAsset(Blueprint, TextAsset, TreeOwner->WidgetTree, Error);
		TestNotNull(TEXT("result"), Result);
		if (Result)
		{
			TestTrue(TEXT("outer is the supplied tree"), Result->GetOuter() == TreeOwner->WidgetTree);
		}
	});

	// CreateWidgetFromAsset with a class path that cannot be resolved is not covered: that branch calls ensure(false),
	// which fails the automation test.
}

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_CreateWidgetFromClass,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.CreateWidgetFromClass", UE::UMGEditor::Tests::Flags)
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_CreateWidgetFromClass)

void FWidgetBlueprintEditorSubsystemSpec_CreateWidgetFromClass::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	It("rejects a null blueprint, a null class and an abstract class", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("FromClassRejects"));
		FText Error;
		TestNull(TEXT("null blueprint"), UWidgetBlueprintEditorSubsystem::CreateWidgetFromClass(nullptr, UTextBlock::StaticClass(), false, Error));
		TestEqual(TEXT("null blueprint error"), Error.ToString(), TEXT("Widget blueprint is invalid. Can't construct a widget without a widget blueprint"));
		TestNull(TEXT("null class"), UWidgetBlueprintEditorSubsystem::CreateWidgetFromClass(Blueprint, TSubclassOf<UWidget>(), false, Error));
		TestEqual(TEXT("null class error"), Error.ToString(), TEXT("Widget class is invalid. Can't construct a widget without a class"));
		TestNull(TEXT("abstract class"), UWidgetBlueprintEditorSubsystem::CreateWidgetFromClass(Blueprint, UPanelWidget::StaticClass(), false, Error));
		TestEqual(TEXT("abstract error"), Error.ToString(), TEXT("Can't construct a widget from an abstract or deprecated class."));
	});

	It("rejects a user widget of the blueprint's own class", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("FromClassCircular"));
		FText Error;
		UWidget* Result = UWidgetBlueprintEditorSubsystem::CreateWidgetFromClass(Blueprint, Blueprint->GeneratedClass.Get(), false, Error);
		TestNull(TEXT("result"), Result);
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Circular dependency detected. Can't construct a widget in the widget blueprint"));
	});

	It("constructs an unattached widget in the blueprint's tree", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("FromClassHappy"));
		FText Error;
		UWidget* Result = UWidgetBlueprintEditorSubsystem::CreateWidgetFromClass(Blueprint, UTextBlock::StaticClass(), true, Error);
		TestNotNull(TEXT("result"), Result);
		if (Result)
		{
			TestTrue(TEXT("outer is the tree"), Result->GetOuter() == Blueprint->WidgetTree);
			TestNull(TEXT("not in the tree yet"), Blueprint->WidgetTree->RootWidget.Get());
		}
		TestTrue(TEXT("error untouched"), Error.IsEmpty());
	});
}

// ============================================================================
// GetPaletteFavorites, AddPaletteFavorite and RemovePaletteFavorite
// ============================================================================

namespace UE::UMGEditor::Tests::PaletteFavoritesPrivate
{
	/** Names no Palette entry uses, so the tests never touch a favorite the user set. */
	const FString FirstName = TEXT("UMGEditorTest Favorite A");
	const FString SecondName = TEXT("UMGEditorTest Favorite B");

	inline UWidgetPaletteFavorites* GetFavorites()
	{
		return GetDefault<UWidgetDesignerSettings>()->Favorites;
	}

	/** Removes the test names, so a failed case does not leave them in the user's settings. */
	inline void RemoveTestNames()
	{
		for (const FString& Name : { FirstName, SecondName })
		{
			if (GetFavorites()->GetFavorites().Contains(Name))
			{
				GetFavorites()->Remove(Name);
			}
		}
	}
}

namespace FavoritesTest = UE::UMGEditor::Tests::PaletteFavoritesPrivate;

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_PaletteFavorites,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.PaletteFavorites", UE::UMGEditor::Tests::Flags)
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_PaletteFavorites)

void FWidgetBlueprintEditorSubsystemSpec_PaletteFavorites::Define()
{
	BeforeEach([this]()
	{
		FavoritesTest::RemoveTestNames();
	});

	AfterEach([this]()
	{
		FavoritesTest::RemoveTestNames();
	});

	It("Adds and removes favorites, keeping the user's other favorites, and notifies open palettes", [this]()
	{
		UWidgetBlueprintEditorSubsystem* Subsystem = UWidgetBlueprintEditorSubsystem::Get();
		const TArray<FString> UserFavorites = Subsystem->GetPaletteFavorites();

		int32 UpdateCount = 0;
		const FDelegateHandle Handle = FavoritesTest::GetFavorites()->OnFavoritesUpdated.AddLambda([&UpdateCount]()
		{
			++UpdateCount;
		});
		ON_SCOPE_EXIT
		{
			FavoritesTest::GetFavorites()->OnFavoritesUpdated.Remove(Handle);
		};

		Subsystem->AddPaletteFavorite(FavoritesTest::FirstName);
		Subsystem->AddPaletteFavorite(FavoritesTest::SecondName);
		TestTrue(TEXT("First added"), Subsystem->GetPaletteFavorites().Contains(FavoritesTest::FirstName));
		TestTrue(TEXT("Second added"), Subsystem->GetPaletteFavorites().Contains(FavoritesTest::SecondName));
		TestEqual(TEXT("Notified per add"), UpdateCount, 2);

		Subsystem->RemovePaletteFavorite(FavoritesTest::FirstName);
		TestFalse(TEXT("First removed"), Subsystem->GetPaletteFavorites().Contains(FavoritesTest::FirstName));
		TestTrue(TEXT("Second kept"), Subsystem->GetPaletteFavorites().Contains(FavoritesTest::SecondName));
		TestEqual(TEXT("Notified on remove"), UpdateCount, 3);

		Subsystem->RemovePaletteFavorite(FavoritesTest::SecondName);
		TestEqual(TEXT("User favorites unchanged"), Subsystem->GetPaletteFavorites(), UserFavorites);
	});

	It("Lists a name once when it is added twice", [this]()
	{
		UWidgetBlueprintEditorSubsystem* Subsystem = UWidgetBlueprintEditorSubsystem::Get();
		Subsystem->AddPaletteFavorite(FavoritesTest::FirstName);
		Subsystem->AddPaletteFavorite(FavoritesTest::FirstName);

		const TArray<FString> Favorites = Subsystem->GetPaletteFavorites();
		TestEqual(TEXT("Occurrences"), Favorites.FilterByPredicate([](const FString& Name) { return Name == FavoritesTest::FirstName; }).Num(), 1);
	});

	It("Raises no script error on a valid call", [this]()
	{
		UE::UMGEditor::Tests::FScriptCall Add(UWidgetBlueprintEditorSubsystem::Get(), TEXT("AddPaletteFavorite"));
		Add.Param<FString>(TEXT("EntryName")) = FavoritesTest::FirstName;
		TestEqual(TEXT("AddPaletteFavorite errors"), Add.CallAndCaptureErrors(), FString());

		UE::UMGEditor::Tests::FScriptCall Get(UWidgetBlueprintEditorSubsystem::Get(), TEXT("GetPaletteFavorites"));
		TestEqual(TEXT("GetPaletteFavorites errors"), Get.CallAndCaptureErrors(), FString());
		TestTrue(TEXT("GetPaletteFavorites result"), Get.Param<TArray<FString>>(TEXT("ReturnValue")).Contains(FavoritesTest::FirstName));

		UE::UMGEditor::Tests::FScriptCall Remove(UWidgetBlueprintEditorSubsystem::Get(), TEXT("RemovePaletteFavorite"));
		Remove.Param<FString>(TEXT("EntryName")) = FavoritesTest::FirstName;
		TestEqual(TEXT("RemovePaletteFavorite errors"), Remove.CallAndCaptureErrors(), FString());
	});

	It("Raises a script error and changes nothing for an empty or whitespace name", [this]()
	{
		const TArray<FString> Before = UWidgetBlueprintEditorSubsystem::Get()->GetPaletteFavorites();

		for (const TCHAR* EmptyName : { TEXT(""), TEXT("  ") })
		{
			UE::UMGEditor::Tests::FScriptCall Add(UWidgetBlueprintEditorSubsystem::Get(), TEXT("AddPaletteFavorite"));
			Add.Param<FString>(TEXT("EntryName")) = EmptyName;
			TestEqual(FString::Printf(TEXT("'%s'"), EmptyName), Add.CallAndCaptureErrors(), FString(TEXT("AddPaletteFavorite: EntryName is required.")));
		}

		TestEqual(TEXT("Favorites unchanged"), UWidgetBlueprintEditorSubsystem::Get()->GetPaletteFavorites(), Before);
	});

	It("Raises a script error for a name that is not a favorite", [this]()
	{
		UE::UMGEditor::Tests::FScriptCall Remove(UWidgetBlueprintEditorSubsystem::Get(), TEXT("RemovePaletteFavorite"));
		Remove.Param<FString>(TEXT("EntryName")) = FavoritesTest::FirstName;
		TestEqual(TEXT("Error"), Remove.CallAndCaptureErrors(),
			FString::Printf(TEXT("RemovePaletteFavorite: '%s' is not a Palette favorite."), *FavoritesTest::FirstName));
	});
}

// ============================================================================
// IsParentChildCycleFree
// ============================================================================

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_IsParentChildCycleFree,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.IsParentChildCycleFree", UE::UMGEditor::Tests::Flags)
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_IsParentChildCycleFree)

void FWidgetBlueprintEditorSubsystemSpec_IsParentChildCycleFree::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	It("reports cycles only when the parent is the child or one of its descendants", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("Cycle"));
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		UWidget* Branch = OpTest::AddNamed(Blueprint, UVerticalBox::StaticClass(), TEXT("Branch"), Root);
		UWidget* Leaf = OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Leaf"), Branch);
		UWidget* Sibling = OpTest::AddNamed(Blueprint, UVerticalBox::StaticClass(), TEXT("Sibling"), Root);

		TestTrue(TEXT("null blueprint"), UWidgetBlueprintEditorSubsystem::IsParentChildCycleFree(nullptr, Branch, Leaf));
		TestTrue(TEXT("null child"), UWidgetBlueprintEditorSubsystem::IsParentChildCycleFree(Blueprint, nullptr, Leaf));
		TestTrue(TEXT("null parent"), UWidgetBlueprintEditorSubsystem::IsParentChildCycleFree(Blueprint, Branch, nullptr));
		TestFalse(TEXT("widget as its own parent"), UWidgetBlueprintEditorSubsystem::IsParentChildCycleFree(Blueprint, Branch, Branch));
		TestFalse(TEXT("descendant as parent"), UWidgetBlueprintEditorSubsystem::IsParentChildCycleFree(Blueprint, Root, Leaf));
		TestTrue(TEXT("ancestor as parent"), UWidgetBlueprintEditorSubsystem::IsParentChildCycleFree(Blueprint, Leaf, Root));
		TestTrue(TEXT("unrelated branch"), UWidgetBlueprintEditorSubsystem::IsParentChildCycleFree(Blueprint, Branch, Sibling));
	});
}

// ============================================================================
// MoveWidget
// ============================================================================

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_MoveWidget,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.MoveWidget", UE::UMGEditor::Tests::Flags)
	UWidgetBlueprint* Blueprint = nullptr;
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_MoveWidget)

void FWidgetBlueprintEditorSubsystemSpec_MoveWidget::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	// Root(Canvas)( P1(Vertical)(A,B,C), P2(Horizontal), Full(Border)(Inner) )
	BeforeEach([this]()
	{
		Blueprint = OpTest::CreateBlueprint(TEXT("Move"));
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		UWidget* P1 = OpTest::AddNamed(Blueprint, UVerticalBox::StaticClass(), TEXT("P1"), Root);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("A"), P1);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("B"), P1);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("C"), P1);
		OpTest::AddNamed(Blueprint, UHorizontalBox::StaticClass(), TEXT("P2"), Root);
		UWidget* Full = OpTest::AddNamed(Blueprint, UBorder::StaticClass(), TEXT("Full"), Root);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Inner"), Full);
		OpTest::ResetUndo();
	});

	AfterEach([this]()
	{
		Blueprint = nullptr;
	});

	It("rejects null arguments", [this]()
	{
		FText Error;
		TestFalse(TEXT("null blueprint"), UWidgetBlueprintEditorSubsystem::MoveWidget(nullptr, OpTest::Find(Blueprint, TEXT("A")), OpTest::FindPanel(Blueprint, TEXT("P2")), INDEX_NONE, Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("A valid widget instance, parent instance, and widget blueprint is required to move a widget."));
		Error = FText::GetEmpty();
		TestFalse(TEXT("null widget"), UWidgetBlueprintEditorSubsystem::MoveWidget(Blueprint, nullptr, OpTest::FindPanel(Blueprint, TEXT("P2")), INDEX_NONE, Error));
		TestFalse(TEXT("error set"), Error.IsEmpty());
		Error = FText::GetEmpty();
		TestFalse(TEXT("null parent"), UWidgetBlueprintEditorSubsystem::MoveWidget(Blueprint, OpTest::Find(Blueprint, TEXT("A")), nullptr, INDEX_NONE, Error));
		TestFalse(TEXT("error set"), Error.IsEmpty());
	});

	It("rejects a parent that cannot take more children", [this]()
	{
		FText Error;
		const OpTest::FUndoProbe Probe;
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::MoveWidget(Blueprint, OpTest::Find(Blueprint, TEXT("A")), OpTest::FindPanel(Blueprint, TEXT("Full")), INDEX_NONE, Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Widget can't accept additional children."));
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Root(P1(A,B,C),P2,Full(Inner))"));
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 0);
	});

	It("rejects making a widget a child of its own descendant", [this]()
	{
		FText Error;
		UWidget* Nested = OpTest::AddNamed(Blueprint, UVerticalBox::StaticClass(), TEXT("Nested"), OpTest::FindPanel(Blueprint, TEXT("P1")));
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::MoveWidget(Blueprint, OpTest::Find(Blueprint, TEXT("P1")), Cast<UPanelWidget>(Nested), INDEX_NONE, Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Can't make widget a child of its children."));
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Root(P1(A,B,C,Nested),P2,Full(Inner))"));
	});

	It("rejects a widget and parent from another blueprint without modifying either blueprint", [this]()
	{
		UWidgetBlueprint* Other = OpTest::CreateBlueprint(TEXT("MoveOther"));
		UWidget* OtherRoot = OpTest::AddNamed(Other, UOverlay::StaticClass(), TEXT("OtherRoot"), nullptr);
		UWidget* OtherPanel = OpTest::AddNamed(Other, UVerticalBox::StaticClass(), TEXT("OtherPanel"), OtherRoot);
		UWidget* OtherLeaf = OpTest::AddNamed(Other, UTextBlock::StaticClass(), TEXT("OtherLeaf"), OtherRoot);
		Blueprint->GetPackage()->SetDirtyFlag(false);
		Other->GetPackage()->SetDirtyFlag(false);

		FText Error;
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::MoveWidget(Blueprint, OtherLeaf, Cast<UPanelWidget>(OtherPanel), INDEX_NONE, Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Widget is not in the widget blueprint's widget tree. Widgets can only move within one widget blueprint."));
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Root(P1(A,B,C),P2,Full(Inner))"));
		TestEqual(TEXT("other tree"), OpTest::DescribeTree(Other), TEXT("OtherRoot(OtherPanel,OtherLeaf)"));
		TestTrue(TEXT("leaf stays outered to the other tree"), OtherLeaf->GetOuter() == Other->WidgetTree);
		TestFalse(TEXT("blueprint package dirty"), Blueprint->GetPackage()->IsDirty());
		TestFalse(TEXT("other package dirty"), Other->GetPackage()->IsDirty());
	});

	It("rejects a widget from another blueprint without modifying either blueprint", [this]()
	{
		UWidgetBlueprint* Other = OpTest::CreateBlueprint(TEXT("MoveSource"));
		UWidget* OtherRoot = OpTest::AddNamed(Other, UOverlay::StaticClass(), TEXT("OtherRoot"), nullptr);
		UWidget* Guest = OpTest::AddNamed(Other, UTextBlock::StaticClass(), TEXT("Guest"), OtherRoot);
		Blueprint->GetPackage()->SetDirtyFlag(false);
		Other->GetPackage()->SetDirtyFlag(false);

		FText Error;
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::MoveWidget(Blueprint, Guest, OpTest::FindPanel(Blueprint, TEXT("P2")), INDEX_NONE, Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Widget is not in the widget blueprint's widget tree. Widgets can only move within one widget blueprint."));
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Root(P1(A,B,C),P2,Full(Inner))"));
		TestEqual(TEXT("other tree"), OpTest::DescribeTree(Other), TEXT("OtherRoot(Guest)"));
		TestTrue(TEXT("guest stays outered to the other tree"), Guest->GetOuter() == Other->WidgetTree);
		TestFalse(TEXT("blueprint package dirty"), Blueprint->GetPackage()->IsDirty());
		TestFalse(TEXT("other package dirty"), Other->GetPackage()->IsDirty());
	});

	It("rejects a parent from another blueprint", [this]()
	{
		UWidgetBlueprint* Other = OpTest::CreateBlueprint(TEXT("MoveTarget"));
		UWidget* OtherRoot = OpTest::AddNamed(Other, UOverlay::StaticClass(), TEXT("OtherRoot"), nullptr);

		FText Error;
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::MoveWidget(Blueprint, OpTest::Find(Blueprint, TEXT("A")), Cast<UPanelWidget>(OtherRoot), INDEX_NONE, Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Parent widget is not in the widget blueprint's widget tree."));
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Root(P1(A,B,C),P2,Full(Inner))"));
		TestEqual(TEXT("other tree"), OpTest::DescribeTree(Other), TEXT("OtherRoot"));
	});

	It("rejects a widget that is not in the blueprint's widget tree", [this]()
	{
		UWidget* Orphan = Blueprint->WidgetTree->ConstructWidget<UWidget>(UTextBlock::StaticClass(), FName("Orphan"));
		UTextBlock* Loose = NewObject<UTextBlock>(GetTransientPackage());

		FText Error;
		TestFalse(TEXT("orphan in the tree's outer"), UWidgetBlueprintEditorSubsystem::MoveWidget(Blueprint, Orphan, OpTest::FindPanel(Blueprint, TEXT("P2")), INDEX_NONE, Error));
		TestEqual(TEXT("orphan error"), Error.ToString(), TEXT("Widget is not in the widget blueprint's widget tree. Widgets can only move within one widget blueprint."));
		Error = FText::GetEmpty();
		TestFalse(TEXT("widget outside any blueprint"), UWidgetBlueprintEditorSubsystem::MoveWidget(Blueprint, Loose, OpTest::FindPanel(Blueprint, TEXT("P2")), INDEX_NONE, Error));
		TestEqual(TEXT("loose error"), Error.ToString(), TEXT("Widget is not in the widget blueprint's widget tree. Widgets can only move within one widget blueprint."));
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Root(P1(A,B,C),P2,Full(Inner))"));
	});

	It("re-parents with the new slot type and relies on the caller for undo", [this]()
	{
		FText Error;
		const OpTest::FUndoProbe Probe;
		UWidget* A = OpTest::Find(Blueprint, TEXT("A"));
		TestTrue(TEXT("result"), UWidgetBlueprintEditorSubsystem::MoveWidget(Blueprint, A, OpTest::FindPanel(Blueprint, TEXT("P2")), INDEX_NONE, Error));
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Root(P1(B,C),P2(A),Full(Inner))"));
		TestTrue(TEXT("slot type"), A->Slot && A->Slot->IsA<UHorizontalBoxSlot>());
		TestEqual(TEXT("undo entries opened by MoveWidget itself"), Probe.NewEntries(), 0);
	});

	It("inserts at an index in a different parent", [this]()
	{
		FText Error;
		UWidgetBlueprintEditorSubsystem::MoveWidget(Blueprint, OpTest::Find(Blueprint, TEXT("A")), OpTest::FindPanel(Blueprint, TEXT("P2")), INDEX_NONE, Error);
		TestTrue(TEXT("result"), UWidgetBlueprintEditorSubsystem::MoveWidget(Blueprint, OpTest::Find(Blueprint, TEXT("C")), OpTest::FindPanel(Blueprint, TEXT("P2")), 0, Error));
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Root(P1(B),P2(C,A),Full(Inner))"));
	});

	It("compensates the index when reordering inside the same parent", [this]()
	{
		FText Error;
		TestTrue(TEXT("move A after B"), UWidgetBlueprintEditorSubsystem::MoveWidget(Blueprint, OpTest::Find(Blueprint, TEXT("A")), OpTest::FindPanel(Blueprint, TEXT("P1")), 2, Error));
		TestEqual(TEXT("after first move"), OpTest::DescribeTree(Blueprint), TEXT("Root(P1(B,A,C),P2,Full(Inner))"));
		TestTrue(TEXT("move C to the front"), UWidgetBlueprintEditorSubsystem::MoveWidget(Blueprint, OpTest::Find(Blueprint, TEXT("C")), OpTest::FindPanel(Blueprint, TEXT("P1")), 0, Error));
		TestEqual(TEXT("after second move"), OpTest::DescribeTree(Blueprint), TEXT("Root(P1(C,B,A),P2,Full(Inner))"));
	});

	It("removes content from a named slot when moving it into a panel", [this]()
	{
		FText Error;
		UWidget* Area = OpTest::AddNamed(Blueprint, UExpandableArea::StaticClass(), TEXT("Area"), OpTest::FindPanel(Blueprint, TEXT("P2")));
		OpTest::AddToSlot(Blueprint, Area, FName("Header"), UTextBlock::StaticClass(), TEXT("HeaderText"));
		TestTrue(TEXT("result"), UWidgetBlueprintEditorSubsystem::MoveWidget(Blueprint, OpTest::Find(Blueprint, TEXT("HeaderText")), OpTest::FindPanel(Blueprint, TEXT("P1")), INDEX_NONE, Error));
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Root(P1(A,B,C,HeaderText),P2(Area),Full(Inner))"));
	});

	It("keeps the alignment when moving from a slot class that names it differently", [this]()
	{
		UWidget* SafeZone = OpTest::AddNamed(Blueprint, USafeZone::StaticClass(), TEXT("SafeZone"), OpTest::FindPanel(Blueprint, TEXT("P2")));
		OpTest::AddNamed(Blueprint, UOverlay::StaticClass(), TEXT("Overlay"), OpTest::FindPanel(Blueprint, TEXT("P2")));
		UWidget* Child = OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Child"), SafeZone);
		USafeZoneSlot* SafeZoneSlot = CastChecked<USafeZoneSlot>(Child->Slot);
		SafeZoneSlot->SetHorizontalAlignment(HAlign_Right);
		SafeZoneSlot->SetVerticalAlignment(VAlign_Center);

		FText Error;
		TestTrue(TEXT("result"), UWidgetBlueprintEditorSubsystem::MoveWidget(Blueprint, Child, OpTest::FindPanel(Blueprint, TEXT("Overlay")), INDEX_NONE, Error));
		const UOverlaySlot* OverlaySlot = Cast<UOverlaySlot>(Child->Slot);
		if (TestNotNull(TEXT("overlay slot"), OverlaySlot))
		{
			TestTrue(TEXT("horizontal alignment"), OverlaySlot->GetHorizontalAlignment() == HAlign_Right);
			TestTrue(TEXT("vertical alignment"), OverlaySlot->GetVerticalAlignment() == VAlign_Center);
		}
	});
}

// ============================================================================
// CopyWidgets, PasteWidgets and DuplicateWidgets
// ============================================================================

namespace UE::UMGEditor::Tests::ClipboardPrivate
{
	/** The widget editor open on Blueprint, or null. */
	inline TSharedPtr<FWidgetBlueprintEditor> FindOpenEditor(UWidgetBlueprint* Blueprint)
	{
		IAssetEditorInstance* Editor = Blueprint ? GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->FindEditorForAsset(Blueprint, false) : nullptr;
		if (!Editor)
		{
			return nullptr;
		}
		return StaticCastSharedRef<FWidgetBlueprintEditor>(static_cast<FWidgetBlueprintEditor*>(Editor)->AsShared());
	}

	/** Opens the blueprint in the widget editor and runs OnReady once its preview exists, or after a timeout. */
	inline void OpenAndWaitForPreview(UWidgetBlueprint* Blueprint, TFunction<void()> OnReady)
	{
		GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->OpenEditorForAsset(Blueprint);
		const double Deadline = FPlatformTime::Seconds() + 15.0;
		TWeakObjectPtr<UWidgetBlueprint> WeakBlueprint = Blueprint;
		FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([WeakBlueprint, Deadline, OnReady = MoveTemp(OnReady)](float)
		{
			const TSharedPtr<FWidgetBlueprintEditor> Editor = FindOpenEditor(WeakBlueprint.Get());
			if ((Editor && Editor->GetPreview()) || FPlatformTime::Seconds() > Deadline)
			{
				OnReady();
				return false;
			}
			return true;
		}));
	}

	inline void CloseEditor(UWidgetBlueprint* Blueprint)
	{
		GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->CloseAllEditorsForAsset(Blueprint);
	}

	/** The number of widgets below Widget at any depth. */
	inline int32 CountDescendants(UWidget* Widget)
	{
		TArray<UWidget*> Descendants;
		UWidgetTree::GetChildWidgets(Widget, Descendants);
		return Descendants.Num();
	}

	/** Refuses pastes into widgets named RejectsPaste, like an extension that manages a panel's children. */
	class FRejectPasteClipboardExtension : public IClipboardExtension
	{
	public:
		virtual void AppendToClipboard(const UWidget* Widget, const FExportArgs& ExportArgs) override
		{
		}

		virtual bool CanAppendToClipboard(const UWidget* Widget) const override
		{
			return false;
		}

		virtual void ProcessImportedText(const UWidgetBlueprint* WidgetBlueprint, const FString& TextToImport, UPackage*& TempPackage) override
		{
		}

		virtual bool CanImportFromClipboard(const UWidget* Widget) const override
		{
			return false;
		}

		virtual void ImportDataToWidget(const UWidget* Widget, FName OldWidgetName) override
		{
		}

		virtual bool CanWidgetAcceptPaste(const UWidget* Widget) const override
		{
			return Widget->GetFName() != FName("RejectsPaste");
		}
	};
}

namespace ClipboardTest = UE::UMGEditor::Tests::ClipboardPrivate;

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_Clipboard,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.Clipboard", UE::UMGEditor::Tests::Flags)
	FString SavedClipboard;
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_Clipboard)

void FWidgetBlueprintEditorSubsystemSpec_Clipboard::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	BeforeEach([this]()
	{
		FPlatformApplicationMisc::ClipboardPaste(SavedClipboard);
	});

	AfterEach([this]()
	{
		FPlatformApplicationMisc::ClipboardCopy(*SavedClipboard);
	});

	LatentIt("Copies widgets with their children and pastes them into another blueprint", [this](const FDoneDelegate& Done)
	{
		UWidgetBlueprint* Source = OpTest::CreateBlueprint(TEXT("ClipSource"), UVerticalBox::StaticClass());
		UWidgetBlueprint* Target = OpTest::CreateBlueprint(TEXT("ClipTarget"), UVerticalBox::StaticClass());
		if (!TestNotNull(TEXT("Source"), Source) || !TestNotNull(TEXT("Target"), Target))
		{
			Done.Execute();
			return;
		}

		UWidget* Frame = OpTest::AddNamed(Source, UBorder::StaticClass(), TEXT("Frame"), Source->WidgetTree->RootWidget);
		UWidget* Label = OpTest::AddNamed(Source, UTextBlock::StaticClass(), TEXT("Label"), Frame);
		if (!TestTrue(TEXT("Source tree built"), Frame && Label))
		{
			Done.Execute();
			return;
		}

		// The child is copied with its parent, so listing both must not paste it twice.
		TestTrue(TEXT("Copy"), UWidgetBlueprintEditorSubsystem::Get()->CopyWidgets(Source, { Frame, Label }));

		ClipboardTest::OpenAndWaitForPreview(Target, [this, Target, Done]()
		{
			UWidget* TargetRoot = Target->WidgetTree->RootWidget;
			const TArray<UWidget*> Pasted = UWidgetBlueprintEditorSubsystem::Get()->PasteWidgets(Target, TargetRoot);
			TestEqual(TEXT("One pasted root"), Pasted.Num(), 1);
			TestEqual(TEXT("Target tree"), OpTest::Describe(TargetRoot), FString::Printf(TEXT("%s(Frame(Label))"), *TargetRoot->GetName()));

			ClipboardTest::CloseEditor(Target);
			Done.Execute();
		});
	});

	LatentIt("Duplicates widgets with their children after the first widget", [this](const FDoneDelegate& Done)
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("ClipDuplicate"), UVerticalBox::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			Done.Execute();
			return;
		}

		UWidget* Root = Blueprint->WidgetTree->RootWidget;
		UWidget* Btn = OpTest::AddNamed(Blueprint, UButton::StaticClass(), TEXT("Btn"), Root);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Caption"), Btn);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Footer"), Root);

		ClipboardTest::OpenAndWaitForPreview(Blueprint, [this, Blueprint, Btn, Done]()
		{
			UPanelWidget* Root = Cast<UPanelWidget>(Blueprint->WidgetTree->RootWidget);
			const TArray<UWidget*> Duplicated = UWidgetBlueprintEditorSubsystem::Get()->DuplicateWidgets(Blueprint, { Btn });
			if (TestEqual(TEXT("One duplicated root"), Duplicated.Num(), 1))
			{
				TestTrue(TEXT("Copy is a button"), Duplicated[0]->IsA<UButton>());
				TestNotEqual(TEXT("Copy has a unique name"), Duplicated[0]->GetFName(), Btn->GetFName());
				TestEqual(TEXT("Copy right after the source"), Root->GetChildIndex(Duplicated[0]), Root->GetChildIndex(Btn) + 1);
				TestEqual(TEXT("Copy has the child"), ClipboardTest::CountDescendants(Duplicated[0]), 1);
			}

			ClipboardTest::CloseEditor(Blueprint);
			Done.Execute();
		});
	});

	LatentIt("Copies, pastes and duplicates widgets through the editor commands", [this](const FDoneDelegate& Done)
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("ClipEditorCommands"), UVerticalBox::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			Done.Execute();
			return;
		}

		UPanelWidget* Root = Cast<UPanelWidget>(Blueprint->WidgetTree->RootWidget);
		UWidget* Btn = OpTest::AddNamed(Blueprint, UButton::StaticClass(), TEXT("Btn"), Root);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Caption"), Btn);

		ClipboardTest::OpenAndWaitForPreview(Blueprint, [this, Blueprint, Root, Btn, Done]()
		{
			const TSharedPtr<FWidgetBlueprintEditor> Editor = ClipboardTest::FindOpenEditor(Blueprint);
			if (TestValid(TEXT("Editor"), Editor))
			{
				const FWidgetReference BtnReference = Editor->GetReferenceFromTemplate(Btn);
				FWidgetBlueprintEditorUtils::CopyWidgets(Blueprint, { BtnReference });
				const TArray<UWidget*> Pasted = FWidgetBlueprintEditorUtils::PasteWidgets(Editor.ToSharedRef(), Blueprint, Editor->GetReferenceFromTemplate(Root), NAME_None, FVector2D::ZeroVector);
				const TArray<UWidget*> Duplicated = FWidgetBlueprintEditorUtils::DuplicateWidgets(Editor.ToSharedRef(), Blueprint, { BtnReference });
				if (TestEqual(TEXT("One pasted root"), Pasted.Num(), 1) && TestEqual(TEXT("One duplicated root"), Duplicated.Num(), 1))
				{
					TestEqual(TEXT("Duplicate right after the source"), Root->GetChildIndex(Duplicated[0]), Root->GetChildIndex(Btn) + 1);
					TestEqual(TEXT("Paste at the end of the panel"), Root->GetChildIndex(Pasted[0]), Root->GetChildrenCount() - 1);
					TestEqual(TEXT("Duplicate has the child"), ClipboardTest::CountDescendants(Duplicated[0]), 1);
					TestEqual(TEXT("Paste has the child"), ClipboardTest::CountDescendants(Pasted[0]), 1);
				}
			}

			ClipboardTest::CloseEditor(Blueprint);
			Done.Execute();
		});
	});

	for (const bool bOpenEditor : { true, false })
	{
		LatentIt(FString::Printf(TEXT("Pastes into a canvas panel at PasteLocation and keeps the offsets between the widgets%s"), bOpenEditor ? TEXT("") : TEXT(" when the blueprint is not open")), [this, bOpenEditor](const FDoneDelegate& Done)
		{
			UWidgetBlueprint* Source = OpTest::CreateBlueprint(TEXT("ClipCanvasSource"), UCanvasPanel::StaticClass());
			UWidgetBlueprint* Target = OpTest::CreateBlueprint(TEXT("ClipCanvasTarget"), UCanvasPanel::StaticClass());
			if (!TestNotNull(TEXT("Source"), Source) || !TestNotNull(TEXT("Target"), Target))
			{
				Done.Execute();
				return;
			}

			const TMap<FName, FVector2D> CopiedPositions = { { FName("First"), FVector2D(10.0, 20.0) }, { FName("Second"), FVector2D(40.0, 60.0) } };
			TArray<UWidget*> Copied;
			for (const TPair<FName, FVector2D>& CopiedPosition : CopiedPositions)
			{
				UWidget* Widget = OpTest::AddNamed(Source, UTextBlock::StaticClass(), *CopiedPosition.Key.ToString(), Source->WidgetTree->RootWidget);
				if (UCanvasPanelSlot* CanvasSlot = Widget ? Cast<UCanvasPanelSlot>(Widget->Slot) : nullptr)
				{
					CanvasSlot->SetPosition(CopiedPosition.Value);
					Copied.Add(Widget);
				}
			}
			if (!TestEqual(TEXT("Source widgets in canvas slots"), Copied.Num(), 2))
			{
				Done.Execute();
				return;
			}
			TestTrue(TEXT("Copy"), UWidgetBlueprintEditorSubsystem::Get()->CopyWidgets(Source, Copied));

			TFunction<void()> PasteAndCheck = [this, Target, CopiedPositions, Done]()
			{
				const FVector2D PasteLocation(100.0, 200.0);
				const TArray<UWidget*> Pasted = UWidgetBlueprintEditorSubsystem::Get()->PasteWidgets(Target, Target->WidgetTree->RootWidget, NAME_None, PasteLocation);
				if (TestEqual(TEXT("Two pasted roots"), Pasted.Num(), 2))
				{
					const UCanvasPanelSlot* FirstSlot = Cast<UCanvasPanelSlot>(Pasted[0]->Slot);
					const UCanvasPanelSlot* SecondSlot = Cast<UCanvasPanelSlot>(Pasted[1]->Slot);
					if (TestNotNull(TEXT("First pasted canvas slot"), FirstSlot) && TestNotNull(TEXT("Second pasted canvas slot"), SecondSlot))
					{
						TestEqual(TEXT("First pasted widget at PasteLocation"), FirstSlot->GetPosition(), PasteLocation);
						TestEqual(TEXT("Offset between the widgets kept"), SecondSlot->GetPosition() - FirstSlot->GetPosition(),
							CopiedPositions.FindRef(Pasted[1]->GetFName()) - CopiedPositions.FindRef(Pasted[0]->GetFName()));
					}
				}

				ClipboardTest::CloseEditor(Target);
				Done.Execute();
			};

			if (bOpenEditor)
			{
				ClipboardTest::OpenAndWaitForPreview(Target, MoveTemp(PasteAndCheck));
			}
			else
			{
				PasteAndCheck();
			}
		});
	}

	LatentIt("Raises a script error instead of asking to replace the content of a single child parent when unattended", [this](const FDoneDelegate& Done)
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("ClipSingleChild"), UBorder::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			Done.Execute();
			return;
		}

		UWidget* Root = Blueprint->WidgetTree->RootWidget;
		UWidget* Existing = OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Existing"), Root);
		UWidgetBlueprintEditorSubsystem::Get()->CopyWidgets(Blueprint, { Existing });

		ClipboardTest::OpenAndWaitForPreview(Blueprint, [this, Blueprint, Root, Done]()
		{
			const FString TreeBefore = OpTest::Describe(Root);

			UE::UMGEditor::Tests::FScriptCall Paste(UWidgetBlueprintEditorSubsystem::Get(), TEXT("PasteWidgets"));
			Paste.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
			Paste.Param<UWidget*>(TEXT("ParentWidget")) = Root;
			TestEqual(TEXT("Error"), Paste.CallAndCaptureErrors(),
				FString::Printf(TEXT("PasteWidgets: '%s' can hold only one child and already has 'Existing'."), *Root->GetName()));
			TestEqual(TEXT("Tree unchanged"), OpTest::Describe(Root), TreeBefore);

			ClipboardTest::CloseEditor(Blueprint);
			Done.Execute();
		});
	});

	LatentIt("Pastes into an empty named slot and raises a script error instead of asking to replace an occupied one when unattended", [this](const FDoneDelegate& Done)
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("ClipNamedSlot"), UVerticalBox::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			Done.Execute();
			return;
		}

		UWidget* Root = Blueprint->WidgetTree->RootWidget;
		UWidget* Area = OpTest::AddNamed(Blueprint, UExpandableArea::StaticClass(), TEXT("Area"), Root);
		OpTest::AddToSlot(Blueprint, Area, FName("Header"), UTextBlock::StaticClass(), TEXT("HeaderText"));
		UWidget* Item = OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Item"), Root);
		UWidgetBlueprintEditorSubsystem::Get()->CopyWidgets(Blueprint, { Item });

		ClipboardTest::OpenAndWaitForPreview(Blueprint, [this, Blueprint, Root, Area, Done]()
		{
			const FString TreeBefore = OpTest::Describe(Root);

			UE::UMGEditor::Tests::FScriptCall Occupied(UWidgetBlueprintEditorSubsystem::Get(), TEXT("PasteWidgets"));
			Occupied.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
			Occupied.Param<UWidget*>(TEXT("ParentWidget")) = Area;
			Occupied.Param<FName>(TEXT("SlotName")) = FName("Header");
			TestEqual(TEXT("Occupied slot"), Occupied.CallAndCaptureErrors(), FString(TEXT("PasteWidgets: Named slot 'Header' of 'Area' already has 'HeaderText'.")));
			TestEqual(TEXT("Tree unchanged"), OpTest::Describe(Root), TreeBefore);

			const TArray<UWidget*> Pasted = UWidgetBlueprintEditorSubsystem::Get()->PasteWidgets(Blueprint, Area, FName("Body"));
			if (TestEqual(TEXT("One pasted root"), Pasted.Num(), 1))
			{
				TestTrue(TEXT("Pasted into the empty slot"), Cast<INamedSlotInterface>(Area)->GetContentForSlot(FName("Body")) == Pasted[0]);
			}

			ClipboardTest::CloseEditor(Blueprint);
			Done.Execute();
		});
	});

	LatentIt("Raises a script error when the clipboard has no widgets", [this](const FDoneDelegate& Done)
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("ClipEmpty"), UVerticalBox::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			Done.Execute();
			return;
		}

		FPlatformApplicationMisc::ClipboardCopy(TEXT("not widgets"));
		ClipboardTest::OpenAndWaitForPreview(Blueprint, [this, Blueprint, Done]()
		{
			UE::UMGEditor::Tests::FScriptCall Paste(UWidgetBlueprintEditorSubsystem::Get(), TEXT("PasteWidgets"));
			Paste.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
			Paste.Param<UWidget*>(TEXT("ParentWidget")) = Blueprint->WidgetTree->RootWidget;
			TestEqual(TEXT("Error"), Paste.CallAndCaptureErrors(), FString(TEXT("PasteWidgets: The clipboard has no widgets to paste.")));

			ClipboardTest::CloseEditor(Blueprint);
			Done.Execute();
		});
	});

	LatentIt("Raises a script error when a clipboard extension refuses the paste target", [this](const FDoneDelegate& Done)
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("ClipRejected"), UVerticalBox::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			Done.Execute();
			return;
		}

		UWidget* Root = Blueprint->WidgetTree->RootWidget;
		UWidget* Target = OpTest::AddNamed(Blueprint, UVerticalBox::StaticClass(), TEXT("RejectsPaste"), Root);
		UWidget* Item = OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Item"), Root);
		UWidgetBlueprintEditorSubsystem::Get()->CopyWidgets(Blueprint, { Item });

		ClipboardTest::OpenAndWaitForPreview(Blueprint, [this, Blueprint, Root, Target, Done]()
		{
			const TSharedRef<FClipboardExtensibilityManager> Extensions = FModuleManager::LoadModuleChecked<IUMGEditorModule>("UMGEditor").GetClipboardExtensibilityManager().ToSharedRef();
			const TSharedRef<ClipboardTest::FRejectPasteClipboardExtension> Extension = MakeShared<ClipboardTest::FRejectPasteClipboardExtension>();
			Extensions->AddExtension(Extension);
			const FString TreeBefore = OpTest::Describe(Root);

			UE::UMGEditor::Tests::FScriptCall Paste(UWidgetBlueprintEditorSubsystem::Get(), TEXT("PasteWidgets"));
			Paste.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
			Paste.Param<UWidget*>(TEXT("ParentWidget")) = Target;
			TestEqual(TEXT("Error"), Paste.CallAndCaptureErrors(), FString(TEXT("PasteWidgets: 'RejectsPaste' does not accept pasted widgets.")));
			TestEqual(TEXT("Tree unchanged"), OpTest::Describe(Root), TreeBefore);

			Extensions->RemoveExtension(Extension);
			ClipboardTest::CloseEditor(Blueprint);
			Done.Execute();
		});
	});

	It("Raises script errors for invalid widgets or an unknown slot", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("ClipErrors"), UVerticalBox::StaticClass());
		UWidgetBlueprint* Other = OpTest::CreateBlueprint(TEXT("ClipOther"), UVerticalBox::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint) || !TestNotNull(TEXT("Other"), Other))
		{
			return;
		}
		UWidget* Root = Blueprint->WidgetTree->RootWidget;

		UE::UMGEditor::Tests::FScriptCall CopyEmpty(UWidgetBlueprintEditorSubsystem::Get(), TEXT("CopyWidgets"));
		CopyEmpty.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		TestEqual(TEXT("Copy nothing"), CopyEmpty.CallAndCaptureErrors(), FString(TEXT("CopyWidgets: Widgets is empty.")));

		UE::UMGEditor::Tests::FScriptCall CopyForeign(UWidgetBlueprintEditorSubsystem::Get(), TEXT("CopyWidgets"));
		CopyForeign.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		CopyForeign.Param<TArray<UWidget*>>(TEXT("Widgets")) = { Other->WidgetTree->RootWidget };
		TestEqual(TEXT("Copy a widget of another blueprint"), CopyForeign.CallAndCaptureErrors(),
			FString::Printf(TEXT("CopyWidgets: Widget '%s' does not belong to WidgetBlueprint."), *Other->WidgetTree->RootWidget->GetName()));

		UE::UMGEditor::Tests::FScriptCall UnknownSlot(UWidgetBlueprintEditorSubsystem::Get(), TEXT("PasteWidgets"));
		UnknownSlot.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		UnknownSlot.Param<UWidget*>(TEXT("ParentWidget")) = Root;
		UnknownSlot.Param<FName>(TEXT("SlotName")) = FName(TEXT("NoSuchSlot"));
		TestEqual(TEXT("Unknown slot"), UnknownSlot.CallAndCaptureErrors(),
			FString::Printf(TEXT("PasteWidgets: '%s' has no named slot 'NoSuchSlot'."), *Root->GetName()));

		for (const FName FunctionName : { FName(TEXT("CopyWidgets")), FName(TEXT("PasteWidgets")), FName(TEXT("DuplicateWidgets")) })
		{
			UE::UMGEditor::Tests::FScriptCall NullBlueprint(UWidgetBlueprintEditorSubsystem::Get(), FunctionName);
			TestEqual(FunctionName.ToString() + TEXT(" null"), NullBlueprint.CallAndCaptureErrors(), FunctionName.ToString() + TEXT(": WidgetBlueprint is required."));
		}
	});

	It("Copies, pastes and duplicates widgets in a blueprint that is not open in the widget editor", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("ClipClosed"), UVerticalBox::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UPanelWidget* Root = Cast<UPanelWidget>(Blueprint->WidgetTree->RootWidget);
		UWidget* Btn = OpTest::AddNamed(Blueprint, UButton::StaticClass(), TEXT("Btn"), Root);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Caption"), Btn);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Footer"), Root);
		TestFalse(TEXT("Not open"), ClipboardTest::FindOpenEditor(Blueprint).IsValid());

		UWidgetBlueprintEditorSubsystem* Subsystem = UWidgetBlueprintEditorSubsystem::Get();
		TestTrue(TEXT("Copy"), Subsystem->CopyWidgets(Blueprint, { Btn }));
		const TArray<UWidget*> Pasted = Subsystem->PasteWidgets(Blueprint, Root);
		const TArray<UWidget*> Duplicated = Subsystem->DuplicateWidgets(Blueprint, { Btn });
		if (TestEqual(TEXT("One pasted root"), Pasted.Num(), 1) && TestEqual(TEXT("One duplicated root"), Duplicated.Num(), 1))
		{
			TestEqual(TEXT("Duplicate right after the source"), Root->GetChildIndex(Duplicated[0]), Root->GetChildIndex(Btn) + 1);
			TestEqual(TEXT("Paste at the end of the panel"), Root->GetChildIndex(Pasted[0]), Root->GetChildrenCount() - 1);
			TestEqual(TEXT("Duplicate has the child"), ClipboardTest::CountDescendants(Duplicated[0]), 1);
			TestEqual(TEXT("Paste has the child"), ClipboardTest::CountDescendants(Pasted[0]), 1);
		}
	});
}

// ============================================================================
// RemoveWidget
// ============================================================================

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_RemoveWidget,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.RemoveWidget", UE::UMGEditor::Tests::Flags)
	UWidgetBlueprint* Blueprint = nullptr;
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_RemoveWidget)

void FWidgetBlueprintEditorSubsystemSpec_RemoveWidget::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	// Root(Canvas)( P(Vertical)(A,B), Area(ExpandableArea)(Header=H) )
	BeforeEach([this]()
	{
		Blueprint = OpTest::CreateBlueprint(TEXT("Remove"));
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		UWidget* P = OpTest::AddNamed(Blueprint, UVerticalBox::StaticClass(), TEXT("P"), Root);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("A"), P);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("B"), P);
		UWidget* Area = OpTest::AddNamed(Blueprint, UExpandableArea::StaticClass(), TEXT("Area"), Root);
		OpTest::AddToSlot(Blueprint, Area, FName("Header"), UTextBlock::StaticClass(), TEXT("H"));
		OpTest::ResetUndo();
	});

	AfterEach([this]()
	{
		Blueprint = nullptr;
	});

	It("rejects a widget from another blueprint that has the same name", [this]()
	{
		UWidgetBlueprint* Other = OpTest::CreateBlueprint(TEXT("RemoveForeign"));
		UWidget* OtherRoot = OpTest::AddNamed(Other, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		UWidget* ForeignA = OpTest::AddNamed(Other, UTextBlock::StaticClass(), TEXT("A"), OtherRoot);

		FText Error;
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::RemoveWidget(Blueprint, ForeignA, Error));
		TestNotNull(TEXT("the foreign widget stays in its own tree"), OpTest::Find(Other, TEXT("A")));
		TestNotNull(TEXT("the blueprint's own widget is untouched"), OpTest::Find(Blueprint, TEXT("A")));
	});

	It("rejects null arguments", [this]()
	{
		FText Error;
		TestFalse(TEXT("null blueprint"), UWidgetBlueprintEditorSubsystem::RemoveWidget(nullptr, OpTest::Find(Blueprint, TEXT("A")), Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("A valid widget instance and widget blueprint is required to remove a widget."));
		Error = FText::GetEmpty();
		TestFalse(TEXT("null widget"), UWidgetBlueprintEditorSubsystem::RemoveWidget(Blueprint, nullptr, Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("A valid widget instance and widget blueprint is required to remove a widget."));
	});

	It("rejects a widget that belongs to another blueprint", [this]()
	{
		UWidgetBlueprint* Other = OpTest::CreateBlueprint(TEXT("RemoveOther"));
		UWidget* Foreign = OpTest::AddNamed(Other, UCanvasPanel::StaticClass(), TEXT("Foreign"), nullptr);
		OpTest::ResetUndo();
		const OpTest::FUndoProbe Probe;
		FText Error;
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::RemoveWidget(Blueprint, Foreign, Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Widget not found in blueprint"));
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 0);
	});

	It("removes a leaf in one undo entry and undo restores it", [this]()
	{
		const FString Before = OpTest::DescribeTree(Blueprint);
		const OpTest::FUndoProbe Probe;
		FText Error;
		TestTrue(TEXT("result"), UWidgetBlueprintEditorSubsystem::RemoveWidget(Blueprint, OpTest::Find(Blueprint, TEXT("A")), Error));
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 1);
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Root(P(B),Area(Header=H))"));
		TestTrue(TEXT("undo"), GEditor->UndoTransaction());
		TestEqual(TEXT("restored"), OpTest::DescribeTree(Blueprint), Before);
	});

	It("removes a panel together with its children", [this]()
	{
		const FString Before = OpTest::DescribeTree(Blueprint);
		const OpTest::FUndoProbe Probe;
		FText Error;
		TestTrue(TEXT("result"), UWidgetBlueprintEditorSubsystem::RemoveWidget(Blueprint, OpTest::Find(Blueprint, TEXT("P")), Error));
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 1);
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Root(Area(Header=H))"));
		TestNull(TEXT("child gone from the tree"), OpTest::Find(Blueprint, TEXT("B")));
		TestTrue(TEXT("undo"), GEditor->UndoTransaction());
		TestEqual(TEXT("restored"), OpTest::DescribeTree(Blueprint), Before);
	});

	It("removes named slot content", [this]()
	{
		const FString Before = OpTest::DescribeTree(Blueprint);
		const OpTest::FUndoProbe Probe;
		FText Error;
		TestTrue(TEXT("result"), UWidgetBlueprintEditorSubsystem::RemoveWidget(Blueprint, OpTest::Find(Blueprint, TEXT("H")), Error));
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 1);
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Root(P(A,B),Area)"));
		TestTrue(TEXT("undo"), GEditor->UndoTransaction());
		TestEqual(TEXT("restored"), OpTest::DescribeTree(Blueprint), Before);
	});

	It("removes the root", [this]()
	{
		const OpTest::FUndoProbe Probe;
		FText Error;
		TestTrue(TEXT("result"), UWidgetBlueprintEditorSubsystem::RemoveWidget(Blueprint, Blueprint->WidgetTree->RootWidget, Error));
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 1);
		TestNull(TEXT("root cleared"), Blueprint->WidgetTree->RootWidget.Get());
	});
}

// ============================================================================
// RenameWidget
// ============================================================================

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_RenameWidget,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.RenameWidget", UE::UMGEditor::Tests::Flags)
	UWidgetBlueprint* Blueprint = nullptr;
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_RenameWidget)

void FWidgetBlueprintEditorSubsystemSpec_RenameWidget::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	// Root(Canvas)( Other(TextBlock), Another(Image) ), parented to a class with BindWidget properties.
	BeforeEach([this]()
	{
		Blueprint = OpTest::CreateBlueprint(TEXT("Rename"), nullptr, UUMGEditorTestWidgetWithBindings::StaticClass());
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Other"), Root);
		OpTest::AddNamed(Blueprint, UImage::StaticClass(), TEXT("Another"), Root);
		OpTest::ResetUndo();
	});

	AfterEach([this]()
	{
		Blueprint = nullptr;
	});

	It("rejects a widget that belongs to another blueprint", [this]()
	{
		UWidgetBlueprint* Other = OpTest::CreateBlueprint(TEXT("RenameForeign"));
		UWidget* OtherRoot = OpTest::AddNamed(Other, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		UWidget* Foreign = OpTest::AddNamed(Other, UTextBlock::StaticClass(), TEXT("Other"), OtherRoot);

		TestFalse(TEXT("result"), OpTest::Rename(Blueprint, Foreign, TEXT("Renamed")));
		TestEqual(TEXT("the foreign widget keeps its name"), Foreign->GetFName(), FName(TEXT("Other")));
	});

	It("returns false for null arguments without a transaction", [this]()
	{
		const OpTest::FUndoProbe Probe;
		TestFalse(TEXT("null blueprint"), OpTest::Rename(nullptr, OpTest::Find(Blueprint, TEXT("Other")), TEXT("X")));
		TestFalse(TEXT("null widget"), OpTest::Rename(Blueprint, nullptr, TEXT("X")));
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 0);
	});

	It("renames the widget, sets its display label and opens one undo entry", [this]()
	{
		UWidget* Widget = OpTest::Find(Blueprint, TEXT("Other"));
		const OpTest::FUndoProbe Probe;
		TestTrue(TEXT("result"), OpTest::Rename(Blueprint, Widget, TEXT("Renamed")));
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 1);
		TestEqual(TEXT("name"), Widget->GetFName().ToString(), TEXT("Renamed"));
		TestEqual(TEXT("label"), Widget->GetDisplayLabel(), TEXT("Renamed"));
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Root(Renamed,Another)"));
	});

	It("restores the previous name on undo", [this]()
	{
		UWidget* Widget = OpTest::Find(Blueprint, TEXT("Other"));
		OpTest::Rename(Blueprint, Widget, TEXT("Renamed"));
		TestTrue(TEXT("undo"), GEditor->UndoTransaction());
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Root(Other,Another)"));
	});

	It("strips spaces from the display name to build the object name", [this]()
	{
		UWidget* Widget = OpTest::Find(Blueprint, TEXT("Other"));
		TestTrue(TEXT("result"), OpTest::Rename(Blueprint, Widget, TEXT("My Label")));
		TestEqual(TEXT("name"), Widget->GetFName().ToString(), TEXT("MyLabel"));
		TestEqual(TEXT("label keeps the typed text"), Widget->GetDisplayLabel(), TEXT("My Label"));
	});

	It("refuses a name used by another widget and leaves everything untouched", [this]()
	{
		const OpTest::FUndoProbe Probe;
		TestFalse(TEXT("result"), OpTest::Rename(Blueprint, OpTest::Find(Blueprint, TEXT("Other")), TEXT("Another")));
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Root(Other,Another)"));
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 0);
	});

	It("allows taking a BindWidget property name of a compatible type", [this]()
	{
		UWidget* Widget = OpTest::Find(Blueprint, TEXT("Other"));
		TestTrue(TEXT("result"), OpTest::Rename(Blueprint, Widget, TEXT("RequiredText")));
		TestEqual(TEXT("name"), Widget->GetFName().ToString(), TEXT("RequiredText"));
	});
}

// ============================================================================
// VerifyWidgetRename
// ============================================================================

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_VerifyWidgetRename,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.VerifyWidgetRename", UE::UMGEditor::Tests::Flags)
	UWidgetBlueprint* Blueprint = nullptr;
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_VerifyWidgetRename)

void FWidgetBlueprintEditorSubsystemSpec_VerifyWidgetRename::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	BeforeEach([this]()
	{
		Blueprint = OpTest::CreateBlueprint(TEXT("VerifyRename"), nullptr, UUMGEditorTestWidgetWithBindings::StaticClass());
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Other"), Root);
		OpTest::AddNamed(Blueprint, UImage::StaticClass(), TEXT("Another"), Root);
		OpTest::ResetUndo();
	});

	AfterEach([this]()
	{
		Blueprint = nullptr;
	});

	It("rejects an empty or whitespace name", [this]()
	{
		UWidget* Widget = OpTest::Find(Blueprint, TEXT("Other"));
		FText Error;
		TestFalse(TEXT("empty"), UWidgetBlueprintEditorSubsystem::VerifyWidgetRename(Blueprint, Widget, FText::GetEmpty(), Error));
		TestEqual(TEXT("empty error"), Error.ToString(), TEXT("Empty Widget Name"));
		Error = FText::GetEmpty();
		TestFalse(TEXT("whitespace"), UWidgetBlueprintEditorSubsystem::VerifyWidgetRename(Blueprint, Widget, FText::FromString(TEXT("   ")), Error));
		TestEqual(TEXT("whitespace error"), Error.ToString(), TEXT("Empty Widget Name"));
	});

	It("rejects a name that is too long", [this]()
	{
		FText Error;
		const FText LongName = FText::FromString(FString::ChrN(NAME_SIZE, TEXT('a')));
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::VerifyWidgetRename(Blueprint, OpTest::Find(Blueprint, TEXT("Other")), LongName, Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Widget Name is Too Long"));
	});

	It("returns false without an error for a null template", [this]()
	{
		FText Error;
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::VerifyWidgetRename(Blueprint, nullptr, FText::FromString(TEXT("Fresh")), Error));
		TestTrue(TEXT("error untouched"), Error.IsEmpty());
	});

	It("rejects the name of a different widget", [this]()
	{
		FText Error;
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::VerifyWidgetRename(Blueprint, OpTest::Find(Blueprint, TEXT("Other")), FText::FromString(TEXT("Another")), Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Existing Widget Name"));
	});

	It("accepts the widget's own name and a fresh name", [this]()
	{
		UWidget* Widget = OpTest::Find(Blueprint, TEXT("Other"));
		FText Error;
		TestTrue(TEXT("same name"), UWidgetBlueprintEditorSubsystem::VerifyWidgetRename(Blueprint, Widget, FText::FromString(TEXT("Other")), Error));
		TestTrue(TEXT("fresh name"), UWidgetBlueprintEditorSubsystem::VerifyWidgetRename(Blueprint, Widget, FText::FromString(TEXT("Fresh")), Error));
		TestTrue(TEXT("error untouched"), Error.IsEmpty());
	});

	It("enforces the BindWidget property type", [this]()
	{
		UWidget* Widget = OpTest::Find(Blueprint, TEXT("Other"));
		FText Error;
		TestFalse(TEXT("wrong type"), UWidgetBlueprintEditorSubsystem::VerifyWidgetRename(Blueprint, Widget, FText::FromString(TEXT("RequiredImage")), Error));
		TestEqual(TEXT("error"), Error.ToString(), FText::Format(NSLOCTEXT("UMG", "WidgetBindingOfWrongType", "Widget Binding is not type {0}"), UImage::StaticClass()->GetDisplayNameText()).ToString());
		Error = FText::GetEmpty();
		TestTrue(TEXT("right type"), UWidgetBlueprintEditorSubsystem::VerifyWidgetRename(Blueprint, Widget, FText::FromString(TEXT("RequiredText")), Error));
		TestTrue(TEXT("error untouched"), Error.IsEmpty());
	});

	It("rejects a name that collides with a non-BindWidget member of the parent class", [this]()
	{
		FText Error;
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::VerifyWidgetRename(Blueprint, OpTest::Find(Blueprint, TEXT("Other")), FText::FromString(TEXT("InternalRef")), Error));
		TestFalse(TEXT("error set"), Error.IsEmpty());
	});

	It("creates no undo entry", [this]()
	{
		const OpTest::FUndoProbe Probe;
		FText Error;
		UWidgetBlueprintEditorSubsystem::VerifyWidgetRename(Blueprint, OpTest::Find(Blueprint, TEXT("Other")), FText::FromString(TEXT("Fresh")), Error);
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 0);
	});
}

// ============================================================================
// ToggleWidgetAsVariable
// ============================================================================

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_ToggleWidgetAsVariable,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.ToggleWidgetAsVariable", UE::UMGEditor::Tests::Flags)
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_ToggleWidgetAsVariable)

void FWidgetBlueprintEditorSubsystemSpec_ToggleWidgetAsVariable::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	It("ignores null arguments", [this]()
	{
		OpTest::Utils()->ToggleWidgetAsVariable(nullptr, nullptr, true);
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("ToggleNull"));
		OpTest::Utils()->ToggleWidgetAsVariable(Blueprint, nullptr, true);
		TestTrue(TEXT("no crash"), true);
	});

	It("flips the flag both ways and relies on the caller for undo", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("Toggle"));
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		UWidget* Text = OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Text"), Root);
		OpTest::Utils()->ToggleWidgetAsVariable(Blueprint, Text, false);
		OpTest::ResetUndo();
		const OpTest::FUndoProbe Probe;

		OpTest::Utils()->ToggleWidgetAsVariable(Blueprint, Text, true);
		TestTrue(TEXT("set"), Text->bIsVariable);
		OpTest::Utils()->ToggleWidgetAsVariable(Blueprint, Text, true);
		TestTrue(TEXT("setting the same value again keeps it"), Text->bIsVariable);
		OpTest::Utils()->ToggleWidgetAsVariable(Blueprint, Text, false);
		TestFalse(TEXT("cleared"), Text->bIsVariable);
		OpTest::Utils()->ToggleWidgetAsVariable(Blueprint, Text, true, /*bMarkBlueprintModified=*/false);
		TestTrue(TEXT("set without marking modified"), Text->bIsVariable);
		TestEqual(TEXT("undo entries opened by ToggleWidgetAsVariable itself"), Probe.NewEntries(), 0);
	});

	It("is not reverted by the caller's undo", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("ToggleUndo"));
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		UWidget* Text = OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Text"), Root);
		OpTest::Utils()->ToggleWidgetAsVariable(Blueprint, Text, false);
		OpTest::ResetUndo();
		{
			const FScopedTransaction Transaction(FText::FromString(TEXT("Test Toggle")));
			OpTest::Utils()->ToggleWidgetAsVariable(Blueprint, Text, true);
		}
		TestTrue(TEXT("set"), Text->bIsVariable);
		TestTrue(TEXT("undo"), GEditor->UndoTransaction());
		// Pinned as-is: only the blueprint is Modify()'d, not the widget, so undo does not restore the flag.
		TestTrue(TEXT("flag survives the undo"), Text->bIsVariable);
	});
}

// ============================================================================
// SetWidgetVariableCategory
// ============================================================================

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_SetWidgetVariableCategory,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.SetWidgetVariableCategory", UE::UMGEditor::Tests::Flags)
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_SetWidgetVariableCategory)

void FWidgetBlueprintEditorSubsystemSpec_SetWidgetVariableCategory::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	It("sets the category, reports it in the widget info and the compiled variable, and clears it", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("VariableCategory"));
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		UWidget* Text = OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Text"), Root);
		OpTest::Utils()->ToggleWidgetAsVariable(Blueprint, Text, true);

		OpTest::Utils()->SetWidgetVariableCategory(Blueprint, Text, TEXT("  Bind Widgets  "));
		TestEqual(TEXT("widget holds the trimmed category"), Text->GetCategoryName(), FString(TEXT("Bind Widgets")));
		const FUMGWidgetTreeInfo Tree = OpTest::Utils()->GetWidgets(Blueprint);
		const FUMGWidgetInfo* TextInfo = Tree.Widgets.FindByPredicate([Text](const FUMGWidgetInfo& Info) { return Info.Widget == Text; });
		if (TestNotNull(TEXT("widget listed"), TextInfo))
		{
			TestEqual(TEXT("widget info reports the category"), TextInfo->VariableCategory, FString(TEXT("Bind Widgets")));
		}

		FKismetEditorUtilities::CompileBlueprint(Blueprint);
		const FProperty* Property = FindFProperty<FProperty>(Blueprint->GeneratedClass, TEXT("Text"));
		TestEqual(TEXT("compiled variable is filed under the category"), Property ? Property->GetMetaData(TEXT("Category")) : FString(), FString(TEXT("Bind Widgets")));

		OpTest::Utils()->SetWidgetVariableCategory(Blueprint, Text, FString());
		TestEqual(TEXT("empty clears the category"), Text->GetCategoryName(), FString());
		FKismetEditorUtilities::CompileBlueprint(Blueprint);
		Property = FindFProperty<FProperty>(Blueprint->GeneratedClass, TEXT("Text"));
		TestEqual(TEXT("cleared variable is filed under the blueprint's name"), Property ? Property->GetMetaData(TEXT("Category")) : FString(), Blueprint->GetName());
	});

	It("records one undo entry that restores the previous category", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("VariableCategoryUndo"));
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		UWidget* Text = OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Text"), Root);
		OpTest::Utils()->ToggleWidgetAsVariable(Blueprint, Text, true);
		OpTest::ResetUndo();
		const OpTest::FUndoProbe Probe;

		OpTest::Utils()->SetWidgetVariableCategory(Blueprint, Text, TEXT("Bind Widgets"));
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 1);
		OpTest::Utils()->SetWidgetVariableCategory(Blueprint, Text, TEXT("Bind Widgets"));
		TestEqual(TEXT("setting the same category again adds no entry"), Probe.NewEntries(), 1);
		TestTrue(TEXT("undo"), GEditor->UndoTransaction());
		TestEqual(TEXT("undo restores the previous category"), Text->GetCategoryName(), FString());
	});

	It("raises a script error and changes nothing for a widget from another blueprint", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("VariableCategoryOwner"));
		UWidgetBlueprint* Other = OpTest::CreateBlueprint(TEXT("VariableCategoryOther"));
		OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		UWidget* OtherRoot = OpTest::AddNamed(Other, UCanvasPanel::StaticClass(), TEXT("OtherRoot"), nullptr);

		UE::UMGEditor::Tests::FScriptCall SetCategory(OpTest::Utils(), TEXT("SetWidgetVariableCategory"));
		SetCategory.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		SetCategory.Param<UWidget*>(TEXT("Widget")) = OtherRoot;
		SetCategory.Param<FString>(TEXT("Category")) = TEXT("Bind Widgets");
		TestTrue(TEXT("names the widget"), SetCategory.CallAndCaptureErrors().Contains(TEXT("does not belong to WidgetBlueprint")));
		TestEqual(TEXT("other widget unchanged"), OtherRoot->GetCategoryName(), FString());
	});

	It("raises a script error and changes nothing for a category too long for a name", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("VariableCategoryTooLong"));
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);

		UE::UMGEditor::Tests::FScriptCall SetCategory(OpTest::Utils(), TEXT("SetWidgetVariableCategory"));
		SetCategory.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		SetCategory.Param<UWidget*>(TEXT("Widget")) = Root;
		SetCategory.Param<FString>(TEXT("Category")) = FString::ChrN(NAME_SIZE, TEXT('C'));
		TestTrue(TEXT("names the limit"), SetCategory.CallAndCaptureErrors().Contains(TEXT("a category can hold at most")));
		TestEqual(TEXT("widget unchanged"), Root->GetCategoryName(), FString());
	});
}

// ============================================================================
// GetBindWidgetRequirements
// ============================================================================

namespace UE::UMGEditor::Tests::BindWidgetPrivate
{
	inline const FUMGBindWidgetRequirement* FindRequirement(const TArray<FUMGBindWidgetRequirement>& Requirements, const TCHAR* PropertyName)
	{
		return Requirements.FindByPredicate([PropertyName](const FUMGBindWidgetRequirement& Requirement) { return Requirement.PropertyName == FName(PropertyName); });
	}
}

namespace BindWidgetTest = UE::UMGEditor::Tests::BindWidgetPrivate;

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_BindWidgetRequirements,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.BindWidgetRequirements", UE::UMGEditor::Tests::Flags)
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_BindWidgetRequirements)

void FWidgetBlueprintEditorSubsystemSpec_BindWidgetRequirements::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	BeforeEach([this]()
	{
		// Fixtures with widgets compile before their required bindings exist.
		AddExpectedErrorPlain(TEXT("A required widget binding"), EAutomationExpectedErrorFlags::Contains, -1);
	});

	It("Lists every BindWidget property of the parent class as unbound on an empty tree", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(
			TEXT("BindEmpty"), UVerticalBox::StaticClass(), UUMGEditorTestWidgetWithBindings::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		const TArray<FUMGBindWidgetRequirement> Requirements = UWidgetBlueprintEditorSubsystem::Get()->GetBindWidgetRequirements(Blueprint);
		TestEqual(TEXT("Requirement count"), Requirements.Num(), 3);
		TestNull(TEXT("Plain property is not a requirement"), BindWidgetTest::FindRequirement(Requirements, TEXT("InternalRef")));

		struct FExpected
		{
			const TCHAR* Name;
			UClass* RequiredClass;
			bool bIsOptional;
		};
		const FExpected ExpectedRequirements[] =
		{
			{ TEXT("RequiredText"), UTextBlock::StaticClass(), false },
			{ TEXT("RequiredImage"), UImage::StaticClass(), false },
			{ TEXT("OptionalIcon"), UImage::StaticClass(), true },
		};
		for (const FExpected& Expected : ExpectedRequirements)
		{
			const FUMGBindWidgetRequirement* Requirement = BindWidgetTest::FindRequirement(Requirements, Expected.Name);
			if (!TestNotNull(Expected.Name, Requirement))
			{
				continue;
			}
			const FString Name = Expected.Name;
			TestTrue(Name + TEXT(" required class"), Requirement->RequiredClass == Expected.RequiredClass);
			TestTrue(Name + TEXT(" declaring class"), Requirement->DeclaringClass == UUMGEditorTestWidgetWithBindings::StaticClass());
			TestEqual(Name + TEXT(" optional"), Requirement->bIsOptional, Expected.bIsOptional);
			TestFalse(Name + TEXT(" is a widget binding"), Requirement->bIsAnimation);
			TestFalse(Name + TEXT(" unbound"), Requirement->bIsBound);
			TestFalse(Name + TEXT(" correct class without a binding"), Requirement->bIsCorrectClass);
		}
	});

	It("Reports a widget with the property name as bound, and checks its class", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(
			TEXT("BindPartial"), UVerticalBox::StaticClass(), UUMGEditorTestWidgetWithBindings::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		// RequiredText gets the right class, RequiredImage the wrong one, OptionalIcon nothing.
		const bool bBuilt = OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("RequiredText"), Blueprint->WidgetTree->RootWidget)
			&& OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("RequiredImage"), Blueprint->WidgetTree->RootWidget);
		if (!TestTrue(TEXT("Tree built"), bBuilt))
		{
			return;
		}

		const TArray<FUMGBindWidgetRequirement> Requirements = UWidgetBlueprintEditorSubsystem::Get()->GetBindWidgetRequirements(Blueprint);
		const FUMGBindWidgetRequirement* RequiredText = BindWidgetTest::FindRequirement(Requirements, TEXT("RequiredText"));
		const FUMGBindWidgetRequirement* RequiredImage = BindWidgetTest::FindRequirement(Requirements, TEXT("RequiredImage"));
		const FUMGBindWidgetRequirement* OptionalIcon = BindWidgetTest::FindRequirement(Requirements, TEXT("OptionalIcon"));
		if (!TestNotNull(TEXT("RequiredText"), RequiredText) || !TestNotNull(TEXT("RequiredImage"), RequiredImage) || !TestNotNull(TEXT("OptionalIcon"), OptionalIcon))
		{
			return;
		}

		TestTrue(TEXT("RequiredText bound"), RequiredText->bIsBound);
		TestTrue(TEXT("RequiredText correct class"), RequiredText->bIsCorrectClass);
		TestTrue(TEXT("RequiredImage bound"), RequiredImage->bIsBound);
		TestFalse(TEXT("RequiredImage wrong class"), RequiredImage->bIsCorrectClass);
		TestFalse(TEXT("OptionalIcon unbound"), OptionalIcon->bIsBound);
	});

	It("Reports a widget of the parent blueprint as bound when the child fills a named slot", [this]()
	{
		UWidgetBlueprint* ParentBlueprint = OpTest::CreateBlueprint(
			TEXT("BindParent"), UVerticalBox::StaticClass(), UUMGEditorTestWidgetWithBindings::StaticClass());
		if (!TestNotNull(TEXT("Parent blueprint"), ParentBlueprint))
		{
			return;
		}

		const bool bBuilt = OpTest::AddNamed(ParentBlueprint, UTextBlock::StaticClass(), TEXT("RequiredText"), ParentBlueprint->WidgetTree->RootWidget)
			&& OpTest::AddNamed(ParentBlueprint, UNamedSlot::StaticClass(), TEXT("ChildSlot"), ParentBlueprint->WidgetTree->RootWidget);
		if (!TestTrue(TEXT("Parent tree built"), bBuilt))
		{
			return;
		}

		UWidgetBlueprint* ChildBlueprint = OpTest::CreateBlueprint(TEXT("BindChild"), nullptr, ParentBlueprint->GeneratedClass.Get());
		if (!TestNotNull(TEXT("Child blueprint"), ChildBlueprint))
		{
			return;
		}

		UTextBlock* SlotContent = ChildBlueprint->WidgetTree->ConstructWidget<UTextBlock>(UTextBlock::StaticClass(), FName("SlotContent"));
		UWidgetBlueprintEditorSubsystem::AddNewContentToNamedSlot(ChildBlueprint, ChildBlueprint->WidgetTree.Get(), FName("ChildSlot"), SlotContent);
		if (!TestEqual(TEXT("Child source widgets"), ChildBlueprint->GetAllSourceWidgets().Num(), 1))
		{
			return;
		}

		const TArray<FUMGBindWidgetRequirement> Requirements = UWidgetBlueprintEditorSubsystem::Get()->GetBindWidgetRequirements(ChildBlueprint);
		const FUMGBindWidgetRequirement* RequiredText = BindWidgetTest::FindRequirement(Requirements, TEXT("RequiredText"));
		const FUMGBindWidgetRequirement* RequiredImage = BindWidgetTest::FindRequirement(Requirements, TEXT("RequiredImage"));
		if (!TestNotNull(TEXT("RequiredText"), RequiredText) || !TestNotNull(TEXT("RequiredImage"), RequiredImage))
		{
			return;
		}

		TestTrue(TEXT("RequiredText bound by the parent's widget"), RequiredText->bIsBound);
		TestTrue(TEXT("RequiredText correct class"), RequiredText->bIsCorrectClass);
		TestFalse(TEXT("RequiredImage unbound"), RequiredImage->bIsBound);
	});

	It("Lists BindWidgetAnim properties and binds them to animations of the same name", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(
			TEXT("BindAnim"), UVerticalBox::StaticClass(), UUMGEditorTestWidgetWithAnimBinding::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UWidgetBlueprintEditorSubsystem* Subsystem = UWidgetBlueprintEditorSubsystem::Get();
		const TArray<FUMGBindWidgetRequirement> Before = Subsystem->GetBindWidgetRequirements(Blueprint);
		const FUMGBindWidgetRequirement* Unbound = BindWidgetTest::FindRequirement(Before, TEXT("IntroAnim"));
		if (!TestNotNull(TEXT("IntroAnim before"), Unbound))
		{
			return;
		}
		TestTrue(TEXT("Is an animation binding"), Unbound->bIsAnimation);
		TestTrue(TEXT("Optional"), Unbound->bIsOptional);
		TestTrue(TEXT("Required class"), Unbound->RequiredClass == UWidgetAnimation::StaticClass());
		TestFalse(TEXT("Unbound"), Unbound->bIsBound);

		UWidgetAnimation* Animation = NewObject<UWidgetAnimation>(Blueprint, FName(TEXT("IntroAnim")), RF_Transactional);
		Animation->MovieScene = NewObject<UMovieScene>(Animation, FName(TEXT("IntroAnim")), RF_Transactional);
		Blueprint->Animations.Add(Animation);

		const TArray<FUMGBindWidgetRequirement> After = Subsystem->GetBindWidgetRequirements(Blueprint);
		const FUMGBindWidgetRequirement* Bound = BindWidgetTest::FindRequirement(After, TEXT("IntroAnim"));
		if (!TestNotNull(TEXT("IntroAnim after"), Bound))
		{
			return;
		}
		TestTrue(TEXT("Bound"), Bound->bIsBound);
		TestTrue(TEXT("Correct class"), Bound->bIsCorrectClass);
	});

	It("Returns no requirements for a parent class without BindWidget properties", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("BindNone"), UVerticalBox::StaticClass(), UUserWidget::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		TestEqual(TEXT("Requirement count"), UWidgetBlueprintEditorSubsystem::Get()->GetBindWidgetRequirements(Blueprint).Num(), 0);
	});

	It("Raises no script error on a valid call", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(
			TEXT("BindScriptOk"), UVerticalBox::StaticClass(), UUMGEditorTestWidgetWithBindings::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UE::UMGEditor::Tests::FScriptCall Call(UWidgetBlueprintEditorSubsystem::Get(), TEXT("GetBindWidgetRequirements"));
		Call.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		TestEqual(TEXT("Errors"), Call.CallAndCaptureErrors(), FString());
		TestEqual(TEXT("Result count"), Call.Param<TArray<FUMGBindWidgetRequirement>>(TEXT("ReturnValue")).Num(), 3);
	});

	It("Raises a script error for a null blueprint", [this]()
	{
		UE::UMGEditor::Tests::FScriptCall Call(UWidgetBlueprintEditorSubsystem::Get(), TEXT("GetBindWidgetRequirements"));
		Call.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = nullptr;
		TestEqual(TEXT("Error"), Call.CallAndCaptureErrors(), FString(TEXT("GetBindWidgetRequirements: WidgetBlueprint is required.")));
		TestEqual(TEXT("Result count"), Call.Param<TArray<FUMGBindWidgetRequirement>>(TEXT("ReturnValue")).Num(), 0);
	});
}

// ============================================================================
// BindToEventProperty
// ============================================================================

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_BindToEventProperty,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.BindToEventProperty", UE::UMGEditor::Tests::Flags)
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_BindToEventProperty)

void FWidgetBlueprintEditorSubsystemSpec_BindToEventProperty::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	// bShouldJumpToNode == true is not covered: it opens the Blueprint editor UI.

	It("rejects missing inputs with the documented messages", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("BindInputs"));
		FText Error;
		TestFalse(TEXT("null blueprint"), UWidgetBlueprintEditorSubsystem::BindToEventProperty(nullptr, FName("OnClicked"), FName("Button"), UButton::StaticClass(), false, Error));
		TestEqual(TEXT("null blueprint error"), Error.ToString(), TEXT("BindToEventProperty: WidgetBlueprint is required."));
		TestFalse(TEXT("None event"), UWidgetBlueprintEditorSubsystem::BindToEventProperty(Blueprint, NAME_None, FName("Button"), UButton::StaticClass(), false, Error));
		TestEqual(TEXT("names error"), Error.ToString(), TEXT("BindToEventProperty: EventName and PropertyName are required."));
		Error = FText::GetEmpty();
		TestFalse(TEXT("None property"), UWidgetBlueprintEditorSubsystem::BindToEventProperty(Blueprint, FName("OnClicked"), NAME_None, UButton::StaticClass(), false, Error));
		TestEqual(TEXT("names error again"), Error.ToString(), TEXT("BindToEventProperty: EventName and PropertyName are required."));
		TestFalse(TEXT("null class"), UWidgetBlueprintEditorSubsystem::BindToEventProperty(Blueprint, FName("OnClicked"), FName("Button"), nullptr, false, Error));
		TestEqual(TEXT("null class error"), Error.ToString(), TEXT("BindToEventProperty: a valid PropertyClass for the widget is required."));
	});

	It("rejects an unknown widget variable and an unknown event", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("BindMissing"));
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		UWidget* Button = OpTest::AddNamed(Blueprint, UButton::StaticClass(), TEXT("MyButton"), Root);
		OpTest::Utils()->ToggleWidgetAsVariable(Blueprint, Button, true);
		FKismetEditorUtilities::CompileBlueprint(Blueprint);

		FText Error;
		TestFalse(TEXT("unknown variable"), UWidgetBlueprintEditorSubsystem::BindToEventProperty(Blueprint, FName("OnClicked"), FName("Nope"), UButton::StaticClass(), false, Error));
		TestEqual(TEXT("unknown variable error"), Error.ToString(),
			FString::Printf(TEXT("BindToEventProperty: Failed to find widget variable named 'Nope' in widget blueprint '%s'."), *Blueprint->GetName()));
		TestFalse(TEXT("unknown event"), UWidgetBlueprintEditorSubsystem::BindToEventProperty(Blueprint, FName("OnNothing"), FName("MyButton"), UButton::StaticClass(), false, Error));
		TestEqual(TEXT("unknown event error"), Error.ToString(),
			FString::Printf(TEXT("BindToEventProperty: An event named 'OnNothing' must exist on widget 'MyButton' in widget blueprint '%s'."), *Blueprint->GetName()));
	});

	It("binds an event once and reports a duplicate bind", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("BindHappy"));
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		UWidget* Button = OpTest::AddNamed(Blueprint, UButton::StaticClass(), TEXT("MyButton"), Root);
		OpTest::Utils()->ToggleWidgetAsVariable(Blueprint, Button, true);
		FKismetEditorUtilities::CompileBlueprint(Blueprint);
		OpTest::ResetUndo();

		const OpTest::FUndoProbe Probe;
		FText Error;
		TestTrue(TEXT("first bind"), UWidgetBlueprintEditorSubsystem::BindToEventProperty(Blueprint, FName("OnClicked"), FName("MyButton"), UButton::StaticClass(), false, Error));
		TestNotNull(TEXT("bound event node"), FKismetEditorUtilities::FindBoundEventForComponent(Blueprint, FName("OnClicked"), FName("MyButton")));
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 1);

		TestFalse(TEXT("second bind"), UWidgetBlueprintEditorSubsystem::BindToEventProperty(Blueprint, FName("OnClicked"), FName("MyButton"), UButton::StaticClass(), false, Error));
		TestEqual(TEXT("duplicate error"), Error.ToString(),
			FString::Printf(TEXT("BindToEventProperty: The event 'OnClicked' is already bound on widget 'MyButton' in widget blueprint '%s'."), *Blueprint->GetName()));
		TestEqual(TEXT("duplicate adds no undo entry"), Probe.NewEntries(), 1);
	});
}

// ============================================================================
// WrapWidgets
// ============================================================================

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_WrapWidgets,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.WrapWidgets", UE::UMGEditor::Tests::Flags)
	UWidgetBlueprint* Blueprint = nullptr;
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_WrapWidgets)

void FWidgetBlueprintEditorSubsystemSpec_WrapWidgets::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	// Root(Canvas)( A, B, Area(ExpandableArea)(Header=H) )
	BeforeEach([this]()
	{
		Blueprint = OpTest::CreateBlueprint(TEXT("Wrap"));
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("A"), Root);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("B"), Root);
		UWidget* Area = OpTest::AddNamed(Blueprint, UExpandableArea::StaticClass(), TEXT("Area"), Root);
		OpTest::AddToSlot(Blueprint, Area, FName("Header"), UTextBlock::StaticClass(), TEXT("H"));
		OpTest::ResetUndo();
	});

	AfterEach([this]()
	{
		Blueprint = nullptr;
	});

	It("wraps a selected descendant under an unselected panel only with its selected ancestor", [this]()
	{
		UWidget* Root = OpTest::Find(Blueprint, TEXT("Root"));
		UWidget* Mid = OpTest::AddNamed(Blueprint, UVerticalBox::StaticClass(), TEXT("Mid"), Root);
		UWidget* Inner = OpTest::AddNamed(Blueprint, UVerticalBox::StaticClass(), TEXT("Inner"), Mid);
		UWidget* Deep = OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Deep"), Inner);

		TArray<UWidget*> Wrappers = OpTest::Wrap(Blueprint, { Mid, Deep }, UOverlay::StaticClass());
		TestEqual(TEXT("one wrapper, around the ancestor only"), Wrappers.Num(), 1);
		if (Wrappers.Num() == 1)
		{
			TestTrue(TEXT("the ancestor is wrapped"), Mid->GetParent() == Wrappers[0]);
			TestTrue(TEXT("the descendant keeps its parent"), Deep->GetParent() == Inner);
		}
	});

	It("returns nothing for an abstract wrapper class and leaves the tree unchanged", [this]()
	{
		// UPanelWidget is abstract: the wrapper template cannot create it, so the wrap must be refused up front.
		UWidget* A = OpTest::Find(Blueprint, TEXT("A"));
		if (!TestNotNull(TEXT("fixture widget A"), A))
		{
			return;
		}
		const FString Before = OpTest::DescribeTree(Blueprint);
		const OpTest::FUndoProbe Probe;
		TestEqual(TEXT("abstract class"), OpTest::Wrap(Blueprint, { A }, UPanelWidget::StaticClass()).Num(), 0);
		TestEqual(TEXT("tree unchanged"), OpTest::DescribeTree(Blueprint), Before);
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 0);
	});

	It("returns nothing for a null blueprint, a null class or an empty list", [this]()
	{
		const OpTest::FUndoProbe Probe;
		UWidget* A = OpTest::Find(Blueprint, TEXT("A"));
		TestEqual(TEXT("null blueprint"), OpTest::Wrap(nullptr, { A }, UVerticalBox::StaticClass()).Num(), 0);
		TestEqual(TEXT("null class"), OpTest::Wrap(Blueprint, { A }, nullptr).Num(), 0);
		TestEqual(TEXT("empty list"), OpTest::Wrap(Blueprint, {}, UVerticalBox::StaticClass()).Num(), 0);
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 0);
	});

	It("wraps a child of a panel in one undo entry and undo unwraps it", [this]()
	{
		const FString Before = OpTest::DescribeTree(Blueprint);
		const OpTest::FUndoProbe Probe;
		TArray<UWidget*> Wrappers = OpTest::Wrap(Blueprint, { OpTest::Find(Blueprint, TEXT("A")) }, UVerticalBox::StaticClass());
		TestEqual(TEXT("wrapper count"), Wrappers.Num(), 1);
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 1);
		if (Wrappers.Num() == 1)
		{
			TestTrue(TEXT("wrapper class"), Wrappers[0]->GetClass() == UVerticalBox::StaticClass());
			TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), FString::Printf(TEXT("Root(%s(A),B,Area(Header=H))"), *Wrappers[0]->GetName()));
			TestTrue(TEXT("child slot type follows the wrapper"), OpTest::Find(Blueprint, TEXT("A"))->Slot->IsA<UVerticalBoxSlot>());
		}
		TestTrue(TEXT("undo"), GEditor->UndoTransaction());
		TestEqual(TEXT("restored"), OpTest::DescribeTree(Blueprint), Before);
	});

	It("shares one wrapper between siblings while it can take more children", [this]()
	{
		const FString Before = OpTest::DescribeTree(Blueprint);
		TArray<UWidget*> Wrappers = OpTest::Wrap(Blueprint, { OpTest::Find(Blueprint, TEXT("A")), OpTest::Find(Blueprint, TEXT("B")) }, UVerticalBox::StaticClass());
		TestEqual(TEXT("wrapper count"), Wrappers.Num(), 1);
		if (Wrappers.Num() == 1)
		{
			UPanelWidget* Wrapper = Cast<UPanelWidget>(Wrappers[0]);
			TestEqual(TEXT("wrapper children"), Wrapper ? Wrapper->GetChildrenCount() : -1, 2);
			TestEqual(TEXT("root children"), OpTest::FindPanel(Blueprint, TEXT("Root"))->GetChildrenCount(), 2);
		}
		TestTrue(TEXT("undo"), GEditor->UndoTransaction());
		TestEqual(TEXT("restored"), OpTest::DescribeTree(Blueprint), Before);
	});

	It("makes one wrapper per widget when the wrapper class holds a single child", [this]()
	{
		TArray<UWidget*> Wrappers = OpTest::Wrap(Blueprint, { OpTest::Find(Blueprint, TEXT("A")), OpTest::Find(Blueprint, TEXT("B")) }, UBorder::StaticClass());
		TestEqual(TEXT("wrapper count"), Wrappers.Num(), 2);
		TestEqual(TEXT("root children"), OpTest::FindPanel(Blueprint, TEXT("Root"))->GetChildrenCount(), 3);
	});

	It("wraps only the outermost of a selected widget and its own descendant", [this]()
	{
		UWidget* Root = Blueprint->WidgetTree->RootWidget;
		UWidget* Branch = OpTest::AddNamed(Blueprint, UVerticalBox::StaticClass(), TEXT("Branch"), Root);
		UWidget* Leaf = OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Leaf"), Branch);
		TArray<UWidget*> Wrappers = OpTest::Wrap(Blueprint, { Branch, Leaf }, UOverlay::StaticClass());
		TestEqual(TEXT("wrapper count"), Wrappers.Num(), 1);
		if (Wrappers.Num() == 1)
		{
			TestTrue(TEXT("branch is inside the wrapper"), Branch->GetParent() == Wrappers[0]);
			TestTrue(TEXT("leaf stays under the branch"), Leaf->GetParent() == Branch);
		}
	});

	It("wraps the root widget", [this]()
	{
		UWidget* OldRoot = Blueprint->WidgetTree->RootWidget;
		const OpTest::FUndoProbe Probe;
		TArray<UWidget*> Wrappers = OpTest::Wrap(Blueprint, { OldRoot }, UOverlay::StaticClass());
		TestEqual(TEXT("wrapper count"), Wrappers.Num(), 1);
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 1);
		if (Wrappers.Num() == 1)
		{
			TestTrue(TEXT("new root"), Blueprint->WidgetTree->RootWidget == Wrappers[0]);
			TestTrue(TEXT("old root nested"), OldRoot->GetParent() == Wrappers[0]);
		}
		TestTrue(TEXT("undo"), GEditor->UndoTransaction());
		TestTrue(TEXT("old root back"), Blueprint->WidgetTree->RootWidget == OldRoot);
	});

	It("wraps named slot content inside the slot", [this]()
	{
		const FString Before = OpTest::DescribeTree(Blueprint);
		UWidget* Header = OpTest::Find(Blueprint, TEXT("H"));
		TArray<UWidget*> Wrappers = OpTest::Wrap(Blueprint, { Header }, UOverlay::StaticClass());
		TestEqual(TEXT("wrapper count"), Wrappers.Num(), 1);
		if (Wrappers.Num() == 1)
		{
			TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), FString::Printf(TEXT("Root(A,B,Area(Header=%s(H)))"), *Wrappers[0]->GetName()));
		}
		TestTrue(TEXT("undo"), GEditor->UndoTransaction());
		TestEqual(TEXT("restored"), OpTest::DescribeTree(Blueprint), Before);
	});

	It("skips a widget that is not attached to the tree", [this]()
	{
		UWidget* Orphan = Blueprint->WidgetTree->ConstructWidget<UWidget>(UTextBlock::StaticClass(), FName("Orphan"));
		const FString Before = OpTest::DescribeTree(Blueprint);
		TArray<UWidget*> Wrappers = OpTest::Wrap(Blueprint, { Orphan }, UOverlay::StaticClass());
		TestEqual(TEXT("wrapper count"), Wrappers.Num(), 0);
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), Before);
	});

	It("rejects a widget from another blueprint without modifying either blueprint", [this]()
	{
		UWidgetBlueprint* Other = OpTest::CreateBlueprint(TEXT("WrapOther"));
		UWidget* OtherRoot = OpTest::AddNamed(Other, UCanvasPanel::StaticClass(), TEXT("OtherRoot"), nullptr);
		UWidget* Guest = OpTest::AddNamed(Other, UTextBlock::StaticClass(), TEXT("B"), OtherRoot);
		const FString Before = OpTest::DescribeTree(Blueprint);
		Blueprint->GetPackage()->SetDirtyFlag(false);
		Other->GetPackage()->SetDirtyFlag(false);
		OpTest::ResetUndo();
		const OpTest::FUndoProbe Probe;

		TArray<UWidget*> Wrappers = OpTest::Wrap(Blueprint, { OpTest::Find(Blueprint, TEXT("A")), Guest }, UBorder::StaticClass());
		TestEqual(TEXT("wrapper count"), Wrappers.Num(), 0);
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), Before);
		TestEqual(TEXT("other tree"), OpTest::DescribeTree(Other), TEXT("OtherRoot(B)"));
		TestFalse(TEXT("blueprint package dirty"), Blueprint->GetPackage()->IsDirty());
		TestFalse(TEXT("other package dirty"), Other->GetPackage()->IsDirty());
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 0);
	});

	It("rejects a null widget", [this]()
	{
		const FString Before = OpTest::DescribeTree(Blueprint);
		const OpTest::FUndoProbe Probe;
		TArray<UWidget*> Wrappers = OpTest::Wrap(Blueprint, { OpTest::Find(Blueprint, TEXT("A")), nullptr }, UBorder::StaticClass());
		TestEqual(TEXT("wrapper count"), Wrappers.Num(), 0);
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), Before);
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 0);
	});
}

// ============================================================================
// Widget animations
// ============================================================================

namespace UE::UMGEditor::Tests::AnimationListPrivate
{
	/** Adds an animation the way the Animations tab's "+ Animation" button does. */
	inline UWidgetAnimation* AddAnimation(UWidgetBlueprint* Blueprint, const TCHAR* Name)
	{
		UWidgetAnimation* Animation = UWidgetBlueprintEditorSubsystem::ConstructWidgetAnimation(Blueprint, FName(Name), 1.0f);
		UWidgetBlueprintEditorSubsystem::AddWidgetAnimation(Blueprint, Animation);
		return Animation;
	}

	/** The animation names in list order, joined with commas. */
	inline FString DescribeOrder(const UWidgetBlueprint* Blueprint)
	{
		TArray<FString> Names;
		for (const UWidgetAnimation* Animation : Blueprint->Animations)
		{
			Names.Add(Animation->GetName());
		}
		return FString::Join(Names, TEXT(","));
	}
}

namespace AnimationListTest = UE::UMGEditor::Tests::AnimationListPrivate;

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_AnimationList,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.AnimationList", UE::UMGEditor::Tests::Flags)
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_AnimationList)

void FWidgetBlueprintEditorSubsystemSpec_AnimationList::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	It("Duplicates an animation into a uniquely named copy at the end of the list", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AnimDuplicate"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UWidgetAnimation* Fade = AnimationListTest::AddAnimation(Blueprint, TEXT("Fade"));
		AnimationListTest::AddAnimation(Blueprint, TEXT("Slide"));
		Fade->MovieScene->SetDisplayRate(FFrameRate(48, 1));

		UWidgetBlueprintEditorSubsystem* Subsystem = UWidgetBlueprintEditorSubsystem::Get();
		UWidgetAnimation* First = Subsystem->DuplicateWidgetAnimation(Blueprint, Fade);
		UWidgetAnimation* Second = Subsystem->DuplicateWidgetAnimation(Blueprint, Fade);
		if (!TestNotNull(TEXT("First copy"), First) || !TestNotNull(TEXT("Second copy"), Second))
		{
			return;
		}

		TestEqual(TEXT("Order"), AnimationListTest::DescribeOrder(Blueprint),
			FString::Printf(TEXT("Fade,Slide,%s,%s"), *First->GetName(), *Second->GetName()));
		TestNotEqual(TEXT("Copies have distinct names"), First->GetName(), Second->GetName());
		TestTrue(TEXT("Copy is outered to the blueprint"), First->GetOuter() == Blueprint);
		TestEqual(TEXT("Copy display label"), First->GetDisplayLabel(), First->GetName());
		TestEqual(TEXT("Copy movie scene name"), First->MovieScene->GetName(), First->GetName());
		TestTrue(TEXT("Copy has its own movie scene"), First->MovieScene != Fade->MovieScene && First->MovieScene->GetOuter() == First);
		TestTrue(TEXT("Copy keeps the source settings"), First->MovieScene->GetDisplayRate() == FFrameRate(48, 1));
		TestEqual(TEXT("Source name"), Fade->GetName(), FString(TEXT("Fade")));
	});

	It("Moves an animation to the requested index in one undoable step", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AnimMove"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UWidgetAnimation* A = AnimationListTest::AddAnimation(Blueprint, TEXT("A"));
		AnimationListTest::AddAnimation(Blueprint, TEXT("B"));
		UWidgetAnimation* C = AnimationListTest::AddAnimation(Blueprint, TEXT("C"));

		UWidgetBlueprintEditorSubsystem* Subsystem = UWidgetBlueprintEditorSubsystem::Get();
		GEditor->ResetTransaction(FText::GetEmpty());
		const int32 UndoBefore = OpTest::GetUndoQueueLength();

		TestTrue(TEXT("Move C to the front"), Subsystem->MoveWidgetAnimation(Blueprint, C, 0));
		TestEqual(TEXT("After moving C to 0"), AnimationListTest::DescribeOrder(Blueprint), FString(TEXT("C,A,B")));
		TestEqual(TEXT("One undo entry"), OpTest::GetUndoQueueLength() - UndoBefore, 1);

		TestTrue(TEXT("Move A to the end"), Subsystem->MoveWidgetAnimation(Blueprint, A, 2));
		TestEqual(TEXT("After moving A to 2"), AnimationListTest::DescribeOrder(Blueprint), FString(TEXT("C,B,A")));

		TestTrue(TEXT("Move to the current index"), Subsystem->MoveWidgetAnimation(Blueprint, A, 2));
		TestEqual(TEXT("No undo entry for a no-op move"), OpTest::GetUndoQueueLength() - UndoBefore, 2);

		GEditor->UndoTransaction();
		TestEqual(TEXT("After undo"), AnimationListTest::DescribeOrder(Blueprint), FString(TEXT("C,A,B")));
	});

	It("Raises no script error on valid calls", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AnimScriptOk"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}
		UWidgetAnimation* A = AnimationListTest::AddAnimation(Blueprint, TEXT("A"));

		UE::UMGEditor::Tests::FScriptCall Duplicate(UWidgetBlueprintEditorSubsystem::Get(), TEXT("DuplicateWidgetAnimation"));
		Duplicate.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		Duplicate.Param<UWidgetAnimation*>(TEXT("Animation")) = A;
		TestEqual(TEXT("DuplicateWidgetAnimation errors"), Duplicate.CallAndCaptureErrors(), FString());
		TestNotNull(TEXT("DuplicateWidgetAnimation result"), Duplicate.Param<UWidgetAnimation*>(TEXT("ReturnValue")));

		UE::UMGEditor::Tests::FScriptCall Move(UWidgetBlueprintEditorSubsystem::Get(), TEXT("MoveWidgetAnimation"));
		Move.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		Move.Param<UWidgetAnimation*>(TEXT("Animation")) = A;
		Move.Param<int32>(TEXT("NewIndex")) = 1;
		TestEqual(TEXT("MoveWidgetAnimation errors"), Move.CallAndCaptureErrors(), FString());
		TestTrue(TEXT("MoveWidgetAnimation result"), Move.Param<bool>(TEXT("ReturnValue")));
	});

	It("Raises a script error for a null blueprint or animation", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AnimNull"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}
		UWidgetAnimation* A = AnimationListTest::AddAnimation(Blueprint, TEXT("A"));

		for (const FName FunctionName : { FName(TEXT("DuplicateWidgetAnimation")), FName(TEXT("MoveWidgetAnimation")) })
		{
			UE::UMGEditor::Tests::FScriptCall NullBlueprint(UWidgetBlueprintEditorSubsystem::Get(), FunctionName);
			NullBlueprint.Param<UWidgetAnimation*>(TEXT("Animation")) = A;
			TestEqual(FunctionName.ToString() + TEXT(" null blueprint"), NullBlueprint.CallAndCaptureErrors(),
				FunctionName.ToString() + TEXT(": WidgetBlueprint and Animation are required."));

			UE::UMGEditor::Tests::FScriptCall NullAnimation(UWidgetBlueprintEditorSubsystem::Get(), FunctionName);
			NullAnimation.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
			TestEqual(FunctionName.ToString() + TEXT(" null animation"), NullAnimation.CallAndCaptureErrors(),
				FunctionName.ToString() + TEXT(": WidgetBlueprint and Animation are required."));
		}
		TestEqual(TEXT("Animations unchanged"), Blueprint->Animations.Num(), 1);
	});

	It("Raises a script error and changes nothing for an animation of another blueprint", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AnimOwner"));
		UWidgetBlueprint* OtherBlueprint = OpTest::CreateBlueprint(TEXT("AnimOther"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint) || !TestNotNull(TEXT("OtherBlueprint"), OtherBlueprint))
		{
			return;
		}
		AnimationListTest::AddAnimation(Blueprint, TEXT("Mine"));
		UWidgetAnimation* Foreign = AnimationListTest::AddAnimation(OtherBlueprint, TEXT("Foreign"));

		UE::UMGEditor::Tests::FScriptCall Duplicate(UWidgetBlueprintEditorSubsystem::Get(), TEXT("DuplicateWidgetAnimation"));
		Duplicate.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		Duplicate.Param<UWidgetAnimation*>(TEXT("Animation")) = Foreign;
		TestEqual(TEXT("Error"), Duplicate.CallAndCaptureErrors(),
			FString::Printf(TEXT("DuplicateWidgetAnimation: 'Foreign' is not an animation of '%s'."), *Blueprint->GetName()));
		TestEqual(TEXT("Order unchanged"), AnimationListTest::DescribeOrder(Blueprint), FString(TEXT("Mine")));
	});

	It("Raises a script error and changes nothing for an index out of range", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AnimRange"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}
		UWidgetAnimation* A = AnimationListTest::AddAnimation(Blueprint, TEXT("A"));
		AnimationListTest::AddAnimation(Blueprint, TEXT("B"));

		for (const int32 BadIndex : { -1, 2 })
		{
			UE::UMGEditor::Tests::FScriptCall Move(UWidgetBlueprintEditorSubsystem::Get(), TEXT("MoveWidgetAnimation"));
			Move.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
			Move.Param<UWidgetAnimation*>(TEXT("Animation")) = A;
			Move.Param<int32>(TEXT("NewIndex")) = BadIndex;
			TestEqual(FString::Printf(TEXT("Index %d"), BadIndex), Move.CallAndCaptureErrors(),
				FString::Printf(TEXT("MoveWidgetAnimation: NewIndex %d is out of range [0, 1]."), BadIndex));
			TestFalse(FString::Printf(TEXT("Index %d result"), BadIndex), Move.Param<bool>(TEXT("ReturnValue")));
		}
		TestEqual(TEXT("Order unchanged"), AnimationListTest::DescribeOrder(Blueprint), FString(TEXT("A,B")));
	});
}

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_Animations,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.Animations", UE::UMGEditor::Tests::Flags)
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_Animations)

void FWidgetBlueprintEditorSubsystemSpec_Animations::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	It("Raises a script error for every required argument left null", [this]()
	{
		const TPair<const TCHAR*, const TCHAR*> Cases[] =
		{
			{ TEXT("CreateWidgetAnimation"), TEXT("WidgetBlueprint is required.") },
			{ TEXT("ListWidgetAnimations"), TEXT("WidgetBlueprint is required.") },
			{ TEXT("FindWidgetAnimation"), TEXT("WidgetBlueprint is required.") },
			{ TEXT("RenameWidgetAnimation"), TEXT("WidgetBlueprint and Animation are required.") },
			{ TEXT("SetWidgetAnimationDisplayLabel"), TEXT("Animation is required.") },
			{ TEXT("SetWidgetAnimationLength"), TEXT("Animation is required.") },
			{ TEXT("RemoveWidgetAnimation"), TEXT("WidgetBlueprint and Animation are required.") },
			{ TEXT("AddWidgetToAnimation"), TEXT("WidgetBlueprint, Animation and ObjectToBind are required.") },
			{ TEXT("GetWidgetAnimationBindings"), TEXT("Animation is required.") },
			{ TEXT("RemoveWidgetBinding"), TEXT("Animation is required.") },
			{ TEXT("GetWidgetAnimationBindingInfos"), TEXT("WidgetBlueprint and Animation are required.") },
			{ TEXT("GetTransformMask2D"), TEXT("Section is required.") },
			{ TEXT("SetTransformMask2D"), TEXT("Section is required.") },
			{ TEXT("SetWidgetMaterialTrackBrushPropertyPath"), TEXT("Track is required.") },
			{ TEXT("GetWidgetMaterialTrackBrushPropertyPath"), TEXT("Track is required.") },
		};

		for (const TPair<const TCHAR*, const TCHAR*>& Case : Cases)
		{
			UE::UMGEditor::Tests::FScriptCall Call(UWidgetBlueprintEditorSubsystem::Get(), Case.Key);
			TestEqual(Case.Key, Call.CallAndCaptureErrors(), FString::Printf(TEXT("%s: %s"), Case.Key, Case.Value));
		}
	});

	Describe("CreateWidgetAnimation", [this]()
	{
		It("Creates the animation the Animations tab creates, in one undo step", [this]()
		{
			UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AnimCreate"));
			if (!TestNotNull(TEXT("Blueprint"), Blueprint))
			{
				return;
			}

			OpTest::ResetUndo();
			const OpTest::FUndoProbe Undo;
			const FWidgetAnimationInfo Info = OpTest::Utils()->CreateWidgetAnimation(Blueprint, TEXT("Fade"), 2.0f);
			UWidgetAnimation* Animation = Info.Animation;
			if (!TestNotNull(TEXT("Animation"), Animation))
			{
				return;
			}

			TestEqual(TEXT("Order"), AnimationListTest::DescribeOrder(Blueprint), FString(TEXT("Fade")));
			TestEqual(TEXT("Display label"), Info.DisplayLabel, FString(TEXT("Fade")));
			TestEqual(TEXT("Movie scene name"), Animation->MovieScene->GetName(), FString(TEXT("Fade")));
			TestEqual(TEXT("Length"), Info.LengthSeconds, 2.0f, 0.001f);
			TestTrue(TEXT("Project frame rate"),
				Animation->MovieScene->GetDisplayRate() == FFrameRate(GetDefault<UUMGEditorProjectSettings>()->DefaultWidgetAnimationFrameRate, 1));
			TestTrue(TEXT("Variable GUID"), Blueprint->WidgetVariableNameToGuidMap.Contains(TEXT("Fade")));
			TestEqual(TEXT("One undo entry"), Undo.NewEntries(), 1);

			GEditor->UndoTransaction();
			TestEqual(TEXT("After undo"), AnimationListTest::DescribeOrder(Blueprint), FString());
		});

		It("Rejects a name used by an animation, a widget or a function, or with invalid characters", [this]()
		{
			UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AnimCreateNames"));
			if (!TestNotNull(TEXT("Blueprint"), Blueprint) || !TestNotNull(TEXT("Root"), OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr)))
			{
				return;
			}
			AnimationListTest::AddAnimation(Blueprint, TEXT("Fade"));

			const TPair<const TCHAR*, const TCHAR*> Cases[] =
			{
				{ TEXT("Fade"), TEXT("CreateWidgetAnimation: An animation with this name already exists") },
				{ TEXT("Root"), TEXT("CreateWidgetAnimation: A widget with this name already exists") },
				{ TEXT("RemoveFromParent"), TEXT("CreateWidgetAnimation: A function with this name already exists") },
				{ TEXT("Bad Name"), TEXT("CreateWidgetAnimation: The object name may not contain the following characters:   ") },
			};

			for (const TPair<const TCHAR*, const TCHAR*>& Case : Cases)
			{
				UE::UMGEditor::Tests::FScriptCall Create(OpTest::Utils(), TEXT("CreateWidgetAnimation"));
				Create.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
				Create.Param<FName>(TEXT("AnimationName")) = Case.Key;
				Create.Param<float>(TEXT("LengthSeconds")) = 1.0f;
				TestEqual(Case.Key, Create.CallAndCaptureErrors(), FString(Case.Value));
			}
			TestEqual(TEXT("Order unchanged"), AnimationListTest::DescribeOrder(Blueprint), FString(TEXT("Fade")));
		});

		It("Rejects a missing name and a length that is not positive", [this]()
		{
			UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AnimCreateArgs"));
			if (!TestNotNull(TEXT("Blueprint"), Blueprint))
			{
				return;
			}

			UE::UMGEditor::Tests::FScriptCall NoName(OpTest::Utils(), TEXT("CreateWidgetAnimation"));
			NoName.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
			NoName.Param<float>(TEXT("LengthSeconds")) = 1.0f;
			TestEqual(TEXT("No name"), NoName.CallAndCaptureErrors(), FString(TEXT("CreateWidgetAnimation: AnimationName is required.")));

			for (const float BadLength : { 0.0f, -1.0f })
			{
				UE::UMGEditor::Tests::FScriptCall Create(OpTest::Utils(), TEXT("CreateWidgetAnimation"));
				Create.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
				Create.Param<FName>(TEXT("AnimationName")) = TEXT("Fade");
				Create.Param<float>(TEXT("LengthSeconds")) = BadLength;
				TestEqual(FString::Printf(TEXT("Length %f"), BadLength), Create.CallAndCaptureErrors(),
					FString(TEXT("CreateWidgetAnimation: LengthSeconds must be finite and > 0.")));
			}
			TestEqual(TEXT("No animation"), Blueprint->Animations.Num(), 0);
		});
	});

	Describe("RenameWidgetAnimation", [this]()
	{
		It("Renames the animation, its movie scene and its label and keeps its variable GUID, in one undo step", [this]()
		{
			UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AnimRename"));
			if (!TestNotNull(TEXT("Blueprint"), Blueprint))
			{
				return;
			}
			UWidgetAnimation* Animation = AnimationListTest::AddAnimation(Blueprint, TEXT("Fade"));
			const FGuid VariableGuid = Blueprint->WidgetVariableNameToGuidMap.FindRef(TEXT("Fade"));

			OpTest::ResetUndo();
			const OpTest::FUndoProbe Undo;
			TestTrue(TEXT("Rename"), OpTest::Utils()->RenameWidgetAnimation(Blueprint, Animation, TEXT("FadeIn")));
			TestEqual(TEXT("Name"), Animation->GetName(), FString(TEXT("FadeIn")));
			TestEqual(TEXT("Movie scene name"), Animation->MovieScene->GetName(), FString(TEXT("FadeIn")));
			TestEqual(TEXT("Display label"), Animation->GetDisplayLabel(), FString(TEXT("FadeIn")));
			TestEqual(TEXT("Variable GUID moved to the new name"), Blueprint->WidgetVariableNameToGuidMap.FindRef(TEXT("FadeIn")), VariableGuid);
			TestFalse(TEXT("Old variable name"), Blueprint->WidgetVariableNameToGuidMap.Contains(TEXT("Fade")));
			TestEqual(TEXT("One undo entry"), Undo.NewEntries(), 1);

			GEditor->UndoTransaction();
			TestEqual(TEXT("Name after undo"), Animation->GetName(), FString(TEXT("Fade")));
			TestTrue(TEXT("Variable name after undo"), Blueprint->WidgetVariableNameToGuidMap.Contains(TEXT("Fade")));
		});

		It("Raises a script error and changes nothing for a taken name or an animation of another blueprint", [this]()
		{
			UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AnimRenameBad"));
			UWidgetBlueprint* OtherBlueprint = OpTest::CreateBlueprint(TEXT("AnimRenameOther"));
			if (!TestNotNull(TEXT("Blueprint"), Blueprint) || !TestNotNull(TEXT("OtherBlueprint"), OtherBlueprint))
			{
				return;
			}
			UWidgetAnimation* A = AnimationListTest::AddAnimation(Blueprint, TEXT("A"));
			AnimationListTest::AddAnimation(Blueprint, TEXT("B"));
			UWidgetAnimation* Foreign = AnimationListTest::AddAnimation(OtherBlueprint, TEXT("Foreign"));

			UE::UMGEditor::Tests::FScriptCall Taken(OpTest::Utils(), TEXT("RenameWidgetAnimation"));
			Taken.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
			Taken.Param<UWidgetAnimation*>(TEXT("Animation")) = A;
			Taken.Param<FName>(TEXT("NewName")) = TEXT("B");
			TestEqual(TEXT("Taken name"), Taken.CallAndCaptureErrors(), FString(TEXT("RenameWidgetAnimation: An animation with this name already exists")));

			UE::UMGEditor::Tests::FScriptCall Other(OpTest::Utils(), TEXT("RenameWidgetAnimation"));
			Other.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
			Other.Param<UWidgetAnimation*>(TEXT("Animation")) = Foreign;
			Other.Param<FName>(TEXT("NewName")) = TEXT("C");
			TestEqual(TEXT("Other blueprint"), Other.CallAndCaptureErrors(),
				FString::Printf(TEXT("RenameWidgetAnimation: 'Foreign' is not an animation of '%s'."), *Blueprint->GetName()));

			TestEqual(TEXT("Names unchanged"), AnimationListTest::DescribeOrder(Blueprint), FString(TEXT("A,B")));
			TestEqual(TEXT("Foreign name unchanged"), Foreign->GetName(), FString(TEXT("Foreign")));
		});
	});

	Describe("RemoveWidgetAnimation", [this]()
	{
		It("Removes the animation and frees its name", [this]()
		{
			UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AnimRemove"));
			if (!TestNotNull(TEXT("Blueprint"), Blueprint))
			{
				return;
			}
			UWidgetAnimation* Fade = AnimationListTest::AddAnimation(Blueprint, TEXT("Fade"));
			AnimationListTest::AddAnimation(Blueprint, TEXT("Slide"));

			TestTrue(TEXT("Remove"), OpTest::Utils()->RemoveWidgetAnimation(Blueprint, Fade));
			TestEqual(TEXT("Order"), AnimationListTest::DescribeOrder(Blueprint), FString(TEXT("Slide")));
			TestTrue(TEXT("Moved to the transient package"), Fade->GetOuter() == GetTransientPackage());
			TestFalse(TEXT("Variable name"), Blueprint->WidgetVariableNameToGuidMap.Contains(TEXT("Fade")));
			TestNotNull(TEXT("The name can be used again"), OpTest::Utils()->CreateWidgetAnimation(Blueprint, TEXT("Fade")).Animation.Get());
		});

		// Animations made by the former animation toolset are public, and assets keep the flag; renaming a public object can leave a redirector.
		It("Frees the name of a public animation without leaving a redirector", [this]()
		{
			UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AnimRemovePublic"));
			if (!TestNotNull(TEXT("Blueprint"), Blueprint))
			{
				return;
			}
			UWidgetAnimation* Fade = AnimationListTest::AddAnimation(Blueprint, TEXT("Fade"));
			Fade->SetFlags(RF_Public);

			TestTrue(TEXT("Remove"), OpTest::Utils()->RemoveWidgetAnimation(Blueprint, Fade));
			TestNull(TEXT("No redirector keeps the name"), FindObject<UObjectRedirector>(Blueprint, TEXT("Fade"), EFindObjectFlags::ExactClass));
			TestNotNull(TEXT("The name can be used again"), OpTest::Utils()->CreateWidgetAnimation(Blueprint, TEXT("Fade")).Animation.Get());
		});

		It("Frees the old name of a renamed public animation without leaving a redirector", [this]()
		{
			UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AnimRenamePublic"));
			if (!TestNotNull(TEXT("Blueprint"), Blueprint))
			{
				return;
			}
			UWidgetAnimation* Fade = AnimationListTest::AddAnimation(Blueprint, TEXT("Fade"));
			Fade->SetFlags(RF_Public);

			TestTrue(TEXT("Rename"), OpTest::Utils()->RenameWidgetAnimation(Blueprint, Fade, TEXT("FadeIn")));
			TestNull(TEXT("No redirector keeps the old name"), FindObject<UObjectRedirector>(Blueprint, TEXT("Fade"), EFindObjectFlags::ExactClass));
			TestNotNull(TEXT("The old name can be used again"), OpTest::Utils()->CreateWidgetAnimation(Blueprint, TEXT("Fade")).Animation.Get());
		});

		It("Frees a name still held by the redirector of an animation removed before", [this]()
		{
			UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AnimStaleRedirector"));
			if (!TestNotNull(TEXT("Blueprint"), Blueprint))
			{
				return;
			}
			// What removing a public animation used to leave in the asset.
			UWidgetAnimation* RemovedAnimation = NewObject<UWidgetAnimation>(GetTransientPackage());
			UObjectRedirector* StaleRedirector = NewObject<UObjectRedirector>(Blueprint, TEXT("Fade"), RF_Public | RF_Standalone);
			StaleRedirector->DestinationObject = RemovedAnimation;

			FText ErrorMessage;
			TestTrue(TEXT("The name verifies as free"), UWidgetBlueprintEditorSubsystem::VerifyWidgetAnimationRename(Blueprint, TEXT("Fade"), ErrorMessage));
			TestNotNull(TEXT("The name can be used"), OpTest::Utils()->CreateWidgetAnimation(Blueprint, TEXT("Fade")).Animation.Get());
			TestTrue(TEXT("The redirector left the blueprint"), StaleRedirector->GetOuter() == GetTransientPackage());
			TestFalse(TEXT("The redirector is no longer standalone"), StaleRedirector->HasAnyFlags(RF_Standalone));
		});

		It("Refreshes the animation list of an open editor and stops showing the animation", [this]()
		{
			if (GIsBuildMachine || !FApp::CanEverRender())
			{
				AddInfo(TEXT("Skipping: opening a Widget Blueprint editor requires an active editor UI."));
				return;
			}

			UAssetEditorSubsystem* AssetEditorSubsystem = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
			UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AnimRemoveOpen"));
			if (!TestNotNull(TEXT("Blueprint"), Blueprint))
			{
				return;
			}
			ON_SCOPE_EXIT { AssetEditorSubsystem->CloseAllEditorsForAsset(Blueprint); };

			UWidgetAnimation* Animation = AnimationListTest::AddAnimation(Blueprint, TEXT("Fade"));
			AssetEditorSubsystem->OpenEditorForAsset(Blueprint);
			FWidgetBlueprintEditor* Editor = static_cast<FWidgetBlueprintEditor*>(AssetEditorSubsystem->FindEditorForAsset(Blueprint, /*bFocusIfOpen=*/false));
			if (!TestNotNull(TEXT("Editor"), Editor))
			{
				return;
			}
			Editor->ChangeViewedAnimation(*Animation);

			int32 AnimationListUpdates = 0;
			const FDelegateHandle Handle = Editor->OnWidgetAnimationsUpdated.AddLambda([&AnimationListUpdates]() { ++AnimationListUpdates; });
			ON_SCOPE_EXIT { Editor->OnWidgetAnimationsUpdated.Remove(Handle); };

			TestTrue(TEXT("Remove"), OpTest::Utils()->RemoveWidgetAnimation(Blueprint, Animation));
			TestTrue(TEXT("Animation list told to refresh"), AnimationListUpdates > 0);
			TestTrue(TEXT("Editor shows no animation"), Editor->GetCurrentAnimation() == UWidgetAnimation::GetNullAnimation());
		});
	});

	Describe("GetWidgetAnimationBindingInfos", [this]()
	{
		It("Names the bound widget and flags a binding whose widget was removed", [this]()
		{
			UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AnimBindingInfos"));
			if (!TestNotNull(TEXT("Blueprint"), Blueprint))
			{
				return;
			}
			UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
			UWidget* Icon = OpTest::AddNamed(Blueprint, UImage::StaticClass(), TEXT("Icon"), Root);
			if (!TestNotNull(TEXT("Icon"), Icon))
			{
				return;
			}
			UWidgetAnimation* Animation = AnimationListTest::AddAnimation(Blueprint, TEXT("Fade"));
			const FMovieSceneBindingProxy Proxy = OpTest::Utils()->AddWidgetToAnimation(Blueprint, Animation, Icon);

			TArray<FWidgetAnimationBindingInfo> Infos = OpTest::Utils()->GetWidgetAnimationBindingInfos(Blueprint, Animation);
			if (TestEqual(TEXT("One binding"), Infos.Num(), 1))
			{
				TestEqual(TEXT("Binding id"), Infos[0].Binding.BindingID, Proxy.BindingID);
				if (TestEqual(TEXT("One widget"), Infos[0].WidgetNames.Num(), 1))
				{
					TestEqual(TEXT("Widget name"), Infos[0].WidgetNames[0], FName("Icon"));
				}
				TestFalse(TEXT("Not the root"), Infos[0].bIsRootWidget);
				TestTrue(TEXT("Widget exists"), Infos[0].bWidgetExists);
			}

			Blueprint->WidgetTree->RemoveWidget(Icon);
			Infos = OpTest::Utils()->GetWidgetAnimationBindingInfos(Blueprint, Animation);
			if (TestEqual(TEXT("The binding is still listed"), Infos.Num(), 1))
			{
				TestFalse(TEXT("Orphaned binding is flagged"), Infos[0].bWidgetExists);
			}
		});

		It("Flags a binding with no widget entry as not existing", [this]()
		{
			UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AnimBindingNoEntry"));
			if (!TestNotNull(TEXT("Blueprint"), Blueprint)
				|| !TestNotNull(TEXT("Root"), OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr)))
			{
				return;
			}
			UWidgetAnimation* Animation = AnimationListTest::AddAnimation(Blueprint, TEXT("Fade"));

			// A possessable named after the root widget but with no UMG binding entry resolves no widget.
			const FGuid PossessableGuid = Animation->GetMovieScene()->AddPossessable(TEXT("Root"), UCanvasPanel::StaticClass());
			const TArray<FWidgetAnimationBindingInfo> Infos = OpTest::Utils()->GetWidgetAnimationBindingInfos(Blueprint, Animation);
			if (TestEqual(TEXT("One binding"), Infos.Num(), 1))
			{
				TestEqual(TEXT("Binding id"), Infos[0].Binding.BindingID, PossessableGuid);
				TestTrue(TEXT("No widget names"), Infos[0].WidgetNames.IsEmpty());
				TestFalse(TEXT("A same-named widget does not make an entry-less binding live"), Infos[0].bWidgetExists);
			}
		});
	});

	Describe("2D transform section active channels", [this]()
	{
		It("SetTransformMask2D sets the active channels and GetTransformMask2D reads them back", [this]()
		{
			UMovieScene2DTransformSection* Section = NewObject<UMovieScene2DTransformSection>(GetTransientPackage());

			FWidgetAnimation2DTransformChannels Channels;
			Channels.bTranslationX = true;
			Channels.bRotation = true;
			Channels.bScaleY = true;
			TestTrue(TEXT("Set"), OpTest::Utils()->SetTransformMask2D(Section, Channels));

			const EMovieScene2DTransformChannel Expected = EMovieScene2DTransformChannel::TranslationX | EMovieScene2DTransformChannel::Rotation | EMovieScene2DTransformChannel::ScaleY;
			TestTrue(TEXT("Section mask"), Section->GetMask().GetChannels() == Expected);

			const FWidgetAnimation2DTransformChannels ReadBack = OpTest::Utils()->GetTransformMask2D(Section);
			TestTrue(TEXT("Translation X"), ReadBack.bTranslationX);
			TestFalse(TEXT("Translation Y"), ReadBack.bTranslationY);
			TestTrue(TEXT("Rotation"), ReadBack.bRotation);
			TestFalse(TEXT("Scale X"), ReadBack.bScaleX);
			TestTrue(TEXT("Scale Y"), ReadBack.bScaleY);
			TestFalse(TEXT("Shear X"), ReadBack.bShearX);
			TestFalse(TEXT("Shear Y"), ReadBack.bShearY);

			TestTrue(TEXT("Clear every channel"), OpTest::Utils()->SetTransformMask2D(Section, FWidgetAnimation2DTransformChannels()));
			TestTrue(TEXT("No channel active"), Section->GetMask().GetChannels() == EMovieScene2DTransformChannel::None);
		});
	});

	Describe("Widget Material track brush property path", [this]()
	{
		It("Sets the path, reads it back, names the track after it and rejects an empty path", [this]()
		{
			UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AnimMaterialTrack"));
			if (!TestNotNull(TEXT("Blueprint"), Blueprint))
			{
				return;
			}
			UWidgetAnimation* Animation = AnimationListTest::AddAnimation(Blueprint, TEXT("Fade"));

			// The path setter does not need a bound widget, so the track is made directly in the movie scene.
			UMovieSceneWidgetMaterialTrack* Track = NewObject<UMovieSceneWidgetMaterialTrack>(Animation->GetMovieScene(), NAME_None, RF_Transactional);
			TestTrue(TEXT("A new track has no path"), OpTest::Utils()->GetWidgetMaterialTrackBrushPropertyPath(Track).IsEmpty());

			const TArray<FName> BrushPath = { FName(TEXT("Brush")) };
			TestTrue(TEXT("Set"), OpTest::Utils()->SetWidgetMaterialTrackBrushPropertyPath(Track, BrushPath));
			TestEqual(TEXT("Path"), OpTest::Utils()->GetWidgetMaterialTrackBrushPropertyPath(Track), BrushPath);
			TestEqual(TEXT("Track named after the path"), Track->GetTrackName(), FName(TEXT("Brush")));

			UE::UMGEditor::Tests::FScriptCall EmptyPath(OpTest::Utils(), TEXT("SetWidgetMaterialTrackBrushPropertyPath"));
			EmptyPath.Param<UMovieSceneWidgetMaterialTrack*>(TEXT("Track")) = Track;
			TestEqual(TEXT("Empty path"), EmptyPath.CallAndCaptureErrors(),
				FString(TEXT("SetWidgetMaterialTrackBrushPropertyPath: BrushPropertyPath is required.")));
			TestEqual(TEXT("Path kept"), OpTest::Utils()->GetWidgetMaterialTrackBrushPropertyPath(Track), BrushPath);
		});
	});
}

// ============================================================================
// ReplaceWidgetWithTemplate
// ============================================================================

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_ReplaceWidgetWithTemplate,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.ReplaceWidgetWithTemplate", UE::UMGEditor::Tests::Flags)
	UWidgetBlueprint* Blueprint = nullptr;
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_ReplaceWidgetWithTemplate)

void FWidgetBlueprintEditorSubsystemSpec_ReplaceWidgetWithTemplate::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	// Root(Canvas)( A(TextBlock), P(Vertical)(X,Y), Area(ExpandableArea)(Header=H), RequiredText(TextBlock) )
	BeforeEach([this]()
	{
		Blueprint = OpTest::CreateBlueprint(TEXT("ReplaceTemplate"), nullptr, UUMGEditorTestWidgetWithBindings::StaticClass());
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("A"), Root);
		UWidget* P = OpTest::AddNamed(Blueprint, UVerticalBox::StaticClass(), TEXT("P"), Root);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("X"), P);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Y"), P);
		UWidget* Area = OpTest::AddNamed(Blueprint, UExpandableArea::StaticClass(), TEXT("Area"), Root);
		OpTest::AddToSlot(Blueprint, Area, FName("Header"), UTextBlock::StaticClass(), TEXT("H"));
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("RequiredText"), Root);
		OpTest::ResetUndo();
	});

	AfterEach([this]()
	{
		Blueprint = nullptr;
	});

	It("fails for an abstract template class and leaves the tree unchanged", [this]()
	{
		// UContentWidget is abstract, so the template cannot create a replacement widget.
		// Named slot content is used because clearing a named slot succeeds, which reaches the null replacement path.
		UWidget* H = OpTest::Find(Blueprint, TEXT("H"));
		if (!TestNotNull(TEXT("fixture named slot content H"), H))
		{
			return;
		}
		const FString Before = OpTest::DescribeTree(Blueprint);

		FText Error;
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithTemplate(Blueprint, H, UContentWidget::StaticClass(), Error));
		TestFalse(TEXT("error set"), Error.IsEmpty());
		TestEqual(TEXT("tree unchanged"), OpTest::DescribeTree(Blueprint), Before);
	});

	It("rejects a single-child template for a panel with several children", [this]()
	{
		UWidget* P = OpTest::Find(Blueprint, TEXT("P"));
		const FString Before = OpTest::DescribeTree(Blueprint);

		FText Error;
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithTemplate(Blueprint, P, UBorder::StaticClass(), Error));
		TestEqual(TEXT("tree unchanged"), OpTest::DescribeTree(Blueprint), Before);
	});

	It("rejects null arguments", [this]()
	{
		FText Error;
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithTemplate(Blueprint, nullptr, UImage::StaticClass(), Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("WidgetBlueprint, WidgetToReplace, and TemplateClass must all be valid."));
		Error = FText::GetEmpty();
		TestFalse(TEXT("null class"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithTemplate(Blueprint, OpTest::Find(Blueprint, TEXT("A")), nullptr, Error));
		TestEqual(TEXT("class error"), Error.ToString(), TEXT("WidgetBlueprint, WidgetToReplace, and TemplateClass must all be valid."));
	});

	It("rejects a widget that is not in the tree", [this]()
	{
		UWidget* Orphan = Blueprint->WidgetTree->ConstructWidget<UWidget>(UTextBlock::StaticClass(), FName("Orphan"));
		FText Error;
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithTemplate(Blueprint, Orphan, UImage::StaticClass(), Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Widget to replace is not in the blueprint's widget tree."));
	});

	It("rejects a template that would make the blueprint contain itself", [this]()
	{
		FText Error;
		const FString Before = OpTest::DescribeTree(Blueprint);
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithTemplate(Blueprint, OpTest::Find(Blueprint, TEXT("A")), Blueprint->GeneratedClass.Get(), Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Template blueprint would create a circular reference."));
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), Before);
	});

	It("rejects a class that does not satisfy the BindWidget property", [this]()
	{
		FText Error;
		const FString Before = OpTest::DescribeTree(Blueprint);
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithTemplate(Blueprint, OpTest::Find(Blueprint, TEXT("RequiredText")), UImage::StaticClass(), Error));
		TestEqual(TEXT("error"), Error.ToString(),
			TEXT("Cannot replace widget 'RequiredText': it is bound to a BindWidget property declared as 'TextBlock', and the new class 'Image' is not a subclass of that type."));
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), Before);
	});

	It("rejects a non-panel template for a panel that has children, leaving the tree unchanged", [this]()
	{
		FText Error;
		const FString Before = OpTest::DescribeTree(Blueprint);
		const OpTest::FUndoProbe Probe;
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithTemplate(Blueprint, OpTest::Find(Blueprint, TEXT("P")), UTextBlock::StaticClass(), Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Replacement could not be performed (the widget could not be re-parented in the tree)."));
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), Before);
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 0);
	});

	It("replaces a leaf keeping its name and position, with the undo entries the call creates", [this]()
	{
		const FString Before = OpTest::DescribeTree(Blueprint);
		const OpTest::FUndoProbe Probe;
		FText Error;
		TestTrue(TEXT("result"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithTemplate(Blueprint, OpTest::Find(Blueprint, TEXT("A")), UImage::StaticClass(), Error));
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 1);
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Root(A,P(X,Y),Area(Header=H),RequiredText)"));
		TestTrue(TEXT("replacement class"), OpTest::Find(Blueprint, TEXT("A"))->GetClass() == UImage::StaticClass());
		TestTrue(TEXT("undo"), GEditor->UndoTransaction());
		TestEqual(TEXT("restored tree"), OpTest::DescribeTree(Blueprint), Before);
		// Pinned as-is: undo restores the tree shape and names but the replacement class stays in place.
		TestEqual(TEXT("class after undo"), OpTest::Find(Blueprint, TEXT("A"))->GetClass()->GetName(), TEXT("Image"));
	});

	It("replaces a panel with another panel and carries its children and slot type over", [this]()
	{
		FText Error;
		TestTrue(TEXT("result"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithTemplate(Blueprint, OpTest::Find(Blueprint, TEXT("P")), UHorizontalBox::StaticClass(), Error));
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Root(A,P(X,Y),Area(Header=H),RequiredText)"));
		TestTrue(TEXT("replacement class"), OpTest::Find(Blueprint, TEXT("P"))->GetClass() == UHorizontalBox::StaticClass());
		TestTrue(TEXT("child slot type"), OpTest::Find(Blueprint, TEXT("X"))->Slot->IsA<UHorizontalBoxSlot>());
	});

	It("replaces the root", [this]()
	{
		FText Error;
		TestTrue(TEXT("result"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithTemplate(Blueprint, Blueprint->WidgetTree->RootWidget, UOverlay::StaticClass(), Error));
		TestTrue(TEXT("root class"), Blueprint->WidgetTree->RootWidget->GetClass() == UOverlay::StaticClass());
		TestEqual(TEXT("children kept"), OpTest::DescribeTree(Blueprint), TEXT("Root(A,P(X,Y),Area(Header=H),RequiredText)"));
		TestTrue(TEXT("child slot type"), OpTest::Find(Blueprint, TEXT("A"))->Slot->IsA<UOverlaySlot>());
	});

	It("replaces named slot content in place", [this]()
	{
		FText Error;
		TestTrue(TEXT("result"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithTemplate(Blueprint, OpTest::Find(Blueprint, TEXT("H")), UImage::StaticClass(), Error));
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Root(A,P(X,Y),Area(Header=H),RequiredText)"));
		TestTrue(TEXT("replacement class"), OpTest::Find(Blueprint, TEXT("H"))->GetClass() == UImage::StaticClass());
	});

	It("accepts a BindWidget replacement that satisfies the property class", [this]()
	{
		FText Error;
		TestTrue(TEXT("result"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithTemplate(Blueprint, OpTest::Find(Blueprint, TEXT("RequiredText")), UTextBlock::StaticClass(), Error));
		TestTrue(TEXT("error untouched"), Error.IsEmpty());
	});

	It("keeps a child's alignment and padding when the new slot class names its alignment differently", [this]()
	{
		UWidgetBlueprint* SafeZoneBlueprint = OpTest::CreateBlueprint(TEXT("ReplaceSafeZone"));
		UWidget* SafeZoneRoot = OpTest::AddNamed(SafeZoneBlueprint, USafeZone::StaticClass(), TEXT("SafeZoneRoot"), nullptr);
		UWidget* Child = OpTest::AddNamed(SafeZoneBlueprint, UOverlay::StaticClass(), TEXT("Child"), SafeZoneRoot);
		USafeZoneSlot* SafeZoneSlot = CastChecked<USafeZoneSlot>(Child->Slot);
		SafeZoneSlot->SetHorizontalAlignment(HAlign_Center);
		SafeZoneSlot->SetVerticalAlignment(VAlign_Bottom);
		SafeZoneSlot->SetPadding(FMargin(4.f));

		FText Error;
		TestTrue(TEXT("result"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithTemplate(SafeZoneBlueprint, SafeZoneRoot, UOverlay::StaticClass(), Error));
		const UOverlaySlot* OverlaySlot = Cast<UOverlaySlot>(Child->Slot);
		if (TestNotNull(TEXT("overlay slot"), OverlaySlot))
		{
			TestTrue(TEXT("horizontal alignment"), OverlaySlot->GetHorizontalAlignment() == HAlign_Center);
			TestTrue(TEXT("vertical alignment"), OverlaySlot->GetVerticalAlignment() == VAlign_Bottom);
			TestTrue(TEXT("padding"), OverlaySlot->GetPadding() == FMargin(4.f));
		}
	});
}

// ============================================================================
// AddWidgetsToAnimationBinding, RemoveWidgetsFromAnimationBinding and ReplaceAnimationBindingWidgets
// ============================================================================

namespace UE::UMGEditor::Tests::AnimationBindingPrivate
{
	/** A compiled widget blueprint with a vertical box root holding the text blocks "A", "B" and "C", and an animation "Anim". */
	struct FFixture
	{
		UWidgetBlueprint* Blueprint = nullptr;
		UWidgetAnimation* Animation = nullptr;

		UWidget* Find(const TCHAR* Name) const
		{
			return Blueprint->WidgetTree->FindWidget(FName(Name));
		}
	};

	inline FFixture CreateFixture(const TCHAR* Prefix)
	{
		FFixture Fixture;
		Fixture.Blueprint = OpTest::CreateBlueprint(Prefix, UVerticalBox::StaticClass());
		if (!Fixture.Blueprint)
		{
			return Fixture;
		}

		for (const TCHAR* Name : { TEXT("A"), TEXT("B"), TEXT("C") })
		{
			OpTest::AddNamed(Fixture.Blueprint, UTextBlock::StaticClass(), Name, Fixture.Blueprint->WidgetTree->RootWidget);
		}

		Fixture.Animation = NewObject<UWidgetAnimation>(Fixture.Blueprint, FName(TEXT("Anim")), RF_Transactional);
		Fixture.Animation->MovieScene = NewObject<UMovieScene>(Fixture.Animation, FName(TEXT("Anim")), RF_Transactional);
		Fixture.Blueprint->Animations.Add(Fixture.Animation);
		Fixture.Blueprint->OnVariableAdded(Fixture.Animation->GetFName());

		UBlueprintEditorLibrary::CompileBlueprint(Fixture.Blueprint);
		return Fixture;
	}

	inline FWidgetBlueprintEditor* FindEditor(UWidgetBlueprint* Blueprint)
	{
		return static_cast<FWidgetBlueprintEditor*>(GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->FindEditorForAsset(Blueprint, false));
	}

	/** Opens the blueprint in the widget editor and runs OnReady once the designer has painted the preview, or after a timeout. */
	inline void OpenAndWaitForPreview(UWidgetBlueprint* Blueprint, TFunction<void()> OnReady)
	{
		GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->OpenEditorForAsset(Blueprint);
		const double Deadline = FPlatformTime::Seconds() + 15.0;
		TWeakObjectPtr<UWidgetBlueprint> WeakBlueprint = Blueprint;
		FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([WeakBlueprint, Deadline, OnReady = MoveTemp(OnReady)](float)
		{
			FWidgetBlueprintEditor* Editor = WeakBlueprint.IsValid() ? FindEditor(WeakBlueprint.Get()) : nullptr;
			const UUserWidget* Preview = Editor ? Editor->GetPreview() : nullptr;
			const TSharedPtr<SWidget> PreviewSlateWidget = Preview ? Preview->GetCachedWidget() : nullptr;
			if ((PreviewSlateWidget.IsValid() && !PreviewSlateWidget->GetCachedGeometry().GetLocalSize().IsNearlyZero()) || FPlatformTime::Seconds() > Deadline)
			{
				OnReady();
				return false;
			}
			return true;
		}));
	}

	/** Binds the preview of Widget to a new possessable of the animation, as adding a widget track in the Sequencer does. */
	inline FGuid CreateBinding(const FFixture& Fixture, UWidget* Widget)
	{
		FWidgetBlueprintEditor* Editor = FindEditor(Fixture.Blueprint);
		Editor->GetSequencer();
		Editor->ChangeViewedAnimation(*Fixture.Animation);

		UWidget* Preview = Editor->GetReferenceFromTemplate(Widget).GetPreview();
		const FGuid BindingId = Fixture.Animation->GetMovieScene()->AddPossessable(Widget->GetName(), Widget->GetClass());
		Fixture.Animation->BindPossessableObject(BindingId, *Preview, Editor->GetPreview());
		Editor->GetSequencer()->NotifyMovieSceneDataChanged(EMovieSceneDataChangeType::MovieSceneStructureItemAdded);
		return BindingId;
	}

	/** The binding the open editor's Sequencer finds for the preview of Widget, or an invalid id. */
	inline FGuid GetBinding(const FFixture& Fixture, UWidget* Widget)
	{
		FWidgetBlueprintEditor* Editor = FindEditor(Fixture.Blueprint);
		return Editor->GetSequencer()->FindObjectId(*Editor->GetReferenceFromTemplate(Widget).GetPreview(), MovieSceneSequenceID::Root);
	}

	/** The WidgetNames of BindingId from GetWidgetAnimationBindingInfos, joined with commas. */
	inline FString GetWidgetNames(const FFixture& Fixture, const FGuid& BindingId)
	{
		for (const FWidgetAnimationBindingInfo& Info : UWidgetBlueprintEditorSubsystem::Get()->GetWidgetAnimationBindingInfos(Fixture.Blueprint, Fixture.Animation))
		{
			if (Info.Binding.BindingID == BindingId)
			{
				return FString::JoinBy(Info.WidgetNames, TEXT(","), [](FName WidgetName) { return WidgetName.ToString(); });
			}
		}
		return FString();
	}

	inline FString GetLabel(const FFixture& Fixture, const FGuid& BindingId)
	{
		return Fixture.Animation->GetMovieScene()->GetObjectDisplayName(BindingId).ToString();
	}

	/** A script call to one of the binding functions with its four parameters set. */
	inline FString CallBindingFunction(FName FunctionName, UWidgetBlueprint* Blueprint, UWidgetAnimation* Animation, const FGuid& BindingId, const TArray<UWidget*>& Widgets)
	{
		FScriptCall Call(UWidgetBlueprintEditorSubsystem::Get(), FunctionName);
		Call.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		Call.Param<UWidgetAnimation*>(TEXT("Animation")) = Animation;
		Call.Param<FGuid>(TEXT("BindingId")) = BindingId;
		Call.Param<TArray<UWidget*>>(TEXT("Widgets")) = Widgets;
		return Call.CallAndCaptureErrors();
	}
}

namespace AnimationBindingTest = UE::UMGEditor::Tests::AnimationBindingPrivate;

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_AnimationBinding,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.AnimationBinding", UE::UMGEditor::Tests::Flags)
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_AnimationBinding)

void FWidgetBlueprintEditorSubsystemSpec_AnimationBinding::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	LatentIt("Adds, removes and replaces the widgets of a binding that the open widget editor shows", [this](const FDoneDelegate& Done)
	{
		const AnimationBindingTest::FFixture Fixture = AnimationBindingTest::CreateFixture(TEXT("BindingEdit"));
		if (!TestNotNull(TEXT("Blueprint"), Fixture.Blueprint))
		{
			Done.Execute();
			return;
		}

		AnimationBindingTest::OpenAndWaitForPreview(Fixture.Blueprint, [this, Fixture, Done]()
		{
			const FWidgetBlueprintEditor* Editor = AnimationBindingTest::FindEditor(Fixture.Blueprint);
			if (!TestNotNull(TEXT("Widget editor preview"), Editor ? Editor->GetPreview() : nullptr))
			{
				GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->CloseAllEditorsForAsset(Fixture.Blueprint);
				Done.Execute();
				return;
			}

			UWidgetBlueprintEditorSubsystem* Subsystem = UWidgetBlueprintEditorSubsystem::Get();
			UWidget* A = Fixture.Find(TEXT("A"));
			UWidget* B = Fixture.Find(TEXT("B"));
			UWidget* C = Fixture.Find(TEXT("C"));
			const FGuid BindingId = AnimationBindingTest::CreateBinding(Fixture, A);

			TestTrue(TEXT("Add B"), Subsystem->AddWidgetsToAnimationBinding(Fixture.Blueprint, Fixture.Animation, BindingId, { B }));
			TestEqual(TEXT("Sequencer finds B on the binding"), AnimationBindingTest::GetBinding(Fixture, B), BindingId);
			TestEqual(TEXT("WidgetNames after Add"), AnimationBindingTest::GetWidgetNames(Fixture, BindingId), FString(TEXT("A,B")));
			TestEqual(TEXT("Label after Add"), AnimationBindingTest::GetLabel(Fixture, BindingId), FString(TEXT("A (2)")));

			TestTrue(TEXT("Remove B"), Subsystem->RemoveWidgetsFromAnimationBinding(Fixture.Blueprint, Fixture.Animation, BindingId, { B }));
			TestFalse(TEXT("Sequencer finds no binding for B"), AnimationBindingTest::GetBinding(Fixture, B).IsValid());
			TestEqual(TEXT("WidgetNames after Remove"), AnimationBindingTest::GetWidgetNames(Fixture, BindingId), FString(TEXT("A")));
			TestEqual(TEXT("Label after Remove"), AnimationBindingTest::GetLabel(Fixture, BindingId), FString(TEXT("A")));
			TestNotNull(TEXT("Binding kept"), Fixture.Animation->GetMovieScene()->FindPossessable(BindingId));

			const FGuid NewBindingId = Subsystem->ReplaceAnimationBindingWidgets(Fixture.Blueprint, Fixture.Animation, BindingId, { C });
			TestTrue(TEXT("New binding id"), NewBindingId.IsValid() && NewBindingId != BindingId);
			TestEqual(TEXT("Sequencer finds C on the new binding"), AnimationBindingTest::GetBinding(Fixture, C), NewBindingId);
			TestFalse(TEXT("Sequencer finds no binding for A"), AnimationBindingTest::GetBinding(Fixture, A).IsValid());
			TestEqual(TEXT("WidgetNames after Replace"), AnimationBindingTest::GetWidgetNames(Fixture, NewBindingId), FString(TEXT("C")));
			TestNull(TEXT("Old possessable removed"), Fixture.Animation->GetMovieScene()->FindPossessable(BindingId));

			GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->CloseAllEditorsForAsset(Fixture.Blueprint);
			Done.Execute();
		});
	});

	It("Adds, removes and replaces the widgets of a binding while the blueprint is closed", [this]()
	{
		const AnimationBindingTest::FFixture Fixture = AnimationBindingTest::CreateFixture(TEXT("BindingClosed"));
		if (!TestNotNull(TEXT("Blueprint"), Fixture.Blueprint))
		{
			return;
		}

		TestNull(TEXT("No editor open"), AnimationBindingTest::FindEditor(Fixture.Blueprint));
		UWidgetBlueprintEditorSubsystem* Subsystem = UWidgetBlueprintEditorSubsystem::Get();
		UWidget* A = Fixture.Find(TEXT("A"));
		UWidget* B = Fixture.Find(TEXT("B"));
		UWidget* C = Fixture.Find(TEXT("C"));
		const FGuid BindingId = Subsystem->AddWidgetToAnimation(Fixture.Blueprint, Fixture.Animation, A).BindingID;
		Fixture.Animation->GetMovieScene()->AddTrack(UMovieScene2DTransformTrack::StaticClass(), BindingId);

		UBlueprintEditorLibrary::CompileBlueprint(Fixture.Blueprint);
		TestTrue(TEXT("Compiled"), Fixture.Blueprint->IsUpToDate());
		TestTrue(TEXT("Add B"), Subsystem->AddWidgetsToAnimationBinding(Fixture.Blueprint, Fixture.Animation, BindingId, { B }));
		TestEqual(TEXT("WidgetNames after Add"), AnimationBindingTest::GetWidgetNames(Fixture, BindingId), FString(TEXT("A,B")));
		TestFalse(TEXT("Add needs a compile"), Fixture.Blueprint->IsUpToDate());

		UBlueprintEditorLibrary::CompileBlueprint(Fixture.Blueprint);
		TestTrue(TEXT("Remove A"), Subsystem->RemoveWidgetsFromAnimationBinding(Fixture.Blueprint, Fixture.Animation, BindingId, { A }));
		TestEqual(TEXT("WidgetNames after Remove"), AnimationBindingTest::GetWidgetNames(Fixture, BindingId), FString(TEXT("B")));
		TestFalse(TEXT("Remove needs a compile"), Fixture.Blueprint->IsUpToDate());

		UBlueprintEditorLibrary::CompileBlueprint(Fixture.Blueprint);
		const FGuid NewBindingId = Subsystem->ReplaceAnimationBindingWidgets(Fixture.Blueprint, Fixture.Animation, BindingId, { C, B });
		TestTrue(TEXT("New binding id"), NewBindingId.IsValid() && NewBindingId != BindingId);
		TestFalse(TEXT("Replace needs a compile"), Fixture.Blueprint->IsUpToDate());
		TestEqual(TEXT("WidgetNames after Replace"), AnimationBindingTest::GetWidgetNames(Fixture, NewBindingId), FString(TEXT("C,B")));
		TestEqual(TEXT("Label after Replace"), AnimationBindingTest::GetLabel(Fixture, NewBindingId), FString(TEXT("C (2)")));
		TestNull(TEXT("Old possessable removed"), Fixture.Animation->GetMovieScene()->FindPossessable(BindingId));

		const FMovieSceneBinding* NewBinding = Fixture.Animation->GetMovieScene()->FindBinding(NewBindingId);
		TestTrue(TEXT("The track moved to the new binding"), NewBinding && NewBinding->GetTracks().Num() == 1);
	});

	It("Raises script errors and changes nothing for invalid arguments", [this]()
	{
		const AnimationBindingTest::FFixture Fixture = AnimationBindingTest::CreateFixture(TEXT("BindingState"));
		const AnimationBindingTest::FFixture OtherFixture = AnimationBindingTest::CreateFixture(TEXT("BindingStateOther"));
		if (!TestNotNull(TEXT("Blueprint"), Fixture.Blueprint) || !TestNotNull(TEXT("Other blueprint"), OtherFixture.Blueprint))
		{
			return;
		}

		UWidgetBlueprintEditorSubsystem* Subsystem = UWidgetBlueprintEditorSubsystem::Get();
		UWidget* A = Fixture.Find(TEXT("A"));
		UWidget* B = Fixture.Find(TEXT("B"));
		UWidget* C = Fixture.Find(TEXT("C"));
		const FGuid BindingA = Subsystem->AddWidgetToAnimation(Fixture.Blueprint, Fixture.Animation, A).BindingID;
		const FGuid BindingB = Subsystem->AddWidgetToAnimation(Fixture.Blueprint, Fixture.Animation, B).BindingID;

		auto Call = [&Fixture](const TCHAR* FunctionName, const FGuid& BindingId, const TArray<UWidget*>& Widgets)
		{
			return AnimationBindingTest::CallBindingFunction(FunctionName, Fixture.Blueprint, Fixture.Animation, BindingId, Widgets);
		};

		TestEqual(TEXT("Add a widget bound elsewhere"), Call(TEXT("AddWidgetsToAnimationBinding"), BindingA, { B }),
			FString(TEXT("AddWidgetsToAnimationBinding: Widget 'B' is already bound to 'B'.")));
		TestEqual(TEXT("Remove a widget that is not bound"), Call(TEXT("RemoveWidgetsFromAnimationBinding"), BindingA, { C }),
			FString(TEXT("RemoveWidgetsFromAnimationBinding: Widget 'C' is not bound to 'A'.")));
		TestEqual(TEXT("Replace with a widget bound elsewhere"), Call(TEXT("ReplaceAnimationBindingWidgets"), BindingA, { B }),
			FString(TEXT("ReplaceAnimationBindingWidgets: Widget 'B' is already bound to 'B'.")));
		TestEqual(TEXT("A widget listed twice"), Call(TEXT("AddWidgetsToAnimationBinding"), BindingA, { C, C }),
			FString(TEXT("AddWidgetsToAnimationBinding: Widget 'C' is listed more than once.")));
		TestEqual(TEXT("A widget of another blueprint"), Call(TEXT("AddWidgetsToAnimationBinding"), BindingA, { OtherFixture.Find(TEXT("C")) }),
			FString(TEXT("AddWidgetsToAnimationBinding: Widget 'C' does not belong to WidgetBlueprint.")));
		TestEqual(TEXT("No widgets"), Call(TEXT("AddWidgetsToAnimationBinding"), BindingA, {}),
			FString(TEXT("AddWidgetsToAnimationBinding: Widgets is empty.")));

		const FGuid UnknownBinding = FGuid::NewGuid();
		TestEqual(TEXT("Unknown binding"), Call(TEXT("AddWidgetsToAnimationBinding"), UnknownBinding, { C }),
			FString::Printf(TEXT("AddWidgetsToAnimationBinding: %s is not a binding of 'Anim'."), *UnknownBinding.ToString()));
		TestEqual(TEXT("An animation of another blueprint"),
			AnimationBindingTest::CallBindingFunction(TEXT("AddWidgetsToAnimationBinding"), Fixture.Blueprint, OtherFixture.Animation, BindingA, { C }),
			FString::Printf(TEXT("AddWidgetsToAnimationBinding: 'Anim' is not an animation of '%s'."), *Fixture.Blueprint->GetName()));

		TestEqual(TEXT("A still alone on its binding"), AnimationBindingTest::GetWidgetNames(Fixture, BindingA), FString(TEXT("A")));
		TestEqual(TEXT("B still alone on its binding"), AnimationBindingTest::GetWidgetNames(Fixture, BindingB), FString(TEXT("B")));
		TestEqual(TEXT("No binding added"), Subsystem->GetWidgetAnimationBindingInfos(Fixture.Blueprint, Fixture.Animation).Num(), 2);
	});

	It("Edits only the given binding of a widget that two bindings animate", [this]()
	{
		const AnimationBindingTest::FFixture Fixture = AnimationBindingTest::CreateFixture(TEXT("BindingTwice"));
		if (!TestNotNull(TEXT("Blueprint"), Fixture.Blueprint))
		{
			return;
		}

		UWidgetBlueprintEditorSubsystem* Subsystem = UWidgetBlueprintEditorSubsystem::Get();
		UWidget* A = Fixture.Find(TEXT("A"));
		const FGuid FirstBinding = Subsystem->AddWidgetToAnimation(Fixture.Blueprint, Fixture.Animation, A).BindingID;
		const FGuid SecondBinding = Subsystem->AddWidgetToAnimation(Fixture.Blueprint, Fixture.Animation, A).BindingID;

		TestEqual(TEXT("Replace with a widget that another binding also animates"),
			AnimationBindingTest::CallBindingFunction(TEXT("ReplaceAnimationBindingWidgets"), Fixture.Blueprint, Fixture.Animation, FirstBinding, { A }),
			FString(TEXT("ReplaceAnimationBindingWidgets: Widget 'A' is already bound to 'A'.")));

		TestTrue(TEXT("Remove A from the second binding"), Subsystem->RemoveWidgetsFromAnimationBinding(Fixture.Blueprint, Fixture.Animation, SecondBinding, { A }));
		TestEqual(TEXT("A stays on the first binding"), AnimationBindingTest::GetWidgetNames(Fixture, FirstBinding), FString(TEXT("A")));
		TestEqual(TEXT("The second binding has no widget"), AnimationBindingTest::GetWidgetNames(Fixture, SecondBinding), FString());
	});

	It("Raises a script error for a null blueprint or animation", [this]()
	{
		for (const FName FunctionName : { FName(TEXT("AddWidgetsToAnimationBinding")), FName(TEXT("RemoveWidgetsFromAnimationBinding")), FName(TEXT("ReplaceAnimationBindingWidgets")) })
		{
			UE::UMGEditor::Tests::FScriptCall Call(UWidgetBlueprintEditorSubsystem::Get(), FunctionName);
			TestEqual(FunctionName.ToString(), Call.CallAndCaptureErrors(), FunctionName.ToString() + TEXT(": WidgetBlueprint and Animation are required."));
		}
	});
}

// ============================================================================
// ReplaceWidgetWithChild
// ============================================================================

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_ReplaceWidgetWithChild,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.ReplaceWidgetWithChild", UE::UMGEditor::Tests::Flags)
	UWidgetBlueprint* Blueprint = nullptr;
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_ReplaceWidgetWithChild)

void FWidgetBlueprintEditorSubsystemSpec_ReplaceWidgetWithChild::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	// Root(Canvas)( Wrap(Border)(Inner(Vertical)(Leaf)), Two(Vertical)(T1,T2), Empty(Vertical), Plain(TextBlock), Area(Header=Boxed(Border)(Content)) )
	BeforeEach([this]()
	{
		Blueprint = OpTest::CreateBlueprint(TEXT("ReplaceChild"));
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		UWidget* Wrap = OpTest::AddNamed(Blueprint, UBorder::StaticClass(), TEXT("Wrap"), Root);
		UWidget* Inner = OpTest::AddNamed(Blueprint, UVerticalBox::StaticClass(), TEXT("Inner"), Wrap);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Leaf"), Inner);
		UWidget* Two = OpTest::AddNamed(Blueprint, UVerticalBox::StaticClass(), TEXT("Two"), Root);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("T1"), Two);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("T2"), Two);
		OpTest::AddNamed(Blueprint, UVerticalBox::StaticClass(), TEXT("Empty"), Root);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Plain"), Root);
		UWidget* Area = OpTest::AddNamed(Blueprint, UExpandableArea::StaticClass(), TEXT("Area"), Root);
		UWidget* Boxed = OpTest::AddToSlot(Blueprint, Area, FName("Header"), UBorder::StaticClass(), TEXT("Boxed"));
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Content"), Boxed);
		OpTest::ResetUndo();
	});

	AfterEach([this]()
	{
		Blueprint = nullptr;
	});

	It("rejects null arguments, a foreign widget, a non-panel and a wrong child count", [this]()
	{
		const OpTest::FUndoProbe Probe;
		const FString Before = OpTest::DescribeTree(Blueprint);
		FText Error;
		TestFalse(TEXT("null widget"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithChild(Blueprint, nullptr, Error));
		TestEqual(TEXT("null error"), Error.ToString(), TEXT("WidgetBlueprint and WidgetToReplace must both be valid."));

		UWidget* Orphan = Blueprint->WidgetTree->ConstructWidget<UWidget>(UBorder::StaticClass(), FName("Orphan"));
		TestFalse(TEXT("not in tree"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithChild(Blueprint, Orphan, Error));
		TestEqual(TEXT("not in tree error"), Error.ToString(), TEXT("Widget to replace is not in the blueprint's widget tree."));

		TestFalse(TEXT("not a panel"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithChild(Blueprint, OpTest::Find(Blueprint, TEXT("Plain")), Error));
		TestEqual(TEXT("not a panel error"), Error.ToString(), TEXT("Widget to replace must be a UPanelWidget."));

		TestFalse(TEXT("two children"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithChild(Blueprint, OpTest::Find(Blueprint, TEXT("Two")), Error));
		TestEqual(TEXT("two children error"), Error.ToString(), TEXT("Panel widget must have exactly one child."));
		Error = FText::GetEmpty();
		TestFalse(TEXT("no children"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithChild(Blueprint, OpTest::Find(Blueprint, TEXT("Empty")), Error));
		TestEqual(TEXT("no children error"), Error.ToString(), TEXT("Panel widget must have exactly one child."));

		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), Before);
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 0);
	});

	It("replaces a panel with its child under a panel parent", [this]()
	{
		const FString Before = OpTest::DescribeTree(Blueprint);
		const OpTest::FUndoProbe Probe;
		FText Error;
		TestTrue(TEXT("result"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithChild(Blueprint, OpTest::Find(Blueprint, TEXT("Wrap")), Error));
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 1);
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Root(Inner(Leaf),Two(T1,T2),Empty,Plain,Area(Header=Boxed(Content)))"));
		TestTrue(TEXT("slot type follows the new parent"), OpTest::Find(Blueprint, TEXT("Inner"))->Slot->IsA<UCanvasPanelSlot>());
		TestTrue(TEXT("undo"), GEditor->UndoTransaction());
		TestEqual(TEXT("restored"), OpTest::DescribeTree(Blueprint), Before);
	});

	It("replaces a panel with its child inside a named slot", [this]()
	{
		const FString Before = OpTest::DescribeTree(Blueprint);
		const OpTest::FUndoProbe Probe;
		FText Error;
		TestTrue(TEXT("result"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithChild(Blueprint, OpTest::Find(Blueprint, TEXT("Boxed")), Error));
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 1);
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Root(Wrap(Inner(Leaf)),Two(T1,T2),Empty,Plain,Area(Header=Content))"));
		TestTrue(TEXT("undo"), GEditor->UndoTransaction());
		TestEqual(TEXT("restored"), OpTest::DescribeTree(Blueprint), Before);
	});

	It("replaces the root with its only child", [this]()
	{
		UWidgetBlueprint* RootBlueprint = OpTest::CreateBlueprint(TEXT("ReplaceChildRoot"));
		UWidget* Root = OpTest::AddNamed(RootBlueprint, UBorder::StaticClass(), TEXT("Root"), nullptr);
		OpTest::AddNamed(RootBlueprint, UVerticalBox::StaticClass(), TEXT("Only"), Root);
		OpTest::ResetUndo();
		const OpTest::FUndoProbe Probe;
		FText Error;
		TestTrue(TEXT("result"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithChild(RootBlueprint, Root, Error));
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 1);
		TestEqual(TEXT("tree"), OpTest::DescribeTree(RootBlueprint), TEXT("Only"));
		TestTrue(TEXT("undo"), GEditor->UndoTransaction());
		TestEqual(TEXT("restored"), OpTest::DescribeTree(RootBlueprint), TEXT("Root(Only)"));
	});
}

// ============================================================================
// CaptureWidgetThumbnail
// ============================================================================

namespace UE::UMGEditor::Tests::DesignerOutlinePrivate
{
	/** Creates a blueprint whose canvas panel root holds a full-size blue border, so designer outlines fall on its edges. */
	inline UWidgetBlueprint* CreateBlueprint(const TCHAR* Prefix)
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(Prefix);
		UWidget* Root = Blueprint ? OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr) : nullptr;
		UBorder* Border = Root ? Cast<UBorder>(OpTest::AddNamed(Blueprint, UBorder::StaticClass(), TEXT("Blue"), Root)) : nullptr;
		UCanvasPanelSlot* BorderSlot = Border ? Cast<UCanvasPanelSlot>(Border->Slot) : nullptr;
		if (!BorderSlot)
		{
			return nullptr;
		}
		Border->SetBrushColor(FLinearColor::Blue);
		BorderSlot->SetAnchors(FAnchors(0.f, 0.f, 1.f, 1.f));
		BorderSlot->SetOffsets(FMargin(0.f));
		return Blueprint;
	}

	/** Opens the widget editor with dashed outlines on; closes it and restores the setting when it goes out of scope. */
	struct FScopedEditorWithOutlines
	{
		UE_NONCOPYABLE(FScopedEditorWithOutlines)

		explicit FScopedEditorWithOutlines(UWidgetBlueprint* InBlueprint)
			: Blueprint(InBlueprint)
			, bShowedOutlines(GetDefault<UWidgetDesignerSettings>()->bShowOutlines)
		{
			GetMutableDefault<UWidgetDesignerSettings>()->bShowOutlines = true;
			GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->OpenEditorForAsset(Blueprint);
		}

		~FScopedEditorWithOutlines()
		{
			GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->CloseAllEditorsForAsset(Blueprint);
			GetMutableDefault<UWidgetDesignerSettings>()->bShowOutlines = bShowedOutlines;
		}

		UWidgetBlueprint* Blueprint;
		bool bShowedOutlines;
	};

	/** Pixel counts in an image of the CreateBlueprint widget. */
	struct FPixelCounts
	{
		int32 Outline = 0;
		int32 Blue = 0;
	};

	inline FPixelCounts CountPixels(const FImage& Image)
	{
		FImage Pixels;
		Image.CopyTo(Pixels, ERawImageFormat::BGRA8, EGammaSpace::sRGB);
		FPixelCounts Counts;
		for (const FColor& Pixel : Pixels.AsBGRA8())
		{
			// The dashed outline is light gray on a blue widget.
			if (Pixel.R > 150 && Pixel.G > 150 && Pixel.B > 150)
			{
				++Counts.Outline;
			}
			else if (Pixel.B > 150 && Pixel.R < 80 && Pixel.G < 80)
			{
				++Counts.Blue;
			}
		}
		return Counts;
	}
}

namespace OutlineTest = UE::UMGEditor::Tests::DesignerOutlinePrivate;

namespace UE::UMGEditor::Tests::ThumbnailPrivate
{
	/** Creates a fresh, uniquely named widget blueprint in the sandbox with a border root and a clean package. */
	inline UWidgetBlueprint* CreateBlueprint(const TCHAR* Prefix)
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(Prefix, UBorder::StaticClass());
		if (Blueprint)
		{
			Blueprint->GetPackage()->SetDirtyFlag(false);
		}
		return Blueprint;
	}
}

namespace ThumbnailTest = UE::UMGEditor::Tests::ThumbnailPrivate;

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_Thumbnail,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.Thumbnail", UE::UMGEditor::Tests::Flags | EAutomationTestFlags::NonNullRHI)
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_Thumbnail)

void FWidgetBlueprintEditorSubsystemSpec_Thumbnail::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	// Thumbnail changes are undoable, and the undo history would otherwise keep the test blueprints alive.
	AfterEach([this]()
	{
		OpTest::ResetUndo();
	});

	It("Captures a thumbnail texture into the blueprint without an open editor", [this]()
	{
		UWidgetBlueprint* Blueprint = ThumbnailTest::CreateBlueprint(TEXT("ThumbCapture"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UTexture2D* Thumbnail = UWidgetBlueprintEditorSubsystem::Get()->CaptureWidgetThumbnail(Blueprint);
		if (!TestNotNull(TEXT("Thumbnail"), Thumbnail))
		{
			return;
		}

		TestTrue(TEXT("Set as the blueprint thumbnail"), Blueprint->ThumbnailImage == Thumbnail);
		TestTrue(TEXT("Stored inside the blueprint"), Thumbnail->GetOuter() == Blueprint);
		TestEqual(TEXT("Thumbnail object name"), Thumbnail->GetName(), FString(TEXT("Thumbnail")));
		TestTrue(TEXT("Has pixels"), Thumbnail->GetSizeX() > 0 && Thumbnail->GetSizeY() > 0);
		TestFalse(TEXT("Saved with the blueprint"), Thumbnail->HasAnyFlags(RF_Transient));
		TestTrue(TEXT("Has source data to save"), Thumbnail->GetPartial<FTextureBuildData>().Source.IsValid());
		TestTrue(TEXT("Dirties the package"), Blueprint->GetPackage()->IsDirty());
	});

	It("Captures the widget without the designer's dashed outlines while the widget editor is open", [this]()
	{
		if (GIsBuildMachine)
		{
			AddInfo(TEXT("Skipping: opening a Widget Blueprint editor requires an active editor UI."));
			return;
		}

		UWidgetBlueprint* Blueprint = OutlineTest::CreateBlueprint(TEXT("ThumbOutline"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}
		OutlineTest::FScopedEditorWithOutlines OpenEditor(Blueprint);
		if (!TestNotNull(TEXT("Editor"), GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->FindEditorForAsset(Blueprint, /*bFocusIfOpen=*/false)))
		{
			return;
		}

		UTexture2D* Thumbnail = UWidgetBlueprintEditorSubsystem::Get()->CaptureWidgetThumbnail(Blueprint);
		FImage Image;
		if (!TestNotNull(TEXT("Thumbnail"), Thumbnail) || !TestTrue(TEXT("Read the thumbnail pixels"), Thumbnail->GetPartial<FTextureBuildData>().Source.GetMipImage(Image, 0)))
		{
			return;
		}
		const OutlineTest::FPixelCounts Counts = OutlineTest::CountPixels(Image);
		TestTrue(TEXT("Draws the widget"), Counts.Blue > 0);
		TestEqual(TEXT("Outline pixels"), Counts.Outline, 0);
	});

	It("Runs PreConstruct only when the designer setting allows it", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(
			TEXT("ThumbPreConstruct"), UBorder::StaticClass(), UUMGEditorTestWidgetCountingPreConstruct::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UWidgetDesignerSettings* DesignerSettings = GetMutableDefault<UWidgetDesignerSettings>();
		const bool bExecutedPreConstruct = DesignerSettings->bExecutePreConstructEvent;
		ON_SCOPE_EXIT
		{
			DesignerSettings->bExecutePreConstructEvent = bExecutedPreConstruct;
		};

		DesignerSettings->bExecutePreConstructEvent = true;
		UUMGEditorTestWidgetCountingPreConstruct::PreConstructCount = 0;
		TestNotNull(TEXT("Thumbnail with PreConstruct on"), UWidgetBlueprintEditorSubsystem::Get()->CaptureWidgetThumbnail(Blueprint));
		TestTrue(TEXT("PreConstruct runs when the setting is on"), UUMGEditorTestWidgetCountingPreConstruct::PreConstructCount > 0); //-V547

		DesignerSettings->bExecutePreConstructEvent = false;
		UUMGEditorTestWidgetCountingPreConstruct::PreConstructCount = 0;
		TestNotNull(TEXT("Thumbnail with PreConstruct off"), UWidgetBlueprintEditorSubsystem::Get()->CaptureWidgetThumbnail(Blueprint));
		TestEqual(TEXT("PreConstruct calls when the setting is off"), UUMGEditorTestWidgetCountingPreConstruct::PreConstructCount, 0);
	});

	It("Uses the default designer preview size when no designer has stored one", [this]()
	{
		UWidgetBlueprint* Blueprint = ThumbnailTest::CreateBlueprint(TEXT("ThumbDefaultSize"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		// A designer stores these keys when it opens, so a machine that never opened one has neither.
		const TCHAR* Section = TEXT("UMGEditor.Designer");
		int32 StoredWidth = 0;
		int32 StoredHeight = 0;
		const bool bHadWidth = GConfig->GetInt(Section, TEXT("PreviewWidth"), StoredWidth, GEditorPerProjectIni);
		const bool bHadHeight = GConfig->GetInt(Section, TEXT("PreviewHeight"), StoredHeight, GEditorPerProjectIni);
		ON_SCOPE_EXIT
		{
			if (bHadWidth)
			{
				GConfig->SetInt(Section, TEXT("PreviewWidth"), StoredWidth, GEditorPerProjectIni);
			}
			if (bHadHeight)
			{
				GConfig->SetInt(Section, TEXT("PreviewHeight"), StoredHeight, GEditorPerProjectIni);
			}
		};
		GConfig->RemoveKey(Section, TEXT("PreviewWidth"), GEditorPerProjectIni);
		GConfig->RemoveKey(Section, TEXT("PreviewHeight"), GEditorPerProjectIni);
		int32 Unused = 0;
		if (!TestFalse(TEXT("No stored preview size"), GConfig->GetInt(Section, TEXT("PreviewWidth"), Unused, GEditorPerProjectIni)
			|| GConfig->GetInt(Section, TEXT("PreviewHeight"), Unused, GEditorPerProjectIni)))
		{
			return;
		}

		UTexture2D* Thumbnail = UWidgetBlueprintEditorSubsystem::Get()->CaptureWidgetThumbnail(Blueprint);
		if (!TestNotNull(TEXT("Thumbnail"), Thumbnail))
		{
			return;
		}
		// The fill screen preview has the default size's aspect ratio, shrunk to fit the 256 pixel thumbnail.
		const FUintVector2 DefaultSize = GetDefault<UWidgetDesignerSettings>()->DefaultPreviewResolution;
		const double Scale = 256.0 / FMath::Max(DefaultSize.X, DefaultSize.Y);
		const FString ExpectedSize = FString::Printf(TEXT("%dx%d"),
			FMath::RoundToInt32(DefaultSize.X * Scale), FMath::RoundToInt32(DefaultSize.Y * Scale));
		TestEqual(TEXT("Size"), FString::Printf(TEXT("%lldx%lld"), Thumbnail->GetPartial<FTextureBuildData>().Source.GetSizeX(), Thumbnail->GetPartial<FTextureBuildData>().Source.GetSizeY()), ExpectedSize);
	});

	It("Replaces the previous thumbnail on a second capture", [this]()
	{
		UWidgetBlueprint* Blueprint = ThumbnailTest::CreateBlueprint(TEXT("ThumbRecapture"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UWidgetBlueprintEditorSubsystem* Subsystem = UWidgetBlueprintEditorSubsystem::Get();
		UTexture2D* First = Subsystem->CaptureWidgetThumbnail(Blueprint);
		UTexture2D* Second = Subsystem->CaptureWidgetThumbnail(Blueprint);
		if (!TestNotNull(TEXT("First"), First) || !TestNotNull(TEXT("Second"), Second))
		{
			return;
		}

		TestTrue(TEXT("New texture"), First != Second);
		TestTrue(TEXT("Second is the thumbnail"), Blueprint->ThumbnailImage == Second);
		TestTrue(TEXT("First moved out of the blueprint"), First->GetOuter() != Blueprint);
	});

	It("Saves the captured thumbnail with the blueprint, so it loads back", [this]()
	{
		UWidgetBlueprint* Blueprint = ThumbnailTest::CreateBlueprint(TEXT("ThumbSave"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint)
			|| !TestNotNull(TEXT("Thumbnail"), UWidgetBlueprintEditorSubsystem::Get()->CaptureWidgetThumbnail(Blueprint)))
		{
			return;
		}

		// A copy under another name loads as a new package, and LOAD_ForDiff only accepts /Temp names.
		const FString ReloadName = FString::Printf(TEXT("/Temp/%s_Reload"), *Blueprint->GetName());
		const FString Filename = FPackageName::LongPackageNameToFilename(ReloadName, FPackageName::GetAssetPackageExtension());
		ON_SCOPE_EXIT
		{
			IFileManager::Get().Delete(*Filename, /*RequireExists=*/false, /*EvenReadOnly=*/true, /*Quiet=*/true);
		};
		FSavePackageArgs SaveArgs;
		SaveArgs.TopLevelFlags = RF_Public | RF_Standalone;
		SaveArgs.SaveFlags = SAVE_NoError;
		if (!TestTrue(TEXT("Saved"), UPackage::SavePackage(Blueprint->GetPackage(), nullptr, *Filename, SaveArgs)))
		{
			return;
		}

		UPackage* ReloadedPackage = LoadPackage(nullptr, *ReloadName, LOAD_ForDiff | LOAD_DisableCompileOnLoad);
		UWidgetBlueprint* ReloadedBlueprint = ReloadedPackage ? FindObject<UWidgetBlueprint>(ReloadedPackage, *Blueprint->GetName()) : nullptr;
		ON_SCOPE_EXIT
		{
			if (ReloadedBlueprint)
			{
				ReloadedBlueprint->ClearFlags(RF_Standalone);
			}
			if (ReloadedPackage)
			{
				ResetLoaders(ReloadedPackage);
			}
		};
		if (!TestNotNull(TEXT("Reloaded blueprint"), ReloadedBlueprint))
		{
			return;
		}

		UTexture2D* Thumbnail = ReloadedBlueprint->ThumbnailImage;
		if (TestNotNull(TEXT("Thumbnail survives the reload"), Thumbnail))
		{
			TestTrue(TEXT("Thumbnail keeps its pixels"), Thumbnail->GetPartial<FTextureBuildData>().Source.GetSizeX() > 0 && Thumbnail->GetPartial<FTextureBuildData>().Source.GetSizeY() > 0);
		}
	});

	It("Shrinks an image to at most 256 pixels on its longest side", [this]()
	{
		UWidgetBlueprint* Blueprint = ThumbnailTest::CreateBlueprint(TEXT("ThumbShrink"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		FWidgetBlueprintEditorUtils::SetImageAsAssetThumbnail(Blueprint, FImage(1024, 512, ERawImageFormat::BGRA8, EGammaSpace::sRGB));
		if (TestNotNull(TEXT("Thumbnail"), Blueprint->ThumbnailImage.Get()))
		{
			const FTextureSource& Source = Blueprint->ThumbnailImage->GetPartial<FTextureBuildData>().Source;
			TestEqual(TEXT("Size"), FString::Printf(TEXT("%lldx%lld"), Source.GetSizeX(), Source.GetSizeY()), FString(TEXT("256x128")));
		}
	});

	It("Keeps the color of transparent pixels out of visible pixels when it shrinks an image", [this]()
	{
		UWidgetBlueprint* Blueprint = ThumbnailTest::CreateBlueprint(TEXT("ThumbAlpha"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		// Transparent red on the left half, opaque blue on the right half.
		FImage Image(512, 2, ERawImageFormat::BGRA8, EGammaSpace::sRGB);
		TArrayView64<FColor> Pixels = Image.AsBGRA8();
		for (int64 Index = 0; Index < Pixels.Num(); ++Index)
		{
			Pixels[Index] = Index % Image.SizeX < Image.SizeX / 2 ? FColor(255, 0, 0, 0) : FColor(0, 0, 255, 255);
		}
		FWidgetBlueprintEditorUtils::SetImageAsAssetThumbnail(Blueprint, Image);

		FImage Thumbnail;
		if (!TestNotNull(TEXT("Thumbnail"), Blueprint->ThumbnailImage.Get())
			|| !TestTrue(TEXT("Read the thumbnail pixels"), Blueprint->ThumbnailImage->GetPartial<FTextureBuildData>().Source.GetMipImage(Thumbnail, 0)))
		{
			return;
		}
		uint8 MaxVisibleRed = 0;
		for (const FColor& Pixel : Thumbnail.AsBGRA8())
		{
			MaxVisibleRed = Pixel.A > 0 ? FMath::Max(MaxVisibleRed, Pixel.R) : MaxVisibleRed;
		}
		TestEqual(TEXT("Red in visible pixels"), MaxVisibleRed, uint8(0));
	});

	It("Marks the cached Content Browser thumbnail dirty on set and clear, so the next save renders it again", [this]()
	{
		UWidgetBlueprint* Blueprint = ThumbnailTest::CreateBlueprint(TEXT("ThumbCached"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		const FString FullName = Blueprint->GetFullName();
		ON_SCOPE_EXIT
		{
			ThumbnailTools::CacheThumbnail(FullName, nullptr, Blueprint->GetPackage());
		};
		FObjectThumbnail CleanThumbnail;
		CleanThumbnail.SetImageSize(1, 1);
		CleanThumbnail.AccessImageData().AddZeroed(4);

		FObjectThumbnail* Cached = ThumbnailTools::CacheThumbnail(FullName, &CleanThumbnail, Blueprint->GetPackage());
		if (!TestNotNull(TEXT("Cached before set"), Cached) || !TestFalse(TEXT("Clean before set"), Cached->IsDirty()))
		{
			return;
		}
		FWidgetBlueprintEditorUtils::SetImageAsAssetThumbnail(Blueprint, FImage(16, 16, ERawImageFormat::BGRA8, EGammaSpace::sRGB));
		TestTrue(TEXT("Set dirties the cached thumbnail"), Cached->IsDirty());

		Cached = ThumbnailTools::CacheThumbnail(FullName, &CleanThumbnail, Blueprint->GetPackage());
		if (!TestNotNull(TEXT("Cached before clear"), Cached) || !TestFalse(TEXT("Clean before clear"), Cached->IsDirty()))
		{
			return;
		}
		FWidgetBlueprintEditorUtils::SetTextureAsAssetThumbnail(Blueprint, nullptr);
		TestTrue(TEXT("Clear dirties the cached thumbnail"), Cached->IsDirty());
	});

	It("Sets, replaces and clears the thumbnail as one undoable step each, and keeps earlier edits", [this]()
	{
		UWidgetBlueprint* Blueprint = ThumbnailTest::CreateBlueprint(TEXT("ThumbUndo"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		OpTest::ResetUndo();
		{
			const FScopedTransaction Transaction(INVTEXT("Earlier edit"));
			Blueprint->Modify();
			Blueprint->ThumbnailSizeMode = EThumbnailPreviewSizeMode::Custom;
		}

		const OpTest::FUndoProbe Probe;
		const FImage Image(16, 16, ERawImageFormat::BGRA8, EGammaSpace::sRGB);
		FWidgetBlueprintEditorUtils::SetImageAsAssetThumbnail(Blueprint, Image);
		UTexture2D* First = Blueprint->ThumbnailImage;
		FWidgetBlueprintEditorUtils::SetImageAsAssetThumbnail(Blueprint, Image);
		UTexture2D* Second = Blueprint->ThumbnailImage;
		if (!TestNotNull(TEXT("First"), First) || !TestNotNull(TEXT("Second"), Second))
		{
			return;
		}
		TestEqual(TEXT("Undo entries"), Probe.NewEntries(), 2);

		TestTrue(TEXT("Undo replace"), GEditor->UndoTransaction());
		TestTrue(TEXT("Undo restores the first thumbnail"), Blueprint->ThumbnailImage == First && First->GetOuter() == Blueprint);
		TestTrue(TEXT("Undo moves the second texture out"), Second->GetOuter() != Blueprint);
		TestTrue(TEXT("Undo set"), GEditor->UndoTransaction());
		TestNull(TEXT("Undo removes the thumbnail"), Blueprint->ThumbnailImage.Get());
		TestNull(TEXT("No thumbnail object left"), FindObject<UTexture2D>(Blueprint, TEXT("Thumbnail"), EFindObjectFlags::None));
		TestTrue(TEXT("Earlier edit kept"), Blueprint->ThumbnailSizeMode == EThumbnailPreviewSizeMode::Custom);

		// Thumbnails saved by older versions are not transactional.
		FWidgetBlueprintEditorUtils::SetImageAsAssetThumbnail(Blueprint, Image);
		UTexture2D* Third = Blueprint->ThumbnailImage;
		if (!TestNotNull(TEXT("Third"), Third))
		{
			return;
		}
		Third->ClearFlags(RF_Transactional);
		Blueprint->GetPackage()->SetDirtyFlag(false);

		FWidgetBlueprintEditorUtils::SetTextureAsAssetThumbnail(Blueprint, nullptr);
		TestNull(TEXT("Clear removes the thumbnail"), Blueprint->ThumbnailImage.Get());
		TestTrue(TEXT("Clear moves the texture out"), Third->GetOuter() != Blueprint);
		TestTrue(TEXT("Clear dirties the package"), Blueprint->GetPackage()->IsDirty());
		TestTrue(TEXT("Undo clear"), GEditor->UndoTransaction());
		TestTrue(TEXT("Undo restores the cleared thumbnail"), Blueprint->ThumbnailImage == Third && Third->GetOuter() == Blueprint);
	});

	It("Raises no script error on a valid call", [this]()
	{
		UWidgetBlueprint* Blueprint = ThumbnailTest::CreateBlueprint(TEXT("ThumbScriptOk"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UE::UMGEditor::Tests::FScriptCall Call(UWidgetBlueprintEditorSubsystem::Get(), TEXT("CaptureWidgetThumbnail"));
		Call.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		TestEqual(TEXT("Errors"), Call.CallAndCaptureErrors(), FString());
		UTexture2D* Result = Call.Param<UTexture2D*>(TEXT("ReturnValue"));
		TestNotNull(TEXT("Result"), Result);
		TestTrue(TEXT("Result is the thumbnail"), Result == Blueprint->ThumbnailImage);
	});

	It("Raises a script error for a null blueprint", [this]()
	{
		UE::UMGEditor::Tests::FScriptCall Call(UWidgetBlueprintEditorSubsystem::Get(), TEXT("CaptureWidgetThumbnail"));
		Call.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = nullptr;
		TestEqual(TEXT("Error"), Call.CallAndCaptureErrors(), FString(TEXT("CaptureWidgetThumbnail: WidgetBlueprint is required.")));
		TestNull(TEXT("Result"), Call.Param<UTexture2D*>(TEXT("ReturnValue")));
	});

	It("Raises a script error and changes nothing when the blueprint has no generated class", [this]()
	{
		UWidgetBlueprint* Blueprint = ThumbnailTest::CreateBlueprint(TEXT("ThumbNoClass"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UClass* GeneratedClass = Blueprint->GeneratedClass;
		Blueprint->GeneratedClass = nullptr;
		ON_SCOPE_EXIT
		{
			Blueprint->GeneratedClass = GeneratedClass;
		};

		UE::UMGEditor::Tests::FScriptCall Call(UWidgetBlueprintEditorSubsystem::Get(), TEXT("CaptureWidgetThumbnail"));
		Call.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		TestEqual(TEXT("Error"), Call.CallAndCaptureErrors(),
			FString::Printf(TEXT("CaptureWidgetThumbnail: '%s' has no generated class. Compile it first."), *Blueprint->GetName()));
		TestNull(TEXT("No thumbnail"), Blueprint->ThumbnailImage.Get());
		TestFalse(TEXT("Package stays clean"), Blueprint->GetPackage()->IsDirty());
	});
}

// ============================================================================
// ReplaceWidgetWithNamedSlot
// ============================================================================

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_ReplaceWidgetWithNamedSlot,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.ReplaceWidgetWithNamedSlot", UE::UMGEditor::Tests::Flags)
	UWidgetBlueprint* Blueprint = nullptr;
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_ReplaceWidgetWithNamedSlot)

void FWidgetBlueprintEditorSubsystemSpec_ReplaceWidgetWithNamedSlot::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	// Root(Canvas)( Area(ExpandableArea)(Header=H, Body=Bd), Plain(TextBlock) )
	BeforeEach([this]()
	{
		Blueprint = OpTest::CreateBlueprint(TEXT("ReplaceSlot"));
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		UWidget* Area = OpTest::AddNamed(Blueprint, UExpandableArea::StaticClass(), TEXT("Area"), Root);
		OpTest::AddToSlot(Blueprint, Area, FName("Header"), UTextBlock::StaticClass(), TEXT("H"));
		OpTest::AddToSlot(Blueprint, Area, FName("Body"), UImage::StaticClass(), TEXT("Bd"));
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Plain"), Root);
		OpTest::ResetUndo();
	});

	AfterEach([this]()
	{
		Blueprint = nullptr;
	});

	It("rejects invalid input with the documented messages", [this]()
	{
		const OpTest::FUndoProbe Probe;
		const FString Before = OpTest::DescribeTree(Blueprint);
		using EWarning = FWidgetBlueprintEditorUtils::EDeleteWidgetWarningType;
		UWidget* Area = OpTest::Find(Blueprint, TEXT("Area"));
		FText Error;

		TestFalse(TEXT("null widget"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithNamedSlot(Blueprint, nullptr, FName("Header"), EWarning::DeleteSilently, Error));
		TestEqual(TEXT("null error"), Error.ToString(), TEXT("WidgetBlueprint and WidgetToReplace must both be valid."));

		TestFalse(TEXT("None slot"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithNamedSlot(Blueprint, Area, NAME_None, EWarning::DeleteSilently, Error));
		TestEqual(TEXT("None error"), Error.ToString(), TEXT("NamedSlot must not be None."));

		UWidget* Orphan = Blueprint->WidgetTree->ConstructWidget<UWidget>(UExpandableArea::StaticClass(), FName("Orphan"));
		TestFalse(TEXT("not in tree"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithNamedSlot(Blueprint, Orphan, FName("Header"), EWarning::DeleteSilently, Error));
		TestEqual(TEXT("not in tree error"), Error.ToString(), TEXT("Widget to replace is not in the blueprint's widget tree."));

		TestFalse(TEXT("not a host"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithNamedSlot(Blueprint, OpTest::Find(Blueprint, TEXT("Plain")), FName("Header"), EWarning::DeleteSilently, Error));
		TestEqual(TEXT("not a host error"), Error.ToString(), TEXT("Widget to replace does not implement INamedSlotInterface."));

		TestFalse(TEXT("unknown slot"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithNamedSlot(Blueprint, Area, FName("Nope"), EWarning::DeleteSilently, Error));
		TestEqual(TEXT("empty slot error"), Error.ToString(), TEXT("Named slot 'Nope' has no content."));

		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), Before);
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 0);
	});

	It("replaces the host with the content of the chosen slot under a panel parent", [this]()
	{
		const FString Before = OpTest::DescribeTree(Blueprint);
		const OpTest::FUndoProbe Probe;
		FText Error;
		TestTrue(TEXT("result"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithNamedSlot(Blueprint, OpTest::Find(Blueprint, TEXT("Area")), FName("Body"), FWidgetBlueprintEditorUtils::EDeleteWidgetWarningType::DeleteSilently, Error));
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 1);
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Root(Bd,Plain)"));
		TestTrue(TEXT("undo"), GEditor->UndoTransaction());
		TestEqual(TEXT("restored"), OpTest::DescribeTree(Blueprint), Before);
	});

	It("replaces a root host", [this]()
	{
		UWidgetBlueprint* RootBlueprint = OpTest::CreateBlueprint(TEXT("ReplaceSlotRoot"));
		UWidget* Area = OpTest::AddNamed(RootBlueprint, UExpandableArea::StaticClass(), TEXT("Area"), nullptr);
		OpTest::AddToSlot(RootBlueprint, Area, FName("Header"), UTextBlock::StaticClass(), TEXT("H"));
		OpTest::ResetUndo();
		const OpTest::FUndoProbe Probe;
		FText Error;
		TestTrue(TEXT("result"), UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithNamedSlot(RootBlueprint, Area, FName("Header"), FWidgetBlueprintEditorUtils::EDeleteWidgetWarningType::DeleteSilently, Error));
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 1);
		TestEqual(TEXT("tree"), OpTest::DescribeTree(RootBlueprint), TEXT("H"));
		TestTrue(TEXT("undo"), GEditor->UndoTransaction());
		TestEqual(TEXT("restored"), OpTest::DescribeTree(RootBlueprint), TEXT("Area(Header=H)"));
	});
}

// ============================================================================
// ExportWidgetPreviewToPNG
// ============================================================================

namespace UE::UMGEditor::Tests::PreviewExportPrivate
{
	/** Folder the exported files go to. The spec deletes it when it finishes. */
	inline FString GetOutputDir()
	{
		return FPaths::Combine(FPaths::AutomationTransientDir(), TEXT("UMGEditorTestPreviewExport"));
	}

	inline bool HasPngSignature(const FString& Filename)
	{
		TArray<uint8> Bytes;
		return FFileHelper::LoadFileToArray(Bytes, *Filename)
			&& Bytes.Num() > 8
			&& Bytes[0] == 0x89 && Bytes[1] == 'P' && Bytes[2] == 'N' && Bytes[3] == 'G';
	}
}

namespace PreviewExportTest = UE::UMGEditor::Tests::PreviewExportPrivate;

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_PreviewExport,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.PreviewExport", UE::UMGEditor::Tests::Flags | EAutomationTestFlags::NonNullRHI)
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_PreviewExport)

void FWidgetBlueprintEditorSubsystemSpec_PreviewExport::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
		IFileManager::Get().DeleteDirectory(*PreviewExportTest::GetOutputDir(), /*RequireExists=*/false, /*Tree=*/true);
	});

	AfterAll([this]()
	{
		IFileManager::Get().DeleteDirectory(*PreviewExportTest::GetOutputDir(), /*RequireExists=*/false, /*Tree=*/true);
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	It("Writes the preview to a PNG file without an open editor, creating missing folders", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("ExportPng"), UBorder::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		const FString Filename = FPaths::Combine(PreviewExportTest::GetOutputDir(), TEXT("Nested"), TEXT("Preview.png"));
		TestTrue(TEXT("Exported"), UWidgetBlueprintEditorSubsystem::Get()->ExportWidgetPreviewToPNG(Blueprint, Filename));
		TestTrue(TEXT("File is a PNG"), PreviewExportTest::HasPngSignature(Filename));

		FImage Image;
		if (TestTrue(TEXT("PNG decodes"), FImageUtils::LoadImage(*Filename, Image)))
		{
			TestTrue(TEXT("Image has pixels"), Image.SizeX > 0 && Image.SizeY > 0);
		}
	});

	It("Replaces an existing file", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("ExportReplace"), UBorder::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		const FString Filename = FPaths::Combine(PreviewExportTest::GetOutputDir(), TEXT("Replace.png"));
		FFileHelper::SaveStringToFile(TEXT("not a png"), *Filename);

		TestTrue(TEXT("Exported"), UWidgetBlueprintEditorSubsystem::Get()->ExportWidgetPreviewToPNG(Blueprint, Filename));
		TestTrue(TEXT("File is a PNG"), PreviewExportTest::HasPngSignature(Filename));
	});

	It("Writes the widget without the designer's dashed outlines while the widget editor is open", [this]()
	{
		if (GIsBuildMachine)
		{
			AddInfo(TEXT("Skipping: opening a Widget Blueprint editor requires an active editor UI."));
			return;
		}

		UWidgetBlueprint* Blueprint = OutlineTest::CreateBlueprint(TEXT("ExportOutline"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}
		OutlineTest::FScopedEditorWithOutlines OpenEditor(Blueprint);
		if (!TestNotNull(TEXT("Editor"), GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->FindEditorForAsset(Blueprint, /*bFocusIfOpen=*/false)))
		{
			return;
		}

		const FString Filename = FPaths::Combine(PreviewExportTest::GetOutputDir(), TEXT("Outline.png"));
		FImage Image;
		if (!TestTrue(TEXT("Exported"), UWidgetBlueprintEditorSubsystem::Get()->ExportWidgetPreviewToPNG(Blueprint, Filename))
			|| !TestTrue(TEXT("PNG decodes"), FImageUtils::LoadImage(*Filename, Image)))
		{
			return;
		}
		const OutlineTest::FPixelCounts Counts = OutlineTest::CountPixels(Image);
		TestTrue(TEXT("Draws the widget"), Counts.Blue > 0);
		TestEqual(TEXT("Outline pixels"), Counts.Outline, 0);
	});

	It("Raises no script error on a valid call", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("ExportScriptOk"), UBorder::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UE::UMGEditor::Tests::FScriptCall Call(UWidgetBlueprintEditorSubsystem::Get(), TEXT("ExportWidgetPreviewToPNG"));
		Call.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		Call.Param<FString>(TEXT("Filename")) = FPaths::Combine(PreviewExportTest::GetOutputDir(), TEXT("Script.png"));
		TestEqual(TEXT("Errors"), Call.CallAndCaptureErrors(), FString());
		TestTrue(TEXT("Result"), Call.Param<bool>(TEXT("ReturnValue")));
	});

	It("Raises a script error for a null blueprint or an empty filename", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("ExportBadArgs"), UBorder::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UE::UMGEditor::Tests::FScriptCall NullBlueprint(UWidgetBlueprintEditorSubsystem::Get(), TEXT("ExportWidgetPreviewToPNG"));
		NullBlueprint.Param<FString>(TEXT("Filename")) = FPaths::Combine(PreviewExportTest::GetOutputDir(), TEXT("Null.png"));
		TestEqual(TEXT("Null blueprint"), NullBlueprint.CallAndCaptureErrors(), FString(TEXT("ExportWidgetPreviewToPNG: WidgetBlueprint is required.")));
		TestFalse(TEXT("Null blueprint result"), NullBlueprint.Param<bool>(TEXT("ReturnValue")));

		for (const TCHAR* EmptyName : { TEXT(""), TEXT("  ") })
		{
			UE::UMGEditor::Tests::FScriptCall EmptyFilename(UWidgetBlueprintEditorSubsystem::Get(), TEXT("ExportWidgetPreviewToPNG"));
			EmptyFilename.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
			EmptyFilename.Param<FString>(TEXT("Filename")) = EmptyName;
			TestEqual(FString::Printf(TEXT("Filename '%s'"), EmptyName), EmptyFilename.CallAndCaptureErrors(), FString(TEXT("ExportWidgetPreviewToPNG: Filename is required.")));
		}
	});

	It("Raises a script error and writes nothing when the blueprint has no generated class", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("ExportNoClass"), UBorder::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UClass* GeneratedClass = Blueprint->GeneratedClass;
		Blueprint->GeneratedClass = nullptr;
		ON_SCOPE_EXIT
		{
			Blueprint->GeneratedClass = GeneratedClass;
		};

		const FString Filename = FPaths::Combine(PreviewExportTest::GetOutputDir(), TEXT("NoClass.png"));
		UE::UMGEditor::Tests::FScriptCall Call(UWidgetBlueprintEditorSubsystem::Get(), TEXT("ExportWidgetPreviewToPNG"));
		Call.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		Call.Param<FString>(TEXT("Filename")) = Filename;
		TestEqual(TEXT("Error"), Call.CallAndCaptureErrors(),
			FString::Printf(TEXT("ExportWidgetPreviewToPNG: '%s' has no generated class. Compile it first."), *Blueprint->GetName()));
		TestFalse(TEXT("No file"), IFileManager::Get().FileExists(*Filename));
	});
}

// ============================================================================
// CanSetContentInNamedSlot, AddNewContentToNamedSlot, MoveContentToNamedSlot
// ============================================================================

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_CanSetContentInNamedSlot,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.CanSetContentInNamedSlot", UE::UMGEditor::Tests::Flags)
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_CanSetContentInNamedSlot)

void FWidgetBlueprintEditorSubsystemSpec_CanSetContentInNamedSlot::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	It("reports each rejection with its message and accepts a valid target", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("CanSetSlot"));
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		UWidget* Wrapper = OpTest::AddNamed(Blueprint, UVerticalBox::StaticClass(), TEXT("Wrapper"), Root);
		UWidget* Area = OpTest::AddNamed(Blueprint, UExpandableArea::StaticClass(), TEXT("Area"), Wrapper);
		OpTest::AddToSlot(Blueprint, Area, FName("Header"), UTextBlock::StaticClass(), TEXT("H"));
		INamedSlotInterface* Host = Cast<INamedSlotInterface>(Area);
		UWidget* Fresh = Blueprint->WidgetTree->ConstructWidget<UWidget>(UImage::StaticClass(), FName("Fresh"));
		const OpTest::FUndoProbe Probe;
		FText Error;

		TestFalse(TEXT("null blueprint"), UWidgetBlueprintEditorSubsystem::CanSetContentInNamedSlot(nullptr, Host, FName("Body"), Fresh, Error));
		TestEqual(TEXT("null blueprint error"), Error.ToString(), TEXT("WidgetBlueprint is invalid."));

		TestFalse(TEXT("null host"), UWidgetBlueprintEditorSubsystem::CanSetContentInNamedSlot(Blueprint, nullptr, FName("Body"), Fresh, Error));
		TestEqual(TEXT("null host error"), Error.ToString(), TEXT("Named Slot host is invalid."));

		TestFalse(TEXT("occupied slot"), UWidgetBlueprintEditorSubsystem::CanSetContentInNamedSlot(Blueprint, Host, FName("Header"), Fresh, Error));
		TestEqual(TEXT("occupied error"), Error.ToString(), TEXT("Named Slot already has a child."));

		TestFalse(TEXT("host inside the content"), UWidgetBlueprintEditorSubsystem::CanSetContentInNamedSlot(Blueprint, Host, FName("Body"), Wrapper, Error));
		TestEqual(TEXT("cycle error"), Error.ToString(), TEXT("Can't make widget a child of its children."));

		UWidget* Self = Blueprint->WidgetTree->ConstructWidget<UWidget>(Blueprint->GeneratedClass.Get(), FName("SelfInstance"));
		TestFalse(TEXT("blueprint inside itself"), UWidgetBlueprintEditorSubsystem::CanSetContentInNamedSlot(Blueprint, Host, FName("Body"), Self, Error));
		TestEqual(TEXT("self error"), Error.ToString(), TEXT("Can't add a widget blueprint as a child of itself."));

		Error = FText::GetEmpty();
		TestTrue(TEXT("valid"), UWidgetBlueprintEditorSubsystem::CanSetContentInNamedSlot(Blueprint, Host, FName("Body"), Fresh, Error));
		TestTrue(TEXT("error untouched"), Error.IsEmpty());
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 0);
	});
}

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_AddNewContentToNamedSlot,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.AddNewContentToNamedSlot", UE::UMGEditor::Tests::Flags)
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_AddNewContentToNamedSlot)

void FWidgetBlueprintEditorSubsystemSpec_AddNewContentToNamedSlot::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	It("does nothing for null arguments", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AddSlotNull"));
		UWidget* Area = OpTest::AddNamed(Blueprint, UExpandableArea::StaticClass(), TEXT("Area"), nullptr);
		UWidget* Content = Blueprint->WidgetTree->ConstructWidget<UWidget>(UTextBlock::StaticClass(), FName("Content"));
		OpTest::ResetUndo();
		const OpTest::FUndoProbe Probe;
		UWidgetBlueprintEditorSubsystem::AddNewContentToNamedSlot(nullptr, Cast<INamedSlotInterface>(Area), FName("Header"), Content);
		UWidgetBlueprintEditorSubsystem::AddNewContentToNamedSlot(Blueprint, nullptr, FName("Header"), Content);
		UWidgetBlueprintEditorSubsystem::AddNewContentToNamedSlot(Blueprint, Cast<INamedSlotInterface>(Area), FName("Header"), nullptr);
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Area"));
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 0);
	});

	It("fills the slot in one undo entry and undo empties it", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("AddSlot"));
		UWidget* Area = OpTest::AddNamed(Blueprint, UExpandableArea::StaticClass(), TEXT("Area"), nullptr);
		UWidget* Content = Blueprint->WidgetTree->ConstructWidget<UWidget>(UTextBlock::StaticClass(), FName("Content"));
		OpTest::ResetUndo();
		const OpTest::FUndoProbe Probe;
		UWidgetBlueprintEditorSubsystem::AddNewContentToNamedSlot(Blueprint, Cast<INamedSlotInterface>(Area), FName("Body"), Content);
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 1);
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Area(Body=Content)"));
		TestTrue(TEXT("undo"), GEditor->UndoTransaction());
		TestEqual(TEXT("restored"), OpTest::DescribeTree(Blueprint), TEXT("Area"));
	});
}

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_MoveContentToNamedSlot,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.MoveContentToNamedSlot", UE::UMGEditor::Tests::Flags)
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_MoveContentToNamedSlot)

void FWidgetBlueprintEditorSubsystemSpec_MoveContentToNamedSlot::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	It("does nothing for null arguments", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("MoveSlotNull"));
		UWidget* Area = OpTest::AddNamed(Blueprint, UExpandableArea::StaticClass(), TEXT("Area"), nullptr);
		OpTest::ResetUndo();
		const OpTest::FUndoProbe Probe;
		UWidgetBlueprintEditorSubsystem::MoveContentToNamedSlot(nullptr, Cast<INamedSlotInterface>(Area), FName("Header"), Area);
		UWidgetBlueprintEditorSubsystem::MoveContentToNamedSlot(Blueprint, nullptr, FName("Header"), Area);
		UWidgetBlueprintEditorSubsystem::MoveContentToNamedSlot(Blueprint, Cast<INamedSlotInterface>(Area), FName("Header"), nullptr);
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Area"));
		TestEqual(TEXT("undo entries"), Probe.NewEntries(), 0);
	});

	It("moves a panel child into a slot and relies on the caller for undo", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("MoveSlotFromPanel"));
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		UWidget* Area = OpTest::AddNamed(Blueprint, UExpandableArea::StaticClass(), TEXT("Area"), Root);
		UWidget* Child = OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Child"), Root);
		OpTest::ResetUndo();
		const OpTest::FUndoProbe Probe;
		UWidgetBlueprintEditorSubsystem::MoveContentToNamedSlot(Blueprint, Cast<INamedSlotInterface>(Area), FName("Header"), Child);
		TestEqual(TEXT("undo entries opened by MoveContentToNamedSlot itself"), Probe.NewEntries(), 0);
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Root(Area(Header=Child))"));
	});

	It("moves content from one slot to another on the same host", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("MoveSlotToSlot"));
		UWidget* Area = OpTest::AddNamed(Blueprint, UExpandableArea::StaticClass(), TEXT("Area"), nullptr);
		UWidget* Content = OpTest::AddToSlot(Blueprint, Area, FName("Header"), UTextBlock::StaticClass(), TEXT("Content"));
		UWidgetBlueprintEditorSubsystem::MoveContentToNamedSlot(Blueprint, Cast<INamedSlotInterface>(Area), FName("Body"), Content);
		TestEqual(TEXT("tree"), OpTest::DescribeTree(Blueprint), TEXT("Area(Body=Content)"));
	});
}

// ============================================================================
// UMGDesignerEditorSubsystem
// ============================================================================

namespace UE::UMGEditor::Tests::DesignerSubsystemPrivate
{
	/** A sandbox blueprint whose package starts clean, for cases that check what dirties it. */
	inline UWidgetBlueprint* CreateCleanBlueprint(const TCHAR* Prefix, TSubclassOf<UWidget> RootClass = nullptr)
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(Prefix, RootClass);
		if (Blueprint)
		{
			Blueprint->GetPackage()->SetDirtyFlag(false);
		}
		return Blueprint;
	}

	/** Creates a compiled widget blueprint with a vertical box root holding the buttons "First" and "Second", top to bottom. */
	inline UWidgetBlueprint* CreateTwoButtonBlueprint(const TCHAR* Prefix)
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(Prefix, UVerticalBox::StaticClass());
		if (!Blueprint)
		{
			return nullptr;
		}

		for (const TCHAR* Name : { TEXT("First"), TEXT("Second") })
		{
			if (!OpTest::AddNamed(Blueprint, UButton::StaticClass(), Name, Blueprint->WidgetTree->RootWidget))
			{
				return nullptr;
			}
		}
		UBlueprintEditorLibrary::CompileBlueprint(Blueprint);
		return Blueprint;
	}

	/** Opens the blueprint in the widget editor and runs OnReady once IsReady holds for that editor, or after a timeout. */
	inline void OpenAndWaitUntil(UWidgetBlueprint* Blueprint, TFunction<bool(FWidgetBlueprintEditor&)> IsReady, TFunction<void()> OnReady)
	{
		GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->OpenEditorForAsset(Blueprint);
		const double Deadline = FPlatformTime::Seconds() + 15.0;
		TWeakObjectPtr<UWidgetBlueprint> WeakBlueprint = Blueprint;
		FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda(
			[WeakBlueprint, Deadline, IsReady = MoveTemp(IsReady), OnReady = MoveTemp(OnReady)](float)
		{
			bool bReady = false;
			if (UWidgetBlueprint* OpenBlueprint = WeakBlueprint.Get())
			{
				FWidgetBlueprintEditor* Editor = static_cast<FWidgetBlueprintEditor*>(GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->FindEditorForAsset(OpenBlueprint, false));
				bReady = Editor && IsReady(*Editor);
			}

			if (bReady || FPlatformTime::Seconds() > Deadline)
			{
				OnReady();
				return false;
			}
			return true;
		}));
	}

	/** The designer has painted the preview widget. */
	inline bool IsPreviewLaidOut(FWidgetBlueprintEditor& Editor)
	{
		const UUserWidget* Preview = Editor.GetPreview();
		const TSharedPtr<SWidget> PreviewSlateWidget = Preview ? Preview->GetCachedWidget() : nullptr;
		return PreviewSlateWidget.IsValid() && !PreviewSlateWidget->GetCachedGeometry().GetLocalSize().IsNearlyZero();
	}

	/** The designer has painted the preview widget taller than it is wide if bPortrait, or wider than it is tall otherwise. */
	inline bool IsPreviewLaidOutInOrientation(FWidgetBlueprintEditor& Editor, bool bPortrait)
	{
		if (!IsPreviewLaidOut(Editor))
		{
			return false;
		}
		const FVector2f Size = Editor.GetPreview()->GetCachedWidget()->GetCachedGeometry().GetLocalSize();
		return bPortrait ? Size.Y > Size.X : Size.X > Size.Y;
	}

	inline const FUMGNavigationSimulationResult* Find(const TArray<FUMGNavigationSimulationResult>& Results, const TCHAR* Source, EUINavigation Direction)
	{
		return Results.FindByPredicate([Source, Direction](const FUMGNavigationSimulationResult& Result)
		{
			return Result.SourceWidget == FName(Source) && Result.Direction == Direction;
		});
	}

	/** The editor-wide preview state, so each case can put back what it found. */
	struct FPreviewState
	{
		FString Language;
		bool bEnabled = false;

		static FPreviewState Capture()
		{
			return FPreviewState{ FTextLocalizationManager::Get().GetConfiguredGameLocalizationPreviewLanguage(), FTextLocalizationManager::Get().IsGameLocalizationPreviewEnabled() };
		}
	};

	/**
	 * Runs OnSettled once the preview's enabled flag equals bExpected, or after a timeout.
	 * Enabling and disabling load localization data asynchronously and only then set the final flag.
	 */
	inline void WhenPreviewEnabledIs(bool bExpected, TFunction<void()> OnSettled)
	{
		const double Deadline = FPlatformTime::Seconds() + 15.0;
		FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([bExpected, Deadline, OnSettled = MoveTemp(OnSettled)](float)
		{
			if (FTextLocalizationManager::Get().IsGameLocalizationPreviewEnabled() == bExpected || FPlatformTime::Seconds() > Deadline)
			{
				OnSettled();
				return false;
			}
			return true;
		}));
	}

	/** A localized game culture other than the native one, or an empty string if the game has none. */
	inline FString FindNonNativeCulture()
	{
		const FString NativeCulture = FTextLocalizationManager::Get().GetNativeCultureName(ELocalizedTextSourceCategory::Game);
		for (const FString& CultureName : UUMGDesignerEditorSubsystem::Get()->GetLocalizationPreviewLanguages())
		{
			if (CultureName != NativeCulture)
			{
				return CultureName;
			}
		}
		return FString();
	}

	/** The designer's saved preview screen keys, so the spec leaves the user's settings as it found them. */
	struct FSavedDesignerConfig
	{
		static constexpr const TCHAR* Section = TEXT("UMGEditor.Designer");
		TMap<FString, TOptional<FString>> Values;

		static FSavedDesignerConfig Capture()
		{
			FSavedDesignerConfig Saved;
			for (const TCHAR* Key : { TEXT("PreviewWidth"), TEXT("PreviewHeight"), TEXT("PreviewAspectRatio"), TEXT("bIsInPortraitMode"),
				TEXT("ProfileName"), TEXT("ScaleFactor"), TEXT("bCanPreviewSwapAspectRatio"), TEXT("bCommonResolutionSelected"),
				TEXT("ResolutionWidth"), TEXT("ResolutionHeight") })
			{
				FString Value;
				Saved.Values.Add(Key, GConfig->GetString(Section, Key, Value, GEditorPerProjectIni) ? TOptional<FString>(Value) : TOptional<FString>());
			}
			return Saved;
		}

		void Restore() const
		{
			for (const TPair<FString, TOptional<FString>>& Pair : Values)
			{
				if (Pair.Value.IsSet())
				{
					GConfig->SetString(Section, *Pair.Key, **Pair.Value, GEditorPerProjectIni);
				}
				else
				{
					GConfig->RemoveKey(Section, *Pair.Key, GEditorPerProjectIni);
				}
			}
		}
	};

	/** The first common screen size that matches Predicate, or null. */
	inline const FPlayScreenResolution* FindResolution(TFunctionRef<bool(const FPlayScreenResolution&)> Predicate)
	{
		const ULevelEditorPlaySettings* PlaySettings = GetDefault<ULevelEditorPlaySettings>();
		for (const TArray<FPlayScreenResolution>* Group : { &PlaySettings->PhoneScreenResolutions, &PlaySettings->TabletScreenResolutions,
			&PlaySettings->LaptopScreenResolutions, &PlaySettings->MonitorScreenResolutions, &PlaySettings->TelevisionScreenResolutions })
		{
			for (const FPlayScreenResolution& Resolution : *Group)
			{
				if (Predicate(Resolution))
				{
					return &Resolution;
				}
			}
		}
		return nullptr;
	}
}

namespace DesignerTest = UE::UMGEditor::Tests::DesignerSubsystemPrivate;

// ============================================================================
// UMGDesignerEditorSubsystem.DesignSize
// ============================================================================

BEGIN_DEFINE_SPEC(FUMGDesignerEditorSubsystemSpec_DesignSize,
	"Editor.UMG.UMGDesignerEditorSubsystem.DesignSize", UE::UMGEditor::Tests::Flags)
END_DEFINE_SPEC(FUMGDesignerEditorSubsystemSpec_DesignSize)

void FUMGDesignerEditorSubsystemSpec_DesignSize::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	It("Reports the class defaults on a new blueprint", [this]()
	{
		UWidgetBlueprint* Blueprint = DesignerTest::CreateCleanBlueprint(TEXT("DesignDefaults"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UUMGDesignerEditorSubsystem* Subsystem = UUMGDesignerEditorSubsystem::Get();
		const UUserWidget* ClassDefaults = GetDefault<UUserWidget>();
		TestEqual(TEXT("Size mode"), Subsystem->GetDesignSizeMode(Blueprint), ClassDefaults->DesignSizeMode);
		TestEqual(TEXT("Design time size"), Subsystem->GetDesignTimeSize(Blueprint), ClassDefaults->DesignTimeSize);
	});

	It("Sets every size mode on the generated class default object and marks the blueprint modified", [this]()
	{
		UWidgetBlueprint* Blueprint = DesignerTest::CreateCleanBlueprint(TEXT("DesignSizeMode"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UUMGDesignerEditorSubsystem* Subsystem = UUMGDesignerEditorSubsystem::Get();
		const EDesignPreviewSizeMode Modes[] =
		{
			EDesignPreviewSizeMode::Custom,
			EDesignPreviewSizeMode::CustomOnScreen,
			EDesignPreviewSizeMode::Desired,
			EDesignPreviewSizeMode::DesiredOnScreen,
			EDesignPreviewSizeMode::FillScreen,
		};
		for (const EDesignPreviewSizeMode Mode : Modes)
		{
			Blueprint->GetPackage()->SetDirtyFlag(false);
			Blueprint->Status = BS_UpToDate;

			Subsystem->SetDesignSizeMode(Blueprint, Mode);

			const FString Context = FString::Printf(TEXT("Mode %d"), static_cast<int32>(Mode));
			TestEqual(Context + TEXT(" read back"), Subsystem->GetDesignSizeMode(Blueprint), Mode);
			TestEqual(Context + TEXT(" on the default object"), Blueprint->GeneratedClass->GetDefaultObject<UUserWidget>()->DesignSizeMode, Mode);
			TestTrue(Context + TEXT(" dirties the package"), Blueprint->GetPackage()->IsDirty());
			TestEqual(Context + TEXT(" blueprint status"), Blueprint->Status.GetValue(), BS_Dirty);
		}
	});

	It("Sets the design time size on the generated class default object and marks the blueprint modified", [this]()
	{
		UWidgetBlueprint* Blueprint = DesignerTest::CreateCleanBlueprint(TEXT("DesignTimeSize"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UUMGDesignerEditorSubsystem* Subsystem = UUMGDesignerEditorSubsystem::Get();
		Blueprint->Status = BS_UpToDate;

		Subsystem->SetDesignTimeSize(Blueprint, FVector2D(1920.0, 1080.0));

		TestEqual(TEXT("Read back"), Subsystem->GetDesignTimeSize(Blueprint), FVector2D(1920.0, 1080.0));
		TestEqual(TEXT("On the default object"),
			Blueprint->GeneratedClass->GetDefaultObject<UUserWidget>()->DesignTimeSize, FVector2D(1920.0, 1080.0));
		TestTrue(TEXT("Dirties the package"), Blueprint->GetPackage()->IsDirty());
		TestEqual(TEXT("Blueprint status"), Blueprint->Status.GetValue(), BS_Dirty);

		Subsystem->SetDesignTimeSize(Blueprint, FVector2D::ZeroVector);
		TestEqual(TEXT("Zero is accepted"), Subsystem->GetDesignTimeSize(Blueprint), FVector2D::ZeroVector);
	});

	It("Keeps both settings across a compile", [this]()
	{
		UWidgetBlueprint* Blueprint = DesignerTest::CreateCleanBlueprint(TEXT("DesignCompile"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UUMGDesignerEditorSubsystem* Subsystem = UUMGDesignerEditorSubsystem::Get();
		Subsystem->SetDesignSizeMode(Blueprint, EDesignPreviewSizeMode::CustomOnScreen);
		Subsystem->SetDesignTimeSize(Blueprint, FVector2D(640.0, 480.0));

		if (!TestTrue(TEXT("Compiles"), UBlueprintEditorLibrary::CompileBlueprint(Blueprint)))
		{
			return;
		}

		TestEqual(TEXT("Size mode"), Subsystem->GetDesignSizeMode(Blueprint), EDesignPreviewSizeMode::CustomOnScreen);
		TestEqual(TEXT("Design time size"), Subsystem->GetDesignTimeSize(Blueprint), FVector2D(640.0, 480.0));
	});

	It("Raises no script error on a valid call", [this]()
	{
		UWidgetBlueprint* Blueprint = DesignerTest::CreateCleanBlueprint(TEXT("DesignScriptOk"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UE::UMGEditor::Tests::FScriptCall SetMode(UUMGDesignerEditorSubsystem::Get(), TEXT("SetDesignSizeMode"));
		SetMode.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		SetMode.Param<EDesignPreviewSizeMode>(TEXT("SizeMode")) = EDesignPreviewSizeMode::Desired;
		TestEqual(TEXT("SetDesignSizeMode errors"), SetMode.CallAndCaptureErrors(), FString());

		UE::UMGEditor::Tests::FScriptCall GetMode(UUMGDesignerEditorSubsystem::Get(), TEXT("GetDesignSizeMode"));
		GetMode.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		TestEqual(TEXT("GetDesignSizeMode errors"), GetMode.CallAndCaptureErrors(), FString());
		TestEqual(TEXT("GetDesignSizeMode result"), GetMode.Param<EDesignPreviewSizeMode>(TEXT("ReturnValue")), EDesignPreviewSizeMode::Desired);

		UE::UMGEditor::Tests::FScriptCall SetSize(UUMGDesignerEditorSubsystem::Get(), TEXT("SetDesignTimeSize"));
		SetSize.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		SetSize.Param<FVector2D>(TEXT("Size")) = FVector2D(300.0, 200.0);
		TestEqual(TEXT("SetDesignTimeSize errors"), SetSize.CallAndCaptureErrors(), FString());

		UE::UMGEditor::Tests::FScriptCall GetSize(UUMGDesignerEditorSubsystem::Get(), TEXT("GetDesignTimeSize"));
		GetSize.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		TestEqual(TEXT("GetDesignTimeSize errors"), GetSize.CallAndCaptureErrors(), FString());
		TestEqual(TEXT("GetDesignTimeSize result"), GetSize.Param<FVector2D>(TEXT("ReturnValue")), FVector2D(300.0, 200.0));
	});

	It("Raises a script error for a null blueprint", [this]()
	{
		const FName FunctionNames[] =
		{
			TEXT("GetDesignSizeMode"),
			TEXT("SetDesignSizeMode"),
			TEXT("GetDesignTimeSize"),
			TEXT("SetDesignTimeSize"),
		};
		for (const FName FunctionName : FunctionNames)
		{
			UE::UMGEditor::Tests::FScriptCall Call(UUMGDesignerEditorSubsystem::Get(), FunctionName);
			Call.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = nullptr;
			TestEqual(FunctionName.ToString(), Call.CallAndCaptureErrors(), FunctionName.ToString() + TEXT(": WidgetBlueprint is required."));
		}
	});

	It("Raises a script error and changes nothing when the blueprint has no generated class", [this]()
	{
		UWidgetBlueprint* Blueprint = DesignerTest::CreateCleanBlueprint(TEXT("DesignNoClass"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UClass* GeneratedClass = Blueprint->GeneratedClass;
		Blueprint->GeneratedClass = nullptr;
		ON_SCOPE_EXIT
		{
			Blueprint->GeneratedClass = GeneratedClass;
		};

		UE::UMGEditor::Tests::FScriptCall SetMode(UUMGDesignerEditorSubsystem::Get(), TEXT("SetDesignSizeMode"));
		SetMode.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		SetMode.Param<EDesignPreviewSizeMode>(TEXT("SizeMode")) = EDesignPreviewSizeMode::Custom;
		TestEqual(TEXT("Error"), SetMode.CallAndCaptureErrors(),
			FString::Printf(TEXT("SetDesignSizeMode: '%s' has no generated class. Compile it first."), *Blueprint->GetName()));
		TestFalse(TEXT("Package stays clean"), Blueprint->GetPackage()->IsDirty());
	});

	It("Raises a script error and keeps the old size for a negative size", [this]()
	{
		UWidgetBlueprint* Blueprint = DesignerTest::CreateCleanBlueprint(TEXT("DesignNegative"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UUMGDesignerEditorSubsystem::Get()->SetDesignTimeSize(Blueprint, FVector2D(800.0, 600.0));
		Blueprint->GetPackage()->SetDirtyFlag(false);

		const FVector2D NegativeSizes[] = { FVector2D(-1.0, 600.0), FVector2D(800.0, -1.0) };
		for (const FVector2D& NegativeSize : NegativeSizes)
		{
			UE::UMGEditor::Tests::FScriptCall SetSize(UUMGDesignerEditorSubsystem::Get(), TEXT("SetDesignTimeSize"));
			SetSize.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
			SetSize.Param<FVector2D>(TEXT("Size")) = NegativeSize;
			TestEqual(NegativeSize.ToString(), SetSize.CallAndCaptureErrors(),
				FString::Printf(TEXT("SetDesignTimeSize: Size (%g, %g) cannot be negative."), NegativeSize.X, NegativeSize.Y));
		}

		TestEqual(TEXT("Size unchanged"), UUMGDesignerEditorSubsystem::Get()->GetDesignTimeSize(Blueprint), FVector2D(800.0, 600.0));
		TestFalse(TEXT("Package stays clean"), Blueprint->GetPackage()->IsDirty());
	});
}

// ============================================================================
// UMGDesignerEditorSubsystem.HideAndLock
// ============================================================================

BEGIN_DEFINE_SPEC(FUMGDesignerEditorSubsystemSpec_HideAndLock,
	"Editor.UMG.UMGDesignerEditorSubsystem.HideAndLock", UE::UMGEditor::Tests::Flags)
END_DEFINE_SPEC(FUMGDesignerEditorSubsystemSpec_HideAndLock)

void FUMGDesignerEditorSubsystemSpec_HideAndLock::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	It("Hides and shows only the given widget", [this]()
	{
		UWidgetBlueprint* Blueprint = DesignerTest::CreateCleanBlueprint(TEXT("FlagsHidden"), UVerticalBox::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UWidget* Root = Blueprint->WidgetTree->RootWidget;
		UWidget* Child = OpTest::AddNamed(Blueprint, UImage::StaticClass(), TEXT("Child"), Root);
		if (!TestNotNull(TEXT("Child"), Child))
		{
			return;
		}
		Blueprint->GetPackage()->SetDirtyFlag(false);

		UUMGDesignerEditorSubsystem* Subsystem = UUMGDesignerEditorSubsystem::Get();
		TestFalse(TEXT("Visible by default"), Subsystem->IsWidgetHiddenInDesigner(Blueprint, Root));

		Subsystem->SetWidgetHiddenInDesigner(Blueprint, Root, true);
		TestTrue(TEXT("Hidden"), Subsystem->IsWidgetHiddenInDesigner(Blueprint, Root));
		TestTrue(TEXT("Template flag"), static_cast<bool>(Root->bHiddenInDesigner));
		TestFalse(TEXT("Child keeps its own flag"), Subsystem->IsWidgetHiddenInDesigner(Blueprint, Child));
		TestFalse(TEXT("Child is not visible in the designer through its parent"), Child->IsVisibleInDesigner());
		TestFalse(TEXT("Package stays clean, as with the Hierarchy eye icon"), Blueprint->GetPackage()->IsDirty());

		Subsystem->SetWidgetHiddenInDesigner(Blueprint, Root, false);
		TestFalse(TEXT("Shown again"), Subsystem->IsWidgetHiddenInDesigner(Blueprint, Root));
	});

	It("Locks a widget and every descendant, including named slot content", [this]()
	{
		UWidgetBlueprint* Blueprint = DesignerTest::CreateCleanBlueprint(TEXT("FlagsLockTree"), UVerticalBox::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		// Root(VerticalBox)( Frame(Border)(Img), Area(ExpandableArea)(Header=Title) )
		UWidget* Root = Blueprint->WidgetTree->RootWidget;
		UWidget* Frame = OpTest::AddNamed(Blueprint, UBorder::StaticClass(), TEXT("Frame"), Root);
		UWidget* Img = OpTest::AddNamed(Blueprint, UImage::StaticClass(), TEXT("Img"), Frame);
		UWidget* Area = OpTest::AddNamed(Blueprint, UExpandableArea::StaticClass(), TEXT("Area"), Root);
		UWidget* Title = Blueprint->WidgetTree->ConstructWidget<UWidget>(UTextBlock::StaticClass(), FName(TEXT("Title")));
		UWidgetBlueprintEditorSubsystem::AddNewContentToNamedSlot(Blueprint, Cast<INamedSlotInterface>(Area), FName(TEXT("Header")), Title);
		if (!TestTrue(TEXT("Tree built"), Frame && Img && Area && Blueprint->WidgetTree->FindWidget(FName(TEXT("Title"))) == Title))
		{
			return;
		}

		UUMGDesignerEditorSubsystem* Subsystem = UUMGDesignerEditorSubsystem::Get();
		Subsystem->SetWidgetLockedInDesigner(Blueprint, Root, true, true);

		for (UWidget* Widget : { Root, Frame, Img, Area, Title })
		{
			TestTrue(Widget->GetName() + TEXT(" locked"), Subsystem->IsWidgetLockedInDesigner(Blueprint, Widget));
		}
	});

	It("Changes only the given widget when children are excluded", [this]()
	{
		UWidgetBlueprint* Blueprint = DesignerTest::CreateCleanBlueprint(TEXT("FlagsLockSingle"), UVerticalBox::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UWidget* Root = Blueprint->WidgetTree->RootWidget;
		UWidget* Frame = OpTest::AddNamed(Blueprint, UBorder::StaticClass(), TEXT("Frame"), Root);
		if (!TestNotNull(TEXT("Frame"), Frame))
		{
			return;
		}
		Blueprint->GetPackage()->SetDirtyFlag(false);

		UUMGDesignerEditorSubsystem* Subsystem = UUMGDesignerEditorSubsystem::Get();
		Subsystem->SetWidgetLockedInDesigner(Blueprint, Root, true, true);
		Subsystem->SetWidgetLockedInDesigner(Blueprint, Root, false, false);

		TestFalse(TEXT("Root unlocked"), Subsystem->IsWidgetLockedInDesigner(Blueprint, Root));
		TestTrue(TEXT("Child stays locked"), Subsystem->IsWidgetLockedInDesigner(Blueprint, Frame));
		TestFalse(TEXT("Package stays clean, as with the Hierarchy lock icon"), Blueprint->GetPackage()->IsDirty());
	});

	It("Raises no script error on a valid call", [this]()
	{
		UWidgetBlueprint* Blueprint = DesignerTest::CreateCleanBlueprint(TEXT("FlagsScriptOk"), UVerticalBox::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UWidget* Root = Blueprint->WidgetTree->RootWidget;

		UE::UMGEditor::Tests::FScriptCall SetHidden(UUMGDesignerEditorSubsystem::Get(), TEXT("SetWidgetHiddenInDesigner"));
		SetHidden.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		SetHidden.Param<UWidget*>(TEXT("Widget")) = Root;
		SetHidden.Param<bool>(TEXT("bHidden")) = true;
		TestEqual(TEXT("SetWidgetHiddenInDesigner errors"), SetHidden.CallAndCaptureErrors(), FString());

		UE::UMGEditor::Tests::FScriptCall IsHidden(UUMGDesignerEditorSubsystem::Get(), TEXT("IsWidgetHiddenInDesigner"));
		IsHidden.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		IsHidden.Param<UWidget*>(TEXT("Widget")) = Root;
		TestEqual(TEXT("IsWidgetHiddenInDesigner errors"), IsHidden.CallAndCaptureErrors(), FString());
		TestTrue(TEXT("IsWidgetHiddenInDesigner result"), IsHidden.Param<bool>(TEXT("ReturnValue")));

		UE::UMGEditor::Tests::FScriptCall SetLocked(UUMGDesignerEditorSubsystem::Get(), TEXT("SetWidgetLockedInDesigner"));
		SetLocked.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		SetLocked.Param<UWidget*>(TEXT("Widget")) = Root;
		SetLocked.Param<bool>(TEXT("bLocked")) = true;
		SetLocked.Param<bool>(TEXT("bIncludeChildren")) = true;
		TestEqual(TEXT("SetWidgetLockedInDesigner errors"), SetLocked.CallAndCaptureErrors(), FString());

		UE::UMGEditor::Tests::FScriptCall IsLocked(UUMGDesignerEditorSubsystem::Get(), TEXT("IsWidgetLockedInDesigner"));
		IsLocked.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		IsLocked.Param<UWidget*>(TEXT("Widget")) = Root;
		TestEqual(TEXT("IsWidgetLockedInDesigner errors"), IsLocked.CallAndCaptureErrors(), FString());
		TestTrue(TEXT("IsWidgetLockedInDesigner result"), IsLocked.Param<bool>(TEXT("ReturnValue")));
	});

	It("Raises a script error for a null blueprint or widget", [this]()
	{
		UWidgetBlueprint* Blueprint = DesignerTest::CreateCleanBlueprint(TEXT("FlagsNull"), UVerticalBox::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		const FName FunctionNames[] =
		{
			TEXT("IsWidgetHiddenInDesigner"),
			TEXT("SetWidgetHiddenInDesigner"),
			TEXT("IsWidgetLockedInDesigner"),
			TEXT("SetWidgetLockedInDesigner"),
		};
		for (const FName FunctionName : FunctionNames)
		{
			UE::UMGEditor::Tests::FScriptCall NullBlueprint(UUMGDesignerEditorSubsystem::Get(), FunctionName);
			NullBlueprint.Param<UWidget*>(TEXT("Widget")) = Blueprint->WidgetTree->RootWidget;
			TestEqual(FunctionName.ToString() + TEXT(" null blueprint"), NullBlueprint.CallAndCaptureErrors(),
				FunctionName.ToString() + TEXT(": WidgetBlueprint and Widget are required."));

			UE::UMGEditor::Tests::FScriptCall NullWidget(UUMGDesignerEditorSubsystem::Get(), FunctionName);
			NullWidget.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
			TestEqual(FunctionName.ToString() + TEXT(" null widget"), NullWidget.CallAndCaptureErrors(),
				FunctionName.ToString() + TEXT(": WidgetBlueprint and Widget are required."));
		}
	});

	It("Raises a script error and changes nothing for a widget from another blueprint", [this]()
	{
		UWidgetBlueprint* Blueprint = DesignerTest::CreateCleanBlueprint(TEXT("FlagsOwner"), UVerticalBox::StaticClass());
		UWidgetBlueprint* OtherBlueprint = DesignerTest::CreateCleanBlueprint(TEXT("FlagsOther"), UVerticalBox::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint) || !TestNotNull(TEXT("OtherBlueprint"), OtherBlueprint))
		{
			return;
		}

		UWidget* OtherRoot = OtherBlueprint->WidgetTree->RootWidget;

		UE::UMGEditor::Tests::FScriptCall SetHidden(UUMGDesignerEditorSubsystem::Get(), TEXT("SetWidgetHiddenInDesigner"));
		SetHidden.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		SetHidden.Param<UWidget*>(TEXT("Widget")) = OtherRoot;
		SetHidden.Param<bool>(TEXT("bHidden")) = true;
		TestEqual(TEXT("SetWidgetHiddenInDesigner"), SetHidden.CallAndCaptureErrors(),
			FString(TEXT("SetWidgetHiddenInDesigner: Widget does not belong to WidgetBlueprint.")));

		UE::UMGEditor::Tests::FScriptCall SetLocked(UUMGDesignerEditorSubsystem::Get(), TEXT("SetWidgetLockedInDesigner"));
		SetLocked.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		SetLocked.Param<UWidget*>(TEXT("Widget")) = OtherRoot;
		SetLocked.Param<bool>(TEXT("bLocked")) = true;
		SetLocked.Param<bool>(TEXT("bIncludeChildren")) = true;
		TestEqual(TEXT("SetWidgetLockedInDesigner"), SetLocked.CallAndCaptureErrors(),
			FString(TEXT("SetWidgetLockedInDesigner: Widget does not belong to WidgetBlueprint.")));

		TestFalse(TEXT("Still visible"), static_cast<bool>(OtherRoot->bHiddenInDesigner));
		TestFalse(TEXT("Still unlocked"), OtherRoot->IsLockedInDesigner());
	});
}

// ============================================================================
// UMGDesignerEditorSubsystem.LocalizationPreview
// ============================================================================

BEGIN_DEFINE_SPEC(FUMGDesignerEditorSubsystemSpec_LocalizationPreview,
	"Editor.UMG.UMGDesignerEditorSubsystem.LocalizationPreview", UE::UMGEditor::Tests::Flags)
	DesignerTest::FPreviewState SavedState;
END_DEFINE_SPEC(FUMGDesignerEditorSubsystemSpec_LocalizationPreview)

void FUMGDesignerEditorSubsystemSpec_LocalizationPreview::Define()
{
	BeforeEach([this]()
	{
		SavedState = DesignerTest::FPreviewState::Capture();
	});

	LatentAfterEach([this](const FDoneDelegate& Done)
	{
		FTextLocalizationManager::Get().ConfigureGameLocalizationPreviewLanguage(SavedState.Language);
		UUMGDesignerEditorSubsystem::Get()->SetLocalizationPreviewEnabled(SavedState.bEnabled);
		DesignerTest::WhenPreviewEnabledIs(SavedState.bEnabled, [Done]()
		{
			Done.Execute();
		});
	});

	It("Lists only valid cultures", [this]()
	{
		for (const FString& CultureName : UUMGDesignerEditorSubsystem::Get()->GetLocalizationPreviewLanguages())
		{
			TestTrue(CultureName + TEXT(" is a culture"), FInternationalization::Get().GetCulture(CultureName).IsValid());
		}
	});

	LatentIt("Sets a language and turns the preview on", [this](const FDoneDelegate& Done)
	{
		const FString Culture = DesignerTest::FindNonNativeCulture();
		if (Culture.IsEmpty())
		{
			AddInfo(TEXT("The game has no localized culture besides the native one."));
			Done.Execute();
			return;
		}

		UUMGDesignerEditorSubsystem::Get()->SetLocalizationPreviewLanguage(Culture);
		TestEqual(TEXT("Language"), UUMGDesignerEditorSubsystem::Get()->GetLocalizationPreviewLanguage(), Culture);
		TestEqual(TEXT("Localization manager language"), FTextLocalizationManager::Get().GetConfiguredGameLocalizationPreviewLanguage(), Culture);

		DesignerTest::WhenPreviewEnabledIs(true, [this, Done]()
		{
			TestTrue(TEXT("Enabled"), UUMGDesignerEditorSubsystem::Get()->IsLocalizationPreviewEnabled());
			Done.Execute();
		});
	});

	LatentIt("Turns the preview off when None is chosen", [this](const FDoneDelegate& Done)
	{
		UUMGDesignerEditorSubsystem::Get()->SetLocalizationPreviewLanguage(FString());
		TestEqual(TEXT("Language"), UUMGDesignerEditorSubsystem::Get()->GetLocalizationPreviewLanguage(), FString());

		DesignerTest::WhenPreviewEnabledIs(false, [this, Done]()
		{
			TestFalse(TEXT("Previewing the native language counts as off"), UUMGDesignerEditorSubsystem::Get()->IsLocalizationPreviewEnabled());
			Done.Execute();
		});
	});

	LatentIt("Turns the preview off and on without changing the language", [this](const FDoneDelegate& Done)
	{
		const FString Culture = DesignerTest::FindNonNativeCulture();
		if (Culture.IsEmpty())
		{
			AddInfo(TEXT("The game has no localized culture besides the native one."));
			Done.Execute();
			return;
		}

		UUMGDesignerEditorSubsystem::Get()->SetLocalizationPreviewLanguage(Culture);
		DesignerTest::WhenPreviewEnabledIs(true, [this, Done, Culture]()
		{
			UUMGDesignerEditorSubsystem::Get()->SetLocalizationPreviewEnabled(false);
			DesignerTest::WhenPreviewEnabledIs(false, [this, Done, Culture]()
			{
				TestFalse(TEXT("Off"), UUMGDesignerEditorSubsystem::Get()->IsLocalizationPreviewEnabled());
				TestEqual(TEXT("Language after off"), UUMGDesignerEditorSubsystem::Get()->GetLocalizationPreviewLanguage(), Culture);

				UUMGDesignerEditorSubsystem::Get()->SetLocalizationPreviewEnabled(true);
				DesignerTest::WhenPreviewEnabledIs(true, [this, Done, Culture]()
				{
					TestTrue(TEXT("On"), UUMGDesignerEditorSubsystem::Get()->IsLocalizationPreviewEnabled());
					TestEqual(TEXT("Language after on"), UUMGDesignerEditorSubsystem::Get()->GetLocalizationPreviewLanguage(), Culture);
					Done.Execute();
				});
			});
		});
	});

	It("Raises no script error on valid calls", [this]()
	{
		UE::UMGEditor::Tests::FScriptCall SetLanguage(UUMGDesignerEditorSubsystem::Get(), TEXT("SetLocalizationPreviewLanguage"));
		SetLanguage.Param<FString>(TEXT("Culture")) = FString();
		TestEqual(TEXT("SetLocalizationPreviewLanguage errors"), SetLanguage.CallAndCaptureErrors(), FString());

		UE::UMGEditor::Tests::FScriptCall GetLanguages(UUMGDesignerEditorSubsystem::Get(), TEXT("GetLocalizationPreviewLanguages"));
		TestEqual(TEXT("GetLocalizationPreviewLanguages errors"), GetLanguages.CallAndCaptureErrors(), FString());
		TestEqual(TEXT("GetLocalizationPreviewLanguages result"), GetLanguages.Param<TArray<FString>>(TEXT("ReturnValue")),
			UUMGDesignerEditorSubsystem::Get()->GetLocalizationPreviewLanguages());

		UE::UMGEditor::Tests::FScriptCall SetEnabled(UUMGDesignerEditorSubsystem::Get(), TEXT("SetLocalizationPreviewEnabled"));
		SetEnabled.Param<bool>(TEXT("bEnabled")) = false;
		TestEqual(TEXT("SetLocalizationPreviewEnabled errors"), SetEnabled.CallAndCaptureErrors(), FString());
	});

	It("Raises a script error and changes nothing for a culture the game is not localized into", [this]()
	{
		const DesignerTest::FPreviewState Before = DesignerTest::FPreviewState::Capture();

		UE::UMGEditor::Tests::FScriptCall SetLanguage(UUMGDesignerEditorSubsystem::Get(), TEXT("SetLocalizationPreviewLanguage"));
		SetLanguage.Param<FString>(TEXT("Culture")) = TEXT("not-a-culture");
		const FString Errors = SetLanguage.CallAndCaptureErrors();
		TestTrue(TEXT("Error names the culture"), Errors.StartsWith(TEXT("SetLocalizationPreviewLanguage: 'not-a-culture' is not a culture the game is localized into.")));

		TestEqual(TEXT("Language unchanged"), UUMGDesignerEditorSubsystem::Get()->GetLocalizationPreviewLanguage(), Before.Language);
		TestEqual(TEXT("Enabled unchanged"), UUMGDesignerEditorSubsystem::Get()->IsLocalizationPreviewEnabled(), Before.bEnabled);
	});
}

// ============================================================================
// UMGDesignerEditorSubsystem.NavigationSimulation
// ============================================================================

BEGIN_DEFINE_SPEC(FUMGDesignerEditorSubsystemSpec_NavigationSimulation,
	"Editor.UMG.UMGDesignerEditorSubsystem.NavigationSimulation", UE::UMGEditor::Tests::Flags | EAutomationTestFlags::NonNullRHI)
END_DEFINE_SPEC(FUMGDesignerEditorSubsystemSpec_NavigationSimulation)

void FUMGDesignerEditorSubsystemSpec_NavigationSimulation::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	LatentIt("Simulates the four directions from every focusable widget", [this](const FDoneDelegate& Done)
	{
		UWidgetBlueprint* Blueprint = DesignerTest::CreateTwoButtonBlueprint(TEXT("NavFour"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			Done.Execute();
			return;
		}

		DesignerTest::OpenAndWaitUntil(Blueprint, &DesignerTest::IsPreviewLaidOut, [this, Blueprint, Done]()
		{
			const TArray<FUMGNavigationSimulationResult> Results = UUMGDesignerEditorSubsystem::Get()->SimulateNavigation(Blueprint);
			for (const TCHAR* Source : { TEXT("First"), TEXT("Second") })
			{
				for (const EUINavigation Direction : { EUINavigation::Up, EUINavigation::Down, EUINavigation::Left, EUINavigation::Right })
				{
					TestNotNull(FString::Printf(TEXT("%s %s"), Source, *UEnum::GetValueAsString(Direction)),
						DesignerTest::Find(Results, Source, Direction));
				}
			}

			const FUMGNavigationSimulationResult* FirstDown = DesignerTest::Find(Results, TEXT("First"), EUINavigation::Down);
			const FUMGNavigationSimulationResult* SecondUp = DesignerTest::Find(Results, TEXT("Second"), EUINavigation::Up);
			if (TestNotNull(TEXT("First Down"), FirstDown) && TestNotNull(TEXT("Second Up"), SecondUp))
			{
				TestEqual(TEXT("First Down reaches Second"), FirstDown->DestinationWidget, FName(TEXT("Second")));
				TestTrue(TEXT("First Down is handled"), FirstDown->bIsHandled);
				TestFalse(TEXT("First Down source Slate widget is reported"), FirstDown->SourceSlateWidget.IsEmpty());
				TestEqual(TEXT("Second Up reaches First"), SecondUp->DestinationWidget, FName(TEXT("First")));
			}

			GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->CloseAllEditorsForAsset(Blueprint);
			Done.Execute();
		});
	});

	LatentIt("Simulates only the requested direction", [this](const FDoneDelegate& Done)
	{
		UWidgetBlueprint* Blueprint = DesignerTest::CreateTwoButtonBlueprint(TEXT("NavDown"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			Done.Execute();
			return;
		}

		DesignerTest::OpenAndWaitUntil(Blueprint, &DesignerTest::IsPreviewLaidOut, [this, Blueprint, Done]()
		{
			const TArray<FUMGNavigationSimulationResult> Results = UUMGDesignerEditorSubsystem::Get()->SimulateNavigation(
				Blueprint, 0, EUMGNavigationSimulationGenesis::Keyboard, EUINavigation::Down);
			TestTrue(TEXT("Has results"), Results.Num() > 0);
			for (const FUMGNavigationSimulationResult& Result : Results)
			{
				TestEqual(TEXT("Direction"), Result.Direction, EUINavigation::Down);
			}

			GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->CloseAllEditorsForAsset(Blueprint);
			Done.Execute();
		});
	});

	LatentIt("Raises no script error on a valid call", [this](const FDoneDelegate& Done)
	{
		UWidgetBlueprint* Blueprint = DesignerTest::CreateTwoButtonBlueprint(TEXT("NavScriptOk"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			Done.Execute();
			return;
		}

		DesignerTest::OpenAndWaitUntil(Blueprint, &DesignerTest::IsPreviewLaidOut, [this, Blueprint, Done]()
		{
			UE::UMGEditor::Tests::FScriptCall Call(UUMGDesignerEditorSubsystem::Get(), TEXT("SimulateNavigation"));
			Call.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
			Call.Param<EUMGNavigationSimulationGenesis>(TEXT("Genesis")) = EUMGNavigationSimulationGenesis::Controller;
			Call.Param<EUINavigation>(TEXT("Direction")) = EUINavigation::Invalid;
			TestEqual(TEXT("Errors"), Call.CallAndCaptureErrors(), FString());
			TestTrue(TEXT("Has results"), Call.Param<TArray<FUMGNavigationSimulationResult>>(TEXT("ReturnValue")).Num() > 0);

			GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->CloseAllEditorsForAsset(Blueprint);
			Done.Execute();
		});
	});

	It("Raises a script error when the blueprint is not open in the widget editor", [this]()
	{
		UWidgetBlueprint* Blueprint = DesignerTest::CreateTwoButtonBlueprint(TEXT("NavNotOpen"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UE::UMGEditor::Tests::FScriptCall Call(UUMGDesignerEditorSubsystem::Get(), TEXT("SimulateNavigation"));
		Call.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		Call.Param<EUINavigation>(TEXT("Direction")) = EUINavigation::Invalid;
		TestEqual(TEXT("Error"), Call.CallAndCaptureErrors(),
			FString::Printf(TEXT("SimulateNavigation: Open '%s' in the widget editor first. The simulation runs on the designer preview."), *Blueprint->GetName()));
		TestEqual(TEXT("Result count"), Call.Param<TArray<FUMGNavigationSimulationResult>>(TEXT("ReturnValue")).Num(), 0);
	});

	It("Raises a script error for a null blueprint, a negative user or an out of range direction", [this]()
	{
		UWidgetBlueprint* Blueprint = DesignerTest::CreateTwoButtonBlueprint(TEXT("NavBadArgs"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UE::UMGEditor::Tests::FScriptCall NullBlueprint(UUMGDesignerEditorSubsystem::Get(), TEXT("SimulateNavigation"));
		TestEqual(TEXT("Null blueprint"), NullBlueprint.CallAndCaptureErrors(), FString(TEXT("SimulateNavigation: WidgetBlueprint is required.")));

		UE::UMGEditor::Tests::FScriptCall NegativeUser(UUMGDesignerEditorSubsystem::Get(), TEXT("SimulateNavigation"));
		NegativeUser.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		NegativeUser.Param<int32>(TEXT("UserIndex")) = -1;
		TestEqual(TEXT("Negative user"), NegativeUser.CallAndCaptureErrors(), FString(TEXT("SimulateNavigation: UserIndex -1 cannot be negative.")));

		UE::UMGEditor::Tests::FScriptCall BadDirection(UUMGDesignerEditorSubsystem::Get(), TEXT("SimulateNavigation"));
		BadDirection.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		BadDirection.Param<EUINavigation>(TEXT("Direction")) = EUINavigation::Num;
		TestEqual(TEXT("Bad direction"), BadDirection.CallAndCaptureErrors(), FString(TEXT("SimulateNavigation: Direction must be a navigation direction or Invalid.")));
		TestEqual(TEXT("Bad direction result"), BadDirection.Param<TArray<FUMGNavigationSimulationResult>>(TEXT("ReturnValue")).Num(), 0);
	});

	It("Raises a script error when the blueprint has no generated class", [this]()
	{
		UWidgetBlueprint* Blueprint = DesignerTest::CreateTwoButtonBlueprint(TEXT("NavNoClass"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UClass* GeneratedClass = Blueprint->GeneratedClass;
		Blueprint->GeneratedClass = nullptr;
		ON_SCOPE_EXIT
		{
			Blueprint->GeneratedClass = GeneratedClass;
		};

		UE::UMGEditor::Tests::FScriptCall Call(UUMGDesignerEditorSubsystem::Get(), TEXT("SimulateNavigation"));
		Call.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		TestEqual(TEXT("Error"), Call.CallAndCaptureErrors(),
			FString::Printf(TEXT("SimulateNavigation: '%s' has no generated class. Compile it first."), *Blueprint->GetName()));
	});
}

// ============================================================================
// WidgetBlueprint.EditorSubsystem.CanvasSlotAnchors
// ============================================================================

namespace UE::UMGEditor::Tests::CanvasSlotAnchorsPrivate
{
	inline FAnchorData MakeLayout(const FMargin& Offsets, const FAnchors& Anchors, const FVector2D& Alignment = FVector2D::ZeroVector)
	{
		FAnchorData Layout;
		Layout.Offsets = Offsets;
		Layout.Anchors = Anchors;
		Layout.Alignment = Alignment;
		return Layout;
	}

	/** The start layout of the fixture's "Img". */
	inline FAnchorData StartLayout()
	{
		return MakeLayout(FMargin(300.0f, 200.0f, 100.0f, 30.0f), FAnchors(0.0f));
	}

	/** Every value rounded to two decimals, so a mismatch shows the whole layout; adding 0 turns -0 into 0. */
	inline FString Describe(const FAnchorData& Layout)
	{
		const auto Round = [](double Value)
		{
			return FMath::RoundToDouble(Value * 100.0) / 100.0 + 0.0;
		};
		return FString::Printf(TEXT("Offsets(%.2f, %.2f, %.2f, %.2f) Anchors(%.2f, %.2f, %.2f, %.2f) Alignment(%.2f, %.2f)"),
			Round(Layout.Offsets.Left), Round(Layout.Offsets.Top), Round(Layout.Offsets.Right), Round(Layout.Offsets.Bottom),
			Round(Layout.Anchors.Minimum.X), Round(Layout.Anchors.Minimum.Y), Round(Layout.Anchors.Maximum.X), Round(Layout.Anchors.Maximum.Y),
			Round(Layout.Alignment.X), Round(Layout.Alignment.Y));
	}

	/** A compiled blueprint at a 1000x500 custom design size, so a kept position has exact numbers. */
	inline UWidgetBlueprint* CreateBlueprint(const TCHAR* Prefix)
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(Prefix, UCanvasPanel::StaticClass());
		UWidget* Root = Blueprint ? Blueprint->WidgetTree->RootWidget.Get() : nullptr;
		UWidget* Image = Root ? OpTest::AddNamed(Blueprint, UImage::StaticClass(), TEXT("Img"), Root) : nullptr;
		UWidget* Box = Image ? OpTest::AddNamed(Blueprint, UVerticalBox::StaticClass(), TEXT("Box"), Root) : nullptr;
		if (!Box || !OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Txt"), Box))
		{
			return nullptr;
		}

		CastChecked<UCanvasPanelSlot>(Image->Slot)->SetLayout(StartLayout());
		UUMGDesignerEditorSubsystem::Get()->SetDesignSizeMode(Blueprint, EDesignPreviewSizeMode::Custom);
		UUMGDesignerEditorSubsystem::Get()->SetDesignTimeSize(Blueprint, FVector2D(1000.0, 500.0));
		UBlueprintEditorLibrary::CompileBlueprint(Blueprint);
		return Blueprint;
	}

	inline UCanvasPanelSlot* FindImageSlot(UWidgetBlueprint* Blueprint)
	{
		return Cast<UCanvasPanelSlot>(OpTest::Find(Blueprint, TEXT("Img"))->Slot);
	}

	inline UCanvasPanelSlot* FindPreviewImageSlot(FWidgetBlueprintEditor& Editor)
	{
		const UWidget* PreviewImage = Editor.GetPreview() ? Editor.GetPreview()->GetWidgetFromName(FName(TEXT("Img"))) : nullptr;
		return PreviewImage ? Cast<UCanvasPanelSlot>(PreviewImage->Slot) : nullptr;
	}

	inline FWidgetBlueprintEditor* FindEditor(UWidgetBlueprint* Blueprint)
	{
		return static_cast<FWidgetBlueprintEditor*>(GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->FindEditorForAsset(Blueprint, false));
	}

	/** Calls SetCanvasSlotAnchors through a script frame, like Python, and returns the script errors it raised. */
	inline FString CallAndCaptureErrors(UWidgetBlueprint* Blueprint, UWidget* Widget, const FAnchors& Anchors, bool bPreservePosition,
		FAnchorData* OutLayout = nullptr)
	{
		FScriptCall Call(UWidgetBlueprintEditorSubsystem::Get(), TEXT("SetCanvasSlotAnchors"));
		Call.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		Call.Param<UWidget*>(TEXT("Widget")) = Widget;
		Call.Param<FAnchors>(TEXT("Anchors")) = Anchors;
		Call.Param<bool>(TEXT("bPreservePosition")) = bPreservePosition;
		const FString Errors = Call.CallAndCaptureErrors();
		if (OutLayout)
		{
			*OutLayout = Call.Param<FAnchorData>(TEXT("ReturnValue"));
		}
		return Errors;
	}
}

namespace CanvasAnchorsTest = UE::UMGEditor::Tests::CanvasSlotAnchorsPrivate;

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_CanvasSlotAnchors,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.CanvasSlotAnchors", UE::UMGEditor::Tests::Flags | EAutomationTestFlags::NonNullRHI)
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_CanvasSlotAnchors)

void FWidgetBlueprintEditorSubsystemSpec_CanvasSlotAnchors::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	// The undo history would otherwise keep the test blueprints alive.
	AfterEach([this]()
	{
		OpTest::ResetUndo();
	});

	It("Sets the anchors and keeps the offsets without bPreservePosition, as one undo step", [this]()
	{
		UWidgetBlueprint* Blueprint = CanvasAnchorsTest::CreateBlueprint(TEXT("AnchorsKeepOffsets"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UCanvasPanelSlot* ImageSlot = CanvasAnchorsTest::FindImageSlot(Blueprint);
		Blueprint->GetPackage()->SetDirtyFlag(false);
		OpTest::ResetUndo();
		const OpTest::FUndoProbe Probe;

		const FAnchorData Returned = UWidgetBlueprintEditorSubsystem::Get()->SetCanvasSlotAnchors(
			Blueprint, OpTest::Find(Blueprint, TEXT("Img")), FAnchors(0.5f), /*bPreservePosition=*/false);
		const FString Expected = CanvasAnchorsTest::Describe(CanvasAnchorsTest::MakeLayout(FMargin(300.0f, 200.0f, 100.0f, 30.0f), FAnchors(0.5f)));
		TestEqual(TEXT("Returned layout"), CanvasAnchorsTest::Describe(Returned), Expected);
		TestEqual(TEXT("Template layout"), CanvasAnchorsTest::Describe(ImageSlot->GetLayout()), Expected);
		TestEqual(TEXT("Undo entries"), Probe.NewEntries(), 1);
		TestTrue(TEXT("Package dirty"), Blueprint->GetPackage()->IsDirty());

		TestTrue(TEXT("Undo"), GEditor->UndoTransaction());
		TestEqual(TEXT("Undo restores the layout"), CanvasAnchorsTest::Describe(ImageSlot->GetLayout()),
			CanvasAnchorsTest::Describe(CanvasAnchorsTest::StartLayout()));
	});

	It("Moves the widget onto its anchors with bResetPosition and sets the alignment with bMatchAlignment", [this]()
	{
		UWidgetBlueprint* Blueprint = CanvasAnchorsTest::CreateBlueprint(TEXT("AnchorsCtrlShift"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UWidget* Image = OpTest::Find(Blueprint, TEXT("Img"));
		UCanvasPanelSlot* ImageSlot = CanvasAnchorsTest::FindImageSlot(Blueprint);
		const auto SetFromStart = [Blueprint, Image, ImageSlot](const FAnchors& Anchors, bool bResetPosition, bool bMatchAlignment)
		{
			ImageSlot->SetLayout(CanvasAnchorsTest::StartLayout());
			return CanvasAnchorsTest::Describe(UWidgetBlueprintEditorSubsystem::Get()->SetCanvasSlotAnchors(
				Blueprint, Image, Anchors, /*bPreservePosition=*/false, bResetPosition, bMatchAlignment));
		};

		TestEqual(TEXT("Point anchors keep Right and Bottom"), SetFromStart(FAnchors(1.0f), true, false),
			CanvasAnchorsTest::Describe(CanvasAnchorsTest::MakeLayout(FMargin(0.0f, 0.0f, 100.0f, 30.0f), FAnchors(1.0f))));
		TestEqual(TEXT("Fill anchors zero every margin"), SetFromStart(FAnchors(0.0f, 0.0f, 1.0f, 1.0f), true, false),
			CanvasAnchorsTest::Describe(CanvasAnchorsTest::MakeLayout(FMargin(0.0f), FAnchors(0.0f, 0.0f, 1.0f, 1.0f))));
		TestEqual(TEXT("Horizontal fill keeps Bottom"), SetFromStart(FAnchors(0.0f, 0.5f, 1.0f, 0.5f), true, false),
			CanvasAnchorsTest::Describe(CanvasAnchorsTest::MakeLayout(FMargin(0.0f, 0.0f, 0.0f, 30.0f), FAnchors(0.0f, 0.5f, 1.0f, 0.5f))));
		TestEqual(TEXT("Alignment follows point anchors"), SetFromStart(FAnchors(1.0f, 0.5f), false, true),
			CanvasAnchorsTest::Describe(CanvasAnchorsTest::MakeLayout(
				FMargin(300.0f, 200.0f, 100.0f, 30.0f), FAnchors(1.0f, 0.5f), FVector2D(1.0, 0.5))));
		TestEqual(TEXT("Alignment is 0 on a stretched axis"), SetFromStart(FAnchors(0.0f, 1.0f, 1.0f, 1.0f), false, true),
			CanvasAnchorsTest::Describe(CanvasAnchorsTest::MakeLayout(
				FMargin(300.0f, 200.0f, 100.0f, 30.0f), FAnchors(0.0f, 1.0f, 1.0f, 1.0f), FVector2D(0.0, 1.0))));
	});

	It("Keeps the position with the blueprint closed by laying out a design-time instance at the design size", [this]()
	{
		UWidgetBlueprint* Blueprint = CanvasAnchorsTest::CreateBlueprint(TEXT("AnchorsClosed"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UWidget* Image = OpTest::Find(Blueprint, TEXT("Img"));
		UCanvasPanelSlot* ImageSlot = CanvasAnchorsTest::FindImageSlot(Blueprint);
		UWidgetBlueprintEditorSubsystem* Subsystem = UWidgetBlueprintEditorSubsystem::Get();

		TestEqual(TEXT("Center"), CanvasAnchorsTest::Describe(Subsystem->SetCanvasSlotAnchors(Blueprint, Image, FAnchors(0.5f))),
			CanvasAnchorsTest::Describe(CanvasAnchorsTest::MakeLayout(FMargin(-200.0f, -50.0f, 100.0f, 30.0f), FAnchors(0.5f))));
		TestEqual(TEXT("Template holds the center layout"), CanvasAnchorsTest::Describe(ImageSlot->GetLayout()),
			CanvasAnchorsTest::Describe(CanvasAnchorsTest::MakeLayout(FMargin(-200.0f, -50.0f, 100.0f, 30.0f), FAnchors(0.5f))));
		TestEqual(TEXT("Fill"), CanvasAnchorsTest::Describe(Subsystem->SetCanvasSlotAnchors(Blueprint, Image, FAnchors(0.0f, 0.0f, 1.0f, 1.0f))),
			CanvasAnchorsTest::Describe(CanvasAnchorsTest::MakeLayout(
				FMargin(300.0f, 200.0f, 600.0f, 270.0f), FAnchors(0.0f, 0.0f, 1.0f, 1.0f))));
		TestEqual(TEXT("Back to the top left"), CanvasAnchorsTest::Describe(Subsystem->SetCanvasSlotAnchors(Blueprint, Image, FAnchors(0.0f))),
			CanvasAnchorsTest::Describe(CanvasAnchorsTest::StartLayout()));
		TestEqual(TEXT("Ctrl moves onto the anchors and keeps the size"),
			CanvasAnchorsTest::Describe(Subsystem->SetCanvasSlotAnchors(Blueprint, Image, FAnchors(0.5f), true, /*bResetPosition=*/true)),
			CanvasAnchorsTest::Describe(CanvasAnchorsTest::MakeLayout(FMargin(0.0f, 0.0f, 100.0f, 30.0f), FAnchors(0.5f))));

		ImageSlot->SetLayout(CanvasAnchorsTest::StartLayout());
		TestEqual(TEXT("Shift keeps the position for the old alignment, then sets the alignment"),
			CanvasAnchorsTest::Describe(Subsystem->SetCanvasSlotAnchors(Blueprint, Image, FAnchors(1.0f), true, false, /*bMatchAlignment=*/true)),
			CanvasAnchorsTest::Describe(CanvasAnchorsTest::MakeLayout(
				FMargin(-700.0f, -300.0f, 100.0f, 30.0f), FAnchors(1.0f), FVector2D(1.0, 1.0))));
		TestNull(TEXT("No widget editor was opened"), CanvasAnchorsTest::FindEditor(Blueprint));
	});

	It("Keeps the position on the frame the widget editor opens, before the designer lays out its preview", [this]()
	{
		UWidgetBlueprint* Blueprint = CanvasAnchorsTest::CreateBlueprint(TEXT("AnchorsJustOpened"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->OpenEditorForAsset(Blueprint);
		ON_SCOPE_EXIT
		{
			GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->CloseAllEditorsForAsset(Blueprint);
		};
		FWidgetBlueprintEditor* Editor = CanvasAnchorsTest::FindEditor(Blueprint);
		if (!TestNotNull(TEXT("Editor"), Editor))
		{
			return;
		}
		if (DesignerTest::IsPreviewLaidOut(*Editor))
		{
			AddInfo(TEXT("The designer laid out its preview while opening, so this case ran on the designer's layout."));
		}

		const FString Expected = CanvasAnchorsTest::Describe(CanvasAnchorsTest::MakeLayout(FMargin(-200.0f, -50.0f, 100.0f, 30.0f), FAnchors(0.5f)));
		TestEqual(TEXT("Center"),
			CanvasAnchorsTest::Describe(UWidgetBlueprintEditorSubsystem::Get()->SetCanvasSlotAnchors(
				Blueprint, OpTest::Find(Blueprint, TEXT("Img")), FAnchors(0.5f))),
			Expected);
		if (const UCanvasPanelSlot* PreviewSlot = CanvasAnchorsTest::FindPreviewImageSlot(*Editor))
		{
			TestEqual(TEXT("Preview holds the new layout"), CanvasAnchorsTest::Describe(PreviewSlot->GetLayout()), Expected);
		}
	});

	LatentIt("Keeps the position in the open designer and updates its preview", [this](const FDoneDelegate& Done)
	{
		UWidgetBlueprint* Blueprint = CanvasAnchorsTest::CreateBlueprint(TEXT("AnchorsOpen"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			Done.Execute();
			return;
		}

		DesignerTest::OpenAndWaitUntil(Blueprint, &DesignerTest::IsPreviewLaidOut, [this, Blueprint, Done]()
		{
			ON_SCOPE_EXIT
			{
				GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->CloseAllEditorsForAsset(Blueprint);
				Done.Execute();
			};
			FWidgetBlueprintEditor* Editor = CanvasAnchorsTest::FindEditor(Blueprint);
			if (!TestNotNull(TEXT("Editor"), Editor) || !TestTrue(TEXT("Preview laid out"), DesignerTest::IsPreviewLaidOut(*Editor)))
			{
				return;
			}

			UWidget* Image = OpTest::Find(Blueprint, TEXT("Img"));
			UCanvasPanelSlot* ImageSlot = CanvasAnchorsTest::FindImageSlot(Blueprint);
			const UCanvasPanelSlot* PreviewSlot = CanvasAnchorsTest::FindPreviewImageSlot(*Editor);
			if (!TestNotNull(TEXT("Preview slot"), PreviewSlot))
			{
				return;
			}
			UWidgetBlueprintEditorSubsystem* Subsystem = UWidgetBlueprintEditorSubsystem::Get();

			const FString Center = CanvasAnchorsTest::Describe(
				CanvasAnchorsTest::MakeLayout(FMargin(-200.0f, -50.0f, 100.0f, 30.0f), FAnchors(0.5f)));
			TestEqual(TEXT("Center"), CanvasAnchorsTest::Describe(Subsystem->SetCanvasSlotAnchors(Blueprint, Image, FAnchors(0.5f))), Center);
			TestEqual(TEXT("Template holds the center layout"), CanvasAnchorsTest::Describe(ImageSlot->GetLayout()), Center);
			TestEqual(TEXT("Preview holds the center layout"), CanvasAnchorsTest::Describe(PreviewSlot->GetLayout()), Center);
			TestEqual(TEXT("Fill"), CanvasAnchorsTest::Describe(Subsystem->SetCanvasSlotAnchors(Blueprint, Image, FAnchors(0.0f, 0.0f, 1.0f, 1.0f))),
				CanvasAnchorsTest::Describe(CanvasAnchorsTest::MakeLayout(
					FMargin(300.0f, 200.0f, 600.0f, 270.0f), FAnchors(0.0f, 0.0f, 1.0f, 1.0f))));
			TestEqual(TEXT("Back to the top left"), CanvasAnchorsTest::Describe(Subsystem->SetCanvasSlotAnchors(Blueprint, Image, FAnchors(0.0f))),
				CanvasAnchorsTest::Describe(CanvasAnchorsTest::StartLayout()));
		});
	});

	LatentIt("Rebases the layout of a painted slot and leaves the slot's layout as it was", [this](const FDoneDelegate& Done)
	{
		UWidgetBlueprint* Blueprint = CanvasAnchorsTest::CreateBlueprint(TEXT("AnchorsRebaseSlot"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			Done.Execute();
			return;
		}

		DesignerTest::OpenAndWaitUntil(Blueprint, &DesignerTest::IsPreviewLaidOut, [this, Blueprint, Done]()
		{
			ON_SCOPE_EXIT
			{
				GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->CloseAllEditorsForAsset(Blueprint);
				Done.Execute();
			};
			FWidgetBlueprintEditor* Editor = CanvasAnchorsTest::FindEditor(Blueprint);
			UCanvasPanelSlot* PreviewSlot = Editor ? CanvasAnchorsTest::FindPreviewImageSlot(*Editor) : nullptr;
			if (!TestNotNull(TEXT("Preview slot"), PreviewSlot))
			{
				return;
			}

			TestTrue(TEXT("Preview slot painted"), UWidgetBlueprintEditorSubsystem::IsCanvasSlotPainted(*PreviewSlot));
			TestFalse(TEXT("Template slot painted"),
				UWidgetBlueprintEditorSubsystem::IsCanvasSlotPainted(*CanvasAnchorsTest::FindImageSlot(Blueprint)));

			const FAnchorData Start = CanvasAnchorsTest::StartLayout();
			FAnchorData Centered = Start;
			Centered.Anchors = FAnchors(0.5f);
			TestEqual(TEXT("Rebased layout"),
				CanvasAnchorsTest::Describe(UWidgetBlueprintEditorSubsystem::RebaseCanvasSlotLayout(*PreviewSlot, Start, Centered)),
				CanvasAnchorsTest::Describe(CanvasAnchorsTest::MakeLayout(FMargin(-200.0f, -50.0f, 100.0f, 30.0f), FAnchors(0.5f))));
			TestEqual(TEXT("Preview slot layout"), CanvasAnchorsTest::Describe(PreviewSlot->GetLayout()), CanvasAnchorsTest::Describe(Start));
		});
	});

	LatentIt("Adds no animation tracks or keys and changes the blueprint while the Sequencer records changes", [this](const FDoneDelegate& Done)
	{
		UWidgetBlueprint* Blueprint = CanvasAnchorsTest::CreateBlueprint(TEXT("AnchorsAutoKey"));
		UWidgetAnimation* Animation = Blueprint ? AnimationListTest::AddAnimation(Blueprint, TEXT("Slide")) : nullptr;
		if (!TestNotNull(TEXT("Animation"), Animation))
		{
			Done.Execute();
			return;
		}

		DesignerTest::OpenAndWaitUntil(Blueprint, &DesignerTest::IsPreviewLaidOut, [this, Blueprint, Animation, Done]()
		{
			ON_SCOPE_EXIT
			{
				GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->CloseAllEditorsForAsset(Blueprint);
				Done.Execute();
			};
			FWidgetBlueprintEditor* Editor = CanvasAnchorsTest::FindEditor(Blueprint);
			const TSharedPtr<ISequencer> Sequencer = Editor ? Editor->GetSequencer() : TSharedPtr<ISequencer>();
			if (!TestNotNull(TEXT("Editor"), Editor) || !TestTrue(TEXT("Sequencer"), Sequencer.IsValid()))
			{
				return;
			}

			// All adds tracks as well as keys, so a change the Sequencer could record would bind the widget.
			Editor->ChangeViewedAnimation(*Animation);
			const EAutoChangeMode SavedMode = Sequencer->GetAutoChangeMode();
			Sequencer->SetAutoChangeMode(EAutoChangeMode::All);
			ON_SCOPE_EXIT
			{
				Sequencer->SetAutoChangeMode(SavedMode);
			};

			const FAnchorData Returned = UWidgetBlueprintEditorSubsystem::Get()->SetCanvasSlotAnchors(
				Blueprint, OpTest::Find(Blueprint, TEXT("Img")), FAnchors(0.5f), true, /*bResetPosition=*/true, /*bMatchAlignment=*/true);
			const FString Expected = CanvasAnchorsTest::Describe(
				CanvasAnchorsTest::MakeLayout(FMargin(0.0f, 0.0f, 100.0f, 30.0f), FAnchors(0.5f), FVector2D(0.5, 0.5)));
			TestEqual(TEXT("Returned layout"), CanvasAnchorsTest::Describe(Returned), Expected);
			TestEqual(TEXT("Template layout"), CanvasAnchorsTest::Describe(CanvasAnchorsTest::FindImageSlot(Blueprint)->GetLayout()), Expected);
			TestEqual(TEXT("Animation bindings"), Animation->GetBindings().Num(), 0);
			TestEqual(TEXT("Animation possessables"), Animation->GetMovieScene()->GetPossessableCount(), 0);
		});
	});

	It("Raises a script error and changes nothing for a missing, foreign or slotless widget, or invalid anchors", [this]()
	{
		UWidgetBlueprint* Blueprint = CanvasAnchorsTest::CreateBlueprint(TEXT("AnchorsBadArgs"));
		UWidgetBlueprint* Other = CanvasAnchorsTest::CreateBlueprint(TEXT("AnchorsOther"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint) || !TestNotNull(TEXT("Other"), Other))
		{
			return;
		}

		UWidget* Image = OpTest::Find(Blueprint, TEXT("Img"));
		UWidget* Root = Blueprint->WidgetTree->RootWidget;
		const FString Start = CanvasAnchorsTest::Describe(CanvasAnchorsTest::StartLayout());
		OpTest::ResetUndo();
		const OpTest::FUndoProbe Probe;

		TestEqual(TEXT("Null blueprint"), CanvasAnchorsTest::CallAndCaptureErrors(nullptr, Image, FAnchors(0.5f), false),
			FString(TEXT("SetCanvasSlotAnchors: WidgetBlueprint is required.")));
		TestEqual(TEXT("Null widget"), CanvasAnchorsTest::CallAndCaptureErrors(Blueprint, nullptr, FAnchors(0.5f), false),
			FString(TEXT("SetCanvasSlotAnchors: Widget is required.")));
		TestEqual(TEXT("Widget of another blueprint"),
			CanvasAnchorsTest::CallAndCaptureErrors(Blueprint, OpTest::Find(Other, TEXT("Img")), FAnchors(0.5f), false),
			FString::Printf(TEXT("SetCanvasSlotAnchors: 'Img' is not in the widget tree of '%s'."), *Blueprint->GetName()));
		TestEqual(TEXT("Root widget"), CanvasAnchorsTest::CallAndCaptureErrors(Blueprint, Root, FAnchors(0.5f), false),
			FString::Printf(TEXT("SetCanvasSlotAnchors: '%s' is not in a Canvas Panel, so it has no anchors. Its slot is none."), *Root->GetName()));
		TestEqual(TEXT("Widget in a vertical box"),
			CanvasAnchorsTest::CallAndCaptureErrors(Blueprint, OpTest::Find(Blueprint, TEXT("Txt")), FAnchors(0.5f), false),
			FString(TEXT("SetCanvasSlotAnchors: 'Txt' is not in a Canvas Panel, so it has no anchors. Its slot is VerticalBoxSlot.")));
		TestEqual(TEXT("Minimum above Maximum"), CanvasAnchorsTest::CallAndCaptureErrors(Blueprint, Image, FAnchors(1.0f, 1.0f, 0.0f, 0.0f), false),
			FString(TEXT("SetCanvasSlotAnchors: Anchors must be between 0 and 1 with Minimum not greater than Maximum, ")
				TEXT("got Minimum (1, 1) and Maximum (0, 0).")));
		TestEqual(TEXT("Above 1"), CanvasAnchorsTest::CallAndCaptureErrors(Blueprint, Image, FAnchors(0.0f, 0.0f, 1.5f, 1.0f), false),
			FString(TEXT("SetCanvasSlotAnchors: Anchors must be between 0 and 1 with Minimum not greater than Maximum, ")
				TEXT("got Minimum (0, 0) and Maximum (1.5, 1).")));
		const FAnchors NotANumber(std::numeric_limits<float>::quiet_NaN(), 0.0f, 1.0f, 1.0f);
		TestTrue(TEXT("Not a number"), CanvasAnchorsTest::CallAndCaptureErrors(Blueprint, Image, NotANumber, false)
			.StartsWith(TEXT("SetCanvasSlotAnchors: Anchors must be between 0 and 1 with Minimum not greater than Maximum")));

		TestEqual(TEXT("Layout unchanged"), CanvasAnchorsTest::Describe(CanvasAnchorsTest::FindImageSlot(Blueprint)->GetLayout()), Start);
		TestEqual(TEXT("Undo entries"), Probe.NewEntries(), 0);
	});

	It("Raises a script error and changes nothing for a blueprint the user cannot see or edit", [this]()
	{
		UWidgetBlueprint* Blueprint = CanvasAnchorsTest::CreateBlueprint(TEXT("AnchorsAccess"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UWidget* Image = OpTest::Find(Blueprint, TEXT("Img"));
		const FName Owner(TEXT("CanvasSlotAnchorsSpec"));
		const FString Folder = FPackageName::GetLongPackagePath(Blueprint->GetPackage()->GetName());
		IAssetTools& AssetTools = IAssetTools::Get();
		ON_SCOPE_EXIT
		{
			AssetTools.GetWritableFolderPermissionList()->UnregisterOwner(Owner);
			AssetTools.GetFolderPermissionList()->UnregisterOwner(Owner);
		};

		AssetTools.GetWritableFolderPermissionList()->AddDenyListItem(Owner, Folder);
		TestEqual(TEXT("Read-only"), CanvasAnchorsTest::CallAndCaptureErrors(Blueprint, Image, FAnchors(0.5f), false),
			FString::Printf(TEXT("SetCanvasSlotAnchors: '%s' is read-only in this editor."), *Blueprint->GetName()));

		AssetTools.GetFolderPermissionList()->AddDenyListItem(Owner, Folder);
		TestEqual(TEXT("Hidden"), CanvasAnchorsTest::CallAndCaptureErrors(Blueprint, Image, FAnchors(0.5f), false),
			FString::Printf(TEXT("SetCanvasSlotAnchors: No widget blueprint '%s'."), *AssetScriptingUtils::ConvertToVirtualPath(*Blueprint)));

		TestEqual(TEXT("Layout unchanged"), CanvasAnchorsTest::Describe(CanvasAnchorsTest::FindImageSlot(Blueprint)->GetLayout()),
			CanvasAnchorsTest::Describe(CanvasAnchorsTest::StartLayout()));
	});

	It("Raises a script error when the position cannot be kept", [this]()
	{
		UWidgetBlueprint* Blueprint = CanvasAnchorsTest::CreateBlueprint(TEXT("AnchorsNoLayout"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		// The design-time layout ignores a widget's Visibility and only collapses what is hidden in the designer.
		UWidget* Image = OpTest::Find(Blueprint, TEXT("Img"));
		UWidget* Root = Blueprint->WidgetTree->RootWidget;
		UUMGDesignerEditorSubsystem::Get()->SetWidgetHiddenInDesigner(Blueprint, Root, true);
		TestEqual(TEXT("Canvas hidden in the designer"), CanvasAnchorsTest::CallAndCaptureErrors(Blueprint, Image, FAnchors(0.5f), true),
			FString(TEXT("SetCanvasSlotAnchors: The Canvas Panel of 'Img' could not be laid out at the designer's preview size, ")
				TEXT("so its position cannot be kept. Check that the panel is not hidden in the designer, open the blueprint in the widget editor, ")
				TEXT("or pass bPreservePosition false.")));
		UUMGDesignerEditorSubsystem::Get()->SetWidgetHiddenInDesigner(Blueprint, Root, false);

		UClass* GeneratedClass = Blueprint->GeneratedClass;
		Blueprint->GeneratedClass = nullptr;
		ON_SCOPE_EXIT
		{
			Blueprint->GeneratedClass = GeneratedClass;
		};
		TestEqual(TEXT("No generated class"), CanvasAnchorsTest::CallAndCaptureErrors(Blueprint, Image, FAnchors(0.5f), true),
			FString::Printf(TEXT("SetCanvasSlotAnchors: '%s' has no generated class. Compile it first."), *Blueprint->GetName()));
		TestEqual(TEXT("Layout unchanged"), CanvasAnchorsTest::Describe(CanvasAnchorsTest::FindImageSlot(Blueprint)->GetLayout()),
			CanvasAnchorsTest::Describe(CanvasAnchorsTest::StartLayout()));
	});

	It("Raises no script error on a valid call and returns the new layout", [this]()
	{
		UWidgetBlueprint* Blueprint = CanvasAnchorsTest::CreateBlueprint(TEXT("AnchorsScriptOk"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		FAnchorData Returned;
		UWidget* Image = OpTest::Find(Blueprint, TEXT("Img"));
		TestEqual(TEXT("Errors"), CanvasAnchorsTest::CallAndCaptureErrors(Blueprint, Image, FAnchors(0.5f), true, &Returned), FString());
		TestEqual(TEXT("Returned layout"), CanvasAnchorsTest::Describe(Returned),
			CanvasAnchorsTest::Describe(CanvasAnchorsTest::MakeLayout(FMargin(-200.0f, -50.0f, 100.0f, 30.0f), FAnchors(0.5f))));
	});
}

// ============================================================================
// UMGDesignerEditorSubsystem.PreviewScreen
// ============================================================================

BEGIN_DEFINE_SPEC(FUMGDesignerEditorSubsystemSpec_PreviewScreen,
	"Editor.UMG.UMGDesignerEditorSubsystem.PreviewScreen", UE::UMGEditor::Tests::Flags | EAutomationTestFlags::NonNullRHI)
	DesignerTest::FSavedDesignerConfig SavedConfig;
	FUintVector2 SavedDefaultPreviewResolution;
END_DEFINE_SPEC(FUMGDesignerEditorSubsystemSpec_PreviewScreen)

void FUMGDesignerEditorSubsystemSpec_PreviewScreen::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	BeforeEach([this]()
	{
		SavedConfig = DesignerTest::FSavedDesignerConfig::Capture();
		SavedDefaultPreviewResolution = GetDefault<UWidgetDesignerSettings>()->DefaultPreviewResolution;
	});

	AfterEach([this]()
	{
		SavedConfig.Restore();
		GetMutableDefault<UWidgetDesignerSettings>()->DefaultPreviewResolution = SavedDefaultPreviewResolution;
	});

	It("Lists the screen sizes of the Screen Size menu", [this]()
	{
		const TArray<FString> ScreenSizes = UUMGDesignerEditorSubsystem::Get()->GetDesignerPreviewScreenSizes();
		const ULevelEditorPlaySettings* PlaySettings = GetDefault<ULevelEditorPlaySettings>();
		const int32 Expected = PlaySettings->PhoneScreenResolutions.Num() + PlaySettings->TabletScreenResolutions.Num() + PlaySettings->LaptopScreenResolutions.Num()
			+ PlaySettings->MonitorScreenResolutions.Num() + PlaySettings->TelevisionScreenResolutions.Num();
		TestEqual(TEXT("Count"), ScreenSizes.Num(), Expected);
		if (PlaySettings->PhoneScreenResolutions.Num() > 0)
		{
			TestEqual(TEXT("Phones come first"), ScreenSizes[0], PlaySettings->PhoneScreenResolutions[0].Description);
		}
	});

	It("Saves a screen size and its orientation for the designers opened later, without an open designer", [this]()
	{
		const FPlayScreenResolution* Device = DesignerTest::FindResolution([](const FPlayScreenResolution& Resolution)
		{
			return Resolution.bCanSwapAspectRatio && !Resolution.ProfileName.IsEmpty();
		});
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("PreviewScreen"), UBorder::StaticClass());
		UWidgetBlueprint* Other = OpTest::CreateBlueprint(TEXT("PreviewScreenOther"), UBorder::StaticClass());
		if (!Device || !TestNotNull(TEXT("Blueprint"), Blueprint) || !TestNotNull(TEXT("Other"), Other))
		{
			AddInfo(TEXT("No common screen size has a device profile and can swap orientation."));
			return;
		}

		UUMGDesignerEditorSubsystem* Subsystem = UUMGDesignerEditorSubsystem::Get();
		int32 Broadcasts = 0;
		const FDelegateHandle BroadcastHandle = Subsystem->OnDesignerPreviewScreenChanged.AddLambda([&Broadcasts](UWidgetBlueprint*, EUMGDesignerPreviewScreenChange)
		{
			++Broadcasts;
		});
		ON_SCOPE_EXIT
		{
			Subsystem->OnDesignerPreviewScreenChanged.Remove(BroadcastHandle);
		};

		TestTrue(TEXT("Set by name"), Subsystem->SetDesignerPreviewScreenSize(Blueprint, Device->Description));
		const FUMGDesignerPreviewScreen AfterSet = Subsystem->GetDesignerPreviewScreen(Blueprint);
		TestEqual(TEXT("Device profile"), AfterSet.DeviceProfile, Device->ProfileName);
		TestTrue(TEXT("Size from the resolution"), (AfterSet.Width == Device->LogicalWidth && AfterSet.Height == Device->LogicalHeight)
			|| (AfterSet.Width == Device->LogicalHeight && AfterSet.Height == Device->LogicalWidth));
		TestEqual(TEXT("Aspect ratio from the resolution"), AfterSet.AspectRatio, Device->AspectRatio);
		TestEqual(TEXT("Scale factor from the resolution"), AfterSet.ScaleFactor, Device->ScaleFactor);
		TestTrue(TEXT("Can swap"), AfterSet.bCanSwapOrientation);
		TestTrue(TEXT("The Screen Size menu checks it"), Subsystem->IsDesignerPreviewScreenResolution(Blueprint, *Device));

		TestTrue(TEXT("Swap"), Subsystem->SwapDesignerPreviewOrientation(Blueprint));
		const FUMGDesignerPreviewScreen AfterSwap = Subsystem->GetDesignerPreviewScreen(Blueprint);
		TestNotEqual(TEXT("Orientation changed"), AfterSwap.bIsPortrait, AfterSet.bIsPortrait);
		TestEqual(TEXT("Portrait matches the size"), AfterSwap.bIsPortrait, AfterSwap.Height > AfterSwap.Width);
		TestTrue(TEXT("The Screen Size menu still checks it"), Subsystem->IsDesignerPreviewScreenResolution(Blueprint, *Device));
		TestEqual(TEXT("One broadcast for each change"), Broadcasts, 2);

		const FUMGDesignerPreviewScreen OtherScreen = Subsystem->GetDesignerPreviewScreen(Other);
		TestTrue(TEXT("Another blueprint's designer opens with the saved screen"), OtherScreen.Width == AfterSwap.Width && OtherScreen.Height == AfterSwap.Height
			&& OtherScreen.DeviceProfile == AfterSwap.DeviceProfile && OtherScreen.bIsPortrait == AfterSwap.bIsPortrait);

		int32 SavedWidth = 0;
		int32 SavedHeight = 0;
		FString SavedProfile;
		GConfig->GetInt(DesignerTest::FSavedDesignerConfig::Section, TEXT("PreviewWidth"), SavedWidth, GEditorPerProjectIni);
		GConfig->GetInt(DesignerTest::FSavedDesignerConfig::Section, TEXT("PreviewHeight"), SavedHeight, GEditorPerProjectIni);
		GConfig->GetString(DesignerTest::FSavedDesignerConfig::Section, TEXT("ProfileName"), SavedProfile, GEditorPerProjectIni);
		TestTrue(TEXT("Saved in the per-project user settings"), SavedWidth == AfterSwap.Width && SavedHeight == AfterSwap.Height && SavedProfile == AfterSwap.DeviceProfile);
	});

	It("Switches the Custom and Desired size modes to the modes that show the chosen screen size", [this]()
	{
		const FPlayScreenResolution* Screen = DesignerTest::FindResolution([](const FPlayScreenResolution& Resolution)
		{
			return !Resolution.Description.IsEmpty();
		});
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("PreviewScreenSizeMode"), UBorder::StaticClass());
		if (!Screen || !TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			AddInfo(TEXT("The Screen Size menu has no screen size."));
			return;
		}

		UUMGDesignerEditorSubsystem* Subsystem = UUMGDesignerEditorSubsystem::Get();
		const TPair<EDesignPreviewSizeMode, EDesignPreviewSizeMode> Cases[] =
		{
			{ EDesignPreviewSizeMode::Custom, EDesignPreviewSizeMode::CustomOnScreen },
			{ EDesignPreviewSizeMode::Desired, EDesignPreviewSizeMode::DesiredOnScreen },
			{ EDesignPreviewSizeMode::FillScreen, EDesignPreviewSizeMode::FillScreen },
		};
		for (const TPair<EDesignPreviewSizeMode, EDesignPreviewSizeMode>& Case : Cases)
		{
			Subsystem->SetDesignSizeMode(Blueprint, Case.Key);
			Subsystem->SetDesignerPreviewScreenSize(Blueprint, Screen->Description);
			TestEqual(UEnum::GetValueAsString(Case.Key), Subsystem->GetDesignSizeMode(Blueprint), Case.Value);
		}
	});

	It("Raises script errors for an unknown screen size and for a swap or flip the toolbar does not allow", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("PreviewScreenErrors"), UBorder::StaticClass());
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UE::UMGEditor::Tests::FScriptCall Unknown(UUMGDesignerEditorSubsystem::Get(), TEXT("SetDesignerPreviewScreenSize"));
		Unknown.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		Unknown.Param<FString>(TEXT("ScreenSize")) = TEXT("Not A Screen");
		TestEqual(TEXT("Unknown screen size"), Unknown.CallAndCaptureErrors(),
			FString(TEXT("SetDesignerPreviewScreenSize: 'Not A Screen' is not a screen size of the designer's Screen Size menu. Call GetDesignerPreviewScreenSizes for the list.")));
		TestFalse(TEXT("Unknown screen size result"), Unknown.Param<bool>(TEXT("ReturnValue")));

		const FPlayScreenResolution* FixedScreen = DesignerTest::FindResolution([](const FPlayScreenResolution& Resolution)
		{
			return !Resolution.bCanSwapAspectRatio && Resolution.ProfileName.IsEmpty();
		});
		if (!FixedScreen)
		{
			AddInfo(TEXT("No common screen size is fixed in one orientation without a device profile."));
			return;
		}

		UUMGDesignerEditorSubsystem::Get()->SetDesignerPreviewScreenSize(Blueprint, FixedScreen->Description);

		UE::UMGEditor::Tests::FScriptCall Swap(UUMGDesignerEditorSubsystem::Get(), TEXT("SwapDesignerPreviewOrientation"));
		Swap.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		TestEqual(TEXT("Swap refused"), Swap.CallAndCaptureErrors(),
			FString(TEXT("SwapDesignerPreviewOrientation: The current screen size cannot switch between landscape and portrait.")));
		TestFalse(TEXT("Swap result"), Swap.Param<bool>(TEXT("ReturnValue")));

		UE::UMGEditor::Tests::FScriptCall Flip(UUMGDesignerEditorSubsystem::Get(), TEXT("FlipDesignerPreviewSafeZones"));
		Flip.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		TestEqual(TEXT("Flip refused without an open designer"), Flip.CallAndCaptureErrors(),
			FString::Printf(TEXT("FlipDesignerPreviewSafeZones: Open '%s' in the widget editor first. Safe zone flips are not saved."), *Blueprint->GetName()));
		TestFalse(TEXT("Flip result"), Flip.Param<bool>(TEXT("ReturnValue")));

		for (const TCHAR* Function : { TEXT("GetDesignerPreviewScreen"), TEXT("SwapDesignerPreviewOrientation"), TEXT("FlipDesignerPreviewSafeZones") })
		{
			UE::UMGEditor::Tests::FScriptCall NullBlueprint(UUMGDesignerEditorSubsystem::Get(), Function);
			TestEqual(FString::Printf(TEXT("%s with a null blueprint"), Function), NullBlueprint.CallAndCaptureErrors(), FString::Printf(TEXT("%s: WidgetBlueprint is required."), Function));
		}
	});

	It("Raises a script error for a null or uncompiled blueprint and keeps the screen", [this]()
	{
		const TArray<FString> ScreenSizes = UUMGDesignerEditorSubsystem::Get()->GetDesignerPreviewScreenSizes();
		if (ScreenSizes.IsEmpty())
		{
			AddInfo(TEXT("The Screen Size menu has no screen size."));
			return;
		}

		UWidgetBlueprint* Uncompiled = DesignerTest::CreateCleanBlueprint(TEXT("PreviewScreenNoClass"));
		if (!TestNotNull(TEXT("Blueprint"), Uncompiled))
		{
			return;
		}

		const FUMGDesignerPreviewScreen Before = UUMGDesignerEditorSubsystem::Get()->GetDesignerPreviewScreen(Uncompiled);
		UE::UMGEditor::Tests::FScriptCall NullBlueprint(UUMGDesignerEditorSubsystem::Get(), TEXT("SetDesignerPreviewScreenSize"));
		NullBlueprint.Param<FString>(TEXT("ScreenSize")) = ScreenSizes.Last();
		TestEqual(TEXT("Null blueprint"), NullBlueprint.CallAndCaptureErrors(), FString(TEXT("SetDesignerPreviewScreenSize: WidgetBlueprint is required.")));
		TestFalse(TEXT("Null blueprint result"), NullBlueprint.Param<bool>(TEXT("ReturnValue")));

		UClass* GeneratedClass = Uncompiled->GeneratedClass;
		Uncompiled->GeneratedClass = nullptr;
		ON_SCOPE_EXIT
		{
			Uncompiled->GeneratedClass = GeneratedClass;
		};

		UE::UMGEditor::Tests::FScriptCall NoClass(UUMGDesignerEditorSubsystem::Get(), TEXT("SetDesignerPreviewScreenSize"));
		NoClass.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Uncompiled;
		NoClass.Param<FString>(TEXT("ScreenSize")) = ScreenSizes.Last();
		TestEqual(TEXT("Uncompiled blueprint"), NoClass.CallAndCaptureErrors(),
			FString::Printf(TEXT("SetDesignerPreviewScreenSize: '%s' has no generated class. Compile it first."), *Uncompiled->GetName()));
		TestFalse(TEXT("Package stays clean"), Uncompiled->GetPackage()->IsDirty());

		const FUMGDesignerPreviewScreen After = UUMGDesignerEditorSubsystem::Get()->GetDesignerPreviewScreen(Uncompiled);
		TestTrue(TEXT("Screen unchanged"), After.Width == Before.Width && After.Height == Before.Height && After.DeviceProfile == Before.DeviceProfile);
	});

	LatentIt("Changes only the preview screen of the blueprint's own designer", FTimespan::FromSeconds(75), [this](const FDoneDelegate& Done)
	{
		const FPlayScreenResolution* Swappable = DesignerTest::FindResolution([](const FPlayScreenResolution& Resolution)
		{
			return Resolution.bCanSwapAspectRatio && Resolution.LogicalWidth != Resolution.LogicalHeight;
		});
		UWidgetBlueprint* First = OpTest::CreateBlueprint(TEXT("PreviewScreenFirst"), UBorder::StaticClass());
		UWidgetBlueprint* Second = OpTest::CreateBlueprint(TEXT("PreviewScreenSecond"), UBorder::StaticClass());
		if (!Swappable || !TestNotNull(TEXT("First"), First) || !TestNotNull(TEXT("Second"), Second))
		{
			AddInfo(TEXT("No common screen size can swap orientation."));
			Done.Execute();
			return;
		}

		UUMGDesignerEditorSubsystem::Get()->SetDesignerPreviewScreenSize(First, Swappable->Description);
		DesignerTest::OpenAndWaitUntil(First, &DesignerTest::IsPreviewLaidOut, [this, First, Second, Done]()
		{
			DesignerTest::OpenAndWaitUntil(Second, &DesignerTest::IsPreviewLaidOut, [this, First, Second, Done]()
			{
				UUMGDesignerEditorSubsystem* Subsystem = UUMGDesignerEditorSubsystem::Get();
				const FUMGDesignerPreviewScreen SecondBefore = Subsystem->GetDesignerPreviewScreen(Second);
				const bool bWasPortrait = Subsystem->GetDesignerPreviewScreen(First).bIsPortrait;
				TestTrue(TEXT("Swap"), Subsystem->SwapDesignerPreviewOrientation(First));
				const bool bPortrait = Subsystem->GetDesignerPreviewScreen(First).bIsPortrait;
				TestNotEqual(TEXT("Orientation changed"), bPortrait, bWasPortrait);

				const FUMGDesignerPreviewScreen SecondAfter = Subsystem->GetDesignerPreviewScreen(Second);
				TestTrue(TEXT("The second designer keeps its screen"), SecondAfter.Width == SecondBefore.Width && SecondAfter.Height == SecondBefore.Height
					&& SecondAfter.bIsPortrait == SecondBefore.bIsPortrait && SecondAfter.DeviceProfile == SecondBefore.DeviceProfile);

				// Each wait records whether its designer showed the orientation before the timeout.
				const TSharedRef<bool> bSecondKeepsIt = MakeShared<bool>(false);
				const TSharedRef<bool> bFirstShowsIt = MakeShared<bool>(false);
				auto ShowsOrientation = [](bool bInPortrait, const TSharedRef<bool>& bOutShowsIt)
				{
					return [bInPortrait, bOutShowsIt](FWidgetBlueprintEditor& Editor)
					{
						*bOutShowsIt = DesignerTest::IsPreviewLaidOutInOrientation(Editor, bInPortrait);
						return *bOutShowsIt;
					};
				};

				DesignerTest::OpenAndWaitUntil(First, ShowsOrientation(bPortrait, bFirstShowsIt), [this, First, Second, Done, bWasPortrait, bSecondKeepsIt, bFirstShowsIt, ShowsOrientation]()
				{
					TestTrue(TEXT("The first designer shows the new orientation"), *bFirstShowsIt);

					DesignerTest::OpenAndWaitUntil(Second, ShowsOrientation(bWasPortrait, bSecondKeepsIt), [this, First, Second, Done, bSecondKeepsIt]()
					{
						TestTrue(TEXT("The second designer keeps the old orientation"), *bSecondKeepsIt);

						GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->CloseAllEditorsForAsset(First);
						GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->CloseAllEditorsForAsset(Second);
						Done.Execute();
					});
				});
			});
		});
	});

	LatentIt("Opens each designer at the default preview resolution of that moment until a screen size is chosen", FTimespan::FromSeconds(60), [this](const FDoneDelegate& Done)
	{
		const FPlayScreenResolution* Screen = DesignerTest::FindResolution([](const FPlayScreenResolution& Resolution)
		{
			return !Resolution.Description.IsEmpty();
		});
		UWidgetBlueprint* First = OpTest::CreateBlueprint(TEXT("PreviewScreenDefaultFirst"), UBorder::StaticClass());
		UWidgetBlueprint* Second = OpTest::CreateBlueprint(TEXT("PreviewScreenDefaultSecond"), UBorder::StaticClass());
		UWidgetBlueprint* Later = OpTest::CreateBlueprint(TEXT("PreviewScreenDefaultLater"), UBorder::StaticClass());
		if (!Screen || !TestNotNull(TEXT("First"), First) || !TestNotNull(TEXT("Second"), Second) || !TestNotNull(TEXT("Later"), Later))
		{
			AddInfo(TEXT("The Screen Size menu has no screen size."));
			Done.Execute();
			return;
		}

		GConfig->SetBool(DesignerTest::FSavedDesignerConfig::Section, TEXT("bCommonResolutionSelected"), false, GEditorPerProjectIni);
		GetMutableDefault<UWidgetDesignerSettings>()->DefaultPreviewResolution = FUintVector2(1000, 500);
		DesignerTest::OpenAndWaitUntil(First, &DesignerTest::IsPreviewLaidOut, [this, First, Second, Later, Screen, Done]()
		{
			GetMutableDefault<UWidgetDesignerSettings>()->DefaultPreviewResolution = FUintVector2(800, 600);
			DesignerTest::OpenAndWaitUntil(Second, &DesignerTest::IsPreviewLaidOut, [this, First, Second, Later, Screen, Done]()
			{
				UUMGDesignerEditorSubsystem* Subsystem = UUMGDesignerEditorSubsystem::Get();
				const FUMGDesignerPreviewScreen FirstScreen = Subsystem->GetDesignerPreviewScreen(First);
				const FUMGDesignerPreviewScreen SecondScreen = Subsystem->GetDesignerPreviewScreen(Second);
				TestTrue(TEXT("The open designer keeps the default it opened with"), FirstScreen.Width == 1000 && FirstScreen.Height == 500 && FirstScreen.AspectRatio == TEXT("2:1"));
				TestTrue(TEXT("A designer opened later starts at the new default"), SecondScreen.Width == 800 && SecondScreen.Height == 600 && SecondScreen.AspectRatio == TEXT("4:3"));

				Subsystem->SetDesignerPreviewScreenSize(Second, Screen->Description);
				const FUMGDesignerPreviewScreen Chosen = Subsystem->GetDesignerPreviewScreen(Second);
				GetMutableDefault<UWidgetDesignerSettings>()->DefaultPreviewResolution = FUintVector2(640, 480);
				const FUMGDesignerPreviewScreen LaterScreen = Subsystem->GetDesignerPreviewScreen(Later);
				TestTrue(TEXT("A chosen screen size replaces the default for designers opened later"), LaterScreen.Width == Chosen.Width && LaterScreen.Height == Chosen.Height
					&& LaterScreen.DeviceProfile == Chosen.DeviceProfile);
				TestEqual(TEXT("The first designer keeps its screen"), Subsystem->GetDesignerPreviewScreen(First).Width, 1000);

				GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->CloseAllEditorsForAsset(First);
				GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->CloseAllEditorsForAsset(Second);
				Done.Execute();
			});
		});
	});

	LatentIt("Keeps the designer's preview and size when the safe zones flip and recreates the preview for a new orientation", FTimespan::FromSeconds(60), [this](const FDoneDelegate& Done)
	{
		const FPlayScreenResolution* Device = DesignerTest::FindResolution([](const FPlayScreenResolution& Resolution)
		{
			return Resolution.bCanSwapAspectRatio && !Resolution.ProfileName.IsEmpty() && Resolution.LogicalWidth != Resolution.LogicalHeight;
		});
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("PreviewScreenFlipPreview"), UBorder::StaticClass());
		if (!Device || !TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			AddInfo(TEXT("No common screen size has a device profile and can swap orientation."));
			Done.Execute();
			return;
		}

		UUMGDesignerEditorSubsystem* Subsystem = UUMGDesignerEditorSubsystem::Get();
		Subsystem->SetDesignerPreviewScreenSize(Blueprint, Device->Description);
		if (Subsystem->GetDesignerPreviewScreen(Blueprint).bIsPortrait)
		{
			Subsystem->SwapDesignerPreviewOrientation(Blueprint);
		}

		const TSharedRef<TWeakObjectPtr<UUserWidget>> BeforeFlip = MakeShared<TWeakObjectPtr<UUserWidget>>();
		const TSharedRef<TWeakObjectPtr<UUserWidget>> AfterFlip = MakeShared<TWeakObjectPtr<UUserWidget>>();
		const TSharedRef<TWeakObjectPtr<UUserWidget>> AfterSwap = MakeShared<TWeakObjectPtr<UUserWidget>>();
		auto RecordLaidOutPreview = [BeforeFlip](FWidgetBlueprintEditor& Editor)
		{
			const bool bLaidOut = DesignerTest::IsPreviewLaidOut(Editor);
			if (bLaidOut)
			{
				*BeforeFlip = Editor.GetPreview();
			}
			return bLaidOut;
		};
		auto RecordPreview = [](const TSharedRef<TWeakObjectPtr<UUserWidget>>& OutPreview)
		{
			return [OutPreview](FWidgetBlueprintEditor& Editor)
			{
				*OutPreview = Editor.GetPreview();
				return true;
			};
		};

		DesignerTest::OpenAndWaitUntil(Blueprint, RecordLaidOutPreview, [this, Blueprint, Done, Subsystem, RecordPreview, BeforeFlip, AfterFlip, AfterSwap]()
		{
			TestTrue(TEXT("Laid out"), BeforeFlip->IsValid());
			const FUMGDesignerPreviewScreen Landscape = Subsystem->GetDesignerPreviewScreen(Blueprint);
			Subsystem->SetDesignerPreviewAreaSize(Blueprint, Landscape.Width + 20, Landscape.Height);
			TestTrue(TEXT("Flip"), Subsystem->FlipDesignerPreviewSafeZones(Blueprint));
			const FUMGDesignerPreviewScreen Flipped = Subsystem->GetDesignerPreviewScreen(Blueprint);
			TestTrue(TEXT("Flipped"), Flipped.bSafeZonesFlipped);
			TestEqual(TEXT("The flip keeps the size from the resize handle"), Flipped.Width, Landscape.Width + 20);
			DesignerTest::OpenAndWaitUntil(Blueprint, RecordPreview(AfterFlip), [this, Blueprint, Done, Subsystem, RecordPreview, BeforeFlip, AfterFlip, AfterSwap]()
			{
				TestTrue(TEXT("The flip keeps the preview"), BeforeFlip->IsValid() && *AfterFlip == *BeforeFlip);
				TestTrue(TEXT("Swap"), Subsystem->SwapDesignerPreviewOrientation(Blueprint));
				TestFalse(TEXT("A swap clears the flip"), Subsystem->GetDesignerPreviewScreen(Blueprint).bSafeZonesFlipped);

				UE::UMGEditor::Tests::FScriptCall PortraitFlip(Subsystem, TEXT("FlipDesignerPreviewSafeZones"));
				PortraitFlip.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
				TestEqual(TEXT("Flip refused in portrait"), PortraitFlip.CallAndCaptureErrors(),
					FString(TEXT("FlipDesignerPreviewSafeZones: Safe zones can be flipped only for a landscape screen size with a device profile.")));

				DesignerTest::OpenAndWaitUntil(Blueprint, RecordPreview(AfterSwap), [this, Blueprint, Done, BeforeFlip, AfterSwap]()
				{
					TestTrue(TEXT("A new orientation recreates the preview"), AfterSwap->IsValid() && *AfterSwap != *BeforeFlip);
					GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->CloseAllEditorsForAsset(Blueprint);
					Done.Execute();
				});
			});
		});
	});

	LatentIt("Shows the debug safe zone instead of the device until a screen size is chosen and keeps the device saved", FTimespan::FromSeconds(60), [this](const FDoneDelegate& Done)
	{
		const FPlayScreenResolution* Device = DesignerTest::FindResolution([](const FPlayScreenResolution& Resolution)
		{
			return Resolution.bCanSwapAspectRatio && !Resolution.ProfileName.IsEmpty() && Resolution.LogicalWidth != Resolution.LogicalHeight;
		});
		IConsoleVariable* DebugSafeZoneRatio = IConsoleManager::Get().FindConsoleVariable(TEXT("r.DebugSafeZone.TitleRatio"));
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("PreviewScreenDebugSafeZone"), UBorder::StaticClass());
		if (!Device || !TestNotNull(TEXT("Debug safe zone ratio"), DebugSafeZoneRatio) || !TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			AddInfo(TEXT("No common screen size has a device profile and can swap orientation."));
			Done.Execute();
			return;
		}

		UUMGDesignerEditorSubsystem* Subsystem = UUMGDesignerEditorSubsystem::Get();
		Subsystem->SetDesignerPreviewScreenSize(Blueprint, Device->Description);
		if (Subsystem->GetDesignerPreviewScreen(Blueprint).bIsPortrait)
		{
			Subsystem->SwapDesignerPreviewOrientation(Blueprint);
		}

		DesignerTest::OpenAndWaitUntil(Blueprint, &DesignerTest::IsPreviewLaidOut, [this, Blueprint, Done, Subsystem, Device, DebugSafeZoneRatio]()
		{
			const FUMGDesignerPreviewScreen Landscape = Subsystem->GetDesignerPreviewScreen(Blueprint);
			const float SavedRatio = DebugSafeZoneRatio->GetFloat();
			DebugSafeZoneRatio->Set(0.9f, ECVF_SetByConsole);
			const FUMGDesignerPreviewScreen Hidden = Subsystem->GetDesignerPreviewScreen(Blueprint);
			TestTrue(TEXT("The designer hides the device"), Hidden.DeviceProfile.IsEmpty());
			TestFalse(TEXT("Without the device the safe zones cannot flip"), Hidden.bCanFlipSafeZones);
			TestFalse(TEXT("The Screen Size menu does not check the device"), Subsystem->IsDesignerPreviewScreenResolution(Blueprint, *Device));

			TestTrue(TEXT("Swap"), Subsystem->SwapDesignerPreviewOrientation(Blueprint));
			const FUMGDesignerPreviewScreen Swapped = Subsystem->GetDesignerPreviewScreen(Blueprint);
			TestEqual(TEXT("The swap scales with the hidden device, width"), Swapped.Width, Landscape.Height);
			TestEqual(TEXT("The swap scales with the hidden device, height"), Swapped.Height, Landscape.Width);
			TestTrue(TEXT("The designer still hides the device"), Swapped.DeviceProfile.IsEmpty());
			FString SavedProfile;
			GConfig->GetString(TEXT("UMGEditor.Designer"), TEXT("ProfileName"), SavedProfile, GEditorPerProjectIni);
			TestEqual(TEXT("The device stays saved"), SavedProfile, Device->ProfileName);

			DebugSafeZoneRatio->Set(SavedRatio, ECVF_SetByConsole);
			TestTrue(TEXT("The device stays hidden until a screen size is chosen"), Subsystem->GetDesignerPreviewScreen(Blueprint).DeviceProfile.IsEmpty());
			Subsystem->SetDesignerPreviewScreenSize(Blueprint, Device->Description);
			TestEqual(TEXT("A chosen screen size shows its device"), Subsystem->GetDesignerPreviewScreen(Blueprint).DeviceProfile, Device->ProfileName);

			GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->CloseAllEditorsForAsset(Blueprint);
			Done.Execute();
		});
	});
}

// ============================================================================
// DoesPropertyExistInClass and DoesFunctionExistInClass
// ============================================================================

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_DoesPropertyExistInClass,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.DoesPropertyExistInClass", UE::UMGEditor::Tests::Flags)
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_DoesPropertyExistInClass)

void FWidgetBlueprintEditorSubsystemSpec_DoesPropertyExistInClass::Define()
{
	It("rejects a null class or property", [this]()
	{
		FProperty* Property = UTextBlock::StaticClass()->FindPropertyByName(FName("Font"));
		FText Error;
		TestFalse(TEXT("null class"), UWidgetBlueprintEditorSubsystem::DoesPropertyExistInClass(nullptr, Property, Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Cannot check property existence: missing class or property."));
		Error = FText::GetEmpty();
		TestFalse(TEXT("null property"), UWidgetBlueprintEditorSubsystem::DoesPropertyExistInClass(UTextBlock::StaticClass(), nullptr, Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Cannot check property existence: missing class or property."));
	});

	It("reports a property missing from the class", [this]()
	{
		FProperty* Property = UTextBlock::StaticClass()->FindPropertyByName(FName("Font"));
		TestNotNull(TEXT("fixture property"), Property);
		FText Error;
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::DoesPropertyExistInClass(UImage::StaticClass(), Property, Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Property 'Font' does not exist on class 'Image'."));
	});

	It("reports a same-named property of a different type", [this]()
	{
		// Pinned as-is: both sides are StructProperty, so the message names the same type twice.
		FProperty* Property = UTextBlock::StaticClass()->FindPropertyByName(FName("ColorAndOpacity"));
		TestNotNull(TEXT("fixture property"), Property);
		FText Error;
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::DoesPropertyExistInClass(UButton::StaticClass(), Property, Error));
		TestEqual(TEXT("error"), Error.ToString(),
			TEXT("Property 'ColorAndOpacity' on class 'Button' has type 'StructProperty' which is not compatible with the original type 'StructProperty'."));
	});

	It("accepts an identical or inherited property and leaves the error untouched", [this]()
	{
		FText Error;
		FProperty* Font = UTextBlock::StaticClass()->FindPropertyByName(FName("Font"));
		TestTrue(TEXT("same class"), UWidgetBlueprintEditorSubsystem::DoesPropertyExistInClass(UTextBlock::StaticClass(), Font, Error));
		FProperty* Visibility = UWidget::StaticClass()->FindPropertyByName(FName("Visibility"));
		TestTrue(TEXT("inherited by subclass"), UWidgetBlueprintEditorSubsystem::DoesPropertyExistInClass(UTextBlock::StaticClass(), Visibility, Error));
		TestTrue(TEXT("error untouched"), Error.IsEmpty());
	});
}

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_DoesFunctionExistInClass,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.DoesFunctionExistInClass", UE::UMGEditor::Tests::Flags)
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_DoesFunctionExistInClass)

void FWidgetBlueprintEditorSubsystemSpec_DoesFunctionExistInClass::Define()
{
	It("rejects a null class or function", [this]()
	{
		UFunction* Function = UTextBlock::StaticClass()->FindFunctionByName(FName("SetText"));
		FText Error;
		TestFalse(TEXT("null class"), UWidgetBlueprintEditorSubsystem::DoesFunctionExistInClass(nullptr, Function, Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Cannot check function existence: missing class or function."));
		Error = FText::GetEmpty();
		TestFalse(TEXT("null function"), UWidgetBlueprintEditorSubsystem::DoesFunctionExistInClass(UTextBlock::StaticClass(), nullptr, Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Cannot check function existence: missing class or function."));
	});

	It("reports a function missing from the class", [this]()
	{
		UFunction* Function = UTextBlock::StaticClass()->FindFunctionByName(FName("SetText"));
		TestNotNull(TEXT("fixture function"), Function);
		FText Error;
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::DoesFunctionExistInClass(UImage::StaticClass(), Function, Error));
		TestEqual(TEXT("error"), Error.ToString(), TEXT("Function 'SetText' does not exist on class 'Image'."));
	});

	It("reports a same-named function with an incompatible signature", [this]()
	{
		UFunction* Function = UTextBlock::StaticClass()->FindFunctionByName(FName("SetColorAndOpacity"));
		TestNotNull(TEXT("fixture function"), Function);
		FText Error;
		TestFalse(TEXT("result"), UWidgetBlueprintEditorSubsystem::DoesFunctionExistInClass(UImage::StaticClass(), Function, Error));
		TestEqual(TEXT("error"), Error.ToString(),
			TEXT("Function 'SetColorAndOpacity' on class 'Image' has a signature incompatible with the original on class 'TextBlock'."));
	});

	It("accepts an identical or inherited function and leaves the error untouched", [this]()
	{
		FText Error;
		UFunction* SetText = UTextBlock::StaticClass()->FindFunctionByName(FName("SetText"));
		TestTrue(TEXT("same class"), UWidgetBlueprintEditorSubsystem::DoesFunctionExistInClass(UTextBlock::StaticClass(), SetText, Error));
		UFunction* SetVisibility = UWidget::StaticClass()->FindFunctionByName(FName("SetVisibility"));
		TestTrue(TEXT("inherited by subclass"), UWidgetBlueprintEditorSubsystem::DoesFunctionExistInClass(UTextBlock::StaticClass(), SetVisibility, Error));
		TestTrue(TEXT("error untouched"), Error.IsEmpty());
	});
}

// ============================================================================
// WalkWidgetTree and ComputeWidgetTreeDepth
// ============================================================================

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_WalkWidgetTree,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.WalkWidgetTree", UE::UMGEditor::Tests::Flags)
	UWidgetBlueprint* Blueprint = nullptr;
	TArray<FString> Visits;
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_WalkWidgetTree)

void FWidgetBlueprintEditorSubsystemSpec_WalkWidgetTree::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	// Root(Canvas)( Branch(Vertical)(Leaf), Area(ExpandableArea)(Header=H, Body=Bd) )
	BeforeEach([this]()
	{
		Visits.Reset();
		Blueprint = OpTest::CreateBlueprint(TEXT("Walk"));
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		UWidget* Branch = OpTest::AddNamed(Blueprint, UVerticalBox::StaticClass(), TEXT("Branch"), Root);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Leaf"), Branch);
		UWidget* Area = OpTest::AddNamed(Blueprint, UExpandableArea::StaticClass(), TEXT("Area"), Root);
		OpTest::AddToSlot(Blueprint, Area, FName("Header"), UTextBlock::StaticClass(), TEXT("H"));
		OpTest::AddToSlot(Blueprint, Area, FName("Body"), UImage::StaticClass(), TEXT("Bd"));
	});

	AfterEach([this]()
	{
		Blueprint = nullptr;
	});

	It("visits nothing for a null blueprint or an empty tree", [this]()
	{
		auto Collect = [this](const UWidget* Widget, int32 Depth, FName SlotName)
		{
			Visits.Add(Widget->GetName());
		};
		UWidgetBlueprintEditorSubsystem::WalkWidgetTree(nullptr, nullptr, INDEX_NONE, Collect);
		UWidgetBlueprint* Empty = OpTest::CreateBlueprint(TEXT("WalkEmpty"));
		UWidgetBlueprintEditorSubsystem::WalkWidgetTree(Empty, nullptr, INDEX_NONE, Collect);
		TestEqual(TEXT("visits"), Visits.Num(), 0);
	});

	It("walks depth first, panel children before named slots, reporting depth and slot name", [this]()
	{
		UWidgetBlueprintEditorSubsystem::WalkWidgetTree(Blueprint, nullptr, INDEX_NONE,
			[this](const UWidget* Widget, int32 Depth, FName SlotName)
			{
				Visits.Add(FString::Printf(TEXT("%s:%d:%s"), *Widget->GetName(), Depth, *SlotName.ToString()));
			});
		TestEqual(TEXT("visits"), FString::Join(Visits, TEXT(" ")), TEXT("Root:0:None Branch:1:None Leaf:2:None Area:1:None H:2:Header Bd:2:Body"));
	});

	It("cuts off at MaxDepth", [this]()
	{
		auto Collect = [this](const UWidget* Widget, int32 Depth, FName SlotName)
		{
			Visits.Add(FString::Printf(TEXT("%s:%d"), *Widget->GetName(), Depth));
		};
		UWidgetBlueprintEditorSubsystem::WalkWidgetTree(Blueprint, nullptr, 0, Collect);
		TestEqual(TEXT("depth 0"), FString::Join(Visits, TEXT(" ")), TEXT("Root:0"));
		Visits.Reset();
		UWidgetBlueprintEditorSubsystem::WalkWidgetTree(Blueprint, nullptr, 1, Collect);
		TestEqual(TEXT("depth 1"), FString::Join(Visits, TEXT(" ")), TEXT("Root:0 Branch:1 Area:1"));
		Visits.Reset();
		UWidgetBlueprintEditorSubsystem::WalkWidgetTree(Blueprint, nullptr, 2, Collect);
		TestEqual(TEXT("depth 2 reaches every widget"), Visits.Num(), 6);
	});

	It("starts from the given widget with depth relative to it", [this]()
	{
		UWidgetBlueprintEditorSubsystem::WalkWidgetTree(Blueprint, OpTest::Find(Blueprint, TEXT("Branch")), INDEX_NONE,
			[this](const UWidget* Widget, int32 Depth, FName SlotName)
			{
				Visits.Add(FString::Printf(TEXT("%s:%d"), *Widget->GetName(), Depth));
			});
		TestEqual(TEXT("visits"), FString::Join(Visits, TEXT(" ")), TEXT("Branch:0 Leaf:1"));
	});
}

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_ComputeWidgetTreeDepth,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.ComputeWidgetTreeDepth", UE::UMGEditor::Tests::Flags)
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_ComputeWidgetTreeDepth)

void FWidgetBlueprintEditorSubsystemSpec_ComputeWidgetTreeDepth::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	It("returns -1 for a null blueprint and 0 for an empty tree", [this]()
	{
		TestEqual(TEXT("null blueprint"), UWidgetBlueprintEditorSubsystem::ComputeWidgetTreeDepth(nullptr), -1);
		UWidgetBlueprint* Empty = OpTest::CreateBlueprint(TEXT("DepthEmpty"));
		TestEqual(TEXT("empty tree"), UWidgetBlueprintEditorSubsystem::ComputeWidgetTreeDepth(Empty), 0);
	});

	It("counts panel and named slot levels", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("Depth"));
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		TestEqual(TEXT("root only"), UWidgetBlueprintEditorSubsystem::ComputeWidgetTreeDepth(Blueprint), 0);

		UWidget* Branch = OpTest::AddNamed(Blueprint, UVerticalBox::StaticClass(), TEXT("Branch"), Root);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Leaf"), Branch);
		TestEqual(TEXT("two levels of panels"), UWidgetBlueprintEditorSubsystem::ComputeWidgetTreeDepth(Blueprint), 2);
		TestEqual(TEXT("from the branch"), UWidgetBlueprintEditorSubsystem::ComputeWidgetTreeDepth(Blueprint, Branch), 1);
		TestEqual(TEXT("from a leaf"), UWidgetBlueprintEditorSubsystem::ComputeWidgetTreeDepth(Blueprint, OpTest::Find(Blueprint, TEXT("Leaf"))), 0);

		UWidget* Area = OpTest::AddNamed(Blueprint, UExpandableArea::StaticClass(), TEXT("Area"), Root);
		UWidget* HeaderBox = OpTest::AddToSlot(Blueprint, Area, FName("Header"), UVerticalBox::StaticClass(), TEXT("HeaderBox"));
		UWidget* Deep = OpTest::AddToSlot(Blueprint, Area, FName("Body"), UBorder::StaticClass(), TEXT("Deep"));
		OpTest::AddNamed(Blueprint, UVerticalBox::StaticClass(), TEXT("DeepBox"), Deep);
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("DeepLeaf"), OpTest::FindPanel(Blueprint, TEXT("DeepBox")));
		TestNotNull(TEXT("fixture"), HeaderBox);
		TestEqual(TEXT("named slot content deepens the tree"), UWidgetBlueprintEditorSubsystem::ComputeWidgetTreeDepth(Blueprint), 4);
		TestEqual(TEXT("from the area"), UWidgetBlueprintEditorSubsystem::ComputeWidgetTreeDepth(Blueprint, Area), 3);
	});
}

// ============================================================================
// A child of a Widget Blueprint: its own tree has no root, its layout is the parent's
// ============================================================================

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_ChildOfWidgetBlueprint,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.ChildOfWidgetBlueprint", UE::UMGEditor::Tests::Flags)
	UWidgetBlueprint* Parent = nullptr;
	UWidgetBlueprint* Child = nullptr;
	TArray<FString> Visits;
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_ChildOfWidgetBlueprint)

void FWidgetBlueprintEditorSubsystemSpec_ChildOfWidgetBlueprint::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	// Parent: Root(Vertical)( First, Second, Content(NamedSlot) ); Child: no widgets of its own.
	// The slot is empty: UMG refuses a subclass that fills a slot already holding content.
	BeforeEach([this]()
	{
		Visits.Reset();
		Parent = OpTest::CreateBlueprint(TEXT("InheritParent"));
		UWidget* Root = OpTest::AddNamed(Parent, UVerticalBox::StaticClass(), TEXT("Root"), nullptr);
		OpTest::AddNamed(Parent, UTextBlock::StaticClass(), TEXT("First"), Root);
		OpTest::AddNamed(Parent, UTextBlock::StaticClass(), TEXT("Second"), Root);
		OpTest::AddNamed(Parent, UNamedSlot::StaticClass(), TEXT("Content"), Root);
		FKismetEditorUtilities::CompileBlueprint(Parent);
		Child = OpTest::CreateBlueprint(TEXT("InheritChild"), nullptr, Parent->GeneratedClass.Get());
	});

	AfterEach([this]()
	{
		Parent = nullptr;
		Child = nullptr;
	});

	auto CollectVisits = [this](const UWidget* Widget, int32 Depth, FName SlotName)
	{
		Visits.Add(FString::Printf(TEXT("%s:%d:%s"), *Widget->GetName(), Depth, *SlotName.ToString()));
	};

	It("walks and lists the parent's layout, all inherited, for a child with no widgets of its own", [this, CollectVisits]()
	{
		if (!TestNotNull(TEXT("child created"), Child) || !TestNull(TEXT("precondition: child has no root"), Child->WidgetTree->RootWidget.Get()))
		{
			return;
		}
		UWidgetBlueprintEditorSubsystem::WalkWidgetTree(Child, nullptr, INDEX_NONE, CollectVisits);
		TestEqual(TEXT("visits"), FString::Join(Visits, TEXT(" ")), TEXT("Root:0:None First:1:None Second:1:None Content:1:None"));
		TestEqual(TEXT("depth"), UWidgetBlueprintEditorSubsystem::ComputeWidgetTreeDepth(Child), 1);

		const FUMGWidgetTreeInfo Tree = OpTest::Utils()->GetWidgets(Child);
		TestEqual(TEXT("widget count"), Tree.Info.WidgetCount, 4);
		TestEqual(TEXT("all inherited"), Tree.Info.InheritedWidgetCount, 4);
		TestTrue(TEXT("root class"), Tree.Info.RootWidgetClass == UVerticalBox::StaticClass());
	});

	It("puts the child's content in the inherited slot it fills", [this, CollectVisits]()
	{
		const FUMGWidgetInfo Filled = OpTest::Utils()->SetNamedSlotContent(Child, FName("Content"), UTextBlock::StaticClass(), FName("Filled"));
		if (!TestNotNull(TEXT("child fills the inherited slot"), Filled.Widget.Get()))
		{
			return;
		}
		UWidgetBlueprintEditorSubsystem::WalkWidgetTree(Child, nullptr, INDEX_NONE, CollectVisits);
		TestEqual(TEXT("visits"), FString::Join(Visits, TEXT(" ")), TEXT("Root:0:None First:1:None Second:1:None Content:1:None Filled:2:Content"));

		const FUMGWidgetTreeInfo Tree = OpTest::Utils()->GetWidgets(Child);
		TArray<FString> Names;
		for (const FUMGWidgetInfo& Info : Tree.Widgets)
		{
			Names.Add(FString::Printf(TEXT("%s%s"), *Info.WidgetName.ToString(), Info.bInherited ? TEXT("") : TEXT("(own)")));
		}
		TestEqual(TEXT("widgets"), FString::Join(Names, TEXT(" ")), TEXT("Root First Second Content Filled(own)"));
		if (Tree.Widgets.Num() == 5)
		{
			TestEqual(TEXT("the fill's host is the parent's slot"), Tree.Widgets[4].NamedSlotHost.Get(), Parent->WidgetTree->FindWidget(TEXT("Content")));
		}
	});
}

// ============================================================================
// GetPaletteCategory and SetPaletteCategory
// ============================================================================

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_Palette,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.Palette", UE::UMGEditor::Tests::Flags)
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_Palette)

void FWidgetBlueprintEditorSubsystemSpec_Palette::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	It("Reports the class default category on a new blueprint", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("PaletteDefault"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		TestEqual(TEXT("Category"),
			OpTest::Utils()->GetPaletteCategory(Blueprint).ToString(),
			GetDefault<UUserWidget>()->PaletteCategory.ToString());
	});

	It("Sets the category the palette lists the blueprint under, loaded or not, and marks the package dirty", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("PaletteSet"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}
		Blueprint->GetPackage()->SetDirtyFlag(false);

		UWidgetBlueprintEditorSubsystem* Subsystem = OpTest::Utils();
		Subsystem->SetPaletteCategory(Blueprint, FText::FromString(TEXT("Test Palette")));

		TestEqual(TEXT("Read back"), Subsystem->GetPaletteCategory(Blueprint).ToString(), FString(TEXT("Test Palette")));
		TestEqual(TEXT("Default object"), Blueprint->GeneratedClass->GetDefaultObject<UUserWidget>()->PaletteCategory.ToString(), FString(TEXT("Test Palette")));
		TestEqual(TEXT("Asset registry copy"), Blueprint->PaletteCategory, FString(TEXT("Test Palette")));
		TestEqual(TEXT("Palette entry for the loaded class"),
			FWidgetBlueprintEditorUtils::GetPaletteCategory(TSubclassOf<UWidget>(Blueprint->GeneratedClass)).ToString(), FString(TEXT("Test Palette")));
		TestEqual(TEXT("Palette entry from asset data"),
			FWidgetBlueprintEditorUtils::GetPaletteCategory(FAssetData(Blueprint), nullptr).ToString(), FString(TEXT("Test Palette")));
		TestTrue(TEXT("Dirties the package"), Blueprint->GetPackage()->IsDirty());
	});

	It("Keeps the category across a compile", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("PaletteCompile"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UWidgetBlueprintEditorSubsystem* Subsystem = OpTest::Utils();
		Subsystem->SetPaletteCategory(Blueprint, FText::FromString(TEXT("Compiled Palette")));
		if (!TestTrue(TEXT("Compiles"), UBlueprintEditorLibrary::CompileBlueprint(Blueprint)))
		{
			return;
		}

		TestEqual(TEXT("Category"), Subsystem->GetPaletteCategory(Blueprint).ToString(), FString(TEXT("Compiled Palette")));
	});

	It("Raises no script error on a valid call", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("PaletteScriptOk"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		UE::UMGEditor::Tests::FScriptCall SetCategory(OpTest::Utils(), TEXT("SetPaletteCategory"));
		SetCategory.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		SetCategory.Param<FText>(TEXT("Category")) = FText::FromString(TEXT("Script Palette"));
		TestEqual(TEXT("SetPaletteCategory errors"), SetCategory.CallAndCaptureErrors(), FString());

		UE::UMGEditor::Tests::FScriptCall GetCategory(OpTest::Utils(), TEXT("GetPaletteCategory"));
		GetCategory.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		TestEqual(TEXT("GetPaletteCategory errors"), GetCategory.CallAndCaptureErrors(), FString());
		TestEqual(TEXT("GetPaletteCategory result"), GetCategory.Param<FText>(TEXT("ReturnValue")).ToString(), FString(TEXT("Script Palette")));
	});

	It("Raises a script error for a null blueprint", [this]()
	{
		const FName FunctionNames[] = { TEXT("GetPaletteCategory"), TEXT("SetPaletteCategory") };
		for (const FName FunctionName : FunctionNames)
		{
			UE::UMGEditor::Tests::FScriptCall Call(OpTest::Utils(), FunctionName);
			Call.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = nullptr;
			TestEqual(FunctionName.ToString(), Call.CallAndCaptureErrors(), FunctionName.ToString() + TEXT(": WidgetBlueprint is required."));
		}
	});

	It("Raises a script error and changes nothing for an empty or whitespace category", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("PaletteEmpty"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}

		OpTest::Utils()->SetPaletteCategory(Blueprint, FText::FromString(TEXT("Kept Palette")));
		Blueprint->GetPackage()->SetDirtyFlag(false);

		const TCHAR* EmptyCategories[] = { TEXT(""), TEXT("   ") };
		for (const TCHAR* EmptyCategory : EmptyCategories)
		{
			UE::UMGEditor::Tests::FScriptCall SetCategory(OpTest::Utils(), TEXT("SetPaletteCategory"));
			SetCategory.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
			SetCategory.Param<FText>(TEXT("Category")) = FText::FromString(EmptyCategory);
			TestEqual(FString::Printf(TEXT("'%s'"), EmptyCategory), SetCategory.CallAndCaptureErrors(), FString(TEXT("SetPaletteCategory: Category cannot be empty.")));
		}

		TestEqual(TEXT("Category unchanged"), OpTest::Utils()->GetPaletteCategory(Blueprint).ToString(), FString(TEXT("Kept Palette")));
		TestEqual(TEXT("Asset registry copy unchanged"), Blueprint->PaletteCategory, FString(TEXT("Kept Palette")));
		TestFalse(TEXT("Package stays clean"), Blueprint->GetPackage()->IsDirty());
	});

	It("Raises a script error and changes nothing when the blueprint has no generated class", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("PaletteNoClass"));
		if (!TestNotNull(TEXT("Blueprint"), Blueprint))
		{
			return;
		}
		Blueprint->GetPackage()->SetDirtyFlag(false);

		UClass* GeneratedClass = Blueprint->GeneratedClass;
		Blueprint->GeneratedClass = nullptr;
		ON_SCOPE_EXIT
		{
			Blueprint->GeneratedClass = GeneratedClass;
		};

		UE::UMGEditor::Tests::FScriptCall SetCategory(OpTest::Utils(), TEXT("SetPaletteCategory"));
		SetCategory.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
		SetCategory.Param<FText>(TEXT("Category")) = FText::FromString(TEXT("Unused Palette"));
		TestEqual(TEXT("Error"), SetCategory.CallAndCaptureErrors(),
			FString::Printf(TEXT("SetPaletteCategory: '%s' has no generated class. Compile it first."), *Blueprint->GetName()));
		TestTrue(TEXT("Asset registry copy unchanged"), Blueprint->PaletteCategory.IsEmpty());
		TestFalse(TEXT("Package stays clean"), Blueprint->GetPackage()->IsDirty());
	});
}

// ============================================================================
// Legacy property bindings
// ============================================================================

namespace UE::UMGEditor::Tests::PropertyBindingPrivate
{
	/** A compiled blueprint with a TextBlock named Txt under a canvas, and member variables Label (Text) and Flag (bool). */
	inline UWidgetBlueprint* CreateBlueprintWithText(const TCHAR* Prefix, UWidget*& OutText)
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(Prefix);
		UWidget* Root = OpTest::AddNamed(Blueprint, UCanvasPanel::StaticClass(), TEXT("Root"), nullptr);
		OutText = OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Txt"), Root);

		FEdGraphPinType TextType;
		TextType.PinCategory = UEdGraphSchema_K2::PC_Text;
		FBlueprintEditorUtils::AddMemberVariable(Blueprint, TEXT("Label"), TextType);
		FEdGraphPinType BoolType;
		BoolType.PinCategory = UEdGraphSchema_K2::PC_Boolean;
		FBlueprintEditorUtils::AddMemberVariable(Blueprint, TEXT("Flag"), BoolType);

		UBlueprintEditorLibrary::CompileBlueprint(Blueprint);
		return Blueprint;
	}
}

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_PropertyBindings,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.PropertyBindings", UE::UMGEditor::Tests::Flags)
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_PropertyBindings)

void FWidgetBlueprintEditorSubsystemSpec_PropertyBindings::Define()
{
	namespace BindingTest = UE::UMGEditor::Tests::PropertyBindingPrivate;

	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	It("Creates a binding function, binds the property to it and compiles", [this]()
	{
		UWidget* Text = nullptr;
		UWidgetBlueprint* Blueprint = BindingTest::CreateBlueprintWithText(TEXT("BindingCreate"), Text);
		if (!TestNotNull(TEXT("Text"), Text) || !TestTrue(TEXT("Property bindings are allowed"), Blueprint->ArePropertyBindingsAllowed()))
		{
			return;
		}

		const FName FunctionName = OpTest::Utils()->CreatePropertyBindingFunction(Blueprint, Text, TEXT("ColorAndOpacity"));
		TestEqual(TEXT("Function name"), FunctionName, FName(TEXT("Get_Txt_ColorAndOpacity")));
		TestNotNull(TEXT("The function exists"), Blueprint->SkeletonGeneratedClass->FindFunctionByName(FunctionName));

		const TArray<FUMGPropertyBindingInfo> Bindings = OpTest::Utils()->GetPropertyBindings(Blueprint);
		if (TestEqual(TEXT("One binding"), Bindings.Num(), 1))
		{
			TestEqual(TEXT("Widget"), Bindings[0].WidgetName, FName(TEXT("Txt")));
			TestEqual(TEXT("Property"), Bindings[0].PropertyName, FName(TEXT("ColorAndOpacity")));
			TestTrue(TEXT("Bound to a function"), Bindings[0].bIsFunction);
			TestEqual(TEXT("Source"), Bindings[0].SourceName, FunctionName);
			TestTrue(TEXT("Valid"), Bindings[0].bIsValid);
		}

		TestTrue(TEXT("Compiles"), UBlueprintEditorLibrary::CompileBlueprint(Blueprint));
		TestNotEqual(TEXT("No compile error"), Blueprint->Status.GetValue(), EBlueprintStatus::BS_Error);
	});

	It("Binds a property to a member variable and to an existing function, replacing the earlier binding", [this]()
	{
		UWidget* Text = nullptr;
		UWidgetBlueprint* Blueprint = BindingTest::CreateBlueprintWithText(TEXT("BindingExisting"), Text);
		if (!TestNotNull(TEXT("Text"), Text))
		{
			return;
		}

		TestTrue(TEXT("Bind to the variable"), OpTest::Utils()->BindWidgetProperty(Blueprint, Text, TEXT("Text"), TEXT("Label")));
		TArray<FUMGPropertyBindingInfo> Bindings = OpTest::Utils()->GetPropertyBindings(Blueprint);
		if (TestEqual(TEXT("One binding"), Bindings.Num(), 1))
		{
			TestFalse(TEXT("Bound to a variable"), Bindings[0].bIsFunction);
			TestEqual(TEXT("Source"), Bindings[0].SourceName, FName(TEXT("Label")));
			TestTrue(TEXT("Valid"), Bindings[0].bIsValid);
		}

		TestNotEqual(TEXT("ColorAndOpacity gets a function of its own"), OpTest::Utils()->CreatePropertyBindingFunction(Blueprint, Text, TEXT("ColorAndOpacity")), FName());

		const FName TextFunctionName = OpTest::Utils()->CreatePropertyBindingFunction(Blueprint, Text, TEXT("Text"));
		TestTrue(TEXT("Bind Text to the existing function"), OpTest::Utils()->BindWidgetProperty(Blueprint, Text, TEXT("Text"), TextFunctionName));
		Bindings = OpTest::Utils()->GetPropertyBindings(Blueprint);
		const FUMGPropertyBindingInfo* TextBinding = Bindings.FindByPredicate([](const FUMGPropertyBindingInfo& Info) { return Info.PropertyName == TEXT("Text"); });
		TestEqual(TEXT("Two bindings: Text and ColorAndOpacity"), Bindings.Num(), 2);
		if (TestNotNull(TEXT("Text binding"), TextBinding))
		{
			TestTrue(TEXT("Text is now bound to a function"), TextBinding->bIsFunction);
			TestEqual(TEXT("Text source"), TextBinding->SourceName, TextFunctionName);
		}
		TestTrue(TEXT("Compiles"), UBlueprintEditorLibrary::CompileBlueprint(Blueprint));
	});

	It("Removes a binding and keeps its function", [this]()
	{
		UWidget* Text = nullptr;
		UWidgetBlueprint* Blueprint = BindingTest::CreateBlueprintWithText(TEXT("BindingRemove"), Text);
		if (!TestNotNull(TEXT("Text"), Text))
		{
			return;
		}

		const FName FunctionName = OpTest::Utils()->CreatePropertyBindingFunction(Blueprint, Text, TEXT("ColorAndOpacity"));
		TestTrue(TEXT("Remove"), OpTest::Utils()->RemovePropertyBinding(Blueprint, Text, TEXT("ColorAndOpacity")));
		TestEqual(TEXT("No binding left"), OpTest::Utils()->GetPropertyBindings(Blueprint).Num(), 0);
		TestNotNull(TEXT("The function is kept"), Blueprint->SkeletonGeneratedClass->FindFunctionByName(FunctionName));
		TestFalse(TEXT("Removing again finds nothing"), OpTest::Utils()->RemovePropertyBinding(Blueprint, Text, TEXT("ColorAndOpacity")));
	});

	It("Raises a script error and binds nothing for a property, source or widget that can't be bound", [this]()
	{
		UWidget* Text = nullptr;
		UWidgetBlueprint* Blueprint = BindingTest::CreateBlueprintWithText(TEXT("BindingReject"), Text);
		UWidget* OtherText = nullptr;
		BindingTest::CreateBlueprintWithText(TEXT("BindingRejectOther"), OtherText);
		if (!TestNotNull(TEXT("Text"), Text) || !TestNotNull(TEXT("OtherText"), OtherText))
		{
			return;
		}

		const auto CallBind = [Blueprint](UWidget* Widget, const TCHAR* PropertyName, const TCHAR* SourceName)
		{
			UE::UMGEditor::Tests::FScriptCall Bind(OpTest::Utils(), GET_FUNCTION_NAME_CHECKED(UWidgetBlueprintEditorSubsystem, BindWidgetProperty));
			Bind.Param<UWidgetBlueprint*>(TEXT("WidgetBlueprint")) = Blueprint;
			Bind.Param<UWidget*>(TEXT("Widget")) = Widget;
			Bind.Param<FName>(TEXT("PropertyName")) = FName(PropertyName);
			Bind.Param<FName>(TEXT("SourceName")) = FName(SourceName);
			return Bind.CallAndCaptureErrors();
		};

		TestTrue(TEXT("A property without a delegate"), CallBind(Text, TEXT("Justification"), TEXT("Label")).Contains(TEXT("is not a bindable property")));
		TestTrue(TEXT("An unknown source"), CallBind(Text, TEXT("Text"), TEXT("NoSuchMember")).Contains(TEXT("is not a function or member variable")));
		TestTrue(TEXT("A source of an incompatible type"), CallBind(Text, TEXT("ColorAndOpacity"), TEXT("Flag")).Contains(TEXT("can't provide")));
		TestTrue(TEXT("A widget of another blueprint"), CallBind(OtherText, TEXT("Text"), TEXT("Label")).Contains(TEXT("does not belong to WidgetBlueprint")));
		TestEqual(TEXT("Nothing was bound"), Blueprint->Bindings.Num(), 0);
	});
}

// ============================================================================
// Class default edit during PIE
// ============================================================================

BEGIN_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_ClassDefaultEditInPIE,
	"Editor.UMG.WidgetBlueprint.EditorSubsystem.ClassDefaultEditInPIE", UE::UMGEditor::Tests::Flags)
	UWorld* World = nullptr;
END_DEFINE_SPEC(FWidgetBlueprintEditorSubsystemSpec_ClassDefaultEditInPIE)

void FWidgetBlueprintEditorSubsystemSpec_ClassDefaultEditInPIE::Define()
{
	BeforeAll([this]()
	{
		UE::UMGEditor::Tests::RegisterTestMountPoint();
	});

	AfterAll([this]()
	{
		UE::UMGEditor::Tests::UnregisterTestMountPoint();
	});

	BeforeEach([this]()
	{
		World = UWorld::CreateWorld(EWorldType::PIE, false, MakeUniqueObjectName(GetTransientPackage(), UWorld::StaticClass(), TEXT("ClassDefaultEditInPIEWorld")));
		World->SetShouldTick(false);
		GEngine->CreateNewWorldContext(EWorldType::PIE).SetCurrentWorld(World);
	});

	AfterEach([this]()
	{
		GEngine->DestroyWorldContext(World);
		World->DestroyWorld(false);
		World = nullptr;
	});

	It("records the class default object but no game world instance in the open transaction", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("ClassDefaultEditInPIE"), UCanvasPanel::StaticClass());
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Label"), Blueprint->WidgetTree->RootWidget);
		FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::SkipSave);
		UUserWidget* Instance = CreateWidget<UUserWidget>(World, Blueprint->GeneratedClass.Get());
		UUserWidget* DefaultObject = Blueprint->GeneratedClass->GetDefaultObject<UUserWidget>();
		TestTrue(TEXT("the instance is an archetype instance of the class default object"), Instance && Instance->GetArchetype() == DefaultObject);
		if (!Instance)
		{
			return;
		}

		FProperty* ColorProperty = FindFProperty<FProperty>(UUserWidget::StaticClass(), TEXT("ColorAndOpacity"));
		FEditPropertyChain PropertyChain;
		PropertyChain.AddHead(ColorProperty);
		PropertyChain.SetActivePropertyNode(ColorProperty);
		PropertyChain.SetActiveMemberPropertyNode(ColorProperty);

		FScopedTransaction Transaction(INVTEXT("ClassDefaultEditInPIE"));
		DefaultObject->PreEditChange(PropertyChain);
		FPropertyChangedEvent PropertyChangedEvent(ColorProperty);
		FPropertyChangedChainEvent ChainEvent(PropertyChain, PropertyChangedEvent);
		DefaultObject->PostEditChangeChainProperty(ChainEvent);

		TestTrue(TEXT("class default object recorded"), GUndo && GUndo->ContainsObject(DefaultObject));
		TestFalse(TEXT("game world instance not recorded"), GUndo && GUndo->ContainsObject(Instance));
		Transaction.Cancel();
	});

	It("records no widget, widget tree or slot that the game world creates while a transaction is open", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("CreateInPIETransaction"), UCanvasPanel::StaticClass());
		OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Label"), Blueprint->WidgetTree->RootWidget);
		FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::SkipSave);

		// A designer drag keeps its transaction open over frames while the game goes on creating widgets.
		FScopedTransaction Transaction(INVTEXT("CreateInPIETransaction"));
		if (!TestNotNull(TEXT("a transaction is open"), GUndo))
		{
			return;
		}

		UUserWidget* Instance = CreateWidget<UUserWidget>(World, Blueprint->GeneratedClass.Get());
		UPanelWidget* LiveRoot = Instance ? Cast<UPanelWidget>(Instance->GetRootWidget()) : nullptr;
		if (!TestNotNull(TEXT("game world instance with a root panel"), LiveRoot))
		{
			Transaction.Cancel();
			return;
		}
		UPanelSlot* RuntimeSlot = LiveRoot->AddChild(NewObject<UTextBlock>(Instance->WidgetTree));

		TestFalse(TEXT("game world instance not recorded"), GUndo->ContainsObject(Instance));
		TestFalse(TEXT("its widget tree not recorded"), GUndo->ContainsObject(Instance->WidgetTree));
		Instance->WidgetTree->ForEachWidget([this](UWidget* Widget)
		{
			TestFalse(*FString::Printf(TEXT("%s not recorded"), *Widget->GetName()), GUndo->ContainsObject(Widget));
			TestFalse(*FString::Printf(TEXT("slot of %s not recorded"), *Widget->GetName()), Widget->Slot && GUndo->ContainsObject(Widget->Slot));
		});
		TestTrue(TEXT("the slot added at runtime exists"), RuntimeSlot != nullptr);

		UTextBlock* TemplateText = Blueprint->WidgetTree->ConstructWidget<UTextBlock>(UTextBlock::StaticClass(), TEXT("Added"));
		UPanelSlot* TemplateSlot = Cast<UPanelWidget>(Blueprint->WidgetTree->RootWidget)->AddChild(TemplateText);
		TestTrue(TEXT("a slot added to the blueprint's own tree is still recorded"), TemplateSlot && GUndo->ContainsObject(TemplateSlot));
		Transaction.Cancel();
	});

	It("records no widget that the game world makes with NewObject or ConstructWidget while a transaction is open", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("NewWidgetInPIETransaction"), UCanvasPanel::StaticClass());
		FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::SkipSave);
		UUserWidget* Instance = CreateWidget<UUserWidget>(World, Blueprint->GeneratedClass.Get());
		UPanelWidget* LiveRoot = Instance ? Cast<UPanelWidget>(Instance->GetRootWidget()) : nullptr;
		if (!TestNotNull(TEXT("game world instance with a root panel"), LiveRoot))
		{
			return;
		}

		FScopedTransaction Transaction(INVTEXT("NewWidgetInPIETransaction"));
		if (!TestNotNull(TEXT("a transaction is open"), GUndo))
		{
			return;
		}

		// Gameplay code and Python make widgets with NewObject as well as through the widget tree.
		const TArray<UWidget*> GameWidgets = {
			NewObject<UTextBlock>(Instance->WidgetTree, TEXT("InTree"), RF_Transactional),
			NewObject<UTextBlock>(LiveRoot, TEXT("InRoot"), RF_Transactional),
			Instance->WidgetTree->ConstructWidget<UTextBlock>(UTextBlock::StaticClass(), TEXT("Constructed")),
		};
		for (UWidget* Widget : GameWidgets)
		{
			TestFalse(*FString::Printf(TEXT("%s not recorded"), *Widget->GetName()), GUndo->ContainsObject(Widget));
			TestFalse(*FString::Printf(TEXT("%s not transactional"), *Widget->GetName()), Widget->HasAnyFlags(RF_Transactional));
		}
		Transaction.Cancel();
	});

	It("records a widget added to the blueprint's tree next to game world widgets, and undo and redo of the add work", [this]()
	{
		UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("TemplateAddInPIETransaction"), UCanvasPanel::StaticClass());
		UPanelWidget* TemplateRoot = Cast<UPanelWidget>(Blueprint->WidgetTree->RootWidget);
		// The add compiles the blueprint, so the game widget lives in a user widget of another class.
		UWidgetBlueprint* GameBlueprint = OpTest::CreateBlueprint(TEXT("GameHostInPIETransaction"), UCanvasPanel::StaticClass());
		FKismetEditorUtilities::CompileBlueprint(GameBlueprint, EBlueprintCompileOptions::SkipSave);
		UUserWidget* GameHost = CreateWidget<UUserWidget>(World, GameBlueprint->GeneratedClass.Get());
		if (!TestNotNull(TEXT("template root"), TemplateRoot) || !TestNotNull(TEXT("game world user widget"), GameHost)
			|| !TestNotNull(TEXT("game world user widget tree"), GameHost->WidgetTree.Get()))
		{
			return;
		}

		UWidget* Added = nullptr;
		UTextBlock* GameText = nullptr;
		{
			// The designer's add runs while the game makes a widget of its own in the same open transaction.
			FScopedTransaction Transaction(INVTEXT("TemplateAddInPIETransaction"));
			GameText = GameHost->WidgetTree->ConstructWidget<UTextBlock>(UTextBlock::StaticClass(), TEXT("GameText"));
			Added = OpTest::AddNamed(Blueprint, UTextBlock::StaticClass(), TEXT("Added"), TemplateRoot);
			if (!TestNotNull(TEXT("the designer add succeeds"), Added))
			{
				return;
			}
			TestTrue(TEXT("the blueprint tree widget is recorded"), GUndo && GUndo->ContainsObject(Added));
			TestTrue(TEXT("its slot is recorded"), GUndo && Added->Slot && GUndo->ContainsObject(Added->Slot));
			TestFalse(TEXT("the game world widget is not recorded"), GUndo && GUndo->ContainsObject(GameText));
		}
		TestEqual(TEXT("the template root holds the added widget"), TemplateRoot->GetChildIndex(Added), 0);

		TestTrue(TEXT("undo"), GEditor->UndoTransaction());
		TestEqual(TEXT("undo removes the added widget"), TemplateRoot->GetChildrenCount(), 0);
		TestFalse(TEXT("undo of the creation leaves the added widget invalid"), IsValid(Added));
		TestTrue(TEXT("the game world widget is untouched by the undo"), IsValid(GameText));

		TestTrue(TEXT("redo"), GEditor->RedoTransaction());
		TestTrue(TEXT("redo restores the added widget"), IsValid(Added) && TemplateRoot->GetChildIndex(Added) == 0);
	});

	for (const bool bLiveEditInPIE : { false, true })
	{
		It(FString::Printf(TEXT("carries an undone and a redone class default edit to the game world instances that inherit it with %s %s"),
			TEXT("UMG.Editor.LiveEditInPIE"), bLiveEditInPIE ? TEXT("on") : TEXT("off")), [this, bLiveEditInPIE]()
		{
			IConsoleVariable* LiveEditInPIE = IConsoleManager::Get().FindConsoleVariable(TEXT("UMG.Editor.LiveEditInPIE"));
			const bool bSavedLiveEditInPIE = LiveEditInPIE && LiveEditInPIE->GetBool();
			if (LiveEditInPIE)
			{
				LiveEditInPIE->Set(bLiveEditInPIE, ECVF_SetByConsole);
			}
			ON_SCOPE_EXIT
			{
				if (LiveEditInPIE)
				{
					LiveEditInPIE->Set(bSavedLiveEditInPIE, ECVF_SetByConsole);
				}
			};

			UWidgetBlueprint* Blueprint = OpTest::CreateBlueprint(TEXT("ClassDefaultUndoInPIE"), UCanvasPanel::StaticClass());
			FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::SkipSave);
			UUserWidget* DefaultObject = Blueprint->GeneratedClass->GetDefaultObject<UUserWidget>();
			UUserWidget* Inheriting = CreateWidget<UUserWidget>(World, Blueprint->GeneratedClass.Get());
			UUserWidget* Overriding = CreateWidget<UUserWidget>(World, Blueprint->GeneratedClass.Get());
			if (!TestNotNull(TEXT("inheriting game world instance"), Inheriting)
				|| !TestNotNull(TEXT("overriding game world instance"), Overriding))
			{
				return;
			}

			// A top-level user widget's taken widget is its SObjectWidget, which draws ColorAndOpacity.
			const TSharedRef<SObjectWidget> InheritingHost = StaticCastSharedRef<SObjectWidget>(Inheriting->TakeWidget());
			const FLinearColor BaseColor = DefaultObject->GetColorAndOpacity();
			const FLinearColor EditedColor(1.0f, 0.0f, 0.0f, 1.0f);
			const FLinearColor OverrideColor(0.0f, 0.0f, 1.0f, 1.0f);
			Overriding->SetColorAndOpacity(OverrideColor);

			const FProperty* ColorProperty = FindFProperty<FProperty>(UUserWidget::StaticClass(), TEXT("ColorAndOpacity"));
			{
				FScopedTransaction Transaction(INVTEXT("ClassDefaultUndoInPIE"));
				PropertyAccessUtil::SetPropertyValue_Object(ColorProperty, DefaultObject, ColorProperty, &EditedColor, INDEX_NONE,
					PropertyAccessUtil::EditorReadOnlyFlags, EPropertyAccessChangeNotifyMode::Default);
			}
			TestEqual(TEXT("the edit reaches the inheriting instance"), Inheriting->GetColorAndOpacity(), EditedColor);
			const int32 TransactionIndex = GEditor->Trans->GetQueueLength() - 1;

			GEditor->UndoTransaction();
			TestEqual(TEXT("undo restores the class default"), DefaultObject->GetColorAndOpacity(), BaseColor);
			TestEqual(TEXT("undo reverts the inheriting instance"), Inheriting->GetColorAndOpacity(), BaseColor);
			TestEqual(TEXT("undo synchronizes the inheriting instance's Slate widget"), InheritingHost->GetColorAndOpacity(), BaseColor);
			TestEqual(TEXT("undo keeps the override"), Overriding->GetColorAndOpacity(), OverrideColor);

			GEditor->RedoTransaction();
			TestEqual(TEXT("redo reapplies the class default"), DefaultObject->GetColorAndOpacity(), EditedColor);
			TestEqual(TEXT("redo reapplies the inheriting instance"), Inheriting->GetColorAndOpacity(), EditedColor);
			TestEqual(TEXT("redo synchronizes the inheriting instance's Slate widget"), InheritingHost->GetColorAndOpacity(), EditedColor);
			TestEqual(TEXT("redo keeps the override"), Overriding->GetColorAndOpacity(), OverrideColor);

			const FTransaction* Transaction = GEditor->Trans->GetTransaction(TransactionIndex);
			TestTrue(TEXT("the transaction holds the class default object"), Transaction && Transaction->ContainsObject(DefaultObject));
			TestFalse(TEXT("the transaction holds no game world instance"),
				Transaction && (Transaction->ContainsObject(Inheriting) || Transaction->ContainsObject(Overriding)));
		});
	}
}

#endif // WITH_DEV_AUTOMATION_TESTS
