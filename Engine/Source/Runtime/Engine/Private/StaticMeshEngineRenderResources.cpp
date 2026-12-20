// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "StaticMeshEngineRenderResources.h"

#include "Engine/StaticMeshExtension.h"
#include "Engine/World.h"
#include "LocalVertexFactory.h"
#include "Materials/MaterialInterface.h"
#include "NaniteStreamingManagerInterface.h"
#include "NaniteVertexFactory.h"
#include "PSOPrecache.h"
#include "PSOPrecacheEnabled.h"
#include "RenderUtils.h"
#include "StaticMeshEngineRenderData.h"
#include "StaticMeshNaniteData.h"
#include "StaticMeshVertexFactories.h"

#if WITH_EDITOR
#include "DerivedDataCacheKeyProxy.h"
#include "Engine/StaticMeshBuildEditorEvents.h"
#include "IO/IoHash.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(StaticMeshEngineRenderResources)

namespace UE::StaticMesh::Private
{
	static FStaticMeshVertexFactoryInitParams GetVertexFactoryInitParams(const UStaticMesh* Mesh)
	{
		check(Mesh);
		const IStaticMeshExtension* Extension = Cast<IStaticMeshExtension>(Mesh);
		FStaticMeshVertexFactoryInitParams InitParams;
		InitParams.LightMapCoordinateIndex = Extension ? static_cast<uint32>(Extension->GetLightMapCoordinateIndex()) : 0;
#if WITH_EDITORONLY_DATA
		InitParams.bIsCoarseProxy = Mesh->IsNaniteEnabled() && Mesh->GetNaniteSettings().FallbackPercentTriangles < 1.0f;
#endif
		return InitParams;
	}

	// Allocate one factory set per LOD on first use, including slots for stripped LODs.
	static TArray<FStaticMeshVertexFactories>& FindOrAddVertexFactories(TArray<FStaticMeshVertexFactories>*& VertexFactories, int32 NumLODs)
	{
		if (!VertexFactories)
		{
			VertexFactories = new TArray<FStaticMeshVertexFactories>();
			VertexFactories->Reserve(NumLODs);
			for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
			{
				VertexFactories->Emplace(GetRuntimeSwitchedFeatureLevel());
			}
		}
		checkf(VertexFactories->Num() == NumLODs, TEXT("The vertex factories were made for %d LODs, but there are %d: the LODs changed without FreeLODResources."), VertexFactories->Num(), NumLODs);
		return *VertexFactories;
	}
}

void FStaticMeshRenderResources::PostLoad()
{
	if (!IsResourcePSOPrecachingEnabled())
	{
		return;
	}

	UStaticMesh& Mesh = GetOwner();
#if WITH_EDITOR
	// The owner's async build scope ends before the partials run, including in an editor binary running -game.
	FStaticMeshAsyncBuildScope AsyncBuildScope(&Mesh);
#endif
	const FStaticMeshRenderData* RenderData = Mesh.GetRenderData();
	if (!RenderData)
	{
		return;
	}

	const ERHIFeatureLevel::Type FeatureLevel = Mesh.GetWorld() ? Mesh.GetWorld()->GetFeatureLevel() : GMaxRHIFeatureLevel;
	const bool bUseNanite = UseNanite(GetFeatureLevelShaderPlatform(FeatureLevel)) && Mesh.HasValidNaniteData();
	const FVertexFactoryType* VertexFactory = bUseNanite ? &FNaniteVertexFactory::StaticType : &FLocalVertexFactory::StaticType;

	bool bAnySectionCastsShadows = false;
	TArray<int16, TInlineAllocator<2>> UsedMaterialIndices;
	for (const FStaticMeshLODResources& LODRenderData : RenderData->LODResources)
	{
		for (const FStaticMeshSection& RenderSection : LODRenderData.Sections)
		{
			UsedMaterialIndices.AddUnique(RenderSection.MaterialIndex);
			bAnySectionCastsShadows |= RenderSection.bCastShadow;
		}
	}

	FPSOPrecacheParams PrecachePSOParams;
	PrecachePSOParams.bCastShadow = bAnySectionCastsShadows;
	PrecachePSOParams.SetMovable(IsMovableForPSOPrecache(EComponentMobility::Movable));
	for (uint16 MaterialIndex : UsedMaterialIndices)
	{
		UMaterialInterface* Material = Mesh.GetMaterial(MaterialIndex);
		if (Material && IsComponentPSOPrecachingEnabled())
		{
			Material->PrecachePSOs(VertexFactory, PrecachePSOParams);
		}
	}
}

FStaticMeshRenderResources::~FStaticMeshRenderResources()
{
	if (FStaticMeshRenderData* RenderData = GetOwner().GetRenderData())
	{
		UE::StaticMesh::FRenderDataEngine::FreeVertexFactories(*RenderData);
	}
}

void FStaticMeshRenderResources::SerializeRenderData(FStaticMeshRenderData& RenderData, FArchive& Ar, bool bCooked)
{
	UE::StaticMesh::FRenderDataEngine::Serialize(RenderData, Ar, &GetOwner(), bCooked);
}

void FStaticMeshRenderResources::InitRenderResources(FStaticMeshRenderData& RenderData)
{
	UE::StaticMesh::FRenderDataEngine::InitResources(RenderData, &GetOwner());
}

void FStaticMeshRenderResources::ReleaseRenderResources(FStaticMeshRenderData& RenderData)
{
	UE::StaticMesh::FRenderDataEngine::ReleaseResources(RenderData);
}

void FStaticMeshRenderResources::FreeVertexFactories(FStaticMeshRenderData& RenderData)
{
	UE::StaticMesh::FRenderDataEngine::FreeVertexFactories(RenderData);
}

void FStaticMeshRenderResources::FreeVertexFactories(FStaticMeshRayTracingProxy& RayTracingProxy)
{
	UE::StaticMesh::FRenderDataEngine::FreeVertexFactories(RayTracingProxy);
}

void FStaticMeshRenderResources::InitVertexFactoriesAndNanite(FStaticMeshRenderData& RenderData, UStaticMesh* Owner)
{
	using namespace UE::StaticMesh::Private;
	const int32 NumLODs = RenderData.LODResources.Num();
	if (NumLODs > 0)
	{
		TArray<FStaticMeshVertexFactories>& Factories = FindOrAddVertexFactories(RenderData.LODVertexFactories, NumLODs);
		for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
		{
			const FStaticMeshVertexBuffers& Buffers = RenderData.LODResources[LODIndex].VertexBuffers;
			if (Buffers.StaticMeshVertexBuffer.GetNumVertices() > 0)
			{
				Factories[LODIndex].InitResources(Buffers, LODIndex, GetVertexFactoryInitParams(Owner));
			}
		}
	}

	check(RenderData.NaniteData.IsValid());
#if WITH_EDITOR
	// Streaming pages can live in the derived data cache under the key stored in the build data.
	UE::DerivedData::FCacheKeyProxy DDCKey;
	FIoHash DDCRawHash;
	if (IStaticMeshBuildEditorEvents::Get(Owner).GetNaniteStreamingDDCKey(RenderData, DDCKey, DDCRawHash))
	{
		Nanite::InitResources(RenderData.NaniteData->Resources, Owner, DDCKey, DDCRawHash);
		return;
	}
#endif
	Nanite::InitResources(RenderData.NaniteData->Resources, Owner);
}

void FStaticMeshRenderResources::InitVertexFactories(FStaticMeshRayTracingProxy& RayTracingProxy, UStaticMesh* Owner)
{
	if (RayTracingProxy.bUsingRenderingLODs)
	{
		return;
	}

	using namespace UE::StaticMesh::Private;
	TArray<FStaticMeshVertexFactories>& Factories = FindOrAddVertexFactories(RayTracingProxy.LODVertexFactories, RayTracingProxy.LODs.Num());
	for (int32 LODIndex = 0; LODIndex < RayTracingProxy.LODs.Num(); ++LODIndex)
	{
		const FStaticMeshVertexBuffers& Buffers = *RayTracingProxy.LODs[LODIndex].VertexBuffers;
		if (Buffers.StaticMeshVertexBuffer.GetNumVertices() > 0)
		{
			Factories[LODIndex].InitResources(Buffers, LODIndex, GetVertexFactoryInitParams(Owner));
		}
	}
}

void FStaticMeshRenderResources::ReleaseVertexFactories(FStaticMeshRenderData& RenderData)
{
	FStaticMeshRayTracingProxy* Proxy = RenderData.RayTracingProxy;
	if (Proxy && Proxy->LODVertexFactories)
	{
		for (int32 LODIndex = 0; LODIndex < Proxy->LODs.Num(); ++LODIndex)
		{
			if (Proxy->LODs[LODIndex].VertexBuffers->StaticMeshVertexBuffer.GetNumVertices() > 0)
			{
				(*Proxy->LODVertexFactories)[LODIndex].ReleaseResources();
			}
		}
	}

	if (RenderData.LODVertexFactories)
	{
		for (int32 LODIndex = 0; LODIndex < RenderData.LODResources.Num(); ++LODIndex)
		{
			if (RenderData.LODResources[LODIndex].VertexBuffers.StaticMeshVertexBuffer.GetNumVertices() > 0)
			{
				(*RenderData.LODVertexFactories)[LODIndex].ReleaseResources();
			}
		}
	}
}

void FStaticMeshRenderResources::ReleaseNaniteResources(FStaticMeshRenderData& RenderData)
{
	check(RenderData.NaniteData.IsValid());
	Nanite::ReleaseResources(RenderData.NaniteData->Resources);
}

void UE::StaticMesh::FRenderDataEngine::FreeVertexFactories(FStaticMeshRenderData& RenderData)
{
	delete RenderData.LODVertexFactories;
	RenderData.LODVertexFactories = nullptr;

	if (RenderData.RayTracingProxy)
	{
		FreeVertexFactories(*RenderData.RayTracingProxy);
	}
}

void UE::StaticMesh::FRenderDataEngine::FreeVertexFactories(FStaticMeshRayTracingProxy& RayTracingProxy)
{
	delete RayTracingProxy.LODVertexFactories;
	RayTracingProxy.LODVertexFactories = nullptr;
}
