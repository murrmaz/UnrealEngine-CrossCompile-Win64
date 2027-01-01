// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Rendering/SkeletalMeshRenderDataInputs.h"

#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAsset.h"
#include "Engine/SkinnedAssetCommon.h"
#include "HAL/IConsoleManager.h"
#include "NaniteStreamingManagerInterface.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Templates/Function.h"
#include "UObject/Package.h"

#if WITH_EDITOR
#include "Animation/MorphTarget.h"
#include "GPUSkinCache.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "MeshLODCookDecisions.h"
#include "Rendering/MorphTargetBuild.h"
#include "Rendering/SkeletalMeshModel.h"
#include "RenderUtils.h"
#endif

int32 GStripSkeletalMeshLodsDuringCooking = 0;
static FAutoConsoleVariableRef CVarStripSkeletalMeshLodsBelowMinLod(
	TEXT("r.SkeletalMesh.StripMinLodDataDuringCooking"),
	GStripSkeletalMeshLodsDuringCooking,
	TEXT("If set will strip skeletal mesh LODs under the minimum renderable LOD for the target platform during cooking.")
);

int32 GSkeletalMeshKeepMobileMinLODSettingOnDesktop = 0;
static FAutoConsoleVariableRef CVarSkeletalMeshKeepMobileMinLODSettingOnDesktop(
	TEXT("r.SkeletalMesh.KeepMobileMinLODSettingOnDesktop"),
	GSkeletalMeshKeepMobileMinLODSettingOnDesktop,
	TEXT("If non-zero, mobile setting for MinLOD will be stored in the cooked data for desktop platforms"));

namespace UE::SkeletalMeshRenderData
{

#if WITH_EDITOR

static bool IsAnyTargetedShaderPlatform(const ITargetPlatform& TargetPlatform, TFunctionRef<bool(EShaderPlatform)> Predicate)
{
	TArray<FName> TargetedShaderFormats;
	TargetPlatform.GetAllTargetedShaderFormats(TargetedShaderFormats);
	return TargetedShaderFormats.ContainsByPredicate([&Predicate](FName ShaderFormat)
	{
		return Predicate(ShaderFormatToLegacyShaderPlatform(ShaderFormat));
	});
}

/** Returns the source of each of the owner's morph targets, null for one that doesn't change the LOD. */
static TArray<const FMorphTargetLODModel*> GetMorphTargetModels(const USkinnedAsset& Owner, int32 LODIndex)
{
	const TConstArrayView<FName> MorphTargetNames = Owner.GetMorphTargetNames();
	TArray<const FMorphTargetLODModel*> MorphTargetModels;
	MorphTargetModels.SetNumZeroed(MorphTargetNames.Num());

	const FSkeletalMeshModel* ImportedModel = Owner.GetImportedModel();
	if (ImportedModel && ImportedModel->LODModels.IsValidIndex(LODIndex))
	{
		const TMap<FName, FMorphTargetLODModel>& LODMorphTargets = ImportedModel->LODModels[LODIndex].MorphTargets;
		for (int32 MorphIndex = 0; MorphIndex < MorphTargetNames.Num(); ++MorphIndex)
		{
			const FMorphTargetLODModel* MorphTargetModel = LODMorphTargets.Find(MorphTargetNames[MorphIndex]);
			if (MorphTargetModel && !MorphTargetModel->Vertices.IsEmpty())
			{
				MorphTargetModels[MorphIndex] = MorphTargetModel;
			}
		}
	}
	return MorphTargetModels;
}

void SyncMorphTargetMetadata(FSkeletalMeshLODRenderData& LODRenderData, const USkinnedAsset& Owner, int32 LODIndex)
{
	LODRenderData.SyncMorphTargetMetadata(GetMorphTargetModels(Owner, LODIndex));
}

/** Decides what is saved of a LOD. Loading reads these decisions from the archive instead. */
static void DecideLODSaveParams(const FArchive& Ar, const USkinnedAsset& Owner, int32 LODIndex, FSkeletalMeshLODSerializeParams& InOutParams)
{
	const ITargetPlatform* CookingTarget = Ar.CookingTarget();
	const ITargetPlatform* TargetPlatform = CookingTarget ? CookingTarget : GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	check(TargetPlatform);

	UE::MeshBuild::FMeshLODCookSettings Settings;
	Settings.bIsCooking = Ar.IsCooking();
	Settings.bEnableLODStreaming = Owner.GetEnableLODStreaming(TargetPlatform);
	if (Settings.bEnableLODStreaming)
	{
		Settings.MaxNumStreamedLODs = Owner.GetMaxNumStreamedLODs(TargetPlatform);
	}
	if (Settings.bIsCooking)
	{
		Settings.MinLODIdx = Owner.GetPlatformMinLODIdx(CookingTarget);
		Settings.MaxNumOptionalLODs = Owner.GetMaxNumOptionalLODs(CookingTarget);

		// Nanite needs the mesh sections of LOD 0.
		const USkeletalMesh* SkeletalMesh = LODIndex == 0 ? Cast<USkeletalMesh>(&Owner) : nullptr;
		Settings.bKeepBelowMinLOD = SkeletalMesh && SkeletalMesh->IsNaniteEnabled() && DoesTargetPlatformSupportNanite(CookingTarget);
	}

	UE::MeshBuild::DecideLODSerializeParams(LODIndex, Settings, [&Owner] { return Owner.GetLODNum(); }, InOutParams);

	const int32 NumMorphTargets = Owner.GetNumMorphTargets();
	InOutParams.MorphTargets = GetMorphTargetModels(Owner, LODIndex);

	if (Settings.bIsCooking)
	{
		check(CookingTarget);

		// An inlined LOD goes through bulk data as well, which is dropped when it has more optional LODs above it than allowed.
		InOutParams.MaxNumOptionalLODs = Settings.MaxNumOptionalLODs;
		InOutParams.OptionalLODIdx = Settings.MinLODIdx - LODIndex;

		const bool bStripMinLodData = GStripSkeletalMeshLodsDuringCooking != 0
			&& Settings.MinLODIdx > LODIndex
			&& !Owner.GetDisableBelowMinLodStripping().GetValueForPlatform(CookingTarget->GetPlatformInfo().IniPlatformName);
		InOutParams.ClassDataStripFlags = FSkeletalMeshLODRenderData::GenerateClassStripFlags(bStripMinLodData);

		InOutParams.bCookHalfEdgeBuffer = IsAnyTargetedShaderPlatform(*CookingTarget, AreMeshDeformersAvailable);

		InOutParams.bSaveCPUMorphTangents = UE::MorphTargetBuild::DoesCookTargetRequireCPUMorphTangents(*CookingTarget);
		// Make sure to avoid cooking the morph target data when build a server only executable
		if (!CookingTarget->IsServerOnly() && NumMorphTargets > 0)
		{
			InOutParams.MorphTargetShaderPlatform = UE::MorphTargetBuild::GetCookTargetMorphShaderPlatform(*CookingTarget);
			InOutParams.bSaveMorphTargets = InOutParams.bSaveCPUMorphTangents
				|| FMorphTargetVertexInfoBuffers::IsPlatformShaderSupported(InOutParams.MorphTargetShaderPlatform);
		}
	}
	else
	{
		InOutParams.MorphTargetShaderPlatform = GMaxRHIShaderPlatform;
		InOutParams.bSaveMorphTargets = NumMorphTargets > 0
			&& (Ar.HasAnyPortFlags(PPF_Duplicate) || FMorphTargetVertexInfoBuffers::IsPlatformShaderSupported(GMaxRHIShaderPlatform));
	}
}

#endif // WITH_EDITOR

FSkelMeshRenderSectionSerializeParams GetSectionSerializeParams(const FArchive& Ar, TOptional<bool> bDerivedDataHasWireframe)
{
	FSkelMeshRenderSectionSerializeParams Params;
#if WITH_EDITOR
	if (Ar.IsCooking())
	{
		// The duplicated vertices deal with seams along split vertices when recomputing normals at runtime.
		Params.bCookDuplicatedVertices = IsAnyTargetedShaderPlatform(*Ar.CookingTarget(), [](EShaderPlatform ShaderPlatform)
		{
			return IsGPUSkinCacheAvailable(ShaderPlatform) || UE::SkinningCache::IsRecomputeTangentsAvailable(ShaderPlatform);
		});
		Params.bCookDuplicatedVerticesForAllSections = GPUSkinCacheStoreDuplicatedVertices();
	}

	Params.bDerivedDataHasWireframe = bDerivedDataHasWireframe;
#endif
	return Params;
}

FSkeletalMeshLODSerializeParams GetLODSerializeParams(const FArchive& Ar, const USkinnedAsset& Owner, int32 LODIndex, bool bNeedsCPUAccess, TOptional<bool> bDerivedDataHasWireframe)
{
	FSkeletalMeshLODSerializeParams Params;
	Params.OwnerName = Owner.GetFName();
	Params.bHasVertexColors = Owner.GetHasVertexColors();
	Params.bNeedsCPUAccess = bNeedsCPUAccess;
	if (const FSkeletalMeshLODInfo* LODInfo = Owner.GetLODInfo(LODIndex))
	{
		Params.MorphTargetPositionErrorTolerance = LODInfo->MorphTargetPositionErrorTolerance;
	}
	Params.Sections = GetSectionSerializeParams(Ar, bDerivedDataHasWireframe);
#if WITH_EDITOR
	if (!Ar.IsLoading())
	{
		DecideLODSaveParams(Ar, Owner, LODIndex, Params);
	}
#endif
	return Params;
}

static FSkeletalMeshRenderDataSerializeParams GetSerializeParams(const FArchive& Ar, const USkinnedAsset& Owner)
{
	FSkeletalMeshRenderDataSerializeParams Params;
	Params.bSerializeMobileMinLOD = GSkeletalMeshKeepMobileMinLODSettingOnDesktop != 0;
#if WITH_EDITOR
	if (Ar.IsSaving() && Ar.IsFilterEditorOnly())
	{
		Params.bSerializeMobileMinLOD = UE::MeshBuild::ShouldCookMobileMinLOD(
			Ar.CookingTarget()->GetPlatformInfo().PlatformGroupName,
			GStripSkeletalMeshLodsDuringCooking != 0,
			GSkeletalMeshKeepMobileMinLODSettingOnDesktop != 0);

		// Serialize 0 value when per quality level properties are used
		if (Params.bSerializeMobileMinLOD && !Owner.IsMinLodQualityLevelEnable())
		{
			Params.MobileMinLODBias = UE::MeshBuild::GetRelativeMobileMinLODIdx(
				Owner.GetMinLod().GetValueForPlatform(TEXT("Mobile")),
				Owner.GetMinLod().GetValueForPlatform(TEXT("Desktop")));
		}
	}
#endif
#if WITH_EDITORONLY_DATA
	if (Ar.IsLoading() && Owner.GetOutermost()->bIsCookedForEditor)
	{
		Params.MinLODIndex = Owner.GetMinLodIdx();
	}
#endif
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	Params.bSupportRayTracing = Owner.GetSupportRayTracing();
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
	return Params;
}

void Serialize(FSkeletalMeshRenderData& RenderData, FArchive& Ar, USkinnedAsset& Owner, TOptional<bool> bDerivedDataHasWireframe)
{
	RenderData.Serialize(Ar, &Owner, GetSerializeParams(Ar, Owner),
		[&Ar, &Owner, bDerivedDataHasWireframe](int32 LODIndex)
		{
			// Render data without audio-visual data can have LODs that the owner has no settings for, which NeedCPUData doesn't allow.
			const bool bNeedsCPUAccess = Owner.IsValidLODIndex(LODIndex) ? NeedsCPUAccess(Owner, LODIndex) : ShouldForceKeepCPUResources();
			return GetLODSerializeParams(Ar, Owner, LODIndex, bNeedsCPUAccess, bDerivedDataHasWireframe);
		},
		[&Owner](int32 LODIndex, FSkinWeightProfilesData& SkinWeightProfilesData)
		{
			Owner.SetSkinWeightProfilesData(LODIndex, SkinWeightProfilesData);
		});
}

void SerializeStreamedLOD(FSkeletalMeshLODRenderData& LODRenderData, FArchive& Ar, USkinnedAsset& Owner, int32 LODIndex, bool bNeedsCPUAccess, TOptional<bool> bDerivedDataHasWireframe)
{
	LODRenderData.SerializeStreamedData(Ar, GetLODSerializeParams(Ar, Owner, LODIndex, bNeedsCPUAccess, bDerivedDataHasWireframe),
		[&Owner, LODIndex](FSkinWeightProfilesData& SkinWeightProfilesData)
		{
			Owner.SetSkinWeightProfilesData(LODIndex, SkinWeightProfilesData);
		});
}

bool ShouldForceKeepCPUResources()
{
#if !WITH_EDITOR
	static const auto CVar = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.FreeSkeletalMeshBuffers"));
	if (CVar)
	{
		return !CVar->GetValueOnAnyThread();
	}
#endif
	return true;
}

bool NeedsCPUAccess(const USkinnedAsset& Owner, int32 LODIndex)
{
	return ShouldForceKeepCPUResources() || Owner.NeedCPUData(LODIndex);
}

#if WITH_EDITOR
/** Builds the morph target buffers of a LOD whose serialized data has none. */
static void InitMorphTargets(FSkeletalMeshLODRenderData& LODRenderData, const USkinnedAsset& Owner, int32 LODIndex)
{
	const int32 NumMorphTargets = Owner.GetNumMorphTargets();
	if (LODRenderData.MorphTargetMetadata.Num() != NumMorphTargets)
	{
		SyncMorphTargetMetadata(LODRenderData, Owner, LODIndex);
	}

	FMorphTargetVertexInfoBuffers& MorphTargetBuffers = LODRenderData.MorphTargetVertexInfoBuffers;
	MorphTargetBuffers.SetEmptyMorphCPUDataOnInitRHI(false);

	// A LOD that isn't inlined has no resident vertex buffers yet, unless it was preloaded from cooked-for-editor bulk data.
	const bool bHasResidentLODData = LODRenderData.bStreamedDataInlined || Owner.GetOutermost()->bIsCookedForEditor;
	if (bHasResidentLODData && NumMorphTargets > 0 && !MorphTargetBuffers.IsMorphResourcesInitialized())
	{
		const FSkeletalMeshLODInfo* LODInfo = Owner.GetLODInfo(LODIndex);
		const bool bEncodeTangentsForAllVertices = !FMorphTargetVertexInfoBuffers::IsGPUMorphTargetsEnabled(GMaxRHIShaderPlatform);
		MorphTargetBuffers.InitMorphResourcesStreaming(
			GMaxRHIShaderPlatform,
			UE::MorphTargetBuild::GetVertexRanges(LODRenderData.RenderSections),
			GetMorphTargetModels(Owner, LODIndex),
			LODRenderData.StaticVertexBuffers.StaticMeshVertexBuffer.GetNumVertices(),
			LODInfo ? LODInfo->MorphTargetPositionErrorTolerance : 20.0f,
			bEncodeTangentsForAllVertices);
	}
}
#endif // WITH_EDITOR

void InitResources(FSkeletalMeshRenderData& RenderData, bool bNeedsVertexColors, const USkinnedAsset& Owner)
{
	if (RenderData.IsInitialized())
	{
		return;
	}

#if WITH_EDITOR
	for (int32 LODIndex = 0; LODIndex < RenderData.LODRenderData.Num(); ++LODIndex)
	{
		if (RenderData.LODRenderData[LODIndex].GetNumVertices() > 0)
		{
			InitMorphTargets(RenderData.LODRenderData[LODIndex], Owner, LODIndex);
		}
	}
#endif

	check(RenderData.NaniteResourcesPtr.IsValid());
	Nanite::InitResources(*RenderData.NaniteResourcesPtr, &Owner);

	RenderData.InitLODResources(bNeedsVertexColors, Owner.GetFName(), [&Owner](int32 LODIndex)
	{
		return FName(USkinnedAsset::GetLODPathName(&Owner, LODIndex));
	});
}

void ReleaseResources(FSkeletalMeshRenderData& RenderData)
{
	if (RenderData.IsInitialized())
	{
		RenderData.ReleaseLODResources();

		check(RenderData.NaniteResourcesPtr.IsValid());
		Nanite::ReleaseResources(*RenderData.NaniteResourcesPtr);
	}
}

} // namespace UE::SkeletalMeshRenderData
