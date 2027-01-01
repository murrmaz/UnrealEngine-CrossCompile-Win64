// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Rendering/SkeletalMeshLODRenderData.h"

#include "Animation/MorphTarget.h"
#include "EngineLogs.h"
#include "EngineUtils.h"
#include "Rendering/MorphTargetBuild.h"
#include "Rendering/RenderCommandPipes.h"
#include "RenderUtils.h"
#include "RHIResourceUtils.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "SkeletalMeshLegacyCustomVersions.h"
#include "Templates/Function.h"
#include "UObject/FortniteMainBranchObjectVersion.h"
#include "UObject/Package.h"
#include "UObject/UE5MainStreamObjectVersion.h"
#include "UObject/UE5ReleaseStreamObjectVersion.h"
#include "UObject/UE5SpecialProjectStreamObjectVersion.h"

#if WITH_EDITOR
#include "DeviceProfiles/DeviceProfile.h"
#include "DeviceProfiles/DeviceProfileManager.h"
#include "Interfaces/ITargetPlatform.h"
#include "Misc/CachedConfigReads.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/ScopeLock.h"
#include "Misc/StringBuilder.h"
#include "PlatformInfo.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Templates/SharedPointer.h"

namespace
{
	struct FCachedCookTargetMorphTangentConfig
	{
		bool bRequiresCPUMorphTangents = false;
#if UE_WITH_CONFIG_TRACKING
		TSharedPtr<const UE::ConfigAccessTracking::FRecordedConfigReads> ConfigReads;
#endif
	};

	FCriticalSection GCookTargetMorphTangentCriticalSection;
	TMap<FName, FCachedCookTargetMorphTangentConfig> GCachedCookTargetMorphTangentConfigs;

	bool ComputeCookTargetCPUOnlyMorphCVarConfigured(const FName IniPlatformName)
	{
#if ALLOW_OTHER_PLATFORM_CONFIG
		FConfigCacheIni* PlatformConfig = FConfigCacheIni::ForPlatform(IniPlatformName);
#else
		FConfigCacheIni* PlatformConfig = GConfig;
#endif
		if (PlatformConfig)
		{
			int32 MorphTargetMode = 1;
			if ((PlatformConfig->GetInt(TEXT("/Script/Engine.RendererSettings"), TEXT("r.MorphTarget.Mode"), MorphTargetMode, GEngineIni) && MorphTargetMode == 0)
				|| (PlatformConfig->GetInt(TEXT("SystemSettings"), TEXT("r.MorphTarget.Mode"), MorphTargetMode, GEngineIni) && MorphTargetMode == 0)
				|| (PlatformConfig->GetInt(TEXT("ConsoleVariables"), TEXT("r.MorphTarget.Mode"), MorphTargetMode, GEngineIni) && MorphTargetMode == 0))
			{
				return true;
			}

			bool bUseGPUMorphTargets = true;
			if (PlatformConfig->GetBool(TEXT("/Script/Engine.RendererSettings"), TEXT("bUseGPUMorphTargets"), bUseGPUMorphTargets, GEngineIni) && !bUseGPUMorphTargets)
			{
				return true;
			}
		}

		const FString PlatformNameStr = IniPlatformName.ToString();
		const FName MorphModeCVarName("r.MorphTarget.Mode");
		for (UDeviceProfile* DeviceProfile : UDeviceProfileManager::Get().Profiles)
		{
			if (!DeviceProfile || DeviceProfile->DeviceType != PlatformNameStr)
			{
				continue;
			}

			const TMap<FName, TSet<FString>> ReferencedCVars = UDeviceProfileManager::GetAllReferencedDeviceProfileCVars(DeviceProfile);
			if (const TSet<FString>* ModeValues = ReferencedCVars.Find(MorphModeCVarName))
			{
				for (const FString& ModeValue : *ModeValues)
				{
					if (FCString::Atoi(*ModeValue) == 0)
					{
						return true;
					}
				}
			}
		}

		return false;
	}

}

bool UE::MorphTargetBuild::DoesCookTargetRequireCPUMorphTangents(const ITargetPlatform& Platform)
{
	if (Platform.SupportsFeature(ETargetPlatformFeatures::MobileRendering))
	{
		return true;
	}

	const FName IniPlatformName = Platform.GetPlatformInfo().IniPlatformName;
	if (IniPlatformName.IsNone())
	{
		return false;
	}

#if UE_WITH_CONFIG_TRACKING
	const bool bProvideConfigReads = UE::ConfigAccessTracking::ShouldProvideCachedConfigReads(
		WriteToString<128>(TEXTVIEW("MorphTargetRequireCPUTangents:"), IniPlatformName));
	TSharedPtr<const UE::ConfigAccessTracking::FRecordedConfigReads> CachedConfigReads;
#endif
	bool bFoundCached = false;
	bool bCachedResult = false;
	{
		FScopeLock ScopeLock(&GCookTargetMorphTangentCriticalSection);
		if (const FCachedCookTargetMorphTangentConfig* Cached = GCachedCookTargetMorphTangentConfigs.Find(IniPlatformName))
		{
			bFoundCached = true;
			bCachedResult = Cached->bRequiresCPUMorphTangents;
#if UE_WITH_CONFIG_TRACKING
			if (!bProvideConfigReads)
			{
				return bCachedResult;
			}
			CachedConfigReads = Cached->ConfigReads;
#else
			return bCachedResult;
#endif
		}
	}

#if UE_WITH_CONFIG_TRACKING
	if (bFoundCached && CachedConfigReads)
	{
		CachedConfigReads->Replay();
		return bCachedResult;
	}

	TSharedPtr<UE::ConfigAccessTracking::FRecordedConfigReads> RecordedConfigReads;
	TOptional<UE::ConfigAccessTracking::FConfigReadRecorder> ConfigReadRecorder;
	if (UE::ConfigAccessTracking::IsConfigReadTrackingActive())
	{
		RecordedConfigReads = MakeShared<UE::ConfigAccessTracking::FRecordedConfigReads>();
		ConfigReadRecorder.Emplace(*RecordedConfigReads);
	}
#endif

	const bool bRequiresCPUMorphTangents = ComputeCookTargetCPUOnlyMorphCVarConfigured(IniPlatformName);

#if UE_WITH_CONFIG_TRACKING
	ConfigReadRecorder.Reset();
#endif

	{
		FScopeLock ScopeLock(&GCookTargetMorphTangentCriticalSection);
		FCachedCookTargetMorphTangentConfig& Cached = GCachedCookTargetMorphTangentConfigs.FindOrAdd(IniPlatformName);
		Cached.bRequiresCPUMorphTangents = bRequiresCPUMorphTangents;
#if UE_WITH_CONFIG_TRACKING
		if (RecordedConfigReads)
		{
			Cached.ConfigReads = MoveTemp(RecordedConfigReads);
		}
#endif
	}

	return bRequiresCPUMorphTangents;
}

EShaderPlatform UE::MorphTargetBuild::GetCookTargetMorphShaderPlatform(const ITargetPlatform& Platform)
{
	TArray<FName> ShaderFormats;
	Platform.GetAllTargetedShaderFormats(ShaderFormats);
	for (const FName ShaderFormat : ShaderFormats)
	{
		const EShaderPlatform ShaderPlatform = ShaderFormatToLegacyShaderPlatform(ShaderFormat);
		if (FMorphTargetVertexInfoBuffers::IsPlatformShaderSupported(ShaderPlatform))
		{
			return ShaderPlatform;
		}
	}

	if (!ShaderFormats.IsEmpty())
	{
		return ShaderFormatToLegacyShaderPlatform(ShaderFormats[0]);
	}

	return GMaxRHIShaderPlatform;
}
#endif // WITH_EDITOR

namespace
{
	struct FReverseOrderBitArraysBySetBits
	{
		FORCEINLINE bool operator()(const TBitArray<>& Lhs, const TBitArray<>& Rhs) const
		{
			//sort by length
			if (Lhs.Num() != Rhs.Num())
			{
				return Lhs.Num() > Rhs.Num();
			}

			uint32 NumWords = FMath::DivideAndRoundUp(Lhs.Num(), NumBitsPerDWORD);
			const uint32* Data0 = Lhs.GetData();
			const uint32* Data1 = Rhs.GetData();

			//sort by num bits active
			int32 Count0 = 0, Count1 = 0;
			for (uint32 i = 0; i < NumWords; i++)
			{
				Count0 += FPlatformMath::CountBits(Data0[i]);
				Count1 += FPlatformMath::CountBits(Data1[i]);
			}

			if (Count0 != Count1)
			{
				return Count0 > Count1;
			}

			//sort by big-num value
			for (uint32 i = NumWords - 1; i != ~0u; i--)
			{
				if (Data0[i] != Data1[i])
				{
					return Data0[i] > Data1[i];
				}
			}
			return false;
		}
	};
}

static bool ShouldSerializeWireframeData(const FArchive& InAr, const FStripDataFlags& InStripFlags, const FSkelMeshRenderSectionSerializeParams& InParams)
{
	// Wireframe data has a bit of a special treatment. It was added in such a way to ensure that DDC data wouldn't be affected if the skeletal
	// mesh's build version is set to a version prior to its introduction. It is also not available to client platforms, and all its dependent
	// variables are only available in editor builds.
#if WITH_EDITOR
	if (InParams.bDerivedDataHasWireframe.IsSet())
	{
		return InParams.bDerivedDataHasWireframe.GetValue();
	}

	// If the editor data is stripped (either when cooking or when reading cooked data), then skip the wireframe, regardless of versioning.
	if (InStripFlags.IsEditorDataStripped())
	{
		return false;
	}
	
	return InAr.CustomVer(FFortniteMainBranchObjectVersion::GUID) >= FFortniteMainBranchObjectVersion::SkeletalMeshPolygonWireframe;
	
#else
	// Client builds will never see wireframe data.
	return false;
#endif
}


void FSkelMeshRenderSection::SerializeArray(FArchive& Ar, TArray<FSkelMeshRenderSection>& Sections, const FSkelMeshRenderSectionSerializeParams& Params)
{
	Sections.CountBytes(Ar);

	int32 NumSections = Ar.IsLoading() ? 0 : Sections.Num();
	Ar << NumSections;

	if (Ar.IsLoading())
	{
		if (Ar.IsError() || NumSections < 0)
		{
			Ar.SetError();
			return;
		}

		Sections.Empty(NumSections);
		for (int32 SectionIndex = 0; SectionIndex < NumSections; ++SectionIndex)
		{
			Sections.Emplace_GetRef().Serialize(Ar, Params);
		}
	}
	else
	{
		for (FSkelMeshRenderSection& Section : Sections)
		{
			Section.Serialize(Ar, Params);
		}
	}
}

void FSkelMeshRenderSection::Serialize(FArchive& Ar, const FSkelMeshRenderSectionSerializeParams& Params)
{
	// Class-specific strip flags for serialized data.
	constexpr uint8 DuplicatedVertices = 1u << 0;
	
	Ar.UsingCustomVersion(FUE5MainStreamObjectVersion::GUID);
	Ar.UsingCustomVersion(FRecomputeTangentCustomVersion::GUID);
	Ar.UsingCustomVersion(FUE5ReleaseStreamObjectVersion::GUID);
	Ar.UsingCustomVersion(FFortniteMainBranchObjectVersion::GUID);

	// Strip DuplicatedVerticesBuffer from cook if it won't be needed.
	uint8 ClassDataStripFlags = 0;
#if WITH_EDITOR
	if (Ar.IsCooking() && !(Params.bCookDuplicatedVertices && (bRecomputeTangent || Params.bCookDuplicatedVerticesForAllSections)))
	{
		ClassDataStripFlags |= DuplicatedVertices;
	}
#endif

	// When data is cooked for server platform some of the
	// variables are not serialized so that they're always
	// set to their initial values (for safety)
	FStripDataFlags StripFlags(Ar, ClassDataStripFlags);

	Ar << MaterialIndex;
	Ar << BaseIndex;
	Ar << NumTriangles;

	if (ShouldSerializeWireframeData(Ar, StripFlags, Params))
	{
#if WITH_EDITOR
		Ar << WireframeBaseIndex;
		Ar << NumWireLines;
#else
		//  We should never see wireframe data in client/server builds.
		checkNoEntry();
#endif
	}

	Ar << bRecomputeTangent;
	if (Ar.CustomVer(FRecomputeTangentCustomVersion::GUID) >= FRecomputeTangentCustomVersion::RecomputeTangentVertexColorMask)
	{
		Ar << RecomputeTangentsVertexMaskChannel;
	}
	else
	{
		// Our default is not to use vertex color as mask
		RecomputeTangentsVertexMaskChannel = ESkinVertexColorChannel::None;
	}
	Ar << bCastShadow;
	if (Ar.CustomVer(FUE5MainStreamObjectVersion::GUID) >= FUE5MainStreamObjectVersion::SkelMeshSectionVisibleInRayTracingFlagAdded)
	{
		Ar << bVisibleInRayTracing;
	}
	else
	{
		// default is to be visible in ray tracing - which is consistent with behaviour before adding this member
		bVisibleInRayTracing = true;
	}
	Ar << BaseVertexIndex;

	if (Ar.CustomVer(FUE5ReleaseStreamObjectVersion::GUID) < FUE5ReleaseStreamObjectVersion::AddClothMappingLODBias)
	{
		constexpr int32 ClothLODBias = 0;  // There isn't any cloth LOD bias prior to this version
		ClothMappingDataLODs.SetNum(1);
		Ar << ClothMappingDataLODs[ClothLODBias];
	}
	else
	{
		Ar << ClothMappingDataLODs;
	}

	Ar << BoneMap;
	Ar << NumVertices;

	if (Ar.CustomVer(FUE5MainStreamObjectVersion::GUID) >= FUE5MainStreamObjectVersion::SkeletalMeshUnifiedBoneMap)
	{
		constexpr uint32 UnifiedBoneMapBit = 1u << 31;
		uint32 PackedBits = MaxBoneInfluences | (bUnifiedBoneMap ? UnifiedBoneMapBit : 0);
		Ar << PackedBits;
		bUnifiedBoneMap = (PackedBits & UnifiedBoneMapBit) != 0;
		MaxBoneInfluences = (PackedBits & ~UnifiedBoneMapBit);
	}
	else
	{
		Ar << MaxBoneInfluences;
		bUnifiedBoneMap = false;
	}

	Ar << CorrespondClothAssetIndex;
	Ar << ClothingData;
	if (!StripFlags.IsClassDataStripped(DuplicatedVertices))
	{
		Ar << DuplicatedVerticesBuffer;
	}
	Ar << bDisabled;
}

void FSkeletalMeshLODRenderData::InitMorphResources()
{
	if (FMorphTargetVertexInfoBuffers::IsGPUMorphTargetsEnabled(GMaxRHIShaderPlatform)
		&& !MorphTargetVertexInfoBuffers.IsRHIInitialized()
		&& MorphTargetVertexInfoBuffers.IsMorphCPUDataValid()
		&& MorphTargetVertexInfoBuffers.NumTotalBatches > 0)
	{
		// The morph target could have been loaded prior but gets streamed in again, so we have to release the resources here, otherwise
		// FRenderResource::InitResource does nothing and leaves IsRHIInitialized() as false, which results in no morphs appearing. 
		if (MorphTargetVertexInfoBuffers.IsInitialized())
		{
			BeginReleaseResource(&MorphTargetVertexInfoBuffers, &UE::RenderCommandPipe::SkeletalMesh);
		}
		BeginInitResource(&MorphTargetVertexInfoBuffers, &UE::RenderCommandPipe::SkeletalMesh);
	}
}

bool FSkeletalMeshLODRenderData::HasMorphTargetData(int32 MorphIndex) const
{
	if (MorphIndex < 0)
	{
		return false;
	}
	if (MorphTargetMetadata.IsValidIndex(MorphIndex) && MorphTargetMetadata[MorphIndex].NumDeltas > 0)
	{
		return true;
	}
	if (static_cast<uint32>(MorphIndex) < MorphTargetVertexInfoBuffers.GetNumMorphs())
	{
		return MorphTargetVertexInfoBuffers.GetNumBatches(static_cast<uint32>(MorphIndex)) > 0;
	}
	return false;
}

FMorphTargetDeltaIterator FSkeletalMeshLODRenderData::GetMorphTargetDeltaIterator(int32 MorphIndex) const
{
	if (MorphIndex < 0)
	{
		return FMorphTargetDeltaIterator();
	}
	// SM5 buffers keep masked tangents matching GPU recomputation; mobile cooks retain all tangents.
	return FMorphTargetDeltaIterator(MorphTargetVertexInfoBuffers, static_cast<uint32>(MorphIndex));
}

#if WITH_EDITOR
void FSkeletalMeshLODRenderData::SyncMorphTargetMetadata(TConstArrayView<const FMorphTargetLODModel*> MorphTargets)
{
	MorphTargetMetadata.Reset();
	MorphTargetMetadata.SetNum(MorphTargets.Num());
	for (int32 MorphIndex = 0; MorphIndex < MorphTargets.Num(); ++MorphIndex)
	{
		if (const FMorphTargetLODModel* MorphTarget = MorphTargets[MorphIndex])
		{
			MorphTargetMetadata[MorphIndex].SectionIndices = MorphTarget->SectionIndices;
			MorphTargetMetadata[MorphIndex].NumDeltas = MorphTarget->Vertices.Num();
		}
	}
}
#endif

void FSkeletalMeshLODRenderData::InitResources(bool bNeedsVertexColors, int32 LODIndex, FName OwnerName, FName DebugName)
{
	if (bStreamedDataInlined)
	{
		IncrementMemoryStats(bNeedsVertexColors);
	}

	MultiSizeIndexContainer.SetOwnerName(OwnerName);
	MultiSizeIndexContainer.InitResources();

#if WITH_EDITOR
	MultiSizeWireframeIndexContainer.SetOwnerName(OwnerName);
	MultiSizeWireframeIndexContainer.InitResources();
#endif
	
	BeginInitResource(OwnerName, &StaticVertexBuffers.PositionVertexBuffer, &UE::RenderCommandPipe::SkeletalMesh);
	BeginInitResource(OwnerName, &StaticVertexBuffers.StaticMeshVertexBuffer, &UE::RenderCommandPipe::SkeletalMesh);

	SkinWeightVertexBuffer.SetOwnerName(OwnerName);
	SkinWeightVertexBuffer.BeginInitResources();

	if (bNeedsVertexColors)
	{
		// Only init the color buffer if the mesh has vertex colors
		BeginInitResource(OwnerName, &StaticVertexBuffers.ColorVertexBuffer, &UE::RenderCommandPipe::SkeletalMesh);
	}

	if (ClothVertexBuffer.GetNumVertices() > 0)
	{
		// Only init the clothing buffer if the mesh has clothing data
		BeginInitResource(OwnerName, &ClothVertexBuffer, &UE::RenderCommandPipe::SkeletalMesh);
	}

	// If we have duplicate vertex data then initialize them
	for (FSkelMeshRenderSection& RenderSection : RenderSections)
	{
		if(RenderSection.DuplicatedVerticesBuffer.DupVertData.Num())
		{
			// No need to discard CPU data in cooked builds as bNeedsCPUAccess is false (see FDuplicatedVerticesBuffer constructor), 
			// so it'd be auto-discarded after the RHI has copied the resource data. Keep CPU data when in the editor for geometry operations.
			BeginInitResource(OwnerName, &RenderSection.DuplicatedVerticesBuffer, &UE::RenderCommandPipe::SkeletalMesh);
		}
	}

	if (FMorphTargetVertexInfoBuffers::IsGPUMorphTargetsEnabled(GMaxRHIShaderPlatform)
		&& !MorphTargetVertexInfoBuffers.IsRHIInitialized()
		&& MorphTargetVertexInfoBuffers.IsMorphCPUDataValid()
		&& MorphTargetVertexInfoBuffers.NumTotalBatches > 0)
	{
		BeginInitResource(OwnerName, &MorphTargetVertexInfoBuffers, &UE::RenderCommandPipe::SkeletalMesh);
	}

	VertexAttributeBuffers.InitResources();
	
	BeginInitResource(OwnerName, &HalfEdgeBuffer, &UE::RenderCommandPipe::SkeletalMesh);

#if RHI_RAYTRACING
	if (IsRayTracingAllowed())
	{
		if (SourceRayTracingGeometry.RawDataHeader.IsValid())
		{
			uint32 TrianglesCount = 0;

			TArray<FRayTracingGeometrySegment> GeometrySections;
			GeometrySections.Reserve(RenderSections.Num());

			for (const FSkelMeshRenderSection& Section : RenderSections)
			{
				FRayTracingGeometrySegment Segment;
				Segment.FirstPrimitive = Section.BaseIndex / 3;
				Segment.NumPrimitives = Section.NumTriangles;
				Segment.bEnabled = !Section.bDisabled && Section.bVisibleInRayTracing;
				GeometrySections.Add(Segment);

				TrianglesCount += Section.NumTriangles;
			}

			FRayTracingGeometryInitializer Initializer;
			Initializer.DebugName = DebugName;
			Initializer.OwnerName = OwnerName;
			Initializer.bTemplate = true;
			Initializer.TotalPrimitiveCount = TrianglesCount;
			Initializer.Segments = GeometrySections;

			SourceRayTracingGeometry.SetInitializer(Initializer);

			SourceRayTracingGeometry.LODIndex = LODIndex;

			BeginInitResource(OwnerName, &SourceRayTracingGeometry, &UE::RenderCommandPipe::SkeletalMesh);
		}
	}
#endif
}

void FSkeletalMeshLODRenderData::ReleaseResources()
{
	DecrementMemoryStats();

	MultiSizeIndexContainer.ReleaseResources();
#if WITH_EDITOR
	MultiSizeWireframeIndexContainer.ReleaseResources();
#endif
	
	BeginReleaseResource(&StaticVertexBuffers.PositionVertexBuffer, &UE::RenderCommandPipe::SkeletalMesh);
	BeginReleaseResource(&StaticVertexBuffers.StaticMeshVertexBuffer, &UE::RenderCommandPipe::SkeletalMesh);
	SkinWeightVertexBuffer.BeginReleaseResources();
	BeginReleaseResource(&StaticVertexBuffers.ColorVertexBuffer, &UE::RenderCommandPipe::SkeletalMesh);
	BeginReleaseResource(&ClothVertexBuffer, &UE::RenderCommandPipe::SkeletalMesh);
	for (FSkelMeshRenderSection& RenderSection : RenderSections)
	{
		BeginReleaseResource(&RenderSection.DuplicatedVerticesBuffer, &UE::RenderCommandPipe::SkeletalMesh);
	}
	BeginReleaseResource(&MorphTargetVertexInfoBuffers, &UE::RenderCommandPipe::SkeletalMesh);

	DEC_DWORD_STAT_BY(STAT_SkeletalMeshVertexMemory, SkinWeightProfilesData.GetResourcesSize());
	SkinWeightProfilesData.ReleaseResources();

	VertexAttributeBuffers.ReleaseResources();
	
	BeginReleaseResource(&HalfEdgeBuffer, &UE::RenderCommandPipe::SkeletalMesh);
	
#if RHI_RAYTRACING
	if (IsRayTracingAllowed())
	{
		BeginReleaseResource(&SourceRayTracingGeometry, &UE::RenderCommandPipe::SkeletalMesh);
		BeginReleaseResource(&StaticRayTracingGeometry, &UE::RenderCommandPipe::SkeletalMesh);
	}
#endif
}

void FSkeletalMeshLODRenderData::IncrementMemoryStats(bool bNeedsVertexColors)
{
	INC_DWORD_STAT_BY(STAT_SkeletalMeshIndexMemory, MultiSizeIndexContainer.IsIndexBufferValid() ? (MultiSizeIndexContainer.GetIndexBuffer()->Num() * MultiSizeIndexContainer.GetDataTypeSize()) : 0);
#if WITH_EDITOR
	INC_DWORD_STAT_BY(STAT_SkeletalMeshIndexMemory, MultiSizeWireframeIndexContainer.IsIndexBufferValid() ? (MultiSizeWireframeIndexContainer.GetIndexBuffer()->Num() * MultiSizeWireframeIndexContainer.GetDataTypeSize()) : 0);
#endif
	INC_DWORD_STAT_BY(STAT_SkeletalMeshVertexMemory, StaticVertexBuffers.PositionVertexBuffer.GetStride() * StaticVertexBuffers.PositionVertexBuffer.GetNumVertices());
	INC_DWORD_STAT_BY(STAT_SkeletalMeshVertexMemory, StaticVertexBuffers.StaticMeshVertexBuffer.GetResourceSize());
	INC_DWORD_STAT_BY(STAT_SkeletalMeshVertexMemory, SkinWeightVertexBuffer.GetVertexDataSize());

	if (bNeedsVertexColors)
	{
		INC_DWORD_STAT_BY(STAT_SkeletalMeshVertexMemory, StaticVertexBuffers.ColorVertexBuffer.GetAllocatedSize());
	}

	if (ClothVertexBuffer.GetNumVertices() > 0)
	{
		INC_DWORD_STAT_BY(STAT_SkeletalMeshVertexMemory, ClothVertexBuffer.GetVertexDataSize());
	}
}

void FSkeletalMeshLODRenderData::DecrementMemoryStats()
{
	DEC_DWORD_STAT_BY(STAT_SkeletalMeshIndexMemory, MultiSizeIndexContainer.IsIndexBufferValid() ? (MultiSizeIndexContainer.GetIndexBuffer()->Num() * MultiSizeIndexContainer.GetDataTypeSize()) : 0);
#if WITH_EDITOR
	DEC_DWORD_STAT_BY(STAT_SkeletalMeshIndexMemory, MultiSizeWireframeIndexContainer.IsIndexBufferValid() ? (MultiSizeWireframeIndexContainer.GetIndexBuffer()->Num() * MultiSizeWireframeIndexContainer.GetDataTypeSize()) : 0);
#endif
	DEC_DWORD_STAT_BY(STAT_SkeletalMeshVertexMemory, StaticVertexBuffers.PositionVertexBuffer.GetStride() * StaticVertexBuffers.PositionVertexBuffer.GetNumVertices());
	DEC_DWORD_STAT_BY(STAT_SkeletalMeshVertexMemory, StaticVertexBuffers.StaticMeshVertexBuffer.GetResourceSize());

	DEC_DWORD_STAT_BY(STAT_SkeletalMeshVertexMemory, SkinWeightVertexBuffer.GetVertexDataSize());
	DEC_DWORD_STAT_BY(STAT_SkeletalMeshVertexMemory, StaticVertexBuffers.ColorVertexBuffer.GetAllocatedSize());
	DEC_DWORD_STAT_BY(STAT_SkeletalMeshVertexMemory, ClothVertexBuffer.GetVertexDataSize());
}

void FSkeletalMeshLODRenderData::ReleaseCPUResources(bool bForStreaming)
{
	if (!GIsEditor && !IsRunningCommandlet())
	{
		if (MultiSizeIndexContainer.IsIndexBufferValid())
		{
			MultiSizeIndexContainer.GetIndexBuffer()->Empty();
		}
#if WITH_EDITOR
		if (MultiSizeWireframeIndexContainer.IsIndexBufferValid())
		{
			MultiSizeWireframeIndexContainer.GetIndexBuffer()->Empty();
		}
#endif

		SkinWeightVertexBuffer.CleanUp();
		StaticVertexBuffers.PositionVertexBuffer.CleanUp();
		StaticVertexBuffers.StaticMeshVertexBuffer.CleanUp();

		if (bForStreaming)
		{
			ClothVertexBuffer.CleanUp();
			StaticVertexBuffers.ColorVertexBuffer.CleanUp();
			SkinWeightProfilesData.ReleaseCPUResources();
			VertexAttributeBuffers.CleanUp();
			HalfEdgeBuffer.CleanUp();
			MorphTargetVertexInfoBuffers.ResetCPUData();
		}
	}
}


void FSkeletalMeshLODRenderData::GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize) const
{
	if (MultiSizeIndexContainer.IsIndexBufferValid())
	{
		if (const FRawStaticIndexBuffer16or32Interface* IndexBuffer = MultiSizeIndexContainer.GetIndexBuffer())
		{
			CumulativeResourceSize.AddUnknownMemoryBytes(TEXT("IndexBuffer"), IndexBuffer->GetResourceDataSize());
		}
	}
#if WITH_EDITOR
	if (MultiSizeWireframeIndexContainer.IsIndexBufferValid())
	{
		if (const FRawStaticIndexBuffer16or32Interface* IndexBuffer = MultiSizeWireframeIndexContainer.GetIndexBuffer())
		{
			CumulativeResourceSize.AddUnknownMemoryBytes(TEXT("WireframeIndexBuffer"), IndexBuffer->GetResourceDataSize());
		}
	}
#endif

	CumulativeResourceSize.AddUnknownMemoryBytes(TEXT("PositionVertexBuffer"), StaticVertexBuffers.PositionVertexBuffer.GetNumVertices() * StaticVertexBuffers.PositionVertexBuffer.GetStride());
	CumulativeResourceSize.AddUnknownMemoryBytes(TEXT("TexcoordBuffer and TangentBuffer"), StaticVertexBuffers.StaticMeshVertexBuffer.GetResourceSize());
	CumulativeResourceSize.AddUnknownMemoryBytes(TEXT("SkinWeightVertexBuffer"), SkinWeightVertexBuffer.GetVertexDataSize());
	CumulativeResourceSize.AddUnknownMemoryBytes(TEXT("ColorVertexBuffer"), StaticVertexBuffers.ColorVertexBuffer.GetAllocatedSize());
	CumulativeResourceSize.AddUnknownMemoryBytes(TEXT("ClothVertexBuffer"), ClothVertexBuffer.GetVertexDataSize());
	CumulativeResourceSize.AddUnknownMemoryBytes(TEXT("SkinWeightProfilesData"), SkinWeightProfilesData.GetResourcesSize());
	CumulativeResourceSize.AddUnknownMemoryBytes(TEXT("VertexAttributeData"), VertexAttributeBuffers.GetResourceSize());
	CumulativeResourceSize.AddUnknownMemoryBytes(TEXT("HalfEdgeBuffer"), HalfEdgeBuffer.GetResourceSize());
	SIZE_T MorphMetadataSize = MorphTargetMetadata.GetAllocatedSize();
	for (const FMorphTargetLODRenderMetadata& MetadataEntry : MorphTargetMetadata)
	{
		MorphMetadataSize += MetadataEntry.SectionIndices.GetAllocatedSize();
	}
	CumulativeResourceSize.AddUnknownMemoryBytes(TEXT("MorphTargetVertexInfoBuffers"), MorphTargetVertexInfoBuffers.GetResourceSize() + MorphMetadataSize);
}

SIZE_T FSkeletalMeshLODRenderData::GetCPUAccessMemoryOverhead() const
{
	SIZE_T Result = 0;

	if (MultiSizeIndexContainer.IsIndexBufferValid())
	{
		const FRawStaticIndexBuffer16or32Interface* IndexBuffer = MultiSizeIndexContainer.GetIndexBuffer();
		Result += IndexBuffer && IndexBuffer->GetNeedsCPUAccess() ? IndexBuffer->GetResourceDataSize() : 0;
	}
#if WITH_EDITOR
	if (MultiSizeWireframeIndexContainer.IsIndexBufferValid())
	{
		const FRawStaticIndexBuffer16or32Interface* IndexBuffer = MultiSizeWireframeIndexContainer.GetIndexBuffer();
		Result += IndexBuffer && IndexBuffer->GetNeedsCPUAccess() ? IndexBuffer->GetResourceDataSize() : 0;
	}
#endif
	
	Result += StaticVertexBuffers.StaticMeshVertexBuffer.GetAllowCPUAccess() ? StaticVertexBuffers.StaticMeshVertexBuffer.GetResourceSize() : 0;
	Result += StaticVertexBuffers.PositionVertexBuffer.GetAllowCPUAccess() ? StaticVertexBuffers.PositionVertexBuffer.GetNumVertices() * StaticVertexBuffers.PositionVertexBuffer.GetStride() : 0;
	Result += StaticVertexBuffers.ColorVertexBuffer.GetAllowCPUAccess() ? StaticVertexBuffers.ColorVertexBuffer.GetAllocatedSize() : 0;
	Result += SkinWeightVertexBuffer.GetNeedsCPUAccess() ? SkinWeightVertexBuffer.GetVertexDataSize() : 0;
	Result += ClothVertexBuffer.GetVertexDataSize();
	Result += SkinWeightProfilesData.GetCPUAccessMemoryOverhead();
	Result += MorphTargetVertexInfoBuffers.GetAllowCPUAccess() ? MorphTargetVertexInfoBuffers.GetMorphDataSizeInBytes() : 0;
	return Result;
}

uint8 FSkeletalMeshLODRenderData::GenerateClassStripFlags(bool bStripMinLodData)
{
	return bStripMinLodData ? CDSF_MinLodData : 0;
}

class FSkeletalMeshLODSizeCounter : public FArchive
{
public:
	FSkeletalMeshLODSizeCounter()
		: Size(0)
	{
		SetIsSaving(true);
		SetIsPersistent(true);
		ArIsCountingMemory = true;
	}

	virtual void Serialize(void*, int64 Length) final override
	{
		Size += Length;
	}

	virtual int64 TotalSize() final override
	{
		return Size;
	}

private:
	int64 Size;
};

namespace SkeletalMeshResourceNames
{
	static const FName MultiSizeIndexContainerName("FSkeletalMeshLODRenderData.MultiSizeIndexContainer");
	static const FName MultiSizeWireframeIndexContainerName("FSkeletalMeshLODRenderData.MultiSizeWireframeIndexContainer");
	static const FName StaticPositionVertexBufferName("FSkeletalMeshLODRenderData.StaticVertexBuffers.PositionVertexBuffer");
	static const FName StaticMeshVertexBufferName("FSkeletalMeshLODRenderData.StaticVertexBuffers.StaticMeshVertexBuffer");
	static const FName StaticColorVertexBufferName("FSkeletalMeshLODRenderData.StaticVertexBuffers.ColorVertexBuffer");
	static const FName ClothVertexBufferName("FSkeletalMeshLODRenderData.ClothVertexBuffer");
	static const FName SourceRayTracingGeometryName("FSkeletalMeshLODRenderData.SourceRayTracingGeometry");
	static const FName MorphTargetVertexInfoBuffersName("FSkeletalMeshLODRenderData.MorphTargetVertexInfoBuffers");
	static const FName HalfEdgeBufferName("FSkeletalMeshLODRenderData.HalfEdgeBuffer");
} // SkeletalMeshResourceNames

void FSkeletalMeshLODRenderData::SerializeStreamedData(FArchive& Ar, const FSkeletalMeshLODSerializeParams& Params, TFunctionRef<void(FSkinWeightProfilesData&)> OnSkinWeightProfilesLoaded)
{
	const bool bNeedsCPUAccess = Params.bNeedsCPUAccess;

	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	UE::TScopeLock Lock(RenderDataMutex);
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
	
	Ar.UsingCustomVersion(FUE5SpecialProjectStreamObjectVersion::GUID);
	Ar.UsingCustomVersion(FUE5ReleaseStreamObjectVersion::GUID);
	Ar.UsingCustomVersion(FFortniteMainBranchObjectVersion::GUID);
	
	FStripDataFlags StripFlags(Ar, Params.ClassDataStripFlags);

	MultiSizeIndexContainer.Serialize(Ar, bNeedsCPUAccess);
	MultiSizeIndexContainer.GetIndexBuffer()->SetResourceName(SkeletalMeshResourceNames::MultiSizeIndexContainerName);

	if (ShouldSerializeWireframeData(Ar, StripFlags, Params.Sections))
	{
#if WITH_EDITOR
		bool bIndexBufferIsValid = MultiSizeWireframeIndexContainer.IsIndexBufferValid();
		
		// If the wireframe data is not valid, because the mesh is fully triangulated, the wireframe index buffer is invalid, even though
		// we want to serialize it. So we store a validity flag instead and only save/load if the buffer is valid.
		Ar << bIndexBufferIsValid;
		
		if (bIndexBufferIsValid)
		{
			MultiSizeWireframeIndexContainer.Serialize(Ar, bNeedsCPUAccess);
		}
		else if (Ar.IsLoading())
		{
			// Clear out any previous index buffer to ensure the render proxy understands to use the triangles' index buffer to 
			// display wireframe instead.
			MultiSizeWireframeIndexContainer = FMultiSizeIndexContainer();
		}
		
		if (MultiSizeWireframeIndexContainer.IsIndexBufferValid())
		{
			MultiSizeWireframeIndexContainer.GetIndexBuffer()->SetResourceName(SkeletalMeshResourceNames::MultiSizeWireframeIndexContainerName);
		}
#else
		//  We should never see wireframe data in client/server builds.
		checkNoEntry();
#endif
	}
	
	if (Ar.IsLoading())
	{
		SkinWeightVertexBuffer.SetNeedsCPUAccess(bNeedsCPUAccess);
	}

	StaticVertexBuffers.PositionVertexBuffer.Serialize(Ar, bNeedsCPUAccess);
	StaticVertexBuffers.PositionVertexBuffer.SetResourceName(SkeletalMeshResourceNames::StaticPositionVertexBufferName);
	StaticVertexBuffers.StaticMeshVertexBuffer.Serialize(Ar, bNeedsCPUAccess);
	StaticVertexBuffers.StaticMeshVertexBuffer.SetResourceName(SkeletalMeshResourceNames::StaticMeshVertexBufferName);
	Ar << SkinWeightVertexBuffer;

	if (Params.bHasVertexColors)
	{
		StaticVertexBuffers.ColorVertexBuffer.Serialize(Ar, bNeedsCPUAccess);
		StaticVertexBuffers.ColorVertexBuffer.SetResourceName(SkeletalMeshResourceNames::StaticColorVertexBufferName);
	}

	if (Ar.IsLoading() && Ar.CustomVer(FUE5ReleaseStreamObjectVersion::GUID) < FUE5ReleaseStreamObjectVersion::RemovingTessellation && !StripFlags.IsClassDataStripped(CDSF_AdjacencyData_DEPRECATED))
	{
		FMultiSizeIndexContainer AdjacencyMultiSizeIndexContainer;
		AdjacencyMultiSizeIndexContainer.Serialize(Ar, bNeedsCPUAccess);
	}

	if (HasClothData())
	{
		Ar << ClothVertexBuffer;
		ClothVertexBuffer.SetResourceName(SkeletalMeshResourceNames::ClothVertexBufferName);
	}

	Ar << SkinWeightProfilesData;
	SkinWeightProfilesData.Init(&SkinWeightVertexBuffer);

	if (Ar.IsLoading() && !Ar.IsError())
	{
		OnSkinWeightProfilesLoaded(SkinWeightProfilesData);
	}

	Ar << SourceRayTracingGeometry.RawDataHeader;
	SourceRayTracingGeometry.RawData.BulkSerialize(Ar);
	SourceRayTracingGeometry.SetResourceName(SkeletalMeshResourceNames::SourceRayTracingGeometryName);

	if (Ar.IsLoading() && RayTracing::ShouldForceRuntimeBLAS())
	{
		SourceRayTracingGeometry.RawDataHeader = FRayTracingGeometryOfflineDataHeader();
		SourceRayTracingGeometry.RawData.Discard();
	}

	bool bSerializeCompressedMorphTargets = false;
	if (Ar.IsSaving())
	{
#if WITH_EDITOR
		bSerializeCompressedMorphTargets = Params.bSaveMorphTargets;
#else
		bSerializeCompressedMorphTargets = MorphTargetVertexInfoBuffers.IsMorphResourcesInitialized()
			&& MorphTargetVertexInfoBuffers.IsMorphCPUDataValid();
#endif
	}

	if(Ar.CustomVer(FUE5SpecialProjectStreamObjectVersion::GUID) >= FUE5SpecialProjectStreamObjectVersion::SerializeSkeletalMeshMorphTargetRenderData)
	{
		Ar << bSerializeCompressedMorphTargets;

		if (bSerializeCompressedMorphTargets)
		{
#if WITH_EDITOR
			if (Ar.IsSaving())
			{
				FMorphTargetVertexInfoBuffers LocalMorphTargetVertexInfoBuffers;
				FMorphTargetVertexInfoBuffers* TargetMorphTargetVertexInfoBuffers = nullptr;
				auto BuildMorphTargets = [this, &Params](FMorphTargetVertexInfoBuffers& OutBuffers)
				{
					OutBuffers.SetEmptyMorphCPUDataOnInitRHI(false);
					OutBuffers.InitMorphResourcesStreaming(
						Params.MorphTargetShaderPlatform,
						UE::MorphTargetBuild::GetVertexRanges(RenderSections),
						Params.MorphTargets,
						StaticVertexBuffers.StaticMeshVertexBuffer.GetNumVertices(),
						Params.MorphTargetPositionErrorTolerance,
						Params.bSaveCPUMorphTangents);
				};

				if (Params.bSaveCPUMorphTangents)
				{
					if (MorphTargetVertexInfoBuffers.IsMorphResourcesInitialized()
						&& MorphTargetVertexInfoBuffers.IsMorphCPUDataValid()
						&& !MorphTargetVertexInfoBuffers.IsRHIInitialized()
						&& MorphTargetVertexInfoBuffers.HasCookedCPUMorphTangentsForShaderPlatform(Params.MorphTargetShaderPlatform))
					{
						TargetMorphTargetVertexInfoBuffers = &MorphTargetVertexInfoBuffers;
					}
					else
					{
						TargetMorphTargetVertexInfoBuffers = &LocalMorphTargetVertexInfoBuffers;
						BuildMorphTargets(*TargetMorphTargetVertexInfoBuffers);
						check(TargetMorphTargetVertexInfoBuffers->IsMorphCPUDataValid());
					}
				}
				else if (!MorphTargetVertexInfoBuffers.IsMorphResourcesInitialized())
				{
					TargetMorphTargetVertexInfoBuffers = &MorphTargetVertexInfoBuffers;
					BuildMorphTargets(*TargetMorphTargetVertexInfoBuffers);
				}
				else if (MorphTargetVertexInfoBuffers.IsMorphCPUDataValid() && !MorphTargetVertexInfoBuffers.IsRHIInitialized())
				{
					TargetMorphTargetVertexInfoBuffers = &MorphTargetVertexInfoBuffers;
					check(TargetMorphTargetVertexInfoBuffers->IsMorphCPUDataValid());
				}
				else
				{
					// Fallback for when the RHI data has already been created.  Create a local version of the morph data, and serialize that
					TargetMorphTargetVertexInfoBuffers = &LocalMorphTargetVertexInfoBuffers;
					BuildMorphTargets(*TargetMorphTargetVertexInfoBuffers);
					check(TargetMorphTargetVertexInfoBuffers->IsMorphCPUDataValid());
				}

				Ar << *TargetMorphTargetVertexInfoBuffers;
			}
			else
#endif
			{
				if (Ar.IsSaving())
				{
					Ar << MorphTargetVertexInfoBuffers;
				}
				else
				{
#if WITH_EDITOR
					const bool bKeepCPUMorphData = true;
#else
					const bool bKeepCPUMorphData = bNeedsCPUAccess || !FMorphTargetVertexInfoBuffers::IsGPUMorphTargetsEnabled(GMaxRHIShaderPlatform);
#endif
					MorphTargetVertexInfoBuffers.SetEmptyMorphCPUDataOnInitRHI(!bKeepCPUMorphData);
					Ar << MorphTargetVertexInfoBuffers;
					MorphTargetVertexInfoBuffers.SetResourceName(SkeletalMeshResourceNames::MorphTargetVertexInfoBuffersName);

#if DO_CHECK
					const float ExpectedPositionPrecision = UE::MorphTargetVertexCodec::ComputePositionPrecision(Params.MorphTargetPositionErrorTolerance);
					checkf(FMath::IsNearlyEqualByULP(ExpectedPositionPrecision, MorphTargetVertexInfoBuffers.GetPositionPrecision()), TEXT("Morph target render data position tollerance in the LOD info (%f) for the skeleton %s does not match the expected tolerance (%f)."),
						MorphTargetVertexInfoBuffers.GetPositionPrecision(), *Params.OwnerName.ToString(), ExpectedPositionPrecision);
#endif
				}
			}
		}
	}
	if (Ar.CustomVer(FUE5MainStreamObjectVersion::GUID) >= FUE5MainStreamObjectVersion::SkeletalVertexAttributes)
	{
		Ar << VertexAttributeBuffers;
	}
	
	if (Ar.CustomVer(FFortniteMainBranchObjectVersion::GUID) >= FFortniteMainBranchObjectVersion::SkeletalHalfEdgeData)
	{
		uint8 ClassStripFlag = 0;
		const uint8 MeshDeformerStripFlag = 1;
#if WITH_EDITOR
		if (Ar.IsCooking() && !Params.bCookHalfEdgeBuffer)
		{
			ClassStripFlag |= MeshDeformerStripFlag;
		}
#endif

		FStripDataFlags MeshDeformerStripFlags(Ar, ClassStripFlag);
		
		if (!MeshDeformerStripFlags.IsClassDataStripped(MeshDeformerStripFlag))
		{
			Ar << HalfEdgeBuffer;
			HalfEdgeBuffer.SetResourceName(SkeletalMeshResourceNames::HalfEdgeBufferName);
		}
	}
	
}

void FSkeletalMeshLODRenderData::SerializeAvailabilityInfo(FArchive& Ar, const FStripDataFlags& StripFlags, const FSkeletalMeshLODSerializeParams& Params)
{
	const bool bNeedsCPUAccess = Params.bNeedsCPUAccess;
	const bool bAdjacencyDataStripped = StripFlags.IsClassDataStripped(CDSF_AdjacencyData_DEPRECATED);
	
	Ar.UsingCustomVersion(FUE5ReleaseStreamObjectVersion::GUID);
	Ar.UsingCustomVersion(FFortniteMainBranchObjectVersion::GUID);
	
	MultiSizeIndexContainer.SerializeMetaData(Ar, bNeedsCPUAccess);
	
	if (ShouldSerializeWireframeData(Ar, StripFlags, Params.Sections))
	{
#if WITH_EDITOR
		bool bIndexBufferIsValid = MultiSizeWireframeIndexContainer.IsIndexBufferValid();
		
		// If the wireframe data is not valid, because the mesh is fully triangulated, the wireframe index buffer is invalid, even though
		// we want to serialize it. So we store a validity flag instead and only save/load if the buffer is valid.
		Ar << bIndexBufferIsValid;
		
		if (bIndexBufferIsValid)
		{
			MultiSizeWireframeIndexContainer.SerializeMetaData(Ar, bNeedsCPUAccess);
		}
#else	
		checkNoEntry();
#endif // WITH_EDITOR		
	}
	
	if (Ar.IsLoading() && Ar.CustomVer(FUE5ReleaseStreamObjectVersion::GUID) < FUE5ReleaseStreamObjectVersion::RemovingTessellation && !bAdjacencyDataStripped)
	{
		FMultiSizeIndexContainer AdjacencyMultiSizeIndexContainer;
		AdjacencyMultiSizeIndexContainer.SerializeMetaData(Ar, bNeedsCPUAccess);
	}
	StaticVertexBuffers.StaticMeshVertexBuffer.SerializeMetaData(Ar);
	StaticVertexBuffers.PositionVertexBuffer.SerializeMetaData(Ar);
	StaticVertexBuffers.ColorVertexBuffer.SerializeMetaData(Ar);
	if (Ar.IsLoading())
	{
		SkinWeightVertexBuffer.SetNeedsCPUAccess(bNeedsCPUAccess);
	}
	SkinWeightVertexBuffer.SerializeMetaData(Ar);
	if (HasClothData())
	{
		ClothVertexBuffer.SerializeMetaData(Ar);
	}
	SkinWeightProfilesData.SerializeMetaData(Ar);
	SkinWeightProfilesData.Init(&SkinWeightVertexBuffer);

	{
		Ar << SourceRayTracingGeometry.RawDataHeader;

		if (Ar.IsLoading() && RayTracing::ShouldForceRuntimeBLAS())
		{
			SourceRayTracingGeometry.RawDataHeader = FRayTracingGeometryOfflineDataHeader();
		}
	}
}

void FSkeletalMeshLODRenderData::Serialize(FArchive& Ar, UObject* Owner, int32 Idx, const FSkeletalMeshLODSerializeParams& Params, TFunctionRef<void(FSkinWeightProfilesData&)> OnSkinWeightProfilesLoaded)
{
	DECLARE_SCOPE_CYCLE_COUNTER(TEXT("FSkeletalMeshLODRenderData::Serialize"), STAT_SkeletalMeshLODRenderData_Serialize, STATGROUP_LoadTime);
	Ar.UsingCustomVersion(FFortniteMainBranchObjectVersion::GUID);

	// If we are loading in data, ensure the flag is set to false.
	if (Ar.IsLoading())
	{
		SetIsDataReady(false);
	}

	bool bUsingCookedEditorData = false;
#if WITH_EDITORONLY_DATA
	bUsingCookedEditorData = Owner->GetOutermost()->bIsCookedForEditor;
#endif

	// Actual flags used during serialization
	FStripDataFlags StripFlags(Ar, Params.ClassDataStripFlags);

	bool bIsLODCookedOut = Params.bIsLODCookedOut;
	bool bInlined = Params.bInlined;

	if (Ar.IsSaving() && !Ar.IsCooking() && !!(Ar.GetPortFlags() & PPF_Duplicate))
	{
		// A duplicate keeps the layout of its source, which may have been loaded from cooked data.
		bIsLODCookedOut = false;
		bInlined = bStreamedDataInlined;
		Ar << bIsLODCookedOut;
		Ar << bInlined;
	}
	else
	{
		Ar << bIsLODCookedOut;
		Ar << bInlined;
		bStreamedDataInlined = bInlined;
	}

	if (Ar.IsFilterEditorOnly())
	{
		if (Params.bNeedsCPUAccess)
		{
			UE_LOGF(LogSkeletalMesh, Verbose, "[%ls] Skeletal Mesh is marked for CPU read.", *Params.OwnerName.ToString());
		}
	}

	Ar << RequiredBones;

	if (!StripFlags.IsAudioVisualDataStripped() && !bIsLODCookedOut)
	{
		FSkelMeshRenderSection::SerializeArray(Ar, RenderSections, Params.Sections);
		Ar << ActiveBoneIndices;

		if ((StripFlags.IsEditorDataStripped() || Ar.HasAnyPortFlags(PPF_Duplicate))
			&& Ar.CustomVer(FFortniteMainBranchObjectVersion::GUID) >= FFortniteMainBranchObjectVersion::MorphTargetNonUObjectStorage)
		{
#if WITH_EDITOR
			if (Ar.IsSaving() && MorphTargetMetadata.Num() != Params.MorphTargets.Num())
			{
				SyncMorphTargetMetadata(Params.MorphTargets);
			}
#endif
			Ar << MorphTargetMetadata;
		}

#if WITH_EDITOR
		if (Ar.IsSaving())
		{
			FSkeletalMeshLODSizeCounter LODSizeCounter;
			LODSizeCounter.SetSavePackageData(Ar.GetSavePackageData());
			LODSizeCounter.SetByteSwapping(Ar.IsByteSwapping());
			SerializeStreamedData(LODSizeCounter, Params, OnSkinWeightProfilesLoaded);
			BuffersSize = LODSizeCounter.TotalSize();
		}
#endif
		Ar << BuffersSize;

		if (Ar.IsFilterEditorOnly())
		{
			bool bDiscardBulkData = false;

#if WITH_EDITOR
			if (Ar.IsSaving())
			{
#if UE_ENABLE_BULKDATA_PAYLOAD_TAGGING
				FBulkDataMetaDataScope TaggedMetaData(Ar);
				if (TaggedMetaData.IsActive())
				{
					TaggedMetaData.SetCallback([Idx](TArray<FBulkDataMetaDataScope::FMetaData>& MetaData)
						{
							MetaData.Emplace(TEXT("LodIdx"), LexToString(Idx));
						});
				}
#endif //UE_ENABLE_BULKDATA_PAYLOAD_TAGGING

				bDiscardBulkData = Params.OptionalLODIdx > Params.MaxNumOptionalLODs;

				TArray<uint8> TmpBuff;
				if (!bDiscardBulkData)
				{
					FMemoryWriter MemWriter(TmpBuff, true);
					MemWriter.SetSavePackageData(Ar.GetSavePackageData());
					MemWriter.SetByteSwapping(Ar.IsByteSwapping());
					SerializeStreamedData(MemWriter, Params, OnSkinWeightProfilesLoaded);
				}

				const uint32 OldBulkDataFlags = StreamingBulkData.GetBulkDataFlags();
				StreamingBulkData.ClearBulkDataFlags(0xffffffffu);
				if (TmpBuff.Num() > 0)
				{
					StreamingBulkData.Lock(LOCK_READ_WRITE);
					void* BulkDataMem = StreamingBulkData.Realloc(TmpBuff.Num());
					FMemory::Memcpy(BulkDataMem, TmpBuff.GetData(), TmpBuff.Num());
					StreamingBulkData.Unlock();
				}

				bIsLODOptional = Params.bCookBelowMinLOD;

				const uint32 BulkDataInlineFlags = bInlined ? BULKDATA_ForceInlinePayload | BULKDATA_SingleUse : BULKDATA_Force_NOT_InlinePayload;
				const uint32 BulkDataFlags = (bDiscardBulkData ? 0 : BulkDataInlineFlags)
					| (bIsLODOptional ? BULKDATA_OptionalPayload : 0);

				StreamingBulkData.SetBulkDataFlags(BulkDataFlags);

				StreamingBulkData.Serialize(Ar, Owner, Idx);
				
				StreamingBulkData.ClearBulkDataFlags(0xffffffffu);
				StreamingBulkData.SetBulkDataFlags(OldBulkDataFlags);
			}
			else
#endif
			{
				StreamingBulkData.Serialize(Ar, Owner, Idx, false);
				bIsLODOptional = StreamingBulkData.IsOptional();

				const int64 BulkDataSize = StreamingBulkData.GetBulkDataSize();
				if (BulkDataSize == 0)
				{
					bDiscardBulkData = true;
					BuffersSize = 0;
				}
#if WITH_EDITORONLY_DATA
				else if (bUsingCookedEditorData && Ar.IsLoading())
				{
					// When using cooked data in editor, only the highest (lowest detailed) LOD is cooked inline, while the lower LODs are saved in StreamingBulkData.
					// So here we load StreamingBulkData from disk into TempData, then populate the render data from TempData.
					TArray<uint8> TempData;
					TempData.SetNum(BulkDataSize);
					void* Dest = TempData.GetData();
					StreamingBulkData.GetCopy(&Dest);

					FMemoryReader MemReader(TempData, true);
					MemReader.SetByteSwapping(Ar.IsByteSwapping());
					SerializeStreamedData(MemReader, Params, OnSkinWeightProfilesLoaded);
				}
#endif
			}

			if (!bDiscardBulkData)
			{
				SerializeAvailabilityInfo(Ar, StripFlags, Params);
			}

			if (bInlined && Ar.IsLoading() && StreamingBulkData.GetBulkDataSize() > 0)
			{
				void* Data = StreamingBulkData.Lock(LOCK_READ_ONLY);
				FMemoryReaderView MemReader(MakeMemoryView(Data, StreamingBulkData.GetBulkDataSize()), true);
				MemReader.SetByteSwapping(Ar.IsByteSwapping());
				SerializeStreamedData(MemReader, Params, OnSkinWeightProfilesLoaded);
				StreamingBulkData.Unlock();
			}
		}
		else if (bInlined)
		{
			SerializeStreamedData(Ar, Params, OnSkinWeightProfilesLoaded);
			bIsLODOptional = false;
		}
	}

	if (Ar.IsLoading())
	{
		SetIsDataReady(true);
	}
}

int32 FSkeletalMeshLODRenderData::NumNonClothingSections() const
{
	int32 NumSections = RenderSections.Num();
	int32 Count = 0;

	for (int32 i = 0; i < NumSections; i++)
	{
		const FSkelMeshRenderSection& Section = RenderSections[i];

		// If we have found the start of the clothing section, return that index, since it is equal to the number of non-clothing entries.
		if (!Section.HasClothingData())
		{
			Count++;
		}
	}

	return Count;
}

uint32 FSkeletalMeshLODRenderData::FindSectionIndex(const FSkelMeshRenderSection& Section) const
{
	const FSkelMeshRenderSection* Start = RenderSections.GetData();

	if (Start == nullptr)
	{
		return -1;
	}

	uint32 Ret = &Section - Start;

	if (Ret >= (uint32)RenderSections.Num())
	{
		Ret = -1;
	}

	return Ret;
}

FSkinWeightVertexBuffer* FSkeletalMeshLODRenderData::GetSkinWeightProfileVertexBuffer(const FSkinWeightProfileStack& InProfileStack)
{
	const FSkinWeightProfileStack ProfileStack = InProfileStack.Normalized();
	if (SkinWeightProfilesData.IsStaticOverridden() && ProfileStack != SkinWeightProfilesData.GetDefaultProfileStack() && SkinWeightProfilesData.ShouldEmitOverrideWarning())
	{
		UE_LOGF(LogSkeletalMesh, Error, "Skeletal Mesh has overridden the default Skin Weights buffer during serialization, cannot set any other skin weight profile.");
	}

	if (!SkinWeightProfilesData.HasProfileStack(ProfileStack) && !ProfileStack.IsEmpty())
	{
		const bool bAllowCPU = FSkinWeightProfilesData::AllowCPU();
		const bool bHandleDelayedLoads = FSkinWeightProfilesData::HandleDelayedLoads();
		
		// If we have CPU-side weights available, use them right away.
		if (bAllowCPU &&
			((bHandleDelayedLoads && SkinWeightVertexBuffer.GetDataVertexBuffer()->IsWeightDataValid()) ||
			(!bHandleDelayedLoads && SkinWeightVertexBuffer.GetNeedsCPUAccess())))
		{
			SkinWeightProfilesData.InitialiseProfileBuffer(ProfileStack);
		}
		else
		{	
			using EReadbackStatus = FSkinWeightProfilesData::EReadbackStatus;
			const EReadbackStatus Status = SkinWeightProfilesData.GetReadbackStatus();
			SkinWeightProfilesData.SetPendingProfileStack(ProfileStack);
			if (Status != EReadbackStatus::BufferInitialized)
			{	
				// Even though the skin weight profile buffer has not been created here,
				// the GPU readback work is enqueued here. This function needs to be 
				// pumped until the buffer has been initialized. 
				SkinWeightProfilesData.PumpGPUReadback();

			}
		}
	}

	return SkinWeightProfilesData.GetOverrideBuffer(ProfileStack);
}

int32 FSkeletalMeshLODRenderData::GetTotalFaces() const
{
	int32 TotalFaces = 0;
	for (int32 i = 0; i < RenderSections.Num(); i++)
	{
		TotalFaces += RenderSections[i].NumTriangles;
	}

	return TotalFaces;
}

bool FSkeletalMeshLODRenderData::HasClothData() const
{
	for (int32 SectionIdx = 0; SectionIdx<RenderSections.Num(); SectionIdx++)
	{
		if (RenderSections[SectionIdx].HasClothingData())
		{
			return true;
		}
	}
	return false;
}

void FSkeletalMeshLODRenderData::GetSectionFromVertexIndex(int32 InVertIndex, int32& OutSectionIndex, int32& OutVertIndex) const
{
	OutSectionIndex = 0;
	OutVertIndex = 0;

	int32 VertCount = 0;

	// Iterate over each chunk
	for (int32 SectionCount = 0; SectionCount < RenderSections.Num(); SectionCount++)
	{
		const FSkelMeshRenderSection& Section = RenderSections[SectionCount];
		OutSectionIndex = SectionCount;

		// Is it in Soft vertex range?
		if (InVertIndex < VertCount + Section.GetNumVertices())
		{
			OutVertIndex = InVertIndex - VertCount;
			return;
		}
		VertCount += Section.NumVertices;
	}

	// InVertIndex should always be in some chunk!
	//check(false);
}
