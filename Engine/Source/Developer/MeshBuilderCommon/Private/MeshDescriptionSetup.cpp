// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MeshDescriptionSetup.h"

#include "Engine/EngineTypes.h"
#include "Engine/StaticMesh.h"
#include "MeshDescription.h"
#include "OverlappingCorners.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RenderAssetsLogs.h"
#include "RenderUtils.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshOperations.h"
#include "Tasks/Task.h"
#include "UObject/Object.h"

void UE::MeshBuilderCommon::SetupRenderMeshDescription(FMeshBuildSettings& BuildSettings, UObject* Owner, FMeshDescription& RenderMeshDescription, bool bForNanite, bool bNeedTangents, FOverlappingCorners& OutOverlappingCorners)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UE::MeshBuilderCommon::SetupRenderMeshDescription);

	UStaticMesh* StaticMesh = Cast<UStaticMesh>(Owner);
	check(StaticMesh);

	float ComparisonThreshold = (BuildSettings.bRemoveDegenerates && !bForNanite) ? THRESH_POINTS_ARE_SAME : 0.0f;

	// Compact the mesh description prior to performing operations
	if (RenderMeshDescription.NeedsCompact())
	{
		FElementIDRemappings Remappings;
		RenderMeshDescription.Compact(Remappings);
	}

	//Make sure we do not have nan or infinite float in the mesh description data
	FStaticMeshOperations::ValidateAndFixData(RenderMeshDescription, Owner->GetName());

	//This function make sure the Polygon Normals Tangents Binormals are computed and also remove degenerated triangle from the render mesh description.
	FStaticMeshOperations::ComputeTriangleTangentsAndNormals(RenderMeshDescription, ComparisonThreshold, *Owner->GetPathName());

	FVertexInstanceArray& VertexInstanceArray = RenderMeshDescription.VertexInstances();

	FStaticMeshAttributes Attributes(RenderMeshDescription);
	TVertexInstanceAttributesRef<FVector3f> Normals = Attributes.GetVertexInstanceNormals();
	TVertexInstanceAttributesRef<FVector3f> Tangents = Attributes.GetVertexInstanceTangents();
	TVertexInstanceAttributesRef<float> BinormalSigns = Attributes.GetVertexInstanceBinormalSigns();

	if (UE::Tasks::FCancellationTokenScope::IsCurrentWorkCanceled())
	{
		return;
	}

	// Find overlapping corners to accelerate adjacency.
	FStaticMeshOperations::FindOverlappingCorners(OutOverlappingCorners, RenderMeshDescription, ComparisonThreshold);

	if (UE::Tasks::FCancellationTokenScope::IsCurrentWorkCanceled())
	{
		return;
	}

	// Static meshes always blend normals of overlapping corners.
	EComputeNTBsFlags ComputeNTBsOptions = EComputeNTBsFlags::BlendOverlappingNormals;
	ComputeNTBsOptions |= BuildSettings.bComputeWeightedNormals ? EComputeNTBsFlags::WeightedNTBs : EComputeNTBsFlags::None;
	ComputeNTBsOptions |= BuildSettings.bRecomputeNormals ? EComputeNTBsFlags::Normals : EComputeNTBsFlags::None;
	ComputeNTBsOptions |= BuildSettings.bUseMikkTSpace ? EComputeNTBsFlags::UseMikkTSpace : EComputeNTBsFlags::None;

	// Set extra options for non-Nanite meshes
	if (!bForNanite)
	{
		ComputeNTBsOptions |= BuildSettings.bRemoveDegenerates ? EComputeNTBsFlags::IgnoreDegenerateTriangles : EComputeNTBsFlags::None;
	}

	if (bNeedTangents)
	{
		ComputeNTBsOptions |= BuildSettings.bRecomputeTangents ? EComputeNTBsFlags::Tangents : EComputeNTBsFlags::None;
	}

	// Compute any missing normals or tangents.
	FStaticMeshOperations::ComputeTangentsAndNormals(RenderMeshDescription, ComputeNTBsOptions);

	if (UE::Tasks::FCancellationTokenScope::IsCurrentWorkCanceled())
	{
		return;
	}

	// A mesh with no UV channel at all gets one zeroed channel, so its render data has a texcoord buffer
	{
		TVertexInstanceAttributesRef<FVector2f> VertexInstanceUVs = Attributes.GetVertexInstanceUVs();
		if (VertexInstanceUVs.IsValid() && VertexInstanceUVs.GetNumChannels() == 0 && VertexInstanceArray.Num() > 0)
		{
			UE_ASSET_LOG(LogStaticMesh, Display, StaticMesh, TEXT("Static mesh has vertices but no UV channel; its render data gets one zeroed texcoord channel."));
			VertexInstanceUVs.SetNumChannels(1);
		}
	}

	if (BuildSettings.bGenerateLightmapUVs && VertexInstanceArray.Num() > 0)
	{
		TVertexInstanceAttributesRef<FVector2f> VertexInstanceUVs = Attributes.GetVertexInstanceUVs();
		int32 NumIndices = VertexInstanceUVs.GetNumChannels();
		//Verify the src light map channel
		if (BuildSettings.SrcLightmapIndex >= NumIndices)
		{
			BuildSettings.SrcLightmapIndex = 0;
		}
		//Verify the destination light map channel
		if (BuildSettings.DstLightmapIndex >= NumIndices)
		{
			//Make sure we do not add illegal UV Channel index
			if (BuildSettings.DstLightmapIndex >= MAX_MESH_TEXTURE_COORDS_MD)
			{
				BuildSettings.DstLightmapIndex = MAX_MESH_TEXTURE_COORDS_MD - 1;
			}

			//Add some unused UVChannel to the mesh description for the lightmapUVs
			VertexInstanceUVs.SetNumChannels(BuildSettings.DstLightmapIndex + 1);
			BuildSettings.DstLightmapIndex = NumIndices;
		}
		FStaticMeshOperations::CreateLightMapUVLayout(RenderMeshDescription,
			BuildSettings.SrcLightmapIndex,
			BuildSettings.DstLightmapIndex,
			BuildSettings.MinLightmapResolution,
			(ELightmapUVVersion)StaticMesh->GetLightmapUVVersion(),
			OutOverlappingCorners);
	}
}
