// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The partial functions that read or write the source models and need Engine: FStaticMeshSourceModelFunctions's, and
// FStaticMeshEngineData's that games declare too. FStaticMeshEditorData's own functions are in MeshBuild.

#include "StaticMeshSourceModels.h"

#include "StaticMeshAttributes.h"
#include "StaticMeshDescription.h"
#include "StaticMeshEngineData.h"
#include "StaticMeshResources.h"

#if WITH_EDITOR
#include "Async/Async.h"
#include "EditorFramework/AssetImportData.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "MeshUtilities.h"
#include "Modules/ModuleManager.h"
#include "RawMesh.h"
#include "RenderAssetsLogs.h"
#include "StaticMeshBuild/StaticMeshDerivedDataKey.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshLODGroup.h"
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

#undef LOCTEXT_NAMESPACE
