// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "EditMeshSkeletonTool.h"

#include "BaseBehaviors/ClickDragBehavior.h"
#include "BaseBehaviors/MouseHoverBehavior.h"
#include "BaseGizmos/CombinedTransformGizmo.h"
#include "BaseGizmos/TransformGizmoUtil.h"
#include "BaseGizmos/TransformProxy.h"
#include "CanvasItem.h"
#include "CanvasTypes.h"
#include "ContextObjectStore.h"
#include "Dataflow/DataflowContextObject.h"
#include "Dataflow/DataflowEdNode.h"
#include "Dataflow/DataflowMesh.h"
#include "Dataflow/DataflowObjectInterface.h"
#include "Dataflow/DataflowRenderingViewMode.h"
#include "DataflowSkeletonEditNodeBase.h"
#include "Engine/Engine.h"
#include "InteractiveGizmoManager.h"
#include "InteractiveToolChange.h"
#include "InteractiveToolManager.h"
#include "SceneView.h"
#include "ToolContextInterfaces.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(EditMeshSkeletonTool)

#define LOCTEXT_NAMESPACE "DataflowEditMeshSkeletonTool"

namespace UE::Dataflow::Skeleton::Private
{
	/** Undo step of the tool session : the edits before and after the change */
	class FEditMeshSkeletonEditsChange : public FToolCommandChange
	{
	public:
		FEditMeshSkeletonEditsChange(const FDataflowSkeletonEdits& InEditsBefore, const FDataflowSkeletonEdits& InEditsAfter)
			: EditsBefore(InEditsBefore)
			, EditsAfter(InEditsAfter)
		{}

		virtual void Apply(UObject* Object) override
		{
			if (UDataflowEditMeshSkeletonTool* Tool = Cast<UDataflowEditMeshSkeletonTool>(Object))
			{
				Tool->RestoreSessionEdits(EditsAfter);
			}
		}

		virtual void Revert(UObject* Object) override
		{
			if (UDataflowEditMeshSkeletonTool* Tool = Cast<UDataflowEditMeshSkeletonTool>(Object))
			{
				Tool->RestoreSessionEdits(EditsBefore);
			}
		}

		virtual bool HasExpired(UObject* Object) const override
		{
			// the session edits are gone once the tool is closed, the node change is its own transaction
			const UDataflowEditMeshSkeletonTool* Tool = Cast<UDataflowEditMeshSkeletonTool>(Object);
			return !Tool || !Tool->IsSessionActive();
		}

		virtual FString ToString() const override
		{
			return TEXT("FEditMeshSkeletonEditsChange");
		}

	private:
		FDataflowSkeletonEdits EditsBefore;
		FDataflowSkeletonEdits EditsAfter;
	};

	static const FLinearColor ChainColors[] =
	{
		FLinearColor(0.91f, 0.77f, 0.28f),
		FLinearColor(0.31f, 0.64f, 1.00f),
		FLinearColor(1.00f, 0.60f, 0.24f),
		FLinearColor(0.88f, 0.36f, 0.84f),
		FLinearColor(0.30f, 0.79f, 0.48f),
		FLinearColor(0.95f, 0.40f, 0.40f),
		FLinearColor(0.45f, 0.85f, 0.85f),
		FLinearColor(0.70f, 0.60f, 1.00f),
	};

	static void ComputeComponentPoses(TConstArrayView<int32> ParentIndices, TConstArrayView<FTransform> LocalPoses, TArray<FTransform>& OutComponentPoses)
	{
		OutComponentPoses.SetNum(LocalPoses.Num());
		for (int32 BoneIndex = 0; BoneIndex < LocalPoses.Num(); ++BoneIndex)
		{
			const int32 ParentIndex = ParentIndices[BoneIndex];
			OutComponentPoses[BoneIndex] = (ParentIndex != INDEX_NONE) ? LocalPoses[BoneIndex] * OutComponentPoses[ParentIndex] : LocalPoses[BoneIndex];
		}
	}

	/** Same edits regardless of their order, as each bone has a single edit (exact compare, undo restores exact copies and a small typed change still counts) */
	static bool AreEditsEqual(const FDataflowSkeletonEdits& EditsA, const FDataflowSkeletonEdits& EditsB)
	{
		if (EditsA.BoneEdits.Num() != EditsB.BoneEdits.Num())
		{
			return false;
		}
		for (const FDataflowSkeletonBoneEdit& EditA : EditsA.BoneEdits)
		{
			const FDataflowSkeletonBoneEdit* EditB = EditsB.FindBoneEdit(EditA.BoneName);
			if (!EditB || EditB->bChildrenStay != EditA.bChildrenStay || !EditB->LocalTransform.Equals(EditA.LocalTransform, 0.))
			{
				return false;
			}
		}
		return true;
	}

	/** Project a point to viewport pixels, false when it is behind the camera (WorldToPixel would flip it back onto the screen) */
	static bool ProjectToPixel(const FSceneView& SceneView, const FVector& WorldPosition, FVector2D& OutPixelPosition)
	{
		const FVector4 ScreenPoint = SceneView.WorldToScreen(WorldPosition);
		return ScreenPoint.W > UE_KINDA_SMALL_NUMBER && SceneView.ScreenToPixel(ScreenPoint, OutPixelPosition);
	}

	static void DrawCircle(FCanvas* Canvas, const FVector2D& Center, float Radius, const FLinearColor& Color, float Thickness)
	{
		constexpr int32 NumSegments = 16;
		FVector2D Previous = Center + FVector2D(Radius, 0.);
		for (int32 Segment = 1; Segment <= NumSegments; ++Segment)
		{
			const double Angle = UE_TWO_PI * Segment / NumSegments;
			const FVector2D Current = Center + FVector2D(FMath::Cos(Angle), FMath::Sin(Angle)) * Radius;
			FCanvasLineItem Line(Previous, Current);
			Line.SetColor(Color);
			Line.LineThickness = Thickness;
			Canvas->DrawItem(Line);
			Previous = Current;
		}
	}
}

//------------------------------------------------------------------------------
// Properties
//------------------------------------------------------------------------------

void UDataflowEditMeshSkeletonToolProperties::ResetBone()
{
	if (UDataflowEditMeshSkeletonTool* Tool = ToolWeak.Get())
	{
		Tool->ResetSelectedBone();
	}
}

void UDataflowEditMeshSkeletonToolProperties::ResetChain()
{
	if (UDataflowEditMeshSkeletonTool* Tool = ToolWeak.Get())
	{
		Tool->ResetSelectedChain();
	}
}

void UDataflowEditMeshSkeletonToolProperties::ResetAll()
{
	if (UDataflowEditMeshSkeletonTool* Tool = ToolWeak.Get())
	{
		Tool->ResetAllBones();
	}
}

TArray<FName> UDataflowEditMeshSkeletonToolProperties::GetBoneNameOptions() const
{
	const UDataflowEditMeshSkeletonTool* Tool = ToolWeak.Get();
	return Tool ? TArray<FName>(Tool->GetBoneNames()) : TArray<FName>();
}

//------------------------------------------------------------------------------
// Builder
//------------------------------------------------------------------------------

void UDataflowEditMeshSkeletonToolBuilder::GetSupportedConstructionViewModes(const UDataflowContextObject& ContextObject, TArray<const UE::Dataflow::IDataflowConstructionViewMode*>& Modes) const
{
	// matches UE::Dataflow::FDataflowConstruction3DViewMode::Name, which lives in a module we cannot include from here
	static const FName Construction3DViewModeName = TEXT("3DView");
	if (const UE::Dataflow::IDataflowConstructionViewMode* ViewMode = UE::Dataflow::FRenderingViewModeFactory::GetInstance().GetViewMode(Construction3DViewModeName))
	{
		Modes.Add(ViewMode);
	}
}

bool UDataflowEditMeshSkeletonToolBuilder::CanBuildTool(const FToolBuilderState& SceneState) const
{
	const UDataflowContextObject* ContextObject = SceneState.ToolManager ? SceneState.ToolManager->GetContextObjectStore()->FindContext<UDataflowContextObject>() : nullptr;
	return ContextObject && ContextObject->GetSelectedNodeOfType<FDataflowSkeletonEditNodeBase>();
}

UInteractiveTool* UDataflowEditMeshSkeletonToolBuilder::BuildTool(const FToolBuilderState& SceneState) const
{
	UDataflowEditMeshSkeletonTool* Tool = NewObject<UDataflowEditMeshSkeletonTool>(SceneState.ToolManager);
	Tool->Initialize(SceneState.ToolManager->GetContextObjectStore()->FindContext<UDataflowContextObject>());
	return Tool;
}

//------------------------------------------------------------------------------
// Tool
//------------------------------------------------------------------------------

void UDataflowEditMeshSkeletonTool::Initialize(UDataflowContextObject* InContextObject)
{
	ContextObjectWeak = InContextObject;
}

FDataflowSkeletonEditNodeBase* UDataflowEditMeshSkeletonTool::GetNode() const
{
	const UDataflowContextObject* ContextObject = ContextObjectWeak.Get();
	return ContextObject ? ContextObject->GetSelectedNodeOfType<FDataflowSkeletonEditNodeBase>() : nullptr;
}

UE::Dataflow::FContext* UDataflowEditMeshSkeletonTool::GetDataflowContext() const
{
	const UDataflowContextObject* ContextObject = ContextObjectWeak.Get();
	return ContextObject ? ContextObject->GetDataflowContext().Get() : nullptr;
}

void UDataflowEditMeshSkeletonTool::Setup()
{
	UInteractiveTool::Setup();

	bSessionActive = true;

	Properties = NewObject<UDataflowEditMeshSkeletonToolProperties>(this);
	Properties->RestoreProperties(this);
	Properties->ToolWeak = this;
	Properties->SelectedBone = NAME_None;
	AddToolPropertySource(Properties);

	UClickDragInputBehavior* ClickDragBehavior = NewObject<UClickDragInputBehavior>(this);
	ClickDragBehavior->Initialize(this);
	AddInputBehavior(ClickDragBehavior);

	UMouseHoverBehavior* HoverBehavior = NewObject<UMouseHoverBehavior>(this);
	HoverBehavior->Initialize(this);
	AddInputBehavior(HoverBehavior);

	TransformProxy = NewObject<UTransformProxy>(this);
	TransformProxy->OnBeginTransformEdit.AddUObject(this, &UDataflowEditMeshSkeletonTool::OnGizmoBegin);
	TransformProxy->OnTransformChanged.AddUObject(this, &UDataflowEditMeshSkeletonTool::OnGizmoChanged);
	TransformProxy->OnEndTransformEdit.AddUObject(this, &UDataflowEditMeshSkeletonTool::OnGizmoEnd);

	TransformGizmo = UE::TransformGizmoUtil::CreateCustomTransformGizmo(GetToolManager(), ETransformGizmoSubElements::StandardTranslateRotate, this);
	if (TransformGizmo)
	{
		TransformGizmo->SetActiveTarget(TransformProxy, GetToolManager());
		TransformGizmo->bUseContextCoordinateSystem = false;
		TransformGizmo->bUseContextGizmoMode = false;
		TransformGizmo->SetVisibility(false);
	}

	if (const FDataflowSkeletonEditNodeBase* Node = GetNode())
	{
		SessionEdits = Node->GetSkeletonEdits();
	}

	ReadInputSkeleton();
	UpdatePoses();

	// follow the bones selected in the outliner and the viewport, as drawn by the node
	if (FDataflowSkeletonEditNodeBase* Node = GetNode())
	{
		OnBoneSelectionChangedDelegateHandle = Node->OnBoneSelectionChanged.AddUObject(this, &UDataflowEditMeshSkeletonTool::HandleOnBoneSelectionChanged);
	}

	if (BoneNames.IsEmpty())
	{
		GetToolManager()->DisplayMessage(LOCTEXT("NoBonesMessage", "The input has no skeleton: nothing to edit."), EToolMessageLevel::UserWarning);
	}
	else
	{
		GetToolManager()->DisplayMessage(LOCTEXT("StartupMessage", "Drag a joint to move it in the camera plane, or select it and use the gizmo. Nothing reaches the graph until Accept."), EToolMessageLevel::UserNotification);
	}

	UpdateStatus();
}

void UDataflowEditMeshSkeletonTool::Shutdown(EToolShutdownType ShutdownType)
{
	bSessionActive = false;

	if (FDataflowSkeletonEditNodeBase* Node = GetNode())
	{
		Node->OnBoneSelectionChanged.Remove(OnBoneSelectionChangedDelegateHandle);
	}

	if (Properties)
	{
		Properties->SaveProperties(this);
	}

	if (TransformProxy)
	{
		TransformProxy->OnBeginTransformEdit.RemoveAll(this);
		TransformProxy->OnTransformChanged.RemoveAll(this);
		TransformProxy->OnEndTransformEdit.RemoveAll(this);
	}
	if (UInteractiveGizmoManager* GizmoManager = GetToolManager()->GetPairedGizmoManager())
	{
		GizmoManager->DestroyAllGizmosByOwner(this);
	}
	TransformGizmo = nullptr;

	if (ShutdownType == EToolShutdownType::Accept && AreSessionEditsModified())
	{
		UDataflowContextObject* ContextObject = ContextObjectWeak.Get();
		FDataflowSkeletonEditNodeBase* Node = GetNode();
		UDataflowEdNode* EdNode = ContextObject ? ContextObject->GetSelectedNode().Get() : nullptr;
		if (Node && EdNode)
		{
			GetToolManager()->BeginUndoTransaction(LOCTEXT("AcceptTransaction", "Edit Mesh Skeleton"));

			// the ed node serializes the dataflow node when transacting, so this is what makes the change undoable
			EdNode->Modify();
			Node->SetSkeletonEdits(SessionEdits);
			Node->Invalidate();

			GetToolManager()->EndUndoTransaction();
		}
	}
}

bool UDataflowEditMeshSkeletonTool::CanAccept() const
{
	return AreSessionEditsModified();
}

bool UDataflowEditMeshSkeletonTool::AreSessionEditsModified() const
{
	// compared rather than flagged, so undoing back to the node edits disables Accept again
	const FDataflowSkeletonEditNodeBase* Node = GetNode();
	return Node && !UE::Dataflow::Skeleton::Private::AreEditsEqual(SessionEdits, Node->GetSkeletonEdits());
}

void UDataflowEditMeshSkeletonTool::ReadInputSkeleton()
{
	BoneNames.Reset();
	ParentIndices.Reset();
	InputLocalPoses.Reset();

	const FDataflowSkeletonEditNodeBase* Node = GetNode();
	UE::Dataflow::FContext* Context = GetDataflowContext();
	if (!Node || !Context || !Node->GetInputSkeleton(*Context, BoneNames, ParentIndices, InputLocalPoses))
	{
		BoneNames.Reset();
		ParentIndices.Reset();
		InputLocalPoses.Reset();
		return;
	}

	UE::Dataflow::Skeleton::Private::ComputeComponentPoses(ParentIndices, InputLocalPoses, InputComponentPoses);

	// a new chain starts at the root and at every bone whose parent branches
	TArray<int32> NumChildren;
	NumChildren.Init(0, BoneNames.Num());
	for (const int32 ParentIndex : ParentIndices)
	{
		if (ParentIndex != INDEX_NONE)
		{
			++NumChildren[ParentIndex];
		}
	}

	const int32 NumColors = UE_ARRAY_COUNT(UE::Dataflow::Skeleton::Private::ChainColors);
	int32 NumChains = 0;
	TArray<int32> BoneChains;
	BoneChains.SetNum(BoneNames.Num());
	BoneColors.SetNum(BoneNames.Num());
	for (int32 BoneIndex = 0; BoneIndex < BoneNames.Num(); ++BoneIndex)
	{
		const int32 ParentIndex = ParentIndices[BoneIndex];
		const bool bStartsChain = (ParentIndex == INDEX_NONE) || (NumChildren[ParentIndex] > 1);
		BoneChains[BoneIndex] = bStartsChain ? NumChains++ : BoneChains[ParentIndex];
		BoneColors[BoneIndex] = UE::Dataflow::Skeleton::Private::ChainColors[BoneChains[BoneIndex] % NumColors];
	}

	UpdateMirrorBones();
}

void UDataflowEditMeshSkeletonTool::UpdateMirrorBones()
{
	MirrorBoneIndices.Init(INDEX_NONE, BoneNames.Num());
	if (!Properties || !Properties->bSymmetry)
	{
		return;
	}

	if (Properties->MirrorMatching == EDataflowEditMeshSkeletonMirrorMatching::Name)
	{
		const FString& LeftSuffix = Properties->LeftSuffix;
		const FString& RightSuffix = Properties->RightSuffix;
		if (LeftSuffix.IsEmpty() || RightSuffix.IsEmpty())
		{
			return;
		}
		for (int32 BoneIndex = 0; BoneIndex < BoneNames.Num(); ++BoneIndex)
		{
			const FString BoneName = BoneNames[BoneIndex].ToString();
			// when one suffix ends with the other both match, the longer one is the actual suffix of the bone
			const bool bEndsWithLeft = BoneName.EndsWith(LeftSuffix, ESearchCase::IgnoreCase);
			const bool bEndsWithRight = BoneName.EndsWith(RightSuffix, ESearchCase::IgnoreCase);
			FString MirrorName;
			if (bEndsWithLeft && (!bEndsWithRight || LeftSuffix.Len() >= RightSuffix.Len()))
			{
				MirrorName = BoneName.LeftChop(LeftSuffix.Len()) + RightSuffix;
			}
			else if (bEndsWithRight)
			{
				MirrorName = BoneName.LeftChop(RightSuffix.Len()) + LeftSuffix;
			}
			if (!MirrorName.IsEmpty())
			{
				// FName comparison ignores case, so the suffix case of the mirror bone does not matter
				const int32 MirrorBoneIndex = BoneNames.IndexOfByKey(FName(*MirrorName));
				MirrorBoneIndices[BoneIndex] = (MirrorBoneIndex != BoneIndex) ? MirrorBoneIndex : INDEX_NONE;
			}
		}
	}
	else
	{
		// matched on the input skeleton so the pairs do not change while the bones are being moved
		const double ToleranceSquared = FMath::Square(FMath::Max(Properties->MirrorTolerance, UE_KINDA_SMALL_NUMBER));
		TArray<int32> ClosestBones;
		ClosestBones.Init(INDEX_NONE, BoneNames.Num());
		for (int32 BoneIndex = 0; BoneIndex < BoneNames.Num(); ++BoneIndex)
		{
			const FVector MirroredLocation = MirrorVector(InputComponentPoses[BoneIndex].GetLocation());
			double ClosestDistanceSquared = ToleranceSquared;
			for (int32 OtherIndex = 0; OtherIndex < BoneNames.Num(); ++OtherIndex)
			{
				const double DistanceSquared = FVector::DistSquared(MirroredLocation, InputComponentPoses[OtherIndex].GetLocation());
				if (DistanceSquared <= ClosestDistanceSquared)
				{
					ClosestDistanceSquared = DistanceSquared;
					ClosestBones[BoneIndex] = OtherIndex;
				}
			}
		}

		// bones on the mirror plane find themselves, and a pair has to agree both ways to avoid stealing a neighbor's mirror
		for (int32 BoneIndex = 0; BoneIndex < BoneNames.Num(); ++BoneIndex)
		{
			const int32 ClosestBone = ClosestBones[BoneIndex];
			if (ClosestBone != INDEX_NONE && ClosestBone != BoneIndex && ClosestBones[ClosestBone] == BoneIndex)
			{
				MirrorBoneIndices[BoneIndex] = ClosestBone;
			}
		}
	}
}

void UDataflowEditMeshSkeletonTool::UpdatePoses()
{
	LocalPoses = InputLocalPoses;

	TArray<FName> MissingBones;
	UE::Dataflow::Skeleton::ApplySkeletonEdits(BoneNames, ParentIndices, LocalPoses, SessionEdits, MissingBones);
	UE::Dataflow::Skeleton::Private::ComputeComponentPoses(ParentIndices, LocalPoses, ComponentPoses);

	if (!bGizmoDragging)
	{
		UpdateGizmo();
	}
	UpdateSelectedBoneProperties();
	GetToolManager()->PostInvalidation();
}

void UDataflowEditMeshSkeletonTool::SelectBone(int32 BoneIndex)
{
	SelectedBoneIndex = BoneNames.IsValidIndex(BoneIndex) ? BoneIndex : INDEX_NONE;
	if (Properties)
	{
		Properties->SelectedBone = (SelectedBoneIndex != INDEX_NONE) ? BoneNames[SelectedBoneIndex] : NAME_None;
	}
	UpdateGizmo();
	UpdateSelectedBoneProperties();
	GetToolManager()->PostInvalidation();
}

void UDataflowEditMeshSkeletonTool::HandleOnBoneSelectionChanged(const TArray<FName>& SelectedBoneNames)
{
	// the outliner can select several bones, we follow the first one we know
	// an empty selection keeps the current bone, as the viewport may miss a joint the tool picked with its own tolerance
	for (const FName& SelectedBoneName : SelectedBoneNames)
	{
		const int32 BoneIndex = BoneNames.IndexOfByKey(SelectedBoneName);
		if (BoneIndex != INDEX_NONE)
		{
			if (BoneIndex != SelectedBoneIndex)
			{
				SelectBone(BoneIndex);
			}
			return;
		}
	}
}

void UDataflowEditMeshSkeletonTool::UpdateGizmo()
{
	if (!TransformGizmo)
	{
		return;
	}

	const bool bHasSelection = ComponentPoses.IsValidIndex(SelectedBoneIndex);
	TransformGizmo->SetVisibility(bHasSelection);
	if (bHasSelection)
	{
		const bool bLocalSpace = (!Properties || Properties->GizmoSpace == EDataflowEditMeshSkeletonSpace::Local);
		TransformGizmo->CurrentCoordinateSystem = bLocalSpace ? EToolContextCoordinateSystem::Local : EToolContextCoordinateSystem::World;

		FTransform GizmoTransform = ComponentPoses[SelectedBoneIndex];
		GizmoTransform.SetScale3D(FVector::OneVector);
		TransformGizmo->ReinitializeGizmoTransform(GizmoTransform, /*bKeepGizmoUnscaled*/true);
	}
}

void UDataflowEditMeshSkeletonTool::UpdateSelectedBoneProperties()
{
	if (Properties && LocalPoses.IsValidIndex(SelectedBoneIndex))
	{
		Properties->Location = LocalPoses[SelectedBoneIndex].GetLocation();
		Properties->Rotation = LocalPoses[SelectedBoneIndex].Rotator();
	}
}

void UDataflowEditMeshSkeletonTool::UpdateStatus()
{
	if (!Properties)
	{
		return;
	}

	int32 NumEditedBones = 0;
	for (const FDataflowSkeletonBoneEdit& Edit : SessionEdits.BoneEdits)
	{
		if (BoneNames.Contains(Edit.BoneName))
		{
			++NumEditedBones;
		}
	}

	const FText CountText = FText::Format(LOCTEXT("StatusCount", "{0} of {1} bones edited."), NumEditedBones, BoneNames.Num());
	Properties->Status = LastActionText.IsEmpty()
		? CountText.ToString()
		: FText::Format(LOCTEXT("StatusFormat", "{0} {1}"), LastActionText, CountText).ToString();
}

void UDataflowEditMeshSkeletonTool::OnPropertyModified(UObject* PropertySet, FProperty* Property)
{
	if (PropertySet != Properties || !Property)
	{
		return;
	}

	const FName PropertyName = Property->GetFName();
	if (PropertyName == GET_MEMBER_NAME_CHECKED(UDataflowEditMeshSkeletonToolProperties, SelectedBone))
	{
		SelectBone(BoneNames.IndexOfByKey(Properties->SelectedBone));
	}
	else if (PropertyName == GET_MEMBER_NAME_CHECKED(UDataflowEditMeshSkeletonToolProperties, GizmoSpace))
	{
		UpdateGizmo();
	}
	else if (PropertyName == GET_MEMBER_NAME_CHECKED(UDataflowEditMeshSkeletonToolProperties, JointRadius))
	{
		GetToolManager()->PostInvalidation();
	}
	else if (PropertyName == GET_MEMBER_NAME_CHECKED(UDataflowEditMeshSkeletonToolProperties, bSymmetry)
		|| PropertyName == GET_MEMBER_NAME_CHECKED(UDataflowEditMeshSkeletonToolProperties, MirrorAxis)
		|| PropertyName == GET_MEMBER_NAME_CHECKED(UDataflowEditMeshSkeletonToolProperties, MirrorMatching)
		|| PropertyName == GET_MEMBER_NAME_CHECKED(UDataflowEditMeshSkeletonToolProperties, LeftSuffix)
		|| PropertyName == GET_MEMBER_NAME_CHECKED(UDataflowEditMeshSkeletonToolProperties, RightSuffix)
		|| PropertyName == GET_MEMBER_NAME_CHECKED(UDataflowEditMeshSkeletonToolProperties, MirrorTolerance))
	{
		UpdateMirrorBones();
		GetToolManager()->PostInvalidation();
	}
	// editing a single X / Y / Z or Pitch / Yaw / Roll reports the component property and not Location or Rotation,
	// so we compare with the selected bone pose, that UpdateSelectedBoneProperties keeps in sync, to catch any typed value
	else if (LocalPoses.IsValidIndex(SelectedBoneIndex)
		&& (Properties->Location != LocalPoses[SelectedBoneIndex].GetLocation() || Properties->Rotation != LocalPoses[SelectedBoneIndex].Rotator()))
	{
		// typed values are relative to the parent, so we go through the component space to mirror them like a gizmo drag
		const FDataflowSkeletonEdits EditsBefore = SessionEdits;
		const int32 ParentIndex = ParentIndices[SelectedBoneIndex];
		const FTransform NewLocal(Properties->Rotation, Properties->Location, LocalPoses[SelectedBoneIndex].GetScale3D());
		const FTransform NewComponent = (ParentIndex != INDEX_NONE) ? NewLocal * ComponentPoses[ParentIndex] : NewLocal;

		// copies, as SetBoneComponentTransform updates ComponentPoses before computing the mirror delta
		const FTransform StartTransform = ComponentPoses[SelectedBoneIndex];
		const int32 MirrorBoneIndex = FindMirrorBone(SelectedBoneIndex);
		const FTransform MirrorStart = ComponentPoses.IsValidIndex(MirrorBoneIndex) ? ComponentPoses[MirrorBoneIndex] : FTransform::Identity;
		SetBoneComponentTransform(SelectedBoneIndex, StartTransform, NewComponent, MirrorBoneIndex, MirrorStart);

		LastActionText = FText::Format(LOCTEXT("TypedAction", "Set {0}."), FText::FromName(BoneNames[SelectedBoneIndex]));
		EmitEditsChange(EditsBefore, LOCTEXT("TypedChange", "Set Bone Transform"));
	}
}

int32 UDataflowEditMeshSkeletonTool::FindJointUnderCursor(const FInputDeviceRay& DeviceRay, double& OutDepth) const
{
	// joints are drawn at a constant size on screen, so we pick them in pixels against their last drawn position
	// this works the same in perspective and orthographic views, and joints that are not drawn cannot be picked
	OutDepth = 0.;
	if (!DeviceRay.bHas2D || JointPixelPositions.Num() != ComponentPoses.Num())
	{
		return INDEX_NONE;
	}

	double BestDistanceSquared = FMath::Square(JointPixelRadius);
	int32 BestBone = INDEX_NONE;
	for (int32 BoneIndex = 0; BoneIndex < JointPixelPositions.Num(); ++BoneIndex)
	{
		if (!JointVisible[BoneIndex])
		{
			continue;
		}
		const double DistanceSquared = FVector2D::DistSquared(JointPixelPositions[BoneIndex], DeviceRay.ScreenPosition);
		if (DistanceSquared <= BestDistanceSquared)
		{
			BestDistanceSquared = DistanceSquared;
			BestBone = BoneIndex;
		}
	}

	if (BestBone != INDEX_NONE)
	{
		const FRay& Ray = DeviceRay.WorldRay;
		OutDepth = FMath::Max(0., FVector::DotProduct(ComponentPoses[BestBone].GetLocation() - Ray.Origin, Ray.Direction));
	}
	return BestBone;
}

FInputRayHit UDataflowEditMeshSkeletonTool::CanBeginClickDragSequence(const FInputDeviceRay& PressPos)
{
	// an empty hit leaves the press to the camera and the gizmo
	double Depth = 0.;
	return (FindJointUnderCursor(PressPos, Depth) != INDEX_NONE) ? FInputRayHit(Depth) : FInputRayHit();
}

void UDataflowEditMeshSkeletonTool::OnClickPress(const FInputDeviceRay& PressPos)
{
	double Depth = 0.;
	const int32 BoneIndex = FindJointUnderCursor(PressPos, Depth);
	SelectBone(BoneIndex);
	if (!ComponentPoses.IsValidIndex(SelectedBoneIndex))
	{
		return;
	}

	// the joint moves in the plane facing the camera that goes through it
	FViewCameraState CameraState;
	GetToolManager()->GetContextQueriesAPI()->GetCurrentViewState(CameraState);
	JointDragPlaneNormal = CameraState.Forward();

	const FVector JointLocation = ComponentPoses[SelectedBoneIndex].GetLocation();
	FVector PlaneHit;
	if (!IntersectDragPlane(PressPos.WorldRay, JointLocation, PlaneHit))
	{
		return;
	}
	JointDragOffset = JointLocation - PlaneHit;
	bJointDragging = true;
	BeginBoneDrag();
}

void UDataflowEditMeshSkeletonTool::OnClickDrag(const FInputDeviceRay& DragPos)
{
	FVector PlaneHit;
	if (!bJointDragging || !IntersectDragPlane(DragPos.WorldRay, DragStartTransform.GetLocation(), PlaneHit))
	{
		return;
	}
	FTransform NewTransform = DragStartTransform;
	NewTransform.SetLocation(PlaneHit + JointDragOffset);
	UpdateBoneDrag(NewTransform);
}

void UDataflowEditMeshSkeletonTool::OnClickRelease(const FInputDeviceRay& ReleasePos)
{
	if (bJointDragging)
	{
		bJointDragging = false;
		EndBoneDrag();
	}
}

void UDataflowEditMeshSkeletonTool::OnTerminateDragSequence()
{
	if (bJointDragging)
	{
		bJointDragging = false;
		EndBoneDrag();
	}
}

bool UDataflowEditMeshSkeletonTool::IntersectDragPlane(const FRay& Ray, const FVector& PlaneOrigin, FVector& OutHit) const
{
	const double Denominator = FVector::DotProduct(Ray.Direction, JointDragPlaneNormal);
	if (FMath::Abs(Denominator) <= UE_KINDA_SMALL_NUMBER)
	{
		return false;
	}
	const double RayParameter = FVector::DotProduct(PlaneOrigin - Ray.Origin, JointDragPlaneNormal) / Denominator;
	OutHit = Ray.PointAt(RayParameter);
	return true;
}

FInputRayHit UDataflowEditMeshSkeletonTool::BeginHoverSequenceHitTest(const FInputDeviceRay& PressPos)
{
	double Depth = 0.;
	return (FindJointUnderCursor(PressPos, Depth) != INDEX_NONE) ? FInputRayHit(Depth) : FInputRayHit();
}

void UDataflowEditMeshSkeletonTool::OnBeginHover(const FInputDeviceRay& DevicePos)
{
	OnUpdateHover(DevicePos);
}

bool UDataflowEditMeshSkeletonTool::OnUpdateHover(const FInputDeviceRay& DevicePos)
{
	double Depth = 0.;
	const int32 BoneIndex = FindJointUnderCursor(DevicePos, Depth);
	if (BoneIndex != HoveredBoneIndex)
	{
		HoveredBoneIndex = BoneIndex;
		GetToolManager()->PostInvalidation();
	}
	return BoneIndex != INDEX_NONE;
}

void UDataflowEditMeshSkeletonTool::OnEndHover()
{
	if (HoveredBoneIndex != INDEX_NONE)
	{
		HoveredBoneIndex = INDEX_NONE;
		GetToolManager()->PostInvalidation();
	}
}

void UDataflowEditMeshSkeletonTool::BeginBoneDrag()
{
	bDragMoved = false;
	DragStartEdits = SessionEdits;
	DragStartTransform = ComponentPoses[SelectedBoneIndex];
	DragMirrorBoneIndex = FindMirrorBone(SelectedBoneIndex);
	DragMirrorStartTransform = ComponentPoses.IsValidIndex(DragMirrorBoneIndex) ? ComponentPoses[DragMirrorBoneIndex] : FTransform::Identity;
}

void UDataflowEditMeshSkeletonTool::UpdateBoneDrag(const FTransform& NewTransform)
{
	if (!ComponentPoses.IsValidIndex(SelectedBoneIndex))
	{
		return;
	}

	// every update restarts from the drag start, so the mirror bone gets the whole delta and not an accumulation
	SessionEdits = DragStartEdits;
	UpdatePoses();
	SetBoneComponentTransform(SelectedBoneIndex, DragStartTransform, NewTransform, DragMirrorBoneIndex, DragMirrorStartTransform);
	bDragMoved = true;
}

void UDataflowEditMeshSkeletonTool::EndBoneDrag()
{
	// a click without a move only selects, it is not worth an undo step
	if (bDragMoved && BoneNames.IsValidIndex(SelectedBoneIndex))
	{
		LastActionText = BoneNames.IsValidIndex(DragMirrorBoneIndex)
			? FText::Format(LOCTEXT("MoveMirrorAction", "Moved {0} (+ {1} mirrored)."), FText::FromName(BoneNames[SelectedBoneIndex]), FText::FromName(BoneNames[DragMirrorBoneIndex]))
			: FText::Format(LOCTEXT("MoveAction", "Moved {0}."), FText::FromName(BoneNames[SelectedBoneIndex]));
		EmitEditsChange(DragStartEdits, LOCTEXT("MoveChange", "Move Bone"));
	}
	bDragMoved = false;
	UpdateGizmo();
}

void UDataflowEditMeshSkeletonTool::OnGizmoBegin(UTransformProxy* Proxy)
{
	if (ComponentPoses.IsValidIndex(SelectedBoneIndex))
	{
		bGizmoDragging = true;
		BeginBoneDrag();
	}
}

void UDataflowEditMeshSkeletonTool::OnGizmoChanged(UTransformProxy* Proxy, FTransform Transform)
{
	// the gizmo also moves the proxy when we reposition it and on its own undo, only a drag is an edit
	if (bGizmoDragging)
	{
		UpdateBoneDrag(Transform);
	}
}

void UDataflowEditMeshSkeletonTool::OnGizmoEnd(UTransformProxy* Proxy)
{
	if (bGizmoDragging)
	{
		bGizmoDragging = false;
		EndBoneDrag();
	}
}

void UDataflowEditMeshSkeletonTool::SetBoneComponentTransform(int32 BoneIndex, const FTransform& StartTransform, const FTransform& NewTransform, int32 MirrorBoneIndex, const FTransform& MirrorStartTransform)
{
	// the gizmo is unscaled, keep the scale the bone already has
	FTransform BoneTransform = NewTransform;
	BoneTransform.SetScale3D(StartTransform.GetScale3D());

	const int32 ParentIndex = ParentIndices[BoneIndex];
	SetBoneLocalTransform(BoneIndex, (ParentIndex != INDEX_NONE) ? BoneTransform.GetRelativeTransform(ComponentPoses[ParentIndex]) : BoneTransform);
	UpdatePoses();

	if (ComponentPoses.IsValidIndex(MirrorBoneIndex) && MirrorBoneIndex != BoneIndex)
	{
		// mirror the delta rather than the transform, so a skeleton that is not perfectly symmetric keeps its differences
		const FVector DeltaLocation = BoneTransform.GetLocation() - StartTransform.GetLocation();
		const FQuat DeltaRotation = BoneTransform.GetRotation() * StartTransform.GetRotation().Inverse();

		FTransform MirrorTransform = MirrorStartTransform;
		MirrorTransform.SetLocation(MirrorStartTransform.GetLocation() + MirrorVector(DeltaLocation));
		MirrorTransform.SetRotation((MirrorRotation(DeltaRotation) * MirrorStartTransform.GetRotation()).GetNormalized());

		const int32 MirrorParentIndex = ParentIndices[MirrorBoneIndex];
		SetBoneLocalTransform(MirrorBoneIndex, (MirrorParentIndex != INDEX_NONE) ? MirrorTransform.GetRelativeTransform(ComponentPoses[MirrorParentIndex]) : MirrorTransform);
		UpdatePoses();
	}
}

void UDataflowEditMeshSkeletonTool::SetBoneLocalTransform(int32 BoneIndex, const FTransform& LocalTransform)
{
	const bool bChildrenStay = Properties && !Properties->bCarryChildren;

	// the children policy applies to the whole accumulated transform of the bone, so when it changes between two moves
	// we give the unedited direct children an edit at their current place, otherwise they would jump to follow (or undo) the earlier moves
	const FName BoneName = BoneNames[BoneIndex];
	const FDataflowSkeletonBoneEdit* ExistingEdit = SessionEdits.FindBoneEdit(BoneName);
	const bool bChildrenPolicyChanged = ExistingEdit && ExistingEdit->bChildrenStay != bChildrenStay;
	if (bChildrenPolicyChanged)
	{
		for (int32 ChildIndex = BoneIndex + 1; ChildIndex < BoneNames.Num(); ++ChildIndex)
		{
			if (ParentIndices[ChildIndex] == BoneIndex && !SessionEdits.FindBoneEdit(BoneNames[ChildIndex]))
			{
				FDataflowSkeletonBoneEdit& ChildEdit = SessionEdits.BoneEdits.AddDefaulted_GetRef();
				ChildEdit.BoneName = BoneNames[ChildIndex];
				ChildEdit.LocalTransform = LocalPoses[ChildIndex];
			}
		}
	}

	if (bChildrenStay)
	{
		// ApplySkeletonEdits only keeps the unedited children in place, an edited child has its local transform reapplied under the moved bone
		// so we rebase the edits of the direct children on the new bone transform to keep them where they are (ComponentPoses is up to date here)
		const int32 ParentIndex = ParentIndices[BoneIndex];
		const FTransform NewComponentTransform = (ParentIndex != INDEX_NONE) ? LocalTransform * ComponentPoses[ParentIndex] : LocalTransform;
		for (int32 ChildIndex = BoneIndex + 1; ChildIndex < BoneNames.Num(); ++ChildIndex)
		{
			if (ParentIndices[ChildIndex] != BoneIndex)
			{
				continue;
			}
			const FName ChildName = BoneNames[ChildIndex];
			if (FDataflowSkeletonBoneEdit* ChildEdit = SessionEdits.BoneEdits.FindByPredicate([ChildName](const FDataflowSkeletonBoneEdit& InEdit) { return InEdit.BoneName == ChildName; }))
			{
				ChildEdit->LocalTransform = ComponentPoses[ChildIndex].GetRelativeTransform(NewComponentTransform);
			}
		}
	}

	FDataflowSkeletonBoneEdit* Edit = SessionEdits.BoneEdits.FindByPredicate([BoneName](const FDataflowSkeletonBoneEdit& InEdit) { return InEdit.BoneName == BoneName; });
	if (!Edit)
	{
		Edit = &SessionEdits.BoneEdits.AddDefaulted_GetRef();
		Edit->BoneName = BoneName;
	}
	Edit->LocalTransform = LocalTransform;
	Edit->bChildrenStay = bChildrenStay;
}

void UDataflowEditMeshSkeletonTool::ResetSelectedBone()
{
	if (!BoneNames.IsValidIndex(SelectedBoneIndex))
	{
		return;
	}
	RemoveBoneEdits({ SelectedBoneIndex }, FText::Format(LOCTEXT("ResetBoneAction", "Reset {0}."), FText::FromName(BoneNames[SelectedBoneIndex])));
}

void UDataflowEditMeshSkeletonTool::ResetSelectedChain()
{
	if (!BoneNames.IsValidIndex(SelectedBoneIndex))
	{
		return;
	}

	// parents come before their children, so one pass finds every descendant
	TArray<bool> InChain;
	InChain.Init(false, BoneNames.Num());
	InChain[SelectedBoneIndex] = true;
	TArray<int32> ChainBones = { SelectedBoneIndex };
	for (int32 BoneIndex = SelectedBoneIndex + 1; BoneIndex < BoneNames.Num(); ++BoneIndex)
	{
		const int32 ParentIndex = ParentIndices[BoneIndex];
		if (ParentIndex != INDEX_NONE && InChain[ParentIndex])
		{
			InChain[BoneIndex] = true;
			ChainBones.Add(BoneIndex);
		}
	}
	RemoveBoneEdits(ChainBones, FText::Format(LOCTEXT("ResetChainAction", "Reset {0} and its children."), FText::FromName(BoneNames[SelectedBoneIndex])));
}

void UDataflowEditMeshSkeletonTool::ResetAllBones()
{
	const FDataflowSkeletonEdits EditsBefore = SessionEdits;

	// edits of bones missing from the input are kept, they are not shown so they cannot be reset here
	SessionEdits.BoneEdits.RemoveAll([this](const FDataflowSkeletonBoneEdit& Edit) { return BoneNames.Contains(Edit.BoneName); });
	UpdatePoses();

	LastActionText = LOCTEXT("ResetAllAction", "Reset all bones.");
	EmitEditsChange(EditsBefore, LOCTEXT("ResetAllChange", "Reset All Bones"));
}

void UDataflowEditMeshSkeletonTool::RemoveBoneEdits(TConstArrayView<int32> BoneIndices, const FText& ActionText)
{
	const FDataflowSkeletonEdits EditsBefore = SessionEdits;

	TArray<FName> NamesToReset;
	for (const int32 BoneIndex : BoneIndices)
	{
		NamesToReset.Add(BoneNames[BoneIndex]);
		const int32 MirrorBoneIndex = FindMirrorBone(BoneIndex);
		if (BoneNames.IsValidIndex(MirrorBoneIndex))
		{
			NamesToReset.Add(BoneNames[MirrorBoneIndex]);
		}
	}
	// resetting a bone only resets that bone, so its edited children are rebased on the reset bone to keep them where they are
	// their edit may have been rebased on the moved bone by earlier moves (@see SetBoneLocalTransform) whatever the current children policy is
	TArray<bool> RebaseChildren;
	RebaseChildren.Init(false, BoneNames.Num());
	for (int32 BoneIndex = 0; BoneIndex < BoneNames.Num(); ++BoneIndex)
	{
		RebaseChildren[BoneIndex] = NamesToReset.Contains(BoneNames[BoneIndex]) && SessionEdits.FindBoneEdit(BoneNames[BoneIndex]);
	}
	const TArray<FTransform> ComponentPosesBefore = ComponentPoses;

	SessionEdits.BoneEdits.RemoveAll([&NamesToReset](const FDataflowSkeletonBoneEdit& Edit) { return NamesToReset.Contains(Edit.BoneName); });
	UpdatePoses();

	// parents come before their children, so each rebase sees the final pose of the reset bone
	for (int32 ChildIndex = 0; ChildIndex < BoneNames.Num(); ++ChildIndex)
	{
		const int32 ParentIndex = ParentIndices[ChildIndex];
		if (ParentIndex == INDEX_NONE || !RebaseChildren[ParentIndex])
		{
			continue;
		}
		const FName ChildName = BoneNames[ChildIndex];
		if (FDataflowSkeletonBoneEdit* ChildEdit = SessionEdits.BoneEdits.FindByPredicate([ChildName](const FDataflowSkeletonBoneEdit& InEdit) { return InEdit.BoneName == ChildName; }))
		{
			ChildEdit->LocalTransform = ComponentPosesBefore[ChildIndex].GetRelativeTransform(ComponentPoses[ParentIndex]);
			UpdatePoses();
		}
	}

	LastActionText = ActionText;
	EmitEditsChange(EditsBefore, LOCTEXT("ResetChange", "Reset Bones"));
}

void UDataflowEditMeshSkeletonTool::EmitEditsChange(const FDataflowSkeletonEdits& EditsBefore, const FText& ActionText)
{
	UpdateStatus();

	// resetting a bone that has no edit changes nothing, so no undo step for it
	if (UE::Dataflow::Skeleton::Private::AreEditsEqual(EditsBefore, SessionEdits))
	{
		return;
	}

	GetToolManager()->BeginUndoTransaction(ActionText);
	GetToolManager()->EmitObjectChange(this, MakeUnique<UE::Dataflow::Skeleton::Private::FEditMeshSkeletonEditsChange>(EditsBefore, SessionEdits), ActionText);
	GetToolManager()->EndUndoTransaction();
}

void UDataflowEditMeshSkeletonTool::RestoreSessionEdits(const FDataflowSkeletonEdits& InEdits)
{
	SessionEdits = InEdits;
	LastActionText = FText::GetEmpty();
	UpdatePoses();
	UpdateStatus();
}

int32 UDataflowEditMeshSkeletonTool::FindMirrorBone(int32 BoneIndex) const
{
	return MirrorBoneIndices.IsValidIndex(BoneIndex) ? MirrorBoneIndices[BoneIndex] : INDEX_NONE;
}

FVector UDataflowEditMeshSkeletonTool::MirrorVector(const FVector& Vector) const
{
	switch (Properties ? Properties->MirrorAxis : EDataflowEditMeshSkeletonMirrorAxis::X)
	{
	case EDataflowEditMeshSkeletonMirrorAxis::Y:
		return FVector(Vector.X, -Vector.Y, Vector.Z);
	case EDataflowEditMeshSkeletonMirrorAxis::Z:
		return FVector(Vector.X, Vector.Y, -Vector.Z);
	case EDataflowEditMeshSkeletonMirrorAxis::X:
	default:
		return FVector(-Vector.X, Vector.Y, Vector.Z);
	}
}

FQuat UDataflowEditMeshSkeletonTool::MirrorRotation(const FQuat& Rotation) const
{
	// a reflection keeps the rotation axis component along the plane normal and flips the other two
	switch (Properties ? Properties->MirrorAxis : EDataflowEditMeshSkeletonMirrorAxis::X)
	{
	case EDataflowEditMeshSkeletonMirrorAxis::Y:
		return FQuat(-Rotation.X, Rotation.Y, -Rotation.Z, Rotation.W);
	case EDataflowEditMeshSkeletonMirrorAxis::Z:
		return FQuat(-Rotation.X, -Rotation.Y, Rotation.Z, Rotation.W);
	case EDataflowEditMeshSkeletonMirrorAxis::X:
	default:
		return FQuat(Rotation.X, -Rotation.Y, -Rotation.Z, Rotation.W);
	}
}

void UDataflowEditMeshSkeletonTool::DrawHUD(FCanvas* Canvas, IToolsContextRenderAPI* RenderAPI)
{
	using namespace UE::Dataflow::Skeleton::Private;

	const FSceneView* SceneView = RenderAPI ? RenderAPI->GetSceneView() : nullptr;
	if (!Canvas || !SceneView || ComponentPoses.IsEmpty())
	{
		return;
	}

	const float DPIScale = Canvas->GetDPIScale();
	const float JointRadius = Properties ? Properties->JointRadius : 20.f;

	// drawn on the canvas so the joints stay visible inside the mesh
	// the pixel positions are kept for picking, the canvas positions are scaled by the DPI
	JointPixelRadius = JointRadius * DPIScale;
	JointPixelPositions.Init(FVector2D::ZeroVector, ComponentPoses.Num());
	JointVisible.Init(false, ComponentPoses.Num());
	TArray<FVector2D> ScreenPositions;
	ScreenPositions.Init(FVector2D::ZeroVector, ComponentPoses.Num());
	for (int32 BoneIndex = 0; BoneIndex < ComponentPoses.Num(); ++BoneIndex)
	{
		JointVisible[BoneIndex] = ProjectToPixel(*SceneView, ComponentPoses[BoneIndex].GetLocation(), JointPixelPositions[BoneIndex]);
		ScreenPositions[BoneIndex] = JointPixelPositions[BoneIndex] / DPIScale;
	}
	const TArray<bool>& OnScreen = JointVisible;

	// bones
	for (int32 BoneIndex = 0; BoneIndex < ComponentPoses.Num(); ++BoneIndex)
	{
		const int32 ParentIndex = ParentIndices[BoneIndex];
		if (ParentIndex != INDEX_NONE && OnScreen[BoneIndex] && OnScreen[ParentIndex])
		{
			FCanvasLineItem Line(ScreenPositions[ParentIndex], ScreenPositions[BoneIndex]);
			Line.SetColor(BoneColors[BoneIndex]);
			Line.LineThickness = 2.f;
			Canvas->DrawItem(Line);
		}
	}

	// original position of the edited bones, so the user can see what moved
	const FLinearColor GhostColor(1.f, 1.f, 1.f, 0.35f);
	for (int32 BoneIndex = 0; BoneIndex < ComponentPoses.Num(); ++BoneIndex)
	{
		if (!OnScreen[BoneIndex] || !SessionEdits.FindBoneEdit(BoneNames[BoneIndex]))
		{
			continue;
		}
		FVector2D GhostPixel;
		if (ProjectToPixel(*SceneView, InputComponentPoses[BoneIndex].GetLocation(), GhostPixel))
		{
			const FVector2D GhostPosition = GhostPixel / DPIScale;
			DrawCircle(Canvas, GhostPosition, JointRadius * 0.7f, GhostColor, 1.f);
			FCanvasLineItem Line(GhostPosition, ScreenPositions[BoneIndex]);
			Line.SetColor(GhostColor);
			Canvas->DrawItem(Line);
		}
	}

	// joints, with a filled dot on the edited ones
	// the mirror bone of the selection is highlighted too, so the user can check the symmetry pairing before dragging
	const FLinearColor EditedColor(0.82f, 0.60f, 0.13f);
	const int32 SelectedMirrorBoneIndex = FindMirrorBone(SelectedBoneIndex);
	for (int32 BoneIndex = 0; BoneIndex < ComponentPoses.Num(); ++BoneIndex)
	{
		if (!OnScreen[BoneIndex])
		{
			continue;
		}
		const bool bSelected = (BoneIndex == SelectedBoneIndex);
		const bool bHighlighted = bSelected || (BoneIndex == HoveredBoneIndex);
		const bool bMirrorOfSelected = (BoneIndex == SelectedMirrorBoneIndex);
		const FLinearColor RingColor = bHighlighted ? FLinearColor::White : (bMirrorOfSelected ? FLinearColor(1.f, 1.f, 1.f, 0.6f) : BoneColors[BoneIndex]);
		const float RingRadius = bHighlighted ? JointRadius * 1.5f : (bMirrorOfSelected ? JointRadius * 1.25f : JointRadius);
		DrawCircle(Canvas, ScreenPositions[BoneIndex], RingRadius, RingColor, bSelected ? 2.5f : 2.f);

		if (SessionEdits.FindBoneEdit(BoneNames[BoneIndex]))
		{
			FCanvasNGonItem Dot(ScreenPositions[BoneIndex], FVector2D(JointRadius * 0.45f), 8, EditedColor);
			Canvas->DrawItem(Dot);
		}
	}

	if (BoneNames.IsValidIndex(SelectedBoneIndex) && OnScreen[SelectedBoneIndex])
	{
		FCanvasTextItem Label(ScreenPositions[SelectedBoneIndex] + FVector2D(JointRadius * 2.f, -JointRadius * 2.f), FText::FromName(BoneNames[SelectedBoneIndex]), GEngine->GetSmallFont(), FLinearColor::White);
		Label.EnableShadow(FLinearColor::Black);
		Canvas->DrawItem(Label);
	}
}

#undef LOCTEXT_NAMESPACE
