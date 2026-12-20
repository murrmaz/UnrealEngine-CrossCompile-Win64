// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Containers/Ticker.h"
#include "Editor.h"
#include "Editor/Transactor.h"
#include "Misc/ScopeExit.h"
#include "NiagaraEmitter.h"
#include "NiagaraSystem.h"
#include "NiagaraSystemFactoryNew.h"
#include "NiagaraToolset_System.h"
#include "RenderingThread.h"
#include "Templates/UnrealTemplate.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

namespace UE::NiagaraToolsets::Private
{
	extern bool GForceRenderingBringUpForTest;
	void ResolveAppliedStackIssueFix(UNiagaraToolset_AsyncApplyStackIssueFixResult& Result, FNiagaraExt_ApplyStackIssueFixResult&& ApplyResult, UNiagaraSystem* PostFixSystem, const FString& PostFixWaitError);
}

namespace NiagaraToolsetSystemTestsPrivate
{
	const FName EmitterName("Fountain");

	// A system holding one instance of the Fountain template, whose particle update ends in Solve Forces and Velocity.
	UNiagaraSystem* MakeFountainSystem()
	{
		UNiagaraSystem* System = NewObject<UNiagaraSystem>(GetTransientPackage(), NAME_None, RF_Transactional);
		UNiagaraSystemFactoryNew::InitializeSystem(System, true);
		UNiagaraEmitter* Fountain = LoadObject<UNiagaraEmitter>(nullptr, TEXT("/Niagara/DefaultAssets/Templates/Emitters/Fountain.Fountain"));
		UNiagaraToolset_System::AddEmitter(System, Fountain, EmitterName);
		return System;
	}

	FNiagaraExt_ScriptStackTopology GetParticleUpdate(UNiagaraSystem* System)
	{
		return UNiagaraToolset_System::GetEmitterTopology(FNiagaraExt_StackItemReference(System, EmitterName)).ParticleUpdateScript;
	}

	// Calls Then on the game thread once Result has completed.
	void WhenComplete(UAsyncFunctionResult* Result, TFunction<void()>&& Then)
	{
		TStrongObjectPtr<UAsyncFunctionResult> StrongResult(Result);
		FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([StrongResult, Then = MoveTemp(Then)](float) -> bool
		{
			if (!StrongResult->bIsComplete)
			{
				return true;
			}
			Then();
			return false;
		}));
	}
}

BEGIN_DEFINE_SPEC(FNiagaraToolsetSystemSpec, "Niagara.Toolsets.System", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	// Kept across the latent test's async steps.
	TStrongObjectPtr<UNiagaraSystem> FixSystem;
	int32 ModulesWithoutSolver = 0;
END_DEFINE_SPEC(FNiagaraToolsetSystemSpec)

void FNiagaraToolsetSystemSpec::Define()
{
	It("An applied fix whose post-fix issues could not be collected completes with a value, not an error", [this]()
	{
		UNiagaraToolset_AsyncApplyStackIssueFixResult* Result = NewObject<UNiagaraToolset_AsyncApplyStackIssueFixResult>();
		FNiagaraExt_ApplyStackIssueFixResult Applied;
		Applied.bApplied = true;
		Applied.AppliedFixDescription = TEXT("Add the missing module");
		UE::NiagaraToolsets::Private::ResolveAppliedStackIssueFix(*Result, MoveTemp(Applied), nullptr, TEXT("Timed out waiting for the compile"));
		TestTrue(TEXT("The result is complete"), Result->bIsComplete);
		TestTrue(TEXT("The result carries no error"), Result->Error.IsEmpty());
		TestTrue(TEXT("The result reports the fix as applied"), Result->Value.ApplyResult.bApplied);
		TestEqual(TEXT("The fix description is kept"), Result->Value.ApplyResult.AppliedFixDescription, FString(TEXT("Add the missing module")));
		TestEqual(TEXT("The post-fix failure is reported in its own field"), Result->Value.PostFixIssuesError, FString(TEXT("Timed out waiting for the compile")));
	});

	LatentIt("ApplyStackIssueFix applies a fix for a removed module, reports the post-fix issues, and undoes", FTimespan::FromSeconds(300), [this](const FDoneDelegate& Done)
	{
		using namespace NiagaraToolsetSystemTestsPrivate;
		FixSystem.Reset(MakeFountainSystem());
		const FNiagaraExt_ScriptStackTopology Before = GetParticleUpdate(FixSystem.Get());
		const FNiagaraExt_ModuleTopology* Solver = Before.Modules.FindByPredicate([](const FNiagaraExt_ModuleTopology& Module) { return Module.ModuleScript && Module.ModuleScript->GetName() == TEXT("SolveForcesAndVelocity"); });
		if (!TestNotNull(TEXT("The template's particle update has the solver"), Solver))
		{
			Done.Execute();
			return;
		}
		UNiagaraToolset_System::RemoveModule(FNiagaraExt_StackItemReference(FixSystem.Get(), EmitterName, Before.ScriptName, Solver->ModuleName));
		ModulesWithoutSolver = GetParticleUpdate(FixSystem.Get()).Modules.Num();
		TestEqual(TEXT("The solver is removed"), ModulesWithoutSolver, Before.Modules.Num() - 1);

		UNiagaraToolset_AsyncStackIssues* IssuesResult = UNiagaraToolset_System::GetStackIssues(FixSystem.Get());
		WhenComplete(IssuesResult, [this, IssuesResult, Done]()
		{
			const FNiagaraExt_StackIssue* Issue = nullptr;
			const FNiagaraExt_StackIssueFix* Fix = nullptr;
			for (const FNiagaraExt_StackIssue& Candidate : IssuesResult->Value.Issues)
			{
				Fix = Candidate.Fixes.FindByPredicate([](const FNiagaraExt_StackIssueFix& CandidateFix) { return CandidateFix.Style == ENiagaraExt_StackIssueFixStyle::Fix; });
				if (Fix != nullptr)
				{
					Issue = &Candidate;
					break;
				}
			}
			TestTrue(TEXT("GetStackIssues succeeds"), IssuesResult->Error.IsEmpty());
			if (!TestNotNull(TEXT("A module missing its solver reports an issue"), Issue) || !TestNotNull(TEXT("The issue has a fix"), Fix))
			{
				Done.Execute();
				return;
			}

			const FString FixedIssueId = Issue->IssueId;
			UNiagaraToolset_AsyncApplyStackIssueFixResult* FixResult = UNiagaraToolset_System::ApplyStackIssueFix(FixSystem.Get(), Issue->IssueId, Fix->FixId);
			WhenComplete(FixResult, [this, FixResult, FixedIssueId, Done]()
			{
				using namespace NiagaraToolsetSystemTestsPrivate;
				TestTrue(TEXT("ApplyStackIssueFix completes without an error"), FixResult->Error.IsEmpty());
				TestTrue(TEXT("The fix is applied"), FixResult->Value.ApplyResult.bApplied);
				TestTrue(TEXT("The post-fix issues are collected"), FixResult->Value.PostFixIssuesError.IsEmpty());
				TestFalse(TEXT("The fixed issue is gone from the post-fix issues"), FixResult->Value.PostFixIssues.Issues.ContainsByPredicate([&FixedIssueId](const FNiagaraExt_StackIssue& PostFixIssue) { return PostFixIssue.IssueId == FixedIssueId; }));
				TestTrue(TEXT("The fix added a module"), GetParticleUpdate(FixSystem.Get()).Modules.Num() > ModulesWithoutSolver);

				UEditorEngine* Editor = GEditor;
				if (TestNotNull(TEXT("The editor is available"), Editor) && TestNotNull(TEXT("The editor has an undo buffer"), Editor->Trans.Get())
					&& TestEqual(TEXT("The last transaction is the fix, so undo cannot take an unrelated edit"), Editor->Trans->GetUndoContext().Title.ToString(), FString(TEXT("Apply Niagara stack issue fix"))))
				{
					Editor->UndoTransaction();
					TestEqual(TEXT("Undo removes what the fix added"), GetParticleUpdate(FixSystem.Get()).Modules.Num(), ModulesWithoutSolver);
				}
				FixSystem.Reset();
				Done.Execute();
			});
		});
	});

	It("On-demand rendering bring-up failures and re-entrancy complete with error", [this]()
	{
		// In a cold Fuel boot this probe would start rendering bring-up; skip when a host callback is already bound.
		if (FCoreRenderDelegates::TryEnsureRendering() != FCoreRenderDelegates::ERenderingBringUpResult::NotSupported)
		{
			return;
		}
		ON_SCOPE_EXIT
		{
			FCoreRenderDelegates::SetRequestRenderingBringUp(FCoreRenderDelegates::FRequestRenderingBringUp());
		};
		TGuardValue<bool> ForceBringUp(UE::NiagaraToolsets::Private::GForceRenderingBringUpForTest, true);

		TStrongObjectPtr<UNiagaraSystem> System(NewObject<UNiagaraSystem>(GetTransientPackage()));

		FCoreRenderDelegates::SetRequestRenderingBringUp(
			FCoreRenderDelegates::FRequestRenderingBringUp::CreateLambda([](FString* OutError) -> bool
			{
				if (OutError != nullptr)
				{
					*OutError = TEXT("test host failure");
				}
				return false;
			}));

		UNiagaraToolset_AsyncSystemCompileState* CompileStateResult = UNiagaraToolset_System::GetSystemCompileState(System.Get());
		if (TestNotNull(TEXT("GetSystemCompileState returns a result"), CompileStateResult))
		{
			TestTrue(TEXT("GetSystemCompileState completes synchronously on failure"), CompileStateResult->bIsComplete);
			TestTrue(TEXT("GetSystemCompileState reports host failure"), CompileStateResult->Error.Contains(TEXT("test host failure")));
		}

		UNiagaraToolset_AsyncStackIssues* StackIssuesResult = UNiagaraToolset_System::GetStackIssues(System.Get());
		if (TestNotNull(TEXT("GetStackIssues returns a result"), StackIssuesResult))
		{
			TestTrue(TEXT("GetStackIssues completes synchronously on failure"), StackIssuesResult->bIsComplete);
			TestTrue(TEXT("GetStackIssues reports host failure"), StackIssuesResult->Error.Contains(TEXT("test host failure")));
		}

		bool bNestedComplete = false;
		FString NestedError;
		FCoreRenderDelegates::SetRequestRenderingBringUp(
			FCoreRenderDelegates::FRequestRenderingBringUp::CreateLambda([&System, &bNestedComplete, &NestedError](FString* OutError) -> bool
			{
				if (UNiagaraToolset_AsyncSystemCompileState* NestedResult = UNiagaraToolset_System::GetSystemCompileState(System.Get()))
				{
					bNestedComplete = NestedResult->bIsComplete;
					NestedError = NestedResult->Error;
				}
				if (OutError != nullptr)
				{
					*OutError = TEXT("outer bring-up aborted");
				}
				return false;
			}));

		UNiagaraToolset_AsyncSystemCompileState* OuterResult = UNiagaraToolset_System::GetSystemCompileState(System.Get());
		if (TestNotNull(TEXT("Outer GetSystemCompileState returns a result"), OuterResult))
		{
			TestTrue(TEXT("Outer GetSystemCompileState completes synchronously on failure"), OuterResult->bIsComplete);
			TestTrue(TEXT("Outer GetSystemCompileState reports outer failure"), OuterResult->Error.Contains(TEXT("outer bring-up aborted")));
		}
		TestTrue(TEXT("Re-entrant GetSystemCompileState completes synchronously"), bNestedComplete);
		TestTrue(TEXT("Re-entrant GetSystemCompileState reports bring-up still in progress"), NestedError.Contains(TEXT("still in progress")));
	});
}

#endif // WITH_DEV_AUTOMATION_TESTS
