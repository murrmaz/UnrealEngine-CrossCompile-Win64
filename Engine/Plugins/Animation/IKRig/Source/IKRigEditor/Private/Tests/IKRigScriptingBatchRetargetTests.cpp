// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS

#include "Misc/AutomationTest.h"

#include "Animation/AnimBlueprint.h"
#include "Animation/AnimSequence.h"
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "SkeletalMeshEngineData.h"
#include "UObject/StrongObjectPtr.h"

#include "RetargetEditor/IKRetargetBatchOperation.h"
#include "RetargetEditor/IKRetargeterController.h"
#include "Retargeter/IKRetargeter.h"
#include "Retargeter/IKRetargetProfile.h"
#include "Retargeter/RetargetOps/CurveRemapOp.h"
#include "Retargeter/RetargetOps/PinBoneOp.h"

#include "IKRigScriptingTestUtils.h"

// These tests cover a batch retarget that holds an animation which can only come out empty: a sequence with no frames, or one with no skeleton.
// The batch refuses the whole set before it duplicates anything and raises a script error that names each one, so every batch here stops
// before it writes an asset, and nothing is written to the project. The fixtures come from IKRigScriptingTestUtils.h, next to this file.
// They also cover a retargeter that could only give back copies in which nothing moves (no IK Rigs, or IK Rigs that do not match the target
// mesh): the scripts and the batch window refuse it before anything is duplicated. The batches that do run write into a folder mounted only
// for the test (see FScopedTestMount).

namespace UE::IKRigEditor::Tests
{
	// a sequence that has a skeleton but no animation data at all, so it has no frames to retarget
	inline UAnimSequence* MakeSequenceWithNoFrames(USkeleton* Skeleton)
	{
		UAnimSequence* Sequence = NewObject<UAnimSequence>(GetTransientPackage(), NAME_None, RF_Transient);
		Sequence->SetSkeleton(Skeleton);
		return Sequence;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FIKRigBatchRetargetRefusesEmptyAnimationsTest, "Animation.IKRig.Scripting.BatchRetarget.RefusesAndNamesAnimationsThatWouldComeOutEmpty", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FIKRigBatchRetargetRefusesEmptyAnimationsTest::RunTest(const FString& Parameters)
{
	using namespace UE::IKRigEditor::Tests;
	ExpectRefusalWarnings(*this);

	// if the batch did duplicate an asset it would land in this mount, never in the project
	FScopedTestMount Mount;

	// a retargeter that can run: a pin bone op is always ready, with or without chains
	FTestRetargeter Fixture;
	if (!TestNotNull(TEXT("Retargeter controller"), Fixture.Controller))
	{
		return false;
	}
	TestEqual(TEXT("A pin bone op was added"), Fixture.Controller->AddRetargetOp(FIKRetargetPinBoneOp::StaticStruct()), 0);

	// the two ways a sequence comes out empty, and a sequence that retargets
	TStrongObjectPtr<UAnimSequence> NoFrames(MakeSequenceWithNoFrames(Fixture.Source.Skeleton.Get()));
	TStrongObjectPtr<UAnimSequence> NoSkeleton(MakeSequenceWithNoFrames(nullptr));
	TStrongObjectPtr<UAnimSequence> Good(MakeSequence(Fixture.Source.Skeleton.Get()));

	FIKRetargetBatchOperationInputs Inputs;
	Inputs.SourceMesh = Fixture.Source.Mesh.Get();
	Inputs.TargetMesh = Fixture.Target.Mesh.Get();
	Inputs.IKRetargetAsset = Fixture.Retargeter.Get();
	Inputs.TargetPath = TEXT("/IKRigScriptingTests");
	Inputs.bIncludeReferencedAssets = false;

	int32 NumResults = -1;
	auto RunBatchOn = [&](const TArray<UObject*>& Assets)
	{
		Inputs.AssetsToRetarget.Reset();
		for (UObject* Asset : Assets)
		{
			Inputs.AssetsToRetarget.Add(FAssetData(Asset));
		}
		return CaptureScriptErrors([&]() { NumResults = UIKRetargetBatchOperation::RunBatchRetarget(Inputs).Num(); });
	};

	// each one on its own is refused, returned as nothing, and named with the reason
	struct FEmptyCase
	{
		UAnimSequence* Sequence;
		const TCHAR* Reason;
	};
	const FEmptyCase Cases[] =
	{
		{ NoFrames.Get(), TEXT("has no frames") },
		{ NoSkeleton.Get(), TEXT("has no skeleton") },
	};
	for (const FEmptyCase& Case : Cases)
	{
		const FString Raised = RunBatchOn({ Case.Sequence });
		const FString Name = Case.Sequence->GetName();
		TestEqual(FString::Printf(TEXT("A batch of only %s returns nothing"), *Name), NumResults, 0);
		TestTrue(FString::Printf(TEXT("A batch of only %s raises a script error that names it"), *Name), Raised.Contains(TEXT("RunBatchRetarget")) && Raised.Contains(Name));
		TestTrue(FString::Printf(TEXT("The script error for %s says why (%s)"), *Name, Case.Reason), Raised.Contains(Case.Reason));
	}

	// a sequence that would retarget does not get the batch through: the whole set is refused before anything is duplicated, and only the
	// empty ones are named
	const FString Raised = RunBatchOn({ Good.Get(), NoFrames.Get(), NoSkeleton.Get() });
	TestEqual(TEXT("A batch with a good sequence and empty ones returns nothing"), NumResults, 0);
	TestTrue(TEXT("A batch with a good sequence and empty ones says nothing was retargeted"), Raised.Contains(TEXT("RunBatchRetarget")) && Raised.Contains(TEXT("Nothing was retargeted")));
	TestTrue(TEXT("The script error names the sequence with no frames"), Raised.Contains(NoFrames->GetName()));
	TestTrue(TEXT("The script error names the sequence with no skeleton"), Raised.Contains(NoSkeleton->GetName()));
	TestFalse(TEXT("The script error does not name the sequence that would retarget"), Raised.Contains(Good->GetName()));

	// the empty ones are named even when no retargeter was given, instead of only being told that nothing was retargeted
	Inputs.IKRetargetAsset = nullptr;
	const FString RaisedWithoutRetargeter = RunBatchOn({ NoFrames.Get() });
	TestEqual(TEXT("A batch of an empty sequence and no retargeter returns nothing"), NumResults, 0);
	TestTrue(TEXT("A batch of an empty sequence and no retargeter names it"), RaisedWithoutRetargeter.Contains(TEXT("RunBatchRetarget")) && RaisedWithoutRetargeter.Contains(NoFrames->GetName()) && RaisedWithoutRetargeter.Contains(TEXT("has no frames")));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FIKRigBatchRetargetEmptyBeforeBlockerTest, "Animation.IKRig.Scripting.BatchRetarget.EmptyAnimationsAreNamedBeforeTheRetargeterIsChecked", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FIKRigBatchRetargetEmptyBeforeBlockerTest::RunTest(const FString& Parameters)
{
	using namespace UE::IKRigEditor::Tests;
	ExpectRefusalWarnings(*this);

	// if the batch did duplicate an asset it would land in this mount, never in the project
	FScopedTestMount Mount;

	// a retargeter that cannot run, since it has no ops
	FTestRetargeter Fixture;
	if (!TestNotNull(TEXT("Retargeter controller"), Fixture.Controller))
	{
		return false;
	}

	// an Animation Blueprint needs no retargeter that can run, and an empty sequence: the sequence is what stops the batch, so the script error
	// names it instead of blaming the retargeter
	TStrongObjectPtr<UAnimBlueprint> Blueprint(MakeAnimBlueprint(Fixture.Source.Skeleton.Get()));
	if (!TestNotNull(TEXT("A compiled Animation Blueprint"), Blueprint.Get()) || !TestNotNull(TEXT("It has a generated class"), Blueprint->GetAnimBlueprintGeneratedClass()))
	{
		return false;
	}
	TStrongObjectPtr<UAnimSequence> NoFrames(MakeSequenceWithNoFrames(Fixture.Source.Skeleton.Get()));

	FIKRetargetBatchOperationInputs Inputs;
	Inputs.AssetsToRetarget.Add(FAssetData(Blueprint.Get()));
	Inputs.AssetsToRetarget.Add(FAssetData(NoFrames.Get()));
	Inputs.SourceMesh = Fixture.Source.Mesh.Get();
	Inputs.TargetMesh = Fixture.Target.Mesh.Get();
	Inputs.IKRetargetAsset = Fixture.Retargeter.Get();
	Inputs.TargetPath = TEXT("/IKRigScriptingTests");

	int32 NumResults = -1;
	const FString Raised = CaptureScriptErrors([&]() { NumResults = UIKRetargetBatchOperation::RunBatchRetarget(Inputs).Num(); });
	TestEqual(TEXT("A batch with an Animation Blueprint and an empty sequence returns nothing"), NumResults, 0);
	TestTrue(TEXT("The script error names the empty sequence"), Raised.Contains(TEXT("RunBatchRetarget")) && Raised.Contains(NoFrames->GetName()) && Raised.Contains(TEXT("has no frames")));
	TestFalse(TEXT("The script error does not blame the retargeter"), Raised.Contains(TEXT("cannot retarget anything")));

	return true;
}

namespace UE::IKRigEditor::Tests::BatchBlocker
{
	// the reason the batch gives for a retargeter none of whose ops can change the copies with these meshes
	static const TCHAR* const CannotRunReason = TEXT("none of its enabled ops can run with these meshes");
	// the reason it gives when the only enabled ops that can run would leave the copies as they are
	static const TCHAR* const ChangesNothingReason = TEXT("would leave the animations as they are");

	// The refusals, the warnings the batch logs, and the one animation compression logs for a copy of a sequence made in memory, registered as
	// expected so the tests also pass where log warnings are errors. The patterns also apply to the text of a failed assertion, so do not quote
	// a raised message in one.
	inline void ExpectBlockerWarnings(FAutomationTestBase& Test)
	{
		ExpectRefusalWarnings(Test);
		static const TCHAR* const Warnings[] =
		{
			TEXT("RunBatchRetargetWithResults: "), TEXT("EnsureDependenciesAreLoaded: [ConditionalPostLoad Dependency]"),
			// a batch that runs logs this for each test sequence, which has no float curves
			TEXT("No animation curves found for retargeting in Anim Sequence: "),
		};
		for (const TCHAR* Warning : Warnings)
		{
			Test.AddExpectedMessagePlain(Warning, ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, -1);
		}
	}

	// A batch that runs makes the target mesh the retarget source of each copy, which the engine refuses (with an ensure) for a transient mesh,
	// and the test meshes are transient. Clears the flag on the mesh for the scope.
	struct FScopedRunnableTargetMesh
	{
		TObjectPtr<USkeletalMesh> Mesh;
		explicit FScopedRunnableTargetMesh(USkeletalMesh* InMesh) : Mesh(InMesh) { if (Mesh) { Mesh->ClearFlags(RF_Transient); } }
		~FScopedRunnableTargetMesh() { if (Mesh) { Mesh->SetFlags(RF_Transient); } }
		UE_NONCOPYABLE(FScopedRunnableTargetMesh);
	};

	// A mesh on a skeleton that has no bone of FTestCharacter's (bone names match without case, so none differs from one only in case):
	// Base > Hips > (Back > Skull, Haunch > Hoof)
	struct FOtherSkeletonMesh
	{
		TStrongObjectPtr<USkeleton> Skeleton;
		TStrongObjectPtr<USkeletalMesh> Mesh;

		FOtherSkeletonMesh()
		{
			Skeleton.Reset(NewObject<USkeleton>(GetTransientPackage(), NAME_None, RF_Transient));
			Mesh.Reset(NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient));
			{
				FReferenceSkeletonModifier Modifier(Mesh->GetRefSkeleton(), Skeleton.Get());
				Modifier.Add(FMeshBoneInfo(TEXT("Base"), TEXT("Base"), INDEX_NONE), FTransform::Identity);
				Modifier.Add(FMeshBoneInfo(TEXT("Hips"), TEXT("Hips"), 0), FTransform(FVector(0.0, 0.0, 80.0)));
				Modifier.Add(FMeshBoneInfo(TEXT("Back"), TEXT("Back"), 1), FTransform(FVector(30.0, 0.0, 10.0)));
				Modifier.Add(FMeshBoneInfo(TEXT("Skull"), TEXT("Skull"), 2), FTransform(FVector(40.0, 0.0, 20.0)));
				Modifier.Add(FMeshBoneInfo(TEXT("Haunch"), TEXT("Haunch"), 1), FTransform(FVector(-10.0, 10.0, -5.0)));
				Modifier.Add(FMeshBoneInfo(TEXT("Hoof"), TEXT("Hoof"), 4), FTransform(FVector(0.0, 0.0, -75.0)));
			}
			Mesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Skeleton.Get());
			Skeleton->MergeAllBonesToBoneTree(Mesh.Get(), false);
		}
	};

	// A retargeter with the default op stack and no IK Rigs, between two test characters whose IK Rigs it does not use
	struct FNoIKRigsRetargeter
	{
		FTestCharacter Source;
		FTestCharacter Target;
		TStrongObjectPtr<UIKRetargeter> Retargeter;
		UIKRetargeterController* Controller = nullptr;

		FNoIKRigsRetargeter()
		{
			Retargeter.Reset(NewObject<UIKRetargeter>(GetTransientPackage(), NAME_None, RF_Transient));
			Controller = UIKRetargeterController::GetController(Retargeter.Get());
			if (Controller)
			{
				Controller->AddDefaultOps();
			}
		}
	};

	// a batch of one sequence into the test mount, with a prefix that names its copy
	inline FIKRetargetBatchOperationInputs MakeBlockerInputs(UIKRetargeter* InRetargeter, USkeletalMesh* InSourceMesh, USkeletalMesh* InTargetMesh, UAnimSequence* InSequence, const TCHAR* InPrefix)
	{
		FIKRetargetBatchOperationInputs Inputs;
		Inputs.AssetsToRetarget.Add(FAssetData(InSequence));
		Inputs.SourceMesh = InSourceMesh;
		Inputs.TargetMesh = InTargetMesh;
		Inputs.IKRetargetAsset = InRetargeter;
		Inputs.TargetPath = TEXT("/IKRigScriptingTests");
		Inputs.Prefix = InPrefix;
		Inputs.bIncludeReferencedAssets = false;
		return Inputs;
	}

	// the batch window's context for the same batch (it calls RunRetarget, without the script functions' checks)
	inline FIKRetargetBatchOperationContext MakeBlockerContext(const FIKRetargetBatchOperationInputs& InInputs, UAnimSequence* InSequence)
	{
		FIKRetargetBatchOperationContext Context;
		Context.AssetsToRetarget.Add(InSequence);
		Context.SourceMesh = InInputs.SourceMesh.Get();
		Context.TargetMesh = InInputs.TargetMesh.Get();
		Context.IKRetargetAsset = InInputs.IKRetargetAsset.Get();
		Context.NameRule.Prefix = InInputs.Prefix;
		Context.NameRule.FolderPath = InInputs.TargetPath;
		Context.bIncludeReferencedAssets = false;
		return Context;
	}

	// the batch's copy of a sequence in the test mount, where MakeBlockerInputs puts it (another loaded sequence with the same name is not it)
	inline UAnimSequence* FindCopy(const FString& InCopyName)
	{
		return FindObject<UAnimSequence>(nullptr, *FString::Printf(TEXT("/IKRigScriptingTests/%s.%s"), *InCopyName, *InCopyName));
	}

	// lets a copy made by a batch and its package go away with the test, clean, so the editor never offers to save them
	inline void ReleaseCopy(UObject* InCopy)
	{
		if (!InCopy)
		{
			return;
		}
		UPackage* Package = InCopy->GetPackage();
		FAssetRegistryModule::AssetDeleted(InCopy);
		InCopy->ClearFlags(RF_Standalone | RF_Public);
		InCopy->MarkAsGarbage();
		if (Package)
		{
			Package->SetDirtyFlag(false);
			Package->MarkAsGarbage();
		}
	}

	// Collects the batch's "Batch retarget aborted" warnings while it is in scope, to tell that the window's batch told the user why it refused
	struct FScopedAbortWarnings : public FOutputDevice
	{
		FScopedAbortWarnings() { GLog->AddOutputDevice(this); }
		virtual ~FScopedAbortWarnings() override { GLog->RemoveOutputDevice(this); }
		virtual void Serialize(const TCHAR* V, ELogVerbosity::Type Verbosity, const FName& Category) override
		{
			// a warning the test expects reaches the log at a lower verbosity, so the verbosity is not looked at
			if (FCString::Strstr(V, TEXT("Batch retarget aborted")))
			{
				FScopeLock Lock(&CapturedLock);
				Captured += V;
				Captured += TEXT("\n");
			}
		}
		virtual bool CanBeUsedOnAnyThread() const override { return true; }
		FString GetCaptured()
		{
			GLog->Flush();
			FScopeLock Lock(&CapturedLock);
			return Captured;
		}
	private:
		FCriticalSection CapturedLock;
		FString Captured;
	public:
		UE_NONCOPYABLE(FScopedAbortWarnings);
	};

	// The enabled state of each op, to tell that a refusal changed nothing on the retargeter
	inline TArray<bool> GetOpsEnabled(const UIKRetargeterController& InController)
	{
		TArray<bool> Enabled;
		for (int32 OpIndex = 0; OpIndex < InController.GetNumRetargetOps(); ++OpIndex)
		{
			const FIKRetargetOpBase* Op = InController.GetRetargetOpByIndex(OpIndex);
			Enabled.Add(Op && Op->IsEnabled());
		}
		return Enabled;
	}

	// Runs the batch with both script functions and checks that each refuses it as a retargeter that cannot retarget, before anything is
	// duplicated, and leaves the retargeter as it was
	inline void TestScriptsRefuse(FAutomationTestBase& Test, const TCHAR* InCase, const FIKRetargetBatchOperationInputs& InInputs, const UIKRetargeterController& InController, const FString& InCopyName,
		const TCHAR* InReason = CannotRunReason)
	{
		const UIKRetargeter* Retargeter = InInputs.IKRetargetAsset.Get();
		if (!Test.TestNotNull(*FString::Printf(TEXT("%s: the retargeter"), InCase), Retargeter) || !Retargeter)
		{
			return;
		}
		const int32 VersionBefore = Retargeter->GetVersion();
		const TArray<bool> OpsEnabledBefore = GetOpsEnabled(InController);

		TArray<FAssetData> NewAssets;
		FString Raised = CaptureScriptErrors([&]() { NewAssets = UIKRetargetBatchOperation::RunBatchRetarget(InInputs); });
		Test.TestTrue(*FString::Printf(TEXT("%s: RunBatchRetarget raises a script error that names it and gives the reason"), InCase),
			Raised.Contains(TEXT("RunBatchRetarget: ")) && Raised.Contains(TEXT("cannot retarget anything")) && Raised.Contains(InReason));
		Test.TestEqual(*FString::Printf(TEXT("%s: RunBatchRetarget returns nothing"), InCase), NewAssets.Num(), 0);

		TArray<FIKRetargetBatchAssetResult> Results;
		Raised = CaptureScriptErrors([&]() { Results = UIKRetargetBatchOperation::RunBatchRetargetWithResults(InInputs); });
		Test.TestTrue(*FString::Printf(TEXT("%s: RunBatchRetargetWithResults raises a script error that names it and gives the reason"), InCase),
			Raised.Contains(TEXT("RunBatchRetargetWithResults: ")) && Raised.Contains(TEXT("cannot retarget anything")) && Raised.Contains(InReason));
		Test.TestEqual(*FString::Printf(TEXT("%s: RunBatchRetargetWithResults returns no results"), InCase), Results.Num(), 0);

		Test.TestNull(*FString::Printf(TEXT("%s: no copy of the sequence is made"), InCase), FindCopy(InCopyName));
		Test.TestEqual(*FString::Printf(TEXT("%s: the retargeter is not touched"), InCase), Retargeter->GetVersion(), VersionBefore);
		Test.TestTrue(*FString::Printf(TEXT("%s: the retargeter's ops are as they were"), InCase), GetOpsEnabled(InController) == OpsEnabledBefore);
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FIKRigBatchRetargetRefusesWithNoIKRigsTest, "Animation.IKRig.Scripting.BatchRetarget.RefusesWithNoIKRigs", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter, TEXT("[Retargeting]"))

bool FIKRigBatchRetargetRefusesWithNoIKRigsTest::RunTest(const FString& Parameters)
{
	using namespace UE::IKRigEditor::Tests;
	using namespace UE::IKRigEditor::Tests::BatchBlocker;
	ExpectBlockerWarnings(*this);

	// if the batch did duplicate the sequence it would land in this mount, never in the project
	FScopedTestMount Mount;

	// the default op stack, with no IK Rigs: of its ops, only Remap Curves is ready, and it copies every curve, as the copy already has them
	FNoIKRigsRetargeter Fixture;
	UIKRetargeterController* Controller = Fixture.Controller;
	if (!TestNotNull(TEXT("Retargeter controller"), Controller) || !Controller)
	{
		return false;
	}
	TestTrue(TEXT("The default op stack is added"), Controller->GetNumRetargetOps() > 0);
	TestNull(TEXT("The retargeter has no source IK Rig"), Controller->GetIKRig(ERetargetSourceOrTarget::Source));
	TestNull(TEXT("The retargeter has no target IK Rig"), Controller->GetIKRig(ERetargetSourceOrTarget::Target));
	const FScopedRunnableTargetMesh RunnableTarget(Fixture.Target.Mesh.Get());

	TStrongObjectPtr<UAnimSequence> Sequence(MakeSequence(Fixture.Source.Skeleton.Get()));
	const TCHAR* const Prefix = TEXT("IKRigNoIKRigs_");
	const FIKRetargetBatchOperationInputs Inputs = MakeBlockerInputs(Fixture.Retargeter.Get(), Fixture.Source.Mesh.Get(), Fixture.Target.Mesh.Get(), Sequence.Get(), Prefix);
	TestScriptsRefuse(*this, TEXT("Default ops with no IK Rigs"), Inputs, *Controller, Prefix + Sequence->GetName(), ChangesNothingReason);

	// Remap Curves runs, so the reason names it instead of saying no op can run, and says what would make the retargeter retarget
	FString CurveOpName;
	for (int32 OpIndex = 0; OpIndex < Controller->GetNumRetargetOps(); ++OpIndex)
	{
		const FIKRetargetOpBase* Op = Controller->GetRetargetOpByIndex(OpIndex);
		if (Op && Op->GetType() == FIKRetargetCurveRemapOp::StaticStruct())
		{
			CurveOpName = Controller->GetOpName(OpIndex).ToString();
		}
	}
	TestFalse(TEXT("The default op stack has a Remap Curves op"), CurveOpName.IsEmpty());
	const FString Raised = CaptureScriptErrors([&]() { UIKRetargetBatchOperation::RunBatchRetarget(Inputs); });
	TestTrue(TEXT("The reason names the Remap Curves op"), !CurveOpName.IsEmpty() && Raised.Contains(CurveOpName));
	TestTrue(TEXT("The reason says what would make the retargeter retarget"), Raised.Contains(TEXT("IK Rigs that match the meshes")) && Raised.Contains(TEXT("curves to remap")));
	TestFalse(TEXT("The reason does not say no op can run"), Raised.Contains(CannotRunReason));

	// the same retargeter onto the source mesh itself
	const FIKRetargetBatchOperationInputs SameMeshInputs = MakeBlockerInputs(Fixture.Retargeter.Get(), Fixture.Source.Mesh.Get(), Fixture.Source.Mesh.Get(), Sequence.Get(), Prefix);
	const FScopedRunnableTargetMesh RunnableSource(Fixture.Source.Mesh.Get());
	TestScriptsRefuse(*this, TEXT("Default ops with no IK Rigs, onto the source mesh"), SameMeshInputs, *Controller, Prefix + Sequence->GetName(), ChangesNothingReason);

	// An op entry with no op (its type was removed) is left to the batch rather than crash the check. The batch holds only a skeleton, so it
	// stops before it duplicates anything whatever the answer.
	if (FArrayProperty* OpsProperty = CastField<FArrayProperty>(UIKRetargeter::StaticClass()->FindPropertyByName(TEXT("RetargetOps"))))
	{
		TArray<FInstancedStruct>* Ops = OpsProperty->ContainerPtrToValuePtr<TArray<FInstancedStruct>>(Fixture.Retargeter.Get());
		Ops->AddDefaulted();
		FIKRetargetBatchOperationInputs SkeletonOnly = Inputs;
		SkeletonOnly.AssetsToRetarget.Reset();
		SkeletonOnly.AssetsToRetarget.Add(FAssetData(Fixture.Source.Skeleton.Get()));
		const FString EmptyEntryRaised = CaptureScriptErrors([&]() { UIKRetargetBatchOperation::RunBatchRetarget(SkeletonOnly); });
		TestFalse(TEXT("A retargeter with an empty op entry is left to the batch"), EmptyEntryRaised.Contains(TEXT("cannot retarget anything")));
		Ops->RemoveAt(Ops->Num() - 1);
	}
	else
	{
		AddError(TEXT("The retargeter has no op stack property"));
	}

	TestTrue(TEXT("The source sequence keeps its skeleton"), Sequence->GetSkeleton() == Fixture.Source.Skeleton.Get());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FIKRigBatchRetargetRefusesMismatchedIKRigsTest, "Animation.IKRig.Scripting.BatchRetarget.RefusesMismatchedIKRigs", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter, TEXT("[Retargeting]"))

bool FIKRigBatchRetargetRefusesMismatchedIKRigsTest::RunTest(const FString& Parameters)
{
	using namespace UE::IKRigEditor::Tests;
	using namespace UE::IKRigEditor::Tests::BatchBlocker;
	ExpectBlockerWarnings(*this);

	// if the batch did duplicate the sequence it would land in this mount, never in the project
	FScopedTestMount Mount;

	// IK Rigs with chains and the default op stack, mapped, but a target mesh on another skeleton, which has none of the IK Rigs' bones. The
	// Run IK Rig op is ready there, since its IK Rig has no solver that needs a bone, but it has no solver to run either
	FAlignableRetargeter Fixture;
	UIKRetargeterController* Controller = Fixture.Controller;
	if (!TestNotNull(TEXT("Retargeter controller"), Controller) || !Controller)
	{
		return false;
	}
	const FOtherSkeletonMesh Other;
	USkeletalMesh* OtherMesh = Other.Mesh.Get();
	if (!TestNotNull(TEXT("A mesh on another skeleton"), OtherMesh) || !OtherMesh)
	{
		return false;
	}
	const UIKRigDefinition* TargetIKRig = Controller->GetIKRig(ERetargetSourceOrTarget::Target);
	if (!TestNotNull(TEXT("The target IK Rig"), TargetIKRig) || !TargetIKRig)
	{
		return false;
	}
	for (const FName& BoneName : TargetIKRig->GetSkeleton().BoneNames)
	{
		TestEqual(*FString::Printf(TEXT("The other mesh has no %s bone"), *BoneName.ToString()), OtherMesh->GetRefSkeleton().FindBoneIndex(BoneName), static_cast<int32>(INDEX_NONE));
	}
	const FScopedRunnableTargetMesh RunnableTarget(OtherMesh);

	TStrongObjectPtr<UAnimSequence> Sequence(MakeSequence(Fixture.Source.Skeleton.Get()));
	const TCHAR* const Prefix = TEXT("IKRigMismatched_");
	const FIKRetargetBatchOperationInputs Inputs = MakeBlockerInputs(Fixture.Retargeter.Get(), Fixture.Source.Mesh.Get(), OtherMesh, Sequence.Get(), Prefix);
	TestScriptsRefuse(*this, TEXT("IK Rigs that do not match the target mesh"), Inputs, *Controller, Prefix + Sequence->GetName(), ChangesNothingReason);

	TestTrue(TEXT("The source sequence keeps its skeleton"), Sequence->GetSkeleton() == Fixture.Source.Skeleton.Get());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FIKRigBatchRetargetWindowRefusesTest, "Animation.IKRig.Scripting.BatchRetarget.WindowRefusesWhatScriptsRefuse", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter, TEXT("[Retargeting]"))

bool FIKRigBatchRetargetWindowRefusesTest::RunTest(const FString& Parameters)
{
	using namespace UE::IKRigEditor::Tests;
	using namespace UE::IKRigEditor::Tests::BatchBlocker;
	ExpectBlockerWarnings(*this);

	// if the batch did duplicate the sequence it would land in this mount, never in the project
	FScopedTestMount Mount;

	// the Retarget Animations window runs the batch with RunRetarget, which must refuse what the script functions refuse, before it duplicates
	// anything: every op disabled, no IK Rigs, and IK Rigs that do not match the target mesh
	FAlignableRetargeter AllOpsDisabled;
	FNoIKRigsRetargeter NoIKRigs;
	FAlignableRetargeter Mismatched;
	const FOtherSkeletonMesh Other;
	if (!TestNotNull(TEXT("Retargeter controller with every op disabled"), AllOpsDisabled.Controller) || !AllOpsDisabled.Controller
		|| !TestNotNull(TEXT("Retargeter controller with no IK Rigs"), NoIKRigs.Controller) || !NoIKRigs.Controller
		|| !TestNotNull(TEXT("Retargeter controller with mismatched IK Rigs"), Mismatched.Controller) || !Mismatched.Controller)
	{
		return false;
	}
	for (int32 OpIndex = 0; OpIndex < AllOpsDisabled.Controller->GetNumRetargetOps(); ++OpIndex)
	{
		AllOpsDisabled.Controller->SetRetargetOpEnabled(OpIndex, false);
	}

	struct FWindowCase
	{
		const TCHAR* Name;
		UIKRetargeter* Retargeter;
		const UIKRetargeterController* Controller;
		USkeletalMesh* SourceMesh;
		USkeletalMesh* TargetMesh;
		USkeleton* SourceSkeleton;
		const TCHAR* Prefix;
	};
	const FWindowCase Cases[] =
	{
		{ TEXT("Every op disabled"), AllOpsDisabled.Retargeter.Get(), AllOpsDisabled.Controller, AllOpsDisabled.Source.Mesh.Get(), AllOpsDisabled.Target.Mesh.Get(), AllOpsDisabled.Source.Skeleton.Get(), TEXT("IKRigWindowDisabled_") },
		{ TEXT("Default ops with no IK Rigs"), NoIKRigs.Retargeter.Get(), NoIKRigs.Controller, NoIKRigs.Source.Mesh.Get(), NoIKRigs.Target.Mesh.Get(), NoIKRigs.Source.Skeleton.Get(), TEXT("IKRigWindowNoIKRigs_") },
		{ TEXT("IK Rigs that do not match the target mesh"), Mismatched.Retargeter.Get(), Mismatched.Controller, Mismatched.Source.Mesh.Get(), Other.Mesh.Get(), Mismatched.Source.Skeleton.Get(), TEXT("IKRigWindowMismatched_") },
	};
	for (const FWindowCase& Case : Cases)
	{
		if (!TestNotNull(*FString::Printf(TEXT("%s: the retargeter"), Case.Name), Case.Retargeter) || !Case.Retargeter || !Case.Controller)
		{
			continue;
		}
		const FScopedRunnableTargetMesh RunnableTarget(Case.TargetMesh);
		TStrongObjectPtr<UAnimSequence> Sequence(MakeSequence(Case.SourceSkeleton));
		const FString CopyName = Case.Prefix + Sequence->GetName();
		const FIKRetargetBatchOperationInputs Inputs = MakeBlockerInputs(Case.Retargeter, Case.SourceMesh, Case.TargetMesh, Sequence.Get(), Case.Prefix);
		FIKRetargetBatchOperationContext Context = MakeBlockerContext(Inputs, Sequence.Get());
		const int32 VersionBefore = Case.Retargeter->GetVersion();
		const TArray<bool> OpsEnabledBefore = GetOpsEnabled(*Case.Controller);

		const TStrongObjectPtr<UIKRetargetBatchOperation> BatchOperation(NewObject<UIKRetargetBatchOperation>());
		FString AbortWarnings;
		{
			FScopedAbortWarnings Capture;
			BatchOperation->RunRetarget(Context);
			AbortWarnings = Capture.GetCaptured();
		}

		TestTrue(*FString::Printf(TEXT("%s: the window's batch logs why it refused"), Case.Name), AbortWarnings.Contains(TEXT("cannot retarget anything")));
		TestNull(*FString::Printf(TEXT("%s: the window's batch makes no copy of the sequence"), Case.Name), FindCopy(CopyName));
		TestEqual(*FString::Printf(TEXT("%s: the window's batch does not touch the retargeter"), Case.Name), Case.Retargeter->GetVersion(), VersionBefore);
		TestTrue(*FString::Printf(TEXT("%s: the window's batch leaves the retargeter's ops as they were"), Case.Name), GetOpsEnabled(*Case.Controller) == OpsEnabledBefore);

		// the script functions refuse the same retargeter
		TArray<FAssetData> NewAssets;
		const FString Raised = CaptureScriptErrors([&]() { NewAssets = UIKRetargetBatchOperation::RunBatchRetarget(Inputs); });
		TestTrue(*FString::Printf(TEXT("%s: RunBatchRetarget refuses it too"), Case.Name), Raised.Contains(TEXT("RunBatchRetarget: ")) && Raised.Contains(TEXT("cannot retarget anything")));
		TestEqual(*FString::Printf(TEXT("%s: RunBatchRetarget returns nothing"), Case.Name), NewAssets.Num(), 0);
		TestNull(*FString::Printf(TEXT("%s: still no copy of the sequence"), Case.Name), FindCopy(CopyName));
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FIKRigBatchRetargetValidSetupTest, "Animation.IKRig.Scripting.BatchRetarget.ValidSetupStillRetargets", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter, TEXT("[Retargeting]"))

bool FIKRigBatchRetargetValidSetupTest::RunTest(const FString& Parameters)
{
	using namespace UE::IKRigEditor::Tests;
	using namespace UE::IKRigEditor::Tests::BatchBlocker;
	ExpectBlockerWarnings(*this);

	// the copies land in this mount, never in the project, and are released before it goes away
	FScopedTestMount Mount;
	TArray<FString> CopyNames;
	ON_SCOPE_EXIT
	{
		for (const FString& CopyName : CopyNames)
		{
			ReleaseCopy(FindCopy(CopyName));
		}
	};

	// IK Rigs with chains that match the meshes, and the default op stack: the script functions and the window's batch all retarget
	{
		FAlignableRetargeter Fixture;
		if (!TestNotNull(TEXT("Retargeter controller"), Fixture.Controller) || !Fixture.Controller)
		{
			return false;
		}
		const FScopedRunnableTargetMesh RunnableTarget(Fixture.Target.Mesh.Get());
		TStrongObjectPtr<UAnimSequence> Sequence(MakeSequence(Fixture.Source.Skeleton.Get()));
		for (const TCHAR* Prefix : { TEXT("IKRigValid_"), TEXT("IKRigValidResults_"), TEXT("IKRigValidWindow_") })
		{
			CopyNames.Add(Prefix + Sequence->GetName());
		}

		const FIKRetargetBatchOperationInputs Inputs = MakeBlockerInputs(Fixture.Retargeter.Get(), Fixture.Source.Mesh.Get(), Fixture.Target.Mesh.Get(), Sequence.Get(), TEXT("IKRigValid_"));
		TArray<FAssetData> NewAssets;
		FString Raised = CaptureScriptErrors([&]() { NewAssets = UIKRetargetBatchOperation::RunBatchRetarget(Inputs); });
		TestRaisedNothing(*this, TEXT("RunBatchRetarget with matching IK Rigs raises nothing"), Raised);
		TestFalse(TEXT("RunBatchRetarget with matching IK Rigs does not say the retargeter cannot retarget"), Raised.Contains(TEXT("cannot retarget anything")));
		if (TestEqual(TEXT("RunBatchRetarget with matching IK Rigs creates one copy"), NewAssets.Num(), 1))
		{
			const UAnimSequence* Copy = Cast<UAnimSequence>(NewAssets[0].GetAsset());
			if (TestNotNull(TEXT("The copy loads"), Copy) && Copy)
			{
				TestTrue(TEXT("The copy is on the target skeleton"), Copy->GetSkeleton() == Fixture.Target.Skeleton.Get());
			}
		}

		const FIKRetargetBatchOperationInputs ResultsInputs = MakeBlockerInputs(Fixture.Retargeter.Get(), Fixture.Source.Mesh.Get(), Fixture.Target.Mesh.Get(), Sequence.Get(), TEXT("IKRigValidResults_"));
		TArray<FIKRetargetBatchAssetResult> Results;
		Raised = CaptureScriptErrors([&]() { Results = UIKRetargetBatchOperation::RunBatchRetargetWithResults(ResultsInputs); });
		TestRaisedNothing(*this, TEXT("RunBatchRetargetWithResults with matching IK Rigs raises nothing"), Raised);
		if (TestEqual(TEXT("RunBatchRetargetWithResults with matching IK Rigs has one result"), Results.Num(), 1))
		{
			TestEqual(TEXT("RunBatchRetargetWithResults with matching IK Rigs retargets the sequence"), Results[0].Status, EIKRetargetBatchAssetStatus::Retargeted);
		}

		const FIKRetargetBatchOperationInputs WindowInputs = MakeBlockerInputs(Fixture.Retargeter.Get(), Fixture.Source.Mesh.Get(), Fixture.Target.Mesh.Get(), Sequence.Get(), TEXT("IKRigValidWindow_"));
		FIKRetargetBatchOperationContext Context = MakeBlockerContext(WindowInputs, Sequence.Get());
		const TStrongObjectPtr<UIKRetargetBatchOperation> BatchOperation(NewObject<UIKRetargetBatchOperation>());
		BatchOperation->RunRetarget(Context);
		TestNotNull(TEXT("The window's batch with matching IK Rigs makes a copy"), FindCopy(FString(TEXT("IKRigValidWindow_")) + Sequence->GetName()));
	}

	// an op that needs no IK Rig and changes the copies still gets a batch with no IK Rigs through: Remap Curves with a curve to remap
	{
		FNoIKRigsRetargeter Fixture;
		UIKRetargeterController* Controller = Fixture.Controller;
		if (!TestNotNull(TEXT("Retargeter controller with no IK Rigs"), Controller) || !Controller)
		{
			return false;
		}
		int32 CurveRemapIndex = INDEX_NONE;
		for (int32 OpIndex = 0; OpIndex < Controller->GetNumRetargetOps(); ++OpIndex)
		{
			const FInstancedStruct* OpStruct = Controller->GetRetargetOpStructAtIndex(OpIndex);
			const bool bIsCurveRemap = OpStruct && OpStruct->GetScriptStruct() == FIKRetargetCurveRemapOp::StaticStruct();
			Controller->SetRetargetOpEnabled(OpIndex, bIsCurveRemap);
			CurveRemapIndex = bIsCurveRemap ? OpIndex : CurveRemapIndex;
		}
		FInstancedStruct* CurveRemapStruct = Controller->GetRetargetOpStructAtIndex(CurveRemapIndex);
		FIKRetargetCurveRemapOp* CurveRemap = CurveRemapStruct ? CurveRemapStruct->GetMutablePtr<FIKRetargetCurveRemapOp>() : nullptr;
		if (!TestNotNull(TEXT("The default op stack has a Remap Curves op"), CurveRemap) || !CurveRemap)
		{
			return false;
		}
		FCurveRemapPair& Pair = CurveRemap->Settings.CurvesToRemap.AddDefaulted_GetRef();
		Pair.SourceCurve = TEXT("SourceCurve");
		Pair.TargetCurve = TEXT("TargetCurve");

		const FScopedRunnableTargetMesh RunnableTarget(Fixture.Target.Mesh.Get());
		TStrongObjectPtr<UAnimSequence> Sequence(MakeSequence(Fixture.Source.Skeleton.Get()));
		CopyNames.Add(TEXT("IKRigCurvesOnly_") + Sequence->GetName());
		const FIKRetargetBatchOperationInputs Inputs = MakeBlockerInputs(Fixture.Retargeter.Get(), Fixture.Source.Mesh.Get(), Fixture.Target.Mesh.Get(), Sequence.Get(), TEXT("IKRigCurvesOnly_"));
		TArray<FAssetData> NewAssets;
		const FString Raised = CaptureScriptErrors([&]() { NewAssets = UIKRetargetBatchOperation::RunBatchRetarget(Inputs); });
		TestRaisedNothing(*this, TEXT("RunBatchRetarget with only a Remap Curves op that remaps a curve raises nothing"), Raised);
		TestEqual(TEXT("RunBatchRetarget with only a Remap Curves op that remaps a curve creates one copy"), NewAssets.Num(), 1);
	}

	// every op disabled in the asset, but the asset's current profile enables them: the batch runs the ops with the profile, so neither the
	// script functions nor the window's batch refuse it
	{
		FAlignableRetargeter Fixture;
		UIKRetargeterController* Controller = Fixture.Controller;
		FMapProperty* ProfilesProperty = CastField<FMapProperty>(UIKRetargeter::StaticClass()->FindPropertyByName(TEXT("Profiles")));
		FNameProperty* CurrentProfileProperty = CastField<FNameProperty>(UIKRetargeter::StaticClass()->FindPropertyByName(TEXT("CurrentProfile")));
		if (!TestNotNull(TEXT("Retargeter controller for the profile case"), Controller) || !Controller
			|| !TestNotNull(TEXT("The retargeter has a profiles property"), ProfilesProperty) || !ProfilesProperty
			|| !TestNotNull(TEXT("The retargeter has a current profile property"), CurrentProfileProperty) || !CurrentProfileProperty)
		{
			return false;
		}

		FRetargetProfile EnablingProfile;
		for (int32 OpIndex = 0; OpIndex < Controller->GetNumRetargetOps(); ++OpIndex)
		{
			const FIKRetargetOpBase* Op = Controller->GetRetargetOpByIndex(OpIndex);
			if (Op && Op->GetSettingsType() && Op->GetSettingsConst())
			{
				FRetargetOpProfile& OpProfile = EnablingProfile.RetargetOpProfiles.Emplace_GetRef(Op->GetName(), Op->GetSettingsType(), Op->GetSettingsConst());
				if (FIKRetargetOpSettingsBase* ProfiledSettings = OpProfile.SettingsToApply.GetMutablePtr<FIKRetargetOpSettingsBase>())
				{
					ProfiledSettings->bEnabled = true;
				}
			}
			Controller->SetRetargetOpEnabled(OpIndex, false);
		}
		ProfilesProperty->ContainerPtrToValuePtr<TMap<FName, FRetargetProfile>>(Fixture.Retargeter.Get())->Add(TEXT("EnablesEveryOp"), EnablingProfile);
		CurrentProfileProperty->SetPropertyValue_InContainer(Fixture.Retargeter.Get(), FName(TEXT("EnablesEveryOp")));
		TestTrue(TEXT("Every op is disabled in the asset"), !GetOpsEnabled(*Controller).Contains(true));

		const FScopedRunnableTargetMesh RunnableTarget(Fixture.Target.Mesh.Get());
		TStrongObjectPtr<UAnimSequence> Sequence(MakeSequence(Fixture.Source.Skeleton.Get()));
		CopyNames.Add(TEXT("IKRigProfile_") + Sequence->GetName());
		CopyNames.Add(TEXT("IKRigProfileWindow_") + Sequence->GetName());
		const FIKRetargetBatchOperationInputs Inputs = MakeBlockerInputs(Fixture.Retargeter.Get(), Fixture.Source.Mesh.Get(), Fixture.Target.Mesh.Get(), Sequence.Get(), TEXT("IKRigProfile_"));
		TArray<FAssetData> NewAssets;
		const FString Raised = CaptureScriptErrors([&]() { NewAssets = UIKRetargetBatchOperation::RunBatchRetarget(Inputs); });
		TestRaisedNothing(*this, TEXT("RunBatchRetarget with ops the current profile enables raises nothing"), Raised);
		TestEqual(TEXT("RunBatchRetarget with ops the current profile enables creates one copy"), NewAssets.Num(), 1);

		const FIKRetargetBatchOperationInputs WindowInputs = MakeBlockerInputs(Fixture.Retargeter.Get(), Fixture.Source.Mesh.Get(), Fixture.Target.Mesh.Get(), Sequence.Get(), TEXT("IKRigProfileWindow_"));
		FIKRetargetBatchOperationContext Context = MakeBlockerContext(WindowInputs, Sequence.Get());
		const TStrongObjectPtr<UIKRetargetBatchOperation> BatchOperation(NewObject<UIKRetargetBatchOperation>());
		BatchOperation->RunRetarget(Context);
		TestNotNull(TEXT("The window's batch with ops the current profile enables makes a copy"), FindCopy(FString(TEXT("IKRigProfileWindow_")) + Sequence->GetName()));
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
