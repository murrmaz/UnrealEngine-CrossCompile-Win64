// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Delegates/Delegate.h"
#include "UObject/Object.h"
#include "UObject/UnrealType.h"
#include "AnimationGhostingSettings.generated.h"

/**
 * Render settings shared by every tool that draws ghosts through the AnimationGhosting subsystem.
 * Ghosts use PreColor before the current frame and PostColor after, for both the outline and the fill. Both are
 * drawn by a screen-space pass (custom-depth stencil post-process): the outline fades from StartingOpacity
 * (current frame) to EndOpacity (far frame), and the flat fill is FillOpacity times that.
 */
UCLASS(MinimalAPI, config = EditorPerProjectUserSettings)
class UAnimationGhostingSettings : public UObject
{
	GENERATED_BODY()

public:
	/** Whether to draw the ghosted object's fill. The outline can be shown independently. */
	UPROPERTY(EditAnywhere, Config, Category = GhostRender)
	bool bShowGhostedObject = true;

	/**
	 * Draw ghosts with the source's own materials instead of the flat fill; the fill does not use the Pre/Post colors.
	 * Control shapes still fade (through their color parameter's alpha); opaque materials draw solid.
	 */
	UPROPERTY(EditAnywhere, Config, Category = GhostRender)
	bool bUseOriginalMaterials = false;

	/** Color of ghosts drawn before the current frame */
	UPROPERTY(EditAnywhere, Config, Category = GhostRender)
	FLinearColor PreColor = FLinearColor(0.1f, 0.8f, 0.2f);

	/** Color of ghosts drawn after the current frame */
	UPROPERTY(EditAnywhere, Config, Category = GhostRender)
	FLinearColor PostColor = FLinearColor(0.9f, 0.1f, 0.1f);

	/** Outline opacity at the current frame; ghosts fade from this toward EndOpacity */
	UPROPERTY(EditAnywhere, Config, Category = GhostRender, Meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float StartingOpacity = 1.0f;

	/** Outline opacity at the last frame drawn before or after the current frame */
	UPROPERTY(EditAnywhere, Config, Category = GhostRender, Meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float EndOpacity = 0.25f;

	/** Opacity of the flat fill, as a fraction of the ghost's outline opacity */
	UPROPERTY(EditAnywhere, Config, Category = GhostRender, Meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float FillOpacity = 0.15f;

	/** Whether to draw an outline (silhouette) around ghosted objects */
	UPROPERTY(EditAnywhere, Config, Category = GhostRender)
	bool bShowOutline = true;

	/** Outline thickness in screen pixels */
	UPROPERTY(EditAnywhere, Config, Category = GhostRender, Meta = (ClampMin = "0.0"))
	float OutlineWidth = 2.0f;

	/** Set r.CustomDepth to 3 (Enabled with Stencil) for the session when ghosts are shown and it is not 3 */
	UPROPERTY(EditAnywhere, Config, Category = GhostRender)
	bool bAutoEnableCustomStencil = false;

	/** True when neither the ghosted object nor its outline would draw */
	bool IsDrawingDisabled() const { return !bShowGhostedObject && !bShowOutline; }

	/** True when the fill is the flat screen-space fill rather than the source's own materials */
	bool UsesFlatFill() const { return bShowGhostedObject && !bUseOriginalMaterials; }

	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override
	{
		const FName PropertyName = (PropertyChangedEvent.Property != nullptr) ? PropertyChangedEvent.Property->GetFName() : NAME_None;
		OnGhostRenderPropertyChanged.Broadcast(PropertyName);
		// An interactive change (e.g. a slider being dragged) is not saved.
		if (PropertyChangedEvent.ChangeType != EPropertyChangeType::Interactive)
		{
			SaveConfig();
		}
	}

	DECLARE_MULTICAST_DELEGATE_OneParam(FOnGhostRenderPropertyChanged, FName);
	FOnGhostRenderPropertyChanged OnGhostRenderPropertyChanged;

	static UAnimationGhostingSettings* Get() { return GetMutableDefault<UAnimationGhostingSettings>(); }
};
