// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "AnimGraphNode_RL5.h"
#include "RL5AnimBlueprintBuilder.h"
#include "RL5AnimNodeFixture.h"
#include "RL5AuthoredRig.h"

#include "CoreMinimal.h"
#include "Animation/AnimBlueprint.h"
#include "Animation/AnimCurveTypes.h"
#include "Animation/AnimNode_LinkedInputPose.h"
#include "Animation/Skeleton.h"
#include "BoneContainer.h"
#include "Containers/ArrayView.h"
#include "Kismet2/CompilerResultsLog.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Logging/TokenizedMessage.h"
#include "Misc/AutomationTest.h"
#include "Misc/CoreDelegates.h"
#include "UObject/SoftObjectPath.h"
#include "UObject/SoftObjectPtr.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimGraphNodeEvaluatesInACompiledAnimBlueprint,
	"RigLogic5.RL5.AnimGraphNode.EvaluatesInACompiledAnimBlueprint",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5AnimGraphNodeEvaluatesInACompiledAnimBlueprint::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	FAnimNodeFixture Fixture;
	if (!Fixture.BuildMesh(*this, true))
	{
		return false;
	}
	const TStrongObjectPtr<UAnimBlueprint> Blueprint(UE::RL5Developer::Tests::MakeBlueprint(*this, Fixture.Skeleton.Get(), UAnimGraphNode_RL5::StaticClass()));
	if (!Blueprint.IsValid())
	{
		return false;
	}
	Fixture.BuildComponent(Blueprint->GeneratedClass);

	// The pose and the curves of the graph before the node, as a post process instance receives them.
	FAnimNode_LinkedInputPose* Input = Fixture.AnimInstance->GetLinkedInputPoseNode();
	TestNotNull(TEXT("the compiled anim blueprint has its input pose"), Input);
	if (Input == nullptr)
	{
		return false;
	}
	const auto Tick = [&Fixture, Input](TConstArrayView<float> Curves)
	{
		const FBoneContainer& RequiredBones = Fixture.AnimInstance->GetRequiredBonesOnAnyThread();
		Input->CachedInputPose.ResetToRefPose(RequiredBones);
		Input->CachedInputCurve.InitFrom(RequiredBones);
		for (int32 Control = 0; Control < Curves.Num(); ++Control)
		{
			Input->CachedInputCurve.Set(FAuthoredRig::ControlCurves()[Control], Curves[Control]);
		}
		Input->bIsCachedInputPoseInitialized = true;
		Fixture.Tick();
	};

	FAnimNodeFixture::FExpected Expected;
	const float Zero[FAuthoredRig::NumControls] = {0.0f, 0.0f};
	Tick(TConstArrayView<float>());
	if (!Fixture.Expect(*this, Zero, Expected))
	{
		return false;
	}
	Fixture.TestIsExpected(*this, TEXT("no input curve"), Expected);
	const TArray<FTransform> Rest = Fixture.BoneSpace;

	// The graph's curves drive the rig; a curve past its range is read clamped.
	const float Curves[FAuthoredRig::NumControls] = {2.0f, 0.25f};
	const float Values[FAuthoredRig::NumControls] = {1.0f, 0.25f};
	Tick(Curves);
	if (!Fixture.Expect(*this, Values, Expected))
	{
		return false;
	}
	Fixture.TestIsExpected(*this, TEXT("curves from the graph"), Expected);
	TestFalse(TEXT("the graph's curves move the jaw"), Fixture.BoneSpace[1].Equals(Rest[1], 1.0e-3));
	TestTrue(TEXT("literal: the jaw's translation"), Fixture.BoneSpace[1].GetTranslation() == FVector(0.0, 1.5, 2.0));
	const UE::Anim::FCurveElement* Curve = Fixture.FindCurve(FAuthoredRig::MorphTargetCurves()[1]);
	TestTrue(TEXT("literal: the second morph target curve"), Curve != nullptr && Curve->Value == 0.25f);
	return true;
}

// A compile reads no mesh: on a blueprint previewing on a mesh that carries no DNA3 asset it warns of none, and on a
// skeleton naming a preview mesh no package in memory holds it asks no load of it and leaves it unloaded.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimGraphNodeACompileReadsNoMesh,
	"RigLogic5.RL5.AnimGraphNode.ACompileReadsNoMesh",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5AnimGraphNodeACompileReadsNoMesh::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	FAnimNodeFixture Fixture;
	if (!Fixture.BuildMesh(*this, false))
	{
		return false;
	}
	const TStrongObjectPtr<UAnimBlueprint> Blueprint(UE::RL5Developer::Tests::MakeBlueprint(*this, Fixture.Skeleton.Get(), UAnimGraphNode_RL5::StaticClass()));
	if (!Blueprint.IsValid())
	{
		return false;
	}
	// The warnings of one compile that speak of a mesh carrying no DNA3 asset, or name the fixture's mesh; the compile
	// is held to no error, which would count no warning.
	const FString MeshName = Fixture.Mesh->GetName();
	const auto NumMeshWarnings = [this, &Blueprint, &MeshName]()
	{
		FCompilerResultsLog Results;
		Results.bSilentMode = true;
		FKismetEditorUtilities::CompileBlueprint(Blueprint.Get(), EBlueprintCompileOptions::None, &Results);
		TestEqual(TEXT("the compile reports no error"), Results.NumErrors, 0);
		int32 Num = 0;
		for (const TSharedRef<FTokenizedMessage>& Message : Results.Messages)
		{
			const FString Text = Message->ToText().ToString();
			Num += Message->GetSeverity() == EMessageSeverity::Warning && (Text.Contains(TEXT("on it the node passes the pose through")) || Text.Contains(MeshName)) ? 1 : 0;
		}
		return Num;
	};

	Blueprint->SetPreviewMesh(Fixture.Mesh.Get(), false);
	TestEqual(TEXT("a preview mesh carrying no DNA3 asset is not warned of"), NumMeshWarnings(), 0);
	Blueprint->SetPreviewMesh(nullptr, false);

	const FSoftObjectProperty* Property = FindFProperty<FSoftObjectProperty>(USkeleton::StaticClass(), TEXT("PreviewSkeletalMesh"));
	if (!TestNotNull(TEXT("the skeleton holds its preview mesh in PreviewSkeletalMesh"), Property))
	{
		return false;
	}
	const FSoftObjectPath Unloaded(TEXT("/Engine/RL5AnimGraphNodeTest/UnloadedPreviewMesh.UnloadedPreviewMesh"));
	Property->SetPropertyValue_InContainer(Fixture.Skeleton.Get(), FSoftObjectPtr(Unloaded));
	const FString PackageName = Unloaded.GetLongPackageName();
	int32 NumLoads = 0;
	const FDelegateHandle Handle = FCoreDelegates::OnSyncLoadPackage.AddLambda([&NumLoads, &PackageName] AUTORTFM_ENABLE (const FString& Loaded) { NumLoads += Loaded == PackageName ? 1 : 0; });
	const int32 NumUnloadedWarnings = NumMeshWarnings();
	FCoreDelegates::OnSyncLoadPackage.Remove(Handle);
	TestEqual(TEXT("the compile asks no load of the skeleton's preview mesh"), NumLoads, 0);
	TestNull(TEXT("the skeleton's preview mesh stays unloaded"), Property->GetPropertyValue_InContainer(Fixture.Skeleton.Get()).Get());
	TestEqual(TEXT("nor is it warned of"), NumUnloadedWarnings, 0);
	return true;
}

#endif
