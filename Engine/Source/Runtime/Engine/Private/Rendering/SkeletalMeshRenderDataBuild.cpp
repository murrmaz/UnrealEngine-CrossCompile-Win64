// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Rendering/SkeletalMeshRenderDataBuild.h"

#if WITH_EDITOR

#include "Algo/Sort.h"
#include "Algo/Unique.h"
#include "BoneWeights.h"
#include "DerivedDataCache.h"
#include "DerivedDataRequestOwner.h"
#include "Editor/IEditorMeshBuilderProvider.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAsset.h"
#include "Engine/SkinnedAssetAsyncCompileUtils.h"
#include "Engine/SkinnedAssetCommon.h"
#include "EngineLogs.h"
#include "Interfaces/ITargetPlatform.h"
#include "MeshUtilities.h"
#include "Modules/ModuleManager.h"
#include "ProfilingDebugging/CookStats.h"
#include "Rendering/MorphTargetBuild.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Rendering/SkeletalMeshRenderDataInputs.h"
#include "Rendering/SoftSkinVertex.h"
#include "RenderUtils.h"
#include "Serialization/LargeMemoryReader.h"
#include "Serialization/LargeMemoryWriter.h"
#include "SkeletalMeshAttributes.h"
#include "SkeletalMeshBuildData.h"
#include "SkeletalMeshOperations.h"
#include "SkeletalMeshTypes.h"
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

void UE::SkeletalMeshRenderData::Cache(FSkeletalMeshRenderData& RenderData, const ITargetPlatform* TargetPlatform, USkinnedAsset* Owner, FSkinnedAssetCompilationContext* ContextPtr)
{
	check(Owner);
	check(ContextPtr);

	TIndirectArray<FSkeletalMeshLODRenderData>& LODRenderData = RenderData.LODRenderData;
	FString& DerivedDataKey = RenderData.DerivedDataKey;

	check(LODRenderData.Num() == 0); // Should only be called on new, empty RenderData
	check(TargetPlatform);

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

	// The key has the build version of the mesh, so the derived data follows it instead of the version of the archive
	const bool bHasWireframe = SkelMeshBuildVersion >= ESkeletalMeshBuildVersion::PolygonWireframe;

	{
		auto SerializeLODModelDDCData = [bHasWireframe](FSkeletalMeshLODModel* LODModel, FArchive& Ar, bool bDirectConversion)
			{
				//Make sure we add everything FSkeletalMeshLODModel got modified by the skeletal mesh builder
				FSkelMeshSection::SerializeDerivedData(Ar, LODModel->Sections, bHasWireframe);
				Ar << LODModel->NumVertices;
				Ar << LODModel->NumTexCoords;
				Ar << LODModel->IndexBuffer;
				Ar << LODModel->ActiveBoneIndices;
				Ar << LODModel->RequiredBones;
				Ar << LODModel->MeshToImportVertexMap;
				Ar << LODModel->MaxImportVertex;
				TArray<uint32>& RawPointIndices = LODModel->GetRawPointIndices();
				Ar << RawPointIndices;

				if (bHasWireframe)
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
				SerializeLODModelDDCData(LODModel, Ar, bUseDirectConversion);
				LODModel->SyncronizeUserSectionsDataArray();
			}

			Serialize(RenderData, Ar, *Owner, bHasWireframe);

			for (int32 LODIndex = 0; LODIndex < LODRenderData.Num(); ++LODIndex)
			{
				FSkeletalMeshLODRenderData& LODData = LODRenderData[LODIndex];
				if (LODData.bStreamedDataInlined)
				{
					break;
				}
				SerializeStreamedLOD(LODData, Ar, *Owner, LODIndex, NeedsCPUAccess(*Owner, LODIndex), bHasWireframe);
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
					&& UE::MorphTargetBuild::DoesCookTargetRequireCPUMorphTangents(*TargetPlatform);
				const EShaderPlatform MorphShaderPlatform = bTargetRequiresCPUMorphTangents
					? UE::MorphTargetBuild::GetCookTargetMorphShaderPlatform(*TargetPlatform)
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
							UE::MorphTargetBuild::GetVertexRanges(LODData.RenderSections),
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

			// Set before the LODs are built, since building them reads it from the render data.
			FSkelMeshBoneMap UnifiedBoneMap(BuildUnifiedBoneMap(Owner));
			RenderData.SetUnifiedBoneMap(UnifiedBoneMap);

			// Meshes that convert their mesh descriptions directly build the LOD models of every LOD up front, so that LODs
			// that do not depend on each other can be built in parallel.
			USkeletalMesh* DirectConversionSkelMesh = bUseDirectConversion ? Cast<USkeletalMesh>(Owner) : nullptr;
			bool bBuildSucceeded = true;

			if (DirectConversionSkelMesh && !GetEditorMeshBuilderProvider()->BuildSkeletalMeshLODs(TargetPlatform, RenderData, DirectConversionSkelMesh))
			{
				UE_LOGF(LogSkeletalMesh, Error, "Failed to build the LOD models of skeletal mesh %ls.", *Owner->GetPathName());
				bBuildSucceeded = false;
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
					RenderData.SetUnifiedBoneMap(UnifiedBoneMap);
				}
			}

			for (int32 LODIndex = 0; LODIndex < SkelMeshModel->LODModels.Num(); LODIndex++)
			{
				if (!DirectConversionSkelMesh && !Owner->BuildLODModel(RenderData, TargetPlatform, LODIndex))
				{
					bBuildSucceeded = false;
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
				FLODBuildSettings BuildSettings;
				BuildSettings.UnifiedBoneMap = UnifiedBoneMap;
				BuildSettings.BuildFlags = VertexBufferBuildFlags;
				BuildSettings.bBuildHalfEdgeBuffers = Owner->HasHalfEdgeBuffer(LODIndex);
				BuildSettings.bNormalizeEightBitSkinWeights = SkelMeshBuildVersion >= ESkeletalMeshBuildVersion::NormalizedEightBitSkinWeights;
				BuildSettings.TargetPlatform = bUseDirectConversion ? TargetPlatform : nullptr;

				BuildFromLODModel(*LODData, *LODModel, LODInfo->VertexAttributes, BuildSettings);
			}

			FLargeMemoryWriter Ar(0, /*bIsPersistent=*/ true);

			int32 MinMorphLODCount = 0;
			if (USkeletalMesh* SkelMeshOwner = Cast<USkeletalMesh>(Owner))
			{
				SkelMeshOwner->GetPartial<FSkeletalMeshBuildData>().RebuildMorphTargetNamesFromLODModels(true);
				MinMorphLODCount = DirectConversionSkelMesh ? SkelMeshModel->LODModels.Num() : SkelMeshOwner->GetNumSourceModels();
			}

			FFinishBuildMorphTargetData::SaveFromLODModels(Ar, Owner->GetMorphTargetNames(), *SkelMeshModel, MinMorphLODCount);

			for (int32 LODIndex = 0; LODIndex < LODRenderData.Num(); ++LODIndex)
			{
				LODRenderData[LODIndex].MorphTargetVertexInfoBuffers.SetEmptyMorphCPUDataOnInitRHI(false);
				SyncMorphTargetMetadata(LODRenderData[LODIndex], *Owner, LODIndex);
			}

			// Serialize the LODModel sections since they are dependent on the reduction
			for (int32 LODIndex = 0; LODIndex < SkelMeshModel->LODModels.Num(); LODIndex++)
			{
				FSkeletalMeshLODModel* LODModel = &(SkelMeshModel->LODModels[LODIndex]);
				SerializeLODModelDDCData(LODModel, Ar, bUseDirectConversion);
			}

			GetEditorMeshBuilderProvider()->PostBuildSkeletalMesh(TargetPlatform, &RenderData, Owner);

			// Serialize the render data
			Serialize(RenderData, Ar, *Owner, bHasWireframe);

			for (int32 LODIndex = 0; LODIndex < LODRenderData.Num(); ++LODIndex)
			{
				FSkeletalMeshLODRenderData& LODData = LODRenderData[LODIndex];
				if (LODData.bStreamedDataInlined)
				{
					break;
				}
				SerializeStreamedLOD(LODData, Ar, *Owner, LODIndex, NeedsCPUAccess(*Owner, LODIndex), bHasWireframe);
			}

			const TConstArrayView<FName> OrderedMorphNames = Owner->GetMorphTargetNames();
			if (!OrderedMorphNames.IsEmpty())
			{
				const bool bTargetRequiresCPUMorphTangents = !TargetPlatform->IsServerOnly()
					&& UE::MorphTargetBuild::DoesCookTargetRequireCPUMorphTangents(*TargetPlatform);
				const EShaderPlatform MorphShaderPlatform = bTargetRequiresCPUMorphTangents
					? UE::MorphTargetBuild::GetCookTargetMorphShaderPlatform(*TargetPlatform)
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
							UE::MorphTargetBuild::GetVertexRanges(LODData.RenderSections),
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

			// Store the data using the built key to avoid DDC corruption, unless the build failed (e.g. Nanite build error).
			if (bBuildSucceeded)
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

void UE::SkeletalMeshRenderData::NormalizeEightBitSkinWeights(TArrayView<FBoneIndexType> InOutInfluenceBones, TArrayView<uint16> InOutInfluenceWeights, int32 InMaxInfluences)
{
	const int32 NumInfluences = InOutInfluenceWeights.Num();
	check(InOutInfluenceBones.Num() == NumInfluences && NumInfluences <= MAX_TOTAL_INFLUENCES);
	if (NumInfluences == 0)
	{
		return;
	}

	// See FBoneWeightsSettings::SetMaxWeightCount
	const int32 MaxInfluences = FMath::Clamp(InMaxInfluences, 1, NumInfluences);

	using FBoneWeight = UE::AnimationCore::FBoneWeight;
	FBoneWeight BoneWeights[MAX_TOTAL_INFLUENCES] = {};

	bool bNeedResort = false;
	uint16 LastWeight = FBoneWeight::GetMaxRawWeight();
	for (int32 Index = 0; Index < NumInfluences; Index++)
	{
		BoneWeights[Index].SetBoneIndex(InOutInfluenceBones[Index]);

		const uint16 Weight = InOutInfluenceWeights[Index];
		BoneWeights[Index].SetRawWeight(Weight);

		if (Weight > LastWeight)
		{
			bNeedResort = true;
		}
		LastWeight = Weight;
	}

	if (bNeedResort)
	{
		Algo::Sort(TArrayView<FBoneWeight>(BoneWeights, NumInfluences), FBoneWeight::DescSortByWeightPredicate);
	}

	int64 TotalInfluenceWeight = 0;
	int32 MaxInfluenceIndex = 0;
	// Weights are sorted, so this discards the weakest influences past MaxInfluences
	for (; MaxInfluenceIndex < MaxInfluences && BoneWeights[MaxInfluenceIndex].GetRawWeight(); MaxInfluenceIndex++)
	{
		TotalInfluenceWeight += BoneWeights[MaxInfluenceIndex].GetRawWeight();
	}

	FMemory::Memzero(InOutInfluenceWeights.GetData(), InOutInfluenceWeights.NumBytes());

	if (MaxInfluenceIndex <= 1)
	{
		InOutInfluenceWeights[0] = TNumericLimits<uint16>::Max();
		InOutInfluenceBones[0] = BoneWeights[0].GetBoneIndex();
	}
	else
	{
		// see TBoneWeights<ContainerAdapter>::NormalizeWeights

		LastWeight = TNumericLimits<uint16>::Max();
		bNeedResort = false;
		int64 Correction = 0;
		for (int32 Index = 0; Index < MaxInfluenceIndex; Index++)
		{
			const int64 ScaledWeight = static_cast<int64>(BoneWeights[Index].GetRawWeight()) * 255 + Correction;
			const uint8 NewWeight    = static_cast<uint8>(FMath::Min(ScaledWeight / TotalInfluenceWeight, static_cast<int64>(255)));
			Correction               = ScaledWeight - static_cast<int64>(NewWeight) * TotalInfluenceWeight;
			// Map from 8-bit range to 16-bit range.
			BoneWeights[Index].SetRawWeight((static_cast<uint16>(NewWeight) << 8) | NewWeight);

			// Due to error distribution, we can end up with weights out of order again.
			if (BoneWeights[Index].GetRawWeight() > LastWeight)
			{
				bNeedResort = true;
			}
			LastWeight = BoneWeights[Index].GetRawWeight();
		}

		if (bNeedResort)
		{
			Algo::Sort(TArrayView<FBoneWeight>(BoneWeights, MaxInfluenceIndex), FBoneWeight::DescSortByWeightPredicate);
		}

		for (int32 Index = 0; Index < MaxInfluenceIndex; Index++)
		{
			InOutInfluenceBones[Index] = BoneWeights[Index].GetBoneIndex();
			InOutInfluenceWeights[Index] = BoneWeights[Index].GetRawWeight();
		}
	}
}

static EPixelFormat GetVertexAttributePixelFormat(ESkeletalMeshVertexAttributeDataType DataType)
{
	switch (DataType)
	{
	case ESkeletalMeshVertexAttributeDataType::Float:
		return PF_R32_FLOAT;
	case ESkeletalMeshVertexAttributeDataType::HalfFloat:
		return PF_R16F;
	case ESkeletalMeshVertexAttributeDataType::NUInt8:
		return PF_R8;
	default:
		checkNoEntry();
		return PF_Unknown;
	}
}

void UE::SkeletalMeshRenderData::BuildFromLODModel(
	FSkeletalMeshLODRenderData& OutLODRenderData,
	const FSkeletalMeshLODModel& LODModel,
	TConstArrayView<FSkeletalMeshVertexAttributeInfo> VertexAttributeInfos,
	const FLODBuildSettings& BuildSettings)
{
	const ESkeletalMeshVertexFlags BuildFlags = BuildSettings.BuildFlags;

	const bool bUseFullPrecisionUVs = EnumHasAllFlags(BuildFlags, ESkeletalMeshVertexFlags::UseFullPrecisionUVs);
	const bool bUseHighPrecisionTangentBasis = EnumHasAllFlags(BuildFlags, ESkeletalMeshVertexFlags::UseHighPrecisionTangentBasis);
	const bool bHasVertexColors = EnumHasAllFlags(BuildFlags, ESkeletalMeshVertexFlags::HasVertexColors);
	const bool bUseBackwardsCompatibleF16TruncUVs = EnumHasAllFlags(BuildFlags, ESkeletalMeshVertexFlags::UseBackwardsCompatibleF16TruncUVs);
	const bool bUseHighPrecisionWeights = EnumHasAllFlags(BuildFlags, ESkeletalMeshVertexFlags::UseHighPrecisionWeights);

	const FSkeletalMeshUnifiedBoneIndices UnifiedBoneIndices(BuildSettings.UnifiedBoneMap);

	TArray<FSkelMeshRenderSection>& RenderSections = OutLODRenderData.RenderSections;
	FStaticMeshVertexBuffers& StaticVertexBuffers = OutLODRenderData.StaticVertexBuffers;
	FSkinWeightVertexBuffer& SkinWeightVertexBuffer = OutLODRenderData.SkinWeightVertexBuffer;

	// Copy required info from source sections
	RenderSections.Empty();
	for (const FSkelMeshSection& ModelSection : LODModel.Sections)
	{
		FSkelMeshRenderSection& NewRenderSection = RenderSections.Emplace_GetRef();
		NewRenderSection.MaterialIndex = ModelSection.MaterialIndex;
		NewRenderSection.BaseIndex = ModelSection.BaseIndex;
		NewRenderSection.NumTriangles = ModelSection.NumTriangles;
		NewRenderSection.WireframeBaseIndex = ModelSection.WireframeBaseIndex;
		NewRenderSection.NumWireLines = ModelSection.NumWireLines;
		NewRenderSection.bRecomputeTangent = ModelSection.bRecomputeTangent;
		NewRenderSection.RecomputeTangentsVertexMaskChannel = ModelSection.RecomputeTangentsVertexMaskChannel;
		NewRenderSection.bCastShadow = ModelSection.bCastShadow;
		NewRenderSection.bVisibleInRayTracing = ModelSection.bVisibleInRayTracing;
		NewRenderSection.BaseVertexIndex = ModelSection.BaseVertexIndex;
		NewRenderSection.ClothMappingDataLODs = ModelSection.ClothMappingDataLODs;
		NewRenderSection.NumVertices = ModelSection.NumVertices;
		NewRenderSection.MaxBoneInfluences = ModelSection.MaxBoneInfluences;
		NewRenderSection.CorrespondClothAssetIndex = ModelSection.CorrespondClothAssetIndex;
		NewRenderSection.ClothingData = ModelSection.ClothingData;
		NewRenderSection.DuplicatedVerticesBuffer.Init(ModelSection.NumVertices, ModelSection.OverlappingVertices);
		NewRenderSection.bDisabled = ModelSection.bDisabled;

		if (UnifiedBoneIndices.IsValid())
		{
			NewRenderSection.BoneMap = BuildSettings.UnifiedBoneMap;
			NewRenderSection.bUnifiedBoneMap = true;
		}
		else
		{
			NewRenderSection.BoneMap = FSkelMeshBoneMap(ModelSection.BoneMap);
			NewRenderSection.bUnifiedBoneMap = false;
		}
	}

	TArray<FSoftSkinVertex> Vertices;
	LODModel.GetVertices(Vertices, &UnifiedBoneIndices);

	// match UV and tangent precision for mesh vertex buffer to setting from parent mesh
	StaticVertexBuffers.StaticMeshVertexBuffer.SetUseFullPrecisionUVs(bUseFullPrecisionUVs);
	StaticVertexBuffers.StaticMeshVertexBuffer.SetUseHighPrecisionTangentBasis(bUseHighPrecisionTangentBasis);

	// init vertex buffer with the vertex array
	StaticVertexBuffers.PositionVertexBuffer.Init(Vertices.Num());
	StaticVertexBuffers.StaticMeshVertexBuffer.Init(Vertices.Num(), LODModel.NumTexCoords);

	for (int32 i = 0; i < Vertices.Num(); i++)
	{
		StaticVertexBuffers.PositionVertexBuffer.VertexPosition(i) = Vertices[i].Position;
		StaticVertexBuffers.StaticMeshVertexBuffer.SetVertexTangents(i, Vertices[i].TangentX, Vertices[i].TangentY, Vertices[i].TangentZ);
		for (uint32 j = 0; j < LODModel.NumTexCoords; j++)
		{
			StaticVertexBuffers.StaticMeshVertexBuffer.SetVertexUV(i, j, Vertices[i].UVs[j], bUseBackwardsCompatibleF16TruncUVs);
		}
	}

	if (!bUseHighPrecisionWeights && BuildSettings.bNormalizeEightBitSkinWeights)
	{
		for (FSoftSkinVertex& Vertex: Vertices)
		{
			NormalizeEightBitSkinWeights(Vertex.InfluenceBones, Vertex.InfluenceWeights);
		}
	}
	else if (!bUseHighPrecisionWeights)
	{
		// Legacy path, kept for meshes whose build version predates ESkeletalMeshBuildVersion::NormalizedEightBitSkinWeights.
		// Re-normalize the weights for 8-bits to ensure that they are distributed using the old algorithm
		// from MeshUtilities.cpp.
		// Note that this biases the first influence when the total weight isn't 255.
		uint8 InfluenceWeights[MAX_TOTAL_INFLUENCES] = {0};

		for (FSoftSkinVertex& Vertex: Vertices)
		{
			uint32	TotalInfluenceWeight = 0;
			int32	MaxInfluenceIndex = 0;
			for (; MaxInfluenceIndex < MAX_TOTAL_INFLUENCES && Vertex.InfluenceWeights[MaxInfluenceIndex]; MaxInfluenceIndex++)
			{
				InfluenceWeights[MaxInfluenceIndex] = static_cast<uint8>(Vertex.InfluenceWeights[MaxInfluenceIndex] >> 8);
				if (InfluenceWeights[MaxInfluenceIndex] == 0)
				{
					break;
				}
				TotalInfluenceWeight += InfluenceWeights[MaxInfluenceIndex];
			}
			InfluenceWeights[0] += 255 - TotalInfluenceWeight;

			FMemory::Memzero(Vertex.InfluenceWeights);
			for (int32 Index = 0; Index < MaxInfluenceIndex; Index++)
			{
				// Map from 8-bit range to 16-bit range.
				Vertex.InfluenceWeights[Index] = (static_cast<uint16>(InfluenceWeights[Index]) << 8) | InfluenceWeights[Index];
			}
		}
	}

	// Init skin weight buffer
	SkinWeightVertexBuffer.SetNeedsCPUAccess(true);
	SkinWeightVertexBuffer.SetMaxBoneInfluences(LODModel.GetMaxBoneInfluences());

	if (UnifiedBoneIndices.IsValid())
	{
		SkinWeightVertexBuffer.SetUse16BitBoneIndex(UnifiedBoneIndices.GetNumUnifiedBones() > 256);
	}
	else
	{
		SkinWeightVertexBuffer.SetUse16BitBoneIndex(LODModel.DoSectionsUse16BitBoneIndex());
	}

	SkinWeightVertexBuffer.SetUse16BitBoneWeight(bUseHighPrecisionWeights);

	static_assert(sizeof(FSoftSkinVertex::InfluenceBones) == sizeof(FSkinWeightInfo::InfluenceBones));
	static_assert(sizeof(FSoftSkinVertex::InfluenceWeights) == sizeof(FSkinWeightInfo::InfluenceWeights));

	{
		TArray<FSkinWeightInfo> SkinWeights;
		SkinWeights.AddUninitialized(Vertices.Num());
		for (int32 VertexIndex = 0; VertexIndex < Vertices.Num(); VertexIndex++)
		{
			const FSoftSkinVertex& SrcVertex = Vertices[VertexIndex];
			FSkinWeightInfo& DstWeights = SkinWeights[VertexIndex];
			FMemory::Memcpy(DstWeights.InfluenceBones, SrcVertex.InfluenceBones, sizeof(DstWeights.InfluenceBones));
			FMemory::Memcpy(DstWeights.InfluenceWeights, SrcVertex.InfluenceWeights, sizeof(DstWeights.InfluenceWeights));
		}
		SkinWeightVertexBuffer = SkinWeights;
	}

	// Init the color buffer if this mesh has vertex colors.
	if (bHasVertexColors && Vertices.Num() > 0 && StaticVertexBuffers.ColorVertexBuffer.GetAllocatedSize() == 0)
	{
		StaticVertexBuffers.ColorVertexBuffer.InitFromColorArray(&Vertices[0].Color, Vertices.Num(), sizeof(FSoftSkinVertex));
	}

	if (LODModel.HasClothData())
	{
		TArray<FMeshToMeshVertData> MappingData;
		TArray<FClothBufferIndexMapping> ClothIndexMapping;
		LODModel.GetClothMappingData(MappingData, ClothIndexMapping);
		OutLODRenderData.ClothVertexBuffer.Init(MappingData, ClothIndexMapping);
	}

	const uint8 DataTypeSize = (LODModel.NumVertices < MAX_uint16) ? sizeof(uint16) : sizeof(uint32);

	OutLODRenderData.MultiSizeIndexContainer.RebuildIndexBuffer(DataTypeSize, LODModel.IndexBuffer);

	if (!LODModel.WireframeIndexBuffer.IsEmpty())
	{
		OutLODRenderData.MultiSizeWireframeIndexContainer.RebuildIndexBuffer(DataTypeSize, LODModel.WireframeIndexBuffer);
	}
	else
	{
		// This deletes the index buffer without affecting the owner name.
		OutLODRenderData.MultiSizeWireframeIndexContainer = FMultiSizeIndexContainer();
	}

	IMeshUtilities& MeshUtilities = FModuleManager::Get().LoadModuleChecked<IMeshUtilities>("MeshUtilities");

	// MorphTargetVertexInfoBuffers are created in InitResources

	OutLODRenderData.SkinWeightProfilesData.Init(&SkinWeightVertexBuffer);
	// Generate runtime version of skin weight profile data, containing all required per-skin weight override data
	for (const auto& Pair : LODModel.SkinWeightProfiles)
	{
		FRuntimeSkinWeightProfileData& Override = OutLODRenderData.SkinWeightProfilesData.AddOverrideData(Pair.Key);
		MeshUtilities.GenerateRuntimeSkinWeightData(
			&LODModel,
			Pair.Value.SkinWeights,
			bUseHighPrecisionWeights,
			Override,
			&UnifiedBoneIndices,
			BuildSettings.bNormalizeEightBitSkinWeights);
	}

	for (const FSkeletalMeshVertexAttributeInfo& VertexAttributeInfo: VertexAttributeInfos)
	{
		// Respect per-platform EnabledForRender overrides on direct-conversion builds (matching BuildSkeletalMesh
		// and ComputeDeriveDataCacheKey). Callers that disable an attribute for a target platform intentionally
		// omit its render buffer on that platform.
		const bool bEnabledForRender = BuildSettings.TargetPlatform
			? VertexAttributeInfo.EnabledForRender.GetValueForPlatform(*BuildSettings.TargetPlatform->IniPlatformName())
			: VertexAttributeInfo.IsEnabledForRender();
		if (!bEnabledForRender)
		{
			continue;
		}

		const FSkeletalMeshModelVertexAttribute* VertexAttribute = LODModel.VertexAttributes.Find(VertexAttributeInfo.Name);
		if (ensure(VertexAttribute))
		{
			OutLODRenderData.VertexAttributeBuffers.AddAttribute(
				VertexAttributeInfo.Name,
				GetVertexAttributePixelFormat(VertexAttributeInfo.DataType),
				LODModel.NumVertices,
				VertexAttribute->ComponentCount,
				VertexAttribute->Values);
		}
	}

	if (BuildSettings.bBuildHalfEdgeBuffers)
	{
		OutLODRenderData.HalfEdgeBuffer.Init(*OutLODRenderData.MultiSizeIndexContainer.GetIndexBuffer(), StaticVertexBuffers.PositionVertexBuffer);
	}

	OutLODRenderData.ActiveBoneIndices = LODModel.ActiveBoneIndices;
	OutLODRenderData.RequiredBones = LODModel.RequiredBones;

	// When a unified bone map is active, every section must share the exact same BoneMap.
	// That's the defining invariant of unified bone maps — all sections index into one
	// shared set of bone transforms. If section BoneMaps diverge in size or contents,
	// vertex bone indices reference different bones depending on which section they're in,
	// defeating the purpose of unified maps and causing rendering artifacts.
	if (UnifiedBoneIndices.IsValid() && RenderSections.Num() > 0)
	{
		const FSkelMeshBoneMap& ReferenceBoneMap = RenderSections[0].BoneMap;
		for (int32 SectionIndex = 1; SectionIndex < RenderSections.Num(); ++SectionIndex)
		{
			const FSkelMeshBoneMap& SectionBoneMap = RenderSections[SectionIndex].BoneMap;
			if (SectionBoneMap.Num() != ReferenceBoneMap.Num())
			{
				UE_LOGF(LogSkeletalMesh, Error,
					"Unified BoneMap invariant violated: section %d has BoneMap size %d but section 0 has size %d",
					SectionIndex, SectionBoneMap.Num(), ReferenceBoneMap.Num());
				continue;
			}

			for (int32 BoneMapIndex = 0; BoneMapIndex < SectionBoneMap.Num(); ++BoneMapIndex)
			{
				if (SectionBoneMap[BoneMapIndex] != ReferenceBoneMap[BoneMapIndex])
				{
					UE_LOGF(LogSkeletalMesh, Error,
						"Unified BoneMap invariant violated: section %d BoneMap[%d] = %u, but section 0 BoneMap[%d] = %u",
						SectionIndex, BoneMapIndex, SectionBoneMap[BoneMapIndex],
						BoneMapIndex, ReferenceBoneMap[BoneMapIndex]);
					break; // One error per section is enough.
				}
			}
		}
	}
}

#endif // WITH_EDITOR

