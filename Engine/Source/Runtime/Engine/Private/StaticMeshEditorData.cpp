// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "StaticMeshEditorData.h"

#include "MeshDescription.h"
#include "Misc/DataValidation.h"
#include "Serialization/Archive.h"
#include "StripDataFlags.h"
#include "UObject/EditorObjectVersion.h"
#include "UObject/FrameworkObjectVersion.h"
#include "UObject/ObjectVersion.h"
#include "UObject/UE5MainStreamObjectVersion.h"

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

#if WITH_EDITOR
EDataValidationResult FStaticMeshEditorData::IsDataValid(FDataValidationContext& Context) const
{
	EDataValidationResult ValidationResult = EDataValidationResult::NotValidated;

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

	return ValidationResult;
}

void FStaticMeshEditorData::GetAssetRegistryTags(FAssetRegistryTagsContext Context) const
{
	Context.AddTag(UObject::FAssetRegistryTag("HasHiResMesh", IsHiResMeshDescriptionValid() ? TEXT("True") : TEXT("False"), UObject::FAssetRegistryTag::TT_Alphabetical));
	Context.AddTag(UObject::FAssetRegistryTag("BuildRequiredMemoryEstimate", FString::Printf(TEXT("%llu"), GetBuildRequiredMemoryEstimate()), UObject::FAssetRegistryTag::TT_Numerical, UObject::FAssetRegistryTag::TD_Memory));
}
#endif // WITH_EDITOR

#endif // WITH_EDITORONLY_DATA

#undef LOCTEXT_NAMESPACE
