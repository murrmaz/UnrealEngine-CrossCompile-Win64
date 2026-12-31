// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SceneCaptureToolset.h"
#include "ShowFlags/EditorShowFlags.h"

#if WITH_EDITOR

#include "BitmapAnnotation.h"
#include "Components/PrimitiveComponent.h"
#include "Editor/GroupActor.h"
#include "Engine/LevelBounds.h"
#include "Engine/LevelScriptActor.h"
#include "Engine/ReflectionCapture.h"
#include "EngineUtils.h"
#include "GameFramework/DefaultPhysicsVolume.h"
#include "GameFramework/Info.h"
#include "ImageCore.h"
#include "ImageUtils.h"
#include "Misc/ScopeExit.h"
#include "SceneCaptureAsync.h"
#include "SceneCaptureFramebuffer.h"

#include "CoreGlobals.h"
#include "Editor.h"
#include "Engine/World.h"
#include "Kismet/KismetSystemLibrary.h"
#include "LevelEditorViewport.h"
#include "Math/RotationMatrix.h"
#include "RHICommandList.h"
#include "Recording/EditorViewportRegistry.h"
#include "SceneCaptureRecordingTypes.h"
#include "SEditorViewport.h"
#include "SceneView.h"
#include "SceneViewExtension.h"
#include "Settings/LevelEditorViewportSettings.h"
#include "ToolsetRegistry/ObjectAccess.h"
#include "UnrealClient.h"
#include "UObject/UObjectGlobals.h"

TArray<FSceneCaptureEditorViewport> USceneCaptureToolset::ListEditorViewports()
{
	if (!GIsEditor || IsRunningCommandlet())
	{
		return {};
	}
	return UE::SceneCaptureToolset::Recording::ListEditorViewports();
}

namespace
{
TValueOrError<FSceneCaptureCameraInfo, FString> ResolveActiveEditorView(const FGuid& ViewportId)
{
	FSceneCaptureCameraInfo Result;
	if (!GIsEditor || IsRunningCommandlet())
	{
		return MakeError(FString(TEXT("no active editor level viewport is available.")));
	}
	FLevelEditorViewportClient* Client = GCurrentLevelEditingViewportClient;
	FString ViewName = TEXT("Active editor level viewport");
	if (ViewportId.IsValid())
	{
		UE::SceneCaptureToolset::Recording::FResolvedEditorViewport Resolved;
		FString ResolveError;
		if (!UE::SceneCaptureToolset::Recording::ResolveEditorViewport(ViewportId, Resolved, ResolveError))
		{
			return MakeError(MoveTemp(ResolveError));
		}
		const TSharedPtr<FEditorViewportClient> ResolvedClient = Resolved.Widget->GetViewportClient();
		if (!ResolvedClient || !ResolvedClient->IsLevelEditorClient())
		{
			return MakeError(FString::Printf(TEXT("%s is not a level viewport, and Capture renders only Editor, PIE and Game worlds. Use CaptureEditorViewport to capture it."),
				*Resolved.DisplayName));
		}
		Client = static_cast<FLevelEditorViewportClient*>(ResolvedClient.Get());
		ViewName = MoveTemp(Resolved.DisplayName);
	}
	if (!Client || !Client->Viewport
		|| !Client->GetWorld() || !Client->GetWorld()->Scene)
	{
		return MakeError(FString(TEXT("no active editor level viewport is available.")));
	}
	const FIntPoint Size = Client->Viewport->GetSizeXY();
	if (Size.X <= 0 || Size.Y <= 0)
	{
		return MakeError(FString(TEXT("the active viewport has zero size.")));
	}

	// The view mode and scene view of a viewport locked to an nDisplay actor resolve its external cine camera, which finds objects.
	if (!UE::IsFindObjectAllowed())
	{
		return MakeError(UE::ToolsetRegistry::MakeUnsafeReadError(ViewName, TEXT("read")) + TEXT("."));
	}

	// CalcSceneView accounts for actor locks, aspect constraints, view modifiers and axis-aligned ortho views.
	FSceneViewFamilyContext ViewFamily(FSceneViewFamily::ConstructionValues(
		Client->Viewport, Client->GetWorld()->Scene, Client->EngineShowFlags));
	ViewFamily.ViewMode = Client->GetViewMode();
	const FSceneView* View = Client->CalcSceneView(&ViewFamily);
	if (!View)
	{
		return MakeError(FString(TEXT("failed to resolve the viewport projection.")));
	}
	const FMatrix& Projection = View->ProjectionMatrixUnadjustedForRHI;
	const int32 OffsetRow = View->IsPerspectiveProjection() ? 2 : 3;
	if (!FMath::IsFinite(Projection.M[0][0]) || !FMath::IsFinite(Projection.M[1][1])
		|| Projection.M[0][0] <= 0.0 || Projection.M[1][1] <= 0.0
		|| !FMath::IsNearlyZero(Projection.M[OffsetRow][0]) || !FMath::IsNearlyZero(Projection.M[OffsetRow][1]))
	{
		return MakeError(FString(TEXT("asymmetric or degenerate viewport projections cannot be represented by FSceneCaptureCamera.")));
	}

	Result.World = Client->GetWorld();
	Result.Name = ViewName;
	Result.Source = ESceneCaptureViewSource::EditorViewport;
	Result.SourceDimensions = View->UnscaledViewRect.Size();
	Result.Camera.Location = View->ViewMatrices.GetViewOrigin();
	const FMatrix& ViewToWorld = View->ViewMatrices.GetViewToWorld();
	Result.Camera.Rotation = FRotationMatrix::MakeFromXZ(
		ViewToWorld.TransformVector(FVector::ZAxisVector),
		ViewToWorld.TransformVector(FVector::YAxisVector)).Rotator();
	if (View->IsPerspectiveProjection())
	{
		Result.Camera.ProjectionMode = ECameraProjectionMode::Perspective;
		Result.Camera.FOV = static_cast<float>(FMath::RadiansToDegrees(2.0 * FMath::Atan(1.0 / Projection.M[0][0])));
		Result.Camera.PerspectiveNearClipPlane = FSceneViewProjectionData::GetNearPlaneFromProjectionMatrix(Projection);
	}
	else
	{
		if (!FMath::IsFinite(Projection.M[2][2]) || Projection.M[2][2] >= 0.0)
		{
			return MakeError(FString(TEXT("the orthographic viewport has invalid clipping planes.")));
		}
		Result.Camera.ProjectionMode = ECameraProjectionMode::Orthographic;
		Result.Camera.OrthoWidth = static_cast<float>(2.0 / Projection.M[0][0]);
		const double NearPlane = FSceneViewProjectionData::GetNearPlaneFromProjectionMatrix(Projection);
		Result.Camera.OrthographicClipPlanes = FVector2D(NearPlane, NearPlane - 1.0 / Projection.M[2][2]);
	}
	return MakeValue(MoveTemp(Result));
}
}

FSceneCaptureCameraInfo USceneCaptureToolset::GetActiveEditorView(const FGuid& ViewportId)
{
	TValueOrError<FSceneCaptureCameraInfo, FString> View = ResolveActiveEditorView(ViewportId);
	if (View.HasError())
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("GetActiveEditorView: %s"), *View.GetError()));
		return {};
	}
	return View.StealValue();
}

UToolCallAsyncResultSceneCapture* USceneCaptureToolset::CaptureActiveEditorView(const FString& Mode, const FSceneCaptureOptions& Options)
{
	const TValueOrError<FSceneCaptureCameraInfo, FString> View = ResolveActiveEditorView(FGuid());
	if (View.HasError())
	{
		UToolCallAsyncResultSceneCapture* const AsyncResult = NewObject<UToolCallAsyncResultSceneCapture>();
		AsyncResult->SetError(FString::Printf(TEXT("CaptureActiveEditorView: %s Use ListEditorViewports and CaptureEditorViewport to capture a specific viewport."), *View.GetError()));
		return AsyncResult;
	}
	return CaptureInternal(View.GetValue().World, View.GetValue().Camera, Mode, Options, View.GetValue().Name);
}

namespace
{
	using namespace UE::ToolsetRegistry::BitmapAnnotation;

	struct FRenderedViewportView
	{
		FMatrix WorldToClip;
		FMatrix ViewToWorld;
		FMatrix Projection;
		FVector Origin;
		FIntRect ViewRect;
		bool bPerspective;
	};

	class FViewportViewObserver final : public FSceneViewExtensionBase
	{
	public:
		FViewportViewObserver(const FAutoRegister& AutoRegister, FViewport* InViewport)
			: FSceneViewExtensionBase(AutoRegister), TargetViewport(InViewport)
		{
		}

		virtual void PostCaptureViewFamily(FSceneViewFamily& Family) override
		{
			if (bArmed && Family.RenderTarget == TargetViewport && !Family.EngineShowFlags.As<FEditorShowFlags>().HitProxies && Family.Views.Num() == 1)
			{
				// All game-thread view modifiers have run. Own the values because the renderer
				// can keep this extension alive after the caller and original view family return.
				const FSceneView& View = *Family.Views[0];
				CapturedView = FRenderedViewportView{
					View.ViewMatrices.GetWorldToClip(), View.ViewMatrices.GetViewToWorld(),
					View.ProjectionMatrixUnadjustedForRHI, View.ViewMatrices.GetViewOrigin(),
					View.UnscaledViewRect, View.IsPerspectiveProjection() };
			}
		}

		bool bArmed = true;
		TOptional<FRenderedViewportView> CapturedView;

	protected:
		virtual bool IsActiveThisFrame_Internal(const FSceneViewExtensionContext& Context) const override
		{
			return bArmed && Context.Viewport == TargetViewport;
		}

	private:
		FViewport* TargetViewport;
	};
	/**
	 * Returns true for actors that exist in most levels but aren't meaningful to label
	 * for a vision agent: world settings, nav data, game mode, game session, light /
	 * physics / volume markers, etc.
	 *
	 * The strategy is layered so renames of individual engine classes don't silently
	 * fall through:
	 *   1. AInfo subclasses are conceptually "info" / management actors (WorldSettings,
	 *      GameMode, GameState, PlayerState, GameSession, GameNetworkManager,
	 *      NavigationSystemBase, etc.) — Epic groups these explicitly.
	 *   2. Actors with no UPrimitiveComponent have nothing to look at — pure logic /
	 *      data actors (LevelScriptActor, AtmosphericFog, etc.).
	 *   3. A small explicit allow-list catches stragglers that have primitives but
	 *      are still uninteresting to the agent (level bounds, default physics volume,
	 *      reflection captures, group actors).
	 */
	bool IsManagementActor(AActor* Actor)
	{
		if (!Actor)
		{
			return true;
		}

		if (Actor->IsA<AInfo>())
		{
			return true;
		}

		TArray<UPrimitiveComponent*> Primitives;
		Actor->GetComponents<UPrimitiveComponent>(Primitives);
		if (Primitives.IsEmpty())
		{
			return true;
		}

		static const UClass* const ManagementClasses[] = {
			ALevelBounds::StaticClass(),
			ADefaultPhysicsVolume::StaticClass(),
			AReflectionCapture::StaticClass(),
			AGroupActor::StaticClass(),
			ALevelScriptActor::StaticClass(), // Designer could attach a primitive; never user-meaningful regardless.
		};
		for (const UClass* ManagementClass : ManagementClasses)
		{
			if (Actor->IsA(ManagementClass))
			{
				return true;
			}
		}
		return false;
	}

	// A viewport capture on its way back from the GPU: everything the worker needs to finish it, with no UObject or viewport state.
	struct FEditorViewportCapture
	{
		// Everything but the image.
		FSceneCaptureResult Result;
		TFuture<FImageUtils::FReadbackResult> Read;
		bool bHDR = false;
		EDisplayOutputFormat OutputFormat = EDisplayOutputFormat::SDR_sRGB;

		// Draws the annotations onto the pixels on the worker, from what the game thread computed. Unset for a plain capture.
		TUniqueFunction<void(UE::ToolsetRegistry::BitmapAnnotation::FBitmapCanvas&)> DrawOverlay;
	};

	// Redraws the viewport and starts reading its framebuffer back, with everything the capture needs from the game thread, or says why it cannot.
	TValueOrError<FEditorViewportCapture, FString> BeginEditorViewportCapture(
		TOptional<FTransform> CaptureTransform,
		TOptional<FViewportAnnotationConfig> Annotations,
		bool bShowUI,
		const FGuid& ViewportId)
{
	using namespace UE::ToolsetRegistry::BitmapAnnotation;

	if (CaptureTransform.IsSet() && !CaptureTransform->IsValid())
	{
		return MakeError(FString(TEXT("CaptureEditorViewport: CaptureTransform must be finite with a normalized rotation.")));
	}

	// Redrawing the viewport finds its debug canvas and can create material instances.
	if (!UE::IsFindObjectAllowed())
	{
		return MakeError(UE::ToolsetRegistry::MakeUnsafeReadError(TEXT("The editor viewport"), TEXT("captured")));
	}

	FEditorViewportCapture Capture;
	FSceneCaptureResult& Out = Capture.Result;

	// --- 1. Find the viewport and capture its framebuffer -----------------------------------
	// Capture it as presented, including its camera locks and post-processing.
	if (!GIsEditor || IsRunningCommandlet())
	{
		return MakeError(FString(TEXT("CaptureEditorViewport: no editor viewport is available.")));
	}
	UE::SceneCaptureToolset::Recording::FResolvedEditorViewport Resolved;
	FString ResolveError;
	if (!UE::SceneCaptureToolset::Recording::ResolveEditorViewport(ViewportId, Resolved, ResolveError))
	{
		return MakeError(FString::Printf(TEXT("CaptureEditorViewport: %s"), *ResolveError));
	}
	if (!Resolved.bIsShown)
	{
		return MakeError(FString::Printf(TEXT("CaptureEditorViewport: the viewport %s is in a background tab or a hidden or minimized window. Ask the user to bring it to the front; ListEditorViewports reports bIsVisible."),
			*Resolved.DisplayName));
	}
	const TSharedPtr<FEditorViewportClient> ViewportClientPtr = Resolved.Widget->GetViewportClient();
	FEditorViewportClient* ViewportClient = ViewportClientPtr.Get();
	if (!ViewportClient || !ViewportClient->Viewport || !ViewportClient->GetScene())
	{
		return MakeError(FString::Printf(TEXT("CaptureEditorViewport: the viewport %s has no scene to capture."), *Resolved.DisplayName));
	}

	FViewport* Viewport = ViewportClient->Viewport;
	const FIntPoint Size = Viewport->GetSizeXY();
	if (Size.X <= 0 || Size.Y <= 0)
	{
		return MakeError(FString(TEXT("Viewport has zero size.")));
	}

	// Save the viewport state we may modify (camera pose + UI show flags). We use the
	// low-level SetViewLocation / SetViewRotation rather than SetViewLocationForOrbiting so
	// the orbit pivot isn't disturbed — restore is then a clean round-trip. ON_SCOPE_EXIT
	// guarantees restoration on every return path, including failures.
	const FVector SavedLocation = ViewportClient->GetViewLocation();
	const FRotator SavedRotation = ViewportClient->GetViewRotation();
	const bool bSavedModeWidgets = ViewportClient->EngineShowFlags.As<FEditorShowFlags>().ModeWidgets != 0;
	const bool bSavedSelectionOutline = ViewportClient->EngineShowFlags.As<FEditorShowFlags>().SelectionOutline != 0;
	const bool bSavedSelection = ViewportClient->EngineShowFlags.As<FEditorShowFlags>().Selection != 0;

	// Drawing with LOD view locking propagates this camera to other level viewports.
	// Preserve those cameras as well, without changing the LOD settings used to render.
	struct FLinkedCameraState
	{
		FLevelEditorViewportClient* Client;
		FVector Location;
		FRotator Rotation;
		float OrthoZoom;
	};
	TArray<FLinkedCameraState> LinkedCameras;
	if (ViewportClient->IsLevelEditorClient() && GetDefault<ULevelEditorViewportSettings>()->bUseLODViewLocking)
	{
		for (FLevelEditorViewportClient* LinkedClient : GEditor->GetLevelViewportClients())
		{
			if (LinkedClient && LinkedClient != ViewportClient && LinkedClient->Viewport
				&& LinkedClient->GetScene() == ViewportClient->GetScene()
				&& LinkedClient->GetViewportType() == ViewportClient->GetViewportType())
			{
				LinkedCameras.Add({ LinkedClient, LinkedClient->GetViewLocation(), LinkedClient->GetViewRotation(), LinkedClient->GetOrthoZoom() });
			}
		}
	}

	const bool bModifyTransform = CaptureTransform.IsSet();
	const bool bModifyShowFlags = !bShowUI;

	if (bModifyTransform)
	{
		ViewportClient->SetViewLocation(CaptureTransform->GetLocation());
		ViewportClient->SetViewRotation(CaptureTransform->Rotator());
	}
	if (bModifyShowFlags)
	{
		ViewportClient->EngineShowFlags.AsMutable<FEditorShowFlags>().SetModeWidgets(false);
		ViewportClient->EngineShowFlags.AsMutable<FEditorShowFlags>().SetSelectionOutline(false);
		ViewportClient->EngineShowFlags.AsMutable<FEditorShowFlags>().SetSelection(false);
	}

	ON_SCOPE_EXIT
	{
		TArray<FLevelEditorViewportClient*> LinkedToInvalidate;
		for (const FLinkedCameraState& State : LinkedCameras)
		{
			const bool bCameraChanged = State.Client->GetViewLocation() != State.Location
				|| State.Client->GetViewRotation() != State.Rotation
				|| State.Client->GetOrthoZoom() != State.OrthoZoom;
			State.Client->SetViewLocation(State.Location);
			State.Client->SetViewRotation(State.Rotation);
			State.Client->SetOrthoZoom(State.OrthoZoom);
			if (bCameraChanged)
			{
				LinkedToInvalidate.Add(State.Client);
			}
		}
		if (bModifyTransform)
		{
			ViewportClient->SetViewLocation(SavedLocation);
			ViewportClient->SetViewRotation(SavedRotation);
		}
		if (bModifyShowFlags)
		{
			ViewportClient->EngineShowFlags.AsMutable<FEditorShowFlags>().SetModeWidgets(bSavedModeWidgets);
			ViewportClient->EngineShowFlags.AsMutable<FEditorShowFlags>().SetSelectionOutline(bSavedSelectionOutline);
			ViewportClient->EngineShowFlags.AsMutable<FEditorShowFlags>().SetSelection(bSavedSelection);
		}
		if (bModifyTransform || bModifyShowFlags)
		{
			ViewportClient->Invalidate();
		}
		for (FLevelEditorViewportClient* LinkedClient : LinkedToInvalidate)
		{
			LinkedClient->Invalidate();
		}
	};

	// GetViewportScreenShot reads the *current* framebuffer. Redraw unconditionally
	// to pick up all recent edits.
	const auto ViewObserver = FSceneViewExtensions::NewExtension<FViewportViewObserver>(Viewport);
	Viewport->DrawAndSubmit();
	ViewObserver->bArmed = false;
	if (!ViewObserver->CapturedView.IsSet())
	{
		return MakeError(FString(TEXT("CaptureEditorViewport: the redraw did not produce a single camera view.")));
	}
	const FRenderedViewportView& CaptureView = ViewObserver->CapturedView.GetValue();

	Capture.bHDR = Viewport->GetSceneHDREnabled();
	if (Capture.bHDR)
	{
		Capture.OutputFormat = Viewport->GetDisplayOutputFormat();
		if (!UE::SceneCaptureToolset::IsSupportedHDRFramebufferFormat(Capture.OutputFormat))
		{
			return MakeError(FString(TEXT("CaptureEditorViewport: unsupported HDR output encoding.")));
		}
		Out.Warnings.Add(TEXT("HDR framebuffer converted to 8-bit sRGB; out-of-range channels are clipped."));
	}

	// The framebuffer is read back behind the draw just enqueued, with no flush: the game thread goes on, and a worker finishes the image.
	// This resolves the texture as FRenderTarget::ReadPixels does, at the same point in the render commands.
	Capture.Read = FImageUtils::GetTextureImageAsync([Viewport]() -> FRHITexture* { return Viewport->GetShaderResourceTexture().GetReference(); }, EGammaSpace::Linear);

	FSceneCaptureCamera RenderedCamera;
	RenderedCamera.Location = CaptureView.Origin;
	RenderedCamera.Rotation = FRotationMatrix::MakeFromXZ(
		CaptureView.ViewToWorld.TransformVector(FVector::ZAxisVector),
		CaptureView.ViewToWorld.TransformVector(FVector::YAxisVector)).Rotator();
	const FMatrix& Projection = CaptureView.Projection;
	const double HorizontalScale = Projection.M[0][0];
	if (!FMath::IsFinite(HorizontalScale) || HorizontalScale <= 0.0
		|| (!CaptureView.bPerspective && (!FMath::IsFinite(Projection.M[2][2]) || Projection.M[2][2] >= 0.0)))
	{
		return MakeError(FString(TEXT("CaptureEditorViewport: invalid rendered camera projection.")));
	}
	if (CaptureView.bPerspective)
	{
		RenderedCamera.ProjectionMode = ECameraProjectionMode::Perspective;
		RenderedCamera.FOV = static_cast<float>(FMath::RadiansToDegrees(2.0 * FMath::Atan(1.0 / HorizontalScale)));
		RenderedCamera.PerspectiveNearClipPlane = FSceneViewProjectionData::GetNearPlaneFromProjectionMatrix(Projection);
	}
	else
	{
		RenderedCamera.ProjectionMode = ECameraProjectionMode::Orthographic;
		RenderedCamera.FOV = 0.0f;
		RenderedCamera.OrthoWidth = static_cast<float>(2.0 / HorizontalScale);
		const double NearPlane = FSceneViewProjectionData::GetNearPlaneFromProjectionMatrix(Projection);
		RenderedCamera.OrthographicClipPlanes = FVector2D(NearPlane, NearPlane - 1.0 / Projection.M[2][2]);
	}
	Out.Width = Size.X;
	Out.Height = Size.Y;
	Out.Metadata.Path = ESceneCapturePath::EditorViewport;
	const int32 OffsetRow = CaptureView.bPerspective ? 2 : 3;
	const bool bCameraRepresentable = FMath::IsNearlyZero(Projection.M[OffsetRow][0])
		&& FMath::IsNearlyZero(Projection.M[OffsetRow][1]);
	if (bCameraRepresentable)
	{
		Out.Metadata.Camera = RenderedCamera;
	}
	else
	{
		Out.Warnings.Add(TEXT("Camera metadata and image FOV omitted: asymmetric viewport projection cannot be represented by FSceneCaptureCamera."));
	}
	Out.Metadata.ViewSource = Resolved.DisplayName;
	Out.Metadata.SourceDimensions = Size;
	Out.Metadata.ViewRectMin = CaptureView.ViewRect.Min;
	Out.Metadata.ViewRectMax = CaptureView.ViewRect.Max;
	Out.Metadata.RequestFrameNumber = GFrameCounter;
	if (UWorld* World = ViewportClient->GetWorld())
	{
		// An asset editor's preview world is not one Capture accepts, so bCanCapture follows ListWorlds.
		Out.Metadata.World.World = World;
		Out.Metadata.World.WorldType = World->WorldType;
		Out.Metadata.World.MapPath = World->GetPackage()->GetName();
		for (const FSceneCaptureWorldInfo& Info : USceneCaptureToolset::ListWorlds())
		{
			if (Info.World == World)
			{
				Out.Metadata.World = Info;
				break;
			}
		}
		Out.Metadata.WorldTimeSeconds = World->GetTimeSeconds();
	}
	Out.Image.CameraPosition = RenderedCamera.Location;
	Out.Image.CameraRotation = RenderedCamera.Rotation;
	if (CaptureView.bPerspective && bCameraRepresentable)
	{
		Out.Image.FOVDegrees = RenderedCamera.FOV;
	}
	Out.Image.Label = Resolved.DisplayName;

	// Plain capture: no annotation overlay; the worker encodes the framebuffer as it is.
	if (!Annotations.IsSet())
	{
		return MakeValue(MoveTemp(Capture));
	}

	const FViewportAnnotationConfig& Config = Annotations.GetValue();
	Out.Annotations.Emplace();
	Out.Annotations->Grid.SpacingCm = Config.GridSpacing;
	Out.Annotations->Grid.ExtentCm = Config.GridExtent;
	Out.Annotations->Grid.Height = Config.GridHeight;

	const FMatrix ViewProj = CaptureView.WorldToClip;
	const FVector CamLoc = RenderedCamera.Location;
	TArray<FActorLabelCandidate> Candidates;

	// --- 4. Collect labeled actors and lay out their text ----------------------------------
	// MaxLabelDistance <= 0 disables actor labels entirely.
	if (Config.MaxLabelDistance > 0.f)
	{
		UWorld* World = ViewportClient->GetWorld();
		if (World)
		{
			// Collect candidates from the actor iterator. FActorEntry is intentionally a
			// superset of BitmapAnnotation::FActorLabelCandidate: the renderer only needs
			// what's drawn (text + screen pos + scale), while we also need Name/Class/
			// WorldPos/Distance to populate the public FViewportLabel output. Keeping
			// the rendering struct minimal lets it stay decoupled from FViewportLabel.
			struct FActorEntry
			{
				FString Name;
				FString DisplayLabel;
				UClass* Class = nullptr;
				FVector WorldPos = FVector::ZeroVector;
				int32 ScreenX = 0;
				int32 ScreenY = 0;
				float Distance = 0.f;
				int32 TextScale = 1;
			};
			TArray<FActorEntry> Entries;

			for (TActorIterator<AActor> It(World); It; ++It)
			{
				AActor* Actor = *It;
				if (!Actor || Actor->IsPendingKillPending() || Actor->IsHiddenEd())
				{
					continue;
				}
				if (Actor->HasAnyFlags(RF_Transient))
				{
					continue;
				}

				UClass* ActorClass = Actor->GetClass();

				if (Config.ClassFilter && !ActorClass->IsChildOf(Config.ClassFilter))
				{
					continue;
				}

				if (IsManagementActor(Actor))
				{
					continue;
				}

				const FVector ActorLocation = Actor->GetActorLocation();
				const float Distance = FVector::Dist(CamLoc, ActorLocation);
				if (Distance > Config.MaxLabelDistance)
				{
					continue;
				}

				int32 ScreenX, ScreenY;
				if (!ProjectWorldToScreen(ActorLocation, ViewProj, Size, ScreenX, ScreenY))
				{
					continue;
				}
				// Allow a small off-screen margin so partially-off labels can still anchor.
				if (ScreenX < -100 || ScreenX >= Size.X + 100 || ScreenY < -50 || ScreenY >= Size.Y + 50)
				{
					continue;
				}

				// Preserve the canonical (level-unique) name as identity; the drawn label
				// uses the friendlier GetActorLabel if available, but that isn't unique so
				// we don't rely on it for reference.
				const FString ActorName = Actor->GetName();
				FString DisplayLabel = Actor->GetActorLabel();
				if (DisplayLabel.IsEmpty())
				{
					DisplayLabel = ActorName;
				}
				if (DisplayLabel.Len() > 30)
				{
					DisplayLabel = DisplayLabel.Left(27) + TEXT("...");
				}

				const FString PosStr = FString::Printf(TEXT(" @(%d,%d,%d)"),
					FMath::RoundToInt32(ActorLocation.X / 100.0),
					FMath::RoundToInt32(ActorLocation.Y / 100.0),
					FMath::RoundToInt32(ActorLocation.Z / 100.0));

				FActorEntry Entry;
				Entry.Name         = ActorName;
				Entry.DisplayLabel = DisplayLabel + PosStr;
				Entry.Class        = ActorClass;
				Entry.WorldPos     = ActorLocation;
				Entry.ScreenX      = ScreenX;
				Entry.ScreenY      = ScreenY;
				Entry.Distance     = Distance;
				Entry.TextScale    = (Distance < 2000.f) ? 2 : 1;
				Entries.Add(MoveTemp(Entry));
			}

			// Nearest actors get first dibs on label placement.
			Entries.Sort([](const FActorEntry& A, const FActorEntry& B)
			{
				return A.Distance < B.Distance;
			});

			// Cap labels to keep the image readable.
			if (Config.MaxLabels > 0 && Entries.Num() > Config.MaxLabels)
			{
				Entries.SetNum(Config.MaxLabels);
			}

			// Build candidate list for the rendering pass and emit public output entries.
			Candidates.Reserve(Entries.Num());
			Out.Annotations->LabeledActors.Reserve(Entries.Num());

			for (const FActorEntry& Entry : Entries)
			{
				FActorLabelCandidate Cand;
				Cand.DisplayLabel = Entry.DisplayLabel;
				Cand.ScreenX      = Entry.ScreenX;
				Cand.ScreenY      = Entry.ScreenY;
				Cand.TextScale    = Entry.TextScale;
				Candidates.Add(MoveTemp(Cand));

				FViewportLabel OutLabel;
				OutLabel.Name           = Entry.Name;
				OutLabel.Label          = Entry.DisplayLabel;
				OutLabel.Class          = Entry.Class;
				OutLabel.ScreenPosition = FIntPoint(Entry.ScreenX, Entry.ScreenY);
				OutLabel.WorldLocation  = Entry.WorldPos;
				OutLabel.DistanceCm     = Entry.Distance;
				Out.Annotations->LabeledActors.Add(MoveTemp(OutLabel));
			}

		}
	}

	Capture.DrawOverlay = [Config = Config, ViewProj, CamLoc, CamDir = RenderedCamera.Rotation.Vector(), Candidates = MoveTemp(Candidates)]
		(UE::ToolsetRegistry::BitmapAnnotation::FBitmapCanvas& Canvas)
	{
		// GridSpacing <= 0 disables the grid entirely.
		if (Config.GridSpacing > 0.f)
		{
			DrawWorldGrid(Canvas, ViewProj, CamLoc, CamDir, Config.GridSpacing, Config.GridExtent, Config.GridHeight, Config.MaxLabelDistance);
		}
		DrawActorLabels(Canvas, Candidates);
	};
	return MakeValue(MoveTemp(Capture));
}

}

UToolCallAsyncResultSceneCapture* USceneCaptureToolset::CaptureEditorViewport(
	TOptional<FTransform> CaptureTransform,
	TOptional<FViewportAnnotationConfig> Annotations,
	bool bShowUI,
	const FGuid& ViewportId)
{
	UToolCallAsyncResultSceneCapture* const AsyncResult = NewObject<UToolCallAsyncResultSceneCapture>();

	TValueOrError<FEditorViewportCapture, FString> Begun = BeginEditorViewportCapture(CaptureTransform, Annotations, bShowUI, ViewportId);
	if (Begun.HasError())
	{
		AsyncResult->SetError(Begun.StealError());
		return AsyncResult;
	}
	FEditorViewportCapture Capture = Begun.StealValue();

	TFuture<FImageUtils::FReadbackResult> Read = MoveTemp(Capture.Read);
	// Taken before the closure below moves Capture: argument evaluation order is unspecified.
	const TWeakObjectPtr<UWorld> CaptureWorld = UE::SceneCaptureToolset::TakeWorld(Capture.Result.Metadata);
	UE::SceneCaptureToolset::CompleteWhenRead(AsyncResult, CaptureWorld, MoveTemp(Read), nullptr,
		[Capture = MoveTemp(Capture)](FImageUtils::FReadbackResult&& Framebuffer) mutable -> UE::SceneCaptureToolset::FCaptureOrError
	{
		const FIntPoint Size(Capture.Result.Width, Capture.Result.Height);
		if (!Framebuffer.HasValue())
		{
			return MakeError(FString::Printf(TEXT("CaptureEditorViewport: the viewport framebuffer could not be read back: %s"), *Framebuffer.GetError()));
		}
		if (FIntPoint(Framebuffer.GetValue().Image.SizeX, Framebuffer.GetValue().Image.SizeY) != Size)
		{
			return MakeError(FString::Printf(TEXT("CaptureEditorViewport: read back a %dx%d image for a %dx%d viewport."),
				Framebuffer.GetValue().Image.SizeX, Framebuffer.GetValue().Image.SizeY, Size.X, Size.Y));
		}
		TValueOrError<TArray<FColor>, FString> Converted = UE::SceneCaptureToolset::ConvertFramebufferToSDR(Framebuffer.GetValue().Image, Capture.bHDR, Capture.OutputFormat);
		if (Converted.HasError())
		{
			return MakeError(FString::Printf(TEXT("CaptureEditorViewport: failed to convert the viewport framebuffer to sRGB: %s"), *Converted.GetError()));
		}
		TArray<FColor> Bitmap = Converted.StealValue();
		if (Capture.DrawOverlay)
		{
			UE::ToolsetRegistry::BitmapAnnotation::FBitmapCanvas Canvas(Bitmap, Size);
			Capture.DrawOverlay(Canvas);
		}
		// The framebuffer's alpha varies; force opaque so the PNG is a normal RGB image rather than something with transparent holes.
		if (!Capture.Result.Image.SetFromImageView(FImageView(Bitmap.GetData(), Size.X, Size.Y), /*bForceOpaque=*/true))
		{
			return MakeError(FString(TEXT("CaptureEditorViewport: failed to encode the viewport screenshot.")));
		}
		return MakeValue(MoveTemp(Capture.Result));
	});
	return AsyncResult;
}


#endif // WITH_EDITOR
