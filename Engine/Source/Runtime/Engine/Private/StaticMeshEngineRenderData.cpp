// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "StaticMeshEngineRenderData.h"

#include "Engine/StaticMesh.h"
#include "StaticMeshBuild/StaticMeshDerivedDataKey.h"
#include "StaticMeshResources.h"

#if WITH_EDITOR
#include "DataDrivenShaderPlatformInfo.h"
#include "Engine/StaticMeshConsoleVariables.h"
#include "Engine/StaticMeshSourceData.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "RenderMath.h"
#include "StaticMeshBuildGlobals.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshLODGroup.h"
#include "StaticMeshNaniteBuildData.h"
#include "StaticMeshNaniteData.h"
#include "StaticMeshPrivateConstants.h"
#include "StaticMeshRenderDataBuildData.h"
#endif

/*-----------------------------------------------------------------------------
	FStaticMeshLODResources
-----------------------------------------------------------------------------*/

namespace UE::StaticMesh::Private
{
#if WITH_EDITOR
static int32 GetPlatformMinLODIdx(const ITargetPlatform* TargetPlatform, const UStaticMesh* StaticMesh)
{
	check(TargetPlatform && StaticMesh);
	if (StaticMesh->IsMinLodQualityLevelEnable())
	{
		// get all supported quality level from scalability + engine ini files
		return StaticMesh->GetQualityLevelMinLOD().GetValueForPlatform(TargetPlatform);
	}
	else
	{
		return StaticMesh->GetMinLOD().GetValueForPlatform(*TargetPlatform->IniPlatformName());
	}
}
#endif

/** Class data strip flags for one LOD of the mesh, decided by the cook settings. */
uint8 GenerateLODClassStripFlags(FArchive& Ar, UStaticMesh* OwnerStaticMesh, int32 Index)
{
#if WITH_EDITOR
	const bool bWantToStripLOD = Ar.IsCooking()
		&& (CVarStripMinLodDataDuringCooking.GetValueOnAnyThread() != 0)
		&& OwnerStaticMesh
		&& GetPlatformMinLODIdx(Ar.CookingTarget(), OwnerStaticMesh) > Index;
	const bool bSupportRayTracing = OwnerStaticMesh ? OwnerStaticMesh->bSupportRayTracing : false;
	const bool bWantToStripRayTracingResources = Ar.IsCooking() && (!UStaticMesh::DoesTargetPlatformUseRayTracing(Ar.CookingTarget()) || !bSupportRayTracing);

	return FStaticMeshLODResources::GenerateClassStripFlags(bWantToStripLOD, bWantToStripRayTracingResources);
#else
	return 0;
#endif
}

#if WITH_EDITOR
static bool IsLODCookedOut(const ITargetPlatform* TargetPlatform, UStaticMesh* StaticMesh, bool bIsBelowMinLOD)
{
	check(StaticMesh);
	if (TargetPlatform && ShouldStripNaniteFallbackMesh(TargetPlatform, StaticMesh))
	{
		return true;
	}

	if (!bIsBelowMinLOD)
	{
		return false;
	}

	if (!TargetPlatform)
	{
		TargetPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	}
	check(TargetPlatform);

	return !StaticMesh->GetPartial<FStaticMeshEditorData>().GetEnableLODStreaming(TargetPlatform);
}

static bool IsLODInlined(const ITargetPlatform* TargetPlatform, UStaticMesh* StaticMesh, int32 LODIdx, bool bIsBelowMinLOD)
{
	check(StaticMesh);
	if (!TargetPlatform)
	{
		TargetPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	}
	check(TargetPlatform);

	if (!StaticMesh->GetPartial<FStaticMeshEditorData>().GetEnableLODStreaming(TargetPlatform))
	{
		return true;
	}

	if (bIsBelowMinLOD)
	{
		return false;
	}

	int32 MaxNumStreamedLODs = 0;
	const int32 NumStreamedLODsOverride = StaticMesh->GetNumStreamedLODs().GetValueForPlatform(*TargetPlatform->IniPlatformName());
	if (NumStreamedLODsOverride >= 0)
	{
		MaxNumStreamedLODs = NumStreamedLODsOverride;
	}
	else
	{
		const FStaticMeshLODGroup& LODGroupSettings = TargetPlatform->GetStaticMeshLODSettings().GetLODGroup(StaticMesh->GetLODGroup());
		MaxNumStreamedLODs = LODGroupSettings.GetDefaultMaxNumStreamedLODs();
	}

	FStaticMeshRenderData& PlatformRenderData = UStaticMesh::GetPlatformStaticMeshRenderData(StaticMesh, TargetPlatform);
	const int32 NumLODs = PlatformRenderData.LODResources.Num();
	const int32 NumStreamedLODs = FMath::Min(MaxNumStreamedLODs, NumLODs - 1);
	const int32 InlinedLODStartIdx = NumStreamedLODs;
	return LODIdx >= InlinedLODStartIdx;
}

static int32 GetNumOptionalLODsAllowed(const ITargetPlatform* TargetPlatform, UStaticMesh* StaticMesh)
{
	check(TargetPlatform && StaticMesh);
	const FStaticMeshLODGroup& LODGroupSettings = TargetPlatform->GetStaticMeshLODSettings().GetLODGroup(StaticMesh->GetLODGroup());
	return LODGroupSettings.GetDefaultMaxNumOptionalLODs();
}
#endif
} // namespace UE::StaticMesh::Private

#if WITH_EDITOR
void UE::StaticMesh::FRenderDataEngine::GetLODSerializeParams(FArchive& Ar, UStaticMesh* OwnerStaticMesh, int32 Index, FStaticMeshLODSerializeParams& Params)
{
	using namespace UE::StaticMesh::Private;

	Params.ClassDataStripFlags = GenerateLODClassStripFlags(Ar, OwnerStaticMesh, Index);

	// When saving, a stripped min LOD always means cooking below the min LOD, so this matches the strip flag.
	// When loading, the archive's cooked-out and inlined values replace the ones computed here.
	Params.bCookBelowMinLOD = Ar.IsCooking() && OwnerStaticMesh && Index < GetPlatformMinLODIdx(Ar.CookingTarget(), OwnerStaticMesh);
	const bool bIsBelowMinLOD = Params.bCookBelowMinLOD;
	Params.bStripRayTracingGeometry = Ar.IsCooking() && !UStaticMesh::DoesTargetPlatformUseRayTracing(Ar.CookingTarget());
	Params.bIsLODCookedOut = IsLODCookedOut(Ar.CookingTarget(), OwnerStaticMesh, bIsBelowMinLOD);
	Params.bInlined = Params.bIsLODCookedOut || IsLODInlined(Ar.CookingTarget(), OwnerStaticMesh, Index, bIsBelowMinLOD);

	// Only the cooked bulk data path of a streamed LOD uses these.
	if (Ar.IsCooking() && !Params.bInlined)
	{
		Params.MaxNumOptionalLODs = GetNumOptionalLODsAllowed(Ar.CookingTarget(), OwnerStaticMesh);
		Params.OptionalLODIdx = GetPlatformMinLODIdx(Ar.CookingTarget(), OwnerStaticMesh) - Index;
	}
}

bool UE::StaticMesh::FRenderDataEngine::GetCookedMobileMinLODIdx(const UStaticMesh* Owner, const ITargetPlatform* TargetPlatform, int32& OutMinMobileLODIdx)
{
	using namespace UE::StaticMesh::Private;

	if (TargetPlatform->GetPlatformInfo().PlatformGroupName != TEXT("Desktop")
		|| CVarStripMinLodDataDuringCooking.GetValueOnAnyThread() == 0
		|| CVarStaticMeshKeepMobileMinLODSettingOnDesktop.GetValueOnAnyThread() == 0)
	{
		return false;
	}

	// Serialize 0 value when per quality level properties are used
	OutMinMobileLODIdx = 0;
	if (!Owner->IsMinLodQualityLevelEnable())
	{
		OutMinMobileLODIdx = Owner->GetMinLOD().GetValueForPlatform(TEXT("Mobile")) - GetPlatformMinLODIdx(TargetPlatform, Owner);
		// Will be cast to uint8 when applying LOD bias. Also, make sure it's not < 0,
		// which can happen if the desktop min LOD is higher than the mobile setting
		OutMinMobileLODIdx = FMath::Clamp(OutMinMobileLODIdx, 0, 255);
	}
	return true;
}
#endif

/*------------------------------------------------------------------------------
	FStaticMeshRenderData
------------------------------------------------------------------------------*/

#if WITH_EDITOR
void UE::StaticMesh::FRenderDataEngine::ResetNaniteData(FStaticMeshRenderData& RenderData, FStaticMeshRenderDataBuildData& BuildData)
{
	// The build data first: destroying it waits for a pending load of the streaming pages, which writes into the
	// resources of the old NaniteData.
	BuildData.NaniteBuildData = MakeUnique<FStaticMeshNaniteBuildData>();
	RenderData.NaniteData = MakeUnique<FStaticMeshNaniteData>();
}

bool UE::StaticMesh::FRenderDataEngine::HasNaniteFallbackMesh(const FStaticMeshRenderData& RenderData, EShaderPlatform ShaderPlatform, const FStaticMeshRenderDataBuildData* BuildData)
{
	checkf(RenderData.NaniteData->HasValidNaniteData(), TEXT("Should only call HasNaniteFallbackMesh(...) if HasValidNaniteData() returns true."));

	// fallback meshes are always available in editor
	// so here we emulate the value for the requested platform
	if (AreNaniteFallbackMeshesEnabledForPlatform(ShaderPlatform))
	{
		return true;
	}

	// A render data that isn't the mesh's has no fallback setting to emulate from, so its own derived data decides.
	return BuildData ? BuildData->EmulatesNaniteFallbackMesh(RenderData.NaniteData->HasNaniteFallbackMesh()) : RenderData.NaniteData->HasNaniteFallbackMesh();
}

/**
 * Calculates the view distance that a mesh should be displayed at.
 * @param MaxDeviation - The maximum surface-deviation between the reduced geometry and the original. This value should be acquired from Simplygon
 * @returns The calculated view distance	 
 */
static float CalculateViewDistance(float MaxDeviation, float AllowedPixelError)
{
	// We want to solve for the depth in world space given the screen space distance between two pixels
	//
	// Assumptions:
	//   1. There is no scaling in the view matrix.
	//   2. The horizontal FOV is 90 degrees.
	//   3. The backbuffer is 1920x1080.
	//
	// If we project two points at (X,Y,Z) and (X',Y,Z) from view space, we get their screen
	// space positions: (X/Z, Y'/Z) and (X'/Z, Y'/Z) where Y' = Y * AspectRatio.
	//
	// The distance in screen space is then sqrt( (X'-X)^2/Z^2 + (Y'-Y')^2/Z^2 )
	// or (X'-X)/Z. This is in clip space, so PixelDist = 1280 * 0.5 * (X'-X)/Z.
	//
	// Solving for Z: ViewDist = (X'-X * 640) / PixelDist

	const float ViewDistance = (MaxDeviation * 960.0f) / FMath::Max(AllowedPixelError, UStaticMesh::MinimumAutoLODPixelError);
	return ViewDistance;
}

void UE::StaticMesh::FRenderDataEngine::ResolveSectionInfo(FStaticMeshRenderData& RenderData, UStaticMesh* Owner)
{
	int32 LODIndex = 0;
	int32 MaxLODs = RenderData.LODResources.Num();
	check(MaxLODs <= MAX_STATIC_MESH_LODS);
	FStaticMeshEditorData& EditorData = Owner->GetPartial<FStaticMeshEditorData>();
	for (; LODIndex < MaxLODs; ++LODIndex)
	{
		FStaticMeshLODResources& LOD = RenderData.LODResources[LODIndex];

		// The builder seeds generated-LOD entries in the shared SectionInfoMap only on a DDC miss, so
		// these flags otherwise depend on cook order / DDC warmth; inherit the base LOD's instead
		// (dropping any per-generated-LOD override).
		const bool bIsGeneratedLOD = LODIndex > 0 && (!EditorData.IsMeshDescriptionValid(LODIndex) || EditorData.IsReductionActive(LODIndex));

		for (int32 SectionIndex = 0; SectionIndex < LOD.Sections.Num(); ++SectionIndex)
		{
			FMeshSectionInfo Info = Owner->GetSectionInfoMap().Get(LODIndex,SectionIndex);
			FStaticMeshSection& Section = LOD.Sections[SectionIndex];
			Section.MaterialIndex = Info.MaterialIndex;

			const FMeshSectionInfo FlagInfo = bIsGeneratedLOD ? Owner->GetSectionInfoMap().Get(0, SectionIndex) : Info;
			Section.bEnableCollision = FlagInfo.bEnableCollision;
			Section.bCastShadow = FlagInfo.bCastShadow;
			Section.bVisibleInRayTracing = FlagInfo.bVisibleInRayTracing;
			Section.bAffectDistanceFieldLighting = FlagInfo.bAffectDistanceFieldLighting;
			Section.bForceOpaque = FlagInfo.bForceOpaque;
		}

		if (Owner->GetAutoComputeLODScreenSize())
		{
			using namespace UE::StaticMesh::Private;

			if (LODIndex == 0)
			{
				RenderData.ScreenSize[LODIndex].Default = Constants::LOD0ScreenSize;
			}
			else if(LOD.MaxDeviation <= 0.0f)
			{
				RenderData.ScreenSize[LODIndex].Default = FMath::Pow(Constants::AutoComputeLODPowerBase, LODIndex);
			}
			else
			{
				const float PixelError = EditorData.IsSourceModelValid(LODIndex) ? EditorData.GetSourceModel(LODIndex).ReductionSettings.PixelError : UStaticMesh::MinimumAutoLODPixelError;
				const float ViewDistance = CalculateViewDistance(LOD.MaxDeviation, PixelError);

				// Generate a projection matrix.
				// ComputeBoundsScreenSize only uses (0, 0) and (1, 1) of this matrix.
				const float HalfFOV = UE_PI * 0.25f;
				const float ScreenWidth = 1920.0f;
				const float ScreenHeight = 1080.0f;
				const FPerspectiveMatrix ProjMatrix(HalfFOV, ScreenWidth, ScreenHeight, 1.0f);

				// Note we offset ViewDistance by SphereRadius here because the MaxDeviation is known to be somewhere in the bounds of the mesh. 
				// It won't necessarily be at the origin. Before adding this factor for very high poly meshes it would calculate a very small deviation 
				// for LOD1 which translates to a very small ViewDistance and a large (larger than 1) ScreenSize. This meant you could clip the camera 
				// into the mesh but unless you were near its origin it wouldn't switch to LOD0. Adding SphereRadius to ViewDistance makes it so that 
				// the distance is to the bounds which corrects the problem.
				RenderData.ScreenSize[LODIndex].Default = ComputeBoundsScreenSize(FVector::ZeroVector, RenderData.Bounds.SphereRadius, FVector(0.0f, 0.0f, ViewDistance + RenderData.Bounds.SphereRadius), ProjMatrix);
			}

			//We must enforce screen size coherence between LOD when we autocompute the LOD screensize
			//This case can happen if we mix auto generate LOD with custom LOD
			if (LODIndex > 0 && RenderData.ScreenSize[LODIndex].Default > RenderData.ScreenSize[LODIndex - 1].Default)
			{
				RenderData.ScreenSize[LODIndex].Default = RenderData.ScreenSize[LODIndex - 1].Default / 2.0f;
			}
		}
		else if (EditorData.IsSourceModelValid(LODIndex))
		{
			RenderData.ScreenSize[LODIndex] = EditorData.GetSourceModel(LODIndex).ScreenSize;
		}
		else
		{
			// No valid source model and we're not auto-generating. Auto-generate in this case
			// because we have nothing else to go on.
			check(LODIndex > 0);
			RenderData.ScreenSize[LODIndex].Default = UStaticMesh::ComputeLODScreenSize(LODIndex, RenderData.ScreenSize[LODIndex - 1].Default);
		}
	}
	for (; LODIndex < MAX_STATIC_MESH_LODS; ++LODIndex)
	{
		RenderData.ScreenSize[LODIndex].Default = 0.0f;
	}
}
#endif // WITH_EDITOR
