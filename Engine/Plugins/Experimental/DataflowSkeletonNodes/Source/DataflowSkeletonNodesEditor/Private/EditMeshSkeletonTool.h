// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "BaseBehaviors/BehaviorTargetInterfaces.h"
#include "DataflowEditorTools/DataflowEditorToolBuilder.h"
#include "DataflowSkeletonEdits.h"
#include "InteractiveTool.h"
#include "InteractiveToolBuilder.h"
#include "UObject/WeakObjectPtr.h"

#include "EditMeshSkeletonTool.generated.h"

class UCombinedTransformGizmo;
class UDataflowContextObject;
class UDataflowEditMeshSkeletonTool;
class UTransformProxy;
struct FDataflowSkeletonEditNodeBase;

namespace UE::Dataflow
{
	class FContext;
}

UENUM()
enum class EDataflowEditMeshSkeletonSpace : uint8
{
	/** Gizmo aligned with the bone */
	Local,
	/** Gizmo aligned with the mesh axes */
	Component,
};

UENUM()
enum class EDataflowEditMeshSkeletonMirrorAxis : uint8
{
	X,
	Y,
	Z,
};

UENUM()
enum class EDataflowEditMeshSkeletonMirrorMatching : uint8
{
	/** Swap the left and right suffixes of the bone name */
	Name,
	/** Pick the bone closest to the mirrored position, both bones must pick each other */
	Position,
};

UCLASS()
class UDataflowEditMeshSkeletonToolProperties : public UInteractiveToolPropertySet
{
	GENERATED_BODY()

public:
	/** Bone being edited, pick it here or click its joint in the viewport */
	UPROPERTY(EditAnywhere, Category = "Bones", meta = (GetOptions = "GetBoneNameOptions"))
	FName SelectedBone;

	/** What the last action did and how many bones are edited */
	UPROPERTY(VisibleAnywhere, Category = "Bones", meta = (MultiLine = true))
	FString Status;

	/** Location of the selected bone relative to its parent */
	UPROPERTY(EditAnywhere, Category = "Selected Bone")
	FVector Location = FVector::ZeroVector;

	/** Rotation of the selected bone relative to its parent */
	UPROPERTY(EditAnywhere, Category = "Selected Bone")
	FRotator Rotation = FRotator::ZeroRotator;

	/** Move the children with the bone, otherwise only the joint moves and the children stay in place */
	UPROPERTY(EditAnywhere, Category = "Move")
	bool bCarryChildren = false;

	/** Orientation of the gizmo */
	UPROPERTY(EditAnywhere, Category = "Move")
	EDataflowEditMeshSkeletonSpace GizmoSpace = EDataflowEditMeshSkeletonSpace::Local;

	/** Apply each edit to the mirror bone too */
	UPROPERTY(EditAnywhere, Category = "Symmetry")
	bool bSymmetry = false;

	/** Axis normal to the mirror plane, the plane goes through the mesh origin */
	UPROPERTY(EditAnywhere, Category = "Symmetry", meta = (EditCondition = "bSymmetry"))
	EDataflowEditMeshSkeletonMirrorAxis MirrorAxis = EDataflowEditMeshSkeletonMirrorAxis::X;

	/** How the mirror bone of a bone is found */
	UPROPERTY(EditAnywhere, Category = "Symmetry", meta = (EditCondition = "bSymmetry"))
	EDataflowEditMeshSkeletonMirrorMatching MirrorMatching = EDataflowEditMeshSkeletonMirrorMatching::Name;

	UPROPERTY(EditAnywhere, Category = "Symmetry", meta = (EditCondition = "bSymmetry && MirrorMatching == EDataflowEditMeshSkeletonMirrorMatching::Name", EditConditionHides))
	FString LeftSuffix = TEXT("_l");

	UPROPERTY(EditAnywhere, Category = "Symmetry", meta = (EditCondition = "bSymmetry && MirrorMatching == EDataflowEditMeshSkeletonMirrorMatching::Name", EditConditionHides))
	FString RightSuffix = TEXT("_r");

	/** Largest distance between a bone and the mirrored position of its mirror bone, measured on the input skeleton */
	UPROPERTY(EditAnywhere, Category = "Symmetry", meta = (EditCondition = "bSymmetry && MirrorMatching == EDataflowEditMeshSkeletonMirrorMatching::Position", EditConditionHides, ClampMin = 0, Units = "cm"))
	float MirrorTolerance = 1.f;

	/** Radius of the joints on screen, in pixels */
	UPROPERTY(EditAnywhere, Category = "Display", meta = (ClampMin = 2, ClampMax = 30))
	float JointRadius = 20.f;

	UFUNCTION(CallInEditor, Category = "Reset")
	void ResetBone();

	UFUNCTION(CallInEditor, Category = "Reset")
	void ResetChain();

	UFUNCTION(CallInEditor, Category = "Reset")
	void ResetAll();

	UFUNCTION()
	TArray<FName> GetBoneNameOptions() const;

	TWeakObjectPtr<UDataflowEditMeshSkeletonTool> ToolWeak;
};

UCLASS()
class UDataflowEditMeshSkeletonToolBuilder : public UInteractiveToolBuilder, public IDataflowEditorToolBuilder
{
	GENERATED_BODY()

protected:
	//~ Begin IDataflowEditorToolBuilder interface
	virtual void GetSupportedConstructionViewModes(const UDataflowContextObject& ContextObject, TArray<const UE::Dataflow::IDataflowConstructionViewMode*>& Modes) const override;
	virtual bool CanSetConstructionViewWireframeActive() const override { return true; }
	//~ End IDataflowEditorToolBuilder interface

	//~ Begin UInteractiveToolBuilder interface
	virtual bool CanBuildTool(const FToolBuilderState& SceneState) const override;
	virtual UInteractiveTool* BuildTool(const FToolBuilderState& SceneState) const override;
	//~ End UInteractiveToolBuilder interface
};

/**
* Edit the bones of the EditMeshSkeleton node
* Joints are drawn over the mesh, the edits are previewed live and only written to the node on Accept
*/
UCLASS()
class UDataflowEditMeshSkeletonTool : public UInteractiveTool, public IClickDragBehaviorTarget, public IHoverBehaviorTarget
{
	GENERATED_BODY()

public:
	void Initialize(UDataflowContextObject* InContextObject);

	//~ Begin UInteractiveTool interface
	virtual void Setup() override;
	virtual void Shutdown(EToolShutdownType ShutdownType) override;
	virtual void DrawHUD(FCanvas* Canvas, IToolsContextRenderAPI* RenderAPI) override;
	virtual void OnPropertyModified(UObject* PropertySet, FProperty* Property) override;
	virtual bool HasCancel() const override { return true; }
	virtual bool HasAccept() const override { return true; }
	virtual bool CanAccept() const override;
	//~ End UInteractiveTool interface

	//~ Begin IClickDragBehaviorTarget interface
	virtual FInputRayHit CanBeginClickDragSequence(const FInputDeviceRay& PressPos) override;
	virtual void OnClickPress(const FInputDeviceRay& PressPos) override;
	virtual void OnClickDrag(const FInputDeviceRay& DragPos) override;
	virtual void OnClickRelease(const FInputDeviceRay& ReleasePos) override;
	virtual void OnTerminateDragSequence() override;
	//~ End IClickDragBehaviorTarget interface

	//~ Begin IHoverBehaviorTarget interface
	virtual FInputRayHit BeginHoverSequenceHitTest(const FInputDeviceRay& PressPos) override;
	virtual void OnBeginHover(const FInputDeviceRay& DevicePos) override;
	virtual bool OnUpdateHover(const FInputDeviceRay& DevicePos) override;
	virtual void OnEndHover() override;
	//~ End IHoverBehaviorTarget interface

	TConstArrayView<FName> GetBoneNames() const
	{
		return BoneNames;
	}

	void ResetSelectedBone();
	void ResetSelectedChain();
	void ResetAllBones();

	/** Replace the session edits, used by undo and redo */
	void RestoreSessionEdits(const FDataflowSkeletonEdits& InEdits);

	/** Whether the tool is between Setup and Shutdown, so the session undo steps can expire once it closes */
	bool IsSessionActive() const
	{
		return bSessionActive;
	}

private:
	FDataflowSkeletonEditNodeBase* GetNode() const;
	UE::Dataflow::FContext* GetDataflowContext() const;

	/** Read the input skeleton of the node */
	void ReadInputSkeleton();

	/** Apply the session edits on top of the input skeleton and refresh everything that depends on it */
	void UpdatePoses();

	void SelectBone(int32 BoneIndex);

	/** Follow the bones selected in the outliner or the viewport (@see FDataflowSkeletonEditNodeBase::OnBoneSelectionChanged) */
	void HandleOnBoneSelectionChanged(const TArray<FName>& SelectedBoneNames);

	void UpdateGizmo();
	void UpdateSelectedBoneProperties();
	void UpdateStatus();

	/** Set the component space transform of a bone, and of its mirror bone when symmetry is on */
	void SetBoneComponentTransform(int32 BoneIndex, const FTransform& StartTransform, const FTransform& NewTransform, int32 MirrorBoneIndex, const FTransform& MirrorStartTransform);
	void SetBoneLocalTransform(int32 BoneIndex, const FTransform& LocalTransform);
	void RemoveBoneEdits(TConstArrayView<int32> BoneIndices, const FText& ActionText);

	int32 FindMirrorBone(int32 BoneIndex) const;
	FVector MirrorVector(const FVector& Vector) const;
	FQuat MirrorRotation(const FQuat& Rotation) const;

	/** Rebuild MirrorBoneIndices from the symmetry settings */
	void UpdateMirrorBones();

	/** Whether the session edits differ from the node edits */
	bool AreSessionEditsModified() const;

	/** Joint drawn under the cursor, INDEX_NONE if none */
	int32 FindJointUnderCursor(const FInputDeviceRay& DeviceRay, double& OutDepth) const;

	/** Intersect the ray with the camera facing plane of the joint drag */
	bool IntersectDragPlane(const FRay& Ray, const FVector& PlaneOrigin, FVector& OutHit) const;

	/** Record the change since EditsBefore as one undo step */
	void EmitEditsChange(const FDataflowSkeletonEdits& EditsBefore, const FText& ActionText);

	/** Shared by the gizmo and the joint drag, the edits are rebuilt from the drag start on every update */
	void BeginBoneDrag();
	void UpdateBoneDrag(const FTransform& NewTransform);
	void EndBoneDrag();

	void OnGizmoBegin(UTransformProxy* Proxy);
	void OnGizmoChanged(UTransformProxy* Proxy, FTransform Transform);
	void OnGizmoEnd(UTransformProxy* Proxy);

	UPROPERTY()
	TObjectPtr<UDataflowEditMeshSkeletonToolProperties> Properties;

	UPROPERTY()
	TObjectPtr<UTransformProxy> TransformProxy;

	UPROPERTY()
	TObjectPtr<UCombinedTransformGizmo> TransformGizmo;

	TWeakObjectPtr<UDataflowContextObject> ContextObjectWeak;

	/** Input skeleton, before any edit */
	TArray<FName> BoneNames;
	TArray<int32> ParentIndices;
	TArray<FTransform> InputLocalPoses;
	TArray<FTransform> InputComponentPoses;

	/** Color of each bone, one per chain */
	TArray<FLinearColor> BoneColors;

	/** Edits of the session, written to the node on Accept */
	FDataflowSkeletonEdits SessionEdits;

	/** Skeleton with the session edits applied */
	TArray<FTransform> LocalPoses;
	TArray<FTransform> ComponentPoses;

	int32 SelectedBoneIndex = INDEX_NONE;

	int32 HoveredBoneIndex = INDEX_NONE;

	/** Mirror bone of each bone, INDEX_NONE when it has none */
	TArray<int32> MirrorBoneIndices;

	bool bSessionActive = false;

	FDelegateHandle OnBoneSelectionChangedDelegateHandle;

	/** Joint drag in the camera plane, the offset keeps the joint from jumping under the cursor */
	bool bJointDragging = false;
	FVector JointDragPlaneNormal = FVector::ZeroVector;
	FVector JointDragOffset = FVector::ZeroVector;

	/** State captured when a gizmo or joint drag starts */
	bool bGizmoDragging = false;
	bool bDragMoved = false;
	FDataflowSkeletonEdits DragStartEdits;
	FTransform DragStartTransform;
	int32 DragMirrorBoneIndex = INDEX_NONE;
	FTransform DragMirrorStartTransform;

	/** Joints as last drawn, in viewport pixels like the mouse position, so picking matches what the user sees */
	TArray<FVector2D> JointPixelPositions;
	TArray<bool> JointVisible;
	float JointPixelRadius = 20.f;

	FText LastActionText;
};
