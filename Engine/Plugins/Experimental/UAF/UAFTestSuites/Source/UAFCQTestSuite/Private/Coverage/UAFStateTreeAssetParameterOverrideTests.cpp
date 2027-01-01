// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Tests of an Asset Parameter Override above a UAF State Tree node.
// State trees are authored in C++ and run through a transient System (Asset Parameter Override -> State Tree -> Run Anim Node).
// A Parameter value is observable as a curve on the output pose.
// A Modify Curve node bound to the Parameter writes the curve, so each asset instance reports the value it reads.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "UAFCoverageCommon.h"
#include "UAFStateTreeChooserHarness.h"

#include "CQTest.h"

#include "AnimNextRigVMAssetEditorData.h"
#include "AnimNextStateTree.h"
#include "AnimNextStateTreeFactory.h"
#include "AnimNextTest.h"
#include "AnimNode/UAFConditions/UAFFloatCompareCondition.h"
#include "AnimNode/UAFStateTreeNode.h"
#include "Animation/AnimSequence.h"
#include "BindableValue/UAFBindableTypes.h"
#include "BindableValue/UAFPropertyBinding.h"
#include "Engine/SkeletalMesh.h"
#include "Factories/Factory.h"
#include "ObjectTools.h"
#include "Param/ParamType.h"
#include "SkeletalMeshEngineData.h"
#include "StateTree.h"
#include "StateTreeEditorData.h"
#include "StateTreeState.h"
#include "StructUtils/InstancedStruct.h"
#include "StructUtils/PropertyBag.h"
#include "Tasks/UAFAnimationTask.h"
#include "Tasks/UAFStateTreeSetVariableTask.h"
#include "UAF/AnimNodeCore/UAFAnimNodeDescEx.h"
#include "UAF/AnimNodeCore/UAFAnimTree.h"
#include "UAF/AnimNodes/UAFAnimTreeNode.h"
#include "UAF/AnimNodes/UAFAssetParameterOverrideNode.h"
#include "UAF/AnimNodes/UAFModifyCurveNode.h"
#include "UAFTestBlueprintLibrary.h"
#include "UAFTestsUtilities.h"
#include "UObject/UObjectGlobals.h"
#include "Variables/AnimNextSharedVariables.h"
#include "Variables/AnimNextVariableReference.h"
#include "Variables/UAFVariableScope.h"

namespace UE::UAF::Coverage::StateTreeAssetParameterOverride
{
	using namespace UE::UAF::Coverage::StateTreeChooserHarness;

	// The State Tree and the Anim Tree each declare a Parameter of this name.
	inline FName SpeedName()
	{
		static const FName Name(TEXT("Speed"));
		return Name;
	}

	// The curve that reports the Speed the state tree's instance reads.
	inline FName StateTreeSpeedCurve()
	{
		static const FName Name(TEXT("CovStateTreeSpeed"));
		return Name;
	}

	// The curve that reports the Speed the instance of the Anim Tree played by a state reads.
	inline FName AnimTreeSpeedCurve()
	{
		static const FName Name(TEXT("CovAnimTreeSpeed"));
		return Name;
	}

	// The State Tree's Speed defaults to 1 and the Anim Tree's Speed to 2 (see MakeStateTree and MakeAnimTree).
	// Every value differs, so each check tells which source a curve came from.
	constexpr float AnimTreeSpeedDefault = 2.0f;
	constexpr float OverrideSpeed = 5.0f;

	// The constant of each Modify Curve node.
	// A binding that falls back to it fails the checks.
	constexpr float SentinelSpeed = 0.25f;

	constexpr float Tolerance = 1.e-4f;

	inline FUAFPropertyBinding MakeVariableBinding(const UObject* InOwner, FName InVariable)
	{
		FUAFPropertyBinding Binding;
		Binding.SourceType = EUAFBindingSourceType::Variable;
		Binding.SourceVariable = FAnimNextVariableReference::FromName(InVariable, InOwner);
		return Binding;
	}

	// Overwrite-mode Modify Curve over InInput, writing InCurve from the Speed of InOwner.
	inline TInstancedStruct<UE::UAF::FUAFAnimNodeDesc> MakeSpeedCurveDesc(const UObject* InOwner, FName InCurve,
		const TInstancedStruct<UE::UAF::FUAFAnimNodeDesc>& InInput)
	{
		TInstancedStruct<UE::UAF::FUAFAnimNodeDesc> DescStruct;
		UE::UAF::FUAFModifyCurveNodeDesc& Desc = DescStruct.InitializeAs<UE::UAF::FUAFModifyCurveNodeDesc>();
		Desc.ApplyMode = FBindableEnum(UE::UAF::EUAFModifyCurveApplyMode::Overwrite);
		UE::UAF::FUAFModifyCurveParameters& Parameters = Desc.ModifyCurveParameters.AddDefaulted_GetRef();
		Parameters.CurveName = InCurve;
		Parameters.CurveValue = SentinelSpeed;
		Parameters.CurveValue.SetBinding(MakeVariableBinding(InOwner, SpeedName()));
		Desc.Alpha = 1.0f;
		Desc.Input = InInput;
		return DescStruct;
	}

	// The descs that hold parameter bindings are created through their UScriptStruct.
	// Their modules do not export every virtual function, so a vtable emitted here would not link.
	inline TInstancedStruct<UE::UAF::FUAFAnimNodeDesc> MakeAnimTreeNodeDesc(UE::UAF::UUAFAnimTree* InAnimTree)
	{
		TInstancedStruct<UE::UAF::FUAFAnimNodeDesc> Desc;
		Desc.InitializeAsScriptStruct(UE::UAF::FUAFAnimTreeNodeDesc::StaticStruct());
		Desc.GetMutable<UE::UAF::FUAFAnimTreeNodeDesc>().AnimTree = InAnimTree;
		return Desc;
	}

	inline TInstancedStruct<UE::UAF::FUAFAnimNodeDesc> MakeStateTreeDesc(UAnimNextStateTree* InStateTree)
	{
		TInstancedStruct<UE::UAF::FUAFAnimNodeDesc> Desc;
		Desc.InitializeAsScriptStruct(UE::UAF::StateTree::FUAFStateTreeNodeDesc::StaticStruct());
		Desc.GetMutable<UE::UAF::StateTree::FUAFStateTreeNodeDesc>().SetStateTree(InStateTree);
		return Desc;
	}

	// An Asset Parameter Override of InSignature's Parameters over InInput, setting Speed to InSpeed.
	// The parameters are refreshed from the Signature as the editor does, so a compile keeps them.
	// Returns an empty struct if the Signature has no Speed Parameter.
	inline TInstancedStruct<UE::UAF::FUAFAnimNodeDesc> MakeOverrideDesc(UAnimNextStateTree* InSignature, float InSpeed,
		const TInstancedStruct<UE::UAF::FUAFAnimNodeDesc>& InInput)
	{
		TInstancedStruct<UE::UAF::FUAFAnimNodeDesc> DescStruct;
		DescStruct.InitializeAsScriptStruct(UE::UAF::FUAFAssetParameterOverrideNodeDesc::StaticStruct());
		UE::UAF::FUAFAssetParameterOverrideNodeDesc& Override = DescStruct.GetMutable<UE::UAF::FUAFAssetParameterOverrideNodeDesc>();
		Override.Signature = InSignature;
		Override.RefreshParameterBindings();
		TValueOrError<FBindableFloat*, EPropertyBagResult> Speed = Override.Parameters.Bindings.GetValueStruct<FBindableFloat>(SpeedName());
		if (!Speed.HasValue())
		{
			return TInstancedStruct<UE::UAF::FUAFAnimNodeDesc>();
		}
		Speed.GetValue()->SetConstantValue(InSpeed);
		Override.Input = InInput;
		return DescStruct;
	}

	// A factory-created UAF State Tree with its editor data and root state.
	struct FOverrideStateTree
	{
		UAnimNextStateTree* Asset = nullptr;
		UStateTreeEditorData* EditorData = nullptr;
		UStateTreeState* Root = nullptr;

		bool IsValid() const { return Asset && EditorData && Root; }
	};

	inline FOverrideStateTree CreateStateTree(UUAFSharedVariables* InSV, const TCHAR* InName)
	{
		FOverrideStateTree Result;
		Result.Asset = Cast<UAnimNextStateTree>(UAFTestsUtilities::CreateFactoryObject(
			NewObject<UAnimNextStateTreeFactory>(GetTransientPackage()), UAnimNextStateTree::StaticClass(), InName));
		if (Result.Asset == nullptr || Result.Asset->StateTree == nullptr)
		{
			return Result;
		}
		if (InSV != nullptr && UAFTestsUtilities::AddSharedVariables(Result.Asset, InSV) == nullptr)
		{
			return Result;
		}
		Result.EditorData = Cast<UStateTreeEditorData>(Result.Asset->StateTree->EditorData);
		if (Result.EditorData && Result.EditorData->SubTrees.Num() > 0)
		{
			Result.Root = Result.EditorData->SubTrees[0];
		}
		return Result;
	}

	// Recompiles the UAF State Tree asset (RigVM and inner State Tree), and returns whether the inner tree is ready to run.
	inline bool CompileStateTree(const FOverrideStateTree& InTree)
	{
		UUAFRigVMAssetLibrary::RecompileVM(InTree.Asset);
		return InTree.Asset->StateTree && InTree.Asset->StateTree->IsReadyToRun();
	}

	// Nodes are created through their UScriptStruct, so MinimalAPI node types never need their vtables linked here.
	inline FStateTreeEditorNode& AddEditorNode(TArray<FStateTreeEditorNode>& InNodes, UObject* InOuter, const UScriptStruct* InStruct)
	{
		FStateTreeEditorNode& Node = InNodes.AddDefaulted_GetRef();
		Node.InitializeAs(InOuter, InStruct);
		return Node;
	}

	// UAF Animation task playing InDesc, entered with a cut.
	inline void AddAnimNodeTask(UStateTreeState& InState, const TInstancedStruct<UE::UAF::FUAFAnimNodeDesc>& InDesc)
	{
		FStateTreeEditorNode& Node = AddEditorNode(InState.Tasks, &InState, FUAFAnimationTask::StaticStruct());
		FUAFAnimationTask& Task = Node.Node.GetMutable<FUAFAnimationTask>();
		Task.AnimNode.SetBase(InDesc);
		Task.DefaultTransitionBlend = MakeLinearTransition(0.0f);
	}

	// UAF Set Variable task writing InValue to InSV.InVariable when the state is entered.
	inline void AddSetFloatTask(UStateTreeState& InState, const UUAFSharedVariables* InSV, FName InVariable, float InValue)
	{
		FStateTreeEditorNode& Node = AddEditorNode(InState.Tasks, &InState, FUAFStateTreeSetVariableTask::StaticStruct());
		Node.Node.GetMutable<FUAFStateTreeSetVariableTask>().CallFunctionFrequency = EStateTreeFunctionCallFrequency::OnEnter;
		FUAFStateTreeSetVariableTaskInstanceData& Data = Node.Instance.GetMutable<FUAFStateTreeSetVariableTaskInstanceData>();
		Data.Variable = FAnimNextVariableReference::FromName(InVariable, InSV);
		Data.Value.AddProperty(InVariable, EPropertyBagPropertyType::Float);
		Data.Value.SetValueFloat(InVariable, InValue);
	}

	// UAF Float Compare (Value bound to InSV.InVariable, strictly greater than InCompareValue) appended to InNodes.
	inline void AddFloatGreater(TArray<FStateTreeEditorNode>& InNodes, UStateTreeState& InOuter, const UUAFSharedVariables* InSV,
		FName InVariable, double InCompareValue)
	{
		FStateTreeEditorNode& Node = AddEditorNode(InNodes, &InOuter, UE::UAF::StateTree::FUAFFloatCompareCondition::StaticStruct());
		UE::UAF::StateTree::FUAFFloatCompareCondition& Cond = Node.Node.GetMutable<UE::UAF::StateTree::FUAFFloatCompareCondition>();
		Cond.Value.SetBinding(MakeVariableBinding(InSV, InVariable));
		Cond.Operator = UE::StateTree::EComparisonOperator::Greater;
		Cond.CompareValue.SetConstantValue(InCompareValue);
		Cond.Tolerance = 0.0;
	}

TEST_CLASS(FUAFStateTreeAssetParameterOverrideTests, "Animation.UAF.StateTree.AssetParameterOverride")
{
	TArray<TWeakObjectPtr<UObject>> CreatedAssets;

	AFTER_EACH()
	{
		UE::UAF::Tests::FUtils::CleanupAfterTests();
		// Reverse creation order, so importers go before the Shared Variables they import.
		for (int32 Index = CreatedAssets.Num() - 1; Index >= 0; --Index)
		{
			if (UObject* Object = CreatedAssets[Index].Get())
			{
				ObjectTools::DeleteSingleObject(Object, /*bPerformReferenceCheck*/ false);
			}
		}
		CreatedAssets.Reset();
		UE::UAF::Tests::FUtils::CleanupAfterTests();
	}

	template<typename T>
	T* Track(T* InObject)
	{
		if (InObject)
		{
			CreatedAssets.Add(InObject);
		}
		return InObject;
	}

	// A State Tree with a Speed Parameter, compiled so an override can read its Signature.
	// InSV is imported when set.
	UE::UAF::Coverage::StateTreeAssetParameterOverride::FOverrideStateTree MakeStateTree(UUAFSharedVariables* InSV, const TCHAR* InName)
	{
		using namespace UE::UAF::Coverage::StateTreeAssetParameterOverride;
		FOverrideStateTree Tree = CreateStateTree(InSV, InName);
		Track(Tree.Asset);
		if (!Tree.IsValid() || !AddVar(Tree.Asset, TEXT("Speed"), FAnimNextParamType::GetType<float>(), TEXT("1.0"), EUAFVariableScope::Parameter))
		{
			return FOverrideStateTree();
		}
		return Tree;
	}

	// An Anim Tree with a Speed Parameter, whose root writes AnimTreeSpeedCurve() from its Speed over InSequence.
	// The tree is compiled before its desc is set, because a compile of an empty graph clears the desc.
	UE::UAF::UUAFAnimTree* MakeAnimTree(UAnimSequence* InSequence)
	{
		using namespace UE::UAF::Coverage::StateTreeAssetParameterOverride;
		UE::UAF::UUAFAnimTree* AnimTree = Track(Cast<UE::UAF::UUAFAnimTree>(UUAFTestBlueprintLibrary::CreateAsset(
			LoadClass<UFactory>(nullptr, TEXT("/Script/UAFAnimNodeEditor.UAFAnimTreeAssetFactory")), NAME_None)));
		if (AnimTree == nullptr || !AddVar(AnimTree, TEXT("Speed"), FAnimNextParamType::GetType<float>(), TEXT("2.0"), EUAFVariableScope::Parameter))
		{
			return nullptr;
		}
		UUAFRigVMAssetLibrary::RecompileVM(AnimTree);
		AnimTree->NodeDesc = UE::UAF::FUAFAnimNodeDescEx::Make(MakeSpeedCurveDesc(AnimTree, AnimTreeSpeedCurve(), MakeSequencePlayerDesc(InSequence)), {});
		return AnimTree;
	}

	// Compiles InTree, wraps InRootDesc in a System that imports InSV, and starts it.
	// Returns an error description, or an empty string on success.
	FString Launch(const UE::UAF::Coverage::StateTreeAssetParameterOverride::FOverrideStateTree& InTree,
		const TInstancedStruct<UE::UAF::FUAFAnimNodeDesc>& InRootDesc, UUAFSharedVariables* InSV, USkeletalMesh* InMesh,
		TUniquePtr<UE::UAF::Coverage::StateTreeChooserHarness::FCoverageRunner>& OutRunner)
	{
		using namespace UE::UAF::Coverage::StateTreeAssetParameterOverride;
		if (!CompileStateTree(InTree))
		{
			return TEXT("State Tree failed to compile");
		}
		if (!InRootDesc.IsValid())
		{
			return TEXT("The override has no Speed entry");
		}
		UUAFSystem* System = nullptr;
		const FString Error = BuildSystem(InRootDesc, InSV, System);
		if (!Error.IsEmpty())
		{
			return Error;
		}
		Track(System);
		OutRunner = MakeUnique<FCoverageRunner>(System, InMesh);
		return OutRunner->Error;
	}

	static constexpr float Dt = UE::UAF::Coverage::DefaultTickDelta;

	TEST_METHOD(OverridesTheParametersOfAStateTree)
	{
		using namespace UE::UAF::Coverage::StateTreeAssetParameterOverride;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* Sequence = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);

		FOverrideStateTree Tree = MakeStateTree(nullptr, TEXT("ST_CovOverrideStateTree"));
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& Play = Tree.Root->AddChildState(TEXT("Play"));
		AddAnimNodeTask(Play, MakeSpeedCurveDesc(Tree.Asset, StateTreeSpeedCurve(), MakeSequencePlayerDesc(Sequence)));
		ASSERT_THAT(IsTrue(CompileStateTree(Tree)));

		TUniquePtr<FCoverageRunner> Runner;
		ASSERT_THAT(AreEqual(FString(), Launch(Tree, MakeOverrideDesc(Tree.Asset, OverrideSpeed, MakeStateTreeDesc(Tree.Asset)), nullptr, Mesh, Runner)));
		Runner->Tick(Dt, 2);

		bool bFound = false;
		const float StateTreeSpeed = Runner->ReadCurve(StateTreeSpeedCurve(), bFound);
		ASSERT_THAT(IsTrue(bFound, TEXT("The state's Modify Curve writes the Speed of the state tree")));
		ASSERT_THAT(IsNear(OverrideSpeed, StateTreeSpeed, Tolerance, TEXT("The override replaces the state tree's default Speed")));
	}

	TEST_METHOD(TheTreeOfAStateDoesNotReadTheParameters)
	{
		using namespace UE::UAF::Coverage::StateTreeAssetParameterOverride;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* Sequence = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);
		UE::UAF::UUAFAnimTree* AnimTree = MakeAnimTree(Sequence);
		ASSERT_THAT(IsNotNull(AnimTree));

		FOverrideStateTree Tree = MakeStateTree(nullptr, TEXT("ST_CovOverrideStateTreeOfState"));
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& Play = Tree.Root->AddChildState(TEXT("Play"));
		AddAnimNodeTask(Play, MakeSpeedCurveDesc(Tree.Asset, StateTreeSpeedCurve(), MakeAnimTreeNodeDesc(AnimTree)));
		ASSERT_THAT(IsTrue(CompileStateTree(Tree)));

		TUniquePtr<FCoverageRunner> Runner;
		ASSERT_THAT(AreEqual(FString(), Launch(Tree, MakeOverrideDesc(Tree.Asset, OverrideSpeed, MakeStateTreeDesc(Tree.Asset)), nullptr, Mesh, Runner)));
		ASSERT_THAT(IsTrue(AnimTree->NodeDesc.IsValid(), TEXT("No compile cleared the desc of the Anim Tree")));
		Runner->Tick(Dt, 2);

		bool bFound = false;
		const float StateTreeSpeed = Runner->ReadCurve(StateTreeSpeedCurve(), bFound);
		ASSERT_THAT(IsTrue(bFound));
		ASSERT_THAT(IsNear(OverrideSpeed, StateTreeSpeed, Tolerance, TEXT("The state tree takes the override")));

		// The state tree is the nearest asset below the override, so its barrier hides the override from the tree a state plays.
		const float AnimTreeSpeed = Runner->ReadCurve(AnimTreeSpeedCurve(), bFound);
		ASSERT_THAT(IsTrue(bFound, TEXT("The Anim Tree's Modify Curve writes the Speed of the Anim Tree")));
		ASSERT_THAT(IsNear(AnimTreeSpeedDefault, AnimTreeSpeed, Tolerance, TEXT("The Anim Tree keeps its own default Speed")));
	}

	TEST_METHOD(AStateEnteredDuringTheUpdateDoesNotReadTheParameters)
	{
		using namespace UE::UAF::Coverage::StateTreeAssetParameterOverride;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* Sequence = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);
		UE::UAF::UUAFAnimTree* AnimTree = MakeAnimTree(Sequence);
		ASSERT_THAT(IsNotNull(AnimTree));

		UUAFSharedVariables* SV = Track(CreateSharedVariables(TEXT("SV_CovOverrideEnteredState")));
		ASSERT_THAT(IsNotNull(SV));
		ASSERT_THAT(IsTrue(AddVar(SV, TEXT("Go"), FAnimNextParamType::GetType<float>(), TEXT("0.0"))));
		ASSERT_THAT(IsTrue(AddVar(SV, TEXT("StateId"), FAnimNextParamType::GetType<float>(), TEXT("0.0"))));
		UUAFRigVMAssetLibrary::RecompileVM(SV);

		FOverrideStateTree Tree = MakeStateTree(SV, TEXT("ST_CovOverrideEnteredState"));
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& First = Tree.Root->AddChildState(TEXT("First"));
		UStateTreeState& Second = Tree.Root->AddChildState(TEXT("Second"));
		AddAnimNodeTask(First, MakeSequencePlayerDesc(Sequence));
		AddSetFloatTask(First, SV, TEXT("StateId"), 1.0f);
		FStateTreeTransition& ToSecond = First.AddTransition(EStateTreeTransitionTrigger::OnTick, EStateTreeTransitionType::GotoState, &Second);
		AddFloatGreater(ToSecond.Conditions, First, SV, TEXT("Go"), 0.5);
		AddAnimNodeTask(Second, MakeSpeedCurveDesc(Tree.Asset, StateTreeSpeedCurve(), MakeAnimTreeNodeDesc(AnimTree)));
		AddSetFloatTask(Second, SV, TEXT("StateId"), 2.0f);
		ASSERT_THAT(IsTrue(CompileStateTree(Tree)));

		TUniquePtr<FCoverageRunner> Runner;
		ASSERT_THAT(AreEqual(FString(), Launch(Tree, MakeOverrideDesc(Tree.Asset, OverrideSpeed, MakeStateTreeDesc(Tree.Asset)), SV, Mesh, Runner)));
		ASSERT_THAT(IsTrue(AnimTree->NodeDesc.IsValid(), TEXT("No compile cleared the desc of the Anim Tree")));
		Runner->Watch<float>(SV, TEXT("StateId"));
		Runner->Tick(Dt, 2);
		ASSERT_THAT(IsNear(1.0f, Runner->GetFloat(TEXT("StateId")), Tolerance, TEXT("The state tree starts in First")));
		ASSERT_THAT(IsNear(-1.0f, Runner->ReadCurveOr(AnimTreeSpeedCurve(), -1.0f), Tolerance, TEXT("The Anim Tree is not built before Second is entered")));

		// The state tree enters Second while it updates, so the Anim Tree is built inside that update.
		Runner->Set<float>(SV, TEXT("Go"), 1.0f);
		Runner->Tick(Dt, 2);
		ASSERT_THAT(IsNear(2.0f, Runner->GetFloat(TEXT("StateId")), Tolerance, TEXT("The transition enters Second")));

		bool bFound = false;
		const float StateTreeSpeed = Runner->ReadCurve(StateTreeSpeedCurve(), bFound);
		ASSERT_THAT(IsTrue(bFound));
		ASSERT_THAT(IsNear(OverrideSpeed, StateTreeSpeed, Tolerance, TEXT("The state tree takes the override")));

		const float AnimTreeSpeed = Runner->ReadCurve(AnimTreeSpeedCurve(), bFound);
		ASSERT_THAT(IsTrue(bFound, TEXT("The Anim Tree's Modify Curve writes the Speed of the Anim Tree")));
		ASSERT_THAT(IsNear(AnimTreeSpeedDefault, AnimTreeSpeed, Tolerance, TEXT("The Anim Tree built during the update keeps its own default Speed")));
	}
};
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
