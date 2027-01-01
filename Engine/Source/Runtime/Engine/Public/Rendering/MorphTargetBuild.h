// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/ContainerAllocationPolicies.h"
#include "Math/UnrealMathUtility.h"
#include "Rendering/MorphTargetVertexInfoBuffers.h"
#include "RHIShaderPlatform.h"

class ITargetPlatform;
enum class ESkinVertexColorChannel : uint8;
struct FMorphTargetDelta;
struct FMorphTargetLODModel;
struct FSkelMeshRenderSection;
struct FSkelMeshSection;

#define UE_API ENGINE_API

/** What building morph target data needs from the mesh sections, the engine settings and the cook target. */
namespace UE::MorphTargetBuild
{
	/** True when morph deltas in a section with these settings must keep their tangents, because r.SkinCache.RecomputeTangents doesn't recompute all of them. */
	UE_API bool NeedsTangents(bool bRecomputeTangents, ESkinVertexColorChannel VertexMaskChannel);

	/** The vertex ranges of the sections, with how to store their morph tangents. For FMorphTargetVertexInfoBuffers::InitMorphResourcesStreaming. */
	UE_API TArray<FMorphTargetVertexRange, TInlineAllocator<16>> GetVertexRanges(TConstArrayView<FSkelMeshRenderSection> RenderSections);

#if WITH_EDITOR
	/** Fills OutModel from unfiltered morph deltas, computing affected sections and sorting by SourceIdx. Deltas may point at OutModel.Vertices. */
	UE_API void PopulateDeltas(
		FMorphTargetLODModel& OutModel,
		TConstArrayView<FMorphTargetDelta> Deltas,
		TConstArrayView<FSkelMeshSection> Sections,
		bool bCompareNormal = false,
		bool bGeneratedByReductionSetting = false,
		float PositionThreshold = UE_THRESH_POINTS_ARE_NEAR);

	/** Returns true when Platform cooks mobile shaders or configures CPU-only morph evaluation (r.MorphTarget.Mode=0 / bUseGPUMorphTargets=false). */
	UE_API bool DoesCookTargetRequireCPUMorphTangents(const ITargetPlatform& Platform);

	/** Selects the morph shader platform targeted when cooking for Platform, preferring a GPU-morph-capable format when available. */
	UE_API EShaderPlatform GetCookTargetMorphShaderPlatform(const ITargetPlatform& Platform);
#endif
}

#undef UE_API
