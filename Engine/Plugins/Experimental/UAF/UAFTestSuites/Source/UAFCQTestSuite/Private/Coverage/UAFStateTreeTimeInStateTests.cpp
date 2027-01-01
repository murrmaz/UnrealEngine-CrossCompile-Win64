// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Coverage tests for the UAF Time In State condition and the time that the UAF Animation task keeps for it.
// State trees are authored in C++, compiled, and run through a transient System, as in UAFStateTreeCoverageTests.cpp.
// Active-state evidence comes from UAF Set Variable tasks writing a shared variable.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "UAFCoverageCommon.h"

#include "CQTest.h"
#include "UAFStateTreeChooserHarness.h"

#include "AnimNextStateTree.h"
#include "AnimNextStateTreeFactory.h"
#include "AnimNode/UAFConditions/UAFTimeInStateCondition.h"
#include "AnimNode/UAFStateTreeNode.h"
#include "Editor.h"
#include "ObjectTools.h"
#include "SkeletalMeshEngineData.h"
#include "StateTree.h"
#include "StateTreeCompilerLog.h"
#include "StateTreeEditingSubsystem.h"
#include "StateTreeEditorData.h"
#include "StateTreeState.h"
#include "Tasks/UAFAnimationTask.h"
#include "Tasks/UAFStateTreeSetVariableTask.h"
#include "UAF/AnimNodes/UAFAssetPlayerNode.h"

namespace UE::UAF::Coverage::TimeInState
{
	using namespace UE::UAF::Coverage::StateTreeChooserHarness;

	// A factory-created UAF State Tree with its editor data and root state.
	struct FTimeInStateTree
	{
		UAnimNextStateTree* Asset = nullptr;
		UStateTreeState* Root = nullptr;

		bool IsValid() const { return Asset && Root; }
	};

	inline FTimeInStateTree CreateStateTree(UUAFSharedVariables* InSV)
	{
		FTimeInStateTree Result;
		Result.Asset = Cast<UAnimNextStateTree>(UAFTestsUtilities::CreateFactoryObject(
			NewObject<UAnimNextStateTreeFactory>(GetTransientPackage()), UAnimNextStateTree::StaticClass(), TEXT("")));
		if (InSV == nullptr || Result.Asset == nullptr || Result.Asset->StateTree == nullptr
			|| UAFTestsUtilities::AddSharedVariables(Result.Asset, InSV) == nullptr)
		{
			return Result;
		}
		const UStateTreeEditorData* EditorData = Cast<UStateTreeEditorData>(Result.Asset->StateTree->EditorData);
		if (EditorData && EditorData->SubTrees.Num() > 0)
		{
			Result.Root = EditorData->SubTrees[0];
		}
		return Result;
	}

	// Nodes are created through their UScriptStruct so MinimalAPI node types never need their vtables linked here.
	inline FStateTreeEditorNode& AddEditorNode(TArray<FStateTreeEditorNode>& InNodes, UObject* InOuter, const UScriptStruct* InStruct)
	{
		FStateTreeEditorNode& Node = InNodes.AddDefaulted_GetRef();
		Node.InitializeAs(InOuter, InStruct);
		return Node;
	}

	// UAF Set Variable task writing InValue to InSV.StateId when the state is entered.
	inline void AddSetStateId(UStateTreeState& InState, const UUAFSharedVariables* InSV, float InValue)
	{
		FStateTreeEditorNode& Node = AddEditorNode(InState.Tasks, &InState, FUAFStateTreeSetVariableTask::StaticStruct());
		Node.Node.GetMutable<FUAFStateTreeSetVariableTask>().CallFunctionFrequency = EStateTreeFunctionCallFrequency::OnEnter;
		FUAFStateTreeSetVariableTaskInstanceData& Data = Node.Instance.GetMutable<FUAFStateTreeSetVariableTaskInstanceData>();
		Data.Variable = FAnimNextVariableReference::FromName(TEXT("StateId"), InSV);
		Data.Value.AddProperty(TEXT("StateId"), EPropertyBagPropertyType::Float);
		Data.Value.SetValueFloat(TEXT("StateId"), InValue);
	}

	// UAF Animation task playing InDesc.
	inline void AddAnimNodeTask(UStateTreeState& InState, const TInstancedStruct<UE::UAF::FUAFAnimNodeDesc>& InDesc, bool bInEnabled = true)
	{
		FStateTreeEditorNode& Node = AddEditorNode(InState.Tasks, &InState, FUAFAnimationTask::StaticStruct());
		FUAFAnimationTask& Task = Node.Node.GetMutable<FUAFAnimationTask>();
		Task.AnimNode.SetBase(InDesc);
		Task.DefaultTransitionBlend = MakeLinearTransition(0.0f);
		Task.bTaskEnabled = bInEnabled;
	}

	// On Tick transition from InFrom to InTo, guarded by Time In State > InSeconds unless InSeconds is negative.
	inline FStateTreeTransition& AddTimeInStateTransition(UStateTreeState& InFrom, const UStateTreeState& InTo, double InSeconds,
		bool bInIgnoreReentry = false)
	{
		FStateTreeTransition& Transition = InFrom.AddTransition(EStateTreeTransitionTrigger::OnTick, EStateTreeTransitionType::GotoState, &InTo);
		if (InSeconds >= 0.0)
		{
			FStateTreeEditorNode& Node = AddEditorNode(Transition.Conditions, &InFrom, UE::UAF::StateTree::FUAFTimeInStateCondition::StaticStruct());
			UE::UAF::StateTree::FUAFTimeInStateCondition& Condition = Node.Node.GetMutable<UE::UAF::StateTree::FUAFTimeInStateCondition>();
			Condition.Operator = UE::StateTree::EComparisonOperator::Greater;
			Condition.CompareValue.SetConstantValue(InSeconds);
			Condition.Tolerance = 0.0;
			Condition.bIgnoreReentry = bInIgnoreReentry;
		}
		return Transition;
	}

	inline TInstancedStruct<UE::UAF::FUAFAnimNodeDesc> MakeAssetPlayerDesc(UAnimSequence* InSequence, float InStartTime)
	{
		TInstancedStruct<UE::UAF::FUAFAnimNodeDesc> Desc;
		Desc.InitializeAs<UE::UAF::FUAFAssetPlayerNodeDesc>();
		UE::UAF::FUAFAssetPlayerNodeDesc& AssetPlayerDesc = Desc.GetMutable<UE::UAF::FUAFAssetPlayerNodeDesc>();
		AssetPlayerDesc.Asset.SetConstantValue(InSequence);
		AssetPlayerDesc.StartTime.SetConstantValue(InStartTime);
		return Desc;
	}

	inline TInstancedStruct<UE::UAF::FUAFAnimNodeDesc> MakeStateTreeDesc(UAnimNextStateTree* InStateTree)
	{
		TInstancedStruct<UE::UAF::FUAFAnimNodeDesc> Desc;
		Desc.InitializeAs<UE::UAF::StateTree::FUAFStateTreeNodeDesc>();
		Desc.GetMutable<UE::UAF::StateTree::FUAFStateTreeNodeDesc>().SetStateTree(InStateTree);
		return Desc;
	}
}

TEST_CLASS(FUAFStateTreeTimeInStateTests, "Animation.UAF.Coverage.StateTree.TimeInState")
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
				constexpr bool bPerformReferenceCheck = false;
				ObjectTools::DeleteSingleObject(Object, bPerformReferenceCheck);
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

	// Shared Variables asset holding the float StateId (default 0), compiled.
	UUAFSharedVariables* MakeStateIdSV(const TCHAR* InName)
	{
		using namespace UE::UAF::Coverage::TimeInState;
		UUAFSharedVariables* SV = Track(CreateSharedVariables(InName));
		if (SV == nullptr || !AddVar(SV, TEXT("StateId"), FAnimNextParamType::GetType<float>(), TEXT("0.0")))
		{
			return nullptr;
		}
		UUAFRigVMAssetLibrary::RecompileVM(SV);
		return SV;
	}

	// Compiles InTree, runs it in a System importing InSV, and returns the frame StateId first reached InStateId.
	// Returns INDEX_NONE if it never did within InMaxFrames, and -2 on setup failure or a missed read.
	int32 RunUntilStateId(const UE::UAF::Coverage::TimeInState::FTimeInStateTree& InTree, UUAFSharedVariables* InSV, USkeletalMesh* InMesh,
		float InStateId, int32 InMaxFrames)
	{
		using namespace UE::UAF::Coverage::TimeInState;
		UUAFRigVMAssetLibrary::RecompileVM(InTree.Asset);
		if (!InTree.Asset->StateTree || !InTree.Asset->StateTree->IsReadyToRun())
		{
			return -2;
		}
		UUAFSystem* System = nullptr;
		if (!BuildSystem(MakeStateTreeDesc(InTree.Asset), InSV, System).IsEmpty())
		{
			return -2;
		}
		Track(System);
		FCoverageRunner Runner(System, InMesh);
		if (!Runner.Error.IsEmpty())
		{
			return -2;
		}
		Runner.Watch<float>(InSV, TEXT("StateId"));
		for (int32 Frame = 1; Frame <= InMaxFrames; ++Frame)
		{
			Runner.Tick(Dt);
			if (FMath::IsNearlyEqual(Runner.GetFloat(TEXT("StateId")), InStateId))
			{
				return Frame;
			}
		}
		// "Never entered" only counts if every frame was read.
		return Runner.MissedWatches().IsEmpty() ? INDEX_NONE : -2;
	}

	static constexpr float Dt = UE::UAF::Coverage::DefaultTickDelta;

	// Time In State does not depend on the animation, so a looping clip shorter than the compare value still fires.
	// It fires on the same frame as a transition Delay of the same length.
	TEST_METHOD(AboveClipLength_MatchesDelay)
	{
		using namespace UE::UAF::Coverage::TimeInState;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* IdleSeq = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);

		auto RunVariant = [&](bool bDelay) -> int32
		{
			UUAFSharedVariables* SV = MakeStateIdSV(bDelay ? TEXT("SV_CovST_TISDelay") : TEXT("SV_CovST_TISOver"));
			FTimeInStateTree Tree = CreateStateTree(SV);
			Track(Tree.Asset);
			if (SV == nullptr || !Tree.IsValid())
			{
				return -2;
			}
			UStateTreeState& Idle = Tree.Root->AddChildState(TEXT("Idle"));
			UStateTreeState& Next = Tree.Root->AddChildState(TEXT("Next"));
			AddAnimNodeTask(Idle, MakeSequencePlayerDesc(IdleSeq, UE::UAF::EAnimAssetLoopMode::ForceLoop));
			AddSetStateId(Idle, SV, 1.0f);
			// Off the frame boundary at 1.2 s, so float accumulation cannot move the frame that fires.
			FStateTreeTransition& ToNext = AddTimeInStateTransition(Idle, Next, bDelay ? -1.0 : 1.21);
			if (bDelay)
			{
				ToNext.bDelayTransition = true;
				ToNext.DelayDuration = 1.2f;
				ToNext.DelayRandomVariance = 0.0f;
			}
			AddSetStateId(Next, SV, 2.0f);
			return RunUntilStateId(Tree, SV, Mesh, 2.0f, 90);
		};

		const int32 TimeInStateFrame = RunVariant(false);
		const int32 DelayFrame = RunVariant(true);
		const FString Summary = FString::Printf(TEXT("Next entered at frame: Time In State > 1.21=%d, Delay 1.2=%d"), TimeInStateFrame, DelayFrame);
		ASSERT_THAT(IsTrue(TimeInStateFrame >= 35 && TimeInStateFrame <= 39, *Summary));
		ASSERT_THAT(IsTrue(DelayFrame >= 35 && DelayFrame <= 39, *Summary));
		ASSERT_THAT(IsTrue(FMath::Abs(TimeInStateFrame - DelayFrame) <= 1, *Summary));
	}

	// The start time of the state's animation does not count as time in the state.
	TEST_METHOD(IgnoresAnimationStartTime)
	{
		using namespace UE::UAF::Coverage::TimeInState;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* IdleSeq = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);

		auto RunVariant = [&](float InStartTime) -> int32
		{
			UUAFSharedVariables* SV = MakeStateIdSV(InStartTime > 0.0f ? TEXT("SV_CovST_TISStart") : TEXT("SV_CovST_TISNoStart"));
			FTimeInStateTree Tree = CreateStateTree(SV);
			Track(Tree.Asset);
			if (SV == nullptr || !Tree.IsValid())
			{
				return -2;
			}
			UStateTreeState& Idle = Tree.Root->AddChildState(TEXT("Idle"));
			UStateTreeState& Next = Tree.Root->AddChildState(TEXT("Next"));
			AddAnimNodeTask(Idle, MakeAssetPlayerDesc(IdleSeq, InStartTime));
			AddSetStateId(Idle, SV, 1.0f);
			AddTimeInStateTransition(Idle, Next, 0.51);
			AddSetStateId(Next, SV, 2.0f);
			return RunUntilStateId(Tree, SV, Mesh, 2.0f, 45);
		};

		const int32 NoStartFrame = RunVariant(0.0f);
		const int32 StartFrame = RunVariant(0.8f);
		const FString Summary = FString::Printf(TEXT("Next entered at frame: no start time=%d, start time 0.8=%d"), NoStartFrame, StartFrame);
		// 0.51 s at 30 Hz is ~16 frames.
		ASSERT_THAT(IsTrue(NoStartFrame >= 14 && NoStartFrame <= 18, *Summary));
		ASSERT_THAT(AreEqual(NoStartFrame, StartFrame, *Summary));
	}

	// A parent state with its own UAF Animation task reads that task, which keeps counting while its children change.
	// Without one, the parent reads its active child's task, which restarts when the child changes.
	TEST_METHOD(ParentReadsItsOwnTaskElseItsActiveChild)
	{
		using namespace UE::UAF::Coverage::TimeInState;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* Seq = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);

		auto RunVariant = [&](bool bParentHasTask) -> int32
		{
			UUAFSharedVariables* SV = MakeStateIdSV(bParentHasTask ? TEXT("SV_CovST_TISParentTask") : TEXT("SV_CovST_TISChildTask"));
			FTimeInStateTree Tree = CreateStateTree(SV);
			Track(Tree.Asset);
			if (SV == nullptr || !Tree.IsValid())
			{
				return -2;
			}
			UStateTreeState& Parent = Tree.Root->AddChildState(TEXT("Parent"));
			UStateTreeState& ChildA = Parent.AddChildState(TEXT("ChildA"));
			UStateTreeState& ChildB = Parent.AddChildState(TEXT("ChildB"));
			UStateTreeState& Out = Tree.Root->AddChildState(TEXT("Out"));
			if (bParentHasTask)
			{
				AddAnimNodeTask(Parent, MakeSequencePlayerDesc(Seq, UE::UAF::EAnimAssetLoopMode::ForceLoop));
			}
			AddAnimNodeTask(ChildA, MakeSequencePlayerDesc(Seq, UE::UAF::EAnimAssetLoopMode::ForceLoop));
			AddSetStateId(ChildA, SV, 1.0f);
			AddAnimNodeTask(ChildB, MakeSequencePlayerDesc(Seq, UE::UAF::EAnimAssetLoopMode::ForceLoop));
			AddSetStateId(ChildB, SV, 2.0f);
			AddSetStateId(Out, SV, 3.0f);
			AddTimeInStateTransition(ChildA, ChildB, 0.31);
			AddTimeInStateTransition(Parent, Out, 0.91);
			return RunUntilStateId(Tree, SV, Mesh, 3.0f, 60);
		};

		const int32 ParentTaskFrame = RunVariant(true);
		const int32 ChildTaskFrame = RunVariant(false);
		const FString Summary = FString::Printf(TEXT("Out entered at frame: parent task=%d, child task only=%d"), ParentTaskFrame, ChildTaskFrame);
		// 0.91 s at 30 Hz is ~28 frames. ChildB enters at ~0.33 s, so its own 0.91 s ends at ~frame 38.
		ASSERT_THAT(IsTrue(ParentTaskFrame >= 26 && ParentTaskFrame <= 30, *Summary));
		ASSERT_THAT(IsTrue(ChildTaskFrame >= 36 && ChildTaskFrame <= 40, *Summary));
	}

	// A transition from a state to itself restarts Time In State, unless the condition ignores re-entry.
	// By default the state stays active through the transition, and Reactivation Force Changed exits it and enters it again.
	// The same holds for a parent without a task, which reads the child that the transition enters again.
	TEST_METHOD(ReentryRestartsUnlessIgnored)
	{
		using namespace UE::UAF::Coverage::TimeInState;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* Seq = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);

		auto RunVariant = [&](bool bIgnoreReentry, EStateTreeTransitionChangeTypeRules InReactivation, bool bThroughParent) -> int32
		{
			const FString SVName = FString::Printf(TEXT("SV_CovST_TISReentry_%d_%d_%d"),
				bIgnoreReentry ? 1 : 0, static_cast<int32>(InReactivation), bThroughParent ? 1 : 0);
			UUAFSharedVariables* SV = MakeStateIdSV(*SVName);
			FTimeInStateTree Tree = CreateStateTree(SV);
			Track(Tree.Asset);
			if (!Tree.IsValid())
			{
				return -2;
			}
			// Idle owns the transitions, and Playing owns the task: Idle itself, or its child when going through a parent.
			UStateTreeState& Idle = Tree.Root->AddChildState(TEXT("Idle"));
			UStateTreeState& Playing = bThroughParent ? Idle.AddChildState(TEXT("Playing")) : Idle;
			UStateTreeState& Out = Tree.Root->AddChildState(TEXT("Out"));
			AddAnimNodeTask(Playing, MakeSequencePlayerDesc(Seq, UE::UAF::EAnimAssetLoopMode::ForceLoop));
			AddSetStateId(Idle, SV, 1.0f);
			AddSetStateId(Out, SV, 2.0f);
			// Listed first, so it wins on a frame where both pass.
			AddTimeInStateTransition(Idle, Out, 0.91, bIgnoreReentry);
			// Re-enters Idle about every 0.33 s.
			AddTimeInStateTransition(Idle, Idle, 0.31).ReactivateTargetState = InReactivation;
			return RunUntilStateId(Tree, SV, Mesh, 2.0f, 60);
		};

		const EStateTreeTransitionChangeTypeRules Reactivations[] =
			{ EStateTreeTransitionChangeTypeRules::Default, EStateTreeTransitionChangeTypeRules::ForceChanged };
		for (const bool bThroughParent : { false, true })
		{
			for (const EStateTreeTransitionChangeTypeRules Reactivation : Reactivations)
			{
				const int32 IgnoreReentryFrame = RunVariant(true, Reactivation, bThroughParent);
				const int32 ReentryFrame = RunVariant(false, Reactivation, bThroughParent);
				const FString Summary = FString::Printf(TEXT("Reactivation %s, %s, Out entered at frame: ignoring re-entry=%d, counting re-entry=%d"),
					*UEnum::GetDisplayValueAsText(Reactivation).ToString(), bThroughParent ? TEXT("through a parent") : TEXT("own task"),
					IgnoreReentryFrame, ReentryFrame);
				ASSERT_THAT(IsTrue(IgnoreReentryFrame >= 26 && IgnoreReentryFrame <= 30, *Summary));
				ASSERT_THAT(AreEqual(int32(INDEX_NONE), ReentryFrame, *Summary));
			}
		}
	}

	// Ignore Re-entry still restarts the time when the state is entered from another state.
	TEST_METHOD(IgnoreReentryRestartsWhenEnteredFromAnotherState)
	{
		using namespace UE::UAF::Coverage::TimeInState;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* Seq = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);

		UUAFSharedVariables* SV = MakeStateIdSV(TEXT("SV_CovST_TISFromOther"));
		FTimeInStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));

		UStateTreeState& A = Tree.Root->AddChildState(TEXT("A"));
		UStateTreeState& B = Tree.Root->AddChildState(TEXT("B"));
		UStateTreeState& Out = Tree.Root->AddChildState(TEXT("Out"));
		AddAnimNodeTask(A, MakeSequencePlayerDesc(Seq, UE::UAF::EAnimAssetLoopMode::ForceLoop));
		AddSetStateId(A, SV, 1.0f);
		// The UAF Animation task comes after another task, which the condition skips.
		AddSetStateId(B, SV, 2.0f);
		AddAnimNodeTask(B, MakeSequencePlayerDesc(Seq, UE::UAF::EAnimAssetLoopMode::ForceLoop));
		AddSetStateId(Out, SV, 3.0f);
		AddTimeInStateTransition(A, Out, 0.51, true);
		AddTimeInStateTransition(A, B, 0.31);
		AddTimeInStateTransition(B, A, 0.31);

		// Each visit to A lasts ~0.33 s, so a time that restarts on every entry from B never passes 0.51 s.
		// Keeping A's time across visits would enter Out at ~frame 26.
		const int32 OutFrame = RunUntilStateId(Tree, SV, Mesh, 3.0f, 60);
		ASSERT_THAT(AreEqual(int32(INDEX_NONE), OutFrame, *FString::Printf(TEXT("Out entered at frame %d"), OutFrame)));
	}

	// A UAF Animation task saved before the task had execution runtime data still compiles and counts the time.
	// Async loading compiles the state tree before its editor data's PostLoad adds the missing data.
	TEST_METHOD(TaskSavedWithoutRuntimeDataCompiles)
	{
		using namespace UE::UAF::Coverage::TimeInState;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* Seq = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);

		UUAFSharedVariables* SV = MakeStateIdSV(TEXT("SV_CovST_TISOldAsset"));
		FTimeInStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));

		UStateTreeState& Idle = Tree.Root->AddChildState(TEXT("Idle"));
		UStateTreeState& Out = Tree.Root->AddChildState(TEXT("Out"));
		AddAnimNodeTask(Idle, MakeSequencePlayerDesc(Seq, UE::UAF::EAnimAssetLoopMode::ForceLoop));
		AddSetStateId(Idle, SV, 1.0f);
		AddSetStateId(Out, SV, 2.0f);
		AddTimeInStateTransition(Idle, Out, 0.51);

		// Match an asset saved before the task had execution runtime data, as the compile in the state tree's PostLoad sees it during async loading.
		for (FStateTreeEditorNode& Node : Idle.Tasks)
		{
			Node.ExecutionRuntimeData.Reset();
		}

		FStateTreeCompilerLog CompilerLog;
		ASSERT_THAT(IsTrue(UStateTreeEditingSubsystem::CompileStateTree(Tree.Asset->StateTree, CompilerLog), TEXT("The state tree compiles")));

		const int32 OutFrame = RunUntilStateId(Tree, SV, Mesh, 2.0f, 30);
		// 0.51 s at 30 Hz is ~16 frames.
		ASSERT_THAT(IsTrue(OutFrame >= 14 && OutFrame <= 18, *FString::Printf(TEXT("Out entered at frame %d"), OutFrame)));
	}

	// Without an enabled UAF Animation task on the active path, the time stays zero.
	TEST_METHOD(NoAnimationTaskReadsZero)
	{
		using namespace UE::UAF::Coverage::TimeInState;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* Seq = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);

		for (const bool bDisabledTask : { false, true })
		{
			UUAFSharedVariables* SV = MakeStateIdSV(bDisabledTask ? TEXT("SV_CovST_TISDisabledTask") : TEXT("SV_CovST_TISNoTask"));
			FTimeInStateTree Tree = CreateStateTree(SV);
			Track(Tree.Asset);
			ASSERT_THAT(IsTrue(Tree.IsValid()));

			UStateTreeState& Idle = Tree.Root->AddChildState(TEXT("Idle"));
			UStateTreeState& Out = Tree.Root->AddChildState(TEXT("Out"));
			if (bDisabledTask)
			{
				AddAnimNodeTask(Idle, MakeSequencePlayerDesc(Seq, UE::UAF::EAnimAssetLoopMode::ForceLoop), false);
			}
			AddSetStateId(Idle, SV, 1.0f);
			AddSetStateId(Out, SV, 2.0f);
			AddTimeInStateTransition(Idle, Out, 0.1);

			const int32 OutFrame = RunUntilStateId(Tree, SV, Mesh, 2.0f, 30);
			ASSERT_THAT(AreEqual(int32(INDEX_NONE), OutFrame, bDisabledTask ? TEXT("Disabled task") : TEXT("No task")));
		}
	}
};

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
