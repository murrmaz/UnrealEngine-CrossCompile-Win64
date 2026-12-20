// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "NiagaraStackViewModelTests.h"
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "AssetOperations/NiagaraSystemAssetOperations.h"
#include "Editor.h"
#include "Editor/TransBuffer.h"
#include "Internationalization/Text.h"
#include "Misc/ScopeExit.h"
#include "NiagaraEditorTestUtilities.h"
#include "NiagaraEmitter.h"
#include "NiagaraEmitterHandle.h"
#include "NiagaraExternalSystemEditorUtilities.h"
#include "NiagaraGraph.h"
#include "NiagaraNodeAssignment.h"
#include "NiagaraNodeFunctionCall.h"
#include "NiagaraNodeOutput.h"
#include "NiagaraScriptSource.h"
#include "NiagaraSystem.h"
#include "UObject/StrongObjectPtr.h"
#include "ViewModels/NiagaraEmitterHandleViewModel.h"
#include "ViewModels/NiagaraEmitterViewModel.h"
#include "ViewModels/NiagaraSystemViewModel.h"
#include "ViewModels/Stack/NiagaraStackFunctionInput.h"
#include "ViewModels/Stack/NiagaraStackGraphUtilities.h"
#include "ViewModels/Stack/NiagaraStackModuleItem.h"
#include "ViewModels/Stack/NiagaraStackScriptItemGroup.h"
#include "ViewModels/Stack/NiagaraStackStatelessEmitterGroup.h"
#include "ViewModels/Stack/NiagaraStackViewModel.h"
#include "ViewModels/Stack/INiagaraStackItemGroupAddUtilities.h"

BEGIN_DEFINE_SPEC(FNiagaraStackViewModelSpec, "Niagara.Editor.StackViewModel", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	TSharedPtr<FNiagaraSystemViewModel> SystemViewModel;
	TStrongObjectPtr<UTransactor> OriginalTransactor;
	TStrongObjectPtr<UTransBuffer> Transactions;
END_DEFINE_SPEC(FNiagaraStackViewModelSpec)

void FNiagaraStackViewModelSpec::Define()
{
	BeforeEach([this]()
	{
		// Graph edits open transactions; a private buffer keeps them out of the editor's undo history.
		OriginalTransactor.Reset(GEditor->Trans.Get());
		Transactions.Reset(CastChecked<UTransBuffer>(GEditor->CreateTrans()));
		GEditor->Trans = Transactions.Get();
		UNiagaraSystem* System = FNiagaraEditorTestUtilities::CreateTestSystemForEmitter(FNiagaraEditorTestUtilities::CreateEmptyTestEmitter());
		FNiagaraSystemViewModelOptions Options;
		Options.bCanAutoCompile = false;
		Options.bCanSimulate = false;
		Options.bCompileForEdit = false;
		SystemViewModel = MakeShared<FNiagaraSystemViewModel>();
		SystemViewModel->Initialize(*System, Options);
	});

	AfterEach([this]()
	{
		if (SystemViewModel.IsValid())
		{
			SystemViewModel->GetSystem().KillAllActiveCompilations();
			SystemViewModel->Cleanup();
		}
		SystemViewModel.Reset();
		GEditor->Trans = OriginalTransactor.Get();
		Transactions.Reset();
		OriginalTransactor.Reset();
	});

	It("Add Parameter Modules", [this]()
	{
		// Parameter (set) modules added to an emitter stack must appear in that stack's group as module items, each exposing an input
		// for the parameter it assigns, or users cannot see or edit them.
		TSharedRef<FNiagaraEmitterHandleViewModel> HandleViewModel = SystemViewModel->GetEmitterHandleViewModels()[0];
		UNiagaraStackViewModel* StackViewModel = HandleViewModel->GetEmitterStackViewModel();
		const FVersionedNiagaraEmitter Emitter = HandleViewModel->GetEmitterViewModel()->GetEmitter();
		const UNiagaraScriptSource* Source = Emitter.GetEmitterData() != nullptr ? Cast<UNiagaraScriptSource>(Emitter.GetEmitterData()->GraphSource) : nullptr;
		UNiagaraNodeOutput* OutputNode = Source != nullptr ? Source->NodeGraph->FindOutputNode(ENiagaraScriptUsage::EmitterSpawnScript) : nullptr;
		if (!TestNotNull(TEXT("The emitter stack view model exists"), StackViewModel) || !TestNotNull(TEXT("The emitter has an Emitter Spawn output node"), OutputNode))
		{
			return;
		}

		for (const TCHAR* ParameterName : { TEXT("Emitter.MyFloat1"), TEXT("Emitter.MyFloat2") })
		{
			FNiagaraStackGraphUtilities::AddParameterModuleToStack({ FNiagaraVariable(FNiagaraTypeDefinition::GetFloatDef(), ParameterName) }, *OutputNode, INDEX_NONE, { TEXT("0.0") });
		}
		StackViewModel->GetRootEntry()->RefreshChildren();

		TArray<UNiagaraStackScriptItemGroup*> Groups;
		StackViewModel->GetRootEntry()->GetUnfilteredChildrenOfType(Groups, true);
		UNiagaraStackScriptItemGroup* const* EmitterSpawnGroup = Groups.FindByPredicate([](const UNiagaraStackScriptItemGroup* Group) { return Group->GetScriptUsage() == ENiagaraScriptUsage::EmitterSpawnScript; });
		if (!TestNotNull(TEXT("The stack has an Emitter Spawn group"), EmitterSpawnGroup))
		{
			return;
		}

		TArray<UNiagaraStackModuleItem*> Modules;
		(*EmitterSpawnGroup)->GetUnfilteredChildrenOfType(Modules);
		auto FindModule = [&Modules](const TCHAR* Name) -> UNiagaraStackModuleItem*
		{
			UNiagaraStackModuleItem* const* Module = Modules.FindByPredicate([Name](const UNiagaraStackModuleItem* Item)
			{
				const UNiagaraNodeAssignment* Assignment = Cast<UNiagaraNodeAssignment>(&Item->GetModuleNode());
				return Assignment != nullptr && Assignment->GetAssignmentTargets().ContainsByPredicate([Name](const FNiagaraVariable& Target) { return Target.GetName() == FName(Name); });
			});
			return Module != nullptr ? *Module : nullptr;
		};
		TestEqual(TEXT("The Emitter Spawn group lists both parameter modules"), Modules.Num(), 2);
		UNiagaraStackModuleItem* MyFloat1Module = FindModule(TEXT("Emitter.MyFloat1"));
		UNiagaraStackModuleItem* MyFloat2Module = FindModule(TEXT("Emitter.MyFloat2"));
		if (!TestNotNull(TEXT("The Emitter Spawn group lists the MyFloat2 parameter module"), MyFloat2Module))
		{
			return;
		}
		if (!TestNotNull(TEXT("The Emitter Spawn group lists the MyFloat1 parameter module"), MyFloat1Module))
		{
			return;
		}

		TArray<UNiagaraStackFunctionInput*> Inputs;
		MyFloat1Module->GetUnfilteredChildrenOfType(Inputs, true);
		const bool bHasInput = Inputs.ContainsByPredicate([](const UNiagaraStackFunctionInput* Input) { return Input->GetInputParameterHandle().GetName().ToString().EndsWith(TEXT("MyFloat1")); });
		TestTrue(TEXT("The MyFloat1 module exposes an input for the MyFloat1 parameter"), bHasInput);
		Inputs.Reset();
		MyFloat2Module->GetUnfilteredChildrenOfType(Inputs, true);
		TestTrue(TEXT("The MyFloat2 module exposes an input for the MyFloat2 parameter"), Inputs.ContainsByPredicate([](const UNiagaraStackFunctionInput* Input) { return Input->GetInputParameterHandle().GetName().ToString().EndsWith(TEXT("MyFloat2")); }));

		INiagaraStackItemGroupAddUtilities* AddUtilities = (*EmitterSpawnGroup)->GetAddUtilities();
		if (!TestNotNull(TEXT("The stack exposes its editor add action utilities"), AddUtilities))
		{
			return;
		}
		TArray<TSharedRef<INiagaraStackItemGroupAddAction>> Actions;
		AddUtilities->GenerateAddActions(Actions);
		const TSharedRef<INiagaraStackItemGroupAddAction>* AddAction = Actions.FindByPredicate([](const TSharedRef<INiagaraStackItemGroupAddAction>& Action) { return FTextInspector::GetSourceStringRef(Action->GetDisplayName()) == TEXT("Set new or existing parameter directly"); });
		if (!TestNotNull(TEXT("The parameter-module add action is available"), AddAction))
		{
			return;
		}
		AddUtilities->ExecuteAddAction(*AddAction, INDEX_NONE);
		Modules.Reset();
		(*EmitterSpawnGroup)->GetUnfilteredChildrenOfType(Modules);
		TestEqual(TEXT("The editor add action updates the group without a forced refresh"), Modules.Num(), 3);
	});

	It("Builds the stack of a stateless emitter whose standard emitter was stripped", [this]()
	{
		// Cooking strips the standard emitter from stateless handles, which used to leave the stack root without its handle view model.
		TStrongObjectPtr<UNiagaraSystem> System(FNiagaraEditorTestUtilities::CreateTestSystemForEmitter(FNiagaraEditorTestUtilities::CreateEmptyTestEmitter()));
		const FGuid StatelessId = UE::Niagara::AssetOperations::AddStatelessEmitter(*System, NAME_None, false, true);
		const FGuid PrunedId = UE::Niagara::AssetOperations::AddStatelessEmitter(*System, NAME_None, false, true);
		FNiagaraEmitterHandle* StatelessHandle = System->GetEmitterHandles().FindByPredicate([StatelessId](const FNiagaraEmitterHandle& Handle) { return Handle.GetId() == StatelessId; });
		FNiagaraEmitterHandle* PrunedHandle = System->GetEmitterHandles().FindByPredicate([PrunedId](const FNiagaraEmitterHandle& Handle) { return Handle.GetId() == PrunedId; });
		if (!TestNotNull(TEXT("The stateless emitter was added"), StatelessHandle) || !TestNotNull(TEXT("The pruned stateless emitter was added"), PrunedHandle))
		{
			return;
		}
		StatelessHandle->SetInstance(FVersionedNiagaraEmitter());
		// Cooking can also prune the stateless emitter of a disabled or platform-excluded handle.
		PrunedHandle->SetInstance(FVersionedNiagaraEmitter());
		PrunedHandle->SetStatelessEmitter(nullptr);

		FNiagaraSystemViewModelOptions Options;
		Options.bCanAutoCompile = false;
		Options.bCanSimulate = false;
		Options.bCompileForEdit = false;
		Options.bIsForDataProcessingOnly = true;
		TSharedRef<FNiagaraSystemViewModel> StrippedViewModel = MakeShared<FNiagaraSystemViewModel>();
		StrippedViewModel->Initialize(*System, Options);
		ON_SCOPE_EXIT
		{
			StrippedViewModel->GetSystem().KillAllActiveCompilations();
			StrippedViewModel->Cleanup();
		};

		TSharedPtr<FNiagaraEmitterHandleViewModel> StatelessViewModel = StrippedViewModel->GetEmitterHandleViewModelById(StatelessId);
		if (!TestTrue(TEXT("The stateless emitter has a handle view model"), StatelessViewModel.IsValid()))
		{
			return;
		}
		TArray<UNiagaraStackStatelessEmitterGroup*> StatelessGroups;
		StatelessViewModel->GetEmitterStackViewModel()->GetRootEntry()->GetUnfilteredChildrenOfType(StatelessGroups);
		TestEqual(TEXT("The stripped stateless emitter shows the stateless stack"), StatelessGroups.Num(), 1);
		TSharedPtr<FNiagaraEmitterHandleViewModel> PrunedViewModel = StrippedViewModel->GetEmitterHandleViewModelById(PrunedId);
		TestTrue(TEXT("The pruned stateless emitter has a handle view model"), PrunedViewModel.IsValid());

		FNiagaraExt_SystemSummary Summary;
		FNiagaraExternalEditContext Context(System.Get());
		UNiagaraExternalEditUtilities::GetSystemSummary(System.Get(), Summary, Context);
		TestEqual(TEXT("The summary reports no errors"), Context.Errors.Num(), 0);
		TestEqual(TEXT("The summary lists every emitter"), Summary.Emitters.Num(), 3);
	});
}

#endif // WITH_DEV_AUTOMATION_TESTS
