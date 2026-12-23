// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The partial functions that read or write the source models and their mesh descriptions, and the reduction and LOD group
// settings they are built with: FStaticMeshEditorData's, and FStaticMeshEngineData's that games declare too. They are defined
// here, in Engine, with the source model types, followed by UStaticMesh's accessors for FStaticMeshEditorData.

#include "StaticMeshSourceModels.h"

#include "StaticMeshAttributes.h"
#include "StaticMeshDescription.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshEngineData.h"
#include "StaticMeshResources.h"

#if WITH_EDITOR
#include "Async/Async.h"
#include "DerivedDataRequestOwner.h"
#include "DerivedDataRequestTypes.h"
#include "EditorFramework/AssetImportData.h"
#include "Engine/StaticMeshExtension.h"
#include "HAL/IConsoleManager.h"
#include "IMeshReduction.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "MeshUtilities.h"
#include "Modules/ModuleManager.h"
#include "RawMesh.h"
#include "RenderAssetsLogs.h"
#include "StaticMeshBuild/StaticMeshDerivedDataKey.h"
#include "StaticMeshDescriptionCache.h"
#include "StaticMeshLODGroup.h"
#include "StaticMeshOperations.h"
#include "UObject/FortniteMainBranchObjectVersion.h"
#include "UObject/ReleaseObjectVersion.h"
#include "UObject/RenderingObjectVersion.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(StaticMeshSourceModels)

#define LOCTEXT_NAMESPACE "StaticMesh"

#if WITH_EDITOR

void FStaticMeshSourceModelFunctions::SetNumSourceModels(int32 Num)
{
	GetOwner().GetPartial<FStaticMeshEditorData>().SetNumSourceModels(Num);
}

void FStaticMeshSourceModelFunctions::FixUpLoadedSourceModels(const FArchive& Ar, bool bHasSpeedTreeWind)
{
	UStaticMesh& Mesh = GetOwner();
	FStaticMeshEditorData& EditorData = Mesh.GetPartial<FStaticMeshEditorData>();

	if (Ar.IsLoading() && Ar.CustomVer(FRenderingObjectVersion::GUID) < FRenderingObjectVersion::DistanceFieldSelfShadowBias)
	{
		Mesh.DistanceFieldSelfShadowBias = EditorData.GetSourceModel(0).BuildSettings.DistanceFieldBias_DEPRECATED * 10.0f;
		UE_LOGF(LogStaticMesh, Verbose, "%ls: distance field self shadow bias %f from the build settings of LOD 0", *Mesh.GetPathName(), Mesh.DistanceFieldSelfShadowBias);
	}

	if (Ar.CustomVer(FReleaseObjectVersion::GUID) < FReleaseObjectVersion::SpeedTreeBillboardSectionInfoFixup && bHasSpeedTreeWind)
	{
		// Ensure we have multiple tree LODs
		if (EditorData.GetNumSourceModels() > 1)
		{
			// Look a the last LOD model and check its vertices
			const int32 LODIndex = EditorData.GetNumSourceModels() - 1;
			FStaticMeshSourceModel& SourceModel = EditorData.GetSourceModel(LODIndex);

			// If we get here, it is a very old version which still serializes as RawMesh.
			// Hence we can expect the RawMeshBulkData to be valid.
			// At this point it will not have been converted to MeshDescription.
			ensure(!SourceModel.RawMeshBulkData->IsEmpty());
			FRawMesh RawMesh;
			SourceModel.RawMeshBulkData->LoadRawMesh(RawMesh);

			// Billboard LOD is made up out of quads so check for this
			bool bQuadVertices = ((RawMesh.VertexPositions.Num() % 4) == 0);

			// If there is no section info for the billboard LOD make sure we add it
			bool bSectionInfoExists = Mesh.GetSectionInfoMap().IsValidSection(LODIndex, 0);
			if (!bSectionInfoExists && bQuadVertices)
			{
				FMeshSectionInfo Info;
				// Assuming billboard material is added last
				Info.MaterialIndex = Mesh.GetStaticMaterials().Num() - 1;
				Mesh.GetSectionInfoMap().Set(LODIndex, 0, Info);
				Mesh.GetOriginalSectionInfoMap().Set(LODIndex, 0, Info);
				UE_LOGF(LogStaticMesh, Verbose, "%ls: billboard LOD %d takes material %d", *Mesh.GetPathName(), LODIndex, Info.MaterialIndex);
			}
		}
	}

	if (Ar.IsLoading() && Ar.CustomVer(FFortniteMainBranchObjectVersion::GUID) < FFortniteMainBranchObjectVersion::FixedTangentTransformForNonuniformBuildScale)
	{
		bool bHasNonUniformSourceModel = false;
		int32 NumSourceModels = EditorData.GetNumSourceModels();
		for (int32 LODIndex = 0; LODIndex < NumSourceModels; ++LODIndex)
		{
			const FStaticMeshSourceModel& SourceModel = EditorData.GetSourceModel(LODIndex);
			if (!SourceModel.BuildSettings.BuildScale3D.AllComponentsEqual())
			{
				bHasNonUniformSourceModel = true;
			}
		}
		// Only set the flag to use incorrect tangents if the asset had non-uniform scaling on a source model
		Mesh.SetLegacyTangentScaling(bHasNonUniformSourceModel);
		UE_LOGF(LogStaticMesh, Verbose, "%ls: legacy tangent scaling %s", *Mesh.GetPathName(), bHasNonUniformSourceModel ? "on" : "off");
	}
}

int64 FStaticMeshSourceModelFunctions::GetBuildRequiredMemoryEstimate() const
{
	return GetOwner().GetPartial<FStaticMeshEditorData>().GetBuildRequiredMemoryEstimate();
}

void FStaticMeshSourceModelFunctions::CommitMeshDescriptionsForBuild(const TArray<const FMeshDescription*>& MeshDescriptions, int32 NumLODs, const FStaticMeshBuildMeshDescriptionsParams& Params)
{
	FStaticMeshEditorData& EditorData = GetOwner().GetPartial<FStaticMeshEditorData>();

	UStaticMesh::FCommitMeshDescriptionParams CommitParams;
	CommitParams.bMarkPackageDirty = Params.bMarkPackageDirty;
	CommitParams.bUseHashAsGuid = Params.bUseHashAsGuid;

	EditorData.SetNumSourceModels(NumLODs);
	for (int32 LODIndex = 0; LODIndex < NumLODs; LODIndex++)
	{
		FMeshBuildSettings& LODBuildSettings = EditorData.GetSourceModel(LODIndex).BuildSettings;
		if (Params.PerLODOverrides.IsValidIndex(LODIndex))
		{
			const FStaticMeshBuildMeshDescriptionsLODParams& LODParams = Params.PerLODOverrides[LODIndex];
			LODBuildSettings.bUseHighPrecisionTangentBasis = LODParams.bUseHighPrecisionTangentBasis;
			LODBuildSettings.bUseFullPrecisionUVs = LODParams.bUseFullPrecisionUVs;
		}
		EditorData.CreateMeshDescription(LODIndex, *MeshDescriptions[LODIndex]);
		EditorData.CommitMeshDescription(LODIndex, CommitParams);
	}
}

int32 FStaticMeshSourceModelFunctions::GetNumLightmapUVChannels(int32 MaxNumUVs) const
{
	const FStaticMeshEditorData& EditorData = GetOwner().GetPartial<FStaticMeshEditorData>();

	int32 NumUVs = MaxNumUVs;
	for (int32 LODIndex = 0; LODIndex < EditorData.GetNumSourceModels(); ++LODIndex)
	{
		//If the LOD is generated we validate the BaseLODModel instead as the generated LOD is not available before the build and has the same UV properties as its base LOD.
		const bool bIsGeneratedLOD = !EditorData.IsMeshDescriptionValid(LODIndex) || EditorData.IsReductionActive(LODIndex);
		const int32 SourceLOD = bIsGeneratedLOD ? EditorData.GetSourceModel(LODIndex).ReductionSettings.BaseLODModel : LODIndex;

		if (!bIsGeneratedLOD || LODIndex == SourceLOD)
		{
			if (const FMeshDescription* MeshDescription = EditorData.GetMeshDescription(SourceLOD))
			{
				TVertexInstanceAttributesConstRef<FVector2f> UVChannels = FStaticMeshConstAttributes(*MeshDescription).GetVertexInstanceUVs();

				// skip empty/stripped LODs
				if (UVChannels.GetNumElements() > 0)
				{
					int NumChannelsInLOD = UVChannels.GetNumChannels();
					const FStaticMeshSourceModel& SourceModel = EditorData.GetSourceModel(SourceLOD);

					if (SourceModel.BuildSettings.bGenerateLightmapUVs)
					{
						NumChannelsInLOD = FMath::Max(NumChannelsInLOD, SourceModel.BuildSettings.DstLightmapIndex + 1);
					}

					NumUVs = FMath::Min(NumChannelsInLOD, NumUVs);
				}
			}
			else
			{
				NumUVs = 1;
				break;
			}
		}
	}

	if (EditorData.GetNumSourceModels() == 0)
	{
		NumUVs = 1;
	}
	return NumUVs;
}

void FStaticMeshSourceModelFunctions::LoadMeshDescriptions()
{
	FStaticMeshEditorData& EditorData = GetOwner().GetPartial<FStaticMeshEditorData>();
	for (int32 LODIndex = 0; LODIndex < EditorData.GetNumSourceModels(); ++LODIndex)
	{
		EditorData.GetMeshDescription(LODIndex);
	}
}

void FStaticMeshEditorData::GetLODGroups(TArray<FName>& OutLODGroups)
{
	ITargetPlatform* RunningPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	check(RunningPlatform);
	RunningPlatform->GetStaticMeshLODSettings().GetLODGroupNames(OutLODGroups);
}

void FStaticMeshEditorData::GetLODGroupsDisplayNames(TArray<FText>& OutLODGroupsDisplayNames)
{
	ITargetPlatform* RunningPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	check(RunningPlatform);
	RunningPlatform->GetStaticMeshLODSettings().GetLODGroupDisplayNames(OutLODGroupsDisplayNames);
}

bool FStaticMeshEditorData::IsReductionActive(int32 LodIndex) const
{
	//Invalid LOD are not reduced
	if (!IsSourceModelValid(LodIndex))
	{
		return false;
	}

	bool bReductionActive = false;
	if (IMeshReduction* ReductionModule = UE::MeshBuild::FindStaticMeshReduction())
	{
		FMeshReductionSettings ReductionSettings = GetReductionSettings(LodIndex);
		const FStaticMeshSourceModel& SrcModel = GetSourceModel(LodIndex);
		uint32 LODTriNumber = SrcModel.CacheMeshDescriptionTrianglesCount;
		uint32 LODVertexNumber = SrcModel.CacheMeshDescriptionVerticesCount;
		bReductionActive = ReductionModule->IsReductionActive(ReductionSettings, LODVertexNumber, LODTriNumber);
	}
	return bReductionActive;
}

FMeshReductionSettings FStaticMeshEditorData::GetReductionSettings(int32 LODIndex) const
{
	check(IsSourceModelValid(LODIndex));
	//Retrieve the reduction settings, make sure we use the LODGroup if the Group is valid
	ITargetPlatformManagerModule& TargetPlatformManager = GetTargetPlatformManagerRef();
	ITargetPlatform* RunningPlatform = TargetPlatformManager.GetRunningTargetPlatform();
	check(RunningPlatform);
	const FStaticMeshLODSettings& LODSettings = RunningPlatform->GetStaticMeshLODSettings();
	const FStaticMeshLODGroup& SMLODGroup = LODSettings.GetLODGroup(GetOwner().GetLODGroup());
	const FStaticMeshSourceModel& SrcModel = GetSourceModel(LODIndex);
	return SMLODGroup.GetSettings(SrcModel.ReductionSettings, LODIndex);
}

bool FStaticMeshEditorData::GetEnableLODStreaming(const ITargetPlatform* TargetPlatform) const
{
	if (GetOwner().NeverStream)
	{
		return false;
	}

	static auto* VarMeshStreaming = IConsoleManager::Get().FindConsoleVariable(TEXT("r.MeshStreaming"));
	const bool bMeshStreamingDisabled = VarMeshStreaming && VarMeshStreaming->GetInt() == 0;

	if (bMeshStreamingDisabled)
	{
		return false;

	}

	check(TargetPlatform);
	// Check whether the target platforms supports LOD streaming. 
	// Even if it does, disable streaming if it has editor only data since most tools don't support mesh streaming.
	if (!TargetPlatform->SupportsFeature(ETargetPlatformFeatures::MeshLODStreaming) || TargetPlatform->HasEditorOnlyData())
	{
		return false;
	}

	switch (GetOwner().LODStreaming)
	{
		case EStaticMeshLODStreaming::Enabled:
			return true;
		case EStaticMeshLODStreaming::Disabled:
			return false;
		case EStaticMeshLODStreaming::Default:
		default:
		{
			const FStaticMeshLODGroup& LODGroupSettings = TargetPlatform->GetStaticMeshLODSettings().GetLODGroup(GetOwner().GetLODGroup());
			return LODGroupSettings.IsLODStreamingSupported();
		}
	}
}

void FStaticMeshEditorData::SetLODGroup(FName NewGroup, bool bRebuildImmediately, bool bAllowModify)
{
#if WITH_EDITORONLY_DATA
	const bool bBeforeDerivedDataCached = (GetOwner().GetRenderData() == nullptr);
	if (!bBeforeDerivedDataCached && bAllowModify)
	{
		GetOwner().Modify();
	}
	bool bResetSectionInfoMap = (GetOwner().GetLODGroup() != NewGroup);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	GetOwner().LODGroup = NewGroup;
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
	if (NewGroup != NAME_None)
	{
		const ITargetPlatform* Platform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
		check(Platform);
		const FStaticMeshLODGroup& GroupSettings = Platform->GetStaticMeshLODSettings().GetLODGroup(NewGroup);

		// Set the number of LODs to at least the default. If there are already LODs they will be preserved, with default settings of the new LOD group.
		int32 DefaultLODCount = GroupSettings.GetDefaultNumLODs();

		SetNumSourceModels(DefaultLODCount);
		
		for (int32 LODIndex = 0; LODIndex < DefaultLODCount; ++LODIndex)
		{
			FStaticMeshSourceModel& SourceModel = GetSourceModel(LODIndex);

			// Set reduction settings to the defaults.
			SourceModel.ReductionSettings = GroupSettings.GetDefaultSettings(LODIndex);
			
			const bool bIsReductionActive = IsReductionActive(LODIndex);
			if (LODIndex != 0 && bIsReductionActive)
			{
				//Reset the section info map
				if (bResetSectionInfoMap)
				{
					const int32 NumberOfSections = GetOwner().GetSectionInfoMap().GetSectionNumber(LODIndex);
					for (int32 SectionIndex = 0; SectionIndex < NumberOfSections; ++SectionIndex)
					{
						GetOwner().GetSectionInfoMap().Remove(LODIndex, SectionIndex);
					}
				}
				//Clear the raw data if we change the LOD Group and we do not reduce ourself, this will force the user to do a import LOD which will manage the section info map properly
				if (!SourceModel.IsRawMeshEmpty() && SourceModel.ReductionSettings.BaseLODModel != LODIndex)
				{
					FRawMesh EmptyRawMesh;
					SourceModel.SaveRawMesh(EmptyRawMesh);
					SourceModel.SourceImportFilename = FString();
				}
			}
		}
		GetOwner().GetPartial<FStaticMeshEngineData>().SetLightMapResolution(GroupSettings.GetDefaultLightMapResolution());

		if (!bBeforeDerivedDataCached)
		{
			GetOwner().SetAutoComputeLODScreenSize(true);
		}
	}
	if (bRebuildImmediately && !bBeforeDerivedDataCached)
	{
		GetOwner().PostEditChange();
	}
#endif
}

int32 FStaticMeshEditorData::GetNumSourceModels() const
{
	return GetSourceModels().Num();
}

bool FStaticMeshEditorData::IsSourceModelValid(int32 Index) const
{
	return GetSourceModels().IsValidIndex(Index);
}

const TArray<FStaticMeshSourceModel>& FStaticMeshEditorData::GetSourceModels() const
{
	GetOwner().WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::SourceModels);
	return SourceModels;
}

const FStaticMeshSourceModel& FStaticMeshEditorData::GetSourceModel(int32 Index) const
{
	return GetSourceModels()[Index];
}

FStaticMeshSourceModel& FStaticMeshEditorData::GetSourceModel(int32 Index)
{ 
	GetOwner().WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::SourceModels);
	return SourceModels[Index];
}

bool FStaticMeshEngineData::SetCustomLOD(const UStaticMesh* SourceStaticMesh, int32 DestinationLodIndex, const FString& SourceDataFilename)
{
#if WITH_EDITORONLY_DATA
	FStaticMeshEditorData& EditorData = GetOwner().GetPartial<FStaticMeshEditorData>();
	if (!ensure(SourceStaticMesh))
	{
		return false;
	}

	const FStaticMeshEditorData& SourceEditorData = SourceStaticMesh->GetPartial<FStaticMeshEditorData>();
	if (SourceEditorData.GetNumSourceModels() <= 0)
	{
		return false;
	}

	const int32 SourceLodIndex = (SourceEditorData.GetNumSourceModels() > DestinationLodIndex) ? DestinationLodIndex : 0;
	if(!SourceEditorData.IsSourceModelValid(SourceLodIndex))
	{
		return false;
	}

	const FMeshDescription* SourceMeshDescription = SourceEditorData.GetMeshDescription(SourceLodIndex);
	if(!SourceMeshDescription)
	{
		return false;
	}

	const bool bIsReimport = EditorData.GetNumSourceModels() > DestinationLodIndex;

	if(DestinationLodIndex >= EditorData.GetNumSourceModels())
	{
		// Add one LOD
		EditorData.AddSourceModel();
		if (EditorData.GetNumSourceModels() <= DestinationLodIndex)
		{
			DestinationLodIndex = EditorData.GetNumSourceModels() - 1;
		}
	}

	//To restore the material and section data, we need to know which material the source is using
	const TArray<FStaticMaterial>& SourceMaterials = SourceStaticMesh->GetStaticMaterials();
	TMap<int32, FName> SourceImportedMaterialNameUsed;
	{
		FStaticMeshConstAttributes SourceAttributes(*SourceMeshDescription);
		TPolygonGroupAttributesConstRef<FName> MaterialSlotNames = SourceAttributes.GetPolygonGroupMaterialSlotNames();
		for (FPolygonGroupID PolygonGroupID : SourceMeshDescription->PolygonGroups().GetElementIDs())
		{
			const int32 SourceMaterialIndex = PolygonGroupID.GetValue();
			check(SourceMaterials.IsValidIndex(SourceMaterialIndex));
			SourceImportedMaterialNameUsed.FindOrAdd(SourceMaterialIndex) = MaterialSlotNames[PolygonGroupID];
		}
	}

	TArray<FStaticMaterial>& DestinationMaterials = GetOwner().GetStaticMaterials();
	TMap<FName, FMeshSectionInfo> ExistingSectionInfos;
	FMeshDescription* DestinationMeshDescription = EditorData.GetMeshDescription(DestinationLodIndex);
	if (DestinationMeshDescription == nullptr)
	{
		DestinationMeshDescription = EditorData.CreateMeshDescription(DestinationLodIndex);
		check(DestinationMeshDescription != nullptr);
		EditorData.CommitMeshDescription(DestinationLodIndex);

		//Make sure an imported mesh do not get reduce if there was no mesh data before reimport.
		//In this case we have a generated LOD convert to a custom LOD
		FStaticMeshSourceModel& SrcModel = EditorData.GetSourceModel(DestinationLodIndex);
		SrcModel.ResetReductionSetting();
	}
	else
	{
		ensure(bIsReimport);
		FStaticMeshConstAttributes ExistingAttributes(*DestinationMeshDescription);
		TPolygonGroupAttributesConstRef<FName> ExistingMaterialSlotNames = ExistingAttributes.GetPolygonGroupMaterialSlotNames();
		int32 SectionIndex = 0;
		for (FPolygonGroupID PolygonGroupID : DestinationMeshDescription->PolygonGroups().GetElementIDs())
		{
			FMeshSectionInfo& ExistingInfo = ExistingSectionInfos.FindOrAdd(ExistingMaterialSlotNames[PolygonGroupID]);
			int32 MaterialSlotIndex = GetOwner().GetMaterialIndexFromImportedMaterialSlotName(ExistingMaterialSlotNames[PolygonGroupID]);
			if (GetOwner().GetSectionInfoMap().IsValidSection(DestinationLodIndex, SectionIndex))
			{
				ExistingInfo = GetOwner().GetSectionInfoMap().Get(DestinationLodIndex, SectionIndex);
			}
			else
			{
				ExistingInfo.MaterialIndex = MaterialSlotIndex;
			}
			if (!DestinationMaterials.IsValidIndex(ExistingInfo.MaterialIndex))
			{
				//There was an invalid material index in the existing mesh section info
				//Assign the raw material slot that match with the name if valid, otherwise set it at 0
				ExistingInfo.MaterialIndex = MaterialSlotIndex != INDEX_NONE ? MaterialSlotIndex : 0;
			}
			SectionIndex++;
		}
		// clear out the old mesh data
		DestinationMeshDescription->Empty();
	}

	//Make sure all materials use by the new LOD is pointing on a valid static material
	int32 SectionIndex = 0;
	for(const TPair<int32, FName>& SourceImportedMaterialNamePair : SourceImportedMaterialNameUsed)
	{
		FName NameSearch = SourceImportedMaterialNamePair.Value;
		int32 MaterialSlotIndex = GetOwner().GetMaterialIndexFromImportedMaterialSlotName(NameSearch);
		if (!ExistingSectionInfos.Contains(NameSearch))
		{
			if (MaterialSlotIndex == INDEX_NONE)
			{
				//Add the missing material slot
				MaterialSlotIndex = DestinationMaterials.Add(FStaticMaterial(UMaterial::GetDefaultMaterial(MD_Surface), NameSearch, NameSearch));
			}
			FMeshSectionInfo NewInfo;
			NewInfo.MaterialIndex = MaterialSlotIndex;
			ExistingSectionInfos.Add(NameSearch, NewInfo);
		}
#if WITH_EDITOR
		FMeshSectionInfo Info = ExistingSectionInfos.FindChecked(NameSearch);
		GetOwner().GetSectionInfoMap().Remove(DestinationLodIndex, SectionIndex);
		GetOwner().GetSectionInfoMap().Set(DestinationLodIndex, SectionIndex, Info);
#endif //WITH_EDITOR
		SectionIndex++;
	}

	//Copy the mesh description of the source into the destination
	*DestinationMeshDescription = *SourceMeshDescription;
	
	UStaticMesh* ThisMesh = &GetOwner();
	auto FinalizeSetCustomLODGameThread = [ThisMesh, DestinationLodIndex]()
	{
		check(IsInGameThread());
		//Commit the mesh description to update the ddc key
		UStaticMesh::FCommitMeshDescriptionParams CommitMeshDescriptionParams;
		CommitMeshDescriptionParams.bMarkPackageDirty = true;
		CommitMeshDescriptionParams.bUseHashAsGuid = false;
		ThisMesh->GetPartial<FStaticMeshEditorData>().CommitMeshDescription(DestinationLodIndex, CommitMeshDescriptionParams);
		ThisMesh->PostEditChange();
	};

	if(IsInGameThread())
	{
		FinalizeSetCustomLODGameThread();
	}
	else
	{
		Async(EAsyncExecution::TaskGraphMainThread, MoveTemp(FinalizeSetCustomLODGameThread));
	}

	if (EditorData.IsSourceModelValid(DestinationLodIndex))
	{
		FStaticMeshSourceModel& SourceModel = EditorData.GetSourceModel(DestinationLodIndex);
		SourceModel.SourceImportFilename = UAssetImportData::SanitizeImportFilename(SourceDataFilename, nullptr);
		SourceModel.bImportWithBaseMesh = false;
	}

	FStaticMeshEditorData::RemoveUnusedMaterialSlots(&GetOwner());

	return true;
#else
	return false;
#endif //!WITH_EDITORONLY_DATA
}

//Static function
void FStaticMeshEditorData::RemoveUnusedMaterialSlots(UStaticMesh* StaticMesh)
{
#if WITH_EDITOR
	if (!StaticMesh)
	{
		return;
	}

	TArray<FStaticMaterial>& Materials = StaticMesh->GetStaticMaterials();
	if (Materials.Num() < 2)
	{
		return;
	}

	FMeshSectionInfoMap& SectionInfoMap = StaticMesh->GetSectionInfoMap();
	const int32 LodCount = StaticMesh->GetPartial<FStaticMeshEditorData>().GetNumSourceModels();

	//Clean up the material list by removing unused materials
	for (int32 MaterialIndex = Materials.Num() - 1; MaterialIndex >= 0; MaterialIndex--)
	{
		bool bMaterialIsUse = false;
		for (int32 LodIndex = 0; LodIndex < LodCount && !bMaterialIsUse; ++LodIndex)
		{
			const int32 SectionCount = SectionInfoMap.GetSectionNumber(LodIndex);
			for (int32 SectionIndex = 0; SectionIndex < SectionCount; ++SectionIndex)
			{
				FMeshSectionInfo SectionInfo = SectionInfoMap.Get(LodIndex, SectionIndex);
				if (SectionInfo.MaterialIndex == MaterialIndex)
				{
					bMaterialIsUse = true;
					break;
				}
			}
		}
		if (!bMaterialIsUse)
		{
			Materials.RemoveAt(MaterialIndex);
		}
		else
		{
			//Stop removing unused material when we find a valid one, to avoid patching any data related to material index.
			break;
		}
	}
#endif // WITH_EDITOR
}

FStaticMeshSourceModel& FStaticMeshEditorData::AddSourceModel()
{
	GetOwner().WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::SourceModels);
	int32 LodModelIndex = SourceModels.AddDefaulted();
	FStaticMeshSourceModel& NewSourceModel = SourceModels[LodModelIndex];
	NewSourceModel.CreateSubObjects(&GetOwner());
	return NewSourceModel;
}

void FStaticMeshEditorData::SetNumSourceModels(const int32 Num)
{
	GetOwner().WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::SourceModels);
	const int32 OldNum = SourceModels.Num();

	//Shrink the SectionInfoMap if some SourceModel are removed
	if (OldNum > Num)
	{
		for (int32 RemoveLODIndex = Num; RemoveLODIndex < OldNum; ++RemoveLODIndex)
		{
			// Remove MeshDescription allocations
			FStaticMeshSourceModel& ThisSourceModel = SourceModels[RemoveLODIndex];
			ThisSourceModel.ClearMeshDescription();
			check(ThisSourceModel.GetMeshDescriptionBulkData());
			ThisSourceModel.GetMeshDescriptionBulkData()->Empty();

			int32 SectionCount = GetOwner().GetSectionInfoMap().GetSectionNumber(RemoveLODIndex);
			for (int32 SectionIndex = 0; SectionIndex < SectionCount; ++SectionIndex)
			{
				GetOwner().GetSectionInfoMap().Remove(RemoveLODIndex, SectionIndex);
			}
			SectionCount = GetOwner().GetOriginalSectionInfoMap().GetSectionNumber(RemoveLODIndex);
			for (int32 SectionIndex = 0; SectionIndex < SectionCount; ++SectionIndex)
			{
				GetOwner().GetOriginalSectionInfoMap().Remove(RemoveLODIndex, SectionIndex);
			}
		}
	}

	SourceModels.SetNum(Num);

	for (int32 Index = OldNum; Index < Num; ++Index)
	{
		FStaticMeshSourceModel& ThisSourceModel = SourceModels[Index];

		ThisSourceModel.CreateSubObjects(&GetOwner());
		int32 PreviousCustomLODIndex = 0;
		//Find the previous custom LOD
		for (int32 ReverseIndex = Index - 1; ReverseIndex > 0; ReverseIndex--)
		{
			const FStaticMeshSourceModel& StaticMeshModel = SourceModels[ReverseIndex];
			//If the custom import LOD is reduced and is not using itself as the source, do not consider it
			if (IsMeshDescriptionValid(ReverseIndex) && !(IsReductionActive(ReverseIndex) && StaticMeshModel.ReductionSettings.BaseLODModel != ReverseIndex))
			{
				PreviousCustomLODIndex = ReverseIndex;
				break;
			}
		}
		ThisSourceModel.ReductionSettings.BaseLODModel = PreviousCustomLODIndex;
		if (!IsMeshDescriptionValid(Index) && !IsReductionActive(Index))
		{
			//Set the Reduction percent
			ThisSourceModel.ReductionSettings.PercentTriangles = FMath::Pow(0.5f, (float)(Index-PreviousCustomLODIndex));
		}
	}
}

void FStaticMeshEditorData::RemoveSourceModel(const int32 Index)
{
	GetOwner().WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::SourceModels);
	check(SourceModels.IsValidIndex(Index));

	// Remove MeshDescription allocations
	FStaticMeshSourceModel& ThisSourceModel = SourceModels[Index];
	ThisSourceModel.ClearMeshDescription();
	check(ThisSourceModel.GetMeshDescriptionBulkData());
	ThisSourceModel.GetMeshDescriptionBulkData()->Empty();

	//Remove the SectionInfoMap of the LOD we remove
	{
		int32 SectionCount = GetOwner().GetSectionInfoMap().GetSectionNumber(Index);
		for (int32 SectionIndex = 0; SectionIndex < SectionCount; ++SectionIndex)
		{
			GetOwner().GetSectionInfoMap().Remove(Index, SectionIndex);
		}
		SectionCount = GetOwner().GetOriginalSectionInfoMap().GetSectionNumber(Index);
		for (int32 SectionIndex = 0; SectionIndex < SectionCount; ++SectionIndex)
		{
			GetOwner().GetOriginalSectionInfoMap().Remove(Index, SectionIndex);
		}
	}

	//Move down all SectionInfoMap for the next LOD
	if (Index < SourceModels.Num() - 1)
	{
		for (int32 MoveIndex = Index + 1; MoveIndex < SourceModels.Num(); ++MoveIndex)
		{
			int32 SectionCount = GetOwner().GetSectionInfoMap().GetSectionNumber(MoveIndex);
			for (int32 SectionIndex = 0; SectionIndex < SectionCount; ++SectionIndex)
			{
				FMeshSectionInfo SectionInfo = GetOwner().GetSectionInfoMap().Get(MoveIndex, SectionIndex);
				GetOwner().GetSectionInfoMap().Set(MoveIndex - 1, SectionIndex, SectionInfo);
				GetOwner().GetSectionInfoMap().Remove(MoveIndex, SectionIndex);
			}
			SectionCount = GetOwner().GetOriginalSectionInfoMap().GetSectionNumber(MoveIndex);
			for (int32 SectionIndex = 0; SectionIndex < SectionCount; ++SectionIndex)
			{
				FMeshSectionInfo SectionInfo = GetOwner().GetOriginalSectionInfoMap().Get(MoveIndex, SectionIndex);
				GetOwner().GetOriginalSectionInfoMap().Set(MoveIndex - 1, SectionIndex, SectionInfo);
				GetOwner().GetOriginalSectionInfoMap().Remove(MoveIndex, SectionIndex);
			}
		}
	}

	//Remove the LOD
	SourceModels.RemoveAt(Index);
}

TArray<FStaticMeshSourceModel>&& FStaticMeshEditorData::MoveSourceModels()
{
	GetOwner().WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::SourceModels);
	return MoveTemp(SourceModels);
}

void FStaticMeshEditorData::SetSourceModels(TArray<FStaticMeshSourceModel>&& InSourceModels)
{
	GetOwner().WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::SourceModels);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	SourceModels = MoveTemp(InSourceModels);

	for (FStaticMeshSourceModel& SourceModel : SourceModels)
	{
		SourceModel.StaticMeshOwner = &GetOwner();
		if (SourceModel.StaticMeshDescriptionBulkData)
		{
			SourceModel.StaticMeshDescriptionBulkData->Rename(nullptr, &GetOwner(), REN_DontCreateRedirectors | REN_NonTransactional);
		}
	}
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}


const FStaticMeshSourceModel& FStaticMeshEditorData::GetHiResSourceModel() const
{
	GetOwner().WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::HiResSourceModel);
	return HiResSourceModel;
}

FStaticMeshSourceModel& FStaticMeshEditorData::GetHiResSourceModel()
{
	GetOwner().WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::HiResSourceModel);
	return HiResSourceModel;
}

FStaticMeshSourceModel&& FStaticMeshEditorData::MoveHiResSourceModel()
{
	GetOwner().WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::HiResSourceModel);
	return MoveTemp(HiResSourceModel);
}

void FStaticMeshEditorData::SetHiResSourceModel(FStaticMeshSourceModel&& InSourceModel)
{
	GetOwner().WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::HiResSourceModel);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	HiResSourceModel = MoveTemp(InSourceModel);
	HiResSourceModel.StaticMeshOwner = &GetOwner();
	if (HiResSourceModel.StaticMeshDescriptionBulkData)
	{
		HiResSourceModel.StaticMeshDescriptionBulkData->Rename(nullptr, &GetOwner(), REN_DontCreateRedirectors | REN_NonTransactional);
	}
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

int64 FStaticMeshEditorData::GetBuildRequiredMemoryEstimate() const
{
	// We have to base our estimate on something accessible and known before the build, for now use the biggest bulk data size.
	int64 BiggestBulkDataSize = -1;
	if (FMeshDescriptionBulkData* HiResMeshDescriptionBulkData = GetHiResSourceModel().GetMeshDescriptionBulkData())
	{
		BiggestBulkDataSize = FMath::Max(BiggestBulkDataSize, HiResMeshDescriptionBulkData->GetBulkDataSize());
	}

	for (const FStaticMeshSourceModel& Model : GetSourceModels())
	{
		if (FMeshDescriptionBulkData* MeshDescriptionBulkData = Model.GetMeshDescriptionBulkData())
		{
			BiggestBulkDataSize = FMath::Max(BiggestBulkDataSize, MeshDescriptionBulkData->GetBulkDataSize());
		}

		if (Model.RawMeshBulkData)
		{
			BiggestBulkDataSize = FMath::Max(BiggestBulkDataSize, Model.RawMeshBulkData->GetBulkData().GetBulkDataSize());
		}
	}

	if (BiggestBulkDataSize == 0)
	{
		// When there is no bulk data size, the mesh isn't going to be built from source data.
		// Rather than zero, returns a small fixed size of 4MiB to account for the overhead.
		// For example, some engine meshes fall under this.
		return 1024 * 1024 * 4;
	}

	// Rough estimate of the memory that should be required to build that mesh.
	// Used -ddc=cold on the command line and opened some big meshes from the content browser one by one while
	// monitoring the editor commit memory spike generated by the compilation.
	// For smaller assets, -llm with LLM tags have been used and came down to mostly the same ratio.
	return BiggestBulkDataSize * 7;
}

bool FStaticMeshEditorData::CanLODsShareStaticLighting() const
{
	bool bCanShareData = true;
	for (int32 LODIndex = 1; bCanShareData && LODIndex < GetNumSourceModels(); ++LODIndex)
	{
		bCanShareData = bCanShareData && !IsMeshDescriptionValid(LODIndex);
	}

	if (GetOwner().SpeedTreeWind.IsValid())
	{
		// SpeedTrees are set up for lighting to share between LODs
		bCanShareData = true;
	}

	return bCanShareData;
}

void FStaticMeshEditorData::ConvertLegacyLODDistance()
{
	const int32 NumSourceModels = GetNumSourceModels();
	check(NumSourceModels > 0);
	check(NumSourceModels <= MAX_STATIC_MESH_LODS);

	if(NumSourceModels == 1)
	{
		// Only one model, 
		GetSourceModel(0).ScreenSize.Default = 1.0f;
	}
	else
	{
		// Multiple models, we should have LOD distance data.
		// Assuming an FOV of 90 and a screen size of 1920x1080 to estimate an appropriate display factor.
		const float HalfFOV = UE_PI / 4.0f;
		const float ScreenWidth = 1920.0f;
		const float ScreenHeight = 1080.0f;

		for(int32 ModelIndex = 0 ; ModelIndex < NumSourceModels ; ++ModelIndex)
		{
			FStaticMeshSourceModel& SrcModel = GetSourceModel(ModelIndex);

			if(SrcModel.LODDistance_DEPRECATED == 0.0f)
			{
				SrcModel.ScreenSize.Default = 1.0f;
				GetOwner().GetRenderData()->ScreenSize[ModelIndex] = SrcModel.ScreenSize.Default;
			}
			else
			{
				// Create a screen position from the LOD distance
				const FVector4 PointToTest(0.0f, 0.0f, SrcModel.LODDistance_DEPRECATED, 1.0f);
				FPerspectiveMatrix ProjMatrix(HalfFOV, ScreenWidth, ScreenHeight, 1.0f);
				FVector4 ScreenPosition = ProjMatrix.TransformFVector4(PointToTest);
				// Convert to a percentage of the screen
				const float ScreenMultiple = ScreenWidth / 2.0f * ProjMatrix.M[0][0];
				const float ScreenRadius = ScreenMultiple * GetOwner().GetBounds().SphereRadius / FMath::Max(float(ScreenPosition.W), 1.0f);
				const float ScreenArea = ScreenWidth * ScreenHeight;
				const float BoundsArea = UE_PI * ScreenRadius * ScreenRadius;
				SrcModel.ScreenSize.Default = FMath::Clamp(BoundsArea / ScreenArea, 0.0f, 1.0f);
				GetOwner().GetRenderData()->ScreenSize[ModelIndex] = SrcModel.ScreenSize.Default;
			}
		}
	}
}

void FStaticMeshEditorData::ConvertLegacyLODScreenArea()
{
	const int32 NumSourceModels = GetNumSourceModels();
	check(NumSourceModels > 0);
	check(NumSourceModels <= MAX_STATIC_MESH_LODS);

	if (NumSourceModels == 1)
	{
		// Only one model, 
		GetSourceModel(0).ScreenSize.Default = 1.0f;
	}
	else
	{
		// Use 1080p, 90 degree FOV as a default, as this should not cause runtime regressions in the common case.
		const float HalfFOV = UE_PI * 0.25f;
		const float ScreenWidth = 1920.0f;
		const float ScreenHeight = 1080.0f;
		const FPerspectiveMatrix ProjMatrix(HalfFOV, ScreenWidth, ScreenHeight, 1.0f);
		FBoxSphereBounds Bounds = GetOwner().GetBounds();

		// Multiple models, we should have LOD screen area data.
		for (int32 ModelIndex = 0; ModelIndex < NumSourceModels; ++ModelIndex)
		{
			FStaticMeshSourceModel& SrcModel = GetSourceModel(ModelIndex);

			if (SrcModel.ScreenSize.Default == 0.0f)
			{
				SrcModel.ScreenSize.Default = 1.0f;
				GetOwner().GetRenderData()->ScreenSize[ModelIndex] = SrcModel.ScreenSize.Default;
			}
			else
			{
				// legacy transition screen size was previously a screen AREA fraction using resolution-scaled values, so we need to convert to distance first to correctly calculate the threshold
				const float ScreenArea = SrcModel.ScreenSize.Default * (ScreenWidth * ScreenHeight);
				const float ScreenRadius = FMath::Sqrt(ScreenArea / UE_PI);
				const float ScreenDistance = FMath::Max(ScreenWidth / 2.0f * ProjMatrix.M[0][0], ScreenHeight / 2.0f * ProjMatrix.M[1][1]) * Bounds.SphereRadius / ScreenRadius;

				// Now convert using the query function
				SrcModel.ScreenSize.Default = ComputeBoundsScreenSize(FVector::ZeroVector, Bounds.SphereRadius, FVector(0.0f, 0.0f, ScreenDistance), ProjMatrix);
				GetOwner().GetRenderData()->ScreenSize[ModelIndex] = SrcModel.ScreenSize.Default;
			}
		}
	}
}

void FStaticMeshEngineData::GenerateLodsInPackage()
{
	FStaticMeshEditorData& EditorData = GetOwner().GetPartial<FStaticMeshEditorData>();
	FFormatNamedArguments Args;
	Args.Add(TEXT("StaticMeshName"), FText::FromString(GetOwner().GetName()));
	UE::StaticMesh::Private::FStaticMeshStatusMessageContext StatusContext(FText::Format(NSLOCTEXT("Engine", "SavingStaticMeshLODsStatus", "Saving generated LODs for static mesh {StaticMeshName}..."), Args));

	// Get LODGroup info
	ITargetPlatformManagerModule& TargetPlatformManager = GetTargetPlatformManagerRef();
	ITargetPlatform* RunningPlatform = TargetPlatformManager.GetRunningTargetPlatform();
	check(RunningPlatform);
	const FStaticMeshLODSettings& LODSettings = RunningPlatform->GetStaticMeshLODSettings();

	// Generate the reduced models
	IMeshUtilities& MeshUtilities = FModuleManager::Get().LoadModuleChecked<IMeshUtilities>(TEXT("MeshUtilities"));
	if (MeshUtilities.GenerateStaticMeshLODs(&GetOwner(), LODSettings.GetLODGroup(GetOwner().GetLODGroup())))
	{
		// Clear LOD settings
		EditorData.SetLODGroup(NAME_None, false, false);
		const auto& NewGroup = LODSettings.GetLODGroup(GetOwner().GetLODGroup());
		for (int32 Index = 0; Index < EditorData.GetNumSourceModels(); ++Index)
		{
			EditorData.GetSourceModel(Index).ReductionSettings = NewGroup.GetDefaultSettings(0);
		}

		GetOwner().Build(true);

		// Raw mesh is now dirty, so the package has to be resaved
		GetOwner().MarkPackageDirty();
	}
}

#if WITH_EDITORONLY_DATA

bool FStaticMeshEditorData::LoadMeshDescription(int32 LodIndex, FMeshDescription& OutMeshDescription) const
{
	if (!IsSourceModelValid(LodIndex))
	{
		return false;
	}

	const FStaticMeshSourceModel& SourceModel = GetSourceModel(LodIndex);
	return SourceModel.LoadMeshDescription(OutMeshDescription);
}


bool FStaticMeshEditorData::CloneMeshDescription(int32 LodIndex, FMeshDescription& OutMeshDescription) const
{
	if (!IsSourceModelValid(LodIndex))
	{
		return false;
	}

	const FStaticMeshSourceModel& SourceModel = GetSourceModel(LodIndex);
	return SourceModel.CloneMeshDescription(OutMeshDescription);
}


FMeshDescription* FStaticMeshEditorData::GetMeshDescription(int32 LodIndex) const
{
	if (!IsSourceModelValid(LodIndex))
	{
		return nullptr;
	}

	// Require a const_cast here, because GetMeshDescription should ostensibly have const semantics,
	// but the lazy initialization (from the BulkData or the DDC) is a one-off event which breaks constness.
	FStaticMeshEditorData* MutableThis = const_cast<FStaticMeshEditorData*>(this);
	FStaticMeshSourceModel& SourceModel = MutableThis->GetSourceModel(LodIndex);

	return SourceModel.GetOrCacheMeshDescription();
}


bool FStaticMeshEditorData::IsMeshDescriptionValid(int32 LodIndex) const
{
	if (!IsSourceModelValid(LodIndex))
	{
		return false;
	}

	const FStaticMeshSourceModel& SourceModel = GetSourceModel(LodIndex);
	return SourceModel.IsMeshDescriptionValid();
}


FMeshDescription* FStaticMeshEditorData::CreateMeshDescription(int32 LodIndex)
{
	if (IsSourceModelValid(LodIndex))
	{
		FStaticMeshSourceModel& SourceModel = GetSourceModel(LodIndex);
		return SourceModel.CreateMeshDescription();
	}

	return nullptr;
}

FMeshDescription* FStaticMeshEditorData::CreateMeshDescription(int32 LodIndex, FMeshDescription InMeshDescription)
{
	FMeshDescription* NewMeshDescription = CreateMeshDescription(LodIndex);
	if (NewMeshDescription != nullptr)
	{
		*NewMeshDescription = MoveTemp(InMeshDescription);
	}

	return NewMeshDescription;
}


void FStaticMeshEditorData::CommitMeshDescription(int32 LodIndex, const UStaticMesh::FCommitMeshDescriptionParams& Params)
{
	// The source model must be created before calling this function
	check(IsSourceModelValid(LodIndex));

	FStaticMeshSourceModel& SourceModel = GetSourceModel(LodIndex);
	SourceModel.CommitMeshDescription(Params.bUseHashAsGuid);

	if (LodIndex == 0)
	{
		// For LOD0, cache the bounds of the mesh description in the static mesh for quick access
		if (GetOwner().IsNaniteAssembly())
		{
			GetOwner().CachedMeshDescriptionBounds.Reset(); // Nanite Assembly bounds must come from Nanite build
		}
		else if (SourceModel.GetCachedMeshDescription())
		{
			GetOwner().CachedMeshDescriptionBounds = SourceModel.GetCachedMeshDescription()->GetBounds();
		}
	}

#if WITH_EDITOR
	// Store the committed mesh description as a content-addressed cache record while the payload
	// is resident; a later build whose render data hits the cache would otherwise never produce it.
	{
		UE::DerivedData::FRequestOwner PutOwner(UE::DerivedData::EPriority::Normal);
		UE::StaticMesh::PutMeshDescriptionCacheRecord(PutOwner, UE::FSharedString(GetOwner().GetPathName()), SourceModel);
		PutOwner.KeepAlive();
	}
#endif

	// This part is not thread-safe, so we give the caller the option of calling it manually from the mainthread
	if (Params.bMarkPackageDirty)
	{
		GetOwner().MarkPackageDirty();
	}
}

void FStaticMeshEditorData::ClearMeshDescription(int32 LodIndex)
{
	if (IsSourceModelValid(LodIndex))
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(FStaticMeshEditorData::ClearMeshDescription);

		FStaticMeshSourceModel& SourceModel = GetSourceModel(LodIndex);
		SourceModel.ClearMeshDescription();
	}
}


void FStaticMeshEditorData::ClearMeshDescriptions()
{
	for (int LODIndex = 0; LODIndex < GetNumSourceModels(); LODIndex++)
	{
		ClearMeshDescription(LODIndex);
	}
}


bool FStaticMeshEditorData::LoadHiResMeshDescription(FMeshDescription& OutMeshDescription) const
{
	const FStaticMeshSourceModel& SourceModel = GetHiResSourceModel();
	return SourceModel.LoadMeshDescription(OutMeshDescription);
}


bool FStaticMeshEditorData::CloneHiResMeshDescription(FMeshDescription& OutMeshDescription) const
{
	const FStaticMeshSourceModel& SourceModel = GetHiResSourceModel();
	return SourceModel.CloneMeshDescription(OutMeshDescription);
}


FMeshDescription* FStaticMeshEditorData::GetHiResMeshDescription() const
{
	// Require a const_cast here, because GetMeshDescription should ostensibly have const semantics,
	// but the lazy initialization (from the BulkData or the DDC) is a one-off event which breaks constness.
	FStaticMeshEditorData* MutableThis = const_cast<FStaticMeshEditorData*>(this);
	FStaticMeshSourceModel& SourceModel = MutableThis->GetHiResSourceModel();

	return SourceModel.GetOrCacheMeshDescription();
}


bool FStaticMeshEditorData::IsHiResMeshDescriptionValid() const
{
	const FStaticMeshSourceModel& SourceModel = GetHiResSourceModel();
	return SourceModel.IsMeshDescriptionValid();
}


FMeshDescription* FStaticMeshEditorData::CreateHiResMeshDescription()
{
	FStaticMeshSourceModel& SourceModel = GetHiResSourceModel();
	return SourceModel.CreateMeshDescription();
}


FMeshDescription* FStaticMeshEditorData::CreateHiResMeshDescription(FMeshDescription InMeshDescription)
{
	FMeshDescription* NewMeshDescription = CreateHiResMeshDescription();
	if (NewMeshDescription != nullptr)
	{
		*NewMeshDescription = MoveTemp(InMeshDescription);
	}

	return NewMeshDescription;
}


void FStaticMeshEditorData::CommitHiResMeshDescription(const UStaticMesh::FCommitMeshDescriptionParams& Params)
{
	FStaticMeshSourceModel& SourceModel = GetHiResSourceModel();
	SourceModel.CommitMeshDescription(Params.bUseHashAsGuid);

#if WITH_EDITOR
	// Store the committed mesh description as a content-addressed cache record while the payload
	// is resident; a later build whose render data hits the cache would otherwise never produce it.
	{
		UE::DerivedData::FRequestOwner PutOwner(UE::DerivedData::EPriority::Normal);
		UE::StaticMesh::PutMeshDescriptionCacheRecord(PutOwner, UE::FSharedString(GetOwner().GetPathName()), SourceModel);
		PutOwner.KeepAlive();
	}
#endif

	// This part is not thread-safe, so we give the caller the option of calling it manually from the mainthread
	if (Params.bMarkPackageDirty)
	{
		GetOwner().MarkPackageDirty();
	}
}


void FStaticMeshEditorData::ClearHiResMeshDescription()
{
	FStaticMeshSourceModel& SourceModel = GetHiResSourceModel();
	SourceModel.ClearMeshDescription();
}


bool FStaticMeshEditorData::ModifyMeshDescription(int32 LodIndex, bool bAlwaysMarkDirty)
{
	FStaticMeshSourceModel& SourceModel = GetSourceModel(LodIndex);
	check(SourceModel.StaticMeshDescriptionBulkData != nullptr);
	return SourceModel.StaticMeshDescriptionBulkData->Modify(bAlwaysMarkDirty);
}


bool FStaticMeshEditorData::ModifyAllMeshDescriptions(bool bAlwaysMarkDirty)
{
	bool bResult = true;
	for (int LODIndex = 0; LODIndex < GetNumSourceModels(); LODIndex++)
	{
		if (!ModifyMeshDescription(LODIndex))
		{
			bResult = false;
		}
	}

	return bResult;
}


bool FStaticMeshEditorData::ModifyHiResMeshDescription(bool bAlwaysMarkDirty)
{
	FStaticMeshSourceModel& SourceModel = GetHiResSourceModel();
	check(SourceModel.StaticMeshDescriptionBulkData != nullptr);
	return SourceModel.StaticMeshDescriptionBulkData->Modify(bAlwaysMarkDirty);
}


void FStaticMeshEditorData::ConvertLegacySourceData()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FStaticMeshEditorData::CacheMeshData);

	// Generate MeshDescription source data in the DDC if no bulk data is present from the asset
	for (int32 LodIndex = 0; LodIndex < GetNumSourceModels(); ++LodIndex)
	{
		FStaticMeshSourceModel& SourceModel = GetSourceModel(LodIndex);

		// Legacy assets used to store their source data in the RawMeshBulkData
		// Migrate it to the new description if present
		SourceModel.ConvertRawMesh(LodIndex);
	}
}

bool FStaticMeshEditorData::AddUVChannel(int32 LODIndex)
{
	FMeshDescription* MeshDescription = GetMeshDescription(LODIndex);
	if (MeshDescription)
	{
		GetOwner().Modify();

		if (FStaticMeshOperations::AddUVChannel(*MeshDescription))
		{
			CommitMeshDescription(LODIndex);
			GetOwner().PostEditChange();

			return true;
		}
	}
	return false;
}

bool FStaticMeshEditorData::InsertUVChannel(int32 LODIndex, int32 UVChannelIndex)
{
	FMeshDescription* MeshDescription = GetMeshDescription(LODIndex);
	if (MeshDescription)
	{
		GetOwner().Modify();

		if (FStaticMeshOperations::InsertUVChannel(*MeshDescription, UVChannelIndex))
		{
			// Adjust the lightmap UV indices in the Build Settings to account for the new channel
			FMeshBuildSettings& LODBuildSettings = GetSourceModel(LODIndex).BuildSettings;
			if (UVChannelIndex <= LODBuildSettings.SrcLightmapIndex)
			{
				++LODBuildSettings.SrcLightmapIndex;
			}

			if (UVChannelIndex <= LODBuildSettings.DstLightmapIndex)
			{
				++LODBuildSettings.DstLightmapIndex;
			}

			if (IStaticMeshExtension* Extension = Cast<IStaticMeshExtension>(&GetOwner()))
			{
				const int32 LightMapIndex = Extension->GetLightMapCoordinateIndex();
				if (UVChannelIndex <= LightMapIndex)
				{
					Extension->SetLightMapCoordinateIndex(LightMapIndex + 1);
				}
			}

			CommitMeshDescription(LODIndex);
			GetOwner().PostEditChange();

			return true;
		}
	}
	return false;
}

bool FStaticMeshEditorData::RemoveUVChannel(int32 LODIndex, int32 UVChannelIndex)
{
	FMeshDescription* MeshDescription = GetMeshDescription(LODIndex);
	if (MeshDescription)
	{
		FMeshBuildSettings& LODBuildSettings = GetSourceModel(LODIndex).BuildSettings;

		if (LODBuildSettings.bGenerateLightmapUVs)
		{
			if (UVChannelIndex == LODBuildSettings.SrcLightmapIndex)
			{
				UE_LOGF(LogStaticMesh, Error, "RemoveUVChannel: To remove the lightmap source UV channel, disable \"Generate Lightmap UVs\" in the Build Settings.");
				return false;
			}

			if (UVChannelIndex == LODBuildSettings.DstLightmapIndex)
			{
				UE_LOGF(LogStaticMesh, Error, "RemoveUVChannel: To remove the lightmap destination UV channel, disable \"Generate Lightmap UVs\" in the Build Settings.");
				return false;
			}
		}

		GetOwner().Modify();

		if (FStaticMeshOperations::RemoveUVChannel(*MeshDescription, UVChannelIndex))
		{
			// Adjust the lightmap UV indices in the Build Settings to account for the removed channel
			if (UVChannelIndex < LODBuildSettings.SrcLightmapIndex)
			{
				--LODBuildSettings.SrcLightmapIndex;
			}

			if (UVChannelIndex < LODBuildSettings.DstLightmapIndex)
			{
				--LODBuildSettings.DstLightmapIndex;
			}

			if (IStaticMeshExtension* Extension = Cast<IStaticMeshExtension>(&GetOwner()))
			{
				const int32 LightMapIndex = Extension->GetLightMapCoordinateIndex();
				if (UVChannelIndex < LightMapIndex)
				{
					Extension->SetLightMapCoordinateIndex(LightMapIndex - 1);
				}
			}

			CommitMeshDescription(LODIndex);
			GetOwner().PostEditChange();

			return true;
		}
	}
	return false;
}

bool FStaticMeshEditorData::SetUVChannel(int32 LODIndex, int32 UVChannelIndex, const TMap<FVertexInstanceID, FVector2D>& TexCoords)
{
	FMeshDescription* MeshDescription = GetMeshDescription(LODIndex);
	if (!MeshDescription)
	{
		return false;
	}

	if (TexCoords.Num() < MeshDescription->VertexInstances().Num())
	{
		return false;
	}

	GetOwner().Modify();

	FStaticMeshAttributes Attributes(*MeshDescription);

	TMeshAttributesRef<FVertexInstanceID, FVector2f> UVs = Attributes.GetVertexInstanceUVs();
	for (const FVertexInstanceID VertexInstanceID : MeshDescription->VertexInstances().GetElementIDs())
	{
		if (const FVector2D* UVCoord = TexCoords.Find(VertexInstanceID))
		{
			UVs.Set(VertexInstanceID, UVChannelIndex, (FVector2f)*UVCoord);		// LWC_TODO: Precision loss? TexCoords should probably be passed as FVector2f.
		}
		else
		{
			ensureMsgf(false, TEXT("Tried to apply UV data that did not match the StaticMesh MeshDescription."));
		}
	}

	CommitMeshDescription(LODIndex);
	GetOwner().PostEditChange();

	return true;
}

bool FStaticMeshEditorData::SetUVChannel(int32 LODIndex, int32 UVChannelIndex, const TMap<FVertexInstanceID, FVector2f>& TexCoords)
{
	FMeshDescription* MeshDescription = GetMeshDescription(LODIndex);
	if (!MeshDescription)
	{
		return false;
	}

	if (TexCoords.Num() < MeshDescription->VertexInstances().Num())
	{
		return false;
	}

	GetOwner().Modify();

	FStaticMeshAttributes Attributes(*MeshDescription);

	TMeshAttributesRef<FVertexInstanceID, FVector2f> UVs = Attributes.GetVertexInstanceUVs();
	for (const FVertexInstanceID VertexInstanceID : MeshDescription->VertexInstances().GetElementIDs())
	{
		if (const FVector2f* UVCoord = TexCoords.Find(VertexInstanceID))
		{
			UVs.Set(VertexInstanceID, UVChannelIndex, *UVCoord);
		}
		else
		{
			ensureMsgf(false, TEXT("Tried to apply UV data that did not match the StaticMesh MeshDescription."));
		}
	}

	CommitMeshDescription(LODIndex);
	GetOwner().PostEditChange();

	return true;
}

#endif

int32 FStaticMeshEditorData::GetNumUVChannels(int32 LODIndex) const
{
	int32 NumUVChannels = 0;
#if WITH_EDITORONLY_DATA
	FMeshDescription* MeshDescription = GetMeshDescription(LODIndex);
	if (MeshDescription && !MeshDescription->IsEmpty())
	{
		FStaticMeshConstAttributes Attributes(*MeshDescription);
		NumUVChannels = Attributes.GetVertexInstanceUVs().GetNumChannels();
	}
#endif
	return NumUVChannels;
}

#endif // WITH_EDITOR

UStaticMeshDescription* FStaticMeshEngineData::GetStaticMeshDescription(int32 LODIndex)
{
#if WITH_EDITOR
	FStaticMeshEditorData& EditorData = GetOwner().GetPartial<FStaticMeshEditorData>();
	if (LODIndex < EditorData.GetNumSourceModels())
	{
		EditorData.GetSourceModel(LODIndex).GetOrCacheMeshDescription();
		return EditorData.GetSourceModel(LODIndex).GetCachedStaticMeshDescription();
	}
#endif
	return nullptr;
}

/**
 * Returns vertex color data by position.
 * For matching to reimported meshes that may have changed or copying vertex paint data from mesh to mesh.
 *
 *	@param	VertexColorData		(out)A map of vertex position data and its color. The method fills this map.
 */
void FStaticMeshEngineData::GetVertexColorData(TMap<FVector3f, FColor>& VertexColorData)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FStaticMeshEngineData::GetVertexColorData);
	VertexColorData.Empty();
#if WITH_EDITOR
	FStaticMeshEditorData& EditorData = GetOwner().GetPartial<FStaticMeshEditorData>();
	// What LOD to get vertex colors from.  
	// Currently mesh painting only allows for painting on the first lod.
	const uint32 PaintingMeshLODIndex = 0;
	if (EditorData.IsSourceModelValid(PaintingMeshLODIndex))
	{
		if (!EditorData.GetSourceModel(PaintingMeshLODIndex).IsRawMeshEmpty())
		{
			FMeshDescription* MeshDescription = EditorData.GetMeshDescription(PaintingMeshLODIndex);
			VertexColorData.Reserve(MeshDescription->Vertices().Num());
			TVertexAttributesConstRef<FVector3f> Positions = FStaticMeshConstAttributes(*MeshDescription).GetVertexPositions();
			TVertexInstanceAttributesConstRef<FVector4f> Colors = FStaticMeshConstAttributes(*MeshDescription).GetVertexInstanceColors();
			for(FVertexInstanceID VertexInstanceID : MeshDescription->VertexInstances().GetElementIDs())
			{
				FVertexID VertexID = MeshDescription->GetVertexInstanceVertex(VertexInstanceID);
				FColor Color = FLinearColor(Colors[VertexInstanceID]).ToFColorSRGB();
				const FVector3f& Position = Positions[VertexID];
				if (!VertexColorData.Contains(Position))
				{
					VertexColorData.Add(Position, Color);
				}
			}
		}
	}
#endif // #if WITH_EDITORONLY_DATA
}

/**
 * Sets vertex color data by position.
 * Map of vertex color data by position is matched to the vertex position in the mesh
 * and nearest matching vertex color is used.
 *
 *	@param	VertexColorData		A map of vertex position data and color.
 */
void FStaticMeshEngineData::SetVertexColorData(const TMap<FVector3f, FColor>& VertexColorData)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FStaticMeshEngineData::SetVertexColorData);
#if WITH_EDITOR
	FStaticMeshEditorData& EditorData = GetOwner().GetPartial<FStaticMeshEditorData>();
	// What LOD to get vertex colors from.  
	// Currently mesh painting only allows for painting on the first lod.
	const uint32 PaintingMeshLODIndex = 0;
	if (EditorData.IsSourceModelValid(PaintingMeshLODIndex))
	{
		if (EditorData.GetSourceModel(PaintingMeshLODIndex).IsRawMeshEmpty() == false)
		{
			FMeshDescription* MeshDescription = EditorData.GetMeshDescription(PaintingMeshLODIndex);
			TVertexAttributesRef<FVector3f> Positions = FStaticMeshAttributes(*MeshDescription).GetVertexPositions();
			TVertexInstanceAttributesRef<FVector4f> Colors = FStaticMeshAttributes(*MeshDescription).GetVertexInstanceColors();
			for (FVertexInstanceID VertexInstanceID : MeshDescription->VertexInstances().GetElementIDs())
			{
				FVertexID VertexID = MeshDescription->GetVertexInstanceVertex(VertexInstanceID);
				const FVector3f& Position = Positions[VertexID];
				if (const FColor* Color = VertexColorData.Find(Position))
				{
					Colors[VertexInstanceID] = FVector4f(FLinearColor::FromSRGBColor(*Color));
				}
				else
				{
					Colors[VertexInstanceID] = FVector4f(FLinearColor::White);
				}
			}
			EditorData.CommitMeshDescription(PaintingMeshLODIndex);
		}
	}
	// TODO_STATICMESH: Build?
#endif // #if WITH_EDITOR
}

void FStaticMeshEngineData::RemoveVertexColors()
{
#if WITH_EDITOR
	FStaticMeshEditorData& EditorData = GetOwner().GetPartial<FStaticMeshEditorData>();
	bool bRemovedVertexColors = false;

	for (int32 LodIndex = 0; LodIndex < EditorData.GetNumSourceModels(); LodIndex++)
	{
		FStaticMeshSourceModel& SourceModel = EditorData.GetSourceModel(LodIndex);
		if (!SourceModel.IsRawMeshEmpty())
		{
			FMeshDescription* MeshDescription = EditorData.GetMeshDescription(LodIndex);
			TVertexInstanceAttributesRef<FVector4f> Colors = FStaticMeshAttributes(*MeshDescription).GetVertexInstanceColors();
			for (FVertexInstanceID VertexInstanceID : MeshDescription->VertexInstances().GetElementIDs())
			{
				Colors[VertexInstanceID] = FVector4f(FLinearColor::White);
			}
			EditorData.CommitMeshDescription(LodIndex);
			bRemovedVertexColors = true;
		}
	}

	if (bRemovedVertexColors)
	{
		GetOwner().Build();
		GetOwner().MarkPackageDirty();
		GetOwner().OnMeshChanged.Broadcast();
	}
#endif
}

// UStaticMesh's accessors for FStaticMeshEditorData.

#if WITH_EDITOR

void UStaticMesh::GetLODGroups(TArray<FName>& OutLODGroups)
{
	FStaticMeshEditorData::GetLODGroups(OutLODGroups);
}

void UStaticMesh::GetLODGroupsDisplayNames(TArray<FText>& OutLODGroupsDisplayNames)
{
	FStaticMeshEditorData::GetLODGroupsDisplayNames(OutLODGroupsDisplayNames);
}

bool UStaticMesh::IsReductionActive(int32 LodIndex) const
{
	return GetPartial<FStaticMeshEditorData>().IsReductionActive(LodIndex);
}

FMeshReductionSettings UStaticMesh::GetReductionSettings(int32 LODIndex) const
{
	return GetPartial<FStaticMeshEditorData>().GetReductionSettings(LODIndex);
}

bool UStaticMesh::GetEnableLODStreaming(const ITargetPlatform* TargetPlatform) const
{
	return GetPartial<FStaticMeshEditorData>().GetEnableLODStreaming(TargetPlatform);
}

void UStaticMesh::SetLODGroup(FName NewGroup, bool bRebuildImmediately, bool bAllowModify)
{
	GetPartial<FStaticMeshEditorData>().SetLODGroup(NewGroup, bRebuildImmediately, bAllowModify);
}

int32 UStaticMesh::GetNumSourceModels() const
{
	return GetPartial<FStaticMeshEditorData>().GetNumSourceModels();
}

bool UStaticMesh::IsSourceModelValid(int32 Index) const
{
	return GetPartial<FStaticMeshEditorData>().IsSourceModelValid(Index);
}

const TArray<FStaticMeshSourceModel>& UStaticMesh::GetSourceModels() const
{
	return GetPartial<FStaticMeshEditorData>().GetSourceModels();
}

const FStaticMeshSourceModel& UStaticMesh::GetSourceModel(int32 Index) const
{
	return GetPartial<FStaticMeshEditorData>().GetSourceModel(Index);
}

FStaticMeshSourceModel& UStaticMesh::GetSourceModel(int32 Index)
{
	return GetPartial<FStaticMeshEditorData>().GetSourceModel(Index);
}

void UStaticMesh::RemoveUnusedMaterialSlots(UStaticMesh* StaticMesh)
{
	FStaticMeshEditorData::RemoveUnusedMaterialSlots(StaticMesh);
}

FStaticMeshSourceModel& UStaticMesh::AddSourceModel()
{
	return GetPartial<FStaticMeshEditorData>().AddSourceModel();
}

void UStaticMesh::SetNumSourceModels(const int32 Num)
{
	GetPartial<FStaticMeshEditorData>().SetNumSourceModels(Num);
}

void UStaticMesh::RemoveSourceModel(const int32 Index)
{
	GetPartial<FStaticMeshEditorData>().RemoveSourceModel(Index);
}

TArray<FStaticMeshSourceModel>&& UStaticMesh::MoveSourceModels()
{
	return GetPartial<FStaticMeshEditorData>().MoveSourceModels();
}

void UStaticMesh::SetSourceModels(TArray<FStaticMeshSourceModel>&& InSourceModels)
{
	GetPartial<FStaticMeshEditorData>().SetSourceModels(MoveTemp(InSourceModels));
}

const FStaticMeshSourceModel& UStaticMesh::GetHiResSourceModel() const
{
	return GetPartial<FStaticMeshEditorData>().GetHiResSourceModel();
}

FStaticMeshSourceModel& UStaticMesh::GetHiResSourceModel()
{
	return GetPartial<FStaticMeshEditorData>().GetHiResSourceModel();
}

FStaticMeshSourceModel&& UStaticMesh::MoveHiResSourceModel()
{
	return GetPartial<FStaticMeshEditorData>().MoveHiResSourceModel();
}

void UStaticMesh::SetHiResSourceModel(FStaticMeshSourceModel&& InSourceModel)
{
	GetPartial<FStaticMeshEditorData>().SetHiResSourceModel(MoveTemp(InSourceModel));
}

int64 UStaticMesh::GetBuildRequiredMemoryEstimate() const
{
	return GetPartial<FStaticMeshEditorData>().GetBuildRequiredMemoryEstimate();
}

bool UStaticMesh::CanLODsShareStaticLighting() const
{
	return GetPartial<FStaticMeshEditorData>().CanLODsShareStaticLighting();
}

void UStaticMesh::ConvertLegacyLODDistance()
{
	GetPartial<FStaticMeshEditorData>().ConvertLegacyLODDistance();
}

void UStaticMesh::ConvertLegacyLODScreenArea()
{
	GetPartial<FStaticMeshEditorData>().ConvertLegacyLODScreenArea();
}

bool UStaticMesh::LoadMeshDescription(int32 LodIndex, FMeshDescription& OutMeshDescription) const
{
	return GetPartial<FStaticMeshEditorData>().LoadMeshDescription(LodIndex, OutMeshDescription);
}

bool UStaticMesh::CloneMeshDescription(int32 LodIndex, FMeshDescription& OutMeshDescription) const
{
	return GetPartial<FStaticMeshEditorData>().CloneMeshDescription(LodIndex, OutMeshDescription);
}

FMeshDescription* UStaticMesh::GetMeshDescription(int32 LodIndex) const
{
	return GetPartial<FStaticMeshEditorData>().GetMeshDescription(LodIndex);
}

bool UStaticMesh::IsMeshDescriptionValid(int32 LodIndex) const
{
	return GetPartial<FStaticMeshEditorData>().IsMeshDescriptionValid(LodIndex);
}

FMeshDescription* UStaticMesh::CreateMeshDescription(int32 LodIndex)
{
	return GetPartial<FStaticMeshEditorData>().CreateMeshDescription(LodIndex);
}

FMeshDescription* UStaticMesh::CreateMeshDescription(int32 LodIndex, FMeshDescription InMeshDescription)
{
	return GetPartial<FStaticMeshEditorData>().CreateMeshDescription(LodIndex, MoveTemp(InMeshDescription));
}

void UStaticMesh::CommitMeshDescription(int32 LodIndex, const FCommitMeshDescriptionParams& Params)
{
	GetPartial<FStaticMeshEditorData>().CommitMeshDescription(LodIndex, Params);
}

void UStaticMesh::ClearMeshDescription(int32 LodIndex)
{
	GetPartial<FStaticMeshEditorData>().ClearMeshDescription(LodIndex);
}

void UStaticMesh::ClearMeshDescriptions()
{
	GetPartial<FStaticMeshEditorData>().ClearMeshDescriptions();
}

bool UStaticMesh::LoadHiResMeshDescription(FMeshDescription& OutMeshDescription) const
{
	return GetPartial<FStaticMeshEditorData>().LoadHiResMeshDescription(OutMeshDescription);
}

bool UStaticMesh::CloneHiResMeshDescription(FMeshDescription& OutMeshDescription) const
{
	return GetPartial<FStaticMeshEditorData>().CloneHiResMeshDescription(OutMeshDescription);
}

FMeshDescription* UStaticMesh::GetHiResMeshDescription() const
{
	return GetPartial<FStaticMeshEditorData>().GetHiResMeshDescription();
}

bool UStaticMesh::IsHiResMeshDescriptionValid() const
{
	return GetPartial<FStaticMeshEditorData>().IsHiResMeshDescriptionValid();
}

FMeshDescription* UStaticMesh::CreateHiResMeshDescription()
{
	return GetPartial<FStaticMeshEditorData>().CreateHiResMeshDescription();
}

FMeshDescription* UStaticMesh::CreateHiResMeshDescription(FMeshDescription InMeshDescription)
{
	return GetPartial<FStaticMeshEditorData>().CreateHiResMeshDescription(MoveTemp(InMeshDescription));
}

void UStaticMesh::CommitHiResMeshDescription(const FCommitMeshDescriptionParams& Params)
{
	GetPartial<FStaticMeshEditorData>().CommitHiResMeshDescription(Params);
}

void UStaticMesh::ClearHiResMeshDescription()
{
	GetPartial<FStaticMeshEditorData>().ClearHiResMeshDescription();
}

bool UStaticMesh::ModifyMeshDescription(int32 LodIndex, bool bAlwaysMarkDirty)
{
	return GetPartial<FStaticMeshEditorData>().ModifyMeshDescription(LodIndex, bAlwaysMarkDirty);
}

bool UStaticMesh::ModifyAllMeshDescriptions(bool bAlwaysMarkDirty)
{
	return GetPartial<FStaticMeshEditorData>().ModifyAllMeshDescriptions(bAlwaysMarkDirty);
}

bool UStaticMesh::ModifyHiResMeshDescription(bool bAlwaysMarkDirty)
{
	return GetPartial<FStaticMeshEditorData>().ModifyHiResMeshDescription(bAlwaysMarkDirty);
}

void UStaticMesh::ConvertLegacySourceData()
{
	GetPartial<FStaticMeshEditorData>().ConvertLegacySourceData();
}

bool UStaticMesh::AddUVChannel(int32 LODIndex)
{
	return GetPartial<FStaticMeshEditorData>().AddUVChannel(LODIndex);
}

bool UStaticMesh::InsertUVChannel(int32 LODIndex, int32 UVChannelIndex)
{
	return GetPartial<FStaticMeshEditorData>().InsertUVChannel(LODIndex, UVChannelIndex);
}

bool UStaticMesh::RemoveUVChannel(int32 LODIndex, int32 UVChannelIndex)
{
	return GetPartial<FStaticMeshEditorData>().RemoveUVChannel(LODIndex, UVChannelIndex);
}

bool UStaticMesh::SetUVChannel(int32 LODIndex, int32 UVChannelIndex, const TMap<FVertexInstanceID, FVector2D>& TexCoords)
{
	return GetPartial<FStaticMeshEditorData>().SetUVChannel(LODIndex, UVChannelIndex, TexCoords);
}

bool UStaticMesh::SetUVChannel(int32 LODIndex, int32 UVChannelIndex, const TMap<FVertexInstanceID, FVector2f>& TexCoords)
{
	return GetPartial<FStaticMeshEditorData>().SetUVChannel(LODIndex, UVChannelIndex, TexCoords);
}

int32 UStaticMesh::GetNumUVChannels(int32 LODIndex) const
{
	return GetPartial<FStaticMeshEditorData>().GetNumUVChannels(LODIndex);
}

#endif // WITH_EDITOR

#undef LOCTEXT_NAMESPACE
