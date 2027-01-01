// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "StaticMeshRenderData.h"

#include "DistanceFieldVolumeData.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshConsoleVariables.h"
#include "Engine/StaticMeshExtension.h"
#include "Engine/StaticMeshRenderResources.h"
#include "HAL/IConsoleManager.h"
#include "HAL/LowLevelMemTracker.h"
#include "MeshCardRepresentation.h"
#include "RenderAssetsLogs.h"
#include "Rendering/NaniteResourceData.h"
#include "StaticMeshNaniteData.h"
#include "StripDataFlags.h"
#include "UObject/Package.h"
#include "UObject/RenderingObjectVersion.h"

#if WITH_EDITOR
#include "Engine/StaticMeshBuildEditorEvents.h"
#include "Engine/StaticMeshDerivedDataEvents.h"
#include "Engine/StaticMeshInternal.h"
#include "Misc/ConfigAccessTracking.h"
#endif

#if WITH_EDITORONLY_DATA
#include "Interfaces/ITargetPlatform.h"
#endif

static TAutoConsoleVariable<int32> CVarStripDistanceFieldDataDuringLoad(
	TEXT("r.StaticMesh.StripDistanceFieldDataDuringLoad"),
	0,
	TEXT("If non-zero, data for distance fields will be discarded on load. TODO: change to discard during cook!."),
	ECVF_ReadOnly | ECVF_RenderThreadSafe);

namespace UE::StaticMesh::Private
{
/** Decides how one LOD of the mesh is serialized. The cook decisions come from the mesh's derived data partial, in the editor. */
static FStaticMeshLODSerializeParams MakeLODSerializeParams(FArchive& Ar, UStaticMesh* OwnerStaticMesh, int32 Index)
{
	check(OwnerStaticMesh);
	FStaticMeshLODSerializeParams Params;
	Params.OwnerName = OwnerStaticMesh->GetFName();
	Params.bAllowCPUAccess = OwnerStaticMesh->bAllowCPUAccess;
#if WITH_EDITOR
	IStaticMeshDerivedDataEvents::Get(OwnerStaticMesh).GetLODSerializeParams(Ar, Index, Params);
#endif
	return Params;
}

/**
 * Frees the vertex factories the owner's render resources partial made for the render data or a ray tracing proxy. Without that
 * partial none were made, so there are none to free.
 */
template <typename RenderDataType>
static void FreeVertexFactories(RenderDataType& RenderData, UObject* Owner)
{
	if (IStaticMeshRenderResources* RenderResources = Cast<IStaticMeshRenderResources>(Owner))
	{
		RenderResources->FreeVertexFactories(RenderData);
	}
	else
	{
		checkf(RenderData.LODVertexFactories == nullptr, TEXT("'%s' has vertex factories but no render resources partial to free them."), *GetPathNameSafe(Owner));
	}
}
} // namespace UE::StaticMesh::Private

void FStaticMeshRenderData::SerializeRayTracingProxy(FArchive& Ar, UObject* Owner, bool bCooked)
{
	check(RayTracingProxy);
	FStaticMeshRayTracingProxy& Proxy = *RayTracingProxy;

	FStripDataFlags StripFlags(Ar);

#if WITH_EDITOR
	// if the ray tracing proxy is using the fallback mesh but it will be stripped from the cooked build
	// the ray tracing proxy needs to adopt the fallback mesh
	const bool bAdoptFallbackMesh = UE::StaticMesh::Private::ShouldStripNaniteFallbackMesh(Ar.CookingTarget(), Cast<UStaticMesh>(Owner));
#else
	const bool bAdoptFallbackMesh = false;
#endif

	// Saved through a copy: a cook save of a live mesh must not flip the member, which render-thread readers of its vertex factories branch on
	bool bTmpUsingRenderingLODs = bAdoptFallbackMesh ? false : Proxy.bUsingRenderingLODs;
	Ar << bTmpUsingRenderingLODs;

	if (Ar.IsLoading())
	{
		Proxy.bUsingRenderingLODs = bTmpUsingRenderingLODs;

		// A proxy reused by a reload may hold vertex factories for its previous LODs: free them, so InitResources makes them for the loaded ones
		UE::StaticMesh::Private::FreeVertexFactories(Proxy, Owner);
	}

	if (!StripFlags.IsAudioVisualDataStripped())
	{
		// TIndirectArray::Serialize, with bAdoptFallbackMesh passed to the LODs
		Proxy.LODs.CountBytes(Ar);
		if (Ar.IsLoading())
		{
			int32 NewNum = 0;
			Ar << NewNum;
			Proxy.LODs.Empty(NewNum);
			for (int32 Index = 0; Index < NewNum; Index++)
			{
				Proxy.LODs.Add(new FStaticMeshRayTracingProxyLOD);
			}
			for (int32 Index = 0; Index < NewNum; Index++)
			{
				Proxy.LODs[Index].Serialize(Ar, Owner, Index, bAdoptFallbackMesh);
			}
		}
		else
		{
			int32 Num = Proxy.LODs.Num();
			Ar << Num;
			for (int32 Index = 0; Index < Num; Index++)
			{
				Proxy.LODs[Index].Serialize(Ar, Owner, Index, bAdoptFallbackMesh);
			}
		}

		if (Ar.IsLoading())
		{
			if (Proxy.bUsingRenderingLODs)
			{
				check(Proxy.LODs.Num() == LODResources.Num());

				for (int32 Index = 0; Index < Proxy.LODs.Num(); ++Index)
				{
					FStaticMeshRayTracingProxyLOD& RayTracingLOD = Proxy.LODs[Index];

					checkf(RayTracingLOD.bOwnsBuffers == false, TEXT("FStaticMeshRayTracingProxyLOD shouldn't own VB/IB/etc when bUsingRenderingLODs since they're owned by FStaticMeshLODResources"));

					RayTracingLOD.Sections = &LODResources[Index].Sections;
					RayTracingLOD.VertexBuffers = &LODResources[Index].VertexBuffers;
					RayTracingLOD.IndexBuffer = &LODResources[Index].IndexBuffer;

					if (!RayTracingLOD.bOwnsRayTracingGeometry)
					{
						RayTracingLOD.RayTracingGeometry = LODResources[Index].RayTracingGeometry;
					}
				}
			}
			// The proxy's own vertex factories, when it has its own LODs, are made by InitResources
		}
	}
}

#if WITH_EDITOR
bool FStaticMeshRenderData::KeepsCardRepresentationData(const ITargetPlatform* TargetPlatform)
{
	// The config reads behind this are cached, so UStaticMesh::OnCookEvent records the result as a cook dependency instead of the reads.
	UE::ConfigAccessTracking::FIgnoreScope IgnoreConfigTrackingScope;
	return TargetPlatform && TargetPlatform->SupportsFeature(ETargetPlatformFeatures::LumenGI);
}
#endif

void FStaticMeshRenderData::SerializeInlineDataRepresentations(FArchive& Ar, UStaticMesh* Owner)
{
	// Defined class flags for possible stripping
	const uint8 CardRepresentationDataStripFlag = 2;

	// Actual flags used during serialization
	uint8 ClassDataStripFlags = 0;

#if WITH_EDITOR
	const bool bWantToStripCardRepresentationData = Ar.IsCooking() && !KeepsCardRepresentationData(Ar.CookingTarget());
	ClassDataStripFlags |= (bWantToStripCardRepresentationData ? CardRepresentationDataStripFlag : 0);
#endif

	FStripDataFlags StripFlags(Ar, ClassDataStripFlags);
	if (!StripFlags.IsAudioVisualDataStripped() && !StripFlags.IsClassDataStripped(CardRepresentationDataStripFlag))
	{
#if WITH_EDITOR
		// Only an editor saves cooked render data. Without the mesh's build partial no card representation is built, so there's no wait.
		if (Ar.IsSaving())
		{
			IStaticMeshBuildEditorEvents::Get(Owner).BlockUntilCardRepresentationBuilt();
		}
#endif

		for (int32 ResourceIndex = 0; ResourceIndex < LODResources.Num(); ResourceIndex++)
		{
			FStaticMeshLODResources& LOD = LODResources[ResourceIndex];

			bool bValid = (LOD.CardRepresentationData != nullptr);

			Ar << bValid;

			if (bValid)
			{
				if (LOD.CardRepresentationData == nullptr)
				{
					check(Ar.IsLoading());
					LOD.CardRepresentationData = new FCardRepresentationData();
				}

#if !UE_BUILD_SHIPPING
				if (Ar.IsSaving() && LOD.CardRepresentationData->ContainsNaN())
				{
					UE_LOGF(LogStaticMesh, Display, "FStaticMeshRenderData::SerializeInlineDataRepresentations found NaN when saving CardRepresentationData of '%ls'. LOD:%d", *GetPathNameSafe(Owner), ResourceIndex);
				}
#endif // UE_BUILD_SHIPPING

				Ar << *(LOD.CardRepresentationData);

#if !UE_BUILD_SHIPPING
				if (Ar.IsLoading() && LOD.CardRepresentationData->ContainsNaN())
				{
					UE_LOGF(LogStaticMesh, Display, "FStaticMeshRenderData::SerializeInlineDataRepresentations found NaN when loading CardRepresentationData of '%ls'. LOD:%d", *GetPathNameSafe(Owner), ResourceIndex);
				}
#endif // UE_BUILD_SHIPPING
			}
		}
	}
}

void FStaticMeshRenderData::Serialize(FArchive& Ar, UStaticMesh* Owner, bool bCooked)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FStaticMeshRenderData::Serialize);

	DECLARE_SCOPE_CYCLE_COUNTER( TEXT("FStaticMeshRenderData::Serialize"), STAT_StaticMeshRenderData_Serialize, STATGROUP_LoadTime );

	// Note: this is all derived data, native versioning is not needed, but be sure to bump STATICMESH_DERIVEDDATA_VER when modifying!
#if WITH_EDITOR
	const bool bHasEditorData = !Owner->GetOutermost()->bIsCookedForEditor;
	if (Ar.IsSaving() && bHasEditorData)
	{
		IStaticMeshDerivedDataEvents::Get(Owner).ResolveSectionInfo(*this);
	}
#endif
#if WITH_EDITORONLY_DATA
	if (!bCooked)
	{
		// NOTE: The Nanite size estimates live in the NaniteMesh cache record's BuildInfo value, not
		// in this stream; Cache()/the builder restore them onto NaniteData.
		Ar << MaterialIndexToImportIndex;
	}

#endif // #if WITH_EDITORONLY_DATA

#if PLATFORM_DESKTOP
	if (bCooked)
	{
		int32 MinMobileLODIdx = 0;
		bool bShouldSerialize = UE::StaticMesh::Private::CVarStaticMeshKeepMobileMinLODSettingOnDesktop.GetValueOnAnyThread() != 0;
#if WITH_EDITOR
		if (Ar.IsSaving())
		{
			bShouldSerialize = IStaticMeshDerivedDataEvents::Get(Owner).GetCookedMobileMinLODIdx(Ar.CookingTarget(), MinMobileLODIdx);
		}
#endif

		if (bShouldSerialize)
		{
			Ar << MinMobileLODIdx;

#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
			if (Ar.IsLoading())
#else
			if (Ar.IsLoading() && GMaxRHIFeatureLevel == ERHIFeatureLevel::ES3_1)
#endif
			{
				LODBiasModifier = MinMobileLODIdx;
			}
		}
	}
#endif // PLATFORM_DESKTOP

	if (Ar.IsLoading())
	{
		// Made for the old LODs by InitResources: freed before the LODs they point to, and before FreeLODResources, which ensures they are gone.
		UE::StaticMesh::Private::FreeVertexFactories(*this, Owner);
		if (!LODResources.IsEmpty())
		{
			FreeLODResources();
		}
	}
	// The LOD count, then each LOD: the format TIndirectArray::Serialize writes, which saved packages use.
	{
		LODResources.CountBytes(Ar);
		int32 NumLODs = LODResources.Num();
		Ar << NumLODs;
		if (Ar.IsLoading())
		{
			LODResources.Empty(NumLODs);
#if WITH_EDITORONLY_DATA
			LODEditorData.Empty(NumLODs);
#endif
			for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
			{
				LODResources.Add(new FStaticMeshLODResources);
#if WITH_EDITORONLY_DATA
				LODEditorData.Add(new FStaticMeshLODEditorData);
#endif
			}
		}
		for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
		{
			FStaticMeshLODSerializeParams LODParams = UE::StaticMesh::Private::MakeLODSerializeParams(Ar, Owner, LODIndex);
#if WITH_EDITORONLY_DATA
			LODParams.EditorData = &LODEditorData[LODIndex];
#endif
			LODResources[LODIndex].Serialize(Ar, Owner, LODIndex, LODParams);
		}
	}

#if WITH_EDITOR
	if (Ar.IsSaving())
	{
		NumInlinedLODs = GetNumNonStreamingLODs();
	}
#endif
	Ar << NumInlinedLODs;

#if WITH_EDITOR
	if (bCooked && Ar.IsLoading())
	{
		CurrentFirstLODIdx = Owner->GetMinLODIdx();
	}
	else
#endif
	{
		CurrentFirstLODIdx = LODResources.Num() - NumInlinedLODs;
	}

	check(NaniteData.IsValid());
	if (bCooked)
	{
		// Cooked packages inline the Nanite resources; uncooked render data does not carry them —
		// they live in the NaniteMesh cache record, fetched and attached by Cache().
		LLM_SCOPE_BYNAME(TEXT("Nanite"));

#if WITH_EDITOR
		const IStaticMeshExtension* Extension = Cast<IStaticMeshExtension>(Owner);
		const bool bCookStreamablePagesAsOptional = Ar.IsSaving() && Extension && Extension->ShouldCookStreamablePagesAsOptional(Ar.CookingTarget());
#else
		const bool bCookStreamablePagesAsOptional = false;
#endif
		NaniteData->Resources.Serialize(Ar, Owner, bCooked, bCookStreamablePagesAsOptional);
	}

	{
		bool bHasRayTracingProxy = (RayTracingProxy != nullptr);

#if WITH_EDITOR
		if (Ar.IsCooking() && !UStaticMesh::DoesTargetPlatformUseRayTracing(Ar.CookingTarget()))
		{
			bHasRayTracingProxy = false; // strip ray tracing proxy
		}
#endif

		Ar << bHasRayTracingProxy;

		if (bHasRayTracingProxy)
		{
			if (RayTracingProxy == nullptr)
			{
				checkf(Ar.IsLoading(), TEXT("bHasRayTracingProxy unexpectedly changed even though we are not loading data."));
				RayTracingProxy = new FStaticMeshRayTracingProxy();
			}

			SerializeRayTracingProxy(Ar, Owner, bCooked);
		}
		else if (RayTracingProxy != nullptr)
		{
			UE::StaticMesh::Private::FreeVertexFactories(*RayTracingProxy, Owner);
			delete RayTracingProxy;
			RayTracingProxy = nullptr;
		}
	}

	// Inline the distance field derived data for cooked builds
	if (bCooked)
	{
		SerializeInlineDataRepresentations(Ar, Owner);

		// Defined class flags for possible stripping
		const uint8 DistanceFieldDataStripFlag = 1;

		// Actual flags used during serialization
		uint8 ClassDataStripFlags = 0;

#if WITH_EDITOR
		const bool bWantToStripDistanceFieldData = Ar.IsCooking()
			&& (!Ar.CookingTarget()->SupportsFeature(ETargetPlatformFeatures::DistanceFieldAO) || !Ar.CookingTarget()->UsesDistanceFields());

		ClassDataStripFlags |= (bWantToStripDistanceFieldData ? DistanceFieldDataStripFlag : 0);
#endif

		FStripDataFlags StripFlags(Ar, ClassDataStripFlags);
		if (!StripFlags.IsAudioVisualDataStripped() && !StripFlags.IsClassDataStripped(DistanceFieldDataStripFlag))
		{
#if WITH_EDITOR
			// Only an editor saves cooked render data. Without the mesh's build partial no distance field is built, so there's no wait.
			if (Ar.IsSaving())
			{
				IStaticMeshBuildEditorEvents::Get(Owner).BlockUntilDistanceFieldBuilt();
			}
#endif

			for (int32 ResourceIndex = 0; ResourceIndex < LODResources.Num(); ResourceIndex++)
			{
				FStaticMeshLODResources& LOD = LODResources[ResourceIndex];

				bool bValid = (LOD.DistanceFieldData != nullptr);

				Ar << bValid;

				if (bValid)
				{
#if WITH_EDITOR
					if (Ar.IsCooking() && Ar.IsSaving())
					{
						check(LOD.DistanceFieldData != nullptr);

						float Divider = Ar.CookingTarget()->GetDownSampleMeshDistanceFieldDivider();

						if (Divider > 1)
						{
							//@todo - strip mips
							LOD.DistanceFieldData->Serialize(Ar, Owner);
						}
						else
						{
							LOD.DistanceFieldData->Serialize(Ar, Owner);
						}
					}
					else
#endif
					{
						if (LOD.DistanceFieldData == nullptr)
						{
							LOD.DistanceFieldData = new FDistanceFieldVolumeData();
							LOD.DistanceFieldData->AssetName = Owner->GetFName();
						}

#if !UE_BUILD_SHIPPING
						if (LOD.DistanceFieldData->LocalSpaceMeshBounds.ContainsNaN())
						{
							UE_LOGF(LogStaticMesh, Warning, "FStaticMeshRenderData::Serialize found NaN in DistanceFieldData of '%ls'. LOD:%d", *GetPathNameSafe(Owner), ResourceIndex);
						}
#endif // UE_BUILD_SHIPPING
						LOD.DistanceFieldData->Serialize(Ar, Owner);
					}
				}
			}
		}
	}

	Ar << Bounds;

#if !UE_BUILD_SHIPPING
	if (Bounds.ContainsNaN())
	{
		UE_LOGF(LogStaticMesh, Warning, "FStaticMeshRenderData::Serialize found NaN in Bounds of '%ls'", *GetPathNameSafe(Owner));
	}
#endif // !UE_BUILD_SHIPPING

#if WITH_EDITORONLY_DATA
	if (NaniteData->bHasNaniteFallbackMesh && Ar.IsCooking() && Ar.IsSaving())
	{
		NaniteData->bHasNaniteFallbackMesh = (Owner->GetNaniteSettings().GenerateFallback == ENaniteGenerateFallback::Enabled || !Ar.CookingTarget()->ShouldStripNaniteFallbackMeshes());
	}
#endif // WITH_EDITORONLY_DATA

	// pack multiple flags into a single uint8
	static const uint8 LODsShareStaticLightingFlag = 1;
	static const uint8 HasNaniteFallbackMeshFlag = 2;

	uint8 bRenderDataFlags = 0;
	bRenderDataFlags |= bLODsShareStaticLighting ? LODsShareStaticLightingFlag : 0;
	bRenderDataFlags |= NaniteData->bHasNaniteFallbackMesh ? HasNaniteFallbackMeshFlag : 0;

	Ar << bRenderDataFlags;

	bLODsShareStaticLighting = (bRenderDataFlags & LODsShareStaticLightingFlag) != 0;
	NaniteData->bHasNaniteFallbackMesh = (bRenderDataFlags & HasNaniteFallbackMeshFlag) != 0;

	if (Ar.IsLoading() && Ar.CustomVer(FRenderingObjectVersion::GUID) < FRenderingObjectVersion::TextureStreamingMeshUVChannelData)
	{
		float DummyFactor;
		for (int32 TexCoordIndex = 0; TexCoordIndex < MAX_STATIC_TEXCOORDS; ++TexCoordIndex)
		{
			Ar << DummyFactor; // StreamingTextureFactors[TexCoordIndex];
		}
		Ar << DummyFactor; // MaxStreamingTextureFactor;
	}

	if (bCooked)
	{
		for (int32 LODIndex = 0; LODIndex < MAX_STATIC_MESH_LODS; ++LODIndex)
		{
			Ar << ScreenSize[LODIndex];
		}
	}

	if (Ar.IsLoading() )
	{
		bool bStripDistanceFieldDataDuringLoad = (CVarStripDistanceFieldDataDuringLoad.GetValueOnAnyThread() == 1);
		if( bStripDistanceFieldDataDuringLoad )
		{
			for (int32 ResourceIndex = 0; ResourceIndex < LODResources.Num(); ResourceIndex++)
			{
				FStaticMeshLODResources& LOD = LODResources[ResourceIndex];
				if( LOD.DistanceFieldData != nullptr )
				{
					delete LOD.DistanceFieldData;
					LOD.DistanceFieldData = nullptr;
				}
			}
		}
	}

#if WITH_EDITORONLY_DATA
	// when cooking for a cooked cooker, we need to save extra data it may later need from its own cooked assets
	if (Ar.IsCooking())
	{
		FStripDataFlags StripFlags(Ar);
		if (!StripFlags.IsDataNeededForCookingStripped())
		{
			// if we need to keep data needed for cooking, the mesh's extension saves what it keeps for it
			check(Owner);
			Owner->SerializeExtension(Ar, EStaticMeshSerializePoint::CookedPlatformData);
		}
	}
#endif
	if (bCooked && Ar.IsLoading())
	{
		FStripDataFlags StripFlags(Ar);
#if WITH_EDITORONLY_DATA	// the below lines can only happen for a cooked cooker, which has editor data
		if (!StripFlags.IsDataNeededForCookingStripped())
		{
			if (!Owner)
			{
				UE_LOGF(LogStaticMesh, Fatal, "Cooked render data has data for cooking, which only the extension of a static mesh can read, and no mesh to read it.");
			}
			Owner->SerializeExtension(Ar, EStaticMeshSerializePoint::CookedPlatformData);
		}
#endif
	}
}
