// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SceneCaptureToolset.h"
#include "ShowFlags/DebugShowFlags.h"
#include "ShowFlags/VisualizeShowFlags.h"
#include "ShowFlags/PostProcessShowFlags.h"

#if WITH_SCENECAPTURE_REALTIME_RECORDER
#include "RealtimeRecorderSubsystem.h"
#endif

#include "BufferVisualizationData.h"
#include "Blueprint/BlueprintExceptionInfo.h"
#include "Camera/CameraTypes.h"
#include "Camera/PlayerCameraManager.h"
#include "CanvasTypes.h"
#include "SceneCaptureAsync.h"
#include "SceneCaptureErrors.h"
#include "SceneCaptureFramebuffer.h"
#include "SceneCapturePlayerViewReader.h"
#include "SceneCaptureToolsetLog.h"
#include "SceneCaptureToolsetValidation.h"
#include "CoreGlobals.h"
#include "CoreTypes.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "DebugViewModeHelpers.h"
#include "Engine/Engine.h"
#include "Engine/EngineBaseTypes.h"
#include "Engine/EngineTypes.h"
#include "Engine/GameViewportClient.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/World.h"
#include "EngineModule.h"
#include "EngineUtils.h"
#include "GameFramework/Actor.h"
#include "GameFramework/PlayerController.h"
#include "Framework/Application/SlateApplication.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProperties.h"
#include "ImageCore.h"
#include "ImageUtils.h"
#include "LegacyScreenPercentageDriver.h"
#include "Logging/LogMacros.h"
#include "Materials/Material.h"
#include "MegaLightsVisualizationData.h"
#include "Misc/App.h"
#include "NaniteVisualizationData.h"
#include "PostProcess/PostProcessEndpoints.h"
#include "RendererInterface.h"
#include "Rendering/RenderingCommon.h"
#include "Rendering/SlateRenderer.h"
#include "RenderingThread.h"
#include "RenderRequest.h"
#include "RHICommandList.h"
#include "RenderUtils.h"
#include "RHIShaderPlatform.h"
#include "SceneInterface.h"
#include "SceneManagement.h"
#include "SceneView.h"
#include "SceneViewExtension.h"
#include "SceneViewStateReference.h"
#include "ShaderCore.h"
#include "ShowFlags.h"
#include "Slate/SceneViewport.h"
#include "Slate/SlateViewportProvider.h"
#include "SubstrateVisualizationData.h"
#include "TextureResource.h"
#include "ToolsetCore/WorldContextResolver.h"
#include "ToolsetRegistry/ObjectAccess.h"
#include "ToolsetRegistry/ToolsetImage.h"
#include "UnrealClient.h"
#include "UnrealEngine.h"
#include "UObject/Package.h"
#include "UObject/Stack.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/WeakObjectPtrTemplates.h"
#include "VirtualShadowMapVisualizationData.h"
#include "Widgets/SViewport.h"
#include "Widgets/SWindow.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(SceneCaptureToolset)

DEFINE_LOG_CATEGORY(LogSceneCaptureToolset);

// TODO: Investigate using UE::ToolsetRegistry::RaiseScriptError while preserving
// cooked exceptions (including Test/Shipping) and logging without a script frame.
void UE::SceneCaptureToolset::RaiseCaptureError(const FString& Message)
{
	// UKismetSystemLibrary::RaiseScriptError only logs in non-editor builds; the
	// tool dispatcher needs the exception delegate to produce a cooked MCP error.
	if (FFrame* Stack = FFrame::GetThreadLocalTopStackFrame())
	{
		const FBlueprintExceptionInfo Exception(EBlueprintExceptionType::UserRaisedError, FText::FromString(Message));
		FBlueprintCoreDelegates::ThrowScriptException(Stack->Object, *Stack, Exception);
	}
	else
	{
		UE_LOGF(LogSceneCaptureToolset, Error, "%ls", *Message);
	}
}

using UE::SceneCaptureToolset::RaiseCaptureError;

namespace
{
	TAutoConsoleVariable<int32> CVarMaxResolution(
		TEXT("r.SceneCaptureToolset.MaxResolution"),
		4096,
		TEXT("Maximum capture dimension (width or height) in pixels. "
			 "Larger dimensions are clamped and reported in capture warnings."));

	int32 GetMaxResolution()
	{
		return FMath::Max(1, CVarMaxResolution.GetValueOnGameThread());
	}

	bool IsExposedWorldType(EWorldType::Type Type)
	{
		return Type == EWorldType::Editor || Type == EWorldType::PIE || Type == EWorldType::Game;
	}

	// A retained world reference may outlive its engine world context.
	bool IsUsableWorld(const UWorld* World)
	{
		if (!IsValid(World) || !IsExposedWorldType(World->WorldType))
		{
			return false;
		}

		return GEngine && GEngine->GetWorldContextFromWorld(World) != nullptr;
	}

	FSceneCaptureWorldInfo MakeWorldInfo(UWorld* World)
	{
		FSceneCaptureWorldInfo Info;
		Info.World = World;

		if (!World)
		{
			return Info;
		}

		Info.WorldType = World->WorldType;
		Info.MapPath = World->GetPackage()->GetName();
		if (GEngine)
		{
			if (const FWorldContext* Context = GEngine->GetWorldContextFromWorld(World))
			{
				Info.PIEInstance = Context->PIEInstance;
			}
		}
		Info.bCanCapture = IsUsableWorld(World) && World->Scene && FApp::CanEverRender();
		return Info;
	}

	UE::SceneCaptureToolset::FPlayerViewReader GPlayerViewReaderOverride = nullptr;

	FMinimalViewInfo ReadPlayerView(const APlayerController& PlayerController)
	{
		if (GPlayerViewReaderOverride)
		{
			return GPlayerViewReaderOverride(PlayerController);
		}

		APlayerCameraManager* CameraManager = PlayerController.PlayerCameraManager;
		FMinimalViewInfo ViewInfo = CameraManager->GetCameraCacheView();
		CameraManager->GetCameraViewPoint(ViewInfo.Location, ViewInfo.Rotation);
		ViewInfo.FOV = CameraManager->GetFOVAngle();
		return ViewInfo;
	}

	FSceneCaptureCamera MakeCaptureView(const FMinimalViewInfo& ViewInfo)
	{
		FSceneCaptureCamera View;
		View.Location = ViewInfo.Location;
		View.Rotation = ViewInfo.Rotation;
		View.ProjectionMode = ViewInfo.ProjectionMode;
		View.FOV = ViewInfo.FOV;
		View.OrthoWidth = ViewInfo.OrthoWidth;
		if (ViewInfo.ProjectionMode == ECameraProjectionMode::Perspective && ViewInfo.PerspectiveNearClipPlane > 0.0f)
		{
			View.PerspectiveNearClipPlane = ViewInfo.PerspectiveNearClipPlane;
		}
		else if (ViewInfo.ProjectionMode == ECameraProjectionMode::Orthographic && !ViewInfo.bAutoCalculateOrthoPlanes)
		{
			View.OrthographicClipPlanes = FVector2D(ViewInfo.OrthoNearClipPlane, ViewInfo.OrthoFarClipPlane);
		}
		return View;
	}

	bool AreCaptureViewsEquivalent(const FSceneCaptureCamera& Left, const FSceneCaptureCamera& Right)
	{
		if (!Left.Location.Equals(Right.Location) || !Left.Rotation.Equals(Right.Rotation)
			|| Left.ProjectionMode != Right.ProjectionMode)
		{
			return false;
		}
		if (Left.ProjectionMode == ECameraProjectionMode::Perspective)
		{
			return FMath::IsNearlyEqual(Left.FOV, Right.FOV)
				&& Left.PerspectiveNearClipPlane == Right.PerspectiveNearClipPlane;
		}
		return FMath::IsNearlyEqual(Left.OrthoWidth, Right.OrthoWidth)
			&& Left.OrthographicClipPlanes == Right.OrthographicClipPlanes;
	}

	enum class EDispatchKind : uint8
	{
		// Configured by ApplyViewMode and EngineShowFlagOverride.
		ViewModeIndex,
		// Named visualization show flag.
		SfgVisualize,
		// Buffer-visualization material from a static row or live registry target.
		BufferVis,
		// Subsystem visualizer requiring a view-mode flag and a registered per-view sub-mode.
		VisualizeMode,
	};

	// Selects the registry and corresponding FSceneView visualization field.
	enum class EVisualizerRegistry : uint8
	{
		None,
		Nanite,
		VirtualShadowMap,
		Substrate,
		MegaLights,
	};

	// Availability is independent of the render dispatch kind.
	enum class EModeGate : uint8
	{
		None,
		// The show flag must exist and be enabled by its setter in this build.
		ShowFlagDefined,
		// Needs the debug-viewmode rendering pipeline.
		DebugViewModes,
		EditorScene,
		EditorSession,
		// Needs MegaLights enabled for the project.
		MegaLights,
		// Requires UseNanite support for the active shader platform.
		Nanite,
		VirtualShadowMap,
		Substrate,
		// The single-shot capture path does not allocate a view state.
		ViewState,
		// Requires the color-grading view extension and SM6 sub-views.
		ColorGrading,
		LightingProbes,
		DistanceFields,
	};

	// Static modes, including selected buffer-visualization targets. Other targets are enumerated from the registry.
	struct FModeRow
	{
		const TCHAR*        Name;
		const TCHAR*        DisplayName;
		ESceneCaptureModeGroup   Group;
		EDispatchKind       Kind;
		EModeGate           Gate               = EModeGate::None;
		// Used for view-family flags and material overrides. BufferVis always uses VMI_VisualizeBuffer.
		EViewModeIndex      ViewModeIndex      = VMI_Lit;
		// VisualizeMode rows only: selects the per-view Current<X>VisualizationMode field.
		EVisualizerRegistry VisualizerRegistry = EVisualizerRegistry::None;
		// Buffer material or required show-flag name. Null uses Name.
		const TCHAR*        EngineKey          = nullptr;
	};

	const TCHAR* GetEngineKey(const FModeRow& Row)
	{
		return Row.EngineKey ? Row.EngineKey : Row.Name;
	}

	static_assert(VMI_Max == 51,
		"EViewModeIndex changed: review SceneCaptureToolset mode support, exclusions and availability gates.");

	// Shared by Capture, ListModes and DescribeMode.
	static const FModeRow GModeTable[] =
	{
		// Buffer-visualization materials require AllowDebugViewmodes; otherwise the registry is empty.
		{ TEXT("BaseColor"),  TEXT("Base Color"),  ESceneCaptureModeGroup::GBuffer, EDispatchKind::BufferVis, EModeGate::DebugViewModes },
		{ TEXT("Normal"),     TEXT("Normal"),      ESceneCaptureModeGroup::GBuffer, EDispatchKind::BufferVis, EModeGate::DebugViewModes, VMI_Lit, EVisualizerRegistry::None, TEXT("WorldNormal") },
		{ TEXT("SceneDepth"), TEXT("Scene Depth"), ESceneCaptureModeGroup::GBuffer, EDispatchKind::BufferVis, EModeGate::DebugViewModes },

		{ TEXT("Lit"),                       TEXT("Lit"),                       ESceneCaptureModeGroup::ViewModes, EDispatchKind::ViewModeIndex, EModeGate::None,           VMI_Lit },
		{ TEXT("Unlit"),                     TEXT("Unlit"),                     ESceneCaptureModeGroup::ViewModes, EDispatchKind::ViewModeIndex, EModeGate::None,           VMI_Unlit },
		{ TEXT("Wireframe"),                 TEXT("Wireframe"),                 ESceneCaptureModeGroup::ViewModes, EDispatchKind::ViewModeIndex, EModeGate::DebugViewModes, VMI_Wireframe },
		{ TEXT("DetailLighting"),            TEXT("Detail Lighting"),           ESceneCaptureModeGroup::ViewModes, EDispatchKind::ViewModeIndex, EModeGate::ShowFlagDefined, VMI_Lit_DetailLighting, EVisualizerRegistry::None, TEXT("OverrideDiffuseAndSpecular") },
		{ TEXT("LightingOnly"),              TEXT("Lighting Only"),             ESceneCaptureModeGroup::ViewModes, EDispatchKind::ViewModeIndex, EModeGate::ShowFlagDefined, VMI_LightingOnly, EVisualizerRegistry::None, TEXT("LightingOnlyOverride") },
		{ TEXT("ShaderComplexity"),          TEXT("Shader Complexity"),         ESceneCaptureModeGroup::ViewModes, EDispatchKind::ViewModeIndex, EModeGate::DebugViewModes, VMI_ShaderComplexity },
		{ TEXT("QuadOverdraw"),              TEXT("Quad Overdraw"),             ESceneCaptureModeGroup::ViewModes, EDispatchKind::ViewModeIndex, EModeGate::DebugViewModes, VMI_QuadOverdraw },
		{ TEXT("ShaderComplexityWithQuads"), TEXT("Shader Complexity + Quads"), ESceneCaptureModeGroup::ViewModes, EDispatchKind::ViewModeIndex, EModeGate::DebugViewModes, VMI_ShaderComplexityWithQuadOverdraw },
		{ TEXT("LightComplexity"),           TEXT("Light Complexity"),          ESceneCaptureModeGroup::ViewModes, EDispatchKind::ViewModeIndex, EModeGate::ShowFlagDefined, VMI_LightComplexity, EVisualizerRegistry::None, TEXT("VisualizeLightCulling") },
		{ TEXT("StationaryLightOverlap"),    TEXT("Stationary Light Overlap"),  ESceneCaptureModeGroup::ViewModes, EDispatchKind::ViewModeIndex, EModeGate::EditorScene, VMI_StationaryLightOverlap },
		{ TEXT("LightmapDensity"),           TEXT("Lightmap Density"),          ESceneCaptureModeGroup::ViewModes, EDispatchKind::ViewModeIndex, EModeGate::DebugViewModes, VMI_LightmapDensity },
		{ TEXT("Reflections"),               TEXT("Reflections"),               ESceneCaptureModeGroup::ViewModes, EDispatchKind::ViewModeIndex, EModeGate::ShowFlagDefined, VMI_ReflectionOverride, EVisualizerRegistry::None, TEXT("ReflectionOverride") },
		{ TEXT("LODColoration"),             TEXT("LOD Coloration"),            ESceneCaptureModeGroup::ViewModes, EDispatchKind::ViewModeIndex, EModeGate::DebugViewModes, VMI_LODColoration },
		{ TEXT("HLODColoration"),            TEXT("HLOD Coloration"),           ESceneCaptureModeGroup::ViewModes, EDispatchKind::ViewModeIndex, EModeGate::DebugViewModes, VMI_HLODColoration },
		{ TEXT("PlayerCollision"),           TEXT("Player Collision"),          ESceneCaptureModeGroup::ViewModes, EDispatchKind::ViewModeIndex, EModeGate::DebugViewModes, VMI_CollisionPawn },
		{ TEXT("VisibilityCollision"),       TEXT("Visibility Collision"),      ESceneCaptureModeGroup::ViewModes, EDispatchKind::ViewModeIndex, EModeGate::DebugViewModes, VMI_CollisionVisibility },

		{ TEXT("AmbientOcclusion"), TEXT("Ambient Occlusion"), ESceneCaptureModeGroup::ViewModes, EDispatchKind::BufferVis, EModeGate::DebugViewModes },
		{ TEXT("Specular"),         TEXT("Specular"),          ESceneCaptureModeGroup::ViewModes, EDispatchKind::BufferVis, EModeGate::DebugViewModes },

		// TODO: Add temporal visualizers once captures retain view state across frames.
		// Motion/reprojection diagnostics require motion history; TSR/upscaler diagnostics also require temporal AA.
		{ TEXT("VisualizeHDR"),                 TEXT("HDR (Eye Adaptation)"),             ESceneCaptureModeGroup::ViewModes, EDispatchKind::SfgVisualize, EModeGate::ShowFlagDefined },
		{ TEXT("VisualizeLocalExposure"),       TEXT("Local Exposure"),                   ESceneCaptureModeGroup::ViewModes, EDispatchKind::SfgVisualize, EModeGate::ShowFlagDefined },
		{ TEXT("VisualizeColorGrading"),        TEXT("Visualize Color Grading"),          ESceneCaptureModeGroup::ViewModes, EDispatchKind::SfgVisualize, EModeGate::ColorGrading },
		{ TEXT("VisualizeDOF"),                 TEXT("Depth of Field Layers"),            ESceneCaptureModeGroup::ViewModes, EDispatchKind::SfgVisualize, EModeGate::ShowFlagDefined },
		{ TEXT("VisualizeOutOfBoundsPixels"),   TEXT("Out of Bounds Pixels"),             ESceneCaptureModeGroup::ViewModes, EDispatchKind::SfgVisualize, EModeGate::ShowFlagDefined },
		{ TEXT("GBufferHints"),                 TEXT("GBuffer Hints"),                    ESceneCaptureModeGroup::ViewModes, EDispatchKind::SfgVisualize, EModeGate::ShowFlagDefined },
		{ TEXT("VisualizeSSR"),                 TEXT("Screen Space Reflections"),         ESceneCaptureModeGroup::ViewModes, EDispatchKind::SfgVisualize, EModeGate::ViewState },
		{ TEXT("VisualizeSSS"),                 TEXT("Subsurface Scattering (SS)"),       ESceneCaptureModeGroup::ViewModes, EDispatchKind::SfgVisualize, EModeGate::ShowFlagDefined },
		{ TEXT("VisualizeShadingModels"),       TEXT("Shading Models"),                   ESceneCaptureModeGroup::ViewModes, EDispatchKind::SfgVisualize, EModeGate::ShowFlagDefined },
		{ TEXT("VisualizeMeshDistanceFields"),  TEXT("Mesh Distance Fields"),             ESceneCaptureModeGroup::ViewModes, EDispatchKind::SfgVisualize, EModeGate::DistanceFields },
		{ TEXT("VisualizeDistanceFieldAO"),     TEXT("Distance Field Ambient Occlusion"), ESceneCaptureModeGroup::ViewModes, EDispatchKind::SfgVisualize, EModeGate::DistanceFields },
		{ TEXT("VisualizeGlobalDistanceField"), TEXT("Global Distance Field"),            ESceneCaptureModeGroup::ViewModes, EDispatchKind::SfgVisualize, EModeGate::DistanceFields },
		{ TEXT("VisualizeLightingOnProbes"),    TEXT("Debug Lighting on Probes"),         ESceneCaptureModeGroup::ViewModes, EDispatchKind::SfgVisualize, EModeGate::LightingProbes },
		{ TEXT("PreviewShadowsIndicator"),      TEXT("Preview Shadows Indicator"),        ESceneCaptureModeGroup::ViewModes, EDispatchKind::SfgVisualize, EModeGate::ShowFlagDefined },
		{ TEXT("PrecomputedVisibilityCells"),   TEXT("Precomputed Visibility Cells"),     ESceneCaptureModeGroup::ViewModes, EDispatchKind::SfgVisualize, EModeGate::ShowFlagDefined },
		{ TEXT("VisualizeVolumetricLightmap"),  TEXT("Volumetric Lightmap"),              ESceneCaptureModeGroup::ViewModes, EDispatchKind::SfgVisualize, EModeGate::ShowFlagDefined },
		{ TEXT("VolumeLightingSamples"),        TEXT("Volume Lighting Samples"),          ESceneCaptureModeGroup::ViewModes, EDispatchKind::SfgVisualize, EModeGate::ShowFlagDefined },
		{ TEXT("OcclusionMeshes"),              TEXT("Visualize Occlusion Queries"),      ESceneCaptureModeGroup::ViewModes, EDispatchKind::SfgVisualize, EModeGate::ShowFlagDefined },

		// TODO: Add Lumen visualization once captures retain view state registered with the scene through AddLumenSceneData.
		{ TEXT("VisualizeNanite"),           TEXT("Nanite Visualization"),             ESceneCaptureModeGroup::ViewModes, EDispatchKind::VisualizeMode, EModeGate::Nanite,     VMI_VisualizeNanite,           EVisualizerRegistry::Nanite },
		{ TEXT("VisualizeMegaLights"),       TEXT("MegaLights Visualization"),         ESceneCaptureModeGroup::ViewModes, EDispatchKind::VisualizeMode, EModeGate::MegaLights, VMI_VisualizeMegaLights,       EVisualizerRegistry::MegaLights },
		{ TEXT("VisualizeVirtualShadowMap"), TEXT("Virtual Shadow Map Visualization"), ESceneCaptureModeGroup::ViewModes, EDispatchKind::VisualizeMode, EModeGate::VirtualShadowMap, VMI_VisualizeVirtualShadowMap, EVisualizerRegistry::VirtualShadowMap },
		{ TEXT("VisualizeSubstrate"),        TEXT("Substrate Visualization"),          ESceneCaptureModeGroup::ViewModes, EDispatchKind::VisualizeMode, EModeGate::Substrate,  VMI_VisualizeSubstrate,        EVisualizerRegistry::Substrate },

		// Scene-content requirements are not represented by build/session availability.
		{ TEXT("VisualizeSkyAtmosphere"),       TEXT("Sky Atmosphere"),        ESceneCaptureModeGroup::ViewModes, EDispatchKind::SfgVisualize, EModeGate::EditorSession },
		{ TEXT("VisualizeSkyLightIlluminance"), TEXT("Sky Light Illuminance"), ESceneCaptureModeGroup::ViewModes, EDispatchKind::SfgVisualize, EModeGate::EditorSession },
		{ TEXT("VisualizeLocalFogVolumes"),     TEXT("Local Fog Volumes"),     ESceneCaptureModeGroup::ViewModes, EDispatchKind::SfgVisualize, EModeGate::EditorSession },
		{ TEXT("VisualizePostProcessStack"),    TEXT("Post Process Stack"),    ESceneCaptureModeGroup::ViewModes, EDispatchKind::SfgVisualize, EModeGate::ShowFlagDefined },
	};

	// Accepts buffer aliases. Matching is case-sensitive and does not trim whitespace.
	const FModeRow* FindModeRow(const FString& Name)
	{
		for (const FModeRow& Row : GModeTable)
		{
			if (Name.Equals(Row.Name, ESearchCase::CaseSensitive)
				|| (Row.Kind == EDispatchKind::BufferVis && Row.EngineKey
					&& Name.Equals(Row.EngineKey, ESearchCase::CaseSensitive)))
			{
				return &Row;
			}
		}
		return nullptr;
	}

	FString GetUnavailableShowFlagReason(const FModeRow& Row)
	{
		const int32 FlagIndex = FEngineShowFlags::FindIndexByName(GetEngineKey(Row));
		if (FlagIndex < 0)
		{
			return FString::Printf(
				TEXT("Capture: mode '%s' names show flag '%s', which this engine build does not define."),
				Row.Name, GetEngineKey(Row));
		}

		// Fixed-off Shipping flags still have names and indices, but their setters are no-ops.
		FEngineShowFlags Flags(ESFIM_Game);
		Flags.SetSingleFlag(static_cast<uint32>(FlagIndex), true);
		if (!Flags.GetSingleFlag(static_cast<uint32>(FlagIndex)))
		{
			return FString::Printf(
				TEXT("Capture: mode '%s' requires show flag '%s', which this build fixes off."),
				Row.Name, GetEngineKey(Row));
		}

		return {};
	}

	FString GetUnavailableBufferMaterialReason(const FString& ModeName, FName MaterialName)
	{
		UMaterialInterface* Interface = GetBufferVisualizationData().GetMaterial(MaterialName);
		const UMaterial* Material = Interface ? Interface->GetMaterial() : nullptr;
		if (!Material || !Material->IsPostProcessMaterial())
		{
			return FString::Printf(
				TEXT("Capture: mode '%s' requires a registered post-process visualization material '%s'."),
				*ModeName, *MaterialName.ToString());
		}
		return {};
	}

	// Shared availability checks and error text for discovery and capture.
	FString GetModeUnavailableReason(const FModeRow& Row, const UWorld* World = nullptr)
	{
#if !WITH_EDITOR && UE_BUILD_SHIPPING
		if (Row.VisualizerRegistry == EVisualizerRegistry::Nanite
			|| Row.VisualizerRegistry == EVisualizerRegistry::VirtualShadowMap)
		{
			return FString::Printf(TEXT("Capture: mode '%s' visualization is not compiled into Shipping clients."), Row.Name);
		}
#endif

		switch (Row.Gate)
		{
		case EModeGate::None:
			break;

		case EModeGate::ShowFlagDefined:
			return GetUnavailableShowFlagReason(Row);

		case EModeGate::EditorSession:
			if (!GIsEditor)
			{
				return FString::Printf(
					TEXT("Capture: mode '%s' requires an editor session; this renderer diagnostic does not run in cooked clients."),
					Row.Name);
			}
			return GetUnavailableShowFlagReason(Row);

		case EModeGate::EditorScene:
		case EModeGate::DebugViewModes:
		{
			if (Row.Gate == EModeGate::EditorScene
				&& (!GIsEditor || (World && !World->Scene->IsEditorScene())))
			{
				return FString::Printf(
					TEXT("Capture: mode '%s' requires an editor scene; Game and PIE worlds do not render this diagnostic."),
					Row.Name);
			}
			// AllowDebugViewmodes also checks runtime configuration; the compile-time macro is insufficient.
			if (!AllowDebugViewmodes())
			{
				return FString::Printf(
					TEXT("Capture: mode '%s' needs the debug-viewmode rendering pipeline, which this configuration disables."),
					Row.Name);
			}
			EDebugViewShaderMode ShaderMode = DVSM_None;
			switch (Row.ViewModeIndex)
			{
			case VMI_ShaderComplexity:
				ShaderMode = DVSM_ShaderComplexity;
				break;
			case VMI_ShaderComplexityWithQuadOverdraw:
				ShaderMode = DVSM_ShaderComplexityContainedQuadOverhead;
				break;
			case VMI_QuadOverdraw:
				ShaderMode = DVSM_QuadComplexity;
				break;
			default:
				break;
			}
			if (ShaderMode != DVSM_None && !AllowDebugViewShaderMode(ShaderMode, GMaxRHIShaderPlatform, GMaxRHIFeatureLevel))
			{
				return FString::Printf(
					TEXT("Capture: mode '%s' requires debug-view shader mode '%s', which this build and shader platform do not support."),
					Row.Name, DebugViewShaderModeToString(ShaderMode));
			}
			break;
		}

		case EModeGate::MegaLights:
		{
			static const auto* CVar = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.MegaLights.EnableForProject"));
			if (!CVar || CVar->GetValueOnGameThread() == 0)
			{
				return FString::Printf(
					TEXT("Capture: mode '%s' requires MegaLights to be enabled for the project (r.MegaLights.EnableForProject)."),
					Row.Name);
			}
			break;
		}

		case EModeGate::Nanite:
			// Without Nanite support, the renderer skips the diagnostic pass.
			if (!UseNanite(GMaxRHIShaderPlatform))
			{
				return FString::Printf(
					TEXT("Capture: mode '%s' requires Nanite, which this RHI and feature level do not support."),
					Row.Name);
			}
			break;

		case EModeGate::VirtualShadowMap:
			if (!UseVirtualShadowMaps(GMaxRHIShaderPlatform))
			{
				return FString::Printf(
					TEXT("Capture: mode '%s' requires virtual shadow maps (r.Shadow.Virtual.Enable) and a supported shader platform."),
					Row.Name);
			}
			break;

		case EModeGate::Substrate:
			if (!Substrate::IsSubstrateEnabled())
			{
				return FString::Printf(
					TEXT("Capture: mode '%s' requires Substrate to be enabled for the project (r.Substrate)."),
					Row.Name);
			}
			if (GetSubstrateVisualizationData().GetModeMap().IsEmpty())
			{
				return FString::Printf(
					TEXT("Capture: mode '%s' has no available Substrate visualization sub-modes in this configuration."),
					Row.Name);
			}
			break;

		case EModeGate::ViewState:
			return FString::Printf(
				TEXT("Capture: mode '%s' requires view state, which the single-shot capture path does not provide."),
				Row.Name);

		case EModeGate::ColorGrading:
			// Renderer.cpp does not register the color-grading view extension in unattended sessions.
			if (FApp::IsUnattended())
			{
				return FString::Printf(
					TEXT("Capture: mode '%s' requires the color-grading view extension, which the renderer does not register in unattended sessions."),
					Row.Name);
			}
			// The show flag remains accessible below SM6, but all three sub-views require SM6.
			if (!IsFeatureLevelSupported(GMaxRHIShaderPlatform, ERHIFeatureLevel::SM6))
			{
				return FString::Printf(
					TEXT("Capture: mode '%s' requires SM6 for its color-grading sub-views, which this RHI and feature level do not support."),
					Row.Name);
			}
			return GetUnavailableShowFlagReason(Row);

		case EModeGate::LightingProbes:
#if UE_BUILD_SHIPPING || !WITH_EDITORONLY_DATA
			return FString::Printf(TEXT("Capture: mode '%s' requires editor-only renderer data."), Row.Name);
#else
			if (!FPlatformProperties::HasEditorOnlyData())
			{
				return FString::Printf(TEXT("Capture: mode '%s' requires editor-only renderer data."), Row.Name);
			}
			if (!IsFeatureLevelSupported(World ? World->Scene->GetShaderPlatform() : GMaxRHIShaderPlatform, ERHIFeatureLevel::SM6))
			{
				return FString::Printf(TEXT("Capture: mode '%s' requires SM6 lighting-probe shaders."), Row.Name);
			}
			return GetUnavailableShowFlagReason(Row);
#endif

		case EModeGate::DistanceFields:
		{
			// The compositor skips the diagnostic if the endpoint cannot produce a texture.
			const EShaderPlatform ShaderPlatform = World && World->Scene ? World->Scene->GetShaderPlatform() : GMaxRHIShaderPlatform;
			if (!ShouldCompileDistanceFieldAOShaders(ShaderPlatform))
			{
				return FString::Printf(
					TEXT("Capture: mode '%s' requires distance-field AO shaders. Enable mesh distance fields (r.GenerateMeshDistanceFields) and use a shader platform that supports distance-field AO."),
					Row.Name);
			}
			return GetUnavailableShowFlagReason(Row);
		}
		}

		return Row.Kind == EDispatchKind::BufferVis
			? GetUnavailableBufferMaterialReason(Row.Name, FName(GetEngineKey(Row))) : FString();
	}

	bool IsSupportedBufferVisualizationTarget(const FString& Name)
	{
		// Raw world-unit depth needs floating-point output or an explicit display mapping.
		// Exclude it from both discovery and resolution while capture writes UNorm PNGs.
		return Name != TEXT("SceneDepthWorldUnits") && Name != TEXT("CustomDepthWorldUnits");
	}

	FSceneCaptureMode MakeModeInfo(const FModeRow& Row)
	{
		FSceneCaptureMode Mode;
		Mode.Name = Row.Name;
		Mode.DisplayName = Row.DisplayName;
		Mode.Group = Row.Group;
		Mode.UnavailableReason = GetModeUnavailableReason(Row);
		Mode.bAvailable = Mode.UnavailableReason.IsEmpty();
		return Mode;
	}

	// Resolved render settings. Defaults describe a live buffer-visualization target.
	struct FResolvedMode
	{
		EDispatchKind       Kind = EDispatchKind::BufferVis;
		EViewModeIndex      ViewModeIndex = VMI_VisualizeBuffer;
		// SfgVisualize only: the show flag to set.
		const TCHAR*        ShowFlagName = nullptr;
		// BufferVis only: the buffer-vis channel to display.
		FName               BufferTargetName;
		// VisualizeMode only: which per-view field to write, and the sub-mode name to write.
		EVisualizerRegistry VisualizerRegistry = EVisualizerRegistry::None;
		FName               VisualizerModeName;
	};

	template <typename ModeMapType>
	FName ResolveRegistrySubMode(
		const ModeMapType& ModeMap,
		const FString& SubMode,
		const TCHAR* DefaultName,
		const TCHAR* Label,
		FString& OutError)
	{
		const FName RequestedName(SubMode.IsEmpty() ? DefaultName : *SubMode);
		if (ModeMap.Contains(RequestedName))
		{
			return RequestedName;
		}
		OutError = FString::Printf(
			TEXT("Capture: VisualizationSubMode '%s' is not available for %s. Use DescribeMode to list valid sub-modes."),
			*RequestedName.ToString(), Label);
		return NAME_None;
	}

	template <typename ModeMapType>
	void AppendSubModes(const ModeMapType& ModeMap, TArray<FSceneCaptureSubMode>& OutModes)
	{
		TSet<FName> Seen;
		for (auto It = ModeMap.CreateConstIterator(); It; ++It)
		{
			if (Seen.Contains(It->Key))
			{
				continue;
			}
			Seen.Add(It->Key);
			FSceneCaptureSubMode& Mode = OutModes.AddDefaulted_GetRef();
			Mode.Name = It->Key.ToString();
			Mode.DisplayName = It->Value.ModeText.ToString();
			Mode.Description = It->Value.ModeDesc.ToString();
		}
		OutModes.Sort([](const FSceneCaptureSubMode& Left, const FSceneCaptureSubMode& Right)
		{
			return Left.Name < Right.Name;
		});
	}

	// Defaults must not depend on registry iteration order. Failure returns NAME_None and sets OutError.
	FName ResolveVisualizerSubMode(
		EVisualizerRegistry Registry,
		const FString&      SubMode,
		FString&            OutError)
	{
		switch (Registry)
		{
		case EVisualizerRegistry::Nanite:
			return ResolveRegistrySubMode(GetNaniteVisualizationData().GetModeMap(), SubMode, TEXT("Overview"), TEXT("Nanite"), OutError);

		case EVisualizerRegistry::VirtualShadowMap:
			return ResolveRegistrySubMode(GetVirtualShadowMapVisualizationData().GetModeMap(), SubMode, TEXT("Overview"), TEXT("Virtual Shadow Map"), OutError);

		case EVisualizerRegistry::Substrate:
			return ResolveRegistrySubMode(GetSubstrateVisualizationData().GetModeMap(), SubMode, TEXT("MaterialCount"), TEXT("Substrate"), OutError);

		case EVisualizerRegistry::MegaLights:
			return ResolveRegistrySubMode(GetMegaLightsVisualizationData().GetModeMap(), SubMode, TEXT("Overview"), TEXT("MegaLights"), OutError);

		case EVisualizerRegistry::None:
			break;
		}

		OutError = TEXT("Capture: internal error: ResolveVisualizerSubMode called for a non-registry row.");
		return NAME_None;
	}

	void PopulateModeGuidance(const FModeRow* Row, FSceneCaptureModeDetails& Details)
	{
		const EDispatchKind Kind = Row ? Row->Kind : EDispatchKind::BufferVis;
		if (Kind == EDispatchKind::BufferVis)
		{
			Details.Description = FString::Printf(TEXT("Inspect the '%s' buffer channel using the engine visualization material's colour mapping. "
				"PNG bytes are not raw buffer values."), *Details.Mode.DisplayName);
			if (Details.Mode.Name == TEXT("BaseColor"))
			{
				Details.Description = TEXT("Inspect material base colour independently of scene lighting. "
					"Display-encoded base colour, not linear material parameter values.");
			}
			else if (Details.Mode.Name == TEXT("Normal"))
			{
				Details.Description = TEXT("Inspect world-space surface normal directions and discontinuities. "
					"Normals are remapped to display colours; RGB bytes are not signed vector components.");
			}
			else if (Details.Mode.Name.Contains(TEXT("Depth")))
			{
				Details.Description = TEXT("Inspect depth discontinuities and silhouettes. The material's depth mapping may wrap or quantize; "
					"brightness need not increase with distance. "
					"PNG intensity is not a distance in centimetres.");
			}
			return;
		}

		if (Kind == EDispatchKind::VisualizeMode)
		{
			Details.Description = FString::Printf(TEXT("Inspect %s with the diagnostics listed in SubModes. "
				"Read each sub-mode's description and legend; these are not GPU-time measurements. "
				"Registry membership does not guarantee pass activation or relevant scene content."), Row->DisplayName);
			switch (Row->VisualizerRegistry)
			{
			case EVisualizerRegistry::Nanite:
				AppendSubModes(GetNaniteVisualizationData().GetModeMap(), Details.SubModes);
				for (FSceneCaptureSubMode& SubMode : Details.SubModes)
				{
					if (!SubMode.Description.IsEmpty())
					{
						continue;
					}
					const FName Name(*SubMode.Name);
					if (Name == "Overview")
					{
						SubMode.Description = TEXT("Mosaic of Nanite diagnostics. Select a named sub-mode to view one tile at full resolution.");
					}
					else if (Name == "Mask")
					{
						SubMode.Description = TEXT("Green overlays Nanite-rendered pixels; red overlays non-Nanite scene geometry. "
							"Fixed colours show Nanite coverage, not triangle counts or GPU cost.");
					}
					else if (Name == "Triangles")
					{
						SubMode.Description = TEXT("Categorical colours distinguish rendered Nanite triangles, not source triangle counts or GPU cost.");
					}
					else if (Name == "Clusters")
					{
						SubMode.Description = TEXT("Categorical colours distinguish Nanite clusters (groups of triangles). "
							"Colours depend on runtime allocation; compare boundaries, not RGB values or brightness as cost.");
					}
					else if (Name == "Instances" || Name == "Primitives")
					{
						SubMode.Description = TEXT("Categorical colours distinguish Nanite instances or primitives. Match silhouettes to scene objects; colours do not measure workload.");
					}
					else if (Name == "Overdraw")
					{
						SubMode.Description = TEXT("Visualizes Nanite raster overdraw. Use the displayed legend to find relative hotspots; confirm actual cost with profiling.");
					}
					else
					{
						SubMode.Description = TEXT("No registry guidance. Consult image labels, the legend or renderer documentation before interpreting values.");
					}
				}
				break;
			case EVisualizerRegistry::VirtualShadowMap:
				AppendSubModes(GetVirtualShadowMapVisualizationData().GetModeMap(), Details.SubModes);
				break;
			case EVisualizerRegistry::Substrate:
				AppendSubModes(GetSubstrateVisualizationData().GetModeMap(), Details.SubModes);
				break;
			case EVisualizerRegistry::MegaLights:
				AppendSubModes(GetMegaLightsVisualizationData().GetModeMap(), Details.SubModes);
				break;
			case EVisualizerRegistry::None:
				break;
			}
			FString Error;
			const FName DefaultName = ResolveVisualizerSubMode(Row->VisualizerRegistry, FString(), Error);
			if (!DefaultName.IsNone())
			{
				Details.DefaultSubMode = DefaultName.ToString();
			}
			return;
		}

		if (Kind == EDispatchKind::SfgVisualize)
		{
			Details.Description = FString::Printf(TEXT("Inspect the '%s' diagnostic using its image labels and legend."), Row->DisplayName);
			if (Details.Mode.Name == TEXT("VisualizeSkyAtmosphere"))
			{
				Details.Description += TEXT(" Requires a SkyAtmosphere component for diagnostic output.");
			}
			else if (Details.Mode.Name == TEXT("VisualizeSkyLightIlluminance"))
			{
				Details.Description += TEXT(" Requires a SkyLight for diagnostic output.");
			}
			else if (Details.Mode.Name == TEXT("VisualizeLocalFogVolumes"))
			{
				Details.Description += TEXT(" Requires local fog volumes for diagnostic output.");
			}
			else if (Details.Mode.Name == TEXT("VisualizePostProcessStack"))
			{
				Details.Description = TEXT("Lists post-process volumes considered at the capture location and their effective weights. "
					"A volume with zero effective weight does not contribute. The image-only table can clip.");
			}
			else if (Details.Mode.Name == TEXT("VisualizeColorGrading"))
			{
				Details.Description = TEXT("RGB parade: channel values across horizontal image positions. Vectorscope: colour/chroma distribution. "
					"Histograms: value frequencies. "
					"Plots summarize sampled scene colour, not raw HDR values in PNG pixels. Check axis and colour-space conventions before measuring values.");
			}
			else if (Details.Mode.Name == TEXT("VisualizeSSS") || Details.Mode.Name == TEXT("VisualizeLocalExposure"))
			{
				Details.Description += TEXT(" Diagnostic panels depend on scene-texture extent, which can retain earlier larger captures in the editor. "
					"Do not compare panel pixels across different capture-size histories.");
			}
			Details.Description += TEXT(" Show-flag support does not verify pass activation; scene content and additional renderer settings are not checked.");
			if (Row->Gate == EModeGate::EditorSession)
			{
				Details.Description += TEXT(" This diagnostic requires an editor session.");
			}
			return;
		}

		switch (Row->ViewModeIndex)
		{
		case VMI_Lit:
			Details.Description = TEXT("Establish an offscreen scene reference before comparing diagnostic views.");
			break;
		case VMI_Unlit:
			Details.Description = TEXT("Separate material appearance from scene lighting.");
			break;
		case VMI_Wireframe:
			Details.Description = TEXT("Inspect visible mesh topology and geometric density.");
			break;
		case VMI_Lit_DetailLighting:
			Details.Description = TEXT("Inspect lighting and surface detail while suppressing material base-colour variation.");
			break;
		case VMI_LightingOnly:
			Details.Description = TEXT("Inspect illumination with lighting-only material overrides.");
			break;
		case VMI_ReflectionOverride:
			Details.Description = TEXT("Inspect reflections with reflective material overrides.");
			break;
		case VMI_ShaderComplexity:
		case VMI_ShaderComplexityWithQuadOverdraw:
			Details.Description = FString::Printf(TEXT("%s shows accumulated shader-instruction estimates using the configured colour ramp. "
				"Overlapping layers increase the estimate; this is neither per-material instruction count nor GPU time. "
				"Requires editor-only shader statistics unavailable in ordinary cooked clients."), Row->DisplayName);
			break;
		case VMI_QuadOverdraw:
			Details.Description = TEXT("Compare relative pixel-quad work using the legend. Overlapping layers and small triangle edges can increase the result. "
				"This is not shader-instruction complexity or GPU time. Coverage atomics can vary between frames; "
				"compare regions and controls rather than exact pixels.");
			break;
		case VMI_LightComplexity:
			Details.Description = TEXT("Colour ramp for estimated lighting/light-culling work, not a literal visible-light count or GPU time. "
				"The inherited MaxShaderComplexityCount and VS/PS legend labels are not valid units for this mode.");
			break;
		case VMI_StationaryLightOverlap:
			Details.Description = TEXT("Inspect stationary-light overlap and shadow-channel allocation using light mobility and attenuation bounds. "
				"Overlap colours are not GPU timings. "
				"Requires an editor scene; Game and PIE worlds do not render this diagnostic.");
			break;
		case VMI_LightmapDensity:
			Details.Description = TEXT("Compare lightmap texel density against configured ideal/max thresholds to find inconsistent allocation. Does not measure GPU cost.");
			break;
		case VMI_LODColoration:
		case VMI_HLODColoration:
			Details.Description = TEXT("Inspect the selected mesh LOD or HLOD representation. Categorical engine LOD colours, not a cost heatmap.");
			break;
		case VMI_CollisionPawn:
			Details.Description = TEXT("Inspect geometry relevant to pawn collision.");
			break;
		case VMI_CollisionVisibility:
			Details.Description = TEXT("Inspect geometry relevant to visibility collision queries.");
			break;
		default:
			Details.Description = FString::Printf(TEXT("Inspect the scene using %s."), Row->DisplayName);
			break;
		}
	}

	struct FCameraMatrices
	{
		FVector  ViewOrigin;
		FMatrix  ViewRotationMatrix;
		FMatrix  ProjectionMatrix;
	};

	bool AreOrthographicClipPlanesValid(const FVector2D& Planes)
	{
		if (Planes.ContainsNaN() || FMath::Abs(Planes.X) >= MAX_flt || FMath::Abs(Planes.Y) >= MAX_flt)
		{
			return false;
		}
		const float NearPlane = static_cast<float>(Planes.X);
		const float FarPlane = static_cast<float>(Planes.Y);
		const float Span = FarPlane - NearPlane;
		return FMath::IsFinite(Span) && Span > 0.0f && FMath::IsFinite(1.0f / Span);
	}

	FCameraMatrices BuildCameraMatrices(const FSceneCaptureCamera& Camera, const FIntRect& ViewRect)
	{
		FCameraMatrices Out;
		Out.ViewOrigin = Camera.Location;

		// Convert Unreal's X-forward axes to the renderer's Z-forward view space.
		FTransform RotTransform(Camera.Rotation);
		RotTransform.SetTranslation(FVector::ZeroVector);
		RotTransform.SetScale3D(FVector::OneVector);
		Out.ViewRotationMatrix = RotTransform.ToInverseMatrixWithScale()
			* FMatrix(
				FPlane(0, 0, 1, 0),
				FPlane(1, 0, 0, 0),
				FPlane(0, 1, 0, 0),
				FPlane(0, 0, 0, 1));

		FMinimalViewInfo ViewInfo;
		ViewInfo.Location       = Camera.Location;
		ViewInfo.Rotation       = Camera.Rotation;
		ViewInfo.ProjectionMode = Camera.ProjectionMode;
		ViewInfo.FOV            = Camera.FOV;
		ViewInfo.OrthoWidth     = Camera.OrthoWidth;
		if (Camera.PerspectiveNearClipPlane.IsSet())
		{
			ViewInfo.PerspectiveNearClipPlane = Camera.PerspectiveNearClipPlane.GetValue();
		}
		if (Camera.OrthographicClipPlanes.IsSet())
		{
			ViewInfo.bAutoCalculateOrthoPlanes = false;
			ViewInfo.OrthoNearClipPlane = static_cast<float>(Camera.OrthographicClipPlanes->X);
			ViewInfo.OrthoFarClipPlane = static_cast<float>(Camera.OrthographicClipPlanes->Y);
		}

		FSceneViewProjectionData ProjData;
		ProjData.ViewOrigin = Out.ViewOrigin;
		ProjData.ViewRotationMatrix = Out.ViewRotationMatrix;
		ProjData.SetViewRectangle(ViewRect);
		FMinimalViewInfo::CalculateProjectionMatrixGivenViewRectangle(
			ViewInfo,
			AspectRatio_MaintainXFOV,
			ViewRect,
			ProjData);

		// Orthographic near-plane correction moves the origin as well as changing the projection.
		Out.ViewOrigin = ProjData.ViewOrigin;
		Out.ProjectionMatrix = ProjData.ProjectionMatrix;
		return Out;
	}

	// ScreenPercentage scales internal resolution without changing the output dimensions.
	// Fails if the mode is drawn with on-screen debug, which the ShowFlag.OnScreenDebug console command forces off.
	// For a buffer mode, OutBufferRequest gets a request for the buffer's endpoint, whose response tells whether the buffer was drawn.
	bool RenderViewFamilyOffscreen(
		UWorld*                 World,
		const FSceneCaptureCamera&     Camera,
		const FResolvedMode&    Mode,
		float                   ScreenPercentage,
		FTextureRenderTargetResource& RenderTargetResource,
		const FIntPoint&        Dims,
		FSceneViewStateInterface* ViewState,
		bool bCameraCut,
		TSharedPtr<const UE::Renderer::Requests::FRequest>& OutBufferRequest)
	{
		const FIntRect ViewRect(0, 0, Dims.X, Dims.Y);
		const bool bPerspective = (Camera.ProjectionMode == ECameraProjectionMode::Perspective);

		FCanvas Canvas(
			&RenderTargetResource,
			/*HitProxyConsumer=*/nullptr,
			FGameTime::CreateUndilated(World->GetTimeSeconds(), FApp::GetDeltaTime()),
			World->Scene->GetShaderPlatform());
		Canvas.Clear(FLinearColor::Black);

		FSceneViewFamilyContext ViewFamily(
			FSceneViewFamily::ConstructionValues(&RenderTargetResource, World->Scene, FEngineShowFlags(ESFIM_Game))
			.SetTime(FGameTime::CreateUndilated(World->GetTimeSeconds(), FApp::GetDeltaTime())));

		// ViewMode also controls renderer paths such as custom-depth stencil loading; it must match the show flags.
		ViewFamily.ViewMode = Mode.ViewModeIndex;

		switch (Mode.Kind)
		{
		case EDispatchKind::ViewModeIndex:
			ApplyViewMode(Mode.ViewModeIndex, bPerspective, ViewFamily.EngineShowFlags);
			break;

		case EDispatchKind::SfgVisualize:
		{
			ViewFamily.EngineShowFlags.AsMutable<FPostProcessShowFlags>().SetPostProcessing(true);

			const int32 FlagIndex = FEngineShowFlags::FindIndexByName(Mode.ShowFlagName);
			checkf(FlagIndex >= 0, TEXT("SceneCaptureToolset: show flag '%s' passed availability but did not resolve."), Mode.ShowFlagName);
			ViewFamily.EngineShowFlags.SetSingleFlag(static_cast<uint32>(FlagIndex), true);
			break;
		}

		case EDispatchKind::VisualizeMode:
			ApplyViewMode(Mode.ViewModeIndex, bPerspective, ViewFamily.EngineShowFlags);
			ViewFamily.EngineShowFlags.AsMutable<FPostProcessShowFlags>().SetPostProcessing(true);
			break;

		case EDispatchKind::BufferVis:
			// Keep tonemapping enabled so post-tonemap channels include the film curve and grading.
			// Pre-tonemap channels are captured at their materials' blendable locations.
			ViewFamily.EngineShowFlags.AsMutable<FPostProcessShowFlags>().SetPostProcessing(true);
			ViewFamily.EngineShowFlags.AsMutable<FVisualizeShowFlags>().SetVisualizeBuffer(true);
			break;
		}

		FEngineShowFlags OnScreenDebugShowFlags = ViewFamily.EngineShowFlags;
		const bool bDrawnWithOnScreenDebug = DisableOnScreenDebugVisualizations(OnScreenDebugShowFlags);

		// Apply lighting and material overrides in addition to the view-mode flags.
		// Preserve tonemapping for post-tonemap buffer channels.
		EngineShowFlagOverride(ESFIM_Game, ViewFamily.ViewMode, ViewFamily.EngineShowFlags, /*bCanDisableTonemapper=*/false);
		if (bDrawnWithOnScreenDebug && !ViewFamily.EngineShowFlags.As<FDebugShowFlags>().OnScreenDebug)
		{
			// The override turned the mode off: the capture would be the lit scene.
			return false;
		}

		// Match the engine viewport lifecycle: extensions finalize family flags before the view is built.
		ViewFamily.EngineShowFlags.AsMutable<FPostProcessShowFlags>().SetScreenPercentage(ScreenPercentage < 1.0f);
		ViewFamily.SetScreenPercentageInterface(new FLegacyScreenPercentageDriver(ViewFamily, ScreenPercentage));
		// The view-mode compositor draws most captured modes, e.g. buffer visualizations, and only runs with OnScreenDebug; some modes
		// draw their labels with ShaderPrint. Extensions may disable both, e.g. AutomationUtils' gameplay screenshot extension through
		// DisableAdvancedFeatures, which would capture the lit scene or an incomplete mode. Restored for those modes only, as it also
		// turns on the other on-screen debug output, e.g. VisualizeTexture.
		const bool bOnScreenDebug = ViewFamily.EngineShowFlags.As<FDebugShowFlags>().OnScreenDebug;
		const bool bShaderPrint = ViewFamily.EngineShowFlags.As<FDebugShowFlags>().ShaderPrint;
		ViewFamily.ViewExtensions = GEngine->ViewExtensions->GatherActiveExtensions(FSceneViewExtensionContext(ViewFamily.Scene));
		for (const FSceneViewExtensionRef& Extension : ViewFamily.ViewExtensions)
		{
			Extension->SetupViewFamily(ViewFamily);
		}

		const FCameraMatrices Matrices = BuildCameraMatrices(Camera, ViewRect);

		FSceneViewInitOptions ViewInitOptions;
		ViewInitOptions.SetViewRectangle(ViewRect);
		ViewInitOptions.ViewFamily        = &ViewFamily;
		ViewInitOptions.SceneViewStateInterface = ViewState;
		ViewInitOptions.ViewOrigin        = Matrices.ViewOrigin;
		ViewInitOptions.ViewRotationMatrix = Matrices.ViewRotationMatrix;
		ViewInitOptions.ProjectionMatrix   = Matrices.ProjectionMatrix;
		ViewInitOptions.BackgroundColor    = FLinearColor::Black;
		// Offscreen captures must not grow the scene buffers used by subsequent viewport frames.
		ViewInitOptions.bExcludeFromSceneTextureExtents = true;

		FSceneView* NewView = new FSceneView(ViewInitOptions);
		NewView->bCameraCut = bCameraCut;
		// Keep spatial AA and upscaling consistent across warmup and single-frame captures.
		if (IsTemporalAccumulationBasedMethod(NewView->AntiAliasingMethod))
		{
			NewView->AntiAliasingMethod = AAM_SMAA;
			NewView->PrimaryScreenPercentageMethod = EPrimaryScreenPercentageMethod::SpatialUpscale;
		}
		ViewFamily.Views.Add(NewView);

		// Direct FSceneView construction does not blend world post-process volumes.
		NewView->StartFinalPostprocessSettings(Camera.Location);
		NewView->EndFinalPostprocessSettings(ViewInitOptions);

		for (const FSceneViewExtensionRef& Extension : ViewFamily.ViewExtensions)
		{
			Extension->SetupView(ViewFamily, *NewView);
		}
		if (bDrawnWithOnScreenDebug)
		{
			ViewFamily.EngineShowFlags.AsMutable<FDebugShowFlags>().SetOnScreenDebug(bOnScreenDebug);
			ViewFamily.EngineShowFlags.AsMutable<FDebugShowFlags>().SetShaderPrint(bShaderPrint);
		}

		// Extensions may alter the final show flags. Apply material overrides last, like engine viewports.
		NewView->SetOverrideParameters(ViewFamily.EngineShowFlags);

		if (!Mode.BufferTargetName.IsNone())
		{
			NewView->BufferVisualizationViewMode = Mode.BufferTargetName;

			// The compositor draws a failure message instead of a buffer whose endpoint fails, e.g. one whose material can't run.
			const FName Endpoint = UE::Renderer::BufferMaterials::Endpoints::GetEndpointName(Mode.BufferTargetName);
			if (!Endpoint.IsNone())
			{
				TSharedRef<UE::Renderer::Requests::FRequest> Request = MakeShared<UE::Renderer::Requests::FRequest>();
				Request->Endpoint = Endpoint;
				Request->Context = ViewFamily.RenderContext;
				Request->AcceptedAccess = ERenderEndpointAccess::Internal;
				Request->CreateDefaultResponsePool(1);
				ViewFamily.RenderRequests.Add(Request);
				OutBufferRequest = Request;
			}
		}

		// Subsystem visualizers require a per-view sub-mode as well as the show flag.
		if (!Mode.VisualizerModeName.IsNone())
		{
			switch (Mode.VisualizerRegistry)
			{
			case EVisualizerRegistry::Nanite:           NewView->CurrentNaniteVisualizationMode           = Mode.VisualizerModeName; break;
			case EVisualizerRegistry::VirtualShadowMap: NewView->CurrentVirtualShadowMapVisualizationMode = Mode.VisualizerModeName; break;
			case EVisualizerRegistry::Substrate:        NewView->CurrentSubstrateVisualizationMode        = Mode.VisualizerModeName; break;
			case EVisualizerRegistry::MegaLights:       NewView->CurrentMegaLightsVisualizationMode       = Mode.VisualizerModeName; break;
			case EVisualizerRegistry::None:             break;
			}
		}

		GetRendererModule().BeginRenderingViewFamily(&Canvas, &ViewFamily);
		Canvas.Flush_GameThread();
		return true;
	}

	// Debug geometry uses engine materials that are not among the world's mesh materials.
	void WarmDebugViewMaterial(EViewModeIndex ViewMode)
	{
#if WITH_EDITOR
		UMaterial* Material = nullptr;
		switch (ViewMode)
		{
		case VMI_Wireframe:
			Material = GEngine->WireframeMaterial;
			break;
		case VMI_CollisionPawn:
		case VMI_CollisionVisibility:
			Material = GEngine->ShadedLevelColorationUnlitMaterial;
			break;
		default:
			break;
		}
		if (Material)
		{
			Material->EnsureIsComplete();
		}
#endif
	}

	// Wait for buffer-visualization shaders before the first capture uses them.
	// Cooked builds must include these materials and their shader permutations.
	void WarmBufferVisualizationMaterials()
	{
#if WITH_EDITOR
		struct FBufferVisMaterialWarmer
		{
			TSet<UMaterialInterface*> Warmed;

			void ProcessValue(const FString& /*Name*/, UMaterialInterface* Material, const FText& /*DisplayName*/)
			{
				if (Material != nullptr && !Warmed.Contains(Material))
				{
					Warmed.Add(Material);
					Material->EnsureIsComplete();
				}
			}
		};

		FBufferVisMaterialWarmer Warmer;
		GetBufferVisualizationData().IterateOverAvailableMaterials(Warmer);
#endif // WITH_EDITOR
	}

	// Incomplete material shaders can omit debug-view meshes or substitute the default material.
	void WarmSceneMaterials(UWorld* World)
	{
#if WITH_EDITOR
		TSet<UMaterialInterface*> Materials;
		if (!GetUsedMaterialsInWorld(World, Materials, /*ProgressTask=*/nullptr))
		{
			return;
		}

		for (UMaterialInterface* Material : Materials)
		{
			if (Material != nullptr)
			{
				Material->EnsureIsComplete();
			}
		}
#endif // WITH_EDITOR
	}

} // namespace

void UE::SceneCaptureToolset::ValidateSfgVisualizeFlagNames()
{
	for (const FModeRow& Row : GModeTable)
	{
		if (Row.Kind != EDispatchKind::SfgVisualize)
		{
			continue;
		}

		const int32 FlagIndex = FEngineShowFlags::FindIndexByName(GetEngineKey(Row));
		ensureMsgf(FlagIndex >= 0,
			TEXT("SceneCaptureToolset: SfgVisualize flag '%s' did not resolve to a valid index. "
				 "Check the flag name against the modules that declare modular show flags."),
			GetEngineKey(Row));
	}
}

TArray<FSceneCaptureWorldInfo> USceneCaptureToolset::ListWorlds()
{
	TArray<FSceneCaptureWorldInfo> Result;
#if WITH_SCENECAPTURE_REALTIME_RECORDER
	// The Realtime Recorder owns world discovery for every capture tool when available; fall back to GEngine otherwise.
	if (const URealtimeRecorderSubsystem* const Recorder = GEngine ? GEngine->GetEngineSubsystem<URealtimeRecorderSubsystem>() : nullptr)
	{
		for (const FRealtimeRecorderWorldInfo& Listed : Recorder->ListWorlds())
		{
			if (IsExposedWorldType(Listed.WorldType))
			{
				Result.Add(MakeWorldInfo(Listed.World));
			}
		}
		return Result;
	}
#endif
	if (!GEngine)
	{
		return Result;
	}
	for (const FWorldContext& Context : GEngine->GetWorldContexts())
	{
		if (IsExposedWorldType(Context.WorldType) && Context.World())
		{
			Result.Add(MakeWorldInfo(Context.World()));
		}
	}
	return Result;
}

TArray<FSceneCaptureCameraInfo> USceneCaptureToolset::ListViews(UWorld* World)
{
	TArray<FSceneCaptureCameraInfo> Result;

	if (!IsUsableWorld(World))
	{
		RaiseCaptureError(TEXT("ListViews: the given world is not a live Editor, PIE, or Game world. Use a world from ListWorlds."));
		return Result;
	}

	for (TActorIterator<AActor> It(World); It; ++It)
	{
		AActor* Actor = *It;
		if (!Actor || Actor->IsPendingKillPending())
		{
			continue;
		}

		if (!Actor->HasActiveCameraComponent())
		{
			continue;
		}

		FMinimalViewInfo ViewInfo;
		Actor->CalcCamera(0.f, ViewInfo);

		FSceneCaptureCameraInfo& View       = Result.AddDefaulted_GetRef();
		View.World                   = World;
		View.Source                  = ESceneCaptureViewSource::ActorCamera;
		View.SourceActor             = Actor;
#if WITH_EDITOR
		// Creating a missing label broadcasts a change whose listeners find objects, which a package save forbids.
		View.Name                    = UE::IsFindObjectAllowed() ? Actor->GetActorLabel() : Actor->GetActorNameOrLabel();
#else
		View.Name                    = Actor->GetName();
#endif
		View.Camera                  = MakeCaptureView(ViewInfo);
	}

	// Player camera managers can provide views without an active camera component.
	for (TActorIterator<APlayerController> It(World); It; ++It)
	{
		APlayerController* PC = *It;
		if (!PC || !PC->PlayerCameraManager)
		{
			continue;
		}

		const FSceneCaptureCamera PlayerView = MakeCaptureView(ReadPlayerView(*PC));

		// The player view may already be listed through its camera actor.
		FSceneCaptureCameraInfo* ListedView = Result.FindByPredicate([&PlayerView](const FSceneCaptureCameraInfo& Existing)
		{
			return AreCaptureViewsEquivalent(Existing.Camera, PlayerView);
		});

		if (ListedView)
		{
			ListedView->Source = ESceneCaptureViewSource::PlayerCamera;
			continue;
		}

		FSceneCaptureCameraInfo& View       = Result.AddDefaulted_GetRef();
		View.World                   = World;
		View.Source                  = ESceneCaptureViewSource::PlayerCamera;
		View.SourceActor             = PC;
		View.Name                    = FString::Printf(TEXT("PlayerCamera(%s)"), *PC->GetName());
		View.Camera                  = PlayerView;
	}

	Result.StableSort([](const FSceneCaptureCameraInfo& Left, const FSceneCaptureCameraInfo& Right) { return Left.Source < Right.Source; });
	return Result;
}

void UE::SceneCaptureToolset::SetPlayerViewReader(FPlayerViewReader InReader)
{
	GPlayerViewReaderOverride = InReader;
}

struct USceneCaptureToolset::FPendingCapture
{
	// The target the capture was rendered into, and the view state that rendered it: both stay alive until the readback lands.
	TStrongObjectPtr<UTextureRenderTarget2D> RenderTarget;
	FSceneViewStateReference ViewState;
	// For a buffer mode, the request whose response tells whether the buffer was drawn.
	TSharedPtr<const UE::Renderer::Requests::FRequest> BufferRequest;

	// What the capture will report once the image is read back.
	FIntPoint Size = FIntPoint::ZeroValue;
	FSceneCaptureMetadata Metadata;
	TArray<FString> Warnings;
};

TValueOrError<USceneCaptureToolset::FPendingCaptureRef, FString> USceneCaptureToolset::RenderCaptureMode(
	UWorld* World,
	const FSceneCaptureCamera& Camera,
	const FString& Mode,
	const FSceneCaptureOptions& Options)
{
	// Rendering a world creates material instances and loads materials; no find guard makes that safe.
	if (!UE::IsFindObjectAllowed())
	{
		return MakeError(UE::ToolsetRegistry::MakeUnsafeReadError(TEXT("The world"), TEXT("captured")));
	}
	using namespace UE;
	const FPendingCaptureRef Pending = MakeShared<FPendingCapture, ESPMode::ThreadSafe>();

	if (Options.Width <= 0 || Options.Height <= 0)
	{
		return MakeError(FString(TEXT("Capture: Width and Height must both be greater than zero.")));
	}

	// Reject non-finite fractions before they reach the screen-percentage driver.
	if (!FMath::IsFinite(Options.ScreenPercentage) || Options.ScreenPercentage <= 0.f)
	{
		return MakeError(FString(TEXT("Capture: ScreenPercentage must be a finite value greater than zero.")));
	}

	const int32 WarmupFrames = Options.WarmupFrames.Get(0);
	if (WarmupFrames < 0 || WarmupFrames > 64)
	{
		return MakeError(FString(TEXT("Capture: WarmupFrames must be between 0 and 64.")));
	}

	const int32 MaxRes = GetMaxResolution();
	const FIntPoint Dims(
		FMath::Clamp(Options.Width,  1, MaxRes),
		FMath::Clamp(Options.Height, 1, MaxRes));

	const float ClampedSP = FMath::Clamp(Options.ScreenPercentage, ISceneViewFamilyScreenPercentage::kMinResolutionFraction, 1.f);

	const bool bPerspective = (Camera.ProjectionMode == ECameraProjectionMode::Perspective);
	const bool bCameraValid =
		(Camera.ProjectionMode == ECameraProjectionMode::Perspective || Camera.ProjectionMode == ECameraProjectionMode::Orthographic) &&
		!Camera.Location.ContainsNaN() &&
		FMath::IsFinite(Camera.Rotation.Pitch) &&
		FMath::IsFinite(Camera.Rotation.Yaw) &&
		FMath::IsFinite(Camera.Rotation.Roll) &&
		(bPerspective ? FMath::IsFinite(Camera.FOV) && Camera.FOV > 0.f && Camera.FOV < 180.f
			: FMath::IsFinite(Camera.OrthoWidth) && Camera.OrthoWidth > 0.f);

	const bool bPerspectiveClipValid = !bPerspective || !Camera.PerspectiveNearClipPlane.IsSet()
		|| (FMath::IsFinite(Camera.PerspectiveNearClipPlane.GetValue()) && Camera.PerspectiveNearClipPlane.GetValue() > 0.0f);
	const bool bOrthoClipValid = bPerspective || !Camera.OrthographicClipPlanes.IsSet()
		|| AreOrthographicClipPlanesValid(Camera.OrthographicClipPlanes.GetValue());
	if (!bCameraValid || !bPerspectiveClipValid || !bOrthoClipValid)
	{
		return MakeError(FString(TEXT("Capture: invalid camera settings. Use finite location/rotation and lens values, perspective 0 < FOV < 180, or orthographic OrthoWidth > 0. Optional perspective near clip must be positive; orthographic far clip must exceed near clip with a finite representable float span and reciprocal.")));
	}

	if (!World || !IsUsableWorld(World) || !World->Scene)
	{
		return MakeError(FString(TEXT("Capture: the given world is not a live renderable Editor, PIE, or Game world. Use a world from ListWorlds.")));
	}

	if (!FApp::CanEverRender())
	{
		return MakeError(FString(TEXT("Capture: rendering is not available in this configuration (headless/non-renderable host).")));
	}

	if (!IsSupportedBufferVisualizationTarget(Mode))
	{
		return MakeError(FString::Printf(
			TEXT("Capture: mode '%s' encodes scene units and requires floating-point output or an explicit visualization mapping, ")
			TEXT("which PNG capture does not provide. Call ListModes to enumerate supported modes."), *Mode));
	}

	const FModeRow* Row = FindModeRow(Mode);

	FResolvedMode Resolved;

	if (Row)
	{
		const FString UnavailableReason = GetModeUnavailableReason(*Row, World);
		if (!UnavailableReason.IsEmpty())
		{
			return MakeError(UnavailableReason);
		}

		Resolved.Kind               = Row->Kind;
		Resolved.ViewModeIndex      = Row->ViewModeIndex;
		Resolved.VisualizerRegistry = Row->VisualizerRegistry;

		switch (Row->Kind)
		{
		case EDispatchKind::SfgVisualize:
			Resolved.ShowFlagName = GetEngineKey(*Row);
			break;

		case EDispatchKind::BufferVis:
			Resolved.BufferTargetName = FName(GetEngineKey(*Row));
			// Buffer materials use VMI_VisualizeBuffer rather than the static row default.
			Resolved.ViewModeIndex = VMI_VisualizeBuffer;
			break;

		case EDispatchKind::VisualizeMode:
		{
			FString SubModeError;
			Resolved.VisualizerModeName = ResolveVisualizerSubMode(Row->VisualizerRegistry, Options.VisualizationSubMode, SubModeError);
			if (Resolved.VisualizerModeName.IsNone())
			{
				return MakeError(SubModeError);
			}
			break;
		}

		case EDispatchKind::ViewModeIndex:
			break;
		}
	}
	else
	{
		FBufferVisualizationData& BufVisData = GetBufferVisualizationData();

		bool bFoundBuffer = false;
		struct FBufferFinder
		{
			const FString& Target;
			bool&          bFound;
			FName&         TargetName;

			void ProcessValue(const FString& Name, UMaterialInterface*, const FText&)
			{
				if (Name.Equals(Target, ESearchCase::CaseSensitive))
				{
					bFound     = true;
					TargetName = FName(*Name);
				}
			}
		} Finder{ Mode, bFoundBuffer, Resolved.BufferTargetName };
		BufVisData.IterateOverAvailableMaterials(Finder);

		if (!bFoundBuffer)
		{
			if (AllowDebugViewmodes())
			{
				return MakeError(FString::Printf(
					TEXT("Capture: unrecognized mode '%s'. Call ListModes to enumerate valid names."),
					*Mode));
			}
			// Debug view modes being disabled empties the entire registry.
			return MakeError(FString::Printf(
				TEXT("Capture: mode '%s' needs the debug-viewmode rendering pipeline, which this configuration disables."),
				*Mode));
		}
		const FString MaterialError = GetUnavailableBufferMaterialReason(Mode, Resolved.BufferTargetName);
		if (!MaterialError.IsEmpty())
		{
			return MakeError(MaterialError);
		}
	}

	// Actors and materials can change between captures of the same world.
	WarmSceneMaterials(World);

	if (Resolved.Kind == EDispatchKind::BufferVis)
	{
		static bool bHasWarmedBufferVisMaterials = false;
		if (!bHasWarmedBufferVisMaterials)
		{
			bHasWarmedBufferVisMaterials = true;
			WarmBufferVisualizationMaterials();
		}
	}
	else
	{
		WarmDebugViewMaterial(Resolved.ViewModeIndex);
	}

	UTextureRenderTarget2D* RenderTarget = NewObject<UTextureRenderTarget2D>(
		GetTransientPackage(), NAME_None, RF_Transient);
	Pending->RenderTarget.Reset(RenderTarget);
	// The tonemapper and buffer-visualization passes encode display colour themselves.
	// Use a linear target to avoid a second hardware sRGB encode; TargetGamma supplies the engine display gamma.
	RenderTarget->TargetGamma = GEngine->GetDisplayGamma();
	RenderTarget->InitCustomFormat(Dims.X, Dims.Y, PF_B8G8R8A8, /*bForceLinearGamma=*/true);
	RenderTarget->UpdateResource();

	FTextureRenderTargetResource* Resource = RenderTarget->GameThread_GetRenderTargetResource();
	if (!Resource)
	{
		return MakeError(FString(TEXT("Capture: failed to obtain render target resource.")));
	}

	Pending->Metadata.Path = ESceneCapturePath::Offscreen;
	Pending->Metadata.World = MakeWorldInfo(World);
	Pending->Metadata.Camera = Camera;
	Pending->Metadata.ViewSource = TEXT("Explicit camera snapshot");
	Pending->Metadata.Mode = Row ? FString(Row->Name) : Resolved.BufferTargetName.ToString();
	Pending->Metadata.VisualizationSubMode = Resolved.VisualizerModeName.IsNone() ? FString() : Resolved.VisualizerModeName.ToString();
	Pending->Metadata.ScreenPercentage = ClampedSP;
	Pending->Metadata.RequestFrameNumber = static_cast<int64>(GFrameCounter);
	Pending->Metadata.WorldTimeSeconds = World->GetTimeSeconds();
	if (Dims.X != Options.Width || Dims.Y != Options.Height)
	{
		Pending->Warnings.Add(FString::Printf(TEXT("Output dimensions clamped from %dx%d to %dx%d."), Options.Width, Options.Height, Dims.X, Dims.Y));
	}
	if (ClampedSP != Options.ScreenPercentage)
	{
		Pending->Warnings.Add(FString::Printf(TEXT("ScreenPercentage clamped from %g to %g."), Options.ScreenPercentage, ClampedSP));
	}
	if (Resolved.Kind != EDispatchKind::VisualizeMode && !Options.VisualizationSubMode.IsEmpty())
	{
		Pending->Warnings.Add(TEXT("VisualizationSubMode was ignored because this mode has no registry sub-modes."));
	}
	// Exposure metering requires view state. Keep it through readback, with no history shared between calls.
	FSceneViewStateInterface* State = Pending->ViewState.GetForWorld(World);
	for (int32 FrameIndex = 0; FrameIndex <= WarmupFrames; ++FrameIndex)
	{
		if (!RenderViewFamilyOffscreen(World, Camera, Resolved, ClampedSP, *Resource, Dims, State, /*bCameraCut=*/FrameIndex == 0, Pending->BufferRequest))
		{
			return MakeError(FString::Printf(
				TEXT("Capture: mode '%s' is drawn with on-screen debug, which ShowFlag.OnScreenDebug forces off."),
				*Pending->Metadata.Mode));
		}
	}

	Pending->Size = Dims;
	return MakeValue(Pending);
}

// A game viewport framebuffer on its way back from the GPU, and how to read it.
struct USceneCaptureToolset::FGameViewportRead
{
	TFuture<FImageUtils::FReadbackResult> Future;
	bool bHDR = false;
	EDisplayOutputFormat OutputFormat = EDisplayOutputFormat::SDR_sRGB;
	TArray<FString> Warnings;
};
TValueOrError<USceneCaptureToolset::FGameViewportRead, FString> USceneCaptureToolset::BeginGameViewportRead(UWorld* World, int32 MaxResolution)
{
	FGameViewportRead Read;
	if (!World || !IsUsableWorld(World))
	{
		return MakeError(FString(TEXT("CaptureGameViewport: the given world is not a live Editor, PIE, or Game world. Use a world from ListWorlds.")));
	}
	if (MaxResolution <= 0)
	{
		return MakeError(FString(TEXT("CaptureGameViewport: MaxResolution must be greater than zero.")));
	}
	// The null renderer and null RHI return zero-filled pixels, which would read back as a black capture
	if (!FApp::CanEverRender())
	{
		return MakeError(FString(TEXT("CaptureGameViewport: rendering is not available in this configuration (headless/non-renderable host).")));
	}

	UGameViewportClient* ViewportClient = World->GetGameViewport();
	if (!ViewportClient)
	{
		return MakeError(
			TEXT("CaptureGameViewport: no Game/PIE viewport available for the given world. "
				 "Start a PIE session or run in Game mode before calling this function."));
	}

	FSceneViewport* SceneViewport = ViewportClient->GetGameViewport();
	if (!SceneViewport)
	{
		return MakeError(FString(TEXT("CaptureGameViewport: GetGameViewport returned null; the viewport is not yet initialized.")));
	}

	const FIntPoint ViewportSize = SceneViewport->GetSizeXY();
	if (ViewportSize.X <= 0 || ViewportSize.Y <= 0)
	{
		return MakeError(FString(TEXT("CaptureGameViewport: the viewport has no drawable area yet.")));
	}
	const bool bHDR = SceneViewport->GetSceneHDREnabled();
	const EDisplayOutputFormat OutputFormat = SceneViewport->GetDisplayOutputFormat();
	if (bHDR && !UE::SceneCaptureToolset::IsSupportedHDRFramebufferFormat(OutputFormat))
	{
		return MakeError(FString(TEXT("CaptureGameViewport: unsupported HDR output encoding. Use a PQ/scRGB display output or an offscreen capture.")));
	}
	Read.bHDR = bHDR;
	Read.OutputFormat = OutputFormat;
	if (bHDR)
	{
		Read.Warnings.Add(TEXT("HDR framebuffer converted to 8-bit sRGB using engine image conversion; out-of-range channels are clipped."));
	}

	const bool bSeparateRenderTarget = static_cast<const ISlateViewport*>(SceneViewport)->UseSeparateRenderTarget();
	ISlateViewportProvider* ViewportProvider = nullptr;
	if (!bSeparateRenderTarget && FSlateApplication::IsInitialized())
	{
		const TSharedPtr<SWindow> Window = SceneViewport->FindWindow();
		if (Window)
		{
			ViewportProvider = FSlateApplication::Get().GetRenderer()->GetViewportProvider(*Window);
		}
	}

	// PIE renders the scene to its own target and Slate draws UMG over it only in the window, so redraw the viewport widget with its UI.
	// Slate does that read itself, blocking: this is the one case that still does.
	if (bSeparateRenderTarget)
	{
		const TSharedPtr<SViewport> ViewportWidget = ViewportClient->GetGameViewportWidget();
		TArray<FColor> Pixels;
		TArray<FLinearColor> HDRPixels;
		// Slate empties the debug canvas (showdebug, stat text) when it draws it, so refill it with a viewport draw first, as `shot showui` does
		{
			FScopedConditionalWorldSwitcher WorldSwitcher(World);
			SceneViewport->DrawAndSubmit();
		}
		FIntVector ScreenshotSize = FIntVector::ZeroValue;
		const bool bScreenshotTaken = ViewportWidget && FSlateApplication::IsInitialized()
			&& (bHDR
				? FSlateApplication::Get().TakeHDRScreenshot(ViewportWidget.ToSharedRef(), HDRPixels, ScreenshotSize)
				: FSlateApplication::Get().TakeScreenshot(ViewportWidget.ToSharedRef(), Pixels, ScreenshotSize));
		const int64 NumPixels = static_cast<int64>(ScreenshotSize.X) * ScreenshotSize.Y;
		if (bScreenshotTaken && NumPixels > 0 && NumPixels == (bHDR ? HDRPixels.Num() : Pixels.Num()))
		{
			FImage Taken;
			if (bHDR)
			{
				Taken.Init(ScreenshotSize.X, ScreenshotSize.Y, ERawImageFormat::RGBA32F, EGammaSpace::Linear);
				FMemory::Memcpy(Taken.RawData.GetData(), HDRPixels.GetData(), HDRPixels.Num() * sizeof(FLinearColor));
			}
			else
			{
				Taken.Init(ScreenshotSize.X, ScreenshotSize.Y, ERawImageFormat::BGRA8, EGammaSpace::Linear);
				FMemory::Memcpy(Taken.RawData.GetData(), Pixels.GetData(), Pixels.Num() * sizeof(FColor));
			}
			Read.Future = MakeFulfilledPromise<FImageUtils::FReadbackResult>(MakeValue(FImageUtils::FLeasedImage{MoveTemp(Taken)})).GetFuture();
			return MakeValue(MoveTemp(Read));
		}
		Read.Warnings.Add(TEXT("The UI drawn over the viewport could not be captured; the image shows the scene only."));
	}

	// Non-buffered game viewports release their cached texture at EndRenderFrame.
	// Resolve the Slate-owned backbuffer on the render thread instead of reading that cache.
	// The viewport outlives the command: its destructor flushes the render thread.
	const auto ResolveTexture = [SceneViewport, ViewportProvider, ViewportSize]() -> FRHITexture*
	{
		FRHITexture* Texture = ViewportProvider
			? ViewportProvider->GetBackBufferResource()
			: SceneViewport->GetShaderResourceTexture().GetReference();
		if (!Texture || Texture->GetSizeX() < static_cast<uint32>(ViewportSize.X) || Texture->GetSizeY() < static_cast<uint32>(ViewportSize.Y))
		{
			return nullptr;
		}
		return Texture;
	};

	// The read is enqueued behind the frame's draws, and the game thread goes on.
	Read.Future = FImageUtils::GetTextureImageAsync(ResolveTexture, EGammaSpace::Linear, FIntRect(FIntPoint::ZeroValue, ViewportSize),
		ViewportProvider ? ERHIAccess::Present : ERHIAccess::SRVMask);
	return MakeValue(MoveTemp(Read));
}

UToolCallAsyncResultSceneCapture* USceneCaptureToolset::Capture(
	UWorld* World,
	const FSceneCaptureCamera& Camera,
	const FString& Mode,
	const FSceneCaptureOptions& Options)
{
	return CaptureInternal(World, Camera, Mode, Options, FString());
}

UToolCallAsyncResultSceneCapture* USceneCaptureToolset::CaptureInternal(
	UWorld* World,
	const FSceneCaptureCamera& Camera,
	const FString& Mode,
	const FSceneCaptureOptions& Options,
	const FString& ViewSource)
{
	UToolCallAsyncResultSceneCapture* const AsyncResult = NewObject<UToolCallAsyncResultSceneCapture>();

	TValueOrError<FPendingCaptureRef, FString> Rendered = RenderCaptureMode(World, Camera, Mode, Options);
	if (Rendered.HasError())
	{
		AsyncResult->SetError(Rendered.StealError());
		return AsyncResult;
	}
	const FPendingCaptureRef Pending = Rendered.StealValue();
	const FIntPoint Size = Pending->Size;
	FSceneCaptureMetadata Metadata = MoveTemp(Pending->Metadata);
	TArray<FString> Warnings = MoveTemp(Pending->Warnings);
	if (!ViewSource.IsEmpty())
	{
		Metadata.ViewSource = ViewSource;
	}

	// The image is read back behind the draws just enqueued, with no flush. The target and view state outlive the read.
	TFuture<FImageUtils::FReadbackResult> Read = FImageUtils::GetRenderTargetImageAsync(Pending->RenderTarget.Get());
	// Taken before the closure below moves Metadata: argument evaluation order is unspecified.
	const TWeakObjectPtr<UWorld> CaptureWorld = UE::SceneCaptureToolset::TakeWorld(Metadata);
	UE::SceneCaptureToolset::CompleteWhenRead(AsyncResult, CaptureWorld, MoveTemp(Read), Pending,
		[Size, Camera, BufferRequest = Pending->BufferRequest, Metadata = MoveTemp(Metadata), Warnings = MoveTemp(Warnings)](FImageUtils::FReadbackResult&& Image) mutable
		-> UE::SceneCaptureToolset::FCaptureOrError
	{
		if (!Image.HasValue())
		{
			return MakeError(FString::Printf(TEXT("Capture: the render target could not be read back: %s"), *Image.GetError()));
		}
		// The read-back waited for the render, which queued its response.
		if (BufferRequest)
		{
			const UE::Renderer::Requests::FResponseHandle Response = BufferRequest->DequeueResponse();
			if (!Response || UE::Renderer::Requests::IsError(Response->ResultCode))
			{
				return MakeError(FString::Printf(TEXT("Capture: buffer '%s' was not rendered: %s"),
					*Metadata.Mode, Response ? *Response->Reason.ToString() : TEXT("no response")));
			}
		}
		if (Image.GetValue().Image.SizeX != Size.X || Image.GetValue().Image.SizeY != Size.Y)
		{
			return MakeError(FString::Printf(TEXT("Capture: read back a %dx%d image for a %dx%d capture."),
				Image.GetValue().Image.SizeX, Image.GetValue().Image.SizeY, Size.X, Size.Y));
		}
		FSceneCaptureResult Result;
		if (!Result.Image.SetFromImageView(FImageView(Image.GetValue().Image), /*bForceOpaque=*/true))
		{
			return MakeError(FString(TEXT("Capture: failed to encode render target pixels as PNG.")));
		}
		Result.Width = Size.X;
		Result.Height = Size.Y;
		Result.Metadata = MoveTemp(Metadata);
		Result.Warnings = MoveTemp(Warnings);
		Result.Image.CameraPosition = Camera.Location;
		Result.Image.CameraRotation = Camera.Rotation;
		if (Camera.ProjectionMode == ECameraProjectionMode::Perspective)
		{
			Result.Image.FOVDegrees = Camera.FOV;
		}
		Result.Image.Label = Result.Metadata.VisualizationSubMode.IsEmpty()
			? Result.Metadata.Mode : Result.Metadata.Mode + TEXT("/") + Result.Metadata.VisualizationSubMode;
		return MakeValue(MoveTemp(Result));
	});
	return AsyncResult;
}

UToolCallAsyncResultSceneCapture* USceneCaptureToolset::CaptureGameViewport(UWorld* World, int32 MaxResolution)
{
	UToolCallAsyncResultSceneCapture* const AsyncResult = NewObject<UToolCallAsyncResultSceneCapture>();

	if (!World)
	{
		World = Cast<UWorld>(UE::Toolset::ResolveWorldContext());
	}

	const int64 RequestFrame = static_cast<int64>(GFrameCounter);
	const double WorldTime = World && IsUsableWorld(World) ? World->GetTimeSeconds() : 0.0;
	TValueOrError<FGameViewportRead, FString> Begun = BeginGameViewportRead(World, MaxResolution);
	if (Begun.HasError())
	{
		AsyncResult->SetError(Begun.StealError());
		return AsyncResult;
	}
	FGameViewportRead Read = Begun.StealValue();
	TArray<FString> Warnings = MoveTemp(Read.Warnings);

	FSceneCaptureResult Result;
	Result.Image.Label = TEXT("GameViewport");
	Result.Metadata.Path = ESceneCapturePath::GameViewport;
	Result.Metadata.World = MakeWorldInfo(World);
	Result.Metadata.RequestFrameNumber = RequestFrame;
	Result.Metadata.WorldTimeSeconds = WorldTime;

	const int32 MaxRes = FMath::Min(MaxResolution, GetMaxResolution());

	// Taken before the closure below moves Result: argument evaluation order is unspecified.
	const TWeakObjectPtr<UWorld> CaptureWorld = UE::SceneCaptureToolset::TakeWorld(Result.Metadata);
	UE::SceneCaptureToolset::CompleteWhenRead(AsyncResult, CaptureWorld, MoveTemp(Read.Future), nullptr,
		[Result = MoveTemp(Result), Warnings = MoveTemp(Warnings), bHDR = Read.bHDR, OutputFormat = Read.OutputFormat, MaxRes, MaxResolution]
		(FImageUtils::FReadbackResult&& Framebuffer) mutable -> UE::SceneCaptureToolset::FCaptureOrError
	{
		if (!Framebuffer.HasValue())
		{
			return MakeError(FString::Printf(TEXT("CaptureGameViewport: the viewport framebuffer could not be read back: %s"), *Framebuffer.GetError()));
		}
		const FImage& Image = Framebuffer.GetValue().Image;
		TValueOrError<TArray<FColor>, FString> Converted = UE::SceneCaptureToolset::ConvertFramebufferToSDR(Image, bHDR, OutputFormat);
		if (Converted.HasError())
		{
			return MakeError(FString::Printf(TEXT("CaptureGameViewport: failed to convert the viewport framebuffer to sRGB: %s"), *Converted.GetError()));
		}
		TArray<FColor> Pixels = Converted.StealValue();
		FIntPoint Size(Image.SizeX, Image.SizeY);
		// Framebuffer alpha is not meaningful in the captured PNG. Set before scaling, so it cannot take part in it.
		for (FColor& Pixel : Pixels)
		{
			Pixel.A = 255;
		}
		if (UE::SceneCaptureToolset::ScaleDownToFit(Pixels, Size, MaxRes) && MaxResolution > MaxRes)
		{
			// Scaling to the caller's own MaxResolution is what they asked for; only report the configured cap overriding it.
			Warnings.Add(FString::Printf(TEXT("MaxResolution clamped from %d to %d."), MaxResolution, MaxRes));
		}
		if (!Result.Image.SetFromImageView(FImageView(Pixels.GetData(), Size.X, Size.Y), /*bForceOpaque=*/true))
		{
			return MakeError(FString(TEXT("CaptureGameViewport: failed to encode viewport pixels as PNG.")));
		}
		Result.Width = Size.X;
		Result.Height = Size.Y;
		Result.Warnings = MoveTemp(Warnings);
		return MakeValue(MoveTemp(Result));
	});
	return AsyncResult;
}

TArray<FSceneCaptureMode> USceneCaptureToolset::ListModes(bool bIncludeUnavailable)
{
	TArray<FSceneCaptureMode> Result;

	for (const FModeRow& Row : GModeTable)
	{
		Result.Add(MakeModeInfo(Row));
	}

	// Do not list buffer targets already represented by static names or aliases. Capture still accepts aliases.
	TSet<FString> ClaimedByStaticRow;
	ClaimedByStaticRow.Reserve(UE_ARRAY_COUNT(GModeTable));
	for (const FModeRow& Row : GModeTable)
	{
		ClaimedByStaticRow.Add(Row.Name);
		if (Row.Kind == EDispatchKind::BufferVis)
		{
			ClaimedByStaticRow.Add(GetEngineKey(Row));
		}
	}

	FBufferVisualizationData& BufVisData = GetBufferVisualizationData();

	struct FBufferLister
	{
		TArray<FSceneCaptureMode>& Out;
		const TSet<FString>&  Claimed;

		void ProcessValue(const FString& Name, UMaterialInterface*, const FText& DisplayName)
		{
			if (Claimed.Contains(Name) || !IsSupportedBufferVisualizationTarget(Name))
			{
				return;
			}

			FSceneCaptureMode& Mode  = Out.AddDefaulted_GetRef();
			Mode.Name           = Name;
			Mode.DisplayName    = DisplayName.ToString();
			Mode.Group          = ESceneCaptureModeGroup::Buffer;
			Mode.UnavailableReason = GetUnavailableBufferMaterialReason(Name, FName(*Name));
			Mode.bAvailable = Mode.UnavailableReason.IsEmpty();
		}
	} Lister{ Result, ClaimedByStaticRow };
	BufVisData.IterateOverAvailableMaterials(Lister);

	if (!bIncludeUnavailable)
	{
		Result.RemoveAll([](const FSceneCaptureMode& Mode) { return !Mode.bAvailable; });
	}

	return Result;
}

FSceneCaptureModeDetails USceneCaptureToolset::DescribeMode(const FString& Mode)
{
	FSceneCaptureModeDetails Details;
	const FModeRow* Row = FindModeRow(Mode);
	if (Row)
	{
		Details.Mode = MakeModeInfo(*Row);
	}
	else
	{
		const TArray<FSceneCaptureMode> Modes = ListModes(true);
		const FSceneCaptureMode* Found = Modes.FindByPredicate([&Mode](const FSceneCaptureMode& Candidate)
		{
			return Candidate.Name.Equals(Mode, ESearchCase::CaseSensitive);
		});
		if (!Found)
		{
			RaiseCaptureError(FString::Printf(
				TEXT("DescribeMode: unrecognized mode '%s'. Call ListModes to enumerate valid names."), *Mode));
			return {};
		}
		Details.Mode = *Found;
	}
	PopulateModeGuidance(Row, Details);
	return Details;
}
