// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "StaticMeshEditorData.h"

#include "MeshDescription.h"
#include "Misc/DataValidation.h"
#include "Serialization/Archive.h"
#include "StripDataFlags.h"
#include "UObject/AssetRegistryTagsContext.h"
#include "UObject/EditorObjectVersion.h"
#include "UObject/FrameworkObjectVersion.h"
#include "UObject/ObjectVersion.h"
#include "UObject/UE5MainStreamObjectVersion.h"

#if WITH_EDITOR
#include "DerivedDataRequestOwner.h"
#include "DerivedDataRequestTypes.h"
#include "Engine/StaticMeshExtension.h"
#include "HAL/IConsoleManager.h"
#include "IMeshReduction.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "RawMesh.h"
#include "RenderAssetsLogs.h"
#include "RenderMath.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshDescriptionCache.h"
#include "StaticMeshLODGroup.h"
#include "StaticMeshOperations.h"
#include "StaticMeshRenderData.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(StaticMeshEditorData)

#define LOCTEXT_NAMESPACE "StaticMesh"

#if WITH_EDITORONLY_DATA

void FStaticMeshEditorData::CreateDefaultSubobjects(const FObjectInitializer& ObjectInitializer)
{
	HiResSourceModel.StaticMeshDescriptionBulkData = ObjectInitializer.CreateDefaultSubobject<UStaticMeshDescriptionBulkData>(&GetOwner(), TEXT("HiResMeshDescription"));
	HiResSourceModel.StaticMeshDescriptionBulkData->SetFlags(RF_Transactional);
}

void FStaticMeshEditorData::DeclareConstructClasses(TArray<FTopLevelAssetPath>& OutConstructClasses, const UClass* SpecificSubclass)
{
	OutConstructClasses.Add(FTopLevelAssetPath(UStaticMeshDescriptionBulkData::StaticClass()));
}

void FStaticMeshEditorData::Serialize(FArchive& Ar)
{
	UStaticMesh& Mesh = GetOwner();

	// The owner reads or writes its strip flags before it forwards here. Taking them tells the owner that this ran. Only UStaticMesh::Serialize
	// may call this: without the flags the editor-only part of the stream can't be read or written, and skipping it would corrupt the stream.
	check(Mesh.SerializeStripFlags);
#if WITH_EDITOR
	const FStripDataFlags& StripFlags = *Mesh.SerializeStripFlags;
#endif
	Mesh.SerializeStripFlags = nullptr;

#if WITH_EDITOR
	if (!StripFlags.IsEditorDataStripped())
	{
		const bool bIsSavingPackage = Ar.GetSavePackageData() != nullptr && !Ar.IsCooking();
		for (int32 i = 0; i < GetNumSourceModels(); ++i)
		{
			FStaticMeshSourceModel& SrcModel = GetSourceModel(i);

			// A null or garbage bulk data object is not exported, so the mesh would be saved without its mesh description and fail to
			// build when it is next loaded. Catch it here, in the session that produced the bad state.
			ensureMsgf(!bIsSavingPackage || IsValid(SrcModel.StaticMeshDescriptionBulkData),
				TEXT("Saving %s with invalid mesh description bulk data for LOD %d"), *Mesh.GetPathName(), i);

			SrcModel.SerializeBulkData(Ar, &Mesh);

			// Automatically detect assets saved before CL 16135278 which changed F16 to RTNE
			//	set them to bUseBackwardsCompatibleF16TruncUVs
			if ( Ar.IsLoading() && Ar.CustomVer(FUE5MainStreamObjectVersion::GUID) < FUE5MainStreamObjectVersion::DirLightsAreAtmosphereLightsByDefault)
			{
				SrcModel.BuildSettings.bUseBackwardsCompatibleF16TruncUVs = true;
			}
		}

		if (Ar.CustomVer(FEditorObjectVersion::GUID) < FEditorObjectVersion::UPropertryForMeshSection)
		{
			Mesh.GetSectionInfoMap().Serialize(Ar);
		}

		// Need to set a flag rather than do conversion in place as RenderData is not
		// created until postload and it is needed for bounding information
		Mesh.SetRequiresLODDistanceConversion(Ar.UEVer() < VER_UE4_STATIC_MESH_SCREEN_SIZE_LODS);
		Mesh.SetRequiresLODScreenSizeConversion(Ar.CustomVer(FFrameworkObjectVersion::GUID) < FFrameworkObjectVersion::LODsUseResolutionIndependentScreenSize);
	}
#endif // WITH_EDITOR
}

EDataValidationResult FStaticMeshEditorData::IsDataValid(FDataValidationContext& Context) const
{
	EDataValidationResult ValidationResult = EDataValidationResult::NotValidated;

#if WITH_EDITOR
	// a cooked static mesh asset is probably not going to have valid SourceModels (?)
	if (GetOwner().GetPackage()->HasAnyPackageFlags(PKG_Cooked) == false)
	{
		if (GetSourceModels().Num() == 0)
		{
			Context.AddError(LOCTEXT("StaticMeshValidation_NoSourceModel", "This Static Mesh Asset has no Source Models. This asset is not repairable, the Asset is corrupted and must be deleted."));
			ValidationResult = EDataValidationResult::Invalid;
		}
		else if (GetSourceModels()[0].IsSourceModelInitialized() == false)
		{
			Context.AddError(LOCTEXT("StaticMeshValidation_UninitializedLOD0", "This Static Mesh Asset has no LOD0 Source Model mesh. This asset is not repairable, the Asset is corrupted and must be deleted."));
			ValidationResult = EDataValidationResult::Invalid;
		}
		
		if (!GIsBuildMachine)
		{
			const int32 LodCount = GetNumSourceModels();
			for (int32 LodIndex = 0; LodIndex < LodCount; ++LodIndex)
			{
				const FStaticMeshSourceModel& SrcModel = GetSourceModel(LodIndex);
				if (const FMeshDescription* LodMeshDescription = GetMeshDescription(LodIndex))
				{
					if (LodMeshDescription->IsEmpty())
					{
						FFormatNamedArguments Args;
						Args.Add(TEXT("LODIndex"), LodIndex);
						Context.AddError(FText::Format(LOCTEXT("StaticMeshValidation_EmptyLodMeshDescription", "Empty lod {LODIndex} mesh geometry. Lod {LODIndex} mesh geometry should not be empty."), Args));
						ValidationResult = EDataValidationResult::Invalid;
					}
					//If we have the lod 0 meshdescription, verify the hi-res mesh description
					if (LodIndex == 0 && IsHiResMeshDescriptionValid())
					{
						if (const FMeshDescription* HiResMeshDescription = GetHiResMeshDescription())
						{
							if (HiResMeshDescription->IsEmpty())
							{
								Context.AddError(LOCTEXT("StaticMeshValidation_EmptyHiResMeshDescription", "Empty hi-res mesh geometry. Nanite hi-res mesh geometry should not be empty."));
								ValidationResult = EDataValidationResult::Invalid;
							}

							//Validate the number of sections
							if (HiResMeshDescription->PolygonGroups().Num() > LodMeshDescription->PolygonGroups().Num())
							{
								Context.AddError(LOCTEXT("StaticMeshValidation_HiresMoreSectionThanLod0", "Invalid hi-res mesh description. The number of sections from the hires mesh is higher than LOD 0 section count. This is not supported and LOD 0 will be used as a fallback to build nanite data."));
								ValidationResult = EDataValidationResult::Invalid;
							}
						}
					}
				}
			}
		}
	}
#endif // WITH_EDITOR

	return ValidationResult;
}

void FStaticMeshEditorData::GetAssetRegistryTags(FAssetRegistryTagsContext Context) const
{
#if WITH_EDITOR
	Context.AddTag(UObject::FAssetRegistryTag("HasHiResMesh", IsHiResMeshDescriptionValid() ? TEXT("True") : TEXT("False"), UObject::FAssetRegistryTag::TT_Alphabetical));
	Context.AddTag(UObject::FAssetRegistryTag("BuildRequiredMemoryEstimate", FString::Printf(TEXT("%llu"), GetBuildRequiredMemoryEstimate()), UObject::FAssetRegistryTag::TT_Numerical, UObject::FAssetRegistryTag::TD_Memory));
#endif
}

#if WITH_EDITOR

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
		if (IStaticMeshExtension* Extension = Cast<IStaticMeshExtension>(&GetOwner()))
		{
			Extension->SetLightMapResolution(GroupSettings.GetDefaultLightMapResolution());
		}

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

#endif // WITH_EDITORONLY_DATA

#undef LOCTEXT_NAMESPACE
