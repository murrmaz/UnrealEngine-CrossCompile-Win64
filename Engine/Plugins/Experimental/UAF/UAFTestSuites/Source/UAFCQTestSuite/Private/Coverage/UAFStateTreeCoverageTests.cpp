// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Coverage tests for UAF State Trees (plan rows G3-0xx).
// State trees are authored in C++ (UAnimNextStateTreeFactory + UStateTreeEditorData builder API), compiled, and run
// through a transient System (FUAFStateTreeNodeDesc -> Run Anim Node -> Write System Output). Active-state evidence
// comes from UAF Set Variable tasks writing shared variables, and from a marker curve each state's clip carries.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "UAFCoverageCommon.h"
#include "UAFScopedContentFolder.h"

#include "CQTest.h"
#include "UAFStateTreeChooserHarness.h"

#include "AnimNextExports.h"
#include "AnimNextFunctionReference.h"
#include "AnimNextStateTree.h"
#include "AnimNextStateTreeFactory.h"
#include "AnimNextStateTreeSchema.h"
#include "AnimNode/UAFStateTreeNode.h"
#include "AnimNode/UAFConditions/UAFAngleThresholdCondition.h"
#include "AnimNode/UAFConditions/UAFBoolCompareCondition.h"
#include "AnimNode/UAFConditions/UAFDistanceThresholdCondition.h"
#include "AnimNode/UAFConditions/UAFEnumCompareCondition.h"
#include "AnimNode/UAFConditions/UAFFloatCompareCondition.h"
#include "AnimNode/UAFConditions/UAFIntegerCompareCondition.h"
#include "AnimNode/UAFConditions/UAFNameCompareCondition.h"
#include "AnimNode/UAFConditions/UAFObjectIsValidCondition.h"
#include "AnimNode/UAFConditions/UAFQuatThresholdCondition.h"
#include "AnimNode/UAFConditions/UAFTransformThresholdCondition.h"
#include "BindableValue/UAFBindableTypes.h"
#include "BindableValue/UAFOutputPropertyBinding.h"
#include "BindableValue/UAFPropertyBinding.h"
#include "Entries/AnimNextVariableEntry.h"
#include "NativeBindingUtils.h"
#include "ObjectTools.h"
#include "StateTree.h"
#include "StateTreeCompilerLog.h"
#include "StateTreeEditingSubsystem.h"
#include "StateTreeEditorData.h"
#include "StateTreeNodeBase.h"
#include "StateTreeState.h"
#include "Tasks/AnimNextStateTreeRigVMTaskBase.h"
#include "Tasks/UAFAnimationTask.h"
#include "Tasks/UAFStateTreeSetVariableTask.h"
#include "UAFAssetRegistryDataVersion.h"
#include "UAFTestBlueprintLibrary.h"
#include "UAFTestsUtilities.h"
#include "Variables/AnimNextSoftVariableReference.h"
#include "AnimNextRigVMAssetEditorData.h"
#include "UncookedOnlyUtils.h"
#include "Variables/IAnimNextRigVMVariableInterface.h"
#include "AnimNode/UAFConditions/UAFInBranchWindowCondition.h"
#include "AnimNode/UAFConditions/UAFTimeActiveCondition.h"
#include "AnimNode/UAFConditions/UAFTimeRemainingCondition.h"
#include "Blueprint/StateTreeConditionBlueprintBase.h"
#include "Blueprint/StateTreeTaskBlueprintBase.h"
#include "Considerations/StateTreeCommonConsiderations.h"
#include "Components/ActorComponent.h"
#include "Editor.h"
#include "GameFramework/Actor.h"
#include "GameFramework/Pawn.h"
#include "GameplayTagsManager.h"
#include "Notifies/UAFBranchWindowNotifyState.h"
#include "ScopedTransaction.h"
#include "UAFStateTreeTestTypes.h"
#include "HAL/FileManager.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "PackageTools.h"
#include "SkeletalMeshEngineData.h"
#include "UObject/SavePackage.h"

namespace UE::UAF::Coverage::StateTree
{
	using namespace UE::UAF::Coverage::StateTreeChooserHarness;

	// ICompileNodeContext stand-in that records validation errors (port of the LLT FTestCompileContext).
	class FCoverageCompileContext final : public UE::StateTree::ICompileNodeContext
	{
	public:
		virtual void AddValidationError(const FText& Message) override { Errors.Add(Message); }
		virtual FStateTreeDataView GetInstanceDataView() const override { return {}; }
		virtual bool HasBindingForProperty(const FName /*PropertyName*/) const override { return false; }

		TArray<FText> Errors;
	};

	inline FUAFPropertyBinding MakeVariableBinding(const UObject* InOwner, FName InVariable)
	{
		FUAFPropertyBinding Binding;
		Binding.SourceType = EUAFBindingSourceType::Variable;
		Binding.SourceVariable = FAnimNextVariableReference::FromName(InVariable, InOwner);
		return Binding;
	}

	// Every FBindableValueBase member tagged meta=(RequireBinding) on a condition struct.
	inline TArray<const FStructProperty*> GetRequireBindingProperties(const UScriptStruct* InStruct)
	{
		TArray<const FStructProperty*> Result;
		for (TFieldIterator<FStructProperty> It(InStruct); It; ++It)
		{
			if (It->Struct && It->Struct->IsChildOf(FBindableValueBase::StaticStruct()) && It->HasMetaData(TEXT("RequireBinding")))
			{
				Result.Add(*It);
			}
		}
		return Result;
	}

	// A factory-created UAF State Tree with its editor data and root state.
	struct FCoverageStateTree
	{
		UAnimNextStateTree* Asset = nullptr;
		UStateTreeEditorData* EditorData = nullptr;
		UStateTreeState* Root = nullptr;

		bool IsValid() const { return Asset && EditorData && Root; }
	};

	inline FCoverageStateTree CreateStateTree(UUAFSharedVariables* InSV, const TCHAR* InName = TEXT(""))
	{
		FCoverageStateTree Result;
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

	// Nodes are created through their UScriptStruct so MinimalAPI node types never need their vtables linked here.
	inline FStateTreeEditorNode& AddEditorNode(TArray<FStateTreeEditorNode>& InNodes, UObject* InOuter, const UScriptStruct* InStruct)
	{
		FStateTreeEditorNode& Node = InNodes.AddDefaulted_GetRef();
		Node.InitializeAs(InOuter, InStruct);
		return Node;
	}

	// UAF Set Variable task writing InValue to InSV.InVariable at InFrequency, appended to InTasks.
	inline FStateTreeEditorNode& AddSetFloatTask(TArray<FStateTreeEditorNode>& InTasks, UObject* InOuter, const UObject* InSV, FName InVariable,
		float InValue, EStateTreeFunctionCallFrequency InFrequency = EStateTreeFunctionCallFrequency::OnEnter)
	{
		FStateTreeEditorNode& Node = AddEditorNode(InTasks, InOuter, FUAFStateTreeSetVariableTask::StaticStruct());
		Node.Node.GetMutable<FUAFStateTreeSetVariableTask>().CallFunctionFrequency = InFrequency;
		FUAFStateTreeSetVariableTaskInstanceData& Data = Node.Instance.GetMutable<FUAFStateTreeSetVariableTaskInstanceData>();
		Data.Variable = FAnimNextVariableReference::FromName(InVariable, InSV);
		Data.Value.AddProperty(InVariable, EPropertyBagPropertyType::Float);
		Data.Value.SetValueFloat(InVariable, InValue);
		return Node;
	}

	inline FStateTreeEditorNode& AddSetFloatTask(UStateTreeState& InState, const UObject* InSV, FName InVariable, float InValue,
		EStateTreeFunctionCallFrequency InFrequency = EStateTreeFunctionCallFrequency::OnEnter)
	{
		return AddSetFloatTask(InState.Tasks, &InState, InSV, InVariable, InValue, InFrequency);
	}

	// UAF Set Variable global task of InTree writing InValue to InSV.InVariable at InFrequency.
	inline FStateTreeEditorNode& AddGlobalSetFloatTask(const FCoverageStateTree& InTree, const UObject* InSV, FName InVariable, float InValue,
		EStateTreeFunctionCallFrequency InFrequency = EStateTreeFunctionCallFrequency::OnEnter)
	{
		return AddSetFloatTask(InTree.EditorData->GlobalTasks, InTree.EditorData, InSV, InVariable, InValue, InFrequency);
	}

	// Sets a UAF Set Variable task's variable the way the details panel does, which calls the task's PostEdit.
	inline void SelectSetVariableTaskVariable(FStateTreeEditorNode& InTask, const FAnimNextVariableReference& InVariable)
	{
		InTask.Instance.GetMutable<FUAFStateTreeSetVariableTaskInstanceData>().Variable = InVariable;
		FProperty* VariableProperty = FUAFStateTreeSetVariableTaskInstanceData::StaticStruct()->FindPropertyByName(GET_MEMBER_NAME_CHECKED(FUAFStateTreeSetVariableTaskInstanceData, Variable));
		FEditPropertyChain PropertyChain;
		PropertyChain.AddHead(VariableProperty);
		PropertyChain.SetActiveMemberPropertyNode(VariableProperty);
		PropertyChain.SetActivePropertyNode(VariableProperty);
		FPropertyChangedEvent ChangedEvent(VariableProperty, EPropertyChangeType::ValueSet);
		FPropertyChangedChainEvent ChainEvent(PropertyChain, ChangedEvent);
		InTask.Node.GetMutable<FStateTreeNodeBase>().PostEditInstanceDataChangeChainProperty(ChainEvent, InTask.GetInstance());
	}

	// Whether InValue's Weight property carries the ClampMin that FUAFTestMetaDataVariables::Weight declares.
	inline bool HasWeightClampMin(const FInstancedPropertyBag& InValue)
	{
		const FPropertyBagPropertyDesc* Desc = InValue.FindPropertyDescByName(TEXT("Weight"));
		return Desc != nullptr && Desc->GetMetaData(TEXT("ClampMin")) == TEXT("0");
	}

	// UAF Animation task playing InSequence, entered with InBlend.
	inline FStateTreeEditorNode& AddAnimationTask(UStateTreeState& InState, UAnimSequence* InSequence, float InBlendTime,
		UE::UAF::EAnimAssetLoopMode InLoopMode = UE::UAF::EAnimAssetLoopMode::ForceLoop)
	{
		FStateTreeEditorNode& Node = AddEditorNode(InState.Tasks, &InState, FUAFAnimationTask::StaticStruct());
		FUAFAnimationTask& Task = Node.Node.GetMutable<FUAFAnimationTask>();
		Task.AnimNode.SetBase(MakeSequencePlayerDesc(InSequence, InLoopMode));
		Task.DefaultTransitionBlend = MakeLinearTransition(InBlendTime);
		return Node;
	}

	// UAF Float Compare (Value bound to InSV.InVariable) appended to InNodes. InSV is whichever asset owns the variable.
	inline FStateTreeEditorNode& AddFloatCompare(TArray<FStateTreeEditorNode>& InNodes, UStateTreeState& InOuter, const UObject* InSV,
		FName InVariable, UE::StateTree::EComparisonOperator InOperator, double InCompareValue)
	{
		FStateTreeEditorNode& Node = AddEditorNode(InNodes, &InOuter, UE::UAF::StateTree::FUAFFloatCompareCondition::StaticStruct());
		UE::UAF::StateTree::FUAFFloatCompareCondition& Cond = Node.Node.GetMutable<UE::UAF::StateTree::FUAFFloatCompareCondition>();
		Cond.Value.SetBinding(MakeVariableBinding(InSV, InVariable));
		Cond.Operator = InOperator;
		Cond.CompareValue.SetConstantValue(InCompareValue);
		Cond.Tolerance = 0.0;
		return Node;
	}

	inline FStateTreeTransition& AddTransition(UStateTreeState& InFrom, EStateTreeTransitionTrigger InTrigger, const UStateTreeState* InTo,
		EStateTreeTransitionPriority InPriority = EStateTreeTransitionPriority::Normal)
	{
		FStateTreeTransition& Transition = InFrom.AddTransition(InTrigger, EStateTreeTransitionType::GotoState, InTo);
		Transition.Priority = InPriority;
		return Transition;
	}

	inline TInstancedStruct<UE::UAF::FUAFAnimNodeDesc> MakeStateTreeDesc(UAnimNextStateTree* InStateTree)
	{
		TInstancedStruct<UE::UAF::FUAFAnimNodeDesc> Desc;
		Desc.InitializeAs<UE::UAF::StateTree::FUAFStateTreeNodeDesc>();
		Desc.GetMutable<UE::UAF::StateTree::FUAFStateTreeNodeDesc>().SetStateTree(InStateTree);
		return Desc;
	}

	// Recompiles the UAF State Tree asset (RigVM + inner State Tree), returns whether the inner tree is ready to run.
	inline bool CompileStateTree(const FCoverageStateTree& InTree)
	{
		UUAFRigVMAssetLibrary::RecompileVM(InTree.Asset);
		return InTree.Asset->StateTree && InTree.Asset->StateTree->IsReadyToRun();
	}

	// Compiles the inner State Tree directly and returns the compiler log text.
	inline bool CompileInnerStateTree(const FCoverageStateTree& InTree, FString& OutLog)
	{
		FStateTreeCompilerLog Log;
		const bool bResult = UStateTreeEditingSubsystem::CompileStateTree(InTree.Asset->StateTree, Log);
		OutLog.Reset();
		for (const TSharedRef<FTokenizedMessage>& Message : Log.ToTokenizedMessages())
		{
			OutLog += Message->ToText().ToString();
			OutLog += TEXT("\n");
		}
		return bResult;
	}
	inline FStateTreeEditorNode& AddTimeRemaining(TArray<FStateTreeEditorNode>& InNodes, UStateTreeState& InOuter,
		UE::StateTree::EComparisonOperator InOperator, double InSeconds)
	{
		FStateTreeEditorNode& Node = AddEditorNode(InNodes, &InOuter, UE::UAF::StateTree::FUAFTimeRemainingCondition::StaticStruct());
		UE::UAF::StateTree::FUAFTimeRemainingCondition& Cond = Node.Node.GetMutable<UE::UAF::StateTree::FUAFTimeRemainingCondition>();
		Cond.Operator = InOperator;
		Cond.CompareValue.SetConstantValue(InSeconds);
		Cond.Tolerance = 0.0;
		// Coverage measures the raw clip time; subtracting the transition's blend time is covered by the payload tests
		Cond.bEarlyOutForBlending = false;
		return Node;
	}

	inline FStateTreeEditorNode& AddTimeActive(TArray<FStateTreeEditorNode>& InNodes, UStateTreeState& InOuter,
		UE::StateTree::EComparisonOperator InOperator, double InSeconds)
	{
		FStateTreeEditorNode& Node = AddEditorNode(InNodes, &InOuter, UE::UAF::StateTree::FUAFTimeActiveCondition::StaticStruct());
		UE::UAF::StateTree::FUAFTimeActiveCondition& Cond = Node.Node.GetMutable<UE::UAF::StateTree::FUAFTimeActiveCondition>();
		Cond.Operator = InOperator;
		Cond.CompareValue.SetConstantValue(InSeconds);
		Cond.Tolerance = 0.0;
		return Node;
	}

	inline FStateTreeEditorNode& AddInBranchWindow(TArray<FStateTreeEditorNode>& InNodes, UStateTreeState& InOuter, const FGameplayTag& InTag)
	{
		FStateTreeEditorNode& Node = AddEditorNode(InNodes, &InOuter, UE::UAF::StateTree::FUAFInBranchWindowCondition::StaticStruct());
		Node.Node.GetMutable<UE::UAF::StateTree::FUAFInBranchWindowCondition>().WindowTag = InTag;
		return Node;
	}

	inline FStateTreeEditorNode& AddGaitEquals(TArray<FStateTreeEditorNode>& InNodes, UStateTreeState& InOuter, const UUAFSharedVariables* InSV,
		FName InVariable, EUAFGait InGait)
	{
		FStateTreeEditorNode& Node = AddEditorNode(InNodes, &InOuter, UE::UAF::StateTree::FUAFEnumCompareCondition::StaticStruct());
		UE::UAF::StateTree::FUAFEnumCompareCondition& Cond = Node.Node.GetMutable<UE::UAF::StateTree::FUAFEnumCompareCondition>();
		Cond.Value.SetBinding(MakeVariableBinding(InSV, InVariable));
		Cond.Operator = UE::UAF::StateTree::EUAFEqualityOperator::Equal;
		Cond.CompareValue = FBindableEnum(InGait);
		return Node;
	}

	// UAF Set Variable task writing an enum value.
	inline FStateTreeEditorNode& AddSetGaitTask(UStateTreeState& InState, const UUAFSharedVariables* InSV, FName InVariable, EUAFGait InValue)
	{
		FStateTreeEditorNode& Node = AddEditorNode(InState.Tasks, &InState, FUAFStateTreeSetVariableTask::StaticStruct());
		Node.Node.GetMutable<FUAFStateTreeSetVariableTask>().CallFunctionFrequency = EStateTreeFunctionCallFrequency::OnEnter;
		FUAFStateTreeSetVariableTaskInstanceData& Data = Node.Instance.GetMutable<FUAFStateTreeSetVariableTaskInstanceData>();
		Data.Variable = FAnimNextVariableReference::FromName(InVariable, InSV);
		Data.Value.AddProperty(InVariable, EPropertyBagPropertyType::Enum, StaticEnum<EUAFGait>());
		Data.Value.SetValueEnum(InVariable, InValue);
		return Node;
	}

	// UAF Animation task playing an arbitrary anim node desc.
	inline FStateTreeEditorNode& AddAnimNodeTask(UStateTreeState& InState, const TInstancedStruct<UE::UAF::FUAFAnimNodeDesc>& InDesc, float InBlendTime)
	{
		FStateTreeEditorNode& Node = AddEditorNode(InState.Tasks, &InState, FUAFAnimationTask::StaticStruct());
		FUAFAnimationTask& Task = Node.Node.GetMutable<FUAFAnimationTask>();
		Task.AnimNode.SetBase(InDesc);
		Task.DefaultTransitionBlend = MakeLinearTransition(InBlendTime);
		return Node;
	}

	inline FGameplayTag CovTag(const TCHAR* InName)
	{
		return UGameplayTagsManager::Get().AddNativeGameplayTag(FName(InName));
	}

	// Adds a UAF Branch Window notify state spanning [InStart, InStart + InDuration] to InSequence.
	inline void AddBranchWindow(UAnimSequence* InSequence, const FGameplayTag& InTag, float InStart, float InDuration)
	{
		UUAFBranchWindowNotifyState* Window = NewObject<UUAFBranchWindowNotifyState>(InSequence);
		Window->WindowTag = InTag;
		FAnimNotifyEvent NotifyEvent;
		NotifyEvent.NotifyName = TEXT("CovBranchWindow");
		NotifyEvent.NotifyStateClass = Window;
		NotifyEvent.SetTime(InStart);
		NotifyEvent.SetDuration(InDuration);
		NotifyEvent.TrackIndex = 0;
		const int32 NotifyIndex = InSequence->Notifies.Add(NotifyEvent);
		if (InSequence->AnimNotifyTracks.Num() == 0)
		{
			FAnimNotifyTrack Track;
			Track.TrackName = TEXT("CovTrack");
			Track.TrackColor = FLinearColor::White;
			InSequence->AnimNotifyTracks.Add(MoveTemp(Track));
		}
		InSequence->AnimNotifyTracks[0].Notifies.Add(&InSequence->Notifies[NotifyIndex]);
	}

	inline int32 CountStateNodes(const UStateTree* InStateTree)
	{
		return InStateTree ? InStateTree->GetStates().Num() : 0;
	}


TEST_CLASS(FUAFStateTreeTests, "Animation.UAF.Coverage.StateTree")
{
	TArray<TWeakObjectPtr<UObject>> CreatedAssets;

	AFTER_EACH()
	{
		// A failed assert skips a latent test's remaining steps, so a play session it started is ended here.
		// EndPlayMap does not check for a session itself; it also clears a queued end request.
		if (GEditor)
		{
			if (GEditor->PlayWorld)
			{
				GEditor->EndPlayMap();
			}
			else if (GEditor->IsPlaySessionInProgress())
			{
				GEditor->CancelRequestPlaySession();
			}
		}
		UE::UAF::Tests::FUtils::CleanupAfterTests();
		// Reverse creation order, so importers go before the Shared Variables they import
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

	// Shared Variables asset holding float variables (default 0), compiled.
	UUAFSharedVariables* MakeFloatSV(const TCHAR* InName, std::initializer_list<const TCHAR*> InFloatVars)
	{
		using namespace UE::UAF::Coverage::StateTree;
		UUAFSharedVariables* SV = Track(CreateSharedVariables(InName));
		if (SV == nullptr)
		{
			return nullptr;
		}
		for (const TCHAR* Var : InFloatVars)
		{
			if (!AddVar(SV, Var, FAnimNextParamType::GetType<float>(), TEXT("0.0")))
			{
				return nullptr;
			}
		}
		UUAFRigVMAssetLibrary::RecompileVM(SV);
		return SV;
	}

	// Compiles InTree, wraps it in a System importing InSV and starts it. Returns an error description, empty on success.
	FString Launch(const UE::UAF::Coverage::StateTree::FCoverageStateTree& InTree, UUAFSharedVariables* InSV, USkeletalMesh* InMesh,
		TUniquePtr<UE::UAF::Coverage::StateTreeChooserHarness::FCoverageRunner>& OutRunner)
	{
		using namespace UE::UAF::Coverage::StateTree;
		if (!CompileStateTree(InTree))
		{
			return TEXT("State Tree failed to compile");
		}
		UUAFSystem* System = nullptr;
		const FString Error = BuildSystem(MakeStateTreeDesc(InTree.Asset), InSV, System);
		if (!Error.IsEmpty())
		{
			return Error;
		}
		Track(System);
		OutRunner = MakeUnique<FCoverageRunner>(System, InMesh);
		return OutRunner->Error;
	}

	static constexpr float Dt = UE::UAF::Coverage::DefaultTickDelta;

	// The running parent tree of the linked-tree Set Variable tests, and the assets it uses.
	struct FLinkedGlobalWrite
	{
		USkeletalMesh* Mesh = nullptr;
		UAnimSequence* Seq = nullptr;
		UUAFSharedVariables* SV = nullptr;
		UE::UAF::Coverage::StateTree::FCoverageStateTree Linked;
		UE::UAF::Coverage::StateTree::FCoverageStateTree Tree;
		TUniquePtr<UE::UAF::Coverage::StateTreeChooserHarness::FCoverageRunner> Runner;
	};

	// Launches a parent tree named InTreeName that runs Idle, and enters Use when InSetup.SV.Go is set.
	// Use runs InSetup.Linked.
	// Idle writes 1 to SV.InIdle on every tick.
	// Use goes to Fallback when it fails, and Fallback writes 1 to SV.Failed.
	// Returns an error description, empty on success.
	FString LaunchLinkedParent(const FLinkedGlobalWrite& InSetup, const FString& InTreeName, UE::UAF::Coverage::StateTree::FCoverageStateTree& OutTree,
		TUniquePtr<UE::UAF::Coverage::StateTreeChooserHarness::FCoverageRunner>& OutRunner)
	{
		using namespace UE::UAF::Coverage::StateTree;

		OutTree = CreateStateTree(InSetup.SV, *InTreeName);
		Track(OutTree.Asset);
		if (!OutTree.IsValid())
		{
			return TEXT("Parent tree not created");
		}
		UStateTreeState& Idle = OutTree.Root->AddChildState(TEXT("Idle"));
		AddAnimationTask(Idle, InSetup.Seq, 0.0f);
		AddSetFloatTask(Idle, InSetup.SV, TEXT("InIdle"), 1.0f, EStateTreeFunctionCallFrequency::OnTick);
		UStateTreeState& Use = OutTree.Root->AddChildState(TEXT("Use"), EStateTreeStateType::LinkedAsset);
		Use.SetLinkedStateAsset(InSetup.Linked.Asset->StateTree);
		UStateTreeState& Fallback = OutTree.Root->AddChildState(TEXT("Fallback"));
		AddAnimationTask(Fallback, InSetup.Seq, 0.0f);
		AddSetFloatTask(Fallback, InSetup.SV, TEXT("Failed"), 1.0f);
		AddFloatCompare(AddTransition(Idle, EStateTreeTransitionTrigger::OnTick, &Use).Conditions, Idle, InSetup.SV, TEXT("Go"), UE::StateTree::EComparisonOperator::Greater, 0.5);
		AddTransition(Use, EStateTreeTransitionTrigger::OnStateFailed, &Fallback);

		const FString Error = Launch(OutTree, InSetup.SV, InSetup.Mesh, OutRunner);
		if (Error.IsEmpty())
		{
			OutRunner->Watch<float>(InSetup.SV, TEXT("InIdle"));
			OutRunner->Watch<float>(InSetup.SV, TEXT("Failed"));
		}
		return Error;
	}

	// Builds a linked tree whose global task writes LinkedUnreachable of a second Shared Variables asset at InFrequency.
	// Then launches a parent tree that runs it, as LaunchLinkedParent describes.
	// The parent's System imports only SV, so the write fails.
	// bInLinkedImports gives the linked tree an entry for the second asset.
	// The linked tree has three states, so the parent's processed state handle is also a valid state in the linked tree.
	// Returns an error description, empty on success.
	FString LaunchLinkedGlobalWrite(const TCHAR* InName, EStateTreeFunctionCallFrequency InFrequency, bool bInLinkedImports, FLinkedGlobalWrite& OutSetup)
	{
		using namespace UE::UAF::Coverage::StateTree;

		OutSetup.Mesh = LoadCube();
		if (OutSetup.Mesh == nullptr)
		{
			return TEXT("No test mesh");
		}
		OutSetup.Seq = MakeMarkerSequence(OutSetup.Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);
		UAnimSequence* Seq = OutSetup.Seq;
		const FString SVName = FString(TEXT("SV_CovST_")) + InName;
		OutSetup.SV = MakeFloatSV(*SVName, { TEXT("Go"), TEXT("InIdle"), TEXT("Failed") });
		UUAFSharedVariables* OrphanSV = MakeFloatSV(*(SVName + TEXT("Orphan")), { TEXT("LinkedUnreachable") });
		if (OutSetup.SV == nullptr || OrphanSV == nullptr)
		{
			return TEXT("Shared Variables not created");
		}

		OutSetup.Linked = CreateStateTree(OutSetup.SV, *(FString(TEXT("ST_Cov")) + InName + TEXT("Linked")));
		Track(OutSetup.Linked.Asset);
		if (!OutSetup.Linked.IsValid() || (bInLinkedImports && UAFTestsUtilities::AddSharedVariables(OutSetup.Linked.Asset, OrphanSV) == nullptr))
		{
			return TEXT("Linked tree not created");
		}
		AddAnimationTask(OutSetup.Linked.Root->AddChildState(TEXT("First")), Seq, 0.0f);
		AddAnimationTask(OutSetup.Linked.Root->AddChildState(TEXT("Second")), Seq, 0.0f);
		AddGlobalSetFloatTask(OutSetup.Linked, OrphanSV, TEXT("LinkedUnreachable"), 1.0f, InFrequency);
		if (!CompileStateTree(OutSetup.Linked))
		{
			return TEXT("Linked tree failed to compile");
		}

		return LaunchLinkedParent(OutSetup, FString(TEXT("ST_Cov")) + InName + TEXT("Parent"), OutSetup.Tree, OutSetup.Runner);
	}

	// Changes a tree's own float variable to a vector inside a transaction, compiles there, and undoes the change.
	// The task that writes the variable is a state task, or a global task when bInGlobalTask is set, because the two have different owners.
	void CheckValueUpdateIsUndone(const TCHAR* InSVName, bool bInGlobalTask)
	{
		using namespace UE::UAF::Coverage::StateTree;

		UUAFSharedVariables* SV = MakeFloatSV(InSVName, { TEXT("StateId") });
		ASSERT_THAT(IsNotNull(SV));
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		ASSERT_THAT(IsTrue(AddVar(Tree.Asset, TEXT("OwnValue"), FAnimNextParamType::GetType<float>(), TEXT("0.0"))));
		UStateTreeState& WriteState = Tree.Root->AddChildState(TEXT("Write"));
		if (bInGlobalTask)
		{
			AddGlobalSetFloatTask(Tree, Tree.Asset, TEXT("OwnValue"), 5.0f);
		}
		else
		{
			AddSetFloatTask(WriteState, Tree.Asset, TEXT("OwnValue"), 5.0f);
		}
		ASSERT_THAT(IsTrue(CompileStateTree(Tree)));

		IUAFRigVMVariableInterface* Variable = Cast<IUAFRigVMVariableInterface>(UAFTestsUtilities::FindEntryByName(Tree.Asset, TEXT("OwnValue")));
		ASSERT_THAT(IsNotNull(Variable));
		// Undo can reallocate the task arrays, so the task is found again each time.
		auto GetInstanceData = [&Tree, &WriteState, bInGlobalTask]() -> const FUAFStateTreeSetVariableTaskInstanceData&
		{
			const FStateTreeEditorNode& Task = bInGlobalTask ? Tree.EditorData->GlobalTasks[0] : WriteState.Tasks[0];
			return Task.Instance.Get<FUAFStateTreeSetVariableTaskInstanceData>();
		};

		// The compile runs inside the type change's transaction, as the editor's automatic recompile does.
		{
			FScopedTransaction Transaction(FText::GetEmpty());
			ASSERT_THAT(IsTrue(Variable->SetType(FAnimNextParamType::GetType<FVector>())));
			CompileStateTree(Tree);
		}
		const FPropertyBagPropertyDesc* VectorDesc = GetInstanceData().GetValueDesc();
		ASSERT_THAT(IsTrue(VectorDesc && VectorDesc->ValueType == EPropertyBagPropertyType::Struct, TEXT("Control: the compile converts the value to a vector")));

		ASSERT_THAT(IsTrue(GEditor->UndoTransaction(), TEXT("Undo the type change")));
		CompileStateTree(Tree);
		const FPropertyBagPropertyDesc* FloatDesc = GetInstanceData().GetValueDesc();
		ASSERT_THAT(IsTrue(FloatDesc && FloatDesc->ValueType == EPropertyBagPropertyType::Float, TEXT("Undo brings back a float value")));
		const TValueOrError<float, EPropertyBagResult> Restored = GetInstanceData().Value.GetValueFloat(TEXT("OwnValue"));
		ASSERT_THAT(IsTrue(Restored.HasValue() && FMath::IsNearlyEqual(Restored.GetValue(), 5.0f), TEXT("Undo brings back the value 5")));
	}

	// Replaces the variable a task writes inside a transaction, as Find and Replace does, and undoes the replace.
	// bInGlobalTask selects a global task instead of a state task.
	// The two kinds have different owners, so each needs its own undo check.
	void CheckReplaceIsUndone(const TCHAR* InSVName, bool bInGlobalTask)
	{
		using namespace UE::UAF::Coverage::StateTree;
		using namespace UE::UAF::UncookedOnly;

		UUAFSharedVariables* SV = MakeFloatSV(InSVName, { TEXT("First"), TEXT("Second") });
		ASSERT_THAT(IsNotNull(SV));
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& WriteState = Tree.Root->AddChildState(TEXT("Write"));
		if (bInGlobalTask)
		{
			AddGlobalSetFloatTask(Tree, SV, TEXT("First"), 5.0f);
		}
		else
		{
			AddSetFloatTask(WriteState, SV, TEXT("First"), 5.0f);
		}
		// Undo can reallocate the task arrays, so the task is found again each time.
		auto GetInstanceData = [&Tree, &WriteState, bInGlobalTask]() -> const FUAFStateTreeSetVariableTaskInstanceData&
		{
			const FStateTreeEditorNode& Task = bInGlobalTask ? Tree.EditorData->GlobalTasks[0] : WriteState.Tasks[0];
			return Task.Instance.Get<FUAFStateTreeSetVariableTaskInstanceData>();
		};

		UUAFRigVMAssetEditorData* EditorData = FUtils::GetEditorData(Tree.Asset);
		ASSERT_THAT(IsNotNull(EditorData));
		{
			FScopedTransaction Transaction(FText::GetEmpty());
			FUtils::ReplaceVariableReferences(EditorData, FAnimNextSoftVariableReference::FromName(TEXT("First"), FSoftObjectPath(SV)), FAnimNextSoftVariableReference::FromName(TEXT("Second"), FSoftObjectPath(SV)));
		}
		ASSERT_THAT(AreEqual(FName(TEXT("Second")), GetInstanceData().Variable.GetName(), TEXT("Control: the replace points the task at Second")));

		ASSERT_THAT(IsTrue(GEditor->UndoTransaction(), TEXT("Undo the replace")));
		const FUAFStateTreeSetVariableTaskInstanceData& Restored = GetInstanceData();
		ASSERT_THAT(AreEqual(FName(TEXT("First")), Restored.Variable.GetName(), TEXT("Undo brings back the task's variable")));
		const TValueOrError<float, EPropertyBagResult> RestoredValue = Restored.Value.GetValueFloat(TEXT("First"));
		ASSERT_THAT(IsTrue(Restored.Value.GetNumPropertiesInBag() == 1 && RestoredValue.HasValue(), TEXT("Undo brings back the value under the variable's name")));
		ASSERT_THAT(IsNear(5.0f, RestoredValue.GetValue(), 1.e-4f, TEXT("Undo brings back the value 5")));
	}


	// CovID: G3-005 - Unbound required condition binding blocks State Tree compile (port of the 10 WITH_EDITOR
	// ::CompileRequiresBinding LLTs, which the WITH_EDITOR=0 UAFAll LLT target never compiles)
	TEST_METHOD(CompileRequiresBinding_AllUAFConditions)
	{
		// The conditions are bound to a variable that does not exist, so each compile reports it
		TestRunner->AddExpectedMessagePlain(TEXT("Unable to retrieve Variable Guid"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 0);
		using namespace UE::UAF::StateTree;
		using namespace UE::UAF::Coverage::StateTree;

		const UScriptStruct* Conditions[] =
		{
			FUAFFloatCompareCondition::StaticStruct(),
			FUAFIntegerCompareCondition::StaticStruct(),
			FUAFEnumCompareCondition::StaticStruct(),
			FUAFNameCompareCondition::StaticStruct(),
			FUAFBoolCompareCondition::StaticStruct(),
			FUAFDistanceThresholdCondition::StaticStruct(),
			FUAFQuatThresholdCondition::StaticStruct(),
			FUAFTransformThresholdCondition::StaticStruct(),
			FUAFAngleThresholdCondition::StaticStruct(),
			FUAFObjectIsValidCondition::StaticStruct(),
		};

		for (const UScriptStruct* ConditionStruct : Conditions)
		{
			const FString Name = ConditionStruct->GetName();
			const TArray<const FStructProperty*> Required = GetRequireBindingProperties(ConditionStruct);
			ASSERT_THAT(IsTrue(Required.Num() > 0, *FString::Printf(TEXT("%s has a RequireBinding property"), *Name)));

			// Unbound -> Invalid with one error per required property, naming the property
			FInstancedStruct Unbound;
			Unbound.InitializeAs(ConditionStruct);
			FCoverageCompileContext UnboundContext;
			const EDataValidationResult UnboundResult = Unbound.GetMutable<FStateTreeNodeBase>().Compile(UnboundContext);
			ASSERT_THAT(IsTrue(UnboundResult == EDataValidationResult::Invalid, *FString::Printf(TEXT("%s unbound is Invalid"), *Name)));
			ASSERT_THAT(AreEqual(Required.Num(), UnboundContext.Errors.Num(), *FString::Printf(TEXT("%s error count"), *Name)));
			ASSERT_THAT(IsTrue(UnboundContext.Errors[0].ToString().Contains(TEXT("requires a variable or function binding")),
				*FString::Printf(TEXT("%s message: %s"), *Name, *UnboundContext.Errors[0].ToString())));

			// Bound -> Valid, no errors
			FInstancedStruct Bound;
			Bound.InitializeAs(ConditionStruct);
			for (const FStructProperty* Property : Required)
			{
				Property->ContainerPtrToValuePtr<FBindableValueBase>(Bound.GetMutableMemory())->SetBinding(MakeVariableBinding(GetTransientPackage(), TEXT("Any")));
			}
			FCoverageCompileContext BoundContext;
			const EDataValidationResult BoundResult = Bound.GetMutable<FStateTreeNodeBase>().Compile(BoundContext);
			ASSERT_THAT(IsTrue(BoundResult == EDataValidationResult::Valid, *FString::Printf(TEXT("%s bound is Valid"), *Name)));
			ASSERT_THAT(AreEqual(0, BoundContext.Errors.Num(), *FString::Printf(TEXT("%s bound has no errors"), *Name)));
		}

		// End to end: an unbound enter condition fails the real State Tree compile and leaves the tree not runnable
		UUAFSharedVariables* SV = Track(CreateSharedVariables(TEXT("SV_CovST_RequireBinding")));
		ASSERT_THAT(IsNotNull(SV));
		ASSERT_THAT(IsTrue(AddVar(SV, TEXT("Speed"), FAnimNextParamType::GetType<float>(), TEXT("0.0"))));
		UUAFRigVMAssetLibrary::RecompileVM(SV);

		FCoverageStateTree Tree = CreateStateTree(SV, TEXT("ST_CovRequireBinding"));
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& Child = Tree.Root->AddChildState(TEXT("Gated"));
		FStateTreeEditorNode& CondNode = AddEditorNode(Child.EnterConditions, &Child, FUAFFloatCompareCondition::StaticStruct());

		TestRunner->AddExpectedError(TEXT("requires a variable or function binding"), EAutomationExpectedErrorFlags::Contains, -1);
		TestRunner->AddExpectedError(TEXT("Failed to compile 'StateTree"), EAutomationExpectedErrorFlags::Contains, -1);
		TestRunner->AddExpectedError(TEXT("Failed to create state enter condition"), EAutomationExpectedErrorFlags::Contains, -1);
		FString Log;
		ASSERT_THAT(IsFalse(CompileInnerStateTree(Tree, Log), TEXT("Unbound required binding fails the compile")));
		ASSERT_THAT(IsTrue(Log.Contains(TEXT("requires a variable or function binding")), *Log));
		ASSERT_THAT(IsFalse(Tree.Asset->StateTree->IsReadyToRun(), TEXT("A failed compile leaves nothing runnable")));

		CondNode.Node.GetMutable<FUAFFloatCompareCondition>().Value.SetBinding(MakeVariableBinding(SV, TEXT("Speed")));
		ASSERT_THAT(IsTrue(CompileInnerStateTree(Tree, Log), *Log));
		ASSERT_THAT(IsTrue(Tree.Asset->StateTree->IsReadyToRun()));
	}

	// CovID: G3-016 - On Tick transition checked every frame, fires on the first frame the condition is true
	TEST_METHOD(OnTickTransition_FiresOnFirstTrueFrame)
	{
		using namespace UE::UAF::Coverage::StateTree;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		FSkeletalMeshEngineData& EngineData = Mesh->GetPartial<FSkeletalMeshEngineData>();
		UAnimSequence* IdleSeq = MakeMarkerSequence(EngineData.GetSkeleton(), 1.0f, 1.0f, true);
		UAnimSequence* MoveSeq = MakeMarkerSequence(EngineData.GetSkeleton(), 1.0f, 2.0f, true);

		UUAFSharedVariables* SV = Track(CreateSharedVariables(TEXT("SV_CovST_OnTick")));
		ASSERT_THAT(IsNotNull(SV));
		ASSERT_THAT(IsTrue(AddVar(SV, TEXT("InputAmount"), FAnimNextParamType::GetType<float>(), TEXT("0.0"))));
		ASSERT_THAT(IsTrue(AddVar(SV, TEXT("StateId"), FAnimNextParamType::GetType<float>(), TEXT("0.0"))));
		UUAFRigVMAssetLibrary::RecompileVM(SV);

		FCoverageStateTree Tree = CreateStateTree(SV, TEXT("ST_CovOnTick"));
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& Idle = Tree.Root->AddChildState(TEXT("Idle"));
		UStateTreeState& Moving = Tree.Root->AddChildState(TEXT("Moving"));
		AddAnimationTask(Idle, IdleSeq, 0.0f);
		AddSetFloatTask(Idle, SV, TEXT("StateId"), 1.0f);
		AddAnimationTask(Moving, MoveSeq, 0.0f);
		AddSetFloatTask(Moving, SV, TEXT("StateId"), 2.0f);
		FStateTreeTransition& ToMoving = AddTransition(Idle, EStateTreeTransitionTrigger::OnTick, &Moving);
		AddFloatCompare(ToMoving.Conditions, Idle, SV, TEXT("InputAmount"), UE::StateTree::EComparisonOperator::Greater, 0.25);
		ASSERT_THAT(IsTrue(CompileStateTree(Tree)));

		UUAFSystem* System = nullptr;
		ASSERT_THAT(AreEqual(FString(), BuildSystem(MakeStateTreeDesc(Tree.Asset), SV, System)));
		Track(System);

		FCoverageRunner Runner(System, Mesh);
		ASSERT_THAT(IsTrue(Runner.IsValid(), Runner.Error));
		Runner.Watch<float>(SV, TEXT("StateId"));

		for (int32 Frame = 0; Frame < 3; ++Frame)
		{
			Runner.Tick(UE::UAF::Coverage::DefaultTickDelta);
			ASSERT_THAT(IsNear(1.0f, Runner.GetFloat(TEXT("StateId")), 1.e-4f, TEXT("Idle while InputAmount <= 0.25")));
		}
		ASSERT_THAT(IsNear(1.0f, Runner.ReadMarkerOr(-1.0f), 1.e-3f, TEXT("Idle clip on the output pose")));

		// Exactly at the threshold the strict Greater still fails
		Runner.Set<float>(SV, TEXT("InputAmount"), 0.25f);
		Runner.Tick(UE::UAF::Coverage::DefaultTickDelta);
		ASSERT_THAT(IsNear(1.0f, Runner.GetFloat(TEXT("StateId")), 1.e-4f));

		Runner.Set<float>(SV, TEXT("InputAmount"), 0.5f);
		Runner.Tick(UE::UAF::Coverage::DefaultTickDelta);
		ASSERT_THAT(IsNear(2.0f, Runner.GetFloat(TEXT("StateId")), 1.e-4f, TEXT("Moving entered on the first frame the condition is true")));
		Runner.Tick(UE::UAF::Coverage::DefaultTickDelta);
		ASSERT_THAT(IsNear(2.0f, Runner.ReadMarkerOr(-1.0f), 1.e-3f, TEXT("Moving clip on the output pose")));
	}

	// CovID: G3-009 - Time Remaining <= 0.3 without a Time Active > 0 guard vs with the guard
	TEST_METHOD(TimeRemaining_EntryFrame_GuardedByTimeActive)
	{
		using namespace UE::UAF::Coverage::StateTree;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		FSkeletalMeshEngineData& EngineData = Mesh->GetPartial<FSkeletalMeshEngineData>();
		UAnimSequence* IdleSeq = MakeMarkerSequence(EngineData.GetSkeleton(), 1.0f, 1.0f, true);
		UAnimSequence* StartSeq = MakeMarkerSequence(EngineData.GetSkeleton(), 1.0f, 2.0f, false);
		UAnimSequence* LoopSeq = MakeMarkerSequence(EngineData.GetSkeleton(), 1.0f, 3.0f, true);

		// Returns the number of frames spent in Start (StateId == 2 after the tick), -1 on setup failure, -2 if Loop was never reached
		auto RunVariant = [&](bool bGuard, float InStartBlend) -> int32
		{
			UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_TimeRemaining"), { TEXT("Go"), TEXT("StateId") });
			FCoverageStateTree Tree = CreateStateTree(SV);
			Track(Tree.Asset);
			if (SV == nullptr || !Tree.IsValid())
			{
				return -1;
			}
			UStateTreeState& Idle = Tree.Root->AddChildState(TEXT("Idle"));
			UStateTreeState& Start = Tree.Root->AddChildState(TEXT("Start"));
			UStateTreeState& Loop = Tree.Root->AddChildState(TEXT("Loop"));
			AddAnimationTask(Idle, IdleSeq, 0.0f);
			AddSetFloatTask(Idle, SV, TEXT("StateId"), 1.0f);
			AddFloatCompare(AddTransition(Idle, EStateTreeTransitionTrigger::OnTick, &Start).Conditions, Idle, SV, TEXT("Go"), UE::StateTree::EComparisonOperator::Greater, 0.5);
			AddAnimationTask(Start, StartSeq, InStartBlend, UE::UAF::EAnimAssetLoopMode::Auto);
			AddSetFloatTask(Start, SV, TEXT("StateId"), 2.0f);
			FStateTreeTransition& ToLoop = AddTransition(Start, EStateTreeTransitionTrigger::OnTick, &Loop);
			AddTimeRemaining(ToLoop.Conditions, Start, UE::StateTree::EComparisonOperator::LessOrEqual, 0.3);
			if (bGuard)
			{
				AddTimeActive(ToLoop.Conditions, Start, UE::StateTree::EComparisonOperator::Greater, 0.0);
			}
			AddAnimationTask(Loop, LoopSeq, 0.0f);
			AddSetFloatTask(Loop, SV, TEXT("StateId"), 3.0f);

			TUniquePtr<FCoverageRunner> Runner;
			if (!Launch(Tree, SV, Mesh, Runner).IsEmpty())
			{
				return -1;
			}
			Runner->Watch<float>(SV, TEXT("StateId"));
			Runner->Tick(Dt, 3);
			Runner->Set<float>(SV, TEXT("Go"), 1.0f);
			int32 FramesInStart = 0;
			for (int32 Frame = 0; Frame < 45; ++Frame)
			{
				Runner->Tick(Dt);
				FramesInStart += FMath::IsNearlyEqual(Runner->GetFloat(TEXT("StateId")), 2.0f) ? 1 : 0;
			}
			return FMath::IsNearlyEqual(Runner->GetFloat(TEXT("StateId")), 3.0f) ? FramesInStart : -2;
		};

		const int32 Unguarded = RunVariant(false, 0.0f);
		const int32 UnguardedBlend = RunVariant(false, 0.2f);
		const int32 Guarded = RunVariant(true, 0.0f);
		const FString Summary = FString::Printf(TEXT("frames in Start: unguarded=%d unguarded+0.2s blend=%d guarded=%d"), Unguarded, UnguardedBlend, Guarded);
		ASSERT_THAT(IsTrue(Unguarded >= 0 && UnguardedBlend >= 0 && Guarded >= 0, *(TEXT("Setup / Loop reached: ") + Summary)));
		// Guarded: Start plays until ~0.3 s remain on the 1 s clip (0.7 s at 30 Hz = 21 frames)
		ASSERT_THAT(IsTrue(Guarded >= 19 && Guarded <= 23, *Summary));
		// Docs mismatch (DOC-393/DOC-109/DOC-115): without the Time Active guard the transition does NOT fire on the entry
		// frame. FUAFStateTreeNodeContext::QueryPlaybackInfo reads the newly started clip's timeline, whose Time Remaining is
		// the full clip length on entry, so Start plays the same ~0.7 s with or without the guard (also with an entry blend).
		ASSERT_THAT(IsTrue(Unguarded >= 19 && Unguarded <= 23, *(TEXT("Unguarded Start is not skipped: ") + Summary)));
		ASSERT_THAT(IsTrue(UnguardedBlend >= 19 && UnguardedBlend <= 23, *(TEXT("Unguarded Start with an entry blend is not skipped: ") + Summary)));
	}

	// A transition on the Timeline native binding (Timeline.CurrentTime > 1) fires 1 s into the state's clip, as Time Remaining does.
	TEST_METHOD(TimelineNativeBinding_CurrentTime_FiresOnTime)
	{
		using namespace UE::UAF::Coverage::StateTree;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		FSkeletalMeshEngineData& EngineData = Mesh->GetPartial<FSkeletalMeshEngineData>();
		UAnimSequence* IdleSeq = MakeMarkerSequence(EngineData.GetSkeleton(), 1.0f, 1.0f, true);
		UAnimSequence* PlaySeq = MakeMarkerSequence(EngineData.GetSkeleton(), 4.0f, 2.0f, false);
		UAnimSequence* NextSeq = MakeMarkerSequence(EngineData.GetSkeleton(), 1.0f, 3.0f, true);

		// Returns the number of frames spent in Play, -1 on setup failure, -2 if Next was never reached
		auto RunVariant = [&](bool bTimeline, float InBlend) -> int32
		{
			UUAFSharedVariables* SV = MakeFloatSV(bTimeline ? TEXT("SV_CovST_TimelineNative") : TEXT("SV_CovST_TimelineControl"), { TEXT("Go"),
				TEXT("StateId") });
			FCoverageStateTree Tree = CreateStateTree(SV);
			Track(Tree.Asset);
			if (SV == nullptr || !Tree.IsValid())
			{
				return -1;
			}
			UStateTreeState& Idle = Tree.Root->AddChildState(TEXT("Idle"));
			UStateTreeState& Play = Tree.Root->AddChildState(TEXT("Play"));
			UStateTreeState& Next = Tree.Root->AddChildState(TEXT("Next"));
			AddAnimationTask(Idle, IdleSeq, 0.0f);
			AddSetFloatTask(Idle, SV, TEXT("StateId"), 1.0f);
			AddFloatCompare(AddTransition(Idle, EStateTreeTransitionTrigger::OnTick, &Play).Conditions, Idle, SV, TEXT("Go"),
				UE::StateTree::EComparisonOperator::Greater, 0.5);
			AddAnimationTask(Play, PlaySeq, InBlend, UE::UAF::EAnimAssetLoopMode::Auto);
			AddSetFloatTask(Play, SV, TEXT("StateId"), 2.0f);
			FStateTreeTransition& ToNext = AddTransition(Play, EStateTreeTransitionTrigger::OnTick, &Next);
			if (bTimeline)
			{
				FStateTreeEditorNode& Node = AddEditorNode(ToNext.Conditions, &Play, UE::UAF::StateTree::FUAFFloatCompareCondition::StaticStruct());
				UE::UAF::StateTree::FUAFFloatCompareCondition& Cond = Node.Node.GetMutable<UE::UAF::StateTree::FUAFFloatCompareCondition>();
				FUAFPropertyBinding Binding;
				Binding.SourceType = EUAFBindingSourceType::Native;
				Binding.NativeCall = FUAFNativeCall(TEXT("Timeline"));
				UE::UAF::UncookedOnly::NativeBindingUtils::SetMemberPath(Binding, { TEXT("CurrentTime") });
				Cond.Value.SetBinding(Binding);
				Cond.Operator = UE::StateTree::EComparisonOperator::Greater;
				Cond.CompareValue.SetConstantValue(1.0);
				Cond.Tolerance = 0.0;
			}
			else
			{
				AddTimeRemaining(ToNext.Conditions, Play, UE::StateTree::EComparisonOperator::Less, 3.0);
			}
			AddAnimationTask(Next, NextSeq, 0.0f);
			AddSetFloatTask(Next, SV, TEXT("StateId"), 3.0f);

			TUniquePtr<FCoverageRunner> Runner;
			if (!Launch(Tree, SV, Mesh, Runner).IsEmpty())
			{
				return -1;
			}
			Runner->Watch<float>(SV, TEXT("StateId"));
			Runner->Tick(Dt, 3);
			Runner->Set<float>(SV, TEXT("Go"), 1.0f);
			int32 FramesInPlay = 0;
			for (int32 Frame = 0; Frame < 120; ++Frame)
			{
				Runner->Tick(Dt);
				FramesInPlay += FMath::IsNearlyEqual(Runner->GetFloat(TEXT("StateId")), 2.0f) ? 1 : 0;
			}
			return FMath::IsNearlyEqual(Runner->GetFloat(TEXT("StateId")), 3.0f) ? FramesInPlay : -2;
		};

		const int32 Timeline = RunVariant(true, 0.0f);
		const int32 TimelineBlend = RunVariant(true, 0.2f);
		const int32 Control = RunVariant(false, 0.0f);
		const FString Summary = FString::Printf(TEXT("frames in Play: timeline=%d timeline+0.2s blend=%d time remaining=%d"), Timeline, TimelineBlend,
			Control);
		TestRunner->AddInfo(Summary);
		ASSERT_THAT(IsTrue(Timeline >= 0 && TimelineBlend >= 0 && Control >= 0, *(TEXT("Setup / Next reached: ") + Summary)));
		// 1 s at 30 Hz
		ASSERT_THAT(IsTrue(Control >= 28 && Control <= 32, *Summary));
		ASSERT_THAT(IsTrue(Timeline >= 28 && Timeline <= 32, *Summary));
		ASSERT_THAT(IsTrue(TimelineBlend >= 28 && TimelineBlend <= 32, *Summary));
	}

	// CovID: G3-007 - Time Active above the clip length never fires on a looping clip; a transition Delay does
	TEST_METHOD(TimeActiveAboveClipLength_NeverFires_DelayFires)
	{
		using namespace UE::UAF::Coverage::StateTree;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* IdleSeq = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);

		// Returns the frame Break was entered at, INDEX_NONE if never, -2 on setup failure or a missed read
		auto RunVariant = [&](bool bDelay) -> int32
		{
			UUAFSharedVariables* SV = MakeFloatSV(bDelay ? TEXT("SV_CovST_TADelay") : TEXT("SV_CovST_TAOver"), { TEXT("StateId") });
			FCoverageStateTree Tree = CreateStateTree(SV);
			Track(Tree.Asset);
			if (SV == nullptr || !Tree.IsValid())
			{
				return -2;
			}
			UStateTreeState& Idle = Tree.Root->AddChildState(TEXT("IdleLoop"));
			UStateTreeState& Break = Tree.Root->AddChildState(TEXT("IdleBreak"));
			AddAnimationTask(Idle, IdleSeq, 0.0f);
			AddSetFloatTask(Idle, SV, TEXT("StateId"), 1.0f);
			FStateTreeTransition& ToBreak = AddTransition(Idle, EStateTreeTransitionTrigger::OnTick, &Break);
			if (bDelay)
			{
				ToBreak.bDelayTransition = true;
				ToBreak.DelayDuration = 1.2f;
				ToBreak.DelayRandomVariance = 0.0f;
			}
			else
			{
				AddTimeActive(ToBreak.Conditions, Idle, UE::StateTree::EComparisonOperator::Greater, 1.2);
			}
			AddSetFloatTask(Break, SV, TEXT("StateId"), 2.0f);

			TUniquePtr<FCoverageRunner> Runner;
			if (!Launch(Tree, SV, Mesh, Runner).IsEmpty())
			{
				return -2;
			}
			Runner->Watch<float>(SV, TEXT("StateId"));
			for (int32 Frame = 1; Frame <= 90; ++Frame)
			{
				Runner->Tick(Dt);
				if (FMath::IsNearlyEqual(Runner->GetFloat(TEXT("StateId")), 2.0f))
				{
					return Frame;
				}
			}
			// "Never entered" only counts if every frame was actually read
			return Runner->MissedWatches().IsEmpty() ? INDEX_NONE : -2;
		};

		const int32 TimeActiveFrame = RunVariant(false);
		ASSERT_THAT(AreEqual(INDEX_NONE, TimeActiveFrame, TEXT("Time Active > 1.2 on a 1 s looping clip never fires in 3 s")));
		const int32 DelayFrame = RunVariant(true);
		ASSERT_THAT(IsTrue(DelayFrame >= 35 && DelayFrame <= 39, *FString::Printf(TEXT("Delay 1.2 s fires at ~frame 36 (got %d)"), DelayFrame)));
	}

	// CovID: G3-013 - A failing enter condition moves selection to the next sibling; all failing keeps the previous state
	TEST_METHOD(EnterConditions_FallThroughToSibling)
	{
		using namespace UE::UAF::Coverage::StateTree;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		FSkeletalMeshEngineData& EngineData = Mesh->GetPartial<FSkeletalMeshEngineData>();
		UAnimSequence* IdleSeq = MakeMarkerSequence(EngineData.GetSkeleton(), 1.0f, 1.0f, true);
		UAnimSequence* WalkSeq = MakeMarkerSequence(EngineData.GetSkeleton(), 1.0f, 10.0f, true);
		UAnimSequence* RunSeq = MakeMarkerSequence(EngineData.GetSkeleton(), 1.0f, 11.0f, true);

		UUAFSharedVariables* SV = Track(CreateSharedVariables(TEXT("SV_CovST_EnterCond")));
		ASSERT_THAT(IsNotNull(SV));
		ASSERT_THAT(IsTrue(AddVar(SV, TEXT("Input"), FAnimNextParamType::GetType<float>(), TEXT("0.0"))));
		ASSERT_THAT(IsTrue(AddVar(SV, TEXT("StateId"), FAnimNextParamType::GetType<float>(), TEXT("0.0"))));
		ASSERT_THAT(IsTrue(AddVar(SV, TEXT("Gait"), GaitType(), TEXT("Walk"))));
		UUAFRigVMAssetLibrary::RecompileVM(SV);

		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& Idle = Tree.Root->AddChildState(TEXT("Idle"));
		UStateTreeState& Loop = Tree.Root->AddChildState(TEXT("Loop"));
		UStateTreeState& LoopWalk = Loop.AddChildState(TEXT("LoopWalk"));
		UStateTreeState& LoopRun = Loop.AddChildState(TEXT("LoopRun"));
		AddAnimationTask(Idle, IdleSeq, 0.0f);
		AddSetFloatTask(Idle, SV, TEXT("StateId"), 1.0f);
		AddFloatCompare(AddTransition(Idle, EStateTreeTransitionTrigger::OnTick, &Loop).Conditions, Idle, SV, TEXT("Input"), UE::StateTree::EComparisonOperator::Greater, 0.1);
		AddGaitEquals(LoopWalk.EnterConditions, LoopWalk, SV, TEXT("Gait"), EUAFGait::Walk);
		AddAnimationTask(LoopWalk, WalkSeq, 0.0f);
		AddSetFloatTask(LoopWalk, SV, TEXT("StateId"), 10.0f);
		AddGaitEquals(LoopRun.EnterConditions, LoopRun, SV, TEXT("Gait"), EUAFGait::Run);
		AddAnimationTask(LoopRun, RunSeq, 0.0f);
		AddSetFloatTask(LoopRun, SV, TEXT("StateId"), 11.0f);

		// Gait = Sprint: no Loop child passes, the Idle -> Loop selection fails and Idle stays active (no null pose)
		{
			TUniquePtr<FCoverageRunner> Runner;
			ASSERT_THAT(AreEqual(FString(), Launch(Tree, SV, Mesh, Runner)));
			Runner->Watch<float>(SV, TEXT("StateId"));
			Runner->SetRaw(SV, TEXT("Gait"), GaitType(), { static_cast<uint8>(EUAFGait::Sprint) });
			Runner->Tick(Dt, 2);
			Runner->Set<float>(SV, TEXT("Input"), 0.5f);
			Runner->Tick(Dt, 3);
			ASSERT_THAT(IsNear(1.0f, Runner->GetFloat(TEXT("StateId")), 1.e-4f, TEXT("All children fail: tree stays in Idle")));
			ASSERT_THAT(IsNear(1.0f, Runner->ReadMarkerOr(-1.0f), 1.e-3f, TEXT("Idle clip still on the output pose")));
		}

		// Gait = Run: LoopWalk's enter condition fails, selection falls through to LoopRun
		{
			TUniquePtr<FCoverageRunner> Runner;
			ASSERT_THAT(AreEqual(FString(), Launch(Tree, SV, Mesh, Runner)));
			Runner->Watch<float>(SV, TEXT("StateId"));
			Runner->SetRaw(SV, TEXT("Gait"), GaitType(), { static_cast<uint8>(EUAFGait::Run) });
			Runner->Tick(Dt, 2);
			ASSERT_THAT(IsNear(1.0f, Runner->GetFloat(TEXT("StateId")), 1.e-4f));
			Runner->Set<float>(SV, TEXT("Input"), 0.5f);
			Runner->Tick(Dt, 2);
			ASSERT_THAT(IsNear(11.0f, Runner->GetFloat(TEXT("StateId")), 1.e-4f, TEXT("Loop Run selected")));
			ASSERT_THAT(IsNear(11.0f, Runner->ReadMarkerOr(-1.0f), 1.e-3f));
		}
	}

	// CovID: G3-014 - Only states on the active root-to-leaf path run tasks (Group holds no tasks)
	TEST_METHOD(GroupsVsStates_OnlyActivePathRunsTasks)
	{
		using namespace UE::UAF::Coverage::StateTree;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* IdleSeq = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);

		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_ActivePath"), { TEXT("RootTick"), TEXT("LoopTick"), TEXT("BreakTick") });
		ASSERT_THAT(IsNotNull(SV));
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		AddSetFloatTask(*Tree.Root, SV, TEXT("RootTick"), 1.0f, EStateTreeFunctionCallFrequency::OnTick);
		UStateTreeState& IdleGroup = Tree.Root->AddChildState(TEXT("Idle"), EStateTreeStateType::Group);
		UStateTreeState& IdleLoop = IdleGroup.AddChildState(TEXT("IdleLoop"));
		UStateTreeState& IdleBreak = IdleGroup.AddChildState(TEXT("IdleBreak"));
		AddAnimationTask(IdleLoop, IdleSeq, 0.0f);
		AddSetFloatTask(IdleLoop, SV, TEXT("LoopTick"), 1.0f, EStateTreeFunctionCallFrequency::OnTick);
		AddSetFloatTask(IdleBreak, SV, TEXT("BreakTick"), 1.0f, EStateTreeFunctionCallFrequency::OnTick);

		TUniquePtr<FCoverageRunner> Runner;
		ASSERT_THAT(AreEqual(FString(), Launch(Tree, SV, Mesh, Runner)));
		Runner->Watch<float>(SV, TEXT("RootTick"));
		Runner->Watch<float>(SV, TEXT("LoopTick"));
		Runner->Watch<float>(SV, TEXT("BreakTick"));
		Runner->Tick(Dt, 2);
		for (int32 Frame = 0; Frame < 4; ++Frame)
		{
			Runner->Set<float>(SV, TEXT("RootTick"), 0.0f);
			Runner->Set<float>(SV, TEXT("LoopTick"), 0.0f);
			Runner->Set<float>(SV, TEXT("BreakTick"), 0.0f);
			Runner->Tick(Dt);
			ASSERT_THAT(IsNear(1.0f, Runner->GetFloat(TEXT("RootTick")), 1.e-4f, TEXT("Ancestor on the active path ticks")));
			ASSERT_THAT(IsNear(1.0f, Runner->GetFloat(TEXT("LoopTick")), 1.e-4f, TEXT("Active leaf ticks")));
			ASSERT_THAT(IsNear(0.0f, Runner->GetFloat(TEXT("BreakTick")), 1.e-4f, TEXT("Inactive sibling never ticks")));
		}
	}

	// CovID: G3-015 - Try Select Children In Order: the first passing child is the entry state
	TEST_METHOD(ChildOrder_DeterminesEntryState)
	{
		using namespace UE::UAF::Coverage::StateTree;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		FSkeletalMeshEngineData& EngineData = Mesh->GetPartial<FSkeletalMeshEngineData>();
		UAnimSequence* LoopSeq = MakeMarkerSequence(EngineData.GetSkeleton(), 1.0f, 1.0f, true);
		UAnimSequence* BreakSeq = MakeMarkerSequence(EngineData.GetSkeleton(), 1.0f, 2.0f, true);

		auto EntryState = [&](bool bBreakFirst) -> float
		{
			UUAFSharedVariables* SV = MakeFloatSV(bBreakFirst ? TEXT("SV_CovST_OrderB") : TEXT("SV_CovST_OrderA"), { TEXT("StateId") });
			FCoverageStateTree Tree = CreateStateTree(SV);
			Track(Tree.Asset);
			if (SV == nullptr || !Tree.IsValid())
			{
				return -1.0f;
			}
			UStateTreeState& Idle = Tree.Root->AddChildState(TEXT("Idle"));
			auto AddLoop = [&]() { UStateTreeState& S = Idle.AddChildState(TEXT("IdleLoop")); AddAnimationTask(S, LoopSeq, 0.0f); AddSetFloatTask(S, SV, TEXT("StateId"), 1.0f); };
			auto AddBreak = [&]() { UStateTreeState& S = Idle.AddChildState(TEXT("IdleBreak")); AddAnimationTask(S, BreakSeq, 0.0f); AddSetFloatTask(S, SV, TEXT("StateId"), 2.0f); };
			if (bBreakFirst) { AddBreak(); AddLoop(); } else { AddLoop(); AddBreak(); }
			TUniquePtr<FCoverageRunner> Runner;
			if (!Launch(Tree, SV, Mesh, Runner).IsEmpty())
			{
				return -1.0f;
			}
			Runner->Watch<float>(SV, TEXT("StateId"));
			Runner->Tick(Dt, 2);
			return Runner->GetFloat(TEXT("StateId"));
		};

		ASSERT_THAT(IsNear(1.0f, EntryState(false), 1.e-4f, TEXT("Idle Loop listed first is the entry")));
		ASSERT_THAT(IsNear(2.0f, EntryState(true), 1.e-4f, TEXT("Reordered: Idle Break listed first becomes the entry")));
	}

	// CovID: G3-017 - A transition on a parent state fires from whichever child is active
	TEST_METHOD(TransitionOnParent_FiresFromAnyChild)
	{
		using namespace UE::UAF::Coverage::StateTree;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		FSkeletalMeshEngineData& EngineData = Mesh->GetPartial<FSkeletalMeshEngineData>();
		UAnimSequence* IdleSeq = MakeMarkerSequence(EngineData.GetSkeleton(), 1.0f, 1.0f, true);
		UAnimSequence* MoveSeq = MakeMarkerSequence(EngineData.GetSkeleton(), 1.0f, 3.0f, true);

		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_ParentTransition"), { TEXT("InputAmount"), TEXT("Break"), TEXT("StateId") });
		ASSERT_THAT(IsNotNull(SV));
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& Idle = Tree.Root->AddChildState(TEXT("Idle"));
		UStateTreeState& Moving = Tree.Root->AddChildState(TEXT("Moving"));
		UStateTreeState& IdleLoop = Idle.AddChildState(TEXT("IdleLoop"));
		UStateTreeState& IdleBreak = Idle.AddChildState(TEXT("IdleBreak"));
		AddAnimationTask(Idle, IdleSeq, 0.0f);
		AddFloatCompare(AddTransition(Idle, EStateTreeTransitionTrigger::OnTick, &Moving).Conditions, Idle, SV, TEXT("InputAmount"), UE::StateTree::EComparisonOperator::Greater, 0.1);
		AddSetFloatTask(IdleLoop, SV, TEXT("StateId"), 1.0f);
		AddFloatCompare(AddTransition(IdleLoop, EStateTreeTransitionTrigger::OnTick, &IdleBreak).Conditions, IdleLoop, SV, TEXT("Break"), UE::StateTree::EComparisonOperator::Greater, 0.5);
		AddSetFloatTask(IdleBreak, SV, TEXT("StateId"), 2.0f);
		AddAnimationTask(Moving, MoveSeq, 0.0f);
		AddSetFloatTask(Moving, SV, TEXT("StateId"), 3.0f);

		// From Idle Break
		{
			TUniquePtr<FCoverageRunner> Runner;
			ASSERT_THAT(AreEqual(FString(), Launch(Tree, SV, Mesh, Runner)));
			Runner->Watch<float>(SV, TEXT("StateId"));
			Runner->Tick(Dt, 2);
			ASSERT_THAT(IsNear(1.0f, Runner->GetFloat(TEXT("StateId")), 1.e-4f));
			Runner->Set<float>(SV, TEXT("Break"), 1.0f);
			Runner->Tick(Dt, 2);
			ASSERT_THAT(IsNear(2.0f, Runner->GetFloat(TEXT("StateId")), 1.e-4f, TEXT("In Idle Break")));
			Runner->Set<float>(SV, TEXT("InputAmount"), 0.5f);
			Runner->Tick(Dt);
			ASSERT_THAT(IsNear(3.0f, Runner->GetFloat(TEXT("StateId")), 1.e-4f, TEXT("Idle -> Moving fires from Idle Break")));
		}
		// From Idle Loop
		{
			TUniquePtr<FCoverageRunner> Runner;
			ASSERT_THAT(AreEqual(FString(), Launch(Tree, SV, Mesh, Runner)));
			Runner->Watch<float>(SV, TEXT("StateId"));
			Runner->Tick(Dt, 2);
			ASSERT_THAT(IsNear(1.0f, Runner->GetFloat(TEXT("StateId")), 1.e-4f));
			Runner->Set<float>(SV, TEXT("InputAmount"), 0.5f);
			Runner->Tick(Dt);
			ASSERT_THAT(IsNear(3.0f, Runner->GetFloat(TEXT("StateId")), 1.e-4f, TEXT("Idle -> Moving fires from Idle Loop")));
		}
	}

	// CovID: G3-018 - Transition priority: Critical beats Normal regardless of depth; equal priorities resolve leaf-first, then list order
	TEST_METHOD(TransitionPriority_CriticalWins_TiesLeafFirstThenListOrder)
	{
		using namespace UE::UAF::Coverage::StateTree;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* IdleSeq = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);

		enum class EVariant : uint8 { ParentCritical, LeafVsParentEqual, SameStateEqual };
		auto Winner = [&](EVariant InVariant) -> float
		{
			UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_Priority"), { TEXT("X"), TEXT("StateId") });
			FCoverageStateTree Tree = CreateStateTree(SV);
			Track(Tree.Asset);
			if (SV == nullptr || !Tree.IsValid())
			{
				return -1.0f;
			}
			UStateTreeState& Idle = Tree.Root->AddChildState(TEXT("Idle"));
			UStateTreeState& Leaf = Idle.AddChildState(TEXT("IdleLoop"));
			UStateTreeState& TargetA = Tree.Root->AddChildState(TEXT("A"));
			UStateTreeState& TargetB = Tree.Root->AddChildState(TEXT("B"));
			AddAnimationTask(Idle, IdleSeq, 0.0f);
			AddSetFloatTask(Leaf, SV, TEXT("StateId"), 1.0f);
			AddSetFloatTask(TargetA, SV, TEXT("StateId"), 2.0f);
			AddSetFloatTask(TargetB, SV, TEXT("StateId"), 3.0f);
			const UE::StateTree::EComparisonOperator Op = UE::StateTree::EComparisonOperator::Greater;
			switch (InVariant)
			{
			case EVariant::ParentCritical:
				AddFloatCompare(AddTransition(Leaf, EStateTreeTransitionTrigger::OnTick, &TargetA, EStateTreeTransitionPriority::Normal).Conditions, Leaf, SV, TEXT("X"), Op, 0.5);
				AddFloatCompare(AddTransition(Idle, EStateTreeTransitionTrigger::OnTick, &TargetB, EStateTreeTransitionPriority::Critical).Conditions, Idle, SV, TEXT("X"), Op, 0.5);
				break;
			case EVariant::LeafVsParentEqual:
				AddFloatCompare(AddTransition(Leaf, EStateTreeTransitionTrigger::OnTick, &TargetA, EStateTreeTransitionPriority::Normal).Conditions, Leaf, SV, TEXT("X"), Op, 0.5);
				AddFloatCompare(AddTransition(Idle, EStateTreeTransitionTrigger::OnTick, &TargetB, EStateTreeTransitionPriority::Normal).Conditions, Idle, SV, TEXT("X"), Op, 0.5);
				break;
			case EVariant::SameStateEqual:
				AddFloatCompare(AddTransition(Leaf, EStateTreeTransitionTrigger::OnTick, &TargetB, EStateTreeTransitionPriority::Normal).Conditions, Leaf, SV, TEXT("X"), Op, 0.5);
				AddFloatCompare(AddTransition(Leaf, EStateTreeTransitionTrigger::OnTick, &TargetA, EStateTreeTransitionPriority::Normal).Conditions, Leaf, SV, TEXT("X"), Op, 0.5);
				break;
			}
			TUniquePtr<FCoverageRunner> Runner;
			if (!Launch(Tree, SV, Mesh, Runner).IsEmpty())
			{
				return -1.0f;
			}
			Runner->Watch<float>(SV, TEXT("StateId"));
			Runner->Tick(Dt, 2);
			if (!FMath::IsNearlyEqual(Runner->GetFloat(TEXT("StateId")), 1.0f))
			{
				return -2.0f;
			}
			Runner->Set<float>(SV, TEXT("X"), 1.0f);
			Runner->Tick(Dt);
			return Runner->GetFloat(TEXT("StateId"));
		};

		ASSERT_THAT(IsNear(3.0f, Winner(EVariant::ParentCritical), 1.e-4f, TEXT("Critical on the parent beats Normal on the leaf")));
		ASSERT_THAT(IsNear(2.0f, Winner(EVariant::LeafVsParentEqual), 1.e-4f, TEXT("Equal priority: transitions are visited leaf to root, leaf wins")));
		ASSERT_THAT(IsNear(3.0f, Winner(EVariant::SameStateEqual), 1.e-4f, TEXT("Equal priority on one state: first in the list wins")));
	}

	// CovID: G3-019 - Transition Delay + Random Variance: fire time in [Delay - Var, Delay + Var], re-rolled per entry
	TEST_METHOD(TransitionDelay_RandomVariance_RerolledPerEntry)
	{
		using namespace UE::UAF::Coverage::StateTree;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* IdleSeq = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);

		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_Delay"), { TEXT("Go"), TEXT("StateId") });
		ASSERT_THAT(IsNotNull(SV));
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& A = Tree.Root->AddChildState(TEXT("A"));
		UStateTreeState& B = Tree.Root->AddChildState(TEXT("B"));
		AddAnimationTask(*Tree.Root, IdleSeq, 0.0f);
		AddSetFloatTask(A, SV, TEXT("StateId"), 1.0f);
		FStateTreeTransition& AToB = AddTransition(A, EStateTreeTransitionTrigger::OnTick, &B);
		AToB.bDelayTransition = true;
		AToB.DelayDuration = 1.0f;
		AToB.DelayRandomVariance = 0.5f;
		AddFloatCompare(AToB.Conditions, A, SV, TEXT("Go"), UE::StateTree::EComparisonOperator::Greater, 0.5);
		AddSetFloatTask(B, SV, TEXT("StateId"), 2.0f);
		AddTransition(B, EStateTreeTransitionTrigger::OnTick, &A);

		constexpr float StepDt = 1.0f / 60.0f;
		{
			TUniquePtr<FCoverageRunner> Runner;
			ASSERT_THAT(AreEqual(FString(), Launch(Tree, SV, Mesh, Runner)));
			Runner->Watch<float>(SV, TEXT("StateId"));
			Runner->Set<float>(SV, TEXT("Go"), 1.0f);
			TArray<float> Durations;
			float TimeInA = 0.0f;
			float Previous = 0.0f;
			for (int32 Frame = 0; Frame < 2400 && Durations.Num() < 15; ++Frame)
			{
				Runner->Tick(StepDt);
				const float State = Runner->GetFloat(TEXT("StateId"));
				if (FMath::IsNearlyEqual(State, 1.0f))
				{
					TimeInA += StepDt;
				}
				else if (FMath::IsNearlyEqual(State, 2.0f) && FMath::IsNearlyEqual(Previous, 1.0f))
				{
					Durations.Add(TimeInA);
					TimeInA = 0.0f;
				}
				Previous = State;
			}
			ASSERT_THAT(IsTrue(Durations.Num() >= 15, *FString::Printf(TEXT("Delayed transition cycled %d times"), Durations.Num())));
			float Min = TNumericLimits<float>::Max();
			float Max = 0.0f;
			for (const float Duration : Durations)
			{
				ASSERT_THAT(IsTrue(Duration >= 0.5f - 3.0f * StepDt && Duration <= 1.5f + 3.0f * StepDt, *FString::Printf(TEXT("Delay %.3f s outside [0.5, 1.5]"), Duration)));
				Min = FMath::Min(Min, Duration);
				Max = FMath::Max(Max, Duration);
			}
			ASSERT_THAT(IsTrue(Max - Min > 0.1f, *FString::Printf(TEXT("Delay re-rolls per entry (min %.3f max %.3f)"), Min, Max)));
		}

		// Dropping the condition while the delay is pending: the State Tree runtime does not re-test conditions when a
		// delayed transition expires (FStateTreeExecutionContext::TriggerTransitions, ExpiredTransitionsDelayed), so it
		// still fires. Docs mismatch: the plan row (DOC-128/DOC-392) expects the pending transition to be cancelled.
		{
			TUniquePtr<FCoverageRunner> Runner;
			ASSERT_THAT(AreEqual(FString(), Launch(Tree, SV, Mesh, Runner)));
			Runner->Watch<float>(SV, TEXT("StateId"));
			Runner->Tick(StepDt, 2);
			Runner->Set<float>(SV, TEXT("Go"), 1.0f);
			Runner->Tick(StepDt, 6);
			Runner->Set<float>(SV, TEXT("Go"), 0.0f);
			bool bEnteredB = false;
			for (int32 Frame = 0; Frame < 120; ++Frame)
			{
				Runner->Tick(StepDt);
				bEnteredB |= FMath::IsNearlyEqual(Runner->GetFloat(TEXT("StateId")), 2.0f);
			}
			ASSERT_THAT(IsTrue(bEnteredB, TEXT("A pending delayed transition fires even after its condition dropped")));
			ASSERT_THAT(IsNear(1.0f, Runner->GetFloat(TEXT("StateId")), 1.e-4f, TEXT("Back in A with the condition false: no new delay starts")));
		}
	}

	// CovID: G3-023 - The UAF Animation task's Default Transition Blend is the inter-state blend
	TEST_METHOD(AnimationTask_DefaultTransitionBlendDrivesStateBlend)
	{
		using namespace UE::UAF::Coverage::StateTree;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		FSkeletalMeshEngineData& EngineData = Mesh->GetPartial<FSkeletalMeshEngineData>();
		UAnimSequence* SeqA = MakeMarkerSequence(EngineData.GetSkeleton(), 2.0f, 0.0f, true);
		UAnimSequence* SeqB = MakeMarkerSequence(EngineData.GetSkeleton(), 2.0f, 1.0f, true);

		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_TaskBlend"), { TEXT("Go") });
		ASSERT_THAT(IsNotNull(SV));
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& A = Tree.Root->AddChildState(TEXT("A"));
		UStateTreeState& B = Tree.Root->AddChildState(TEXT("B"));
		AddAnimationTask(A, SeqA, 0.0f);
		AddFloatCompare(AddTransition(A, EStateTreeTransitionTrigger::OnTick, &B).Conditions, A, SV, TEXT("Go"), UE::StateTree::EComparisonOperator::Greater, 0.5);
		AddAnimationTask(B, SeqB, /*BlendTime=*/0.4f);

		TUniquePtr<FCoverageRunner> Runner;
		ASSERT_THAT(AreEqual(FString(), Launch(Tree, SV, Mesh, Runner)));
		constexpr float StepDt = 0.05f;
		Runner->Tick(StepDt, 2);
		ASSERT_THAT(IsNear(0.0f, Runner->ReadMarkerOr(-1.0f), 1.e-3f));
		Runner->Set<float>(SV, TEXT("Go"), 1.0f);
		TArray<float> Weights;
		for (int32 Frame = 0; Frame < 12; ++Frame)
		{
			Runner->Tick(StepDt);
			Weights.Add(Runner->ReadMarkerOr(-1.0f));
		}
		for (int32 Index = 1; Index < Weights.Num(); ++Index)
		{
			ASSERT_THAT(IsTrue(Weights[Index] >= Weights[Index - 1] - 1.e-4f, TEXT("Blend weight ramps monotonically")));
		}
		ASSERT_THAT(IsTrue(Weights[1] > 0.05f && Weights[1] < 0.6f, *FString::Printf(TEXT("Mid-blend 0.1 s into a 0.4 s blend: %.3f"), Weights[1])));
		ASSERT_THAT(IsTrue(Weights[3] > 0.4f && Weights[3] < 1.0f, *FString::Printf(TEXT("Still blending at 0.2 s: %.3f"), Weights[3])));
		ASSERT_THAT(IsTrue(Weights[9] > 0.99f, *FString::Printf(TEXT("Blend complete by 0.5 s: %.3f"), Weights[9])));
	}

	// CovID: G3-024 - The UAF Animation task never completes: On State Completed never fires; the clip holds its last frame
	TEST_METHOD(AnimationTask_NeverCompletes)
	{
		using namespace UE::UAF::Coverage::StateTree;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* OneShot = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 0.5f, 1.0f, /*bLoop=*/false);

		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_NeverCompletes"), { TEXT("StateId") });
		ASSERT_THAT(IsNotNull(SV));
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& Play = Tree.Root->AddChildState(TEXT("Play"));
		UStateTreeState& Done = Tree.Root->AddChildState(TEXT("Done"));
		AddAnimationTask(Play, OneShot, 0.0f, UE::UAF::EAnimAssetLoopMode::Auto);
		AddTransition(Play, EStateTreeTransitionTrigger::OnStateCompleted, &Done);
		AddSetFloatTask(Done, SV, TEXT("StateId"), 2.0f);

		TUniquePtr<FCoverageRunner> Runner;
		ASSERT_THAT(AreEqual(FString(), Launch(Tree, SV, Mesh, Runner)));
		Runner->Watch<float>(SV, TEXT("StateId"));
		for (int32 Frame = 0; Frame < 45; ++Frame)
		{
			Runner->Tick(Dt);
			ASSERT_THAT(IsNear(0.0f, Runner->GetFloat(TEXT("StateId")), 1.e-4f, TEXT("On State Completed never fires")));
		}
		ASSERT_THAT(IsNear(1.0f, Runner->ReadMarkerOr(-1.0f), 1.e-3f, TEXT("The one-shot clip is still the output")));
		ASSERT_THAT(IsNear(0.5f, Runner->ReadTimeOr(-1.0f), 0.02f, TEXT("Holding the last frame after 3x the clip length")));
	}

	// CovID: G3-025 - Leaving a state does not stop its animation: the next state (no animation task) plays over it
	TEST_METHOD(LeavingState_DoesNotStopAnimation)
	{
		using namespace UE::UAF::Coverage::StateTree;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* SeqA = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 3.0f, 1.0f, true);

		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_LeaveState"), { TEXT("Go"), TEXT("StateId") });
		ASSERT_THAT(IsNotNull(SV));
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& A = Tree.Root->AddChildState(TEXT("A"));
		UStateTreeState& B = Tree.Root->AddChildState(TEXT("B"));
		AddAnimationTask(A, SeqA, 0.0f);
		AddSetFloatTask(A, SV, TEXT("StateId"), 1.0f);
		AddFloatCompare(AddTransition(A, EStateTreeTransitionTrigger::OnTick, &B).Conditions, A, SV, TEXT("Go"), UE::StateTree::EComparisonOperator::Greater, 0.5);
		AddSetFloatTask(B, SV, TEXT("StateId"), 2.0f);

		TUniquePtr<FCoverageRunner> Runner;
		ASSERT_THAT(AreEqual(FString(), Launch(Tree, SV, Mesh, Runner)));
		Runner->Watch<float>(SV, TEXT("StateId"));
		Runner->Tick(Dt, 3);
		Runner->Set<float>(SV, TEXT("Go"), 1.0f);
		Runner->Tick(Dt);
		ASSERT_THAT(IsNear(2.0f, Runner->GetFloat(TEXT("StateId")), 1.e-4f, TEXT("B entered")));
		const float TimeAtExit = Runner->ReadTimeOr(-1.0f);
		Runner->Tick(Dt, 10);
		ASSERT_THAT(IsNear(1.0f, Runner->ReadMarkerOr(-1.0f), 1.e-3f, TEXT("Previous clip still the output (no T-pose / null pose)")));
		ASSERT_THAT(IsNear(TimeAtExit + 10.0f * Dt, Runner->ReadTimeOr(-1.0f), 0.01f, TEXT("Previous clip keeps playing under the new state")));
	}

	// CovID: G3-027 - Tasks run in list order: a Set Variable after the animation task is not seen by its chooser
	TEST_METHOD(TasksRunInListOrder_ChooserSeesOldValue)
	{
		using namespace UE::UAF::Coverage::StateTree;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		FSkeletalMeshEngineData& EngineData = Mesh->GetPartial<FSkeletalMeshEngineData>();
		UAnimSequence* WalkSeq = MakeMarkerSequence(EngineData.GetSkeleton(), 1.0f, 1.0f, true);
		UAnimSequence* RunSeq = MakeMarkerSequence(EngineData.GetSkeleton(), 1.0f, 2.0f, true);

		auto Picked = [&](bool bSetVariableFirst) -> float
		{
			UUAFSharedVariables* SV = Track(CreateSharedVariables(bSetVariableFirst ? TEXT("SV_CovST_OrderSetFirst") : TEXT("SV_CovST_OrderAnimFirst")));
			if (SV == nullptr || !AddVar(SV, TEXT("Gait"), GaitType(), TEXT("Walk")))
			{
				return -1.0f;
			}
			UUAFRigVMAssetLibrary::RecompileVM(SV);

			UUAFAnimChooserTable* Chooser = NewChooserTable();
			AddAssetRow(Chooser, WalkSeq);
			AddAssetRow(Chooser, RunSeq);
			FEnumColumn& Column = AddColumn<FEnumColumn>(Chooser);
			Column.InputValue = MakeAnimParam<FEnumAnimProperty>(SV, TEXT("Gait"));
			Column.RowValues = { EnumCell(EUAFGait::Walk), EnumCell(EUAFGait::Run) };

			FCoverageStateTree Tree = CreateStateTree(SV);
			Track(Tree.Asset);
			if (!Tree.IsValid())
			{
				return -1.0f;
			}
			UStateTreeState& S = Tree.Root->AddChildState(TEXT("Loop"));
			if (bSetVariableFirst)
			{
				AddSetGaitTask(S, SV, TEXT("Gait"), EUAFGait::Run);
				AddAnimNodeTask(S, MakeChooserPlayerDesc(Chooser, EUAFChooserEvaluationFrequency::OnCreate, 0.0f), 0.0f);
			}
			else
			{
				AddAnimNodeTask(S, MakeChooserPlayerDesc(Chooser, EUAFChooserEvaluationFrequency::OnCreate, 0.0f), 0.0f);
				AddSetGaitTask(S, SV, TEXT("Gait"), EUAFGait::Run);
			}
			TUniquePtr<FCoverageRunner> Runner;
			if (!Launch(Tree, SV, Mesh, Runner).IsEmpty())
			{
				return -1.0f;
			}
			Runner->Tick(Dt, 3);
			return Runner->ReadMarkerOr(-1.0f);
		};

		ASSERT_THAT(IsNear(1.0f, Picked(false), 1.e-3f, TEXT("[Animation, Set Gait=Run]: the chooser sees Walk")));
		ASSERT_THAT(IsNear(2.0f, Picked(true), 1.e-3f, TEXT("[Set Gait=Run, Animation]: the chooser sees Run")));
	}

	// CovID: G3-028 - UAF Set Variable task timings: On Enter / On Tick / On Exit write; On Completed never (animation task never completes)
	TEST_METHOD(SetVariableTask_CallFrequencies)
	{
		using namespace UE::UAF::Coverage::StateTree;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* Seq = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);

		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_SetVarTimings"), { TEXT("Leave"), TEXT("EnterW"), TEXT("TickW"), TEXT("CompletedW"), TEXT("ExitW") });
		ASSERT_THAT(IsNotNull(SV));
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& S = Tree.Root->AddChildState(TEXT("S"));
		UStateTreeState& T = Tree.Root->AddChildState(TEXT("T"));
		AddAnimationTask(S, Seq, 0.0f);
		AddSetFloatTask(S, SV, TEXT("EnterW"), 1.0f, EStateTreeFunctionCallFrequency::OnEnter);
		AddSetFloatTask(S, SV, TEXT("TickW"), 1.0f, EStateTreeFunctionCallFrequency::OnTick);
		AddSetFloatTask(S, SV, TEXT("CompletedW"), 1.0f, EStateTreeFunctionCallFrequency::OnCompleted);
		AddSetFloatTask(S, SV, TEXT("ExitW"), 1.0f, EStateTreeFunctionCallFrequency::OnExit);
		AddFloatCompare(AddTransition(S, EStateTreeTransitionTrigger::OnTick, &T).Conditions, S, SV, TEXT("Leave"), UE::StateTree::EComparisonOperator::Greater, 0.5);
		// T keeps running (a task-less state completes at once and the tree would restart into S)
		AddSetFloatTask(T, SV, TEXT("Leave"), 1.0f);

		TUniquePtr<FCoverageRunner> Runner;
		ASSERT_THAT(AreEqual(FString(), Launch(Tree, SV, Mesh, Runner)));
		const TCHAR* Names[] = { TEXT("EnterW"), TEXT("TickW"), TEXT("CompletedW"), TEXT("ExitW") };
		for (const TCHAR* Name : Names)
		{
			Runner->Watch<float>(SV, Name);
		}
		int32 Counts[4] = { 0, 0, 0, 0 };
		FString Trace;
		auto Step = [&](bool bLeave)
		{
			for (const TCHAR* Name : Names)
			{
				Runner->Set<float>(SV, Name, 0.0f);
			}
			if (bLeave)
			{
				Runner->Set<float>(SV, TEXT("Leave"), 1.0f);
			}
			Runner->Tick(Dt);
			for (int32 Index = 0; Index < 4; ++Index)
			{
				Counts[Index] += FMath::IsNearlyEqual(Runner->GetFloat(Names[Index]), 1.0f) ? 1 : 0;
				Trace += FString::Printf(TEXT("%.0f"), Runner->GetFloat(Names[Index]));
			}
			Trace += TEXT(" ");
		};
		// Frames 1-5 in S (frame 1 enters), frame 6 leaves to T, frames 7-8 in T
		for (int32 Frame = 0; Frame < 5; ++Frame)
		{
			Step(false);
		}
		Step(true);
		Step(false);
		Step(false);

		TestRunner->AddInfo(TEXT("Set Variable writes per frame (Enter Tick Completed Exit): ") + Trace);
		ASSERT_THAT(AreEqual(FString(), Runner->MissedWatches(), TEXT("Every frame was read")));
		ASSERT_THAT(AreEqual(1, Counts[0], *(TEXT("On Enter writes once: ") + Trace)));
		// On Tick runs on every tick the state is active, including the entry frame and the frame it exits on (frames 1-6)
		ASSERT_THAT(AreEqual(6, Counts[1], *FString::Printf(TEXT("On Tick writes once per active tick (got %d): %s"), Counts[1], *Trace)));
		ASSERT_THAT(AreEqual(0, Counts[2], TEXT("On Completed never writes alongside an animation task")));
		ASSERT_THAT(AreEqual(1, Counts[3], TEXT("On Exit writes once")));
	}

	// UE-406465 - The UAF compile checks a UAF Set Variable task's target the way it checks a write binding's: a provider the
	// tree has no Shared Variables entry for, a removed variable and an Input variable are reported. The State Tree compile
	// rejects a task with no variable selected.
	TEST_METHOD(SetVariableTask_CompileChecksTarget)
	{
		using namespace UE::UAF::Coverage::StateTree;

		// Under automation the UAF compile logs these at Verbose (Warning otherwise), so they are suppressed test-wide and
		// counted per compile. Captures take every verbosity: an expected message reaches output devices below its verbosity.
		const TCHAR* MissingEntryWarning = UE::UAF::Coverage::MissingSharedVariablesEntryWarning;
		const TCHAR* RemovedVariableWarning = TEXT("Bound variable no longer exists");
		// CL 60931157 adds Parameter variables to this text, so the needle starts after the scope.
		const TCHAR* InputVariableWarning = TEXT("variables are read-only inside UAF; choose");
		TestRunner->AddExpectedMessagePlain(MissingEntryWarning, EAutomationExpectedMessageFlags::Contains, -1);
		TestRunner->AddExpectedMessagePlain(RemovedVariableWarning, EAutomationExpectedMessageFlags::Contains, -1);
		TestRunner->AddExpectedMessagePlain(InputVariableWarning, EAutomationExpectedMessageFlags::Contains, -1);

		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_SetVarTarget"), { TEXT("StateId"), TEXT("Removed") });
		ASSERT_THAT(IsNotNull(SV));
		ASSERT_THAT(IsTrue(AddVar(SV, TEXT("GameplayInput"), FAnimNextParamType::GetType<float>(), TEXT("0.0"), EUAFVariableScope::Input)));
		UUAFRigVMAssetLibrary::RecompileVM(SV);

		// A tree whose only task writes InVariable of SV; bInImport gives the tree a Shared Variables entry for SV
		auto MakeTree = [&](bool bInImport, FName InVariable)
		{
			FCoverageStateTree Tree = CreateStateTree(bInImport ? SV : nullptr);
			Track(Tree.Asset);
			if (Tree.IsValid())
			{
				AddSetFloatTask(Tree.Root->AddChildState(TEXT("S")), SV, InVariable, 1.0f);
			}
			return Tree;
		};
		auto CountCompileWarnings = [](const FCoverageStateTree& InTree, const TCHAR* InWarning)
		{
			UE::UAF::Coverage::FLogCapture Capture(NAME_None, ELogVerbosity::VeryVerbose);
			CompileStateTree(InTree);
			return Capture.CountContaining(InWarning);
		};

		FCoverageStateTree Imported = MakeTree(true, TEXT("StateId"));
		ASSERT_THAT(IsTrue(Imported.IsValid()));
		ASSERT_THAT(AreEqual(0, CountCompileWarnings(Imported, MissingEntryWarning)));
		ASSERT_THAT(IsTrue(UUAFRigVMAssetLibrary::GetCompilationState(Imported.Asset) == EAnimNextRigVMAssetState::CompiledWithSuccess, TEXT("Control: a valid target compiles cleanly")));

		FCoverageStateTree NotImported = MakeTree(false, TEXT("StateId"));
		ASSERT_THAT(IsTrue(NotImported.IsValid()));
		ASSERT_THAT(AreEqual(1, CountCompileWarnings(NotImported, MissingEntryWarning), TEXT("A target in a provider the tree does not import is reported")));
		ASSERT_THAT(IsTrue(UUAFRigVMAssetLibrary::GetCompilationState(NotImported.Asset) == EAnimNextRigVMAssetState::CompiledWithWarnings));

		FCoverageStateTree InputTarget = MakeTree(true, TEXT("GameplayInput"));
		ASSERT_THAT(IsTrue(InputTarget.IsValid()));
		ASSERT_THAT(AreEqual(1, CountCompileWarnings(InputTarget, InputVariableWarning), TEXT("An Input variable target is reported")));

		FCoverageStateTree RemovedTarget = MakeTree(true, TEXT("Removed"));
		ASSERT_THAT(IsTrue(RemovedTarget.IsValid()));
		ASSERT_THAT(IsTrue(UUAFRigVMAssetLibrary::RemoveEntry(SV, UAFTestsUtilities::FindEntryByName(SV, TEXT("Removed")), false, false)));
		UUAFRigVMAssetLibrary::RecompileVM(SV);
		ASSERT_THAT(AreEqual(1, CountCompileWarnings(RemovedTarget, RemovedVariableWarning), TEXT("A removed variable target is reported")));

		// No variable selected: the State Tree compile fails, so the task can't fail every time it runs
		FCoverageStateTree NoTarget = CreateStateTree(SV);
		Track(NoTarget.Asset);
		ASSERT_THAT(IsTrue(NoTarget.IsValid()));
		UStateTreeState& NoTargetState = NoTarget.Root->AddChildState(TEXT("S"));
		AddEditorNode(NoTargetState.Tasks, &NoTargetState, FUAFStateTreeSetVariableTask::StaticStruct());
		const TCHAR* NoVariableError = TEXT("No variable is selected to write");
		TestRunner->AddExpectedError(NoVariableError, EAutomationExpectedErrorFlags::Contains, -1);
		TestRunner->AddExpectedError(TEXT("Failed to compile 'StateTree"), EAutomationExpectedErrorFlags::Contains, -1);
		FString Log;
		ASSERT_THAT(IsFalse(CompileInnerStateTree(NoTarget, Log), TEXT("A Set Variable task with no variable fails the compile")));
		ASSERT_THAT(IsTrue(Log.Contains(NoVariableError), *Log));
	}

	// UE-406465 - A UAF Set Variable task whose value was set up for an older type of its variable is updated when the tree
	// compiles, instead of failing every write with a type mismatch.
	TEST_METHOD(SetVariableTask_StaleValueTypeUpdatedOnCompile)
	{
		using namespace UE::UAF::Coverage::StateTree;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* Seq = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);
		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_SetVarStale"), { TEXT("StateId") });
		ASSERT_THAT(IsNotNull(SV));
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& WriteState = Tree.Root->AddChildState(TEXT("Write"));
		AddAnimationTask(WriteState, Seq, 0.0f);
		// StateId is a float, but the task's value is still a vector, as if StateId was a vector when the task was set up.
		// The write can't convert a vector to a float, so it only succeeds once the compile updates the value.
		FStateTreeEditorNode& Task = AddSetFloatTask(WriteState, SV, TEXT("StateId"), 0.0f, EStateTreeFunctionCallFrequency::OnTick);
		FInstancedPropertyBag& Value = Task.Instance.GetMutable<FUAFStateTreeSetVariableTaskInstanceData>().Value;
		Value.Reset();
		Value.AddProperty(TEXT("StateId"), EPropertyBagPropertyType::Struct, TBaseStructure<FVector>::Get());

		// The update runs before the target check, which would otherwise report a vector value for a float variable.
		TUniquePtr<FCoverageRunner> Runner;
		{
			UE::UAF::Coverage::FLogCapture Capture(NAME_None, ELogVerbosity::VeryVerbose);
			ASSERT_THAT(AreEqual(FString(), Launch(Tree, SV, Mesh, Runner)));
			ASSERT_THAT(AreEqual(0, Capture.CountContaining(TEXT("writing 'StateId'")), TEXT("The compile doesn't report the task's target")));
		}
		const FPropertyBagPropertyDesc* Desc = Value.FindPropertyDescByName(TEXT("StateId"));
		ASSERT_THAT(IsTrue(Value.GetNumPropertiesInBag() == 1 && Desc && Desc->ValueType == EPropertyBagPropertyType::Float, TEXT("The compile updates the task's value to the variable's type")));

		// The task writes the default value, 0, on every tick.
		Runner->Watch<float>(SV, TEXT("StateId"));
		Runner->Set<float>(SV, TEXT("StateId"), 5.0f);
		Runner->Tick(Dt, 2);
		ASSERT_THAT(IsNear(0.0f, Runner->GetFloat(TEXT("StateId")), 1.e-4f, TEXT("The write succeeds")));
	}

	// UE-406465 - A UAF Set Variable task that writes the tree's own variable is updated to that variable's new type by the
	// first compile after the type changes.
	TEST_METHOD(SetVariableTask_OwnVariableTypeChangeUpdatedOnFirstCompile)
	{
		using namespace UE::UAF::Coverage::StateTree;

		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_SetVarOwn"), { TEXT("StateId") });
		ASSERT_THAT(IsNotNull(SV));
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		ASSERT_THAT(IsTrue(AddVar(Tree.Asset, TEXT("OwnValue"), FAnimNextParamType::GetType<float>(), TEXT("0.0"))));
		UStateTreeState& WriteState = Tree.Root->AddChildState(TEXT("Write"));
		FStateTreeEditorNode& Task = AddSetFloatTask(WriteState, Tree.Asset, TEXT("OwnValue"), 1.0f);
		const FInstancedPropertyBag& Value = Task.Instance.Get<FUAFStateTreeSetVariableTaskInstanceData>().Value;
		CompileStateTree(Tree);

		// Change the type without a compile, so the compile below is the first one to see it.
		UUAFRigVMAssetEditorData* EditorData = UE::UAF::UncookedOnly::FUtils::GetEditorData(Tree.Asset);
		ASSERT_THAT(IsNotNull(EditorData));
		IUAFRigVMVariableInterface* Variable = Cast<IUAFRigVMVariableInterface>(EditorData->FindEntry(TEXT("OwnValue")));
		ASSERT_THAT(IsNotNull(Variable));
		IRigVMClientHost* ClientHost = CastChecked<IRigVMClientHost>(EditorData);
		const bool bWasAutoRecompile = ClientHost->GetAutoVMRecompile();
		ClientHost->SetAutoVMRecompile(false);
		const bool bTypeChanged = Variable->SetType(FAnimNextParamType::GetType<FVector>(), false);
		ClientHost->SetAutoVMRecompile(bWasAutoRecompile);
		ASSERT_THAT(IsTrue(bTypeChanged));

		// The update runs before the target check, which would otherwise report a float value for a vector variable.
		UE::UAF::Coverage::FLogCapture Capture(NAME_None, ELogVerbosity::VeryVerbose);
		CompileStateTree(Tree);
		const FPropertyBagPropertyDesc* Desc = Value.FindPropertyDescByName(TEXT("OwnValue"));
		ASSERT_THAT(IsTrue(Desc && Desc->ValueType == EPropertyBagPropertyType::Struct && Desc->ValueTypeObject == TBaseStructure<FVector>::Get(),
			TEXT("The first compile updates the task's value to the new type")));
		ASSERT_THAT(AreEqual(0, Capture.CountContaining(TEXT("writing 'OwnValue'")), TEXT("The compile doesn't report the task's target")));
	}

	// UE-406465 - The compile's update of a UAF Set Variable task's value joins the edit that made the value stale.
	// Undoing a variable's type change brings the old value back, instead of converting the updated value a second time.
	TEST_METHOD(SetVariableTask_ValueUpdateIsUndone)
	{
		CheckValueUpdateIsUndone(TEXT("SV_CovST_SetVarUndo"), false);
	}

	// UE-406465 - The undo of a global UAF Set Variable task's value update, whose owner is the State Tree editor data.
	TEST_METHOD(SetVariableTask_GlobalTaskValueUpdateIsUndone)
	{
		CheckValueUpdateIsUndone(TEXT("SV_CovST_SetVarGlobalUndo"), true);
	}

	// UE-406465 - A compile leaves a UAF Set Variable task's value alone when it already fits its variable.
	// Rebuilding it would modify the state and dirty the asset on every compile.
	TEST_METHOD(SetVariableTask_CompileLeavesFittingValueAlone)
	{
		using namespace UE::UAF::Coverage::StateTree;

		TestRunner->AddExpectedMessagePlain(UE::UAF::Coverage::MissingSharedVariablesEntryWarning, EAutomationExpectedMessageFlags::Contains, -1);

		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_SetVarFitting"), { TEXT("Weight") });
		ASSERT_THAT(IsNotNull(SV));
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		// One task writes a Shared Variables float, and one writes a native struct float, whose metadata is compared too.
		UStateTreeState& WriteState = Tree.Root->AddChildState(TEXT("Write"));
		AddSetFloatTask(WriteState, SV, TEXT("Weight"), 0.5f);
		AddSetFloatTask(WriteState, FUAFTestMetaDataVariables::StaticStruct(), TEXT("Weight"), 0.5f);
		CompileStateTree(Tree);
		auto GetValueDesc = [&WriteState](int32 InTaskIndex)
		{
			return WriteState.Tasks[InTaskIndex].Instance.Get<FUAFStateTreeSetVariableTaskInstanceData>().GetValueDesc();
		};
		ASSERT_THAT(IsTrue(HasWeightClampMin(WriteState.Tasks[1].Instance.Get<FUAFStateTreeSetVariableTaskInstanceData>().Value), TEXT("Control: the first compile copies the native metadata")));
		const FGuid SVValueID = GetValueDesc(0)->ID;
		const FGuid NativeValueID = GetValueDesc(1)->ID;

		// The update the compile makes, on copies, so a rebuild can't change the tree.
		// The update is checked directly, because other compile steps also add the state to an open transaction.
		FUAFStateTreeSetVariableTaskInstanceData SVCopy = WriteState.Tasks[0].Instance.Get<FUAFStateTreeSetVariableTaskInstanceData>();
		FUAFStateTreeSetVariableTaskInstanceData NativeCopy = WriteState.Tasks[1].Instance.Get<FUAFStateTreeSetVariableTaskInstanceData>();
		const FProperty* NativeProperty = FUAFTestMetaDataVariables::StaticStruct()->FindPropertyByName(TEXT("Weight"));
		const FAnimNextParamType FloatType = FAnimNextParamType::GetType<float>();
		ASSERT_THAT(IsFalse(FUAFStateTreeSetVariableTask::UpdateValueToVariable(SVCopy, FloatType, FUAFStateTreeSetVariableTask::EValueUpdate::ConvertValue, nullptr),
			TEXT("A Shared Variables value that fits isn't rebuilt")));
		ASSERT_THAT(IsFalse(FUAFStateTreeSetVariableTask::UpdateValueToVariable(NativeCopy, FloatType, FUAFStateTreeSetVariableTask::EValueUpdate::ConvertValue, NativeProperty),
			TEXT("A native value that fits, with its metadata, isn't rebuilt")));

		CompileStateTree(Tree);
		ASSERT_THAT(IsTrue(GetValueDesc(0)->ID == SVValueID && GetValueDesc(1)->ID == NativeValueID, TEXT("The second compile keeps both values")));
	}

	// UE-406465 - Updating a UAF Set Variable task's class value to a new base class drops a class that isn't a child of it.
	// The property bag copies a class value unchecked, so the task would write a class its variable can't hold.
	TEST_METHOD(SetVariableTask_ClassValueOutsideNewBaseIsReset)
	{
		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_SetVarClass"), { TEXT("Target") });
		ASSERT_THAT(IsNotNull(SV));
		// The value was set up when Target held Actor classes, and holds the Pawn class.
		FUAFStateTreeSetVariableTaskInstanceData ActorValue;
		ActorValue.Variable = FAnimNextVariableReference::FromName(TEXT("Target"), SV);
		ActorValue.Value.AddProperty(TEXT("Target"), EPropertyBagPropertyType::Class, AActor::StaticClass());
		ASSERT_THAT(IsTrue(ActorValue.Value.SetValueClass(TEXT("Target"), APawn::StaticClass()) == EPropertyBagResult::Success));

		// Updates a copy of the value to a variable holding InBaseClass, and returns the class it then holds.
		auto UpdateToBaseClass = [&ActorValue](UClass* InBaseClass) -> UClass*
		{
			FUAFStateTreeSetVariableTaskInstanceData Updated = ActorValue;
			const FAnimNextParamType ClassType(FAnimNextParamType::EValueType::Class, FAnimNextParamType::EContainerType::None, InBaseClass);
			FUAFStateTreeSetVariableTask::UpdateValueToVariable(Updated, ClassType, FUAFStateTreeSetVariableTask::EValueUpdate::ConvertValue, nullptr);
			const TValueOrError<UClass*, EPropertyBagResult> Class = Updated.Value.GetValueClass(TEXT("Target"));
			return Class.HasValue() ? Class.GetValue() : nullptr;
		};
		ASSERT_THAT(IsTrue(UpdateToBaseClass(UObject::StaticClass()) == APawn::StaticClass(), TEXT("Control: a wider base class keeps the class")));
		ASSERT_THAT(IsNull(UpdateToBaseClass(UActorComponent::StaticClass()), TEXT("A base class the old one isn't a child of drops the class")));
	}

	// UE-406465 - The compile reports a UAF Set Variable task whose value isn't set up.
	// Setting up a default value would make the task write a value nobody chose.
	TEST_METHOD(SetVariableTask_CompileReportsMissingValue)
	{
		using namespace UE::UAF::Coverage::StateTree;

		const TCHAR* NoValueError = TEXT("The value to write is not set up");
		TestRunner->AddExpectedError(NoValueError, EAutomationExpectedErrorFlags::Contains, -1);
		TestRunner->AddExpectedError(TEXT("Failed to compile 'StateTree"), EAutomationExpectedErrorFlags::Contains, -1);

		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_SetVarNoValue"), { TEXT("StateId") });
		ASSERT_THAT(IsNotNull(SV));
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		FStateTreeEditorNode& Task = AddSetFloatTask(Tree.Root->AddChildState(TEXT("Write")), SV, TEXT("StateId"), 1.0f);
		const FUAFStateTreeSetVariableTaskInstanceData& InstanceData = Task.Instance.Get<FUAFStateTreeSetVariableTaskInstanceData>();
		Task.Instance.GetMutable<FUAFStateTreeSetVariableTaskInstanceData>().Value.Reset();

		UE::UAF::Coverage::FLogCapture Capture(NAME_None, ELogVerbosity::VeryVerbose);
		ASSERT_THAT(IsFalse(CompileStateTree(Tree), TEXT("The tree doesn't compile")));
		ASSERT_THAT(IsTrue(Capture.CountContaining(NoValueError) > 0, TEXT("The compile says the value isn't set up")));
		ASSERT_THAT(IsNull(InstanceData.GetValueDesc(), TEXT("The compile doesn't set up a value")));
	}

	// UE-406465 - Neither compile checks a disabled UAF Set Variable task, in a state or in the global tasks.
	// The UAF compile doesn't check the tasks of a disabled state or of the states under it either, because they never run.
	TEST_METHOD(SetVariableTask_DisabledTaskOrStateIsNotChecked)
	{
		using namespace UE::UAF::Coverage::StateTree;

		const TCHAR* MissingEntryWarning = UE::UAF::Coverage::MissingSharedVariablesEntryWarning;
		TestRunner->AddExpectedMessagePlain(MissingEntryWarning, EAutomationExpectedMessageFlags::Contains, -1);

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* Seq = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);
		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_SetVarDisabled"), { TEXT("StateId") });
		UUAFSharedVariables* OrphanSV = MakeFloatSV(TEXT("SV_CovST_SetVarDisabledOrphan"), { TEXT("Unreachable") });
		ASSERT_THAT(IsNotNull(SV));
		ASSERT_THAT(IsNotNull(OrphanSV));
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));

		// Run has a disabled task with no variable and a disabled task in a provider the tree doesn't import.
		UStateTreeState& Run = Tree.Root->AddChildState(TEXT("Run"));
		AddAnimationTask(Run, Seq, 0.0f);
		FStateTreeEditorNode& NoVariableTask = AddEditorNode(Run.Tasks, &Run, FUAFStateTreeSetVariableTask::StaticStruct());
		NoVariableTask.Node.GetMutable<FStateTreeTaskBase>().bTaskEnabled = false;
		FStateTreeEditorNode& NotImportedTask = AddSetFloatTask(Run, OrphanSV, TEXT("Unreachable"), 1.0f);
		NotImportedTask.Node.GetMutable<FStateTreeTaskBase>().bTaskEnabled = false;
		// Off is a disabled state with an enabled task in the same provider.
		// OffChild is an enabled state under Off with the same task, and OffGrandChild is an enabled state under OffChild.
		UStateTreeState& Off = Tree.Root->AddChildState(TEXT("Off"));
		Off.bEnabled = false;
		AddAnimationTask(Off, Seq, 0.0f);
		AddSetFloatTask(Off, OrphanSV, TEXT("Unreachable"), 1.0f);
		UStateTreeState& OffChild = Off.AddChildState(TEXT("OffChild"));
		AddAnimationTask(OffChild, Seq, 0.0f);
		AddSetFloatTask(OffChild, OrphanSV, TEXT("Unreachable"), 1.0f);
		UStateTreeState& OffGrandChild = OffChild.AddChildState(TEXT("OffGrandChild"));
		AddAnimationTask(OffGrandChild, Seq, 0.0f);
		AddSetFloatTask(OffGrandChild, OrphanSV, TEXT("Unreachable"), 1.0f);
		// A disabled global task in the same provider.
		AddGlobalSetFloatTask(Tree, OrphanSV, TEXT("Unreachable"), 1.0f).Node.GetMutable<FStateTreeTaskBase>().bTaskEnabled = false;

		UE::UAF::Coverage::FLogCapture Capture(NAME_None, ELogVerbosity::VeryVerbose);
		ASSERT_THAT(IsTrue(CompileStateTree(Tree), TEXT("A disabled task with no variable doesn't fail the compile")));
		ASSERT_THAT(AreEqual(0, Capture.CountContaining(MissingEntryWarning), TEXT("Disabled tasks and states aren't checked")));
	}

	// UE-406465 - A UAF Set Variable task that never runs still follows a rename, so it writes the right variable once it runs again.
	// The tasks are a disabled task, a task in a disabled state, a task in a state under that state, and a disabled global task.
	TEST_METHOD(SetVariableTask_DisabledTaskOrStateFollowsRename)
	{
		using namespace UE::UAF::Coverage::StateTree;
		using namespace UE::UAF::UncookedOnly;

		const TCHAR* Variables[] = { TEXT("DisabledTask"), TEXT("OffState"), TEXT("OffChildState"), TEXT("DisabledGlobal") };
		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_SetVarDisabledRename"), { Variables[0], Variables[1], Variables[2], Variables[3] });
		ASSERT_THAT(IsNotNull(SV));
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& Run = Tree.Root->AddChildState(TEXT("Run"));
		UStateTreeState& Off = Tree.Root->AddChildState(TEXT("Off"));
		Off.bEnabled = false;
		UStateTreeState& OffChild = Off.AddChildState(TEXT("OffChild"));
		AddSetFloatTask(Run, SV, Variables[0], 1.0f).Node.GetMutable<FStateTreeTaskBase>().bTaskEnabled = false;
		AddSetFloatTask(Off, SV, Variables[1], 2.0f);
		AddSetFloatTask(OffChild, SV, Variables[2], 3.0f);
		AddGlobalSetFloatTask(Tree, SV, Variables[3], 4.0f).Node.GetMutable<FStateTreeTaskBase>().bTaskEnabled = false;

		FAnimNextAssetRegistryExports Exports;
		ASSERT_THAT(IsTrue(FUtils::GetExportsOfTypeForAssetAtVersion<FAnimNextVariableReferenceData>(FAssetData(Tree.Asset), FUAFAssetRegistryDataVersion::LatestVersion, /*bLoadIfStale*/ false, Exports)));
		for (const TCHAR* Variable : Variables)
		{
			const bool bExportedAsWrite = Exports.Exports.ContainsByPredicate([Variable](const FAnimNextExport& InExport)
			{
				const FAnimNextVariableReferenceData* Data = InExport.Data.GetPtr<FAnimNextVariableReferenceData>();
				return InExport.Identifier == FName(Variable) && Data != nullptr && EnumHasAnyFlags(static_cast<EAnimNextExportedVariableFlags>(Data->Flags), EAnimNextExportedVariableFlags::Write);
			});
			ASSERT_THAT(IsTrue(bExportedAsWrite, *FString::Printf(TEXT("The task writing %s is exported as a write"), Variable)));
		}

		for (const TCHAR* Variable : Variables)
		{
			UAnimNextVariableEntry* Entry = Cast<UAnimNextVariableEntry>(UAFTestsUtilities::FindEntryByName(SV, Variable));
			ASSERT_THAT(IsNotNull(Entry));
			ASSERT_THAT(IsTrue(FUtils::RenameVariable(Entry, *(FString(Variable) + TEXT("Renamed")), true, false)));
		}

		const FStateTreeEditorNode* Tasks[] = { &Run.Tasks[0], &Off.Tasks[0], &OffChild.Tasks[0], &Tree.EditorData->GlobalTasks[0] };
		const float Values[] = { 1.0f, 2.0f, 3.0f, 4.0f };
		for (int32 Index = 0; Index < UE_ARRAY_COUNT(Tasks); ++Index)
		{
			const FName Renamed(FString(Variables[Index]) + TEXT("Renamed"));
			const FUAFStateTreeSetVariableTaskInstanceData& InstanceData = Tasks[Index]->Instance.Get<FUAFStateTreeSetVariableTaskInstanceData>();
			ASSERT_THAT(AreEqual(Renamed, InstanceData.Variable.GetName(), *FString::Printf(TEXT("The task writing %s follows the rename"), Variables[Index])));
			const TValueOrError<float, EPropertyBagResult> Value = InstanceData.Value.GetValueFloat(Renamed);
			ASSERT_THAT(IsTrue(InstanceData.Value.GetNumPropertiesInBag() == 1 && Value.HasValue(), *FString::Printf(TEXT("The value of the task writing %s follows the rename"), Variables[Index])));
			ASSERT_THAT(IsNear(Values[Index], Value.GetValue(), 1.e-4f, *FString::Printf(TEXT("The task writing %s keeps its value"), Variables[Index])));
		}
	}

	// UE-406465 - The UAF compile checks a UAF Set Variable task in a Subtree state under a disabled state.
	// A Subtree state is a root of its own, so a Linked state can run it past the disabled state.
	TEST_METHOD(SetVariableTask_SubtreeUnderDisabledStateIsChecked)
	{
		using namespace UE::UAF::Coverage::StateTree;

		const TCHAR* MissingEntryWarning = UE::UAF::Coverage::MissingSharedVariablesEntryWarning;
		TestRunner->AddExpectedMessagePlain(MissingEntryWarning, EAutomationExpectedMessageFlags::Contains, -1);

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* Seq = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);
		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_SetVarSubtree"), { TEXT("StateId") });
		UUAFSharedVariables* OrphanSV = MakeFloatSV(TEXT("SV_CovST_SetVarSubtreeOrphan"), { TEXT("Unreachable") });
		ASSERT_THAT(IsNotNull(SV));
		ASSERT_THAT(IsNotNull(OrphanSV));
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));

		// Off is disabled, and its child Sub is a Subtree state whose task writes a provider the tree doesn't import.
		// Use is a Linked state that runs Sub.
		UStateTreeState& Off = Tree.Root->AddChildState(TEXT("Off"));
		Off.bEnabled = false;
		AddAnimationTask(Off, Seq, 0.0f);
		UStateTreeState& Sub = Off.AddChildState(TEXT("Sub"), EStateTreeStateType::Subtree);
		AddAnimationTask(Sub, Seq, 0.0f);
		AddSetFloatTask(Sub, OrphanSV, TEXT("Unreachable"), 1.0f);
		UStateTreeState& Use = Tree.Root->AddChildState(TEXT("Use"), EStateTreeStateType::Linked);
		Use.SetLinkedState(Sub.GetLinkToState());

		UE::UAF::Coverage::FLogCapture Capture(NAME_None, ELogVerbosity::VeryVerbose);
		CompileStateTree(Tree);
		ASSERT_THAT(AreEqual(1, Capture.CountContaining(MissingEntryWarning), TEXT("The Subtree state's task is checked")));
	}

	// UE-406465 - A UAF Set Variable task writing a native struct's variable copies the variable's editor metadata onto its value.
	// Selecting the variable copies it, and so does the compile's update of a stale value.
	TEST_METHOD(SetVariableTask_StructVariableValueCopiesMetaData)
	{
		using namespace UE::UAF::Coverage::StateTree;

		TestRunner->AddExpectedMessagePlain(UE::UAF::Coverage::MissingSharedVariablesEntryWarning, EAutomationExpectedMessageFlags::Contains, -1);

		FCoverageStateTree Tree = CreateStateTree(nullptr);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& WriteState = Tree.Root->AddChildState(TEXT("Write"));
		FStateTreeEditorNode& Task = AddSetFloatTask(WriteState, FUAFTestMetaDataVariables::StaticStruct(), TEXT("Weight"), 0.0f);
		FInstancedPropertyBag& Value = Task.Instance.GetMutable<FUAFStateTreeSetVariableTaskInstanceData>().Value;

		SelectSetVariableTaskVariable(Task, FAnimNextVariableReference::FromName(TEXT("Weight"), FUAFTestMetaDataVariables::StaticStruct()));
		ASSERT_THAT(IsTrue(HasWeightClampMin(Value), TEXT("Selecting the variable copies its metadata")));

		// The value is an int, as if Weight was an int when the task was set up.
		Value.Reset();
		Value.AddProperty(TEXT("Weight"), EPropertyBagPropertyType::Int32);
		CompileStateTree(Tree);
		const FPropertyBagPropertyDesc* Desc = Value.FindPropertyDescByName(TEXT("Weight"));
		ASSERT_THAT(IsTrue(Desc != nullptr && Desc->ValueType == EPropertyBagPropertyType::Float, TEXT("The compile updates the value to the variable's type")));
		ASSERT_THAT(IsTrue(HasWeightClampMin(Value), TEXT("The compile's update copies the variable's metadata")));
	}

	// UE-406465 - A UAF Set Variable task's value takes its variable's editor metadata even when the value already fits.
	// Switching between two float variables named Weight keeps the value, and adds or drops the native struct's clamps.
	TEST_METHOD(SetVariableTask_SameTypeVariableRefreshesMetaData)
	{
		using namespace UE::UAF::Coverage::StateTree;

		TestRunner->AddExpectedMessagePlain(UE::UAF::Coverage::MissingSharedVariablesEntryWarning, EAutomationExpectedMessageFlags::Contains, -1);

		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_SetVarSameTypeMetaData"), { TEXT("Weight") });
		ASSERT_THAT(IsNotNull(SV));
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& WriteState = Tree.Root->AddChildState(TEXT("Write"));
		FStateTreeEditorNode& Task = AddSetFloatTask(WriteState, SV, TEXT("Weight"), 0.5f);
		FInstancedPropertyBag& Value = Task.Instance.GetMutable<FUAFStateTreeSetVariableTaskInstanceData>().Value;
		auto GetWeight = [&Value]()
		{
			const TValueOrError<float, EPropertyBagResult> Weight = Value.GetValueFloat(TEXT("Weight"));
			return Weight.HasValue() ? Weight.GetValue() : -1.0f;
		};
		ASSERT_THAT(IsFalse(HasWeightClampMin(Value), TEXT("Control: the Shared Variables float has no clamps")));

		SelectSetVariableTaskVariable(Task, FAnimNextVariableReference::FromName(TEXT("Weight"), FUAFTestMetaDataVariables::StaticStruct()));
		ASSERT_THAT(IsTrue(HasWeightClampMin(Value), TEXT("Selecting the native struct's float adds its clamps")));
		ASSERT_THAT(IsNear(0.5f, GetWeight(), 1.e-4f, TEXT("A variable of the same name and type keeps the value")));

		SelectSetVariableTaskVariable(Task, FAnimNextVariableReference::FromName(TEXT("Weight"), SV));
		ASSERT_THAT(IsFalse(HasWeightClampMin(Value), TEXT("Selecting the Shared Variables float drops the clamps")));
		ASSERT_THAT(IsNear(0.5f, GetWeight(), 1.e-4f, TEXT("Switching back keeps the value")));
	}

	// UE-406465 - A failed On Enter write of a global task in a linked tree names the global task.
	// The linked tree's global tasks start while a state of the parent tree is processed, and that state is not the task's.
	// The failed start stops the parent from entering the linked state, so the tree stays in Idle and the warning says so.
	TEST_METHOD(SetVariableTask_LinkedTreeGlobalTaskFailedWriteNamesGlobalTask)
	{
		using namespace UE::UAF::Coverage::StateTree;

		TestRunner->AddExpectedMessagePlain(UE::UAF::Coverage::MissingSharedVariablesEntryWarning, EAutomationExpectedMessageFlags::Contains, -1);
		const TCHAR* FailedWriteWarning = TEXT("could not write variable 'LinkedUnreachable'");
		TestRunner->AddExpectedMessagePlain(FailedWriteWarning, ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
		TestRunner->AddExpectedMessagePlain(TEXT("cannot start nested tree"), EAutomationExpectedMessageFlags::Contains, -1);

		FLinkedGlobalWrite Setup;
		UE::UAF::Coverage::FLogCapture Capture(NAME_None, ELogVerbosity::VeryVerbose);
		ASSERT_THAT(AreEqual(FString(), LaunchLinkedGlobalWrite(TEXT("SetVarLinked"), EStateTreeFunctionCallFrequency::OnEnter, false, Setup)));
		Setup.Runner->Tick(Dt, 2);
		Setup.Runner->Set<float>(Setup.SV, TEXT("Go"), 1.0f);
		Setup.Runner->Tick(Dt, 4);
		Setup.Runner->Set<float>(Setup.SV, TEXT("InIdle"), 0.0f);
		Setup.Runner->Tick(Dt);
		ASSERT_THAT(IsNear(1.0f, Setup.Runner->GetFloat(TEXT("InIdle")), 1.e-4f, TEXT("The tree stays in Idle")));
		ASSERT_THAT(IsNear(0.0f, Setup.Runner->GetFloat(TEXT("Failed")), 1.e-4f, TEXT("The linked state is never entered, so it never fails")));
		ASSERT_THAT(AreEqual(1, Capture.CountContaining(FailedWriteWarning), TEXT("The linked tree's global write fails and warns once")));
		ASSERT_THAT(AreEqual(1, Capture.CountContaining(TEXT("(global task) could not write variable 'LinkedUnreachable' of 'SV_CovST_SetVarLinkedOrphan', so the linked state can't be entered.")),
			TEXT("The warning names the global task, and says the linked state can't be entered")));
	}

	// UE-406465 - A failed On Tick write of a global task in a linked tree fails the linked state, and the warning says so.
	TEST_METHOD(SetVariableTask_LinkedTreeGlobalTickWriteFailsLinkedState)
	{
		using namespace UE::UAF::Coverage::StateTree;

		TestRunner->AddExpectedMessagePlain(UE::UAF::Coverage::MissingSharedVariablesEntryWarning, EAutomationExpectedMessageFlags::Contains, -1);
		const TCHAR* FailedWriteWarning = TEXT("could not write variable 'LinkedUnreachable'");
		TestRunner->AddExpectedMessagePlain(FailedWriteWarning, ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);

		FLinkedGlobalWrite Setup;
		UE::UAF::Coverage::FLogCapture Capture(NAME_None, ELogVerbosity::VeryVerbose);
		ASSERT_THAT(AreEqual(FString(), LaunchLinkedGlobalWrite(TEXT("SetVarLinkedTick"), EStateTreeFunctionCallFrequency::OnTick, false, Setup)));
		Setup.Runner->Tick(Dt, 2);
		Setup.Runner->Set<float>(Setup.SV, TEXT("Go"), 1.0f);
		Setup.Runner->Tick(Dt, 5);
		ASSERT_THAT(IsNear(1.0f, Setup.Runner->GetFloat(TEXT("Failed")), 1.e-4f, TEXT("The failed global tick write fails the linked state")));
		ASSERT_THAT(AreEqual(1, Capture.CountContaining(TEXT("(global task) could not write variable 'LinkedUnreachable' of 'SV_CovST_SetVarLinkedTickOrphan', so the linked state fails.")),
			TEXT("The warning says the linked state fails")));
	}

	// UE-406465 - A failed write in a linked tree names the asset whose variables it writes, not the linked tree.
	// The write goes through the parent's instance, so a Shared Variables entry in the linked tree doesn't fix it.
	TEST_METHOD(SetVariableTask_LinkedTreeFailedWriteNamesVariablesOwner)
	{
		using namespace UE::UAF::Coverage::StateTree;

		TestRunner->AddExpectedMessagePlain(UE::UAF::Coverage::MissingSharedVariablesEntryWarning, EAutomationExpectedMessageFlags::Contains, -1);
		const TCHAR* FailedWriteWarning = TEXT("could not write variable 'LinkedUnreachable'");
		TestRunner->AddExpectedMessagePlain(FailedWriteWarning, ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
		TestRunner->AddExpectedMessagePlain(TEXT("cannot start nested tree"), EAutomationExpectedMessageFlags::Contains, -1);

		FLinkedGlobalWrite Setup;
		UE::UAF::Coverage::FLogCapture Capture(NAME_None, ELogVerbosity::VeryVerbose);
		ASSERT_THAT(AreEqual(FString(), LaunchLinkedGlobalWrite(TEXT("SetVarLinkedOwner"), EStateTreeFunctionCallFrequency::OnEnter, true, Setup)));
		Setup.Runner->Tick(Dt, 2);
		Setup.Runner->Set<float>(Setup.SV, TEXT("Go"), 1.0f);
		Setup.Runner->Tick(Dt, 4);
		ASSERT_THAT(AreEqual(1, Capture.CountContaining(FailedWriteWarning), TEXT("The write fails, though the linked tree imports the provider")));
		ASSERT_THAT(AreEqual(1, Capture.CountContaining(TEXT("or one of the assets running it has a Shared Variables entry for 'SV_CovST_SetVarLinkedOwnerOrphan'")),
			TEXT("The warning asks for a Shared Variables entry")));
		const FString LinkedAdvice = FString::Printf(TEXT("that '%s' or one of the assets running it"), *GetNameSafe(Setup.Linked.Asset->StateTree->GetOuter()));
		ASSERT_THAT(AreEqual(0, Capture.CountContaining(*LinkedAdvice), TEXT("The advice doesn't name the linked tree")));
		ASSERT_THAT(AreEqual(0, Capture.CountContaining(TEXT("that the tree or one of the assets running it")), TEXT("The advice names the asset whose variables the write uses")));
	}

	// UE-406465 - A failed write in a linked tree warns once for each asset whose variables it writes.
	// The warning names that asset, so a second parent that runs the same linked tree warns too.
	TEST_METHOD(SetVariableTask_LinkedTreeFailedWriteWarnsForEachVariablesOwner)
	{
		using namespace UE::UAF::Coverage::StateTree;

		TestRunner->AddExpectedMessagePlain(UE::UAF::Coverage::MissingSharedVariablesEntryWarning, EAutomationExpectedMessageFlags::Contains, -1);
		const TCHAR* FailedWriteWarning = TEXT("could not write variable 'LinkedUnreachable'");
		TestRunner->AddExpectedMessagePlain(FailedWriteWarning, ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 2);
		TestRunner->AddExpectedMessagePlain(TEXT("cannot start nested tree"), EAutomationExpectedMessageFlags::Contains, -1);

		// Both parents launch before either runs, because a compile resets the warnings.
		FLinkedGlobalWrite Setup;
		ASSERT_THAT(AreEqual(FString(), LaunchLinkedGlobalWrite(TEXT("SetVarLinkedTwoOwners"), EStateTreeFunctionCallFrequency::OnEnter, false, Setup)));
		FCoverageStateTree SecondTree;
		TUniquePtr<FCoverageRunner> SecondRunner;
		ASSERT_THAT(AreEqual(FString(), LaunchLinkedParent(Setup, TEXT("ST_CovSetVarLinkedTwoOwnersSecond"), SecondTree, SecondRunner)));

		UE::UAF::Coverage::FLogCapture Capture(NAME_None, ELogVerbosity::VeryVerbose);
		for (FCoverageRunner* Runner : { Setup.Runner.Get(), SecondRunner.Get() })
		{
			Runner->Tick(Dt, 2);
			Runner->Set<float>(Setup.SV, TEXT("Go"), 1.0f);
			Runner->Tick(Dt, 4);
		}
		ASSERT_THAT(AreEqual(2, Capture.CountContaining(FailedWriteWarning), TEXT("Each parent warns once")));
		ASSERT_THAT(AreEqual(1, Capture.CountContaining(TEXT("that 'ST_CovSetVarLinkedTwoOwnersParent' or one of the assets running it")), TEXT("The first warning names the first parent")));
		ASSERT_THAT(AreEqual(1, Capture.CountContaining(TEXT("that 'ST_CovSetVarLinkedTwoOwnersSecond' or one of the assets running it")), TEXT("The second warning names the second parent")));
	}

	// UE-406465 - A failed write through a reference that names no provider says to select the variable again.
	// No Shared Variables entry can fix such a reference.
	TEST_METHOD(SetVariableTask_FailedWriteWithoutProviderSaysSelectAgain)
	{
		using namespace UE::UAF::Coverage::StateTree;

		const TCHAR* FailedWriteWarning = TEXT("(state 'Write') could not write variable 'NoProviderVar'");
		TestRunner->AddExpectedMessagePlain(FailedWriteWarning, ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
		TestRunner->AddExpectedMessagePlain(TEXT("writing 'NoProviderVar'"), EAutomationExpectedMessageFlags::Contains, -1);

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* Seq = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);
		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_SetVarNoProvider"), { TEXT("Go") });
		ASSERT_THAT(IsNotNull(SV));

		// Idle -> Write on SV.Go. Write is not the initial state, because a tree whose initial state fails stops for good.
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& Idle = Tree.Root->AddChildState(TEXT("Idle"));
		UStateTreeState& Write = Tree.Root->AddChildState(TEXT("Write"));
		AddAnimationTask(Idle, Seq, 0.0f);
		AddFloatCompare(AddTransition(Idle, EStateTreeTransitionTrigger::OnTick, &Write).Conditions, Idle, SV, TEXT("Go"), UE::StateTree::EComparisonOperator::Greater, 0.5);
		AddAnimationTask(Write, Seq, 0.0f);
		// A reference with a name and no provider, as legacy content imports it.
		FStateTreeEditorNode& Task = AddSetFloatTask(Write, SV, TEXT("Go"), 1.0f);
		FAnimNextVariableReference& Variable = Task.Instance.GetMutable<FUAFStateTreeSetVariableTaskInstanceData>().Variable;
		// Text import only sets the fields it names, so the reference starts empty.
		Variable = FAnimNextVariableReference();
		ASSERT_THAT(IsNotNull(FAnimNextVariableReference::StaticStruct()->ImportText(TEXT("(Name=\"NoProviderVar\")"), &Variable, nullptr, PPF_None, GLog, TEXT("NameOnly"))));
		ASSERT_THAT(IsTrue(Variable.GetObject() == nullptr && Variable.GetName() == TEXT("NoProviderVar")));

		UE::UAF::Coverage::FLogCapture Capture(NAME_None, ELogVerbosity::VeryVerbose);
		TUniquePtr<FCoverageRunner> Runner;
		ASSERT_THAT(AreEqual(FString(), Launch(Tree, SV, Mesh, Runner)));
		Runner->Tick(Dt, 2);
		Runner->Set<float>(SV, TEXT("Go"), 1.0f);
		Runner->Tick(Dt, 4);
		ASSERT_THAT(AreEqual(1, Capture.CountContaining(FailedWriteWarning), TEXT("The write fails and warns once")));
		ASSERT_THAT(AreEqual(1, Capture.CountContaining(TEXT("The variable names no provider. Select the variable again.")), TEXT("The warning says to select the variable again")));
		ASSERT_THAT(AreEqual(0, Capture.CountContaining(TEXT("entry for 'None'")), TEXT("The warning doesn't ask for an entry for 'None'")));
	}

	// UE-406465 - A UAF Set Variable write that fails at runtime is logged once, and still fails the state. Here nothing in the
	// running System imports the variable's provider. A failed On Exit write doesn't fail anything, and its warning says so.
	TEST_METHOD(SetVariableTask_FailedWriteWarnsOnceAndFailsState)
	{
		using namespace UE::UAF::Coverage::StateTree;

		TestRunner->AddExpectedMessagePlain(UE::UAF::Coverage::MissingSharedVariablesEntryWarning, EAutomationExpectedMessageFlags::Contains, -1);
		const TCHAR* FailedWriteWarning = TEXT("(state 'Write') could not write variable 'Unreachable'");
		const TCHAR* FailedExitWriteWarning = TEXT("(state 'Idle') could not write variable 'ExitUnreachable'");
		TestRunner->AddExpectedMessagePlain(FailedWriteWarning, ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
		TestRunner->AddExpectedMessagePlain(FailedExitWriteWarning, ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* Seq = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);
		UUAFSharedVariables* HostSV = MakeFloatSV(TEXT("SV_CovST_SetVarFailHost"), { TEXT("Go"), TEXT("Failed") });
		UUAFSharedVariables* OrphanSV = MakeFloatSV(TEXT("SV_CovST_SetVarFailOrphan"), { TEXT("Unreachable"), TEXT("ExitUnreachable") });
		ASSERT_THAT(IsNotNull(HostSV));
		ASSERT_THAT(IsNotNull(OrphanSV));

		// Idle -> Write on HostSV.Go. Idle's On Exit write and Write's On Enter write to OrphanSV fail.
		// Fallback marks HostSV.Failed when Write fails.
		// Write is not the initial state, because a tree whose initial state fails stops for good.
		FCoverageStateTree Tree = CreateStateTree(HostSV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& Idle = Tree.Root->AddChildState(TEXT("Idle"));
		UStateTreeState& Write = Tree.Root->AddChildState(TEXT("Write"));
		UStateTreeState& Fallback = Tree.Root->AddChildState(TEXT("Fallback"));
		AddAnimationTask(Idle, Seq, 0.0f);
		AddSetFloatTask(Idle, OrphanSV, TEXT("ExitUnreachable"), 1.0f, EStateTreeFunctionCallFrequency::OnExit);
		AddFloatCompare(AddTransition(Idle, EStateTreeTransitionTrigger::OnTick, &Write).Conditions, Idle, HostSV, TEXT("Go"), UE::StateTree::EComparisonOperator::Greater, 0.5);
		AddAnimationTask(Write, Seq, 0.0f);
		AddSetFloatTask(Write, OrphanSV, TEXT("Unreachable"), 1.0f, EStateTreeFunctionCallFrequency::OnEnter);
		AddTransition(Write, EStateTreeTransitionTrigger::OnStateFailed, &Fallback);
		AddAnimationTask(Fallback, Seq, 0.0f);
		AddSetFloatTask(Fallback, HostSV, TEXT("Failed"), 1.0f);

		UE::UAF::Coverage::FLogCapture Capture(NAME_None, ELogVerbosity::VeryVerbose);
		TUniquePtr<FCoverageRunner> Runner;
		ASSERT_THAT(AreEqual(FString(), Launch(Tree, HostSV, Mesh, Runner)));
		Runner->Watch<float>(HostSV, TEXT("Failed"));
		Runner->Tick(Dt, 2);
		ASSERT_THAT(IsNear(0.0f, Runner->GetFloat(TEXT("Failed")), 1.e-4f, TEXT("Control: Fallback is not entered while Idle runs")));
		Runner->Set<float>(HostSV, TEXT("Go"), 1.0f);
		Runner->Tick(Dt, 5);
		ASSERT_THAT(IsNear(1.0f, Runner->GetFloat(TEXT("Failed")), 1.e-4f, TEXT("A failed write still fails the state")));
		const int32 WarningCount = Capture.CountContaining(FailedWriteWarning);
		ASSERT_THAT(AreEqual(1, WarningCount, *FString::Printf(TEXT("The failed write warns once, not every attempt (warned %d times)"), WarningCount)));
		ASSERT_THAT(AreEqual(1, Capture.CountContaining(TEXT("could not write variable 'Unreachable' of 'SV_CovST_SetVarFailOrphan', so the state fails.")),
			TEXT("A failed On Enter or On Tick write says it fails the state")));
		ASSERT_THAT(AreEqual(1, Capture.CountContaining(TEXT("could not write variable 'ExitUnreachable' of 'SV_CovST_SetVarFailOrphan', so it keeps its value.")),
			TEXT("A failed On Exit write says it only leaves the variable as it was")));
	}

	// UE-406465 - A failed write of an Input variable explains that Input variables are read-only inside UAF, rather than
	// suggesting the variable is missing. The write fails again each time the state is entered, and the task warns once.
	TEST_METHOD(SetVariableTask_FailedInputVariableWriteNamesScope)
	{
		using namespace UE::UAF::Coverage::StateTree;

		// The compile reports the Input target, and the variable system warns about the write on every attempt
		TestRunner->AddExpectedMessagePlain(TEXT("variables are read-only inside UAF; choose"), EAutomationExpectedMessageFlags::Contains, -1);
		TestRunner->AddExpectedMessagePlain(TEXT("is an Input variable and cannot be written from inside UAF"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, -1);
		const TCHAR* FailedWriteWarning = TEXT("(state 'Write') could not write variable 'GameplayInput'");
		TestRunner->AddExpectedMessagePlain(FailedWriteWarning, ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* Seq = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);
		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_SetVarInput"), { TEXT("Go") });
		ASSERT_THAT(IsNotNull(SV));
		ASSERT_THAT(IsTrue(AddVar(SV, TEXT("GameplayInput"), FAnimNextParamType::GetType<float>(), TEXT("0.0"), EUAFVariableScope::Input)));
		UUAFRigVMAssetLibrary::RecompileVM(SV);

		// Idle -> Write on SV.Go, and back to Idle when Write fails, so the write fails over and over.
		// Write is not the initial state, because a tree whose initial state fails stops for good.
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& Idle = Tree.Root->AddChildState(TEXT("Idle"));
		UStateTreeState& Write = Tree.Root->AddChildState(TEXT("Write"));
		AddAnimationTask(Idle, Seq, 0.0f);
		AddFloatCompare(AddTransition(Idle, EStateTreeTransitionTrigger::OnTick, &Write).Conditions, Idle, SV, TEXT("Go"), UE::StateTree::EComparisonOperator::Greater, 0.5);
		AddAnimationTask(Write, Seq, 0.0f);
		AddSetFloatTask(Write, SV, TEXT("GameplayInput"), 1.0f);
		AddTransition(Write, EStateTreeTransitionTrigger::OnStateFailed, &Idle);

		UE::UAF::Coverage::FLogCapture Capture(NAME_None, ELogVerbosity::VeryVerbose);
		TUniquePtr<FCoverageRunner> Runner;
		ASSERT_THAT(AreEqual(FString(), Launch(Tree, SV, Mesh, Runner)));
		Runner->Tick(Dt, 2);
		Runner->Set<float>(SV, TEXT("Go"), 1.0f);
		Runner->Tick(Dt, 6);
		// The variable system warns on every attempt, which counts them.
		const int32 AttemptCount = Capture.CountContaining(TEXT("is an Input variable and cannot be written from inside UAF"));
		ASSERT_THAT(IsTrue(AttemptCount > 1, *FString::Printf(TEXT("The write fails more than once (failed %d times)"), AttemptCount)));
		ASSERT_THAT(AreEqual(1, Capture.CountContaining(FailedWriteWarning), TEXT("The failed write warns once")));
		ASSERT_THAT(AreEqual(1, Capture.CountContaining(TEXT("The variable is read-only inside UAF, as Input variables are.")),
			TEXT("The warning says the variable is read-only")));
		ASSERT_THAT(AreEqual(0, Capture.CountContaining(TEXT("Check that the variable still exists")), TEXT("The warning doesn't say the variable is missing")));
	}

	// UE-406465 - A failed write of an Input variable says it is read-only when the task's value has a stale type too,
	// as in data that skipped the compile's update. The write refuses the variable before it compares types.
	TEST_METHOD(SetVariableTask_StaleInputVariableWriteNamesScope)
	{
		using namespace UE::UAF::Coverage::StateTree;

		TestRunner->AddExpectedMessagePlain(TEXT("variables are read-only inside UAF; choose"), EAutomationExpectedMessageFlags::Contains, -1);
		TestRunner->AddExpectedMessagePlain(TEXT("is an Input variable and cannot be written from inside UAF"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, -1);
		const TCHAR* FailedWriteWarning = TEXT("(state 'Write') could not write variable 'GameplayInput'");
		TestRunner->AddExpectedMessagePlain(FailedWriteWarning, ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* Seq = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);
		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_SetVarStaleInput"), { TEXT("Go") });
		ASSERT_THAT(IsNotNull(SV));
		ASSERT_THAT(IsTrue(AddVar(SV, TEXT("GameplayInput"), FAnimNextParamType::GetType<float>(), TEXT("0.0"), EUAFVariableScope::Input)));
		UUAFRigVMAssetLibrary::RecompileVM(SV);

		// Idle -> Write on SV.Go. Write is not the initial state, because a tree whose initial state fails stops for good.
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& Idle = Tree.Root->AddChildState(TEXT("Idle"));
		UStateTreeState& Write = Tree.Root->AddChildState(TEXT("Write"));
		AddAnimationTask(Idle, Seq, 0.0f);
		AddFloatCompare(AddTransition(Idle, EStateTreeTransitionTrigger::OnTick, &Write).Conditions, Idle, SV, TEXT("Go"), UE::StateTree::EComparisonOperator::Greater, 0.5);
		AddAnimationTask(Write, Seq, 0.0f);
		AddSetFloatTask(Write, SV, TEXT("GameplayInput"), 1.0f);
		AddTransition(Write, EStateTreeTransitionTrigger::OnStateFailed, &Idle);
		ASSERT_THAT(IsTrue(CompileStateTree(Tree)));

		// The compiled task's value becomes a vector after the compile, so the compile can't update it.
		FStateTreeInstanceData& CompiledInstanceData = const_cast<FStateTreeInstanceData&>(Tree.Asset->StateTree->GetDefaultInstanceData());
		int32 StaleValueCount = 0;
		for (int32 Index = 0; Index < CompiledInstanceData.Num(); ++Index)
		{
			FUAFStateTreeSetVariableTaskInstanceData* TaskData = CompiledInstanceData.IsObject(Index) ? nullptr
				: CompiledInstanceData.GetMutableStruct(Index).GetPtr<FUAFStateTreeSetVariableTaskInstanceData>();
			if (TaskData != nullptr)
			{
				TaskData->Value.Reset();
				TaskData->Value.AddProperty(TEXT("GameplayInput"), EPropertyBagPropertyType::Struct, TBaseStructure<FVector>::Get());
				++StaleValueCount;
			}
		}
		ASSERT_THAT(AreEqual(1, StaleValueCount, TEXT("Control: the compiled tree holds the task's value")));

		UUAFSystem* System = nullptr;
		ASSERT_THAT(AreEqual(FString(), UE::UAF::Coverage::StateTreeChooserHarness::BuildSystem(MakeStateTreeDesc(Tree.Asset), SV, System)));
		Track(System);
		UE::UAF::Coverage::FLogCapture Capture(NAME_None, ELogVerbosity::VeryVerbose);
		TUniquePtr<FCoverageRunner> Runner = MakeUnique<FCoverageRunner>(System, Mesh);
		ASSERT_THAT(AreEqual(FString(), Runner->Error));
		Runner->Tick(Dt, 2);
		Runner->Set<float>(SV, TEXT("Go"), 1.0f);
		Runner->Tick(Dt, 2);
		ASSERT_THAT(AreEqual(1, Capture.CountContaining(FailedWriteWarning), TEXT("The write fails")));
		ASSERT_THAT(AreEqual(1, Capture.CountContaining(TEXT("The variable is read-only inside UAF, as Input variables are.")),
			TEXT("The warning says the variable is read-only")));
	}

	// UE-406465 - A failed write of a task that isn't considered for completion doesn't fail its state, and its warning says so.
	TEST_METHOD(SetVariableTask_FailedWriteNotConsideredForCompletionKeepsState)
	{
		using namespace UE::UAF::Coverage::StateTree;

		TestRunner->AddExpectedMessagePlain(UE::UAF::Coverage::MissingSharedVariablesEntryWarning, EAutomationExpectedMessageFlags::Contains, -1);
		const TCHAR* FailedWriteWarning = TEXT("(state 'Write') could not write variable 'Ignored'");
		TestRunner->AddExpectedMessagePlain(FailedWriteWarning, ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* Seq = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);
		UUAFSharedVariables* HostSV = MakeFloatSV(TEXT("SV_CovST_SetVarIgnoredHost"), { TEXT("Go"), TEXT("Failed") });
		UUAFSharedVariables* OrphanSV = MakeFloatSV(TEXT("SV_CovST_SetVarIgnoredOrphan"), { TEXT("Ignored") });
		ASSERT_THAT(IsNotNull(HostSV));
		ASSERT_THAT(IsNotNull(OrphanSV));

		// Idle -> Write on HostSV.Go. Fallback marks HostSV.Failed if Write fails.
		FCoverageStateTree Tree = CreateStateTree(HostSV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& Idle = Tree.Root->AddChildState(TEXT("Idle"));
		UStateTreeState& Write = Tree.Root->AddChildState(TEXT("Write"));
		UStateTreeState& Fallback = Tree.Root->AddChildState(TEXT("Fallback"));
		AddAnimationTask(Idle, Seq, 0.0f);
		AddFloatCompare(AddTransition(Idle, EStateTreeTransitionTrigger::OnTick, &Write).Conditions, Idle, HostSV, TEXT("Go"), UE::StateTree::EComparisonOperator::Greater, 0.5);
		AddAnimationTask(Write, Seq, 0.0f);
		FStateTreeEditorNode& IgnoredTask = AddSetFloatTask(Write, OrphanSV, TEXT("Ignored"), 1.0f);
		IgnoredTask.Node.GetMutable<FStateTreeTaskBase>().bConsideredForCompletion = false;
		AddTransition(Write, EStateTreeTransitionTrigger::OnStateFailed, &Fallback);
		AddAnimationTask(Fallback, Seq, 0.0f);
		AddSetFloatTask(Fallback, HostSV, TEXT("Failed"), 1.0f);

		UE::UAF::Coverage::FLogCapture Capture(NAME_None, ELogVerbosity::VeryVerbose);
		TUniquePtr<FCoverageRunner> Runner;
		ASSERT_THAT(AreEqual(FString(), Launch(Tree, HostSV, Mesh, Runner)));
		Runner->Watch<float>(HostSV, TEXT("Failed"));
		Runner->Set<float>(HostSV, TEXT("Go"), 1.0f);
		Runner->Tick(Dt, 5);
		ASSERT_THAT(IsNear(0.0f, Runner->GetFloat(TEXT("Failed")), 1.e-4f, TEXT("The failed write doesn't fail the state")));
		ASSERT_THAT(AreEqual(1, Capture.CountContaining(TEXT("could not write variable 'Ignored' of 'SV_CovST_SetVarIgnoredOrphan', so it keeps its value.")),
			TEXT("The warning says the write only leaves the variable as it was")));
	}

	// UE-406465 - Selecting a different variable for a UAF Set Variable task starts it from the variable's default value instead
	// of converting the old variable's value. Selecting the same variable again keeps the value.
	TEST_METHOD(SetVariableTask_ChangingVariableResetsValue)
	{
		using namespace UE::UAF::Coverage::StateTree;

		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_SetVarChange"), { TEXT("First"), TEXT("Second") });
		ASSERT_THAT(IsNotNull(SV));
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& WriteState = Tree.Root->AddChildState(TEXT("Write"));
		FStateTreeEditorNode& Task = AddSetFloatTask(WriteState, SV, TEXT("First"), 5.0f);
		FUAFStateTreeSetVariableTaskInstanceData& InstanceData = Task.Instance.GetMutable<FUAFStateTreeSetVariableTaskInstanceData>();

		auto SelectVariable = [&Task, SV](FName InVariable)
		{
			SelectSetVariableTaskVariable(Task, FAnimNextVariableReference::FromName(InVariable, SV));
		};
		auto GetValue = [&InstanceData](FName InVariable)
		{
			const TValueOrError<float, EPropertyBagResult> Value = InstanceData.Value.GetValueFloat(InVariable);
			return Value.HasValue() ? Value.GetValue() : -1.0f;
		};

		SelectVariable(TEXT("First"));
		ASSERT_THAT(IsNear(5.0f, GetValue(TEXT("First")), 1.e-4f, TEXT("Selecting the same variable again keeps the value")));

		SelectVariable(TEXT("Second"));
		ASSERT_THAT(IsTrue(InstanceData.Value.GetNumPropertiesInBag() == 1 && InstanceData.Value.FindPropertyDescByName(TEXT("Second")) != nullptr,
			TEXT("The value is reshaped for the new variable")));
		ASSERT_THAT(IsNear(0.0f, GetValue(TEXT("Second")), 1.e-4f, TEXT("A different variable starts from its default value")));
	}

	// UE-406465 - A global UAF Set Variable task gets the same compile check, value update and runtime warning as a state's
	TEST_METHOD(SetVariableTask_GlobalTask)
	{
		using namespace UE::UAF::Coverage::StateTree;

		const TCHAR* MissingEntryWarning = UE::UAF::Coverage::MissingSharedVariablesEntryWarning;
		TestRunner->AddExpectedMessagePlain(MissingEntryWarning, EAutomationExpectedMessageFlags::Contains, -1);
		const TCHAR* FailedWriteWarning = TEXT("(global task) could not write variable 'GlobalUnreachable' of 'SV_CovST_SetVarGlobalOrphan', so the tree fails.");
		TestRunner->AddExpectedMessagePlain(FailedWriteWarning, ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* Seq = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);
		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_SetVarGlobal"), { TEXT("StateId") });
		UUAFSharedVariables* OrphanSV = MakeFloatSV(TEXT("SV_CovST_SetVarGlobalOrphan"), { TEXT("GlobalUnreachable") });
		ASSERT_THAT(IsNotNull(SV));
		ASSERT_THAT(IsNotNull(OrphanSV));

		// A tree with one state playing Seq; InSV is imported when set
		auto MakeTree = [&](UUAFSharedVariables* InSV)
		{
			FCoverageStateTree Tree = CreateStateTree(InSV);
			Track(Tree.Asset);
			if (Tree.IsValid())
			{
				AddAnimationTask(Tree.Root->AddChildState(TEXT("S")), Seq, 0.0f);
			}
			return Tree;
		};

		// A target in a provider the tree does not import is reported
		FCoverageStateTree NotImported = MakeTree(nullptr);
		ASSERT_THAT(IsTrue(NotImported.IsValid()));
		AddGlobalSetFloatTask(NotImported, SV, TEXT("StateId"), 1.0f);
		{
			UE::UAF::Coverage::FLogCapture Capture(NAME_None, ELogVerbosity::VeryVerbose);
			CompileStateTree(NotImported);
			ASSERT_THAT(AreEqual(1, Capture.CountContaining(MissingEntryWarning), TEXT("A global task's target is checked")));
		}

		// A value set up for an older type of its variable is updated, and the write succeeds
		FCoverageStateTree Stale = MakeTree(SV);
		ASSERT_THAT(IsTrue(Stale.IsValid()));
		FStateTreeEditorNode& StaleTask = AddGlobalSetFloatTask(Stale, SV, TEXT("StateId"), 0.0f);
		FInstancedPropertyBag& Value = StaleTask.Instance.GetMutable<FUAFStateTreeSetVariableTaskInstanceData>().Value;
		Value.Reset();
		Value.AddProperty(TEXT("StateId"), EPropertyBagPropertyType::Int32);
		Value.SetValueInt32(TEXT("StateId"), 3);
		{
			TUniquePtr<FCoverageRunner> Runner;
			ASSERT_THAT(AreEqual(FString(), Launch(Stale, SV, Mesh, Runner)));
			const FPropertyBagPropertyDesc* Desc = Value.FindPropertyDescByName(TEXT("StateId"));
			ASSERT_THAT(IsTrue(Desc && Desc->ValueType == EPropertyBagPropertyType::Float, TEXT("A global task's value is updated to the variable's type")));
			Runner->Watch<float>(SV, TEXT("StateId"));
			Runner->Tick(Dt, 2);
			ASSERT_THAT(IsNear(3.0f, Runner->GetFloat(TEXT("StateId")), 1.e-4f, TEXT("The global write succeeds")));
		}

		// A failed global write names the global task rather than a state
		FCoverageStateTree Orphan = MakeTree(SV);
		ASSERT_THAT(IsTrue(Orphan.IsValid()));
		AddGlobalSetFloatTask(Orphan, OrphanSV, TEXT("GlobalUnreachable"), 1.0f, EStateTreeFunctionCallFrequency::OnTick);
		{
			UE::UAF::Coverage::FLogCapture Capture(NAME_None, ELogVerbosity::VeryVerbose);
			TUniquePtr<FCoverageRunner> Runner;
			ASSERT_THAT(AreEqual(FString(), Launch(Orphan, SV, Mesh, Runner)));
			Runner->Tick(Dt, 3);
			const int32 WarningCount = Capture.CountContaining(FailedWriteWarning);
			ASSERT_THAT(AreEqual(1, WarningCount, *FString::Printf(TEXT("The failed global write warns once, naming the global task (warned %d times)"), WarningCount)));
		}
	}

	// UE-406465 - Renaming a variable updates the UAF Set Variable tasks that write it, in a state and in the global tasks.
	// Each task's value follows the new name and keeps what it writes, so the tree compiles cleanly and the writes succeed.
	TEST_METHOD(SetVariableTask_RenameVariableUpdatesTasks)
	{
		using namespace UE::UAF::Coverage::StateTree;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* Seq = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);
		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_SetVarRename"), { TEXT("StateWrite"), TEXT("GlobalWrite") });
		ASSERT_THAT(IsNotNull(SV));
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& WriteState = Tree.Root->AddChildState(TEXT("Write"));
		AddAnimationTask(WriteState, Seq, 0.0f);
		AddSetFloatTask(WriteState, SV, TEXT("StateWrite"), 3.0f, EStateTreeFunctionCallFrequency::OnTick);
		AddGlobalSetFloatTask(Tree, SV, TEXT("GlobalWrite"), 4.0f, EStateTreeFunctionCallFrequency::OnTick);
		ASSERT_THAT(IsTrue(CompileStateTree(Tree)));

		for (const TPair<const TCHAR*, const TCHAR*>& Rename : { TPair<const TCHAR*, const TCHAR*>(TEXT("StateWrite"), TEXT("StateRenamed")), TPair<const TCHAR*, const TCHAR*>(TEXT("GlobalWrite"), TEXT("GlobalRenamed")) })
		{
			UAnimNextVariableEntry* Entry = Cast<UAnimNextVariableEntry>(UAFTestsUtilities::FindEntryByName(SV, Rename.Key));
			ASSERT_THAT(IsNotNull(Entry));
			ASSERT_THAT(IsTrue(UE::UAF::UncookedOnly::FUtils::RenameVariable(Entry, Rename.Value, true, false)));
		}
		UUAFRigVMAssetLibrary::RecompileVM(SV);

		// Checks that InTask writes InVariable of SV, and that its value has InVariable's name and still holds InValue.
		auto CheckTask = [this, SV](const FStateTreeEditorNode& InTask, const TCHAR* InVariable, float InValue, const TCHAR* InTaskLabel)
		{
			const FUAFStateTreeSetVariableTaskInstanceData& InstanceData = InTask.Instance.Get<FUAFStateTreeSetVariableTaskInstanceData>();
			ASSERT_THAT(AreEqual(FName(InVariable), InstanceData.Variable.GetName(), *FString::Printf(TEXT("The %s task writes the renamed variable"), InTaskLabel)));
			ASSERT_THAT(IsTrue(InstanceData.Variable.GetObject() == SV, *FString::Printf(TEXT("The %s task's variable keeps its provider"), InTaskLabel)));
			const TValueOrError<float, EPropertyBagResult> Value = InstanceData.Value.GetValueFloat(InVariable);
			ASSERT_THAT(IsTrue(InstanceData.Value.GetNumPropertiesInBag() == 1 && Value.HasValue(), *FString::Printf(TEXT("The %s task's value follows the new name"), InTaskLabel)));
			ASSERT_THAT(IsNear(InValue, Value.GetValue(), 1.e-4f, *FString::Printf(TEXT("The %s task's value is kept"), InTaskLabel)));
		};
		CheckTask(WriteState.Tasks[1], TEXT("StateRenamed"), 3.0f, TEXT("state"));
		CheckTask(Tree.EditorData->GlobalTasks[0], TEXT("GlobalRenamed"), 4.0f, TEXT("global"));

		TUniquePtr<FCoverageRunner> Runner;
		{
			UE::UAF::Coverage::FLogCapture Capture(NAME_None, ELogVerbosity::VeryVerbose);
			ASSERT_THAT(AreEqual(FString(), Launch(Tree, SV, Mesh, Runner)));
			ASSERT_THAT(AreEqual(0, Capture.CountContaining(TEXT(" writing '")), TEXT("The compile doesn't report the tasks' targets")));
		}
		ASSERT_THAT(IsTrue(UUAFRigVMAssetLibrary::GetCompilationState(Tree.Asset) == EAnimNextRigVMAssetState::CompiledWithSuccess, TEXT("The tree compiles cleanly")));
		Runner->Watch<float>(SV, TEXT("StateRenamed"));
		Runner->Watch<float>(SV, TEXT("GlobalRenamed"));
		Runner->Tick(Dt, 2);
		ASSERT_THAT(IsNear(3.0f, Runner->GetFloat(TEXT("StateRenamed")), 1.e-4f, TEXT("The state task's write succeeds")));
		ASSERT_THAT(IsNear(4.0f, Runner->GetFloat(TEXT("GlobalRenamed")), 1.e-4f, TEXT("The global task's write succeeds")));
	}

	// UE-406465 - Deleting a variable clears it from the UAF Set Variable tasks that write it, as it clears a write binding.
	// The State Tree compile then rejects the tasks, which have no variable to write.
	TEST_METHOD(SetVariableTask_DeleteVariableClearsTasks)
	{
		using namespace UE::UAF::Coverage::StateTree;

		const TCHAR* NoVariableError = TEXT("No variable is selected to write");
		TestRunner->AddExpectedError(NoVariableError, EAutomationExpectedErrorFlags::Contains, -1);
		TestRunner->AddExpectedError(TEXT("Failed to compile 'StateTree"), EAutomationExpectedErrorFlags::Contains, -1);

		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_SetVarDelete"), { TEXT("Deleted") });
		ASSERT_THAT(IsNotNull(SV));
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& WriteState = Tree.Root->AddChildState(TEXT("Write"));
		AddSetFloatTask(WriteState, SV, TEXT("Deleted"), 1.0f);
		AddGlobalSetFloatTask(Tree, SV, TEXT("Deleted"), 1.0f);
		ASSERT_THAT(IsTrue(CompileStateTree(Tree)));

		UAnimNextVariableEntry* Entry = Cast<UAnimNextVariableEntry>(UAFTestsUtilities::FindEntryByName(SV, TEXT("Deleted")));
		ASSERT_THAT(IsNotNull(Entry));
		UE::UAF::UncookedOnly::FUtils::DeleteVariable(Entry, true, false);
		ASSERT_THAT(IsNull(UAFTestsUtilities::FindEntryByName(SV, TEXT("Deleted")), TEXT("Control: the variable is deleted")));

		ASSERT_THAT(IsTrue(WriteState.Tasks[0].Instance.Get<FUAFStateTreeSetVariableTaskInstanceData>().Variable.IsNone(), TEXT("The state task's variable is cleared")));
		ASSERT_THAT(IsTrue(Tree.EditorData->GlobalTasks[0].Instance.Get<FUAFStateTreeSetVariableTaskInstanceData>().Variable.IsNone(), TEXT("The global task's variable is cleared")));
		FString Log;
		ASSERT_THAT(IsFalse(CompileInnerStateTree(Tree, Log), TEXT("The State Tree compile rejects the tasks")));
		ASSERT_THAT(IsTrue(Log.Contains(NoVariableError), *Log));
	}

	// UE-406465 - A UAF State Tree exports each Set Variable task's variable as a write reference, for Find References and Find and Replace.
	// Replacing the variable in the asset, as Find and Replace does, points the task at the other variable.
	// Removing the variable in the asset clears the task's variable.
	TEST_METHOD(SetVariableTask_ExportedAndReplacedInAsset)
	{
		using namespace UE::UAF::Coverage::StateTree;
		using namespace UE::UAF::UncookedOnly;

		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_SetVarExport"), { TEXT("First"), TEXT("Second"), TEXT("GlobalWrite") });
		ASSERT_THAT(IsNotNull(SV));
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& WriteState = Tree.Root->AddChildState(TEXT("Write"));
		AddSetFloatTask(WriteState, SV, TEXT("First"), 5.0f);
		AddGlobalSetFloatTask(Tree, SV, TEXT("GlobalWrite"), 1.0f);

		FAnimNextAssetRegistryExports Exports;
		ASSERT_THAT(IsTrue(FUtils::GetExportsOfTypeForAssetAtVersion<FAnimNextVariableReferenceData>(FAssetData(Tree.Asset), FUAFAssetRegistryDataVersion::LatestVersion, /*bLoadIfStale*/ false, Exports)));
		auto IsExportedAsWrite = [&Exports](FName InVariable)
		{
			for (const FAnimNextExport& Export : Exports.Exports)
			{
				const FAnimNextVariableReferenceData* Data = Export.Data.GetPtr<FAnimNextVariableReferenceData>();
				if (Export.Identifier == InVariable && Data != nullptr && EnumHasAnyFlags(static_cast<EAnimNextExportedVariableFlags>(Data->Flags), EAnimNextExportedVariableFlags::Write))
				{
					return true;
				}
			}
			return false;
		};
		ASSERT_THAT(IsTrue(IsExportedAsWrite(TEXT("First")), TEXT("The state task's variable is exported as a write")));
		ASSERT_THAT(IsTrue(IsExportedAsWrite(TEXT("GlobalWrite")), TEXT("The global task's variable is exported as a write")));

		UUAFRigVMAssetEditorData* EditorData = FUtils::GetEditorData(Tree.Asset);
		ASSERT_THAT(IsNotNull(EditorData));
		const FUAFStateTreeSetVariableTaskInstanceData& InstanceData = WriteState.Tasks[0].Instance.Get<FUAFStateTreeSetVariableTaskInstanceData>();
		FUtils::ReplaceVariableReferences(EditorData, FAnimNextSoftVariableReference::FromName(TEXT("First"), FSoftObjectPath(SV)), FAnimNextSoftVariableReference::FromName(TEXT("Second"), FSoftObjectPath(SV)));
		ASSERT_THAT(AreEqual(FName(TEXT("Second")), InstanceData.Variable.GetName(), TEXT("Replace points the task at the other variable")));
		const TValueOrError<float, EPropertyBagResult> Value = InstanceData.Value.GetValueFloat(TEXT("Second"));
		ASSERT_THAT(IsTrue(Value.HasValue() && FMath::IsNearlyEqual(Value.GetValue(), 5.0f), TEXT("The task's value follows the other variable and keeps the value 5")));

		FUtils::ReplaceVariableReferences(EditorData, FAnimNextSoftVariableReference::FromName(TEXT("Second"), FSoftObjectPath(SV)), FAnimNextSoftVariableReference());
		ASSERT_THAT(IsTrue(InstanceData.Variable.IsNone(), TEXT("Remove clears the task's variable")));
	}

	// UE-406465 - The binding walk covers global tasks and the write bindings of state tasks.
	// The UAF compile checks a global task's binding, the bindings are exported, and renaming a variable updates them.
	TEST_METHOD(TaskBindings_GlobalCheckedAndRenamed)
	{
		using namespace UE::UAF::Coverage::StateTree;
		using namespace UE::UAF::UncookedOnly;

		const TCHAR* MissingEntryWarning = UE::UAF::Coverage::MissingSharedVariablesEntryWarning;
		TestRunner->AddExpectedMessagePlain(MissingEntryWarning, EAutomationExpectedMessageFlags::Contains, -1);

		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_TaskBindings"), { TEXT("GlobalRead"), TEXT("GlobalWritten"), TEXT("StateRead"), TEXT("StateWritten") });
		UUAFSharedVariables* OrphanSV = MakeFloatSV(TEXT("SV_CovST_TaskBindingsOrphan"), { TEXT("Unreachable") });
		ASSERT_THAT(IsNotNull(SV));
		ASSERT_THAT(IsNotNull(OrphanSV));

		// The compile reports a global task that reads a variable from a provider the tree does not import.
		FCoverageStateTree NotImported = CreateStateTree(SV);
		Track(NotImported.Asset);
		ASSERT_THAT(IsTrue(NotImported.IsValid()));
		FStateTreeEditorNode& OrphanTask = AddEditorNode(NotImported.EditorData->GlobalTasks, NotImported.EditorData, FUAFTestBindableTask::StaticStruct());
		OrphanTask.Node.GetMutable<FUAFTestBindableTask>().Input.SetBinding(MakeVariableBinding(OrphanSV, TEXT("Unreachable")));
		{
			UE::UAF::Coverage::FLogCapture Capture(NAME_None, ELogVerbosity::VeryVerbose);
			UUAFRigVMAssetLibrary::RecompileVM(NotImported.Asset);
			ASSERT_THAT(AreEqual(1, Capture.CountContaining(MissingEntryWarning), TEXT("A global task's binding is checked")));
		}

		// A global task reads and writes SV's variables, and so does a state task.
		// Each task has its own variables, because the exports of two bindings at the same path to the same variable are merged.
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& State = Tree.Root->AddChildState(TEXT("S"));
		TArray<FStateTreeEditorNode>* TaskLists[] = { &Tree.EditorData->GlobalTasks, &State.Tasks };
		UObject* TaskOuters[] = { Tree.EditorData, &State };
		const TCHAR* TaskNames[] = { TEXT("Global"), TEXT("State") };
		for (int32 Index = 0; Index < UE_ARRAY_COUNT(TaskLists); ++Index)
		{
			FUAFTestBindableTask& Task = AddEditorNode(*TaskLists[Index], TaskOuters[Index], FUAFTestBindableTask::StaticStruct()).Node.GetMutable<FUAFTestBindableTask>();
			Task.Input.SetBinding(MakeVariableBinding(SV, *(FString(TaskNames[Index]) + TEXT("Read"))));
			FUAFOutputPropertyBinding WriteBinding;
			WriteBinding.TargetType = EUAFBindingTargetType::Variable;
			WriteBinding.TargetVariable = FAnimNextVariableReference::FromName(*(FString(TaskNames[Index]) + TEXT("Written")), SV);
			Task.Output.SetBinding(WriteBinding);
		}

		FAnimNextAssetRegistryExports Exports;
		ASSERT_THAT(IsTrue(FUtils::GetExportsOfTypeForAssetAtVersion<FAnimNextVariableReferenceData>(FAssetData(Tree.Asset), FUAFAssetRegistryDataVersion::LatestVersion, /*bLoadIfStale*/ false, Exports)));
		auto IsExported = [&Exports](FName InVariable, EAnimNextExportedVariableFlags InFlag)
		{
			for (const FAnimNextExport& Export : Exports.Exports)
			{
				const FAnimNextVariableReferenceData* Data = Export.Data.GetPtr<FAnimNextVariableReferenceData>();
				if (Export.Identifier == InVariable && Data != nullptr && EnumHasAnyFlags(static_cast<EAnimNextExportedVariableFlags>(Data->Flags), InFlag))
				{
					return true;
				}
			}
			return false;
		};
		ASSERT_THAT(IsTrue(IsExported(TEXT("GlobalRead"), EAnimNextExportedVariableFlags::Read), TEXT("The global task's read binding is exported")));
		ASSERT_THAT(IsTrue(IsExported(TEXT("GlobalWritten"), EAnimNextExportedVariableFlags::Write), TEXT("The global task's write binding is exported")));

		for (const TCHAR* Variable : { TEXT("GlobalRead"), TEXT("GlobalWritten"), TEXT("StateRead"), TEXT("StateWritten") })
		{
			UAnimNextVariableEntry* Entry = Cast<UAnimNextVariableEntry>(UAFTestsUtilities::FindEntryByName(SV, Variable));
			ASSERT_THAT(IsNotNull(Entry));
			ASSERT_THAT(IsTrue(FUtils::RenameVariable(Entry, *(FString(Variable) + TEXT("Renamed")), true, false)));
		}

		for (int32 Index = 0; Index < UE_ARRAY_COUNT(TaskLists); ++Index)
		{
			const FUAFTestBindableTask& Task = (*TaskLists[Index])[0].Node.Get<FUAFTestBindableTask>();
			const FUAFPropertyBinding* ReadBinding = Task.Input.GetBinding();
			const FUAFOutputPropertyBinding* OutputBinding = Task.Output.GetBinding();
			const FName ReadRenamed(FString(TaskNames[Index]) + TEXT("ReadRenamed"));
			const FName WrittenRenamed(FString(TaskNames[Index]) + TEXT("WrittenRenamed"));
			ASSERT_THAT(IsTrue(ReadBinding && ReadBinding->SourceVariable.GetName() == ReadRenamed, *FString::Printf(TEXT("The %s task's read binding follows the rename"), TaskNames[Index])));
			ASSERT_THAT(IsTrue(OutputBinding && OutputBinding->TargetVariable.GetName() == WrittenRenamed, *FString::Printf(TEXT("The %s task's write binding follows the rename"), TaskNames[Index])));
		}
	}

	// UE-406465 - Undoing a replace brings back a state task's variable and value together.
	TEST_METHOD(SetVariableTask_ReplaceIsUndone)
	{
		CheckReplaceIsUndone(TEXT("SV_CovST_SetVarReplaceUndo"), false);
	}

	// UE-406465 - Undoing a replace brings back a global task's variable and value together.
	TEST_METHOD(SetVariableTask_GlobalTaskReplaceIsUndone)
	{
		CheckReplaceIsUndone(TEXT("SV_CovST_SetVarGlobalReplaceUndo"), true);
	}

	// UE-406465 - A replace without undo marks the State Tree package dirty, so the edit is saved.
	// A state task's owner is its state, and a global task's owner is the editor data.
	TEST_METHOD(SetVariableTask_ReplaceWithoutUndoDirtiesTree)
	{
		using namespace UE::UAF::Coverage::StateTree;
		using namespace UE::UAF::UncookedOnly;

		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_SetVarDirty"), { TEXT("StateFirst"), TEXT("GlobalFirst"), TEXT("Second") });
		ASSERT_THAT(IsNotNull(SV));
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& WriteState = Tree.Root->AddChildState(TEXT("Write"));
		AddSetFloatTask(WriteState, SV, TEXT("StateFirst"), 1.0f);
		AddGlobalSetFloatTask(Tree, SV, TEXT("GlobalFirst"), 2.0f);
		UUAFRigVMAssetEditorData* EditorData = FUtils::GetEditorData(Tree.Asset);
		ASSERT_THAT(IsNotNull(EditorData));
		UPackage* Package = Tree.Asset->GetPackage();

		const FStateTreeEditorNode* Tasks[] = { &WriteState.Tasks[0], &Tree.EditorData->GlobalTasks[0] };
		const TCHAR* Variables[] = { TEXT("StateFirst"), TEXT("GlobalFirst") };
		const TCHAR* TaskLabels[] = { TEXT("state"), TEXT("global") };
		for (int32 Index = 0; Index < UE_ARRAY_COUNT(Tasks); ++Index)
		{
			Package->SetDirtyFlag(false);
			FUtils::ReplaceVariableReferences(EditorData, FAnimNextSoftVariableReference::FromName(Variables[Index], FSoftObjectPath(SV)), FAnimNextSoftVariableReference::FromName(TEXT("Second"), FSoftObjectPath(SV)),
				/*bForceReplace*/ false, /*bSetupUndoRedo*/ false, /*bPrintPythonCommands*/ false);
			const FUAFStateTreeSetVariableTaskInstanceData& InstanceData = Tasks[Index]->Instance.Get<FUAFStateTreeSetVariableTaskInstanceData>();
			ASSERT_THAT(AreEqual(FName(TEXT("Second")), InstanceData.Variable.GetName(), *FString::Printf(TEXT("Control: the replace points the %s task at Second"), TaskLabels[Index])));
			ASSERT_THAT(IsTrue(Package->IsDirty(), *FString::Printf(TEXT("Replacing the %s task's variable dirties the package"), TaskLabels[Index])));
		}
	}

	// UE-406465 - The compile refreshes a global Call Function task's parameters, as it does a state task's.
	// The task's parameters don't match its function, as happens after a signature change, so the compile regenerates them from the function.
	TEST_METHOD(CallFunctionTask_GlobalTaskParametersRefreshedOnCompile)
	{
		using namespace UE::UAF::Coverage::StateTree;
		using namespace UE::UAF::UncookedOnly;

		FCoverageStateTree Tree = CreateStateTree(nullptr);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		URigVMLibraryNode* Function = UAFTestsUtilities::AddFunctionNode(Tree.Asset, TEXT("GetFloat"));
		ASSERT_THAT(IsNotNull(Function));
		ASSERT_THAT(IsNotNull(UAFTestsUtilities::AddPin(Tree.Asset, Function, ERigVMPinDirection::Output, TEXT("ReturnValue"), TEXT("float"), NAME_None, TEXT("1.0"))));
		UUAFTestBlueprintLibrary::MarkFunctionAsPublic(Tree.Asset, TEXT("GetFloat"));
		UUAFRigVMAssetLibrary::RecompileVM(Tree.Asset);
		const FRigVMGraphFunctionHeader Header = FUtils::ResolveFunctionHeader(FAnimNextFunctionReference::FromEventName(FUtils::MakeFunctionWrapperEventFName(TEXT("GetFloat")), Tree.Asset));
		ASSERT_THAT(IsTrue(Header.IsValid(), TEXT("Control: the function resolves")));

		FStateTreeEditorNode& Node = AddEditorNode(Tree.EditorData->GlobalTasks, Tree.EditorData, FAnimNextStateTreeRigVMTaskBase::StaticStruct());
		Node.Node.GetMutable<FAnimNextStateTreeRigVMTaskBase>().FunctionReference = FAnimNextFunctionReference::FromHeader(Header, Tree.Asset);
		Node.Instance.GetMutable<FAnimNextStateTreeRigVMTaskInstanceData>().Parameters.AddProperty(TEXT("Stale"), EPropertyBagPropertyType::Int32);

		UUAFRigVMAssetLibrary::RecompileVM(Tree.Asset);
		const FInstancedPropertyBag& Parameters = Tree.EditorData->GlobalTasks[0].Instance.Get<FAnimNextStateTreeRigVMTaskInstanceData>().Parameters;
		ASSERT_THAT(IsNull(Parameters.FindPropertyDescByName(TEXT("Stale")), TEXT("The compile drops the parameter the function doesn't have")));
		ASSERT_THAT(IsNotNull(Parameters.FindPropertyDescByName(TEXT("ReturnValue")), TEXT("The compile adds the function's return value")));
	}

	// CovID: G3-011 - In Branch Window: true only inside a matching window (parent-tag query matches, child-tag query does
	// not), and still true while the window's clip blends out under a new clip
	TEST_METHOD(InBranchWindow_InsideWindowParentTagAndBlendOut)
	{
		using namespace UE::UAF::Coverage::StateTree;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		const FGameplayTag ExitStop = CovTag(TEXT("Cov.Exit.Stop"));
		const FGameplayTag ExitStopLeft = CovTag(TEXT("Cov.Exit.Stop.Left"));
		const FGameplayTag ExitStopLeftInner = CovTag(TEXT("Cov.Exit.Stop.Left.Inner"));
		ASSERT_THAT(IsTrue(ExitStop.IsValid() && ExitStopLeft.IsValid() && ExitStopLeftInner.IsValid()));

		FSkeletalMeshEngineData& EngineData = Mesh->GetPartial<FSkeletalMeshEngineData>();
		UAnimSequence* WindowSeq = MakeMarkerSequence(EngineData.GetSkeleton(), 2.0f, 1.0f, true);
		AddBranchWindow(WindowSeq, ExitStopLeft, 0.5f, 0.5f);
		UAnimSequence* OtherSeq = MakeMarkerSequence(EngineData.GetSkeleton(), 2.0f, 2.0f, true);

		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_BranchWindow"), { TEXT("Go"), TEXT("HitParent"), TEXT("HitChild") });
		ASSERT_THAT(IsNotNull(SV));
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));

		// A parent state plays the clip; its children probe the condition every frame without re-entering the parent:
		// Probe -> HitParent (query Cov.Exit.Stop) / HitChild (query Cov.Exit.Stop.Left.Inner, Critical); Hit* -> Probe
		auto AddProbes = [&](UStateTreeState& InParent, const TCHAR* InSuffix)
		{
			UStateTreeState& Probe = InParent.AddChildState(*FString::Printf(TEXT("Probe%s"), InSuffix));
			UStateTreeState& HitParent = InParent.AddChildState(*FString::Printf(TEXT("HitParent%s"), InSuffix));
			UStateTreeState& HitChild = InParent.AddChildState(*FString::Printf(TEXT("HitChild%s"), InSuffix));
			AddInBranchWindow(AddTransition(Probe, EStateTreeTransitionTrigger::OnTick, &HitParent).Conditions, Probe, ExitStop);
			AddInBranchWindow(AddTransition(Probe, EStateTreeTransitionTrigger::OnTick, &HitChild, EStateTreeTransitionPriority::Critical).Conditions, Probe, ExitStopLeftInner);
			AddSetFloatTask(HitParent, SV, TEXT("HitParent"), 1.0f);
			AddTransition(HitParent, EStateTreeTransitionTrigger::OnTick, &Probe);
			AddSetFloatTask(HitChild, SV, TEXT("HitChild"), 1.0f);
			AddTransition(HitChild, EStateTreeTransitionTrigger::OnTick, &Probe);
		};
		UStateTreeState& Main = Tree.Root->AddChildState(TEXT("Main"));
		AddAnimationTask(Main, WindowSeq, 0.0f);
		AddProbes(Main, TEXT(""));
		UStateTreeState& Second = Tree.Root->AddChildState(TEXT("Second"));
		AddAnimationTask(Second, OtherSeq, /*BlendTime=*/1.0f);
		AddProbes(Second, TEXT("2"));
		// High: the probe children's Normal transitions are visited first (leaf to root) and would otherwise win every frame
		AddFloatCompare(AddTransition(Main, EStateTreeTransitionTrigger::OnTick, &Second, EStateTreeTransitionPriority::High).Conditions, Main, SV, TEXT("Go"), UE::StateTree::EComparisonOperator::Greater, 0.5);

		TUniquePtr<FCoverageRunner> Runner;
		ASSERT_THAT(AreEqual(FString(), Launch(Tree, SV, Mesh, Runner)));
		Runner->Watch<float>(SV, TEXT("HitParent"));
		Runner->Watch<float>(SV, TEXT("HitChild"));

		// 0..0.6 s in Main: hits only while the clip is inside [0.5, 1.0]
		bool bHitOutside = false;
		bool bHitInside = false;
		bool bChildHit = false;
		FString Trace;
		for (int32 Frame = 0; Frame < 20; ++Frame)
		{
			Runner->Set<float>(SV, TEXT("HitParent"), 0.0f);
			Runner->Set<float>(SV, TEXT("HitChild"), 0.0f);
			Runner->Tick(Dt);
			const float ClipTime = Runner->ReadTimeOr(-1.0f);
			const bool bHit = FMath::IsNearlyEqual(Runner->GetFloat(TEXT("HitParent")), 1.0f);
			Trace += FString::Printf(TEXT("%.2f:%d "), ClipTime, bHit ? 1 : 0);
			bHitOutside |= bHit && ClipTime < 0.5f - 2.0f * Dt;
			bHitInside |= bHit && ClipTime >= 0.5f - 2.0f * Dt;
			bChildHit |= FMath::IsNearlyEqual(Runner->GetFloat(TEXT("HitChild")), 1.0f);
		}
		ASSERT_THAT(AreEqual(FString(), Runner->MissedWatches(), TEXT("Every frame was read")));
		ASSERT_THAT(IsTrue(bHitInside, *(TEXT("Window Cov.Exit.Stop.Left satisfies a Cov.Exit.Stop query inside the window: ") + Trace)));
		ASSERT_THAT(IsFalse(bHitOutside, *(TEXT("No hit before the window opens: ") + Trace)));
		ASSERT_THAT(IsFalse(bChildHit, TEXT("A child-tag query never matches the parent window")));

		// Switch to Second (1 s blend) while the clip is inside its window; the blending-out clip's window stays active
		Runner->Set<float>(SV, TEXT("Go"), 1.0f);
		Runner->Tick(Dt);
		bool bHitWhileBlendingOut = false;
		for (int32 Frame = 0; Frame < 4; ++Frame)
		{
			Runner->Set<float>(SV, TEXT("HitParent"), 0.0f);
			Runner->Tick(Dt);
			bHitWhileBlendingOut |= FMath::IsNearlyEqual(Runner->GetFloat(TEXT("HitParent")), 1.0f);
		}
		const float BlendMarker = Runner->ReadMarkerOr(-1.0f);
		ASSERT_THAT(IsTrue(BlendMarker > 1.01f && BlendMarker < 1.99f, *FString::Printf(TEXT("Window clip still blending out (marker %.3f)"), BlendMarker)));
		ASSERT_THAT(IsTrue(bHitWhileBlendingOut, TEXT("In Branch Window stays true while the source clip blends out")));

		// Past the window's end on the blending-out clip: no more hits
		Runner->Tick(Dt, 8);
		bool bHitAfter = false;
		for (int32 Frame = 0; Frame < 6; ++Frame)
		{
			Runner->Set<float>(SV, TEXT("HitParent"), 0.0f);
			Runner->Tick(Dt);
			bHitAfter |= FMath::IsNearlyEqual(Runner->GetFloat(TEXT("HitParent")), 1.0f);
		}
		ASSERT_THAT(AreEqual(FString(), Runner->MissedWatches(), TEXT("Every frame was read")));
		ASSERT_THAT(IsFalse(bHitAfter, TEXT("False once the window has closed")));
	}

	// CovID: G3-033 - Nested State Trees: an inner tree plays through the outer UAF Animation task, ticks inside it,
	// keeps its own variables, and restarts when the outer state is re-entered
	TEST_METHOD(NestedStateTree_TicksInsideOuterAndRestarts)
	{
		using namespace UE::UAF::Coverage::StateTree;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		FSkeletalMeshEngineData& EngineData = Mesh->GetPartial<FSkeletalMeshEngineData>();
		UAnimSequence* InnerSeqA = MakeMarkerSequence(EngineData.GetSkeleton(), 1.0f, 5.0f, true);
		UAnimSequence* InnerSeqB = MakeMarkerSequence(EngineData.GetSkeleton(), 1.0f, 6.0f, true);
		UAnimSequence* OuterOther = MakeMarkerSequence(EngineData.GetSkeleton(), 1.0f, 9.0f, true);

		// The probes let each tree report what its own Local holds: a tree's Local lives on that tree's own instance, which the
		// test cannot read from outside, so a transition that tests Local and then writes a shared variable makes it observable
		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_Nested"), { TEXT("InnerGo"), TEXT("OuterGo"), TEXT("OuterBack"), TEXT("InnerState"), TEXT("OuterState"),
			TEXT("InnerProbe"), TEXT("InnerLocalWritten"), TEXT("OuterProbe"), TEXT("OuterLocalUntouched") });
		ASSERT_THAT(IsNotNull(SV));

		FCoverageStateTree Inner = CreateStateTree(SV, TEXT("ST_CovInner"));
		Track(Inner.Asset);
		ASSERT_THAT(IsTrue(Inner.IsValid()));
		ASSERT_THAT(IsTrue(AddVar(Inner.Asset, TEXT("Local"), FAnimNextParamType::GetType<float>(), TEXT("0.0"))));
		UStateTreeState& IA = Inner.Root->AddChildState(TEXT("InnerA"));
		UStateTreeState& IB = Inner.Root->AddChildState(TEXT("InnerB"));
		AddAnimationTask(IA, InnerSeqA, 0.0f);
		AddSetFloatTask(IA, SV, TEXT("InnerState"), 1.0f);
		{
			FStateTreeEditorNode& LocalWrite = AddEditorNode(IA.Tasks, &IA, FUAFStateTreeSetVariableTask::StaticStruct());
			FUAFStateTreeSetVariableTaskInstanceData& Data = LocalWrite.Instance.GetMutable<FUAFStateTreeSetVariableTaskInstanceData>();
			Data.Variable = FAnimNextVariableReference::FromName(TEXT("Local"), Inner.Asset);
			Data.Value.AddProperty(TEXT("Local"), EPropertyBagPropertyType::Float);
			Data.Value.SetValueFloat(TEXT("Local"), 7.0f);
		}
		AddFloatCompare(AddTransition(IA, EStateTreeTransitionTrigger::OnTick, &IB).Conditions, IA, SV, TEXT("InnerGo"), UE::StateTree::EComparisonOperator::Greater, 0.5);
		AddAnimationTask(IB, InnerSeqB, 0.0f);
		AddSetFloatTask(IB, SV, TEXT("InnerState"), 2.0f);
		// Report: once probed, the inner tree reports whether its own Local holds the value its first state wrote
		UStateTreeState& IReport = Inner.Root->AddChildState(TEXT("InnerReport"));
		{
			FStateTreeTransition& ToReport = AddTransition(IA, EStateTreeTransitionTrigger::OnTick, &IReport);
			AddFloatCompare(ToReport.Conditions, IA, SV, TEXT("InnerProbe"), UE::StateTree::EComparisonOperator::Greater, 0.5);
			AddFloatCompare(ToReport.Conditions, IA, Inner.Asset, TEXT("Local"), UE::StateTree::EComparisonOperator::Greater, 6.5);
			AddSetFloatTask(IReport, SV, TEXT("InnerLocalWritten"), 1.0f);
		}
		ASSERT_THAT(IsTrue(CompileStateTree(Inner)));

		FCoverageStateTree Outer = CreateStateTree(SV, TEXT("ST_CovOuter"));
		Track(Outer.Asset);
		ASSERT_THAT(IsTrue(Outer.IsValid()));
		ASSERT_THAT(IsTrue(AddVar(Outer.Asset, TEXT("Local"), FAnimNextParamType::GetType<float>(), TEXT("0.0"))));
		UStateTreeState& O1 = Outer.Root->AddChildState(TEXT("Outer1"));
		UStateTreeState& O2 = Outer.Root->AddChildState(TEXT("Outer2"));
		AddAnimNodeTask(O1, MakeStateTreeDesc(Inner.Asset), 0.0f);
		AddSetFloatTask(O1, SV, TEXT("OuterState"), 1.0f);
		AddFloatCompare(AddTransition(O1, EStateTreeTransitionTrigger::OnTick, &O2).Conditions, O1, SV, TEXT("OuterGo"), UE::StateTree::EComparisonOperator::Greater, 0.5);
		AddAnimationTask(O2, OuterOther, 0.0f);
		AddSetFloatTask(O2, SV, TEXT("OuterState"), 2.0f);
		AddFloatCompare(AddTransition(O2, EStateTreeTransitionTrigger::OnTick, &O1).Conditions, O2, SV, TEXT("OuterBack"), UE::StateTree::EComparisonOperator::Greater, 0.5);
		// Report: once probed, the outer tree reports that its own Local still holds its default, so it was not written
		UStateTreeState& OReport = Outer.Root->AddChildState(TEXT("OuterReport"));
		{
			FStateTreeTransition& ToReport = AddTransition(O1, EStateTreeTransitionTrigger::OnTick, &OReport);
			AddFloatCompare(ToReport.Conditions, O1, SV, TEXT("OuterProbe"), UE::StateTree::EComparisonOperator::Greater, 0.5);
			AddFloatCompare(ToReport.Conditions, O1, Outer.Asset, TEXT("Local"), UE::StateTree::EComparisonOperator::Less, 0.5);
			AddSetFloatTask(OReport, SV, TEXT("OuterLocalUntouched"), 1.0f);
		}

		TUniquePtr<FCoverageRunner> Runner;
		ASSERT_THAT(AreEqual(FString(), Launch(Outer, SV, Mesh, Runner)));
		Runner->Watch<float>(SV, TEXT("InnerState"));
		Runner->Watch<float>(SV, TEXT("OuterState"));
		Runner->Tick(Dt, 2);
		ASSERT_THAT(IsNear(1.0f, Runner->GetFloat(TEXT("OuterState")), 1.e-4f));
		ASSERT_THAT(IsNear(1.0f, Runner->GetFloat(TEXT("InnerState")), 1.e-4f, TEXT("Inner tree started inside the outer task")));
		ASSERT_THAT(IsNear(5.0f, Runner->ReadMarkerOr(-1.0f), 1.e-3f, TEXT("Outer blends into the inner tree's pose")));

		Runner->Set<float>(SV, TEXT("InnerGo"), 1.0f);
		Runner->Tick(Dt, 2);
		ASSERT_THAT(IsNear(2.0f, Runner->GetFloat(TEXT("InnerState")), 1.e-4f, TEXT("Inner transitions fire while ticking inside the outer")));
		ASSERT_THAT(IsNear(6.0f, Runner->ReadMarkerOr(-1.0f), 1.e-3f));

		Runner->Set<float>(SV, TEXT("OuterGo"), 1.0f);
		Runner->Tick(Dt, 2);
		ASSERT_THAT(IsNear(2.0f, Runner->GetFloat(TEXT("OuterState")), 1.e-4f));
		ASSERT_THAT(IsNear(9.0f, Runner->ReadMarkerOr(-1.0f), 1.e-3f));

		Runner->Set<float>(SV, TEXT("OuterGo"), 0.0f);
		Runner->Set<float>(SV, TEXT("InnerGo"), 0.0f);
		Runner->Set<float>(SV, TEXT("OuterBack"), 1.0f);
		Runner->Tick(Dt, 2);
		ASSERT_THAT(IsNear(1.0f, Runner->GetFloat(TEXT("OuterState")), 1.e-4f, TEXT("Outer re-entered")));
		ASSERT_THAT(IsNear(1.0f, Runner->GetFloat(TEXT("InnerState")), 1.e-4f, TEXT("Inner tree restarts at its first state")));
		ASSERT_THAT(IsNear(5.0f, Runner->ReadMarkerOr(-1.0f), 1.e-3f));

		// Inner variables are isolated: the inner tree's Local was written, the outer tree's same-named Local was not.
		// Each tree reports what its own Local holds through a shared variable, once probed
		Runner->Watch<float>(SV, TEXT("InnerLocalWritten"));
		Runner->Watch<float>(SV, TEXT("OuterLocalUntouched"));
		Runner->Set<float>(SV, TEXT("InnerProbe"), 1.0f);
		Runner->Tick(Dt, 2);
		ASSERT_THAT(IsNear(1.0f, Runner->GetFloat(TEXT("InnerLocalWritten")), 1.e-4f, TEXT("Inner Local written by the inner tree")));
		ASSERT_THAT(IsNear(0.0f, Runner->GetFloat(TEXT("OuterLocalUntouched")), 1.e-4f, TEXT("The outer tree has not reported yet")));
		Runner->Set<float>(SV, TEXT("OuterProbe"), 1.0f);
		Runner->Tick(Dt, 2);
		ASSERT_THAT(IsNear(1.0f, Runner->GetFloat(TEXT("OuterLocalUntouched")), 1.e-4f, TEXT("Outer Local untouched by the inner tree")));
	}

	// CovID: G3-034 - UAF State Tree schema rejects evaluators, utility considerations and Blueprint nodes
	TEST_METHOD(Schema_RejectsEvaluatorsUtilityAndBlueprintNodes)
	{
		using namespace UE::UAF::Coverage::StateTree;

		const UStateTreeAnimNextSchema* Schema = GetDefault<UStateTreeAnimNextSchema>();
		ASSERT_THAT(IsFalse(Schema->AllowEvaluators(), TEXT("Evaluators not allowed")));
		ASSERT_THAT(IsFalse(Schema->AllowUtilityConsiderations(), TEXT("Utility considerations not allowed")));
		ASSERT_THAT(IsFalse(Schema->IsClassAllowed(UStateTreeTaskBlueprintBase::StaticClass()), TEXT("Blueprint tasks not offered")));
		ASSERT_THAT(IsFalse(Schema->IsClassAllowed(UStateTreeConditionBlueprintBase::StaticClass()), TEXT("Blueprint conditions not offered")));
		ASSERT_THAT(IsTrue(Schema->IsStructAllowed(FUAFAnimationTask::StaticStruct())));
		ASSERT_THAT(IsTrue(Schema->IsStructAllowed(FUAFStateTreeSetVariableTask::StaticStruct())));
		ASSERT_THAT(IsTrue(Schema->IsStructAllowed(UE::UAF::StateTree::FUAFFloatCompareCondition::StaticStruct())));

		// Authored anyway (e.g. pasted): schema validation strips them before compile
		FCoverageStateTree Tree = CreateStateTree(nullptr, TEXT("ST_CovSchema"));
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& S = Tree.Root->AddChildState(TEXT("S"));
		AddEditorNode(Tree.EditorData->Evaluators, Tree.EditorData, FUAFTestEvaluator::StaticStruct());
		AddEditorNode(S.Considerations, &S, FStateTreeConstantConsideration::StaticStruct());
		TestRunner->AddExpectedMessage(TEXT("Resetting Evaluators due to current schema restrictions"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 0);
		TestRunner->AddExpectedMessage(TEXT("Resetting Utility Considerations"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 0);
		UStateTreeEditingSubsystem::ValidateStateTree(Tree.Asset->StateTree);
		ASSERT_THAT(AreEqual(0, Tree.EditorData->Evaluators.Num(), TEXT("Evaluators stripped")));
		ASSERT_THAT(AreEqual(0, S.Considerations.Num(), TEXT("Considerations stripped")));
		FString Log;
		ASSERT_THAT(IsTrue(CompileInnerStateTree(Tree, Log), *Log));
	}

	// CovID: G3-036 - Shared Variables import: a tree binding to variables of a Shared Variables asset it does not import.
	// A tree is compiled without knowing which System will run it, so the same tree compiles the same way whether or not
	// its host imports SV: the UAF compile warns that the tree has no Shared Variables entry for SV. Whether the binding
	// resolves is only known at runtime, where an unresolved binding warns that it falls back to its constant.
	TEST_METHOD(SharedVariables_ImportResolution)
	{
		using namespace UE::UAF::Coverage::StateTree;

		// Every UAF compile of a tree that does not import SV reports the missing entry. Under automation the compiler's script
		// exception handler logs it at Verbose (Warning otherwise), so it is only suppressed test-wide and counted per compile.
		// Captures below take every verbosity: an expected message reaches output devices below its logged verbosity.
		const TCHAR* MissingEntryWarning = UE::UAF::Coverage::MissingSharedVariablesEntryWarning;
		TestRunner->AddExpectedMessagePlain(MissingEntryWarning, EAutomationExpectedMessageFlags::Contains, -1);

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* Seq = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);
		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_Import"), { TEXT("Input"), TEXT("StateId") });
		ASSERT_THAT(IsNotNull(SV));

		// Unresolved runtime read of SV.Input. The provider name is left out: the name the binding reports for SV is not
		// SV->GetName(), and each capture below only spans one runner anyway.
		const TCHAR* UnresolvedInputWarning = TEXT("Binding to variable 'Input' of '");
		TestRunner->AddExpectedMessagePlain(UnresolvedInputWarning, ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);

		auto BuildTree = [&](FCoverageStateTree& OutTree)
		{
			// The tree does NOT import SV; its condition and task still bind to SV variables
			OutTree = CreateStateTree(nullptr);
			Track(OutTree.Asset);
			if (!OutTree.IsValid())
			{
				return false;
			}
			UStateTreeState& Idle = OutTree.Root->AddChildState(TEXT("Idle"));
			UStateTreeState& Moving = OutTree.Root->AddChildState(TEXT("Moving"));
			AddAnimationTask(Idle, Seq, 0.0f);
			AddSetFloatTask(Idle, SV, TEXT("StateId"), 1.0f);
			AddFloatCompare(AddTransition(Idle, EStateTreeTransitionTrigger::OnTick, &Moving).Conditions, Idle, SV, TEXT("Input"), UE::StateTree::EComparisonOperator::Greater, 0.1);
			AddSetFloatTask(Moving, SV, TEXT("StateId"), 2.0f);
			return true;
		};

		// The host System imports SV: the tree's bindings resolve through the host chain (docs mismatch: DOC-053/DOC-049
		// say the bindings stay unresolved)
		FCoverageStateTree Tree;
		ASSERT_THAT(IsTrue(BuildTree(Tree)));
		FString Log;
		ASSERT_THAT(IsTrue(CompileInnerStateTree(Tree, Log), *Log));
		{
			UE::UAF::Coverage::FLogCapture Capture(NAME_None, ELogVerbosity::VeryVerbose);
			TUniquePtr<FCoverageRunner> Runner;
			ASSERT_THAT(AreEqual(FString(), Launch(Tree, SV, Mesh, Runner)));
			ASSERT_THAT(IsTrue(Capture.CountContaining(MissingEntryWarning) > 0, TEXT("The tree-level compile warns about the missing entry even when the host imports SV")));
			Runner->Watch<float>(SV, TEXT("StateId"));
			Runner->Tick(Dt, 2);
			ASSERT_THAT(IsNear(1.0f, Runner->GetFloat(TEXT("StateId")), 1.e-4f));
			Runner->Set<float>(SV, TEXT("Input"), 0.5f);
			Runner->Tick(Dt);
			ASSERT_THAT(IsNear(2.0f, Runner->GetFloat(TEXT("StateId")), 1.e-4f, TEXT("Binding resolves through the importing System")));
			ASSERT_THAT(AreEqual(0, Capture.CountContaining(UnresolvedInputWarning), TEXT("A binding resolved through the host does not warn")));
		}

		// Nothing imports SV: the inner State Tree compile only checks that required bindings are set, so it still passes
		FCoverageStateTree Orphan;
		ASSERT_THAT(IsTrue(BuildTree(Orphan)));
		ASSERT_THAT(IsTrue(CompileInnerStateTree(Orphan, Log), *Log));
		{
			UE::UAF::Coverage::FLogCapture Capture(NAME_None, ELogVerbosity::VeryVerbose);
			ASSERT_THAT(IsTrue(CompileStateTree(Orphan)));
			// Both Set Variable tasks also write SV, so only the lines that aren't theirs show the condition's binding is reported.
			const int32 BindingWarningCount = Capture.CountContaining(MissingEntryWarning) - Capture.CountContaining(TEXT("Set Variable in state '"));
			ASSERT_THAT(IsTrue(BindingWarningCount > 0, TEXT("The UAF compile of the orphan tree warns about the condition's missing entry")));
			ASSERT_THAT(IsTrue(UUAFRigVMAssetLibrary::GetCompilationState(Orphan.Asset) == EAnimNextRigVMAssetState::CompiledWithWarnings));
		}

		// Run a read-only orphan tree in a System that does not import SV either. The Set Variable writes are left out:
		// a failed write fails the state, so the transition condition would never be evaluated.
		FCoverageStateTree ReadOnlyOrphan = CreateStateTree(nullptr);
		Track(ReadOnlyOrphan.Asset);
		ASSERT_THAT(IsTrue(ReadOnlyOrphan.IsValid()));
		{
			UStateTreeState& Idle = ReadOnlyOrphan.Root->AddChildState(TEXT("Idle"));
			UStateTreeState& Moving = ReadOnlyOrphan.Root->AddChildState(TEXT("Moving"));
			AddAnimationTask(Idle, Seq, 0.0f);
			AddFloatCompare(AddTransition(Idle, EStateTreeTransitionTrigger::OnTick, &Moving).Conditions, Idle, SV, TEXT("Input"), UE::StateTree::EComparisonOperator::Greater, 0.1);
			AddAnimationTask(Moving, Seq, 0.0f);
		}
		{
			UE::UAF::Coverage::FLogCapture Capture(NAME_None, ELogVerbosity::VeryVerbose);
			TUniquePtr<FCoverageRunner> Runner;
			ASSERT_THAT(AreEqual(FString(), Launch(ReadOnlyOrphan, nullptr, Mesh, Runner)));
			Runner->Tick(Dt, 5);
			const int32 UnresolvedCount = Capture.CountContaining(UnresolvedInputWarning);
			ASSERT_THAT(AreEqual(1, UnresolvedCount, *FString::Printf(TEXT("The unresolved binding warns once, not every evaluation (warned %d times)"), UnresolvedCount)));
		}
	}

	// CovID: G3-042 - Undo / redo of adding states, a task and a transition restores the exact structure
	TEST_METHOD(UndoRedo_StatesTasksTransitions)
	{
		using namespace UE::UAF::Coverage::StateTree;

		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_Undo"), { TEXT("StateId") });
		ASSERT_THAT(IsNotNull(SV));
		FCoverageStateTree Tree = CreateStateTree(SV, TEXT("ST_CovUndo"));
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState* Root = Tree.Root;
		ASSERT_THAT(AreEqual(0, Root->Children.Num()));

		{
			FScopedTransaction Transaction(NSLOCTEXT("UAFCov", "AddA", "Add A"));
			Root->Modify();
			Root->AddChildState(TEXT("A"));
		}
		{
			FScopedTransaction Transaction(NSLOCTEXT("UAFCov", "AddB", "Add B"));
			Root->Modify();
			Root->AddChildState(TEXT("B"));
		}
		UStateTreeState* A = Root->Children[0];
		UStateTreeState* B = Root->Children[1];
		{
			FScopedTransaction Transaction(NSLOCTEXT("UAFCov", "AddTask", "Add Task"));
			A->Modify();
			AddSetFloatTask(*A, SV, TEXT("StateId"), 1.0f);
		}
		{
			FScopedTransaction Transaction(NSLOCTEXT("UAFCov", "AddTransition", "Add Transition"));
			A->Modify();
			A->AddTransition(EStateTreeTransitionTrigger::OnTick, EStateTreeTransitionType::GotoState, B);
		}
		const FGuid TaskId = A->Tasks[0].ID;
		const FGuid TransitionId = A->Transitions[0].ID;

		ASSERT_THAT(IsTrue(GEditor->UndoTransaction()));
		ASSERT_THAT(AreEqual(0, A->Transitions.Num(), TEXT("Undo transition")));
		ASSERT_THAT(IsTrue(GEditor->UndoTransaction()));
		ASSERT_THAT(AreEqual(0, A->Tasks.Num(), TEXT("Undo task")));
		ASSERT_THAT(IsTrue(GEditor->UndoTransaction()));
		ASSERT_THAT(AreEqual(1, Root->Children.Num(), TEXT("Undo state B")));
		ASSERT_THAT(IsTrue(GEditor->UndoTransaction()));
		ASSERT_THAT(AreEqual(0, Root->Children.Num(), TEXT("Undo state A")));

		ASSERT_THAT(IsTrue(GEditor->RedoTransaction()));
		ASSERT_THAT(IsTrue(GEditor->RedoTransaction()));
		ASSERT_THAT(AreEqual(2, Root->Children.Num(), TEXT("Redo both states")));
		ASSERT_THAT(IsTrue(Root->Children[0] == A && Root->Children[1] == B && A->Name == FName(TEXT("A")) && B->Name == FName(TEXT("B")), TEXT("Same state objects and names")));
		ASSERT_THAT(IsTrue(GEditor->RedoTransaction()));
		ASSERT_THAT(IsTrue(A->Tasks.Num() == 1 && A->Tasks[0].ID == TaskId, TEXT("Redo task with its id")));
		ASSERT_THAT(IsTrue(GEditor->RedoTransaction()));
		ASSERT_THAT(IsTrue(A->Transitions.Num() == 1 && A->Transitions[0].ID == TransitionId && A->Transitions[0].State.ID == B->ID, TEXT("Redo transition targeting B")));
		FString Log;
		ASSERT_THAT(IsTrue(CompileInnerStateTree(Tree, Log), *Log));
	}

	// CovID: G3-047 - A state with Required Event To Enter is only selected once the event is present
	TEST_METHOD(RequiredEventToEnter_OnlyEntersOnEvent)
	{
		using namespace UE::UAF::Coverage::StateTree;

		USkeletalMesh* Mesh = LoadCube();
		ASSERT_THAT(IsNotNull(Mesh));
		UAnimSequence* Seq = MakeMarkerSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 1.0f, 1.0f, true);
		const FGameplayTag GoEvent = CovTag(TEXT("Cov.StateTree.Go"));
		ASSERT_THAT(IsTrue(GoEvent.IsValid()));

		UUAFSharedVariables* SV = MakeFloatSV(TEXT("SV_CovST_Event"), { TEXT("StateId") });
		ASSERT_THAT(IsNotNull(SV));
		FCoverageStateTree Tree = CreateStateTree(SV);
		Track(Tree.Asset);
		ASSERT_THAT(IsTrue(Tree.IsValid()));
		UStateTreeState& A = Tree.Root->AddChildState(TEXT("A"));
		UStateTreeState& Gated = Tree.Root->AddChildState(TEXT("Gated"));
		AddAnimationTask(A, Seq, 0.0f);
		AddSetFloatTask(A, SV, TEXT("StateId"), 1.0f);
		{
			FStateTreeEditorNode& Sender = AddEditorNode(A.Tasks, &A, FUAFSendEventTask::StaticStruct());
			FUAFSendEventTask& Task = Sender.Node.GetMutable<FUAFSendEventTask>();
			Task.EventTag = GoEvent;
			Task.SendOnTick = 6;
		}
		AddTransition(A, EStateTreeTransitionTrigger::OnTick, &Gated);
		Gated.bHasRequiredEventToEnter = true;
		Gated.RequiredEventToEnter = FStateTreeEventDesc(GoEvent);
		AddSetFloatTask(Gated, SV, TEXT("StateId"), 2.0f);

		TUniquePtr<FCoverageRunner> Runner;
		ASSERT_THAT(AreEqual(FString(), Launch(Tree, SV, Mesh, Runner)));
		Runner->Watch<float>(SV, TEXT("StateId"));
		int32 EnteredFrame = INDEX_NONE;
		for (int32 Frame = 1; Frame <= 12 && EnteredFrame == INDEX_NONE; ++Frame)
		{
			Runner->Tick(Dt);
			if (FMath::IsNearlyEqual(Runner->GetFloat(TEXT("StateId")), 2.0f))
			{
				EnteredFrame = Frame;
			}
		}
		ASSERT_THAT(IsTrue(EnteredFrame != INDEX_NONE, TEXT("Gated entered once the event was sent")));
		ASSERT_THAT(IsTrue(EnteredFrame >= 6 && EnteredFrame <= 8, *FString::Printf(TEXT("Not before the event (tick 6); entered at frame %d"), EnteredFrame)));
	}

	// CovID: G3-037 - State Tree structural edits are not compiled while PIE runs; they apply once PIE has ended
	// CovID: G3-038 - Variable edits on the same asset do recompile live during PIE (only the State Tree pass is skipped)
	TEST_METHOD(PIE_StateTreeCompileSkippedDuringPlay)
	{
		TSharedPtr<UE::UAF::Coverage::StateTree::FCoverageStateTree> Tree = MakeShared<UE::UAF::Coverage::StateTree::FCoverageStateTree>();
		TSharedPtr<int32> StatesBefore = MakeShared<int32>(0);
		TestCommandBuilder
			.Do(TEXT("Build and compile a tree, then start PIE"), [this, Tree, StatesBefore]()
			{
				// PIE under -nullrhi: ImGui cannot create its textures (unrelated to this test)
				TestRunner->AddExpectedError(TEXT("Failed to generate dynamic image resource"), EAutomationExpectedErrorFlags::Contains, -1);
				using namespace UE::UAF::Coverage::StateTree;
				*Tree = CreateStateTree(nullptr, TEXT("ST_CovPIE"));
				Track(Tree->Asset);
				ASSERT_THAT(IsTrue(Tree->IsValid()));
				Tree->Root->AddChildState(TEXT("A"));
				ASSERT_THAT(IsTrue(CompileStateTree(*Tree)));
				*StatesBefore = CountStateNodes(Tree->Asset->StateTree);
				ASSERT_THAT(IsFalse(UStateTreeEditingSubsystem::NeedsRecompile(Tree->Asset->StateTree)));
				GEditor->RequestPlaySession(FRequestPlaySessionParams());
			})
			.Until(TEXT("PIE running"), []() { return GEditor->IsPlaySessionInProgress(); }, FTimespan::FromSeconds(60))
			.Then(TEXT("Add a state and compile during PIE"), [this, Tree, StatesBefore]()
			{
				using namespace UE::UAF::Coverage::StateTree;
				ASSERT_THAT(IsTrue(GEditor->IsPlaySessionInProgress()));
				Tree->Root->AddChildState(TEXT("B"));
				ASSERT_THAT(IsTrue(Tree->Asset->FindVariableDescByName(TEXT("PIEVar")) == nullptr));
				ASSERT_THAT(IsTrue(AddVar(Tree->Asset, TEXT("PIEVar"), FAnimNextParamType::GetType<float>(), TEXT("4.0"))));
				UUAFRigVMAssetLibrary::RecompileVM(Tree->Asset);
				ASSERT_THAT(IsTrue(Tree->Asset->FindVariableDescByName(TEXT("PIEVar")) != nullptr, TEXT("Variable edit compiled live during PIE")));
				ASSERT_THAT(AreEqual(*StatesBefore, CountStateNodes(Tree->Asset->StateTree), TEXT("Compiled tree unchanged during PIE")));
				ASSERT_THAT(IsTrue(UStateTreeEditingSubsystem::NeedsRecompile(Tree->Asset->StateTree), TEXT("Edit still pending")));
				GEditor->RequestEndPlayMap();
			})
			.Until(TEXT("PIE ended"), []() { return !GEditor->IsPlaySessionInProgress(); }, FTimespan::FromSeconds(60))
			.Then(TEXT("Recompile after PIE applies the edit"), [this, Tree, StatesBefore]()
			{
				using namespace UE::UAF::Coverage::StateTree;
				ASSERT_THAT(IsTrue(CompileStateTree(*Tree)));
				ASSERT_THAT(AreEqual(*StatesBefore + 1, CountStateNodes(Tree->Asset->StateTree), TEXT("New state compiled after PIE")));
				ASSERT_THAT(IsFalse(UStateTreeEditingSubsystem::NeedsRecompile(Tree->Asset->StateTree)));
			});
	}

	// Text signature of a tree's authored structure: states, task types, Set Variable targets, transitions and condition bindings
	static FString DescribeTree(const UAnimNextStateTree* InAsset)
	{
		const UStateTreeEditorData* EditorData = InAsset && InAsset->StateTree ? Cast<UStateTreeEditorData>(InAsset->StateTree->EditorData) : nullptr;
		if (EditorData == nullptr)
		{
			return TEXT("<no editor data>");
		}
		FString Out;
		auto DescribeBinding = [](const FBindableValueBase* InBindable) -> FString
		{
			const FUAFPropertyBinding* Binding = InBindable ? InBindable->GetBinding() : nullptr;
			return Binding ? FString::Printf(TEXT("%s@%s"), *Binding->SourceVariable.GetName().ToString(), *GetPathNameSafe(Binding->SourceVariable.GetObject())) : FString(TEXT("unbound"));
		};
		EditorData->VisitHierarchy([&Out, &DescribeBinding](UStateTreeState& State, UStateTreeState* Parent)
		{
			Out += FString::Printf(TEXT("[%s<%s type=%d]"), *State.Name.ToString(), Parent ? *Parent->Name.ToString() : TEXT("-"), static_cast<int32>(State.Type));
			for (const FStateTreeEditorNode& Task : State.Tasks)
			{
				Out += FString::Printf(TEXT(" T:%s"), *GetNameSafe(Task.Node.GetScriptStruct()));
				if (const FUAFStateTreeSetVariableTaskInstanceData* Data = Task.Instance.GetPtr<FUAFStateTreeSetVariableTaskInstanceData>())
				{
					Out += FString::Printf(TEXT("(%s@%s)"), *Data->Variable.GetName().ToString(), *GetPathNameSafe(Data->Variable.GetObject()));
				}
			}
			for (const FStateTreeTransition& Transition : State.Transitions)
			{
				Out += FString::Printf(TEXT(" X:%s/%d/%d"), *Transition.State.Name.ToString(), static_cast<int32>(Transition.Trigger), static_cast<int32>(Transition.Priority));
				for (const FStateTreeEditorNode& Condition : Transition.Conditions)
				{
					Out += FString::Printf(TEXT(" C:%s"), *GetNameSafe(Condition.Node.GetScriptStruct()));
					if (const UE::UAF::StateTree::FUAFFloatCompareCondition* Float = Condition.Node.GetPtr<UE::UAF::StateTree::FUAFFloatCompareCondition>())
					{
						Out += FString::Printf(TEXT("(%s %d %.2f)"), *DescribeBinding(&Float->Value), static_cast<int32>(Float->Operator), Float->CompareValue.GetConstantValue());
					}
				}
			}
			return EStateTreeVisitor::Continue;
		});
		return Out;
	}

	// CovID: G3-040 - Save, unload and reload a UAF State Tree: states, transitions, tasks and binding paths survive; it compiles clean
	TEST_METHOD(SaveReload_PreservesStructureAndBindings)
	{
		using namespace UE::UAF::Coverage::StateTree;

		// Unloads the packages and deletes the folder when the test ends, pass or fail
		const UE::UAF::Coverage::FScopedCoverageContentFolder Folder(TEXT("/Game/__CovTest/StateTree"));
		const FString SVPackageName = Folder.GetPackageName(TEXT("SV_CovSaveReload"));
		const FString STPackageName = Folder.GetPackageName(TEXT("ST_CovSaveReload"));
		const FString SVFile = Folder.GetFilename(SVPackageName);
		const FString STFile = Folder.GetFilename(STPackageName);

		UPackage* SVPackage = CreatePackage(*SVPackageName);
		UUAFSharedVariables* SV = Cast<UUAFSharedVariables>(NewObject<UUAFSharedVariablesFactory>(GetTransientPackage())->FactoryCreateNew(
			UUAFSharedVariables::StaticClass(), SVPackage, TEXT("SV_CovSaveReload"), RF_Public | RF_Standalone, nullptr, GWarn));
		ASSERT_THAT(IsNotNull(SV));
		ASSERT_THAT(IsTrue(AddVar(SV, TEXT("Speed"), FAnimNextParamType::GetType<float>(), TEXT("0.0"))));
		ASSERT_THAT(IsTrue(AddVar(SV, TEXT("StateId"), FAnimNextParamType::GetType<float>(), TEXT("0.0"))));
		UUAFRigVMAssetLibrary::RecompileVM(SV);

		UPackage* STPackage = CreatePackage(*STPackageName);
		FCoverageStateTree Tree;
		Tree.Asset = Cast<UAnimNextStateTree>(static_cast<UFactory*>(NewObject<UAnimNextStateTreeFactory>(GetTransientPackage()))->FactoryCreateNew(
			UAnimNextStateTree::StaticClass(), STPackage, TEXT("ST_CovSaveReload"), RF_Public | RF_Standalone, nullptr, GWarn));
		ASSERT_THAT(IsNotNull(Tree.Asset));
		ASSERT_THAT(IsNotNull(UAFTestsUtilities::AddSharedVariables(Tree.Asset, SV)));
		Tree.EditorData = Cast<UStateTreeEditorData>(Tree.Asset->StateTree->EditorData);
		Tree.Root = Tree.EditorData->SubTrees[0];
		UStateTreeState& Idle = Tree.Root->AddChildState(TEXT("Idle"));
		UStateTreeState& Walk = Tree.Root->AddChildState(TEXT("Walk"));
		UStateTreeState& Run = Tree.Root->AddChildState(TEXT("Run"));
		AddSetFloatTask(Idle, SV, TEXT("StateId"), 1.0f);
		AddSetFloatTask(Walk, SV, TEXT("StateId"), 2.0f);
		AddSetFloatTask(Run, SV, TEXT("StateId"), 3.0f, EStateTreeFunctionCallFrequency::OnTick);
		AddFloatCompare(AddTransition(Idle, EStateTreeTransitionTrigger::OnTick, &Walk).Conditions, Idle, SV, TEXT("Speed"), UE::StateTree::EComparisonOperator::Greater, 10.0);
		AddFloatCompare(AddTransition(Walk, EStateTreeTransitionTrigger::OnTick, &Run, EStateTreeTransitionPriority::High).Conditions, Walk, SV, TEXT("Speed"), UE::StateTree::EComparisonOperator::GreaterOrEqual, 300.0);
		AddFloatCompare(AddTransition(Run, EStateTreeTransitionTrigger::OnTick, &Idle).Conditions, Run, SV, TEXT("Speed"), UE::StateTree::EComparisonOperator::Less, 1.0);
		ASSERT_THAT(IsTrue(CompileStateTree(Tree)));
		const FString Before = DescribeTree(Tree.Asset);
		const FString AssetPath = Tree.Asset->GetPathName();

		FSavePackageArgs SaveArgs;
		SaveArgs.TopLevelFlags = RF_Public | RF_Standalone;
		ASSERT_THAT(IsTrue(UPackage::SavePackage(SVPackage, SV, *SVFile, SaveArgs), TEXT("Shared Variables saved")));
		ASSERT_THAT(IsTrue(UPackage::SavePackage(STPackage, Tree.Asset, *STFile, SaveArgs), TEXT("State Tree saved")));
		ASSERT_THAT(IsTrue(IFileManager::Get().FileExists(*STFile)));

		Tree = FCoverageStateTree();
		const TArray<UPackage*> ToUnload = { STPackage };
		ASSERT_THAT(IsTrue(UPackageTools::UnloadPackages(ToUnload), TEXT("State Tree package unloaded")));
		UE::UAF::Tests::FUtils::CleanupAfterTests();
		ASSERT_THAT(IsNull(FindObject<UAnimNextStateTree>(nullptr, *AssetPath), TEXT("Unloaded")));

		UAnimNextStateTree* Reloaded = LoadObject<UAnimNextStateTree>(nullptr, *AssetPath);
		ASSERT_THAT(IsNotNull(Reloaded));
		const FString After = DescribeTree(Reloaded);
		ASSERT_THAT(AreEqual(Before, After, TEXT("Structure and binding paths identical after reload")));
		FCoverageStateTree ReloadedTree;
		ReloadedTree.Asset = Reloaded;
		ReloadedTree.EditorData = Cast<UStateTreeEditorData>(Reloaded->StateTree->EditorData);
		ReloadedTree.Root = ReloadedTree.EditorData ? ReloadedTree.EditorData->SubTrees[0].Get() : nullptr;
		FString Log;
		ASSERT_THAT(IsTrue(CompileInnerStateTree(ReloadedTree, Log), *Log));
		ASSERT_THAT(IsTrue(CompileStateTree(ReloadedTree), TEXT("Reloaded tree compiles clean")));
	}
};

} // namespace UE::UAF::Coverage::StateTree

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
