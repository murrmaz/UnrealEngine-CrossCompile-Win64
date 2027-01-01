// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "BaseBehaviors/BehaviorTargetInterfaces.h"
#include "Containers/Array.h"
#include "Containers/Map.h"
#include "Delegates/IDelegateInstance.h"
#include "Framework/Commands/Commands.h"
#include "ISequencer.h"
#include "InputBehaviorSet.h"
#include "InputCoreTypes.h"
#include "Styling/AppStyle.h"
#include "Templates/SharedPointer.h"
#include "TrailHierarchy.h"
#include "UObject/Object.h"
#include "UObject/ObjectPtr.h"
#include "UObject/WeakObjectPtr.h"
#include "UObject/WeakObjectPtrTemplates.h"
#include "MotionTrailInteraction.generated.h"

class FCanvas;
class FUICommandList;
class IToolsContextRenderAPI;
class UCombinedTransformGizmo;
class UEditorInteractiveToolsContext;
class USingleClickInputBehavior;
class UTransformGizmo;
class UTransformProxy;
class UWorld;
enum class EMapChangeType : uint8;

// Delegate for plugins to register additional trail hierarchies with UMotionTrailInteraction.
// Fired during SetupIntegration() after the standard FSequencerTrailHierarchy instances are created.
DECLARE_MULTICAST_DELEGATE_TwoParams(FOnCreateAdditionalTrailHierarchies,
	TArray<TSharedPtr<UE::SequencerAnimTools::FTrailHierarchy>>&, TWeakPtr<ISequencer>);

/**
* IClickBehaviorTarget Wrapper to handle left and right clicks
*/
class FLeftRghtClickBehaviorTarget: public IClickBehaviorTarget
{
public:
	FLeftRghtClickBehaviorTarget() {};
	IClickBehaviorTarget* Target = nullptr;
	bool bIsLeft = true;
	//Target will check these and then revert them back after using them.
	bool bClicked = false;
	virtual FInputRayHit IsHitByClick(const FInputDeviceRay& ClickPos) override
	{
		bClicked = true;
		FInputRayHit Hit = Target->IsHitByClick(ClickPos);
		bClicked = false;
		return Hit;
	}
	virtual void OnClicked(const FInputDeviceRay& ClickPos) override
	{
		bClicked = true;
		Target->OnClicked(ClickPos);
		bClicked = false;
	}
	virtual void OnUpdateModifierState(int ModifierID, bool bIsOn) override
	{
		bClicked = true;
		Target->OnUpdateModifierState(ModifierID, bIsOn);
		bClicked = false;
	}
};

class FMotionTrailCommands : public TCommands<FMotionTrailCommands>
{
public:
	FMotionTrailCommands()
		: TCommands<FMotionTrailCommands>(
			"MotionTrailCommands",
			NSLOCTEXT("MotionTrailTool", "MotionTrailCommands", "Motion Trail Commands"),
			NAME_None,
			FAppStyle::GetAppStyleSetName()
		)
	{}


	virtual void RegisterCommands() override;
	static const TMap<FName, TArray<TSharedPtr<FUICommandInfo>>>& GetCommands()
	{
		return FMotionTrailCommands::Get().Commands;
	}

public:
	/** Move selected keys one frame left*/
	TSharedPtr<FUICommandInfo> TranslateSelectedKeysLeft;
	/** Move seleced keys one frame right*/
	TSharedPtr<FUICommandInfo> TranslateSelectedKeysRight;
	/** Frame the selection*/
	TSharedPtr<FUICommandInfo> FrameSelection;
	/** Deselect All*/
	TSharedPtr<FUICommandInfo> DeselectAll;

	TMap<FName, TArray<TSharedPtr<FUICommandInfo>>> Commands;
};

/**
 * Motion trails in the level viewport: owns the trail hierarchies of the open Sequencers, draws them,
 * and handles trail clicks, hotkeys and the trail key gizmo.
 */
UCLASS(Transient)
class UMotionTrailInteraction : public UObject, public IInputBehaviorSource, public IClickBehaviorTarget
{
	GENERATED_BODY()

public:
	/** The running interaction, or null while trails are hidden. */
	SEQUENCERANIMTOOLS_API static UMotionTrailInteraction* Get();

	/** Hooks the level editor tools context and builds the trail hierarchies and the gizmo. */
	void Initialize();

	/** Removes every hook and destroys the trail hierarchies and the gizmo. */
	void Shutdown();

	/** Whether Initialize hooked a tools context. */
	bool IsRunning() const { return ToolsContext.IsValid(); }

	// IInputBehaviorSource interface
	virtual const UInputBehaviorSet* GetInputBehaviors() const override { return BehaviorSet; }

	// IClickBehaviorTarget interface
	virtual FInputRayHit IsHitByClick(const FInputDeviceRay& ClickPos) override;
	virtual void OnClicked(const FInputDeviceRay& ClickPos) override;

	// IModifierToggleBehaviorTarget implementation, inherited through IClickBehaviorTarget
	virtual void OnUpdateModifierState(int ModifierID, bool bIsOn) override;

	/** Updates the trail hierarchies and the trail key gizmo. */
	SEQUENCERANIMTOOLS_API void Tick(float DeltaTime);

	/** Runs the trail command bound to a key; returns whether one ran. */
	bool ProcessCommandBindings(const FKey Key, const bool bRepeat) const;

	static FString TrailKeyTransformGizmoInstanceIdentifier;

public:

	// Support for gizmo. Since the points aren't individual components, we don't actually use UTransformProxy
	// for the transform forwarding- we just use it for the callbacks.
	UPROPERTY()
	TObjectPtr<UTransformProxy> TransformProxy;

	UPROPERTY()
	TObjectPtr<UCombinedTransformGizmo> TransformGizmo;

	UPROPERTY()
	TObjectPtr<UTransformGizmo> TRSGizmo = nullptr;

	FTransform StartDragTransform;
	bool bGizmoBeingDragged = false;
	FTransform GizmoTransform = FTransform::Identity;

	/** @return the trail hierarchy for a level editor Sequencer, or nullptr when there is none for it. */
	UE::SequencerAnimTools::FTrailHierarchy* GetHierarchyForSequencer(ISequencer* Sequencer) const
	{
		UE::SequencerAnimTools::FTrailHierarchy* const* Hierarchy = SequencerHierarchies.Find(Sequencer);
		return Hierarchy ? *Hierarchy : nullptr;
	}

	const TArray<TSharedPtr<UE::SequencerAnimTools::FTrailHierarchy>>& GetHierarchies() const { return TrailHierarchies; }

	/** @return whether a trail category of the hierarchy is visible. */
	bool IsHierarchyActive(const UE::SequencerAnimTools::FTrailHierarchy* Hierarchy) const;

	SEQUENCERANIMTOOLS_API void AddTrailHierarchy(TSharedPtr<UE::SequencerAnimTools::FTrailHierarchy> InHierarchy);

	// Plugins register callbacks here to add custom trail hierarchies during SetupIntegration().
	SEQUENCERANIMTOOLS_API static FOnCreateAdditionalTrailHierarchies OnCreateAdditionalTrailHierarchies;

	void SelectNone();

protected:
	void SetupIntegration();
	void ShutdownIntegration();

	/** Hooks the tools context, the input router and the gizmo; false when there is no level editor tools context. */
	bool HookToolsContext();
	void UnhookToolsContext();

	void Render(IToolsContextRenderAPI* RenderAPI);
	void DrawHUD(FCanvas* Canvas, IToolsContextRenderAPI* RenderAPI);

	/** Drops the hooks, the gizmo and the trail hierarchies when the level editor world is torn down, and builds them again for the next one. */
	void OnMapChanged(UWorld* World, EMapChangeType MapChangeType);

	void UpdateGizmoVisibility();
	void UpdateGizmoLocation();

	void GizmoTransformChanged(UTransformProxy* Proxy, FTransform Transform);
	void GizmoTransformStarted(UTransformProxy* Proxy);
	void GizmoTransformEnded(UTransformProxy* Proxy);

protected:
	//Actions
	void TranslateSelectedKeysLeft();
	void TranslateSelectedKeysRight();
	void FrameSelection();
	void DeleteSelectedKeys();
	bool SomeKeysAreSelected() const;

protected:

	TArray<TSharedPtr<UE::SequencerAnimTools::FTrailHierarchy>> TrailHierarchies;
	TMap<ISequencer*, UE::SequencerAnimTools::FTrailHierarchy*> SequencerHierarchies;
	FDelegateHandle OnSequencersChangedHandle;
	FDelegateHandle OnRenderHandle;
	FDelegateHandle OnDrawHUDHandle;
	FDelegateHandle OnTickHandle;
	FDelegateHandle OnMapChangedHandle;

	//ed mode for manips
	bool bManipulatorMadeChange = false;
	int32 TransactionIndex = -1;

protected:
	FLeftRghtClickBehaviorTarget LeftTarget;
	FLeftRghtClickBehaviorTarget RightTarget;

	UPROPERTY()
	TObjectPtr<UInputBehaviorSet> BehaviorSet;

	UPROPERTY()
	TObjectPtr<USingleClickInputBehavior> LeftClickBehavior = nullptr;

	UPROPERTY()
	TObjectPtr<USingleClickInputBehavior> RightClickBehavior = nullptr;

	/** The level editor tools context the interaction is hooked to. */
	TWeakObjectPtr<UEditorInteractiveToolsContext> ToolsContext;

	// Support for Alt,Shift and Ctrl toggles
	int32 ShiftModifierId = 1;
	bool bShiftModifierOn = false;
	int32 CtrlModifierId = 2;
	bool bCtrlModifierOn = false;
	int32 AltModiferId = 3;
	bool bAltModifierOn = false;

private:
	// Iterate all active hierarchies. The callable receives FTrailHierarchy&.
	template<typename Func>
	void ForEachActiveHierarchy(Func&& InFunc) const
	{
		for (const TSharedPtr<UE::SequencerAnimTools::FTrailHierarchy>& Hierarchy : TrailHierarchies)
		{
			if (IsHierarchyActive(Hierarchy.Get()))
			{
				InFunc(*Hierarchy);
			}
		}
	}

	// Iterate active hierarchies with early-out. The callable returns bool:
	// true to stop iteration, false to continue. Returns true if stopped early.
	template<typename Func>
	bool ForEachActiveHierarchyUntil(Func&& InFunc) const
	{
		for (const TSharedPtr<UE::SequencerAnimTools::FTrailHierarchy>& Hierarchy : TrailHierarchies)
		{
			if (IsHierarchyActive(Hierarchy.Get()))
			{
				if (InFunc(*Hierarchy))
				{
					return true;
				}
			}
		}
		return false;
	}

	TSharedPtr<FUICommandList> CommandBindings;

};
