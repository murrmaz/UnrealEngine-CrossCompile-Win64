// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Rendering/SkeletalMeshRenderData.h"
#include "Engine/SkinnedAsset.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/NaniteResources.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAssetAsyncCompileUtils.h"
#include "Engine/SkinnedAssetCommon.h"
#include "EngineLogs.h"
#include "UObject/Package.h"
#include "Rendering/RenderCommandPipes.h"
#include "RayTracingGeometryManagerInterface.h"
#include "Algo/Unique.h"
#include "SkeletalMeshAttributes.h"
#include "SkeletalMeshOperations.h"

#if WITH_EDITORONLY_DATA
#include "DerivedDataCache.h"
#include "DerivedDataRequestOwner.h"
#endif

#if WITH_EDITOR
#include "MeshUtilities.h"
#include "Modules/ModuleManager.h"
#include "ProfilingDebugging/CookStats.h"
#include "Editor/IEditorMeshBuilderProvider.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "RenderingThread.h"
#include "Serialization/LargeMemoryReader.h"
#include "Serialization/LargeMemoryWriter.h"
#include "StaticMeshBuild/IStaticMeshBuildHost.h"

#if ENABLE_COOK_STATS
namespace SkeletalMeshCookStats
{
	static FCookStats::FDDCResourceUsageStats UsageStats;
	static FCookStatsManager::FAutoRegisterCallback RegisterCookStats([](FCookStatsManager::AddStatFuncRef AddStat)
	{
		UsageStats.LogStats(AddStat, TEXT("SkeletalMesh.Usage"), TEXT(""));
	});
}
#endif

extern int32 GStripSkeletalMeshLodsDuringCooking;

#endif // WITH_EDITOR

int32 GSkeletalMeshKeepMobileMinLODSettingOnDesktop = 0;
static FAutoConsoleVariableRef CVarSkeletalMeshKeepMobileMinLODSettingOnDesktop(
	TEXT("r.SkeletalMesh.KeepMobileMinLODSettingOnDesktop"),
	GSkeletalMeshKeepMobileMinLODSettingOnDesktop,
	TEXT("If non-zero, mobile setting for MinLOD will be stored in the cooked data for desktop platforms"));

#if WITH_EDITOR

/** 
 * Utility functions for storing and accessing data that exceeds the usual signed 32bit limits 
 * for data length.
 * We achieve this by splitting the data into multiple chunks that the DDC can handle along with 
 * a header chunk. Then when the data is requested we can load each chunk and reconstruct the 
 * original data.
 */
namespace DDCUtils64Bit
{
	struct FDDCChunkingHeader
	{
		/** Overall size of the data when reconstructed. */
		int64 TotalSize;
		/** The number of chunks that the data was split into. */
		int32 NumChunks;
	};

	/** Fetches the value stored under the legacy cache key. Returns a null buffer on a miss or a zero-length value. */
	FSharedBuffer GetValue(FStringView DerivedDataKey, const UE::FSharedString& Name)
	{
		using namespace UE::DerivedData;
		FSharedBuffer Data;
		FRequestOwner BlockingOwner(EPriority::Blocking);
		GetCache().GetValue({{Name, ConvertLegacyCacheKey(DerivedDataKey)}}, BlockingOwner,
			[&Data](FCacheGetValueResponse&& Response)
			{
				if (Response.Status == EStatus::Ok && Response.Value.GetRawSize() > 0)
				{
					Data = Response.Value.GetData().Decompress();
				}
			});
		BlockingOwner.Wait();
		return Data;
	}

	/** Stores the value under the legacy cache key without waiting for the put to complete. */
	void PutValue(FStringView DerivedDataKey, const UE::FSharedString& Name, FMemoryView Data)
	{
		using namespace UE::DerivedData;
		FRequestOwner AsyncOwner(EPriority::Normal);
		GetCache().PutValue({{Name, ConvertLegacyCacheKey(DerivedDataKey), FValue::Compress(FSharedBuffer::MakeView(Data)), ECachePolicy::Default}}, AsyncOwner);
		AsyncOwner.KeepAlive();
	}

	/** Fetches data stored by Put, either as a single value or as a header and chunks. */
	bool GetSynchronous(const FString& DerivedDataKey, USkinnedAsset* Owner, TArray64<uint8>& OutDerivedData)
	{
		TStringBuilder<512> OwnerPathName;
		Owner->GetPathName(nullptr, OwnerPathName);
		const UE::FSharedString Name(OwnerPathName);

		if (FSharedBuffer Data = GetValue(DerivedDataKey, Name))
		{
			OutDerivedData.Reset(int64(Data.GetSize()));
			OutDerivedData.Append(static_cast<const uint8*>(Data.GetData()), int64(Data.GetSize()));
			return true;
		}
		else
		{
			TStringBuilder<512> HeaderKey;
			HeaderKey << DerivedDataKey << TEXT("Header");

			// Early out if we cannot find the header or that it is the wrong size (in which case we cannot read it)
			const FSharedBuffer HeaderData = GetValue(HeaderKey, Name);
			if (HeaderData.GetSize() != sizeof(FDDCChunkingHeader))
			{
				return false;
			}

			FDDCChunkingHeader Header;
			FMemory::Memcpy(&Header, HeaderData.GetData(), sizeof(FDDCChunkingHeader));
			OutDerivedData.Reserve(Header.TotalSize);

			for (int32 ChunkIndex = 0; ChunkIndex < Header.NumChunks; ChunkIndex++)
			{
				TStringBuilder<512> ChunkKey;
				ChunkKey << DerivedDataKey << TEXT("Chunk") << ChunkIndex;

				const FSharedBuffer ChunkData = GetValue(ChunkKey, Name);
				if (ChunkData.IsNull())
				{
					OutDerivedData.Empty(); // Get rid of any partial results we might have
					return false;
				}

				OutDerivedData.Append(static_cast<const uint8*>(ChunkData.GetData()), int64(ChunkData.GetSize()));
			}

			return true;
		}
	}

	/** Stores data as a single value, or as a header and chunks when it exceeds the signed 32-bit size limit. */
	void Put(const FString& DerivedDataKey, USkinnedAsset* Owner, TArrayView64<const uint8> DerivedData)
	{
		TStringBuilder<512> OwnerPathName;
		Owner->GetPathName(nullptr, OwnerPathName);
		const UE::FSharedString Name(OwnerPathName);

		// We don't use the full 32 bit range as internally the DDC might append info to the end of 
		// the chunk, so we reserve 4kb for this, which is more than enough space to be safe.

		const int64 ChunkSize = MAX_int32 - (4 * 1024);
		if (DerivedData.Num() <= ChunkSize)
		{
			PutValue(DerivedDataKey, Name, MakeMemoryView(DerivedData));
		}
		else
		{
			const int32 NumChunks = (int32)FMath::DivideAndRoundUp(DerivedData.Num(), ChunkSize);

			FDDCChunkingHeader Header{ DerivedData.Num(), NumChunks };

			{
				TStringBuilder<512> HeaderKey;
				HeaderKey << DerivedDataKey << TEXT("Header");

				PutValue(HeaderKey, Name, MakeMemoryView(&Header, sizeof(FDDCChunkingHeader)));
			}

			for (int32 ChunkIndex = 0; ChunkIndex < NumChunks; ++ChunkIndex)
			{
				const int64 ChunkStart = ChunkIndex * ChunkSize;
				const uint64 BytesInChunk = FMath::Min(ChunkSize, DerivedData.Num() - ChunkStart);

				TStringBuilder<512> ChunkKey;
				ChunkKey << DerivedDataKey << TEXT("Chunk") << ChunkIndex;
				PutValue(ChunkKey, Name, MakeMemoryView(DerivedData.GetData() + ChunkStart, BytesInChunk));
			}
		}
	}
} //namespace DDCUtils64Bit

/** This code verify that the data is all in sync index buffer versus sections data. It is active only in debug build*/
void VerifyAllLodSkeletalMeshModelIntegrity(USkinnedAsset* Owner)
{
	if (!Owner || !Owner->GetImportedModel())
	{
		return;
	}

	FSkeletalMeshModel* SkelMeshModel = Owner->GetImportedModel();
	for (int32 LODIndex = 0; LODIndex < SkelMeshModel->LODModels.Num(); LODIndex++)
	{
		FSkeletalMeshLODModel* LODModel = &(SkelMeshModel->LODModels[LODIndex]);
		int32 SectionsVertexNum = 0;
		int32 SectionsTriangleNum = 0;
		for (const FSkelMeshSection& Section : LODModel->Sections)
		{
			if (Section.NumTriangles == 0)
			{
				continue; // don't validate index/vertex buffer for empty sections
			}

			SectionsVertexNum += Section.GetNumVertices();
			SectionsTriangleNum += Section.NumTriangles;
			int32 LastSectionIndexBuffer = Section.BaseIndex + (Section.NumTriangles * 3) - 1;
			if (LODModel->IndexBuffer.IsValidIndex(LastSectionIndexBuffer))
			{
				uint32 FirstSectionIndexBufferValue = LODModel->IndexBuffer[Section.BaseIndex];
				uint32 LastSectionIndexBufferValue = LODModel->IndexBuffer[LastSectionIndexBuffer];
				if (FirstSectionIndexBufferValue < Section.BaseVertexIndex || LastSectionIndexBufferValue >= Section.BaseVertexIndex + Section.GetNumVertices())
				{
					UE_ASSET_LOG(LogSkeletalMesh, Error, Owner, TEXT("The source model is corrupted! Section triangle refers to a vertex not in the section. LOD %d"), LODIndex);
				}
			}
			else
			{
				UE_ASSET_LOG(LogSkeletalMesh, Error, Owner, TEXT("The source model is corrupted! Section index buffer is invalid. LOD %d"), LODIndex);
			}
		}

		if (LODModel->NumVertices != SectionsVertexNum)
		{
			UE_ASSET_LOG(LogSkeletalMesh, Error, Owner, TEXT("The source model is corrupted! Total sections vertex count is different from source model vertex count. LOD %d"), LODIndex);
		}
		if ((LODModel->IndexBuffer.Num() / 3) != SectionsTriangleNum)
		{
			UE_ASSET_LOG(LogSkeletalMesh, Error, Owner, TEXT("The source model is corrupted! Total sections triangle count is different from source model triangle count (index count divide by 3). LOD %d"), LODIndex);
		}
	}
}

void FSkeletalMeshUnifiedBoneIndices::RemapVertex(TConstArrayView<uint16> BoneMap, FSoftSkinVertex& Vertex) const
{
	check(IsValid());

	for (int32 InfluenceIndex = 0; InfluenceIndex < MAX_TOTAL_INFLUENCES; ++InfluenceIndex)
	{
		const int32 LocalBoneIndex = Vertex.InfluenceBones[InfluenceIndex];
		if (LocalBoneIndex >= BoneMap.Num())
		{
			UE_LOGF(LogSkeletalMesh, Error,
				UTF8TEXT("RemapVertex: LocalBoneIndex %d >= BoneMap.Num() %d (influence %d, weight %d). ")
					 UTF8TEXT("Vertex references a BoneMap slot that doesn't exist — likely bone reduction ")
					 UTF8TEXT("shrunk the BoneMap without remapping all vertex indices."),
				LocalBoneIndex, BoneMap.Num(), InfluenceIndex, (int32)Vertex.InfluenceWeights[InfluenceIndex]);
			Vertex.InfluenceBones[InfluenceIndex] = 0;
			Vertex.InfluenceWeights[InfluenceIndex] = 0;
			continue;
		}

		const int32 SkeletonBoneIndex = BoneMap[LocalBoneIndex];
		if (SkeletonBoneIndex >= SkeletonToUnifiedBoneIndex.Num())
		{
			UE_LOGF(LogSkeletalMesh, Error,
				"RemapVertex: SkeletonBoneIndex %d >= SkeletonToUnifiedBoneIndex.Num() %d",
				SkeletonBoneIndex, SkeletonToUnifiedBoneIndex.Num());
			Vertex.InfluenceBones[InfluenceIndex] = 0;
			Vertex.InfluenceWeights[InfluenceIndex] = 0;
			continue;
		}

		const uint16 UnifiedIndex = SkeletonToUnifiedBoneIndex[SkeletonBoneIndex];
		if (UnifiedIndex == 0xFFFF && Vertex.InfluenceWeights[InfluenceIndex] != 0)
		{
			UE_LOGF(LogSkeletalMesh, Error,
				UTF8TEXT("RemapVertex: skeleton bone %d (from BoneMap[%d]) has no unified mapping ")
					 UTF8TEXT("but vertex has non-zero weight %d — vertex references a bone not in the unified map."),
				SkeletonBoneIndex, LocalBoneIndex, (int32)Vertex.InfluenceWeights[InfluenceIndex]);
			Vertex.InfluenceBones[InfluenceIndex] = 0;
			Vertex.InfluenceWeights[InfluenceIndex] = 0;
			continue;
		}

		Vertex.InfluenceBones[InfluenceIndex] = UnifiedIndex;
	}
}

static TArray<FBoneIndexType> BuildUnifiedBoneMap(USkinnedAsset* Owner)
{
	FSkeletalMeshModel* SkelMeshModel = Owner->GetImportedModel();
	check(SkelMeshModel);

	bool bOptimizeForInstancing = false;
	for (int32 LODIndex = 0; LODIndex < Owner->GetLODNum(); ++LODIndex)
	{
		const FSkeletalMeshLODInfo* LODInfo = Owner->GetLODInfo(LODIndex);
		check(LODInfo);
		if (LODInfo->BuildSettings.bOptimizeForInstancing)
		{
			bOptimizeForInstancing = true;
			break;
		}
	}

	TArray<FBoneIndexType> UnifiedBoneMap;
	if (bOptimizeForInstancing && !SkelMeshModel->LODModels.IsEmpty())
	{
		USkeletalMesh* SkelMesh = Cast<USkeletalMesh>(Owner);

		IMeshUtilities& MeshUtilities = FModuleManager::Get().LoadModuleChecked<IMeshUtilities>("MeshUtilities");

		// Resolve a LOD to the nearest LOD with a mesh description, following ReductionSettings.BaseLOD
		// for generated LODs. The goal is to read bone indices from a build input, since this runs
		// before the LOD models are rebuilt. Returns INDEX_NONE if there is no such LOD. Requiring a
		// strictly lower base LOD keeps the walk terminating.
		const bool bDirectConversion = SkelMesh && SkelMesh->ShouldUseDirectConversion();
		auto ResolveSourceLODIndex = [SkelMesh, bDirectConversion](int32 LODIndex) -> int32
		{
			if (!SkelMesh)
			{
				return INDEX_NONE;
			}

			int32 SourceLODIndex = LODIndex;
			while (!SkelMesh->HasMeshDescription(SourceLODIndex))
			{
				const FSkeletalMeshLODInfo* LODInfo = SkelMesh->GetLODInfo(SourceLODIndex);
				// Under direct conversion, a newly generated LOD can have no mesh description and bHasBeenSimplified == false yet;
				// still follow its BaseLOD (defaulting to 0) so its input bones and reparent targets are collected before Nanite builds.
				if (!LODInfo || (!bDirectConversion && !LODInfo->bHasBeenSimplified))
				{
					return INDEX_NONE;
				}

				const int32 RequestedBaseLOD = LODInfo->ReductionSettings.BaseLOD;
				const int32 BaseLODIndex = (RequestedBaseLOD > 0 && RequestedBaseLOD < SourceLODIndex && SkelMesh->IsValidLODIndex(RequestedBaseLOD)) ? RequestedBaseLOD : 0;
				if (BaseLODIndex >= SourceLODIndex || !SkelMesh->IsValidLODIndex(BaseLODIndex))
				{
					return INDEX_NONE;
				}

				SourceLODIndex = BaseLODIndex;
			}

			return SourceLODIndex;
		};

		// Collect the bone indices a mesh description's vertices reference, across all of its skin weight profiles.
		// Direct conversion maps mesh-description bone IDs to reference-skeleton indices by bone name, whereas the
		// legacy import-data path keeps the raw mesh-description bone indices as-is.
		auto GatherMeshDescriptionBones = [&Owner, bDirectConversion](const FMeshDescription& MeshDescription) -> TArray<FBoneIndexType>
		{
			TArray<FBoneIndexType> Bones;

			const FSkeletalMeshConstAttributes MeshAttributes(MeshDescription);
			const FReferenceSkeleton& RefSkeleton = Owner->GetRefSkeleton();

			TArray<int32> MeshBoneToRefSkelBone;
			const bool bMapBonesByName = bDirectConversion && MeshAttributes.HasBones() && MeshAttributes.GetBoneNames().IsValid() && MeshAttributes.GetNumBones() > 0;
			if (bMapBonesByName)
			{
				FSkeletalMeshOperations::ComputeBoneMapping(
					MeshDescription,
					RefSkeleton.GetRawRefBoneNames(),
					MeshBoneToRefSkelBone);
			}

			// Iterate all skin weight profiles, not just the default. Alternate skin weight
			// profiles can reference additional bones that the base weights don't, and those
			// bones end up in the post-reduction Section.BoneMap via the chunk builder
			// (see FSkeletalMeshTools "Add the alternate bones").
			TArray<FName> ProfileNames = MeshAttributes.GetSkinWeightProfileNames();
			ProfileNames.AddUnique(NAME_None); // Ensure the default profile is always included.

			for (const FName ProfileName : ProfileNames)
			{
				const FSkinWeightsVertexAttributesConstRef VertexSkinWeights = MeshAttributes.GetVertexSkinWeights(ProfileName);
				if (!VertexSkinWeights.IsValid())
				{
					continue;
				}

				for (const FVertexID VertexID : MeshDescription.Vertices().GetElementIDs())
				{
					const FVertexBoneWeightsConst BoneWeights = VertexSkinWeights.Get(VertexID);
					for (int32 InfluenceIndex = 0; InfluenceIndex < BoneWeights.Num(); ++InfluenceIndex)
					{
						if (BoneWeights[InfluenceIndex].GetWeight() > 0.0f)
						{
							int32 BoneIndex = BoneWeights[InfluenceIndex].GetBoneIndex();
							if (bMapBonesByName)
							{
								BoneIndex = (MeshBoneToRefSkelBone.IsValidIndex(BoneIndex) && MeshBoneToRefSkelBone[BoneIndex] != INDEX_NONE)
									? MeshBoneToRefSkelBone[BoneIndex]
									: 0;
							}
							if (BoneIndex != INDEX_NONE)
							{
								Bones.AddUnique((FBoneIndexType)BoneIndex);
							}
						}
					}
				}
			}

			return Bones;
		};

		// Bones gathered per source LOD.
		TMap<int32, TArray<FBoneIndexType>> SourceLODBones;

		for (int32 LODIndex = 0; LODIndex < SkelMeshModel->LODModels.Num(); LODIndex++)
		{
			// Get the per-LOD reparent map from bone reduction. A bone can be removed from LOD N
			// but kept by LOD 0 — each LOD's reduction only applies to its own vertex data, so we
			// query per-LOD and only add reparent targets when processing that specific LOD.
			TMap<uint16, uint16> BonesToReplace;
			if (SkelMesh)
			{
				MeshUtilities.GetBoneReductionData(SkelMesh, LODIndex, BonesToReplace);
			}

			// Add a bone to the unified map, and if reduction would remove it on this LOD, also add
			// the reparent target (the bone that vertex weights get redirected to). Without this the
			// reparent target would be missing from the unified map if no MeshDescription vertex
			// directly referenced it, causing post-reduction Section.BoneMap entries to have no
			// corresponding unified slot.
			auto AddBoneAndReparentTarget = [&UnifiedBoneMap, &BonesToReplace](int32 BoneIndex)
			{
				if (BoneIndex == INDEX_NONE)
				{
					return;
				}
				UnifiedBoneMap.AddUnique((FBoneIndexType)BoneIndex);
				if (const uint16* ReparentTarget = BonesToReplace.Find((uint16)BoneIndex))
				{
					UnifiedBoneMap.AddUnique(*ReparentTarget);
				}
			};

			// Prefer the mesh description over the ImportedModel's section bone maps, which are output
			// from the previous build. For a generated LOD that means the mesh description it reduces
			// from; this LOD's own reparenting is layered on top by AddBoneAndReparentTarget.
			const int32 SourceLODIndex = ResolveSourceLODIndex(LODIndex);
			const FMeshDescription* MeshDescription = (SkelMesh && SourceLODIndex != INDEX_NONE) ? SkelMesh->GetMeshDescription(SourceLODIndex) : nullptr;
			if (MeshDescription)
			{
				const TArray<FBoneIndexType>* SourceBones = SourceLODBones.Find(SourceLODIndex);
				if (!SourceBones)
				{
					SourceBones = &SourceLODBones.Add(SourceLODIndex, GatherMeshDescriptionBones(*MeshDescription));
				}

				for (const FBoneIndexType BoneIndex : *SourceBones)
				{
					AddBoneAndReparentTarget(BoneIndex);
				}
			}
			else
			{
				// No mesh description anywhere in this LOD's reduction chain, so fall back to the
				// previous build's section bone maps.
				const FSkeletalMeshLODModel& LOD = SkelMeshModel->LODModels[LODIndex];
				for (const FSkelMeshSection& Section : LOD.Sections)
				{
					for (FBoneIndexType BoneIndex : Section.BoneMap)
					{
						AddBoneAndReparentTarget(BoneIndex);
					}
				}
			}

			// Always add the root bone for cases where content falls back to it.
			UnifiedBoneMap.Add(0);
		}

		UnifiedBoneMap.Sort();
		UnifiedBoneMap.SetNum(Algo::Unique(UnifiedBoneMap));
	}

	return UnifiedBoneMap;
}

FString FSkeletalMeshRenderData::GetDerivedDataKey(const ITargetPlatform* TargetPlatform, USkinnedAsset* Owner)
{
	return Owner->BuildDerivedDataKey(TargetPlatform);
}

void FSkeletalMeshRenderData::Cache(const ITargetPlatform* TargetPlatform, USkinnedAsset* Owner, FSkinnedAssetCompilationContext* ContextPtr)
{
	check(Owner);
	check(ContextPtr);

	check(LODRenderData.Num() == 0); // Should only be called on new, empty RenderData
	check(TargetPlatform);

	check(NaniteResourcesPtr.IsValid());
	Nanite::FResources& NaniteResources = *NaniteResourcesPtr.Get();
	
	ESkeletalMeshBuildVersion SkelMeshBuildVersion = ESkeletalMeshBuildVersion::Initial;
	int32 DirectConversionOverride = -1;
	bool bUseDirectConversion = false;

	if (USkeletalMesh* SkelMesh = Cast<USkeletalMesh>(Owner))
	{
		if (SkelMesh->IsNaniteAssembly() && !NaniteAssembliesSupported())
		{
			// Pop up a notification to warn the user about assembly support
			IStaticMeshBuildHost::Get().ShowNaniteAssembliesDisabledWarning();
		}

		SkelMeshBuildVersion = SkelMesh->GetBuildVersion();
		DirectConversionOverride = USkeletalMesh::GetDirectConversionOverride();
		bUseDirectConversion = (DirectConversionOverride == 0)
			? false
			: ((DirectConversionOverride > 0) ? true : (SkelMeshBuildVersion >= ESkeletalMeshBuildVersion::DirectMeshDescriptionConversion));
	}

	auto BuildDDCKey = [Owner, TargetPlatform, DirectConversionOverride]() -> FString
	{
		if (USkeletalMesh* SkelMesh = Cast<USkeletalMesh>(Owner))
		{
			return SkelMesh->BuildDerivedDataKey(TargetPlatform, DirectConversionOverride);
		}
		return Owner->BuildDerivedDataKey(TargetPlatform);
	};

	FSkeletalMeshBuildVersionDDCSerializationScope BuildScope(SkelMeshBuildVersion);

	{
		auto SerializeLODModelDDCData = [](FSkeletalMeshLODModel* LODModel, FArchive& Ar, ESkeletalMeshBuildVersion BuildVersion, bool bDirectConversion)
			{
				//Make sure we add everything FSkeletalMeshLODModel got modified by the skeletal mesh builder
				Ar << LODModel->Sections;
				Ar << LODModel->NumVertices;
				Ar << LODModel->NumTexCoords;
				Ar << LODModel->IndexBuffer;
				Ar << LODModel->ActiveBoneIndices;
				Ar << LODModel->RequiredBones;
				Ar << LODModel->MeshToImportVertexMap;
				Ar << LODModel->MaxImportVertex;
				TArray<uint32>& RawPointIndices = LODModel->GetRawPointIndices();
				Ar << RawPointIndices;

				if (BuildVersion >= ESkeletalMeshBuildVersion::PolygonWireframe)
				{
					Ar << LODModel->WireframeIndexBuffer;
				}

				if (bDirectConversion)
				{
					Ar << LODModel->VertexToVertexInstanceMap;
				}
			};
		
		COOK_STAT(auto Timer = SkeletalMeshCookStats::UsageStats.TimeSyncWork());
		int32 T0 = FPlatformTime::Cycles();

		// When we import a skeletal mesh, in some cases the asset is not yet built, and the user section data and the inline cache are not set
		// until the initial build. This is due to the section count which is establish by the initial build of the import data. The section count
		// is part of the key because users can change section settings(see UserSectionData). So when we do a initial build we do not compute yet
		// the key and force the build code path, the key will be compute after the build and the DDC data will be store with the computed key.
		const bool bAllowDDCFetch = Owner->IsInitialBuildDone();
		if (bAllowDDCFetch)
		{
			DerivedDataKey = BuildDDCKey();
		}

		// If we have an initial build, the ddc key will be computed only after the build. Some structure are missing until we first build the asset to get the drived data key
		
		TArray64<uint8> DerivedData;
		if (bAllowDDCFetch && DDCUtils64Bit::GetSynchronous(DerivedDataKey, Owner, DerivedData))
		{
			COOK_STAT(Timer.AddHit(DerivedData.Num()));

			FLargeMemoryReader Ar(DerivedData.GetData(), DerivedData.Num(), ELargeMemoryReaderFlags::Persistent);

			FSkeletalMeshModel* SkelMeshModel = Owner->GetImportedModel();
			check(SkelMeshModel);

			ContextPtr->FinishBuildMorphTargetData = MakeUnique<FFinishBuildMorphTargetData>();
			ContextPtr->FinishBuildMorphTargetData->LoadFromMemoryArchive(Ar);

			// Serialize the LODModel sections since they are dependent on the reduction
			for (int32 LODIndex = 0; LODIndex < SkelMeshModel->LODModels.Num(); LODIndex++)
			{
				FSkeletalMeshLODModel* LODModel = &(SkelMeshModel->LODModels[LODIndex]);
				SerializeLODModelDDCData(LODModel, Ar, SkelMeshBuildVersion, bUseDirectConversion);
				LODModel->SyncronizeUserSectionsDataArray();
			}

			Serialize(Ar, Owner);

			for (int32 LODIndex = 0; LODIndex < LODRenderData.Num(); ++LODIndex)
			{
				FSkeletalMeshLODRenderData& LODData = LODRenderData[LODIndex];
				if (LODData.bStreamedDataInlined)
				{
					break;
				}
				constexpr uint8 DummyStripFlags = 0;
				const bool bForceKeepCPUResources = FSkeletalMeshLODRenderData::ShouldForceKeepCPUResources();
				const bool bNeedsCPUAccess = FSkeletalMeshLODRenderData::ShouldKeepCPUResources(Owner, LODIndex, bForceKeepCPUResources);
				LODData.SerializeStreamedData(Ar, Owner, LODIndex, DummyStripFlags, bNeedsCPUAccess, bForceKeepCPUResources);
			}

			if (ContextPtr->FinishBuildMorphTargetData && ContextPtr->FinishBuildMorphTargetData->HasMorphBuildEntries())
			{
				const TConstArrayView<FFinishBuildMorphTargetData::FMorphBuildEntry> BuildEntries = ContextPtr->FinishBuildMorphTargetData->GetMorphBuildEntries();
				TArray<const FFinishBuildMorphTargetData::FMorphBuildEntry*, TInlineAllocator<64>> ValidEntries;
				TSet<FName> SeenNames;
				ValidEntries.Reserve(BuildEntries.Num());
				SeenNames.Reserve(BuildEntries.Num());

				TSet<FName> ExistingRegisteredNames(Owner->GetMorphTargetNames());
				bool bLoadedSourceModelNames = false;
				USkeletalMesh* SkelMeshOwner = Cast<USkeletalMesh>(Owner);

				for (const FFinishBuildMorphTargetData::FMorphBuildEntry& Entry : BuildEntries)
				{
					if (Entry.MorphTargetName == NAME_None || SeenNames.Contains(Entry.MorphTargetName))
					{
						continue;
					}

					bool bHasAnyVertices = false;
					for (const FMorphTargetLODModel& Model : Entry.MorphLODModels)
					{
						if (!Model.Vertices.IsEmpty())
						{
							bHasAnyVertices = true;
							break;
						}
					}
					if (!bHasAnyVertices && !ExistingRegisteredNames.Contains(Entry.MorphTargetName))
					{
						if (!bLoadedSourceModelNames && SkelMeshOwner)
						{
							bLoadedSourceModelNames = true;
							for (const FSkeletalMeshSourceModel& SourceModel : SkelMeshOwner->GetAllSourceModels())
							{
								ExistingRegisteredNames.Append(SourceModel.GetMorphTargetNames());
							}
						}
						if (!ExistingRegisteredNames.Contains(Entry.MorphTargetName))
						{
							continue;
						}
					}

					SeenNames.Add(Entry.MorphTargetName);
					ValidEntries.Add(&Entry);
				}

				const bool bTargetRequiresCPUMorphTangents = !TargetPlatform->IsServerOnly()
					&& FMorphTargetVertexInfoBuffers::DoesCookTargetRequireCPUMorphTangents(*TargetPlatform);
				const EShaderPlatform MorphShaderPlatform = bTargetRequiresCPUMorphTangents
					? FMorphTargetVertexInfoBuffers::GetCookTargetMorphShaderPlatform(*TargetPlatform)
					: GMaxRHIShaderPlatform;

				for (int32 LODIndex = 0; LODIndex < LODRenderData.Num(); ++LODIndex)
				{
					FSkeletalMeshLODRenderData& LODData = LODRenderData[LODIndex];
					LODData.MorphTargetVertexInfoBuffers.SetEmptyMorphCPUDataOnInitRHI(false);
					LODData.MorphTargetMetadata.Reset(ValidEntries.Num());
					LODData.MorphTargetMetadata.SetNum(ValidEntries.Num());

					TArray<const FMorphTargetLODModel*, TInlineAllocator<64>> MorphModelPtrs;
					// DDC format stays unchanged without a key bump; rebuild when stream-in deserialized nothing, slot count changed, or the cook target requires CPU morph tangents.
					const bool bMorphSlotCountMismatch = LODData.MorphTargetVertexInfoBuffers.IsMorphResourcesInitialized()
						&& LODData.MorphTargetVertexInfoBuffers.GetNumMorphs() != static_cast<uint32>(ValidEntries.Num());
					const bool bNeedsCPUTangentRebuild = bTargetRequiresCPUMorphTangents
						&& !LODData.MorphTargetVertexInfoBuffers.HasCookedCPUMorphTangentsForShaderPlatform(MorphShaderPlatform);
					const bool bNeedsCpuMorphBuffers = !ValidEntries.IsEmpty()
						&& (!LODData.MorphTargetVertexInfoBuffers.IsMorphResourcesInitialized() || bMorphSlotCountMismatch || bNeedsCPUTangentRebuild);
					if (bMorphSlotCountMismatch && ValidEntries.IsEmpty())
					{
						LODData.MorphTargetVertexInfoBuffers.ResetCPUData();
					}
					if (bNeedsCpuMorphBuffers)
					{
						MorphModelPtrs.Reserve(ValidEntries.Num());
					}

					for (int32 MorphIndex = 0; MorphIndex < ValidEntries.Num(); ++MorphIndex)
					{
						const FFinishBuildMorphTargetData::FMorphBuildEntry& Entry = *ValidEntries[MorphIndex];
						const FMorphTargetLODModel* LodMorphModel = (Entry.MorphLODModels.IsValidIndex(LODIndex) && !Entry.MorphLODModels[LODIndex].Vertices.IsEmpty())
							? &Entry.MorphLODModels[LODIndex]
							: nullptr;
						if (LodMorphModel)
						{
							LODData.MorphTargetMetadata[MorphIndex].SectionIndices = LodMorphModel->SectionIndices;
							LODData.MorphTargetMetadata[MorphIndex].NumDeltas = LodMorphModel->Vertices.Num();
						}
						if (bNeedsCpuMorphBuffers)
						{
							MorphModelPtrs.Add(LodMorphModel);
						}
					}

					if (bNeedsCpuMorphBuffers)
					{
						const FSkeletalMeshLODInfo* LODInfo = Owner->GetLODInfo(LODIndex);
						const float ErrorTolerance = LODInfo ? LODInfo->MorphTargetPositionErrorTolerance : 20.0f;
						LODData.MorphTargetVertexInfoBuffers.InitMorphResourcesStreaming(
							MorphShaderPlatform,
							LODData.RenderSections,
							MorphModelPtrs,
							LODData.StaticVertexBuffers.StaticMeshVertexBuffer.GetNumVertices(),
							ErrorTolerance,
							bTargetRequiresCPUMorphTangents);
					}
				}
			}

			int32 T1 = FPlatformTime::Cycles();
			UE_LOGF(LogSkeletalMesh, Verbose, "Skeletal Mesh found in DDC [%fms] %ls", FPlatformTime::ToMilliseconds(T1 - T0), *Owner->GetPathName());
		}
		else
		{
			UE_LOGF(LogSkeletalMesh, Log, "Building Skeletal Mesh %ls...",*Owner->GetName());

			// Allocate empty entries for each LOD level in source mesh
			FSkeletalMeshModel* SkelMeshModel = Owner->GetImportedModel();
			check(SkelMeshModel);

			UnifiedBoneMap = FSkelMeshBoneMap(BuildUnifiedBoneMap(Owner));

			// Meshes that convert their mesh descriptions directly build the LOD models of every LOD up front, so that LODs
			// that do not depend on each other can be built in parallel.
			USkeletalMesh* DirectConversionSkelMesh = bUseDirectConversion ? Cast<USkeletalMesh>(Owner) : nullptr;
			bool bDirectBuildSucceeded = true;

			if (DirectConversionSkelMesh && !GetEditorMeshBuilderProvider()->BuildSkeletalMeshLODs(TargetPlatform, *this, DirectConversionSkelMesh))
			{
				UE_LOGF(LogSkeletalMesh, Error, "Failed to build the LOD models of skeletal mesh %ls.", *Owner->GetPathName());
				bDirectBuildSucceeded = false;
			}

			// If direct conversion is active with OptimizeForInstancing, append any bones introduced by direct LOD reduction
			// (without re-sorting existing entries, so unified bone indices already encoded into Nanite during BuildSkeletalMeshLODs remain valid).
			if (DirectConversionSkelMesh && !UnifiedBoneMap.IsEmpty())
			{
				TArray<FBoneIndexType> MergedUnifiedBones(UnifiedBoneMap.GetData(), UnifiedBoneMap.Num());
				const int32 InitialCount = MergedUnifiedBones.Num();
				for (const FSkeletalMeshLODModel& LODModel : SkelMeshModel->LODModels)
				{
					for (const FSkelMeshSection& Section : LODModel.Sections)
					{
						for (const FBoneIndexType BoneIndex : Section.BoneMap)
						{
							MergedUnifiedBones.AddUnique(BoneIndex);
						}
					}
				}
				if (MergedUnifiedBones.Num() != InitialCount)
				{
					UnifiedBoneMap = FSkelMeshBoneMap(MoveTemp(MergedUnifiedBones));
				}
			}

			for (int32 LODIndex = 0; LODIndex < SkelMeshModel->LODModels.Num(); LODIndex++)
			{
				if (!DirectConversionSkelMesh)
				{
					Owner->BuildLODModel(*this, TargetPlatform, LODIndex);
				}

				const FSkeletalMeshLODModel* LODModel = &(SkelMeshModel->LODModels[LODIndex]);
				const FSkeletalMeshLODInfo* LODInfo = Owner->GetLODInfo(LODIndex);
				check(LODInfo);

				FSkeletalMeshLODRenderData* LODData = new FSkeletalMeshLODRenderData();
				LODRenderData.Add(LODData);
				
				// Get the UVs and tangents precision build settings flag specific for this LOD index
				ESkeletalMeshVertexFlags VertexBufferBuildFlags = Owner->GetVertexBufferFlags();
				{
					const bool bUseFullPrecisionUVs = LODInfo->BuildSettings.bUseFullPrecisionUVs;
					const bool bUseHighPrecisionTangentBasis = LODInfo->BuildSettings.bUseHighPrecisionTangentBasis;
					const bool bUseBackwardsCompatibleF16TruncUVs = LODInfo->BuildSettings.bUseBackwardsCompatibleF16TruncUVs;
					const bool bUseHighPrecisionWeights = LODInfo->BuildSettings.bUseHighPrecisionSkinWeights;
					if (bUseFullPrecisionUVs)
					{
						VertexBufferBuildFlags |= ESkeletalMeshVertexFlags::UseFullPrecisionUVs;
					}
					if (bUseHighPrecisionTangentBasis)
					{
						VertexBufferBuildFlags |= ESkeletalMeshVertexFlags::UseHighPrecisionTangentBasis;
					}
					if (bUseBackwardsCompatibleF16TruncUVs)
					{
						VertexBufferBuildFlags |= ESkeletalMeshVertexFlags::UseBackwardsCompatibleF16TruncUVs;
					}
					if (bUseHighPrecisionWeights)
					{
						VertexBufferBuildFlags |= ESkeletalMeshVertexFlags::UseHighPrecisionWeights;
					}
				}
				FSkeletalMeshLODRenderData::FBuildSettings BuildSettings;
				BuildSettings.UnifiedBoneMap = UnifiedBoneMap;
				BuildSettings.BuildFlags = VertexBufferBuildFlags;
				BuildSettings.bBuildHalfEdgeBuffers = Owner->HasHalfEdgeBuffer(LODIndex);
				BuildSettings.bNormalizeEightBitSkinWeights = SkelMeshBuildVersion >= ESkeletalMeshBuildVersion::NormalizedEightBitSkinWeights;
				BuildSettings.TargetPlatform = bUseDirectConversion ? TargetPlatform : nullptr;

				LODData->BuildFromLODModel(LODModel, LODInfo->VertexAttributes, BuildSettings);
			}

			FLargeMemoryWriter Ar(0, /*bIsPersistent=*/ true);

			int32 MinMorphLODCount = 0;
			if (USkeletalMesh* SkelMeshOwner = Cast<USkeletalMesh>(Owner))
			{
				SkelMeshOwner->RebuildMorphTargetNamesFromLODModels(true);
				MinMorphLODCount = DirectConversionSkelMesh ? SkelMeshModel->LODModels.Num() : SkelMeshOwner->GetNumSourceModels();
			}

			FFinishBuildMorphTargetData::SaveFromLODModels(Ar, Owner->GetMorphTargetNames(), *SkelMeshModel, MinMorphLODCount);

			for (int32 LODIndex = 0; LODIndex < LODRenderData.Num(); ++LODIndex)
			{
				LODRenderData[LODIndex].MorphTargetVertexInfoBuffers.SetEmptyMorphCPUDataOnInitRHI(false);
				LODRenderData[LODIndex].SyncMorphTargetMetadataFromOwner(Owner, LODIndex);
			}

			// Serialize the LODModel sections since they are dependent on the reduction
			for (int32 LODIndex = 0; LODIndex < SkelMeshModel->LODModels.Num(); LODIndex++)
			{
				FSkeletalMeshLODModel* LODModel = &(SkelMeshModel->LODModels[LODIndex]);
				SerializeLODModelDDCData(LODModel, Ar, SkelMeshBuildVersion, bUseDirectConversion);
			}

			GetEditorMeshBuilderProvider()->PostBuildSkeletalMesh(TargetPlatform, this, Owner);

			// Serialize the render data
			Serialize(Ar, Owner);

			for (int32 LODIndex = 0; LODIndex < LODRenderData.Num(); ++LODIndex)
			{
				FSkeletalMeshLODRenderData& LODData = LODRenderData[LODIndex];
				if (LODData.bStreamedDataInlined)
				{
					break;
				}
				const uint8 LODStripFlags = FSkeletalMeshLODRenderData::GenerateClassStripFlags(Ar, Owner, LODIndex);
				const bool bForceKeepCPUResources = FSkeletalMeshLODRenderData::ShouldForceKeepCPUResources();
				const bool bNeedsCPUAccess = FSkeletalMeshLODRenderData::ShouldKeepCPUResources(Owner, LODIndex, bForceKeepCPUResources);
				LODData.SerializeStreamedData(Ar, Owner, LODIndex, LODStripFlags, bNeedsCPUAccess, bForceKeepCPUResources);
			}

			const TConstArrayView<FName> OrderedMorphNames = Owner->GetMorphTargetNames();
			if (!OrderedMorphNames.IsEmpty())
			{
				const bool bTargetRequiresCPUMorphTangents = !TargetPlatform->IsServerOnly()
					&& FMorphTargetVertexInfoBuffers::DoesCookTargetRequireCPUMorphTangents(*TargetPlatform);
				const EShaderPlatform MorphShaderPlatform = bTargetRequiresCPUMorphTangents
					? FMorphTargetVertexInfoBuffers::GetCookTargetMorphShaderPlatform(*TargetPlatform)
					: GMaxRHIShaderPlatform;

				for (int32 LODIndex = 0; LODIndex < LODRenderData.Num(); ++LODIndex)
				{
					FSkeletalMeshLODRenderData& LODData = LODRenderData[LODIndex];
					const bool bNeedsCPUTangentRebuild = bTargetRequiresCPUMorphTangents
						&& !LODData.MorphTargetVertexInfoBuffers.HasCookedCPUMorphTangentsForShaderPlatform(MorphShaderPlatform);
					if ((!LODData.MorphTargetVertexInfoBuffers.IsMorphResourcesInitialized() || bNeedsCPUTangentRebuild)
						&& SkelMeshModel->LODModels.IsValidIndex(LODIndex))
					{
						const TMap<FName, FMorphTargetLODModel>& LodMorphs = SkelMeshModel->LODModels[LODIndex].MorphTargets;
						TArray<const FMorphTargetLODModel*, TInlineAllocator<64>> MorphModelPtrs;
						MorphModelPtrs.Reserve(OrderedMorphNames.Num());
						for (const FName MorphName : OrderedMorphNames)
						{
							const FMorphTargetLODModel* Found = LodMorphs.Find(MorphName);
							MorphModelPtrs.Add((Found && !Found->Vertices.IsEmpty()) ? Found : nullptr);
						}

						const FSkeletalMeshLODInfo* LODInfo = Owner->GetLODInfo(LODIndex);
						const float ErrorTolerance = LODInfo ? LODInfo->MorphTargetPositionErrorTolerance : 20.0f;
						LODData.MorphTargetVertexInfoBuffers.InitMorphResourcesStreaming(
							MorphShaderPlatform,
							LODData.RenderSections,
							MorphModelPtrs,
							LODData.StaticVertexBuffers.StaticMeshVertexBuffer.GetNumVertices(),
							ErrorTolerance,
							bTargetRequiresCPUMorphTangents);
					}
				}
			}

			//Recompute the derived data key in case there was some data correction during the build process, this make sure the DDC key is always representing the correct build result.
			//There should never be correction of the data during the build, the data has to be corrected in the post load before calling this function.
			FString BuiltDerivedDataKey = BuildDDCKey();
			//Only compare keys if the ddc fetch was allowed
			if (bAllowDDCFetch)
			{
				if (BuiltDerivedDataKey != DerivedDataKey)
				{
					//If we are in this case we should resave the asset so the source data will be the same and we can use this DDC. Reduction can change the number of sections and the user section data is in the DDC key.
					//So if we change the reduction algorithm, its possible we fall in this situation.
					//We save the real data key which force the asset to always rebuild when the editor is loading it until the user save it
					UE_LOGF(LogSkeletalMesh, Log, "Skeletal mesh [%ls]: The derived data key is different after the build. Save the asset to avoid rebuilding it everytime the editor load it.", *Owner->GetPathName());
				}
			}
			else
			{
				//After the initial build we set the key to the built one
				DerivedDataKey = BuiltDerivedDataKey;
			}

			// Store the data using the built key to avoid DDC corruption, unless the direct build failed (e.g. Nanite build error).
			if (bDirectBuildSucceeded)
			{
				TArrayView64<const uint8> ArView(Ar.GetData(), Ar.TotalSize());
				DDCUtils64Bit::Put(BuiltDerivedDataKey, Owner, ArView);
			}

			int32 T1 = FPlatformTime::Cycles();
			UE_LOGF(LogSkeletalMesh, Log, "Built Skeletal Mesh [%.2fs] %ls", FPlatformTime::ToMilliseconds(T1 - T0) / 1000.0f, *Owner->GetPathName());
			COOK_STAT(Timer.AddMiss(DerivedData.Num()));
		}
	}
	VerifyAllLodSkeletalMeshModelIntegrity(Owner);
}

void FSkeletalMeshRenderData::SyncUVChannelData(const TArray<FSkeletalMaterial>& ObjectData)
{
	TUniquePtr< TArray<FMeshUVChannelInfo> > UpdateData = MakeUnique< TArray<FMeshUVChannelInfo> >();
	UpdateData->Empty(ObjectData.Num());

	for (const FSkeletalMaterial& SkeletalMaterial : ObjectData)
	{
		UpdateData->Add(SkeletalMaterial.UVChannelData);
	}

	// SyncUVChannelData can be called from any thread during async skeletal mesh compilation. 
	// There is currently multiple race conditions in ENQUEUE_RENDER_COMMAND making it unsafe to be called from
	// any other thread than rendering or game because of the render thread suspension mecanism.
	// We sidestep the issue here by avoiding a call to ENQUEUE_RENDER_COMMAND if the resource has not been initialized and is still unknown
	// to the render thread.
	if (bInitialized)
	{
		ENQUEUE_RENDER_COMMAND(SyncUVChannelData)(UE::RenderCommandPipe::SkeletalMesh, [this, UpdateData = MoveTemp(UpdateData)]
		{
			Swap(UVChannelDataPerMaterial, *UpdateData.Get());
		});
	}
	else
	{
		Swap(UVChannelDataPerMaterial, *UpdateData.Get());
	}
}

#endif // WITH_EDITOR

FSkeletalMeshRenderData::FSkeletalMeshRenderData()
	: bReadyForStreaming(false)
	, NumInlinedLODs(0)
	, NumNonOptionalLODs(0)
	, CurrentFirstLODIdx(0)
	, PendingFirstLODIdx(0)
	, LODBiasModifier(0)
	, bSupportRayTracing(true)
	, bInitialized(false)
{
	ClearNaniteResources(NaniteResourcesPtr);
}

FSkeletalMeshRenderData::~FSkeletalMeshRenderData()
{
	FRenderResourceNameScope FatalScope(OwnerName);
	
	FSkeletalMeshLODRenderData** LODRenderDataArray = LODRenderData.GetData();
	for (int32 LODIndex = 0; LODIndex < LODRenderData.Num(); ++LODIndex)
	{
		LODRenderDataArray[LODIndex]->Release();
		// Prevent the array from calling the destructor to handle correctly the refcount.
		// For compatibility reason, LODRenderDataArray is using ptr directly instead of TRefCountPtr.
		LODRenderDataArray[LODIndex] = nullptr;
	}
	LODRenderData.Empty();
}

int32 FSkeletalMeshRenderData::GetNumNonStreamingLODs() const
{
	int LODCount = 0;
	for (int32 Idx = LODRenderData.Num() - 1; Idx >= 0; --Idx)
	{
		if (LODRenderData[Idx].bStreamedDataInlined)
		{
			++LODCount;
		}
		else
		{
			break;
		}
	}

	if (LODCount == 0 && LODRenderData.Num())
	{
		return 1;
	}
	else
	{
		return LODCount;
	}
}

int32 FSkeletalMeshRenderData::GetNumNonOptionalLODs() const
{
	int LODCount = 0;
	for (int32 Idx = LODRenderData.Num() - 1; Idx >= 0; --Idx)
	{
		// Make sure GetNumNonOptionalLODs() is bigger than GetNumNonStreamingLODs().
		if (LODRenderData[Idx].bStreamedDataInlined || !LODRenderData[Idx].bIsLODOptional)
		{
			++LODCount;
		}
		else
		{
			break;
		}
	}

	if (LODCount == 0 && LODRenderData.Num())
	{
		return 1;
	}
	else
	{
		return LODCount;
	}
}

void FSkeletalMeshRenderData::Serialize(FArchive& Ar, USkinnedAsset* Owner)
{
	DECLARE_SCOPE_CYCLE_COUNTER(TEXT("FSkeletalMeshRenderData::Serialize"), STAT_SkeletalMeshRenderData_Serialize, STATGROUP_LoadTime);
	Ar.UsingCustomVersion(FSkeletalMeshCustomVersion::GUID);

#if PLATFORM_DESKTOP

	if (Ar.IsFilterEditorOnly())
	{
		int32 MinMobileLODIdx = 0;
		bool bShouldSerialize = GSkeletalMeshKeepMobileMinLODSettingOnDesktop != 0;
#if WITH_EDITOR
		if (Ar.IsSaving())
		{
			if (Ar.CookingTarget()->GetPlatformInfo().PlatformGroupName == TEXT("Desktop")
				&& GStripSkeletalMeshLodsDuringCooking != 0
				&& GSkeletalMeshKeepMobileMinLODSettingOnDesktop != 0)
			{
				// Serialize 0 value when per quality level properties are used
				if (!Owner->IsMinLodQualityLevelEnable())
				{
					MinMobileLODIdx = Owner->GetMinLod().GetValueForPlatform(TEXT("Mobile")) - Owner->GetMinLod().GetValueForPlatform(TEXT("Desktop"));
					// Will be cast to uint8 when applying LOD bias. Also, make sure it's not < 0,
					// which can happen if the desktop min LOD is higher than the mobile setting
					MinMobileLODIdx = FMath::Clamp(MinMobileLODIdx, 0, 255); 
				}													
			}
			else
			{
				bShouldSerialize = false;
			}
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

	LODRenderData.Serialize(Ar, Owner);

	if (Ar.IsLoading())
	{
		InitUnifiedBoneMapFromLODs();
	}

	check(NaniteResourcesPtr.IsValid());
	Nanite::SerializeResources(Ar, *NaniteResourcesPtr, Owner, false /* bCooked */);

#if WITH_EDITOR
	if (Ar.IsSaving())
	{
		NumInlinedLODs = GetNumNonStreamingLODs();
		NumNonOptionalLODs = GetNumNonOptionalLODs();
	}
#endif
	Ar << NumInlinedLODs << NumNonOptionalLODs;
#if WITH_EDITOR
	//Recompute on load because previously we were storing NumOptionalLODs, which is less convenient because it includes first LODs (and can be stripped by MinMip).
	if (Ar.IsLoading())
	{
		NumInlinedLODs = GetNumNonStreamingLODs();
		NumNonOptionalLODs = GetNumNonOptionalLODs();
	}
#endif
	ensure(LODRenderData.Num() >= NumInlinedLODs);

#if WITH_EDITORONLY_DATA
	const bool bUsingCookedEditorData = Owner->GetOutermost()->bIsCookedForEditor;
	if (bUsingCookedEditorData && Ar.IsLoading())
	{
		CurrentFirstLODIdx = Owner->GetMinLodIdx();
	}
	else
#endif
	{
		CurrentFirstLODIdx = LODRenderData.Num() - NumInlinedLODs;
	}

	PendingFirstLODIdx = CurrentFirstLODIdx;

PRAGMA_DISABLE_DEPRECATION_WARNINGS
	bSupportRayTracing = Owner->GetSupportRayTracing();
PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

void FSkeletalMeshRenderData::InitResources(bool bNeedsVertexColors, USkinnedAsset* Owner)
{
	if (!bInitialized)
	{
#if RHI_RAYTRACING
		if (IsRayTracingAllowed())
		{
			ENQUEUE_RENDER_COMMAND(SkeletalMeshInitRayTracingGeometryGroup)(UE::RenderCommandPipe::SkeletalMesh,
				[this, NumLODs = LODRenderData.Num()]
				{
					check(RayTracingGeometryGroupHandle.IsNull());
					RayTracingGeometryGroupHandle = GRayTracingGeometryManager->RegisterRayTracingGeometryGroup(NumLODs, CurrentFirstLODIdx);
				});
		}
#endif

		// initialize resources for each lod
		for (int32 LODIndex = 0; LODIndex < LODRenderData.Num(); LODIndex++)
		{
			FSkeletalMeshLODRenderData& RenderData = LODRenderData[LODIndex];

			if(RenderData.GetNumVertices() > 0)
			{
				RenderData.InitResources(bNeedsVertexColors, LODIndex, Owner);
			}
		}

		check(NaniteResourcesPtr.IsValid());
		Nanite::InitResources(*NaniteResourcesPtr, Owner);

		ENQUEUE_RENDER_COMMAND(CmdSetSkeletalMeshReadyForStreaming)(UE::RenderCommandPipe::SkeletalMesh,
			[this, Owner]
		{
			bReadyForStreaming = true;
		});

		bInitialized = true;
	}
}

void FSkeletalMeshRenderData::ReleaseResources()
{
	if (bInitialized)
	{
		// release resources for each lod
		for (int32 LODIndex = 0; LODIndex < LODRenderData.Num(); LODIndex++)
		{
			LODRenderData[LODIndex].ReleaseResources();
		}

#if RHI_RAYTRACING
		if (IsRayTracingAllowed())
		{
			ENQUEUE_RENDER_COMMAND(SkeletalMeshReleaseRayTracingGeometryGroup)(UE::RenderCommandPipe::SkeletalMesh,
				[this]
				{
					GRayTracingGeometryManager->ReleaseRayTracingGeometryGroup(RayTracingGeometryGroupHandle);
					RayTracingGeometryGroupHandle = {};
				});
		}
#endif

		check(NaniteResourcesPtr.IsValid());
		Nanite::ReleaseResources(*NaniteResourcesPtr);

		bInitialized = false;
	}
}

void FSkeletalMeshRenderData::InitStaticRayTracingGeometry(int32 LODIndex)
{
#if RHI_RAYTRACING
	FSkeletalMeshLODRenderData& LODData = LODRenderData[LODIndex];

	FPositionVertexBuffer* PositionVertexBufferPtr = &LODData.StaticVertexBuffers.PositionVertexBuffer;
	FRawStaticIndexBuffer16or32Interface* IndexBufferPtr = LODData.MultiSizeIndexContainer.GetIndexBuffer();
	const uint32 IndexBufferStride = LODData.MultiSizeIndexContainer.GetDataTypeSize();

	uint32 TrianglesCount = 0;
	for (int32 SectionIndex = 0; SectionIndex < LODData.RenderSections.Num(); SectionIndex++)
	{
		const FSkelMeshRenderSection& Section = LODData.RenderSections[SectionIndex];
		TrianglesCount += Section.NumTriangles;
	}

	TArray<FSkelMeshRenderSection>* RenderSections = &LODData.RenderSections;
	ENQUEUE_RENDER_COMMAND(InitSkeletalRenderStaticRayTracingGeometry)(UE::RenderCommandPipe::SkeletalMesh,
		[PositionVertexBufferPtr, IndexBufferPtr, IndexBufferStride, TrianglesCount, RenderSections,
		LODIndex = LODIndex,
		SkelMeshRenderData = this,
		&RayTracingGeometry = LODData.StaticRayTracingGeometry,
		&SourceRayTracingGeometry = LODData.SourceRayTracingGeometry,
		&NumReferencingStaticSkeletalMeshObjects_RenderThread = LODData.NumReferencingStaticSkeletalMeshObjects_RenderThread](FRHICommandList& RHICmdList)
		{
			// Parallel end of frame updates record into separate command lists, so a 1->0 release may run before this.
			if (NumReferencingStaticSkeletalMeshObjects_RenderThread != 0)
			{
				++NumReferencingStaticSkeletalMeshObjects_RenderThread;
				return;
			}

			FRayTracingGeometryInitializer Initializer;
			Initializer.IndexBuffer = IndexBufferPtr->IndexBufferRHI;
			Initializer.IndexBufferStride = IndexBufferStride;
			Initializer.TotalPrimitiveCount = TrianglesCount;
			Initializer.GeometryType = RTGT_Triangles;
			Initializer.bFastBuild = false;

			TArray<FRayTracingGeometrySegment> GeometrySections;
			GeometrySections.Reserve(RenderSections->Num());

			for (const FSkelMeshRenderSection& Section : *RenderSections)
			{
				FRayTracingGeometrySegment Segment;
				Segment.VertexBuffer = PositionVertexBufferPtr->VertexBufferRHI;
				Segment.VertexBufferElementType = VET_Float3;
				Segment.VertexBufferOffset = 0;
				Segment.VertexBufferStride = PositionVertexBufferPtr->GetStride();
				Segment.MaxVertices = PositionVertexBufferPtr->GetNumVertices();
				Segment.FirstPrimitive = Section.BaseIndex / 3;
				Segment.NumPrimitives = Section.NumTriangles;
				Segment.bEnabled = !Section.bDisabled && Section.bVisibleInRayTracing;
				GeometrySections.Add(Segment);
			}
			Initializer.Segments = GeometrySections;

			const bool bIsStreamableLOD = LODIndex < SkelMeshRenderData->LODRenderData.Num() - SkelMeshRenderData->NumInlinedLODs;
			const bool bIsResidentLOD = LODIndex >= SkelMeshRenderData->CurrentFirstLODIdx; // According to GetMeshElementsConditionallySelectable(), non-resident LODs should just be skipped

			const FRayTracingGeometry::EStreamingState StreamingState = !bIsResidentLOD ? FRayTracingGeometry::EStreamingState::StreamedOut
				: bIsStreamableLOD ? FRayTracingGeometry::EStreamingState::StreamedIn
				: FRayTracingGeometry::EStreamingState::NotStreamable;

			Initializer.SourceGeometry = SourceRayTracingGeometry.GetRHI();

			RayTracingGeometry.GroupHandle = SkelMeshRenderData->RayTracingGeometryGroupHandle;
			RayTracingGeometry.LODIndex = LODIndex;

			static const FName StaticRayTracingGeometryName("FSkeletalMeshLODRenderData.StaticRayTracingGeometry");
			static int32 DebugNumber = 0;
			Initializer.DebugName = FDebugName(StaticRayTracingGeometryName, DebugNumber++);
			Initializer.OwnerName = SkelMeshRenderData->OwnerName;

			RayTracingGeometry.SetInitializer(Initializer, StreamingState);

			RayTracingGeometry.SetResourceName(StaticRayTracingGeometryName);
			RayTracingGeometry.SetOwnerName(SkelMeshRenderData->OwnerName);

			RayTracingGeometry.InitResource(RHICmdList);
			++NumReferencingStaticSkeletalMeshObjects_RenderThread;
		}
	);
#endif // RHI_RAYTRACING
}

void FSkeletalMeshRenderData::ReleaseStaticRayTracingGeometry(int32 LODIndex)
{
#if RHI_RAYTRACING
	FSkeletalMeshLODRenderData& LODData = LODRenderData[LODIndex];

	ENQUEUE_RENDER_COMMAND(ReleaseSkeletalRenderStaticRayTracingGeometry)(UE::RenderCommandPipe::SkeletalMesh,
		[&RayTracingGeometry = LODData.StaticRayTracingGeometry,
		&NumReferencingStaticSkeletalMeshObjects_RenderThread = LODData.NumReferencingStaticSkeletalMeshObjects_RenderThread]
		{
			--NumReferencingStaticSkeletalMeshObjects_RenderThread;
			if (NumReferencingStaticSkeletalMeshObjects_RenderThread == 0)
			{
				RayTracingGeometry.ReleaseResource();
			}
		});
#endif // RHI_RAYTRACING
}

uint32 FSkeletalMeshRenderData::GetNumBoneInfluences(int32 MinLODIndex) const
{
	uint32 NumBoneInfluences = 0;
	for (int32 LODIndex = MinLODIndex; LODIndex < LODRenderData.Num(); ++LODIndex)
	{
		const FSkeletalMeshLODRenderData& Data = LODRenderData[LODIndex];
		NumBoneInfluences = FMath::Max(NumBoneInfluences, Data.GetVertexBufferMaxBoneInfluences());
	}

	return NumBoneInfluences;
}

uint32 FSkeletalMeshRenderData::GetNumBoneInfluences() const
{
	return GetNumBoneInfluences(0);
}

PRAGMA_DISABLE_DEPRECATION_WARNINGS
bool FSkeletalMeshRenderData::RequiresCPUSkinning(ERHIFeatureLevel::Type FeatureLevel, int32 MinLODIndex) const
{
	// All platforms support 16-bit bone indices. A section's bone map cannot exceed 65536,
	// so GPU skinning is always viable. CPU skinning fallback is no longer needed for bone limits.
	return false;
}

bool FSkeletalMeshRenderData::RequiresCPUSkinning(ERHIFeatureLevel::Type FeatureLevel) const
{
	return RequiresCPUSkinning(FeatureLevel, 0);
}
PRAGMA_ENABLE_DEPRECATION_WARNINGS

void FSkeletalMeshRenderData::GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize)
{
	for (int32 LODIndex = 0; LODIndex < LODRenderData.Num(); ++LODIndex)
	{
		const FSkeletalMeshLODRenderData& RenderData = LODRenderData[LODIndex];
		RenderData.GetResourceSizeEx(CumulativeResourceSize);
	}

	GetNaniteResourcesSizeEx(NaniteResourcesPtr, CumulativeResourceSize);
}

SIZE_T FSkeletalMeshRenderData::GetCPUAccessMemoryOverhead() const
{
	SIZE_T Result = 0;
	for (int32 LODIndex = 0; LODIndex < LODRenderData.Num(); ++LODIndex)
	{
		const FSkeletalMeshLODRenderData& RenderData = LODRenderData[LODIndex];
		Result += RenderData.GetCPUAccessMemoryOverhead();
	}
	return Result;
}

PRAGMA_DISABLE_DEPRECATION_WARNINGS
int32 FSkeletalMeshRenderData::GetMaxBonesPerSection(int32 MinLODIdx) const
{
	int32 MaxBonesPerSection = 0;
	for (int32 LODIndex = MinLODIdx; LODIndex < LODRenderData.Num(); ++LODIndex)
	{
		const FSkeletalMeshLODRenderData& RenderData = LODRenderData[LODIndex];
		for (int32 SectionIndex = 0; SectionIndex < RenderData.RenderSections.Num(); ++SectionIndex)
		{
			MaxBonesPerSection = FMath::Max<int32>(MaxBonesPerSection, RenderData.RenderSections[SectionIndex].BoneMap.Num());
		}
	}
	return MaxBonesPerSection;
}

bool FSkeletalMeshRenderData::AnyRenderSectionCastsShadows(int32 MinLODIdx) const
{
	for (int32 LODIndex = MinLODIdx; LODIndex < LODRenderData.Num(); LODIndex++)
	{
		for (const FSkelMeshRenderSection& RenderSection : LODRenderData[LODIndex].RenderSections)
		{
			if (RenderSection.bCastShadow)
			{
				return true;
			}
		}
	}

	return false;
}

int32 FSkeletalMeshRenderData::GetMaxBonesPerSection() const
{
	return GetMaxBonesPerSection(0);
}
PRAGMA_ENABLE_DEPRECATION_WARNINGS

int32 FSkeletalMeshRenderData::GetFirstValidLODIdx(int32 MinIdx) const
{
	const int32 LODCount = LODRenderData.Num();
	if (LODCount == 0)
	{
		return INDEX_NONE;
	}

	int32 LODIndex = FMath::Clamp<int32>(MinIdx, 0, LODCount - 1);
	while (LODIndex < LODCount && !LODRenderData[LODIndex].GetNumVertices())
	{
		++LODIndex;
	}
	return (LODIndex < LODCount) ? LODIndex : INDEX_NONE;
}

int32 FSkeletalMeshRenderData::GetLastValidLODIdx() const
{
	for (int32 LODIndex = LODRenderData.Num() - 1; LODIndex >= 0; --LODIndex)
	{
		if (LODRenderData[LODIndex].GetNumVertices() > 0)
		{
			return LODIndex;
		}
	}

	return INDEX_NONE;
}

bool FSkeletalMeshRenderData::HasValidNaniteData() const
{
	return NaniteResourcesPtr->PageStreamingStates.Num() > 0;
}

bool FSkeletalMeshRenderData::IsLODDataReady() const
{
	bool bIsReady = true;
	for (const FSkeletalMeshLODRenderData& LODData : LODRenderData)
	{
		bIsReady = bIsReady && LODData.IsDataReady();
	}

	return bIsReady;
}

void FSkeletalMeshRenderData::InitUnifiedBoneMapFromLODs()
{
	FSkelMeshBoneMap SharedBoneMap;
	bool bAllShared = true;

	for (const FSkeletalMeshLODRenderData& LODData : LODRenderData)
	{
		for (const FSkelMeshRenderSection& Section : LODData.RenderSections)
		{
			if (!Section.bUnifiedBoneMap || Section.BoneMap.IsEmpty())
			{
				UnifiedBoneMap.Reset();
				return;
			}

			if (SharedBoneMap.IsEmpty())
			{
				SharedBoneMap = Section.BoneMap;
			}
			else if (!Section.BoneMap.IsSharedWith(SharedBoneMap))
			{
				bAllShared = false;
				if (Section.BoneMap != SharedBoneMap)
				{
					UnifiedBoneMap.Reset();
					return;
				}
			}
		}
	}

	UnifiedBoneMap = SharedBoneMap;
	if (!UnifiedBoneMap.IsEmpty() && !bAllShared)
	{
		for (FSkeletalMeshLODRenderData& LODData : LODRenderData)
		{
			for (FSkelMeshRenderSection& Section : LODData.RenderSections)
			{
				Section.BoneMap = UnifiedBoneMap;
			}
		}
	}
}

void FSkeletalMeshRenderData::RemapBoneMaps(TFunctionRef<FBoneIndexType(FBoneIndexType)> RemapFunc)
{
	FSkelMeshBoneMap RemappedUnifiedBoneMap;
	if (!UnifiedBoneMap.IsEmpty())
	{
		TArray<FBoneIndexType> RemappedBones;
		RemappedBones.SetNumUninitialized(UnifiedBoneMap.Num());
		for (int32 Index = 0; Index < UnifiedBoneMap.Num(); ++Index)
		{
			RemappedBones[Index] = RemapFunc(UnifiedBoneMap[Index]);
		}

		RemappedUnifiedBoneMap = FSkelMeshBoneMap(MoveTemp(RemappedBones));
	}

	for (FSkeletalMeshLODRenderData& LODData : LODRenderData)
	{
		for (FSkelMeshRenderSection& Section : LODData.RenderSections)
		{
			if (Section.BoneMap.IsSharedWith(UnifiedBoneMap))
			{
				Section.BoneMap = RemappedUnifiedBoneMap;
			}
			else
			{
				TArray<FBoneIndexType> RemappedSectionBones;
				RemappedSectionBones.SetNumUninitialized(Section.BoneMap.Num());
				for (int32 Index = 0; Index < Section.BoneMap.Num(); ++Index)
				{
					RemappedSectionBones[Index] = RemapFunc(Section.BoneMap[Index]);
				}

				Section.BoneMap = FSkelMeshBoneMap(MoveTemp(RemappedSectionBones));
			}
		}
	}

	UnifiedBoneMap = MoveTemp(RemappedUnifiedBoneMap);
}
