// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_TESTS

#include "Animation/Skeleton.h"
#include "Editor.h"
#include "Editor/Transactor.h"
#include "Engine/SkeletalMesh.h"
#include "Framework/Docking/TabManager.h"
#include "IDetailTreeNode.h"
#include "IDetailsView.h"
#include "IPersonaToolkit.h"
#include "Misc/ScopeExit.h"
#include "PropertyHandle.h"
#include "SkeletalMeshEngineData.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "Toolkits/AssetEditorToolkit.h"
#include "UAF/AbstractSkeleton/AbstractSkeletonSetBinding.h"
#include "UAF/AbstractSkeleton/SetBindingEditor.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "Widgets/Docking/SDockTab.h"

namespace UE::UAF::Editor::Tests
{

static TSharedPtr<IPropertyHandle> FindPropertyHandle(const TArray<TSharedRef<IDetailTreeNode>>& InNodes, const FName InPropertyName)
{
	for (const TSharedRef<IDetailTreeNode>& Node : InNodes)
	{
		if (Node->GetNodeType() == EDetailNodeType::Item)
		{
			TSharedPtr<IPropertyHandle> Handle = Node->CreatePropertyHandle();
			if (Handle.IsValid() && Handle->GetProperty() != nullptr && Handle->GetProperty()->GetFName() == InPropertyName)
			{
				return Handle;
			}
		}

		TArray<TSharedRef<IDetailTreeNode>> Children;
		Node->GetChildren(Children);
		if (TSharedPtr<IPropertyHandle> Handle = FindPropertyHandle(Children, InPropertyName))
		{
			return Handle;
		}
	}
	return nullptr;
}

// Setting the skeleton in the Details panel of an open Set Binding editor, then undoing and redoing it, must not crash (UE-393389).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSetBindingEditorUndoSkeletonAssignmentTest, "Animation.UAF.Editor.SetBindingEditor.UndoSkeletonAssignment",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSetBindingEditorUndoSkeletonAssignmentTest::RunTest(const FString& InParameters)
{
	if (!TestNotNull(TEXT("Editor engine"), GEditor) || !TestNotNull(TEXT("Transaction buffer"), GEditor->Trans.Get()))
	{
		return false;
	}

	UAssetEditorSubsystem* AssetEditorSubsystem = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
	if (!TestNotNull(TEXT("Asset editor subsystem"), AssetEditorSubsystem))
	{
		return false;
	}

	USkeletalMesh* SkeletalMesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
	USkeleton* Skeleton = SkeletalMesh != nullptr ? SkeletalMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton() : nullptr;
	if (!TestNotNull(TEXT("Engine skeleton"), Skeleton))
	{
		return false;
	}

	UPackage* TransientPackage = GetTransientPackage();
	const FName SetBindingName = MakeUniqueObjectName(TransientPackage, UAbstractSkeletonSetBinding::StaticClass(), TEXT("TestUndoSkeletonSetBinding"));
	TStrongObjectPtr<UAbstractSkeletonSetBinding> SetBinding(NewObject<UAbstractSkeletonSetBinding>(TransientPackage, SetBindingName, RF_Transactional));
	SetBinding->AddDefaultAttributes();

	ON_SCOPE_EXIT
	{
		AssetEditorSubsystem->CloseAllEditorsForAsset(SetBinding.Get());
	};

	if (!TestTrue(TEXT("Set Binding editor opens"), AssetEditorSubsystem->OpenEditorForAsset(SetBinding.Get())))
	{
		return false;
	}

	auto FindEditor = [AssetEditorSubsystem, &SetBinding]() -> TSharedPtr<FSetBindingEditor>
		{
			IAssetEditorInstance* EditorInstance = AssetEditorSubsystem->FindEditorForAsset(SetBinding.Get(), false);
			if (EditorInstance == nullptr || EditorInstance->GetEditorName() != TEXT("SetBindingEditor"))
			{
				return nullptr;
			}
			return StaticCastSharedRef<FSetBindingEditor>(static_cast<FAssetEditorToolkit*>(EditorInstance)->AsShared());
		};

	// Each skeleton change must replace the editor that was open before the step.
	TWeakPtr<FSetBindingEditor> PreviousEditor;

	// Checks the asset and the one open editor after each step.
	auto TestEditorState = [this, AssetEditorSubsystem, &SetBinding, &FindEditor, &PreviousEditor](const TCHAR* InStep, const USkeleton* InExpectedSkeleton) -> bool
		{
			bool bSuccess = TestTrue(FString::Printf(TEXT("%s: skeleton value"), InStep), SetBinding->GetSkeleton() == InExpectedSkeleton);
			bSuccess &= TestEqual(FString::Printf(TEXT("%s: open Set Binding editors"), InStep), AssetEditorSubsystem->FindEditorsForAsset(SetBinding.Get()).Num(), 1);
			bSuccess &= TestFalse(FString::Printf(TEXT("%s: the previous editor is closed"), InStep), PreviousEditor.IsValid());

			const TSharedPtr<FSetBindingEditor> Editor = FindEditor();
			if (!TestTrue(FString::Printf(TEXT("%s: Set Binding editor is found"), InStep), Editor.IsValid()))
			{
				return false;
			}
			bSuccess &= TestTrue(FString::Printf(TEXT("%s: Persona toolkit skeleton matches the asset"), InStep), Editor->GetPersonaToolkit()->GetSkeleton() == SetBinding->GetSkeleton());
			PreviousEditor = Editor;
			return bSuccess;
		};

	if (!TestEditorState(TEXT("Open"), nullptr))
	{
		return false;
	}

	// Edit the property through the editor's own Details panel, which notifies the asset while its transaction is open.
	const TSharedPtr<SDockTab> DetailsTab = FindEditor()->GetTabManager()->TryInvokeTab(FTabId(TEXT("Details")));
	if (!TestTrue(TEXT("Details tab is open"), DetailsTab.IsValid()) || !TestEqual(TEXT("Details tab content"), DetailsTab->GetContent()->GetType(), FName(TEXT("SDetailsView"))))
	{
		return false;
	}
	const TSharedRef<IDetailsView> DetailsView = StaticCastSharedRef<IDetailsView>(DetailsTab->GetContent());
	const TSharedPtr<IPropertyHandle> SkeletonHandle = FindPropertyHandle(DetailsView->GetRootTreeNodes(), TEXT("Skeleton"));
	if (!TestTrue(TEXT("Skeleton property handle"), SkeletonHandle.IsValid()))
	{
		return false;
	}

	// The reopened editor must not add an undo entry of its own, or one undo would not revert the skeleton.
	const int32 QueueLengthBeforeSet = GEditor->Trans->GetQueueLength();
	TestEqual(TEXT("Skeleton is set through the Details panel"), SkeletonHandle->SetValue(Skeleton), FPropertyAccess::Success);
	TestEqual(TEXT("Setting the skeleton adds one undo entry"), GEditor->Trans->GetQueueLength(), QueueLengthBeforeSet + 1);
	if (!TestEditorState(TEXT("Set"), Skeleton))
	{
		return false;
	}

	if (!TestTrue(TEXT("Undo succeeds"), GEditor->UndoTransaction()) || !TestEditorState(TEXT("Undo"), nullptr))
	{
		return false;
	}

	if (!TestTrue(TEXT("Redo succeeds"), GEditor->RedoTransaction()) || !TestEditorState(TEXT("Redo"), Skeleton))
	{
		return false;
	}

	return true;
}

}

#endif // WITH_TESTS
