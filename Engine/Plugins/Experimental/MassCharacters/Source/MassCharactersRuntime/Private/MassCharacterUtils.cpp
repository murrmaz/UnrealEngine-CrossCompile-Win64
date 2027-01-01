// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MassCharacterUtils.h"

#include "BoneIndices.h"
#include "Containers/Array.h"
#include "Containers/Ticker.h"
#include "Engine/SkeletalMesh.h"
#include "HAL/PlatformProperties.h"
#include "HAL/UnrealMemory.h"
#include "MassCharacterTypes.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/AssertionMacros.h"
#include "Misc/Optional.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "ReferenceSkeleton.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Rendering/SkinWeightVertexBuffer.h"
#include "RenderingThread.h"
#include "SkinnedMeshComponentScopes.h"
#include "Templates/UnrealTemplate.h"
#include "UObject/StrongObjectPtr.h"

namespace UE::MassCharacters
{
	struct FUnifiedBoneMapConversionData
	{
		TStrongObjectPtr<USkeletalMesh> Mesh;
		FSkeletalMeshRenderData* RenderData = nullptr;
		TArray<FBoneIndexType> UnifiedMap;
		TArray<uint16> MeshToUnifiedMap;
		TArray<TUniquePtr<FSkinWeightVertexBuffer>> SkinWeightBuffers;	// Empty during sync conversion
		int32 NumMeshBones = 0;
	};

	namespace Private
	{
		static FSkeletalMeshRenderData* GetConvertibleRenderData(USkeletalMesh* Mesh)
		{
			if (!Mesh)
			{
				return nullptr;
			}

			FSkeletalMeshRenderData* RenderData = Mesh->GetResourceForRendering();
			if (RenderData == nullptr || RenderData->HasUnifiedBoneMap())
			{
				return nullptr;
			}

			const bool bRequireCPUAccessFlag = FPlatformProperties::RequiresCookedData();
			for (const FSkeletalMeshLODRenderData& LODData : RenderData->LODRenderData)
			{
				const FSkinWeightVertexBuffer& SkinWeights = LODData.SkinWeightVertexBuffer;
				uint32 MaxSectionVertexEnd = 0;
				for (const FSkelMeshRenderSection& Section : LODData.RenderSections)
				{
					if (Section.NumVertices > 0)
					{
						if (Section.BaseVertexIndex > SkinWeights.GetNumVertices()
							|| Section.NumVertices > SkinWeights.GetNumVertices() - Section.BaseVertexIndex)
						{
							return nullptr;
						}
						MaxSectionVertexEnd = FMath::Max(MaxSectionVertexEnd, Section.BaseVertexIndex + Section.NumVertices);
					}
				}

				if (MaxSectionVertexEnd == 0 && SkinWeights.GetNumVertices() == 0)
				{
					continue;
				}

				// Cooked builds discard CPU skin weights after upload unless the access flag is set.
				if (bRequireCPUAccessFlag && !SkinWeights.GetNeedsCPUAccess())
				{
					return nullptr;
				}

				const FSkinWeightDataVertexBuffer* DataBuffer = SkinWeights.GetDataVertexBuffer();
				if (DataBuffer == nullptr || DataBuffer->GetWeightData() == nullptr || DataBuffer->GetVertexDataSize() == 0)
				{
					return nullptr;
				}

				if (SkinWeights.GetVariableBonesPerVertex())
				{
					const FSkinWeightLookupVertexBuffer* LookupBuffer = SkinWeights.GetLookupVertexBuffer();
					if (LookupBuffer == nullptr || LookupBuffer->GetLookupData() == nullptr || LookupBuffer->GetNumVertices() < SkinWeights.GetNumVertices())
					{
						return nullptr;
					}
				}
			}

			return RenderData;
		}

		static void BuildUnifiedBoneMaps(FUnifiedBoneMapConversionData& MeshData)
		{
			// Match the cook pipeline's sorted union of section bone maps across all LODs.
			for (const FSkeletalMeshLODRenderData& LODData : MeshData.RenderData->LODRenderData)
			{
				for (const FSkelMeshRenderSection& Section : LODData.RenderSections)
				{
					for (const FBoneIndexType BoneIndex : Section.BoneMap)
					{
						MeshData.UnifiedMap.AddUnique(BoneIndex);
					}
				}
			}

			MeshData.UnifiedMap.Sort();

			MeshData.MeshToUnifiedMap.Init(0xFFFF, MeshData.NumMeshBones);
			for (int32 UnifiedIdx = 0; UnifiedIdx < MeshData.UnifiedMap.Num(); ++UnifiedIdx)
			{
				const FBoneIndexType MeshBone = MeshData.UnifiedMap[UnifiedIdx];
				if (MeshBone < MeshData.NumMeshBones)
				{
					MeshData.MeshToUnifiedMap[MeshBone] = static_cast<uint16>(UnifiedIdx);
				}
			}
		}

		/** An 8 bit skin weight buffer truncates unified indices past 255 on write, which corrupts skinning silently. */
		static bool DoUnifiedIndicesFit(const FUnifiedBoneMapConversionData& MeshData)
		{
			if (MeshData.UnifiedMap.Num() <= MAX_uint8 + 1)
			{
				return true;
			}

			for (int32 LODIndex = 0; LODIndex < MeshData.RenderData->LODRenderData.Num(); ++LODIndex)
			{
				const FSkeletalMeshLODRenderData& LODData = MeshData.RenderData->LODRenderData[LODIndex];
				const FSkinWeightVertexBuffer& SkinWeights = LODData.SkinWeightVertexBuffer;
				if (LODData.RenderSections.IsEmpty() || SkinWeights.GetNumVertices() == 0)
				{
					continue;
				}

				if (!SkinWeights.Use16BitBoneIndex())
				{
					UE_LOGF(LogMassCharacters, Warning,
						"SkeletalMesh '%ls' needs %d unified bones but LOD %d stores 8 bit bone indices. It is not converted.",
						*GetNameSafe(MeshData.Mesh.Get()), MeshData.UnifiedMap.Num(), LODIndex);
					return false;
				}
			}
			return true;
		}

		static bool BeginReleaseSkinWeightResources(FSkeletalMeshRenderData& RenderData)
		{
			if (!RenderData.IsInitialized())
			{
				return false;
			}

			for (FSkeletalMeshLODRenderData& LODData : RenderData.LODRenderData)
			{
				LODData.SkinWeightVertexBuffer.BeginReleaseResources();
			}

			return true;
		}

		static void RemapLODSkinWeightBoneIndices(
			const FUnifiedBoneMapConversionData& MeshData,
			FSkeletalMeshLODRenderData& LODData,
			FSkinWeightVertexBuffer* SkinWeightVertexBuffer = nullptr)
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(MassCharacters_RemapLODSkinWeightBoneIndices);

			if (!SkinWeightVertexBuffer)
			{
				SkinWeightVertexBuffer = &LODData.SkinWeightVertexBuffer;
			}

			TArray<uint16> Remap;
			for (const FSkelMeshRenderSection& Section : LODData.RenderSections)
			{
				const TConstArrayView<FBoneIndexType> OldBoneMap = Section.BoneMap;
				Remap.Reset(OldBoneMap.Num());
				Remap.AddUninitialized(OldBoneMap.Num());
				for (int32 LocalIdx = 0; LocalIdx < OldBoneMap.Num(); ++LocalIdx)
				{
					const FBoneIndexType MeshBone = OldBoneMap[LocalIdx];
					Remap[LocalIdx] = (MeshBone < MeshData.NumMeshBones) ? MeshData.MeshToUnifiedMap[MeshBone] : 0;
				}

				for (uint32 VertIdx = 0; VertIdx < Section.NumVertices; ++VertIdx)
				{
					const uint32 GlobalVertIdx = Section.BaseVertexIndex + VertIdx;
					// Variable influence buffers hold fewer influences than the section maximum, and SetBoneIndex asserts past them.
					uint32 InfluenceOffset = 0;
					uint32 InfluenceCount = 0;
					SkinWeightVertexBuffer->GetVertexInfluenceOffsetCount(GlobalVertIdx, InfluenceOffset, InfluenceCount);
					for (uint32 Inf = 0; Inf < InfluenceCount; ++Inf)
					{
						const uint32 LocalBone = SkinWeightVertexBuffer->GetBoneIndex(GlobalVertIdx, Inf);
						if (LocalBone < static_cast<uint32>(Remap.Num()))
						{
							SkinWeightVertexBuffer->SetBoneIndex(GlobalVertIdx, Inf, Remap[LocalBone]);
						}
					}
				}
			}
		}

		static void ApplyUnifiedBoneMap(FSkeletalMeshLODRenderData& LODData, const FSkelMeshBoneMap& UnifiedMap)
		{
			for (FSkelMeshRenderSection& Section : LODData.RenderSections)
			{
				Section.BoneMap = UnifiedMap;
				Section.bUnifiedBoneMap = true;
			}
		}

		static TUniquePtr<FSkinWeightVertexBuffer> CopySkinWeightBuffer(const FSkinWeightVertexBuffer& Source)
		{
			TUniquePtr<FSkinWeightVertexBuffer> Copy = MakeUnique<FSkinWeightVertexBuffer>(Source);
			const uint32 NumVertices = Source.GetNumVertices();
			if (NumVertices > 0)
			{
				if (Source.GetVariableBonesPerVertex())
				{
					// CopyDataFromBuffer sizes variable buffers from NumBoneWeights, so seed it before copying.
					Copy->GetDataVertexBuffer()->Init(Source.GetDataVertexBuffer()->GetNumBoneWeights(), NumVertices);
					Copy->CopySkinWeightRawDataFromBuffer(
						Source.GetDataVertexBuffer()->GetWeightData(),
						Source.GetLookupVertexBuffer()->GetLookupData(),
						NumVertices);
				}
				else
				{
					Copy->CopySkinWeightRawDataFromBuffer(Source.GetDataVertexBuffer()->GetWeightData(), NumVertices);
					if (Source.GetLookupVertexBuffer()->GetNumVertices() > 0 && Source.GetLookupVertexBuffer()->GetLookupData() != nullptr)
					{
						Copy->RebuildLookupVertexBuffer();
						uint8* LookupData = const_cast<uint8*>(Copy->GetLookupVertexBuffer()->GetLookupData());
						const uint32 CopySize = FMath::Min(Copy->GetLookupVertexBuffer()->GetVertexDataSize(), Source.GetLookupVertexBuffer()->GetVertexDataSize());
						if (LookupData != nullptr && CopySize > 0)
						{
							FMemory::Memcpy(LookupData, Source.GetLookupVertexBuffer()->GetLookupData(), CopySize);
						}
					}
				}
			}

			Copy->SetOwnerName(Source.GetDataVertexBuffer()->GetOwnerName());
			return Copy;
		}
	}

	FUnifiedBoneMapConversionTask::FUnifiedBoneMapConversionTask()
		: Data(MakeUnique<FUnifiedBoneMapConversionData>())
	{
	}

	FUnifiedBoneMapConversionTask::~FUnifiedBoneMapConversionTask() = default;

	const UE::Tasks::FTask& FUnifiedBoneMapConversionTask::GetTask() const
	{
		return Task;
	}

	void SkeletalMeshUtils::ConvertToUnifiedBoneMap(TArrayView<TObjectPtr<USkeletalMesh>> Meshes)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(MassCharacters_ConvertToUnifiedBoneMap);

		TArray<FUnifiedBoneMapConversionData> MeshDatas;
		MeshDatas.Reserve(Meshes.Num());

		bool bAnyResourcesReleased = false;
		for (const TObjectPtr<USkeletalMesh>& Mesh : Meshes)
		{
			FSkeletalMeshRenderData* RenderData = Private::GetConvertibleRenderData(Mesh);
			if (!RenderData)
			{
				continue;
			}

			FUnifiedBoneMapConversionData MeshData;
			MeshData.Mesh.Reset(Mesh);
			MeshData.RenderData = RenderData;
			MeshData.NumMeshBones = Mesh->GetRefSkeleton().GetNum();
			Private::BuildUnifiedBoneMaps(MeshData);
			if (!Private::DoUnifiedIndicesFit(MeshData))
			{
				continue;
			}

			bAnyResourcesReleased |= Private::BeginReleaseSkinWeightResources(*RenderData);
			MeshDatas.Add(MoveTemp(MeshData));
		}

		TOptional<FSkinnedMeshComponentRecreateRenderStateContext> RecreateRenderStateContext;
		if (MeshDatas.Num() > 0)
		{
			TArray<USkinnedAsset*> ModifiedMeshes;
			ModifiedMeshes.Reserve(MeshDatas.Num());
			for (const FUnifiedBoneMapConversionData& MeshData : MeshDatas)
			{
				ModifiedMeshes.Add(MeshData.Mesh.Get());
			}

			RecreateRenderStateContext.Emplace(MakeArrayView(ModifiedMeshes));

			// The context already flushes when it detaches components.
			if (bAnyResourcesReleased && RecreateRenderStateContext->NumComponents() == 0)
			{
				FlushRenderingCommands();
			}
		}

		for (FUnifiedBoneMapConversionData& MeshData : MeshDatas)
		{
			const FSkelMeshBoneMap SharedUnifiedMap(MoveTemp(MeshData.UnifiedMap));
			for (FSkeletalMeshLODRenderData& LODData : MeshData.RenderData->LODRenderData)
			{
				Private::RemapLODSkinWeightBoneIndices(MeshData, LODData);
				Private::ApplyUnifiedBoneMap(LODData, SharedUnifiedMap);
				if (MeshData.RenderData->IsInitialized())
				{
					LODData.SkinWeightVertexBuffer.BeginInitResources();
				}
			}

			MeshData.RenderData->InitUnifiedBoneMapFromLODs();
			UE_LOGF(LogMassCharacters, Verbose, "Converted SkeletalMesh '%ls' to a unified bone map (%d unified bones, %d mesh bones)",
				*MeshData.RenderData->OwnerName.ToString(), MeshData.RenderData->GetUnifiedBoneMap().Num(), MeshData.NumMeshBones);
		}

		RecreateRenderStateContext.Reset();

		UE_LOGF(LogMassCharacters, Verbose, "Converted %d/%d SkeletalMesh assets to unified bone maps", MeshDatas.Num(), Meshes.Num());
	}

	TSharedPtr<FUnifiedBoneMapConversionTask> SkeletalMeshUtils::StartConvertToUnifiedBoneMap(USkeletalMesh* Mesh)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(MassCharacters_StartConvertToUnifiedBoneMap);

		check(IsInGameThread());

		FSkeletalMeshRenderData* RenderData = Private::GetConvertibleRenderData(Mesh);
		if (!RenderData)
		{
			return nullptr;
		}

		TSharedPtr<FUnifiedBoneMapConversionTask> Instance = MakeShareable(new FUnifiedBoneMapConversionTask());
		FUnifiedBoneMapConversionData& MeshData = *Instance->Data;
		MeshData.Mesh.Reset(Mesh);
		MeshData.RenderData = RenderData;
		MeshData.NumMeshBones = Mesh->GetRefSkeleton().GetNum();
		Private::BuildUnifiedBoneMaps(MeshData);
		if (!Private::DoUnifiedIndicesFit(MeshData))
		{
			return nullptr;
		}

		Instance->Data->SkinWeightBuffers.Reserve(RenderData->LODRenderData.Num());
		for (const FSkeletalMeshLODRenderData& LODData : RenderData->LODRenderData)
		{
			Instance->Data->SkinWeightBuffers.Add(Private::CopySkinWeightBuffer(LODData.SkinWeightVertexBuffer));
		}

		// The async work here is remapping bone indices in the vertex buffers
		Instance->Task = UE::Tasks::Launch(TEXT("MassCharacters.ConvertToUnifiedBoneMap"), [Instance]()
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(MassCharacters_ConvertToUnifiedBoneMapAsync_Worker);

			const FUnifiedBoneMapConversionData& ConversionData = *Instance->Data;
			for (int32 LODIndex = 0; LODIndex < ConversionData.RenderData->LODRenderData.Num(); ++LODIndex)
			{
				Private::RemapLODSkinWeightBoneIndices(ConversionData, ConversionData.RenderData->LODRenderData[LODIndex], ConversionData.SkinWeightBuffers[LODIndex].Get());
			}
		});

		return Instance;
	}

	void SkeletalMeshUtils::FinalizeConvertToUnifiedBoneMap(TArrayView<TSharedPtr<FUnifiedBoneMapConversionTask>> Instances)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(MassCharacters_FinalizeConvertToUnifiedBoneMap);

		check(IsInGameThread());

		TArray<FUnifiedBoneMapConversionTask*> PendingInstances;
		TArray<USkinnedAsset*> ModifiedMeshes;
		PendingInstances.Reserve(Instances.Num());
		ModifiedMeshes.Reserve(Instances.Num());

		bool bAnyResourcesReleased = false;
		for (const TSharedPtr<FUnifiedBoneMapConversionTask>& Instance : Instances)
		{
			if (!Instance || !Instance->Data)
			{
				continue;
			}

			Instance->Task.Wait();

			FUnifiedBoneMapConversionData& MeshData = *Instance->Data;
			if (MeshData.RenderData->HasUnifiedBoneMap())
			{
				Instance->Data.Reset();
				continue;
			}

			if (ModifiedMeshes.Contains(Instance->Data->Mesh.Get()))
			{
				continue;
			}

			PendingInstances.Add(Instance.Get());
			ModifiedMeshes.Add(Instance->Data->Mesh.Get());

			bAnyResourcesReleased |= Private::BeginReleaseSkinWeightResources(*MeshData.RenderData);
		}

		if (PendingInstances.IsEmpty())
		{
			return;
		}

		{
			FSkinnedMeshComponentRecreateRenderStateContext RecreateRenderStateContext(MakeArrayView(ModifiedMeshes));

			// The context already flushes when it detaches components.
			if (bAnyResourcesReleased && RecreateRenderStateContext.NumComponents() == 0)
			{
				FlushRenderingCommands();
			}

			for (FUnifiedBoneMapConversionTask* Instance : PendingInstances)
			{
				FUnifiedBoneMapConversionData& MeshData = *Instance->Data;
				const FSkelMeshBoneMap SharedUnifiedMap(MoveTemp(MeshData.UnifiedMap));
				for (int32 LODIndex = 0; LODIndex < MeshData.RenderData->LODRenderData.Num(); ++LODIndex)
				{
					FSkeletalMeshLODRenderData& LODData = MeshData.RenderData->LODRenderData[LODIndex];
					Swap(LODData.SkinWeightVertexBuffer, *Instance->Data->SkinWeightBuffers[LODIndex]);
					Private::ApplyUnifiedBoneMap(LODData, SharedUnifiedMap);
					if (MeshData.RenderData->IsInitialized())
					{
						LODData.SkinWeightVertexBuffer.BeginInitResources();
					}
				}

				MeshData.RenderData->InitUnifiedBoneMapFromLODs();
				UE_LOGF(LogMassCharacters, Verbose, "Converted SkeletalMesh '%ls' to a unified bone map (%d unified bones, %d mesh bones)",
					*MeshData.RenderData->OwnerName.ToString(), MeshData.RenderData->GetUnifiedBoneMap().Num(), MeshData.NumMeshBones);
			}
		}

		for (const TSharedPtr<FUnifiedBoneMapConversionTask>& Instance : Instances)
		{
			if (Instance)
			{
				Instance->Data.Reset();
			}
		}

		UE_LOGF(LogMassCharacters, Verbose, "Converted %d/%d SkeletalMesh assets to unified bone maps asynchronously", PendingInstances.Num(), Instances.Num());
	}

	void SkeletalMeshUtils::ConvertToUnifiedBoneMapAsync(TArrayView<TObjectPtr<USkeletalMesh>> Meshes, TFunction<void()> CompletionCallback)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(MassCharacters_ConvertToUnifiedBoneMapAsync);

		check(IsInGameThread());

		TArray<TSharedPtr<FUnifiedBoneMapConversionTask>> Instances;
		TArray<UE::Tasks::FTask> Tasks;
		Instances.Reserve(Meshes.Num());
		Tasks.Reserve(Meshes.Num());
		for (const TObjectPtr<USkeletalMesh>& Mesh : Meshes)
		{
			TSharedPtr<FUnifiedBoneMapConversionTask> Instance = StartConvertToUnifiedBoneMap(Mesh);
			if (Instance)
			{
				Tasks.Add(Instance->GetTask());
				Instances.Add(MoveTemp(Instance));
			}
		}

		// Wait for all of the launched tasks to complete before finalizing on the GameThread
		UE::Tasks::Launch(TEXT("MassCharacters.UnifiedBoneMapCoversionAsyncComplete"),
			[Instances = MoveTemp(Instances), CompletionCallback = MoveTemp(CompletionCallback)]() mutable
			{
				ExecuteOnGameThread(TEXT("MassCharacters.FinalizeUnifiedBoneMapConversion"),
					[Instances = MoveTemp(Instances), CompletionCallback = MoveTemp(CompletionCallback)]() mutable
					{
						FinalizeConvertToUnifiedBoneMap(Instances);
						if (CompletionCallback)
						{
							CompletionCallback();
						}
					});
			}, UE::Tasks::Prerequisites(Tasks));
	}
}
