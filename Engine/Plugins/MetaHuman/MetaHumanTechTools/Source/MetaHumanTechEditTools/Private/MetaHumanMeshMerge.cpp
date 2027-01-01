// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MetaHumanMeshMerge.h"

#include "MetaHumanTechEditToolsLog.h"

#include "UDynamicMesh.h"
#include "DynamicMesh/DynamicMesh3.h"
#include "DynamicMeshEditor.h"
#include "DynamicMesh/MeshIndexMappings.h"
#include "DynamicMesh/DynamicVertexSkinWeightsAttribute.h"
#include "DynamicMesh/DynamicBoneAttribute.h"
#include "DynamicMesh/MeshBones.h"
#include "DynamicMeshToMeshDescription.h"
#include "MeshDescriptionToDynamicMesh.h"
#include "GeometryScript/MeshAssetFunctions.h"
#include "GeometryScript/MeshBasicEditFunctions.h"
#include "GeometryScript/CreateNewAssetUtilityFunctions.h"
#include "GeometryScript/MeshBoneWeightFunctions.h"

#include "Animation/Skeleton.h"
#include "Engine/SkeletalMesh.h"
#include "MeshDescription.h"
#include "Misc/PackageName.h"
#include "ReferenceSkeleton.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshOperations.h"
#include "RenderingThread.h"
#include "AssetUtils/CreateStaticMeshUtil.h"
#include "AssetUtils/CreateSkeletalMeshUtil.h"
#include "Engine/SkinnedAssetCommon.h"
#include "Rendering/SkeletalMeshModel.h"
#include "SkeletalMeshAttributes.h"
#include "SkeletalMeshEngineData.h"
#include "MeshConversionOptions.h"
#include "BoneWeights.h"
#include "SkeletalMeshOperations.h"
#include "SkinnedAssetCompiler.h"

#define LOCTEXT_NAMESPACE "MetaHumanMeshMerge"

namespace UE::MetaHuman::MeshMerge
{
	static bool AddLODFromMeshDescription(FMeshDescription&& InMeshDescription, USkeletalMesh* InSkeletalMesh)
	{
		double time = FPlatformTime::Seconds();

		FSkeletalMeshModel* ImportedModels = InSkeletalMesh->GetImportedModel();
		const int32 LODIndex = ImportedModels->LODModels.Num();
		if (!(LODIndex + 1 == InSkeletalMesh->GetLODNum()))
		{
			return false;
		}
		ImportedModels->LODModels.Add(new FSkeletalMeshLODModel);

		InSkeletalMesh->CreateMeshDescription(LODIndex, MoveTemp(InMeshDescription));

		return true;
	}

	static bool ValidateSkinWeightAttribute(
		const FMeshDescription& InMeshDescription,
		const FReferenceSkeleton& InReferenceSkeleton
	)
	{
		using namespace UE::AnimationCore;
		FSkeletalMeshConstAttributes MeshAttributes{ InMeshDescription };

		TArray<FName> Profiles = MeshAttributes.GetSkinWeightProfileNames();
		if (Profiles.IsEmpty())
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "Mesh description doesn't have a skin weight attribute.");
			return false;
		}

		FBoneIndexType BoneIndexMax = static_cast<FBoneIndexType>(InReferenceSkeleton.GetRawBoneNum());

		// We use the first profile. Usually that's the default profile, unless we have nothing but alternate profiles.
		FSkinWeightsVertexAttributesConstRef VertexSkinWeights = MeshAttributes.GetVertexSkinWeights(Profiles[0]);
		for (const FVertexID VertexID : InMeshDescription.Vertices().GetElementIDs())
		{
			for (FBoneWeight BoneWeight : VertexSkinWeights.Get(VertexID))
			{
				if (BoneWeight.GetBoneIndex() >= BoneIndexMax)
				{
					UE_LOGF(LogMetaHumanTechEditTools, Error, "Mesh description's skin weight refers to a non-existent bone (%d of %d).", BoneWeight.GetBoneIndex(), BoneIndexMax);
					return false;
				}
			}
		}
		return true;
	}

	bool InitializeSkeletalMeshFromMeshDescriptions(
		USkeletalMesh* InSkeletalMesh,
		TArrayView<const FMeshDescription*> InMeshDescriptions,
		TConstArrayView<FSkeletalMaterial> InMaterials,
		const FReferenceSkeleton& InReferenceSkeleton,
		const bool bInRecomputeNormals,
		const bool bInRecomputeTangents)
	{
		if (!InSkeletalMesh)
		{
			return false;
		}

		if (!InSkeletalMesh->GetImportedModel()->LODModels.IsEmpty())
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "Skeletal mesh '%ls' is not empty", *InSkeletalMesh->GetPathName());
			return false;
		}

		if (InMeshDescriptions.IsEmpty())
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "No mesh descriptions given");
			return false;
		}

		if (InMaterials.IsEmpty())
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "No materials given");
			return false;
		}

		// Ensure all mesh descriptions have a skin weight attribute.
		for (const FMeshDescription* MeshDescription : InMeshDescriptions)
		{
			if (!ValidateSkinWeightAttribute(*MeshDescription, InReferenceSkeleton))
			{
				return false;
			}
		}

		// Set the materials before we start converting.
		InSkeletalMesh->SetMaterials(TArray<FSkeletalMaterial>{InMaterials});

		TSet<FName> ValidMaterialSlotNames;
		for (int32 Index = 0; Index < InMaterials.Num(); Index++)
		{
			const FSkeletalMaterial& Material = InMaterials[Index];
			if (!Material.MaterialSlotName.IsNone())
			{
				ValidMaterialSlotNames.Add(Material.MaterialSlotName);
			}
		}

		// Initialize the skeletal mesh reference skeleton and source models.
		{
			//FScopedSkeletalMeshPostEditChange ScopedPostEditChange(InSkeletalMesh);
			//InSkeletalMesh->PreEditChange(nullptr);
			InSkeletalMesh->SetRefSkeleton(InReferenceSkeleton);

			// Calculate the initial pose from the reference skeleton.
			InSkeletalMesh->CalculateInvRefMatrices();

			bool bFirstSourceModel = true;

			for (const FMeshDescription* MeshDescription : InMeshDescriptions)
			{
				// Add default LOD build settings.
				const int32 AddedLODInfoIndex = InSkeletalMesh->GetLODNum();
				FSkeletalMeshLODInfo& SkeletalLODInfo = InSkeletalMesh->AddLODInfo();
				SkeletalLODInfo.ReductionSettings.NumOfTrianglesPercentage = 1.0f;
				SkeletalLODInfo.ReductionSettings.NumOfVertPercentage = 1.0f;
				SkeletalLODInfo.ReductionSettings.MaxDeviationPercentage = 0.0f;
				SkeletalLODInfo.LODHysteresis = 0.02f;

				SkeletalLODInfo.BuildSettings.bRecomputeNormals = bInRecomputeNormals;
				SkeletalLODInfo.BuildSettings.bRecomputeTangents = bInRecomputeTangents;

				FMeshDescription ClonedDescription(*MeshDescription);

				// Fix up the material slot names on the mesh to match the ones in the material list. If the name is
				// either NAME_None, or doesn't exist in the material list, we use the group index to index into the
				// material list to resolve the name.
				FSkeletalMeshAttributes Attributes(ClonedDescription);
				TPolygonGroupAttributesRef<FName> MaterialSlotNamesAttribute = Attributes.GetPolygonGroupMaterialSlotNames();
				for (FPolygonGroupID PolygonGroupID : ClonedDescription.PolygonGroups().GetElementIDs())
				{
					if (!ValidMaterialSlotNames.Contains(MaterialSlotNamesAttribute.Get(PolygonGroupID)))
					{
						int32 MaterialIndex = PolygonGroupID.GetValue();
						MaterialIndex = FMath::Clamp(MaterialIndex, 0, InMaterials.Num() - 1);
						MaterialSlotNamesAttribute.Set(PolygonGroupID, InMaterials[MaterialIndex].MaterialSlotName);
					}
				}

				if (!AddLODFromMeshDescription(MoveTemp(ClonedDescription), InSkeletalMesh))
				{
					// If we didn't get a model for LOD index 0, we don't have a mesh. Bail out.
					if (bFirstSourceModel)
					{
						return false;
					}

					// Otherwise, we have a model, so let's continue with what we have. Drop the LOD info added for the
					// LOD that failed so that it stays in sync with the LOD models.
					InSkeletalMesh->RemoveSourceModel(AddedLODInfoIndex);
					UE_LOGF(LogMetaHumanTechEditTools, Warning, "Failed to add LOD %d to skeletal mesh '%ls'; continuing with %d LOD(s)", AddedLODInfoIndex, *InSkeletalMesh->GetPathName(), InSkeletalMesh->GetLODNum());
					break;
				}
				bFirstSourceModel = false;
			}
		}


		// ignore bounds
		//InSkeletalMesh->SetImportedBounds(FBox3d{ BoundingBox });

		return true;
	}

	UE::AssetUtils::ECreateSkeletalMeshResult CreateSkeletalMeshAsset(
		UObject* InOuter,
		const UE::AssetUtils::FSkeletalMeshAssetOptions& Options,
		UE::AssetUtils::FSkeletalMeshResults& ResultsOut)
	{
		using namespace UE::AssetUtils;

		constexpr EObjectFlags UseFlags = RF_Transient;
		USkeletalMesh* NewSkeletalMesh = NewObject<USkeletalMesh>(InOuter, NAME_None, UseFlags);
		if (NewSkeletalMesh == nullptr)
		{
			return ECreateSkeletalMeshResult::UnknownError;
		}

		if (!Options.Skeleton)
		{
			return ECreateSkeletalMeshResult::InvalidSkeleton;
		}

		const int32 UseNumSourceModels = FMath::Max(1, Options.NumSourceModels);

		TArray<const FMeshDescription*> MeshDescriptions;
		TArray<FMeshDescription> ConstructedMeshDescriptions;
		ConstructedMeshDescriptions.Reserve(Options.SourceMeshes.DynamicMeshes.Num());
		if (!Options.SourceMeshes.MoveMeshDescriptions.IsEmpty())
		{
			if (Options.SourceMeshes.MoveMeshDescriptions.Num() == UseNumSourceModels)
			{
				MeshDescriptions.Append(Options.SourceMeshes.MoveMeshDescriptions);
			}
		}
		else if (!Options.SourceMeshes.MeshDescriptions.IsEmpty())
		{
			if (Options.SourceMeshes.MeshDescriptions.Num() == UseNumSourceModels)
			{
				MeshDescriptions.Append(Options.SourceMeshes.MeshDescriptions);
			}
		}
		else if (!Options.SourceMeshes.DynamicMeshes.IsEmpty())
		{
			if (Options.SourceMeshes.DynamicMeshes.Num() == UseNumSourceModels)
			{
				for (const FDynamicMesh3* DynamicMesh : Options.SourceMeshes.DynamicMeshes)
				{
					ConstructedMeshDescriptions.AddDefaulted();
					FConversionToMeshDescriptionOptions ConverterOptions;
					ConverterOptions.bConvertBackToNonManifold = Options.bConvertBackToNonManifold;
					FDynamicMeshToMeshDescription Converter(ConverterOptions);
					FSkeletalMeshAttributes Attributes(ConstructedMeshDescriptions.Last());
					Attributes.Register();
					Converter.Convert(DynamicMesh, ConstructedMeshDescriptions.Last(), !Options.bEnableRecomputeTangents);
					MeshDescriptions.Add(&ConstructedMeshDescriptions.Last());
				}
			}
		}

		TArray<FSkeletalMaterial> Materials;
		TConstArrayView<FSkeletalMaterial> MaterialView;
		if (!Options.SkeletalMaterials.IsEmpty())
		{
			MaterialView = Options.SkeletalMaterials;
		}
		else if (!Options.AssetMaterials.IsEmpty())
		{
			for (UMaterialInterface* MaterialInterface : Options.AssetMaterials)
			{
				Materials.Add(FSkeletalMaterial(MaterialInterface));
			}
			MaterialView = Materials;
		}

		// ensure there is at least one material
		if (MaterialView.IsEmpty())
		{
			Materials.Add(FSkeletalMaterial());
			MaterialView = Materials;
		}

		if (Options.bApplyNaniteSettings)
		{
			NewSkeletalMesh->NaniteSettings = Options.NaniteSettings;
		}

		if (!InitializeSkeletalMeshFromMeshDescriptions(
			NewSkeletalMesh, MeshDescriptions, MaterialView,
			Options.RefSkeleton ? *Options.RefSkeleton : Options.Skeleton->GetReferenceSkeleton(),
			Options.bEnableRecomputeNormals, Options.bEnableRecomputeTangents))
		{
			return ECreateSkeletalMeshResult::UnknownError;
		}
		
		// Update the skeletal mesh and the skeleton so that their ref skeletons are in sync.
		NewSkeletalMesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Options.Skeleton);
		Options.Skeleton->MergeAllBonesToBoneTree(NewSkeletalMesh);

		ResultsOut.SkeletalMesh = NewSkeletalMesh;
		return ECreateSkeletalMeshResult::Ok;
	}

	static bool CreateReferenceSkeletonFromMeshLods(const TArray<FDynamicMesh3>& MeshLods, FReferenceSkeleton& RefSkeleton, bool& bOrderChanged)
	{
		TArray<FName> BoneNames;
		TArray<int32> BoneParentIdx;
		TArray<FTransform> BonePose;

		if (!UE::Geometry::FMeshBones::CombineLodBonesToReferenceSkeleton(MeshLods, BoneNames, BoneParentIdx, BonePose, bOrderChanged))
		{
			return false;
		}

		FReferenceSkeletonModifier Modifier(RefSkeleton, nullptr);

		for (int32 BoneIdx = 0; BoneIdx < BoneNames.Num(); ++BoneIdx)
		{
			Modifier.Add(FMeshBoneInfo(BoneNames[BoneIdx], BoneNames[BoneIdx].ToString(), BoneParentIdx[BoneIdx]), BonePose[BoneIdx]);
		}

		return true;
	}

	/** 
	 * Creates an incomplete transient skeletal mesh that only includes the skeleton and the updated mesh descriptions.
	 * Render data is not created or submitted.
	 * 
	 * code is a stripped version of UGeometryScriptLibrary_CreateNewAssetFunctions::CreateNewSkeletalMeshAssetFromMeshLODs()
	 */
	USkeletalMesh* CreateNewIncompleteSkeletalIncludingMeshDescriptions(
		UObject* InOuter,
		TArray<UDynamicMesh*> FromDynamicMeshLODs,
		USkeleton* InSkeleton,
		FGeometryScriptCreateNewSkeletalMeshAssetOptions Options,
		EGeometryScriptOutcomePins& Outcome)
	{
		using namespace UE::AssetUtils;

		Outcome = EGeometryScriptOutcomePins::Failure;
		if (FromDynamicMeshLODs.IsEmpty())
		{
			return nullptr;
		}

		for (int32 LodIdx = 0; LodIdx < FromDynamicMeshLODs.Num(); ++LodIdx)
		{
			const UDynamicMesh* FromDynamicMesh = FromDynamicMeshLODs[LodIdx];
			if (FromDynamicMesh == nullptr)
			{
				return nullptr;
			}
			if (FromDynamicMesh->GetTriangleCount() == 0)
			{
				return nullptr;
			}
			if (FromDynamicMesh->GetMeshRef().HasAttributes() == false || FromDynamicMesh->GetMeshRef().Attributes()->GetSkinWeightsAttributes().Num() == 0)
			{
				return nullptr;
			}
			if (InSkeleton == nullptr)
			{
				return nullptr;
			}
		}

		// todo: other safety checks

		FSkeletalMeshAssetOptions AssetOptions;
		AssetOptions.Skeleton = InSkeleton;

		AssetOptions.NumSourceModels = FromDynamicMeshLODs.Num();

		if (!Options.Materials.IsEmpty())
		{
			TArray<FSkeletalMaterial> Materials;

			for (const TPair<FName, TObjectPtr<UMaterialInterface>>& Item : Options.Materials)
			{
				Materials.Add(FSkeletalMaterial{ Item.Value, Item.Key });
			}
			AssetOptions.SkeletalMaterials = MoveTemp(Materials);
			AssetOptions.NumMaterialSlots = AssetOptions.SkeletalMaterials.Num();
		}
		else
		{
			AssetOptions.NumMaterialSlots = 1;
		}

		AssetOptions.bEnableRecomputeNormals = Options.bEnableRecomputeNormals;
		AssetOptions.bEnableRecomputeTangents = Options.bEnableRecomputeTangents;
		AssetOptions.bApplyNaniteSettings = Options.bApplyNaniteSettings;
		AssetOptions.NaniteSettings = Options.NaniteSettings;
		// Preserving the original vertex order keeps the merged mesh description vertex IDs aligned with the merged
		// dynamic mesh vertex indices recorded in FMergedMeshMapping. Matches how the geometry script asset path maps it.
		AssetOptions.bConvertBackToNonManifold = Options.bUseOriginalVertexOrder;

		/**
		 * We are making a copy of each LOD mesh since UDynamicMesh can potentially be editable asynchronously in the future,
		 * so we should not hold onto the pointer outside the function.
		 */
		TArray<FDynamicMesh3> CopyFromDynamicMeshLODs;
		CopyFromDynamicMeshLODs.SetNum(FromDynamicMeshLODs.Num());

		for (int32 LodIdx = 0; LodIdx < FromDynamicMeshLODs.Num(); ++LodIdx)
		{
			const UDynamicMesh* LODMesh = FromDynamicMeshLODs[LodIdx];
			FDynamicMesh3* CopyLODMesh = &CopyFromDynamicMeshLODs[LodIdx];

			LODMesh->ProcessMesh([CopyLODMesh](const FDynamicMesh3& ReadMesh)
				{
					*CopyLODMesh = ReadMesh;
				});
		}

		// Check if all LODs have bone attributes.
		int32 LODWithoutBoneAttrib = -1;
		for (int32 Idx = 0; Idx < CopyFromDynamicMeshLODs.Num(); ++Idx)
		{
			if (!CopyFromDynamicMeshLODs[Idx].Attributes()->HasBones())
			{
				LODWithoutBoneAttrib = Idx;
				break;
			}
		}

		TUniquePtr<FReferenceSkeleton> RefSkeleton = nullptr;
		if (LODWithoutBoneAttrib >= 0) // If at least one LOD doesn't contain the bone attributes then add LOD meshes as is
		{
			for (const FDynamicMesh3& FromDynamicMesh : CopyFromDynamicMeshLODs)
			{
				AssetOptions.SourceMeshes.DynamicMeshes.Add(&FromDynamicMesh);
			}

			// Bone proportions cannot be applied because at least one LOD lacks bone attributes.
		}
		else // If bone attributes are available then attempt to reindex the weights and if requested create a ReferenceSkeleton
		{
			TArray<FName> ToSkeleton; // array of bone names in the final reference skeleton
			bool bNeedToReindex = true; // do we need to re-index the bone weights with respect to the reference skeleton
			if (Options.bUseMeshBoneProportions)
			{
				// If mesh LODs have bone attributes and the user requested to use mesh bone proportions then we create a 
				// new reference skeleton by finding the mesh with the largest number of bones and creating reference  
				// skeleton out of its bone attributes
				RefSkeleton = MakeUnique<FReferenceSkeleton>();
				if (CreateReferenceSkeletonFromMeshLods(CopyFromDynamicMeshLODs, *RefSkeleton, bNeedToReindex))
				{
					ToSkeleton = RefSkeleton->GetRawRefBoneNames();

					// Asset will now use the custom reference skeleton instead of the InSkeleton reference skeleton
					AssetOptions.RefSkeleton = RefSkeleton.Get();
				}
				else
				{
					// if we failed to get reference skeleton from Lods, fall back to the skeleton asset
					ToSkeleton = InSkeleton->GetReferenceSkeleton().GetRawRefBoneNames();
				}
			}
			else
			{
				ToSkeleton = InSkeleton->GetReferenceSkeleton().GetRawRefBoneNames();
			}

			for (int32 LodIdx = 0; LodIdx < CopyFromDynamicMeshLODs.Num(); ++LodIdx)
			{
				FDynamicMesh3& FromDynamicMesh = CopyFromDynamicMeshLODs[LodIdx];

				if (bNeedToReindex) // potentially need to re-index the weights
				{
					FDynamicMeshAttributeSet* AttribSet = FromDynamicMesh.Attributes();

					// Check if the skeleton we are trying to bind the mesh to is the same as the current mesh skeleton.
					if (!AttribSet->GetBoneNames())
					{
						return nullptr;
					}
					const TArray<FName>& FromSkeleton = AttribSet->GetBoneNames()->GetAttribValues();

					if (FromSkeleton != ToSkeleton)
					{
						for (const TPair<FName, TUniquePtr<FDynamicMeshVertexSkinWeightsAttribute>>& Entry : AttribSet->GetSkinWeightsAttributes())
						{
							FDynamicMeshVertexSkinWeightsAttribute* SkinWeightAttrib = Entry.Value.Get();

							// Reindex the bone indices
							if (SkinWeightAttrib->ReindexBoneIndicesToSkeleton(FromSkeleton, ToSkeleton) == false)
							{
								return nullptr;
							}
						}

						// Update the bones on the mesh to match the reference skeleton being used. We try to retain any existing bone color assignments
						// as much as we can.
						TMap<FName, FVector4f> BoneColors;
						if (AttribSet->GetBoneNames() && AttribSet->GetBoneColors())
						{
							for (int32 BoneIndex = 0; BoneIndex < AttribSet->GetNumBones(); BoneIndex++)
							{
								BoneColors.Add(AttribSet->GetBoneNames()->GetValue(BoneIndex), AttribSet->GetBoneColors()->GetValue(BoneIndex));
							}
						}
						const FReferenceSkeleton* ToRefSkeleton = AssetOptions.RefSkeleton ? AssetOptions.RefSkeleton : &InSkeleton->GetReferenceSkeleton();

						AttribSet->EnableBones(ToRefSkeleton->GetRawBoneNum());
						if (!AttribSet->GetBoneNames()
							|| !AttribSet->GetBoneParentIndices()
							|| !AttribSet->GetBonePoses())
						{
							return nullptr;
						}
						const TArray<FMeshBoneInfo>& BoneInfos = ToRefSkeleton->GetRawRefBoneInfo();
						const TArray<FTransform>& BonePoses = ToRefSkeleton->GetRawRefBonePose();

						for (int32 BoneIndex = 0; BoneIndex < ToRefSkeleton->GetRawBoneNum(); BoneIndex++)
						{
							AttribSet->GetBoneNames()->SetValue(BoneIndex, BoneInfos[BoneIndex].Name);
							AttribSet->GetBoneParentIndices()->SetValue(BoneIndex, BoneInfos[BoneIndex].ParentIndex);
							AttribSet->GetBonePoses()->SetValue(BoneIndex, BonePoses[BoneIndex]);

							if (const FVector4f* BoneColor = BoneColors.Find(BoneInfos[BoneIndex].Name))
							{
								if (AttribSet->GetBoneColors())
								{
									AttribSet->GetBoneColors()->SetValue(BoneIndex, *BoneColor);
								}
							}
						}
					}
				}

				AssetOptions.SourceMeshes.DynamicMeshes.Add(&FromDynamicMesh);
			}
		}


		FSkeletalMeshResults ResultData;
		const ECreateSkeletalMeshResult AssetResult = CreateSkeletalMeshAsset(InOuter, AssetOptions, ResultData);
		if (AssetResult != ECreateSkeletalMeshResult::Ok)
		{
			return nullptr;
		}

		Outcome = EGeometryScriptOutcomePins::Success;
		return ResultData.SkeletalMesh;
	}
	
	static USkeletalMesh* MergeHeadAndBody(
		TNotNull<USkeletalMesh*> InFaceMesh,
		TNotNull<USkeletalMesh*> InBodyMesh,
		UObject* InOuter,
		const FString& InAssetPathAndName,
		ELodUpdateOption InLodUpdateOption,
		UE::MetaHuman::FMergedMeshMapping* OutMeshMapping)
	{
		TArray<TPair<int32, int32>, TFixedAllocator<4>> BodyFaceLodPairing;
		switch (InLodUpdateOption)
		{
			case ELodUpdateOption::LOD0Only:
				BodyFaceLodPairing =
				{
					{ 0, 1 },
				};
				break;

			case ELodUpdateOption::LOD1AndHigher:
				BodyFaceLodPairing =
				{
					{ 1, 3 },
					{ 2, 5 },
					{ 3, 7 },
				};
				break;

			case ELodUpdateOption::All:
				BodyFaceLodPairing =
				{
					{ 0, 1 },
					{ 1, 3 },
					{ 2, 5 },
					{ 3, 7 },
				};
				break;

			case ELodUpdateOption::LOD0AndLOD1Only:
				// LOD0AndLOD1Only is not supported and not expected as input
				UE_LOGF(LogMetaHumanTechEditTools, Error, "MergeHeadAndBody does not support LOD0AndLOD1Only");
				return nullptr;
			
				default:
				checkNoEntry();
				return nullptr;
		}

		const int32 FaceLODCount = InFaceMesh->GetLODNum();
		const int32 BodyLODCount = InBodyMesh->GetLODNum();

		// Quick check if LOD pairing is applicable
		for (const TPair<int32, int32>& Pair : BodyFaceLodPairing)
		{
			if (Pair.Key >= BodyLODCount || Pair.Value >= FaceLODCount)
			{
				return nullptr;
			}
		}

		// Creates dynamic from a skeletal mesh
		auto SkelMeshToDynamic = [](TNotNull<USkeletalMesh*> SkelMesh, int32 LOD, TArray<FVertexID>* OutVertexMap) -> UDynamicMesh*
			{
				if (!SkelMesh->HasMeshDescription(LOD))
				{
					return nullptr;
				}

				UDynamicMesh* DynamicMesh = NewObject<UDynamicMesh>();

				FDynamicMesh3 NewMesh;
				FMeshDescriptionToDynamicMesh Converter;
				const bool bCopyTangents = true;
				Converter.Convert(SkelMesh->GetMeshDescription(LOD), NewMesh, bCopyTangents);

				DynamicMesh->SetMesh(MoveTemp(NewMesh));

				if (OutVertexMap)
				{
					*OutVertexMap = MoveTemp(Converter.VertIDMap);
				}

				return DynamicMesh;
			};

		// Use body skeleton as target skeleton
		USkeleton* TargetSkeleton = InBodyMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton();

		// List of merged dynamic meshes per LOD
		TArray<UDynamicMesh*> MergedLODs;

		TArray<TArray<FVertexID>> BodyDynamicToMeshDescVertexMap;
		TArray<TArray<FVertexID>> FaceDynamicToMeshDescVertexMap;
		if (OutMeshMapping)
		{
			const int32 NumOriginalBodyLODs = 4;
			const int32 NumOriginalFaceLODs = 8;
			if (!OutMeshMapping->InitFromBodyFaceLODPairing(BodyFaceLodPairing, NumOriginalBodyLODs, NumOriginalFaceLODs))
			{
				return nullptr;
			}

			BodyDynamicToMeshDescVertexMap.Empty(BodyFaceLodPairing.Num());
			BodyDynamicToMeshDescVertexMap.AddDefaulted(BodyFaceLodPairing.Num());

			FaceDynamicToMeshDescVertexMap.Empty(BodyFaceLodPairing.Num());
			FaceDynamicToMeshDescVertexMap.AddDefaulted(BodyFaceLodPairing.Num());
		}

		// Create merged dynamic mesh for each face - body LOD pair
		for (int32 LODPairIndex = 0; LODPairIndex < BodyFaceLodPairing.Num(); LODPairIndex++)
		{
			const TPair<int32, int32>& Pair = BodyFaceLodPairing[LODPairIndex];

			// Body mesh for this LOD
			UDynamicMesh* BodyMeshLOD = SkelMeshToDynamic(InBodyMesh, Pair.Key, OutMeshMapping ? &BodyDynamicToMeshDescVertexMap[LODPairIndex] : nullptr);

			if (!BodyMeshLOD)
			{
				return nullptr;
			}

			// Face mesh for this LOD
			UDynamicMesh* FaceMeshLOD = SkelMeshToDynamic(InFaceMesh, Pair.Value, OutMeshMapping ? &FaceDynamicToMeshDescVertexMap[LODPairIndex] : nullptr);

			if (!FaceMeshLOD)
			{
				return nullptr;
			}

			// Find face to body mapping
			TArray<FGeometryScriptBoneInfo> FaceBonesInfo;
			UGeometryScriptLibrary_MeshBoneWeightFunctions::GetAllBonesInfo(FaceMeshLOD, FaceBonesInfo);

			TArray<FGeometryScriptBoneInfo> BodyBonesInfo;
			UGeometryScriptLibrary_MeshBoneWeightFunctions::GetAllBonesInfo(BodyMeshLOD, BodyBonesInfo);

			TArray<int32> FaceBonesToBodyBonesMap;
			FaceBonesToBodyBonesMap.AddUninitialized(FaceBonesInfo.Num());
			for (int32 FaceBoneIndex = 0; FaceBoneIndex < FaceBonesInfo.Num(); ++FaceBoneIndex)
			{
				const FName FaceBoneName = FaceBonesInfo[FaceBoneIndex].Name;
				const FGeometryScriptBoneInfo* BodyBoneInfo = BodyBonesInfo.FindByPredicate([FaceBoneName](const FGeometryScriptBoneInfo& BoneInfo)
					{
						return BoneInfo.Name == FaceBoneName;
					});
				if (BodyBoneInfo)
				{
					FaceBonesToBodyBonesMap[FaceBoneIndex] = BodyBoneInfo->Index;
				}
				else
				{
					FaceBonesToBodyBonesMap[FaceBoneIndex] = -1;
					if (FaceBonesInfo[FaceBoneIndex].ParentIndex < 0)
					{
						// root joint of face needs to map to the body
						return nullptr;
					}
				}
			}

			for (int32 FaceBoneIndex = 0; FaceBoneIndex < FaceBonesInfo.Num(); ++FaceBoneIndex)
			{
				int32 MappedFaceBoneIndex = FaceBoneIndex;
				int32 NumHops = 0;
				while (FaceBonesToBodyBonesMap[MappedFaceBoneIndex] < 0)
				{
					MappedFaceBoneIndex = FaceBonesInfo[MappedFaceBoneIndex].ParentIndex;
					if (!FaceBonesInfo.IsValidIndex(MappedFaceBoneIndex) || ++NumHops >= FaceBonesInfo.Num())
					{
						UE_LOGF(LogMetaHumanTechEditTools, Error, "Face bone hierarchy is invalid or cyclic while resolving parent chain for face bone %d.", FaceBoneIndex);
						return nullptr;
					}
				}
				FaceBonesToBodyBonesMap[FaceBoneIndex] = FaceBonesToBodyBonesMap[MappedFaceBoneIndex];
			}

			// set face skinning
			for (int32 VertexID = 0; VertexID < FaceMeshLOD->GetMeshRef().MaxVertexID(); ++VertexID)
			{
				TArray<FGeometryScriptBoneWeight> FaceBoneWeights;
				bool bHasValidBoneWeights;
				UGeometryScriptLibrary_MeshBoneWeightFunctions::GetVertexBoneWeights(FaceMeshLOD, VertexID, FaceBoneWeights, bHasValidBoneWeights);
				if (bHasValidBoneWeights)
				{
					TArray<FGeometryScriptBoneWeight> NewFaceBoneWeights;
					for (int32 Idx = 0; Idx < FaceBoneWeights.Num(); ++Idx)
					{
						const FGeometryScriptBoneWeight& FaceBoneWeight = FaceBoneWeights[Idx];
						if (!FaceBonesToBodyBonesMap.IsValidIndex(FaceBoneWeight.BoneIndex))
						{
							continue;
						}
						int32 BoneIndex = FaceBonesToBodyBonesMap[FaceBoneWeight.BoneIndex];
						bool Found = false;
						for (int32 NewIdx = 0; NewIdx < NewFaceBoneWeights.Num(); ++NewIdx)
						{
							if (NewFaceBoneWeights[NewIdx].BoneIndex == BoneIndex)
							{
								NewFaceBoneWeights[NewIdx].Weight += FaceBoneWeight.Weight;
								Found = true;
							}
						}
						if (!Found)
						{
							NewFaceBoneWeights.Add(FGeometryScriptBoneWeight(BoneIndex, FaceBoneWeight.Weight));
						}
					}
					if (NewFaceBoneWeights.Num() > 0)
					{
						bool bIsValidVertexID = false;
						UGeometryScriptLibrary_MeshBoneWeightFunctions::SetVertexBoneWeights(FaceMeshLOD, VertexID, NewFaceBoneWeights, bIsValidVertexID);
						if (!bIsValidVertexID)
						{
							UE_LOGF(LogMetaHumanTechEditTools, Warning, "Failed to set face bone weights for vertex %d in LOD pair %d", VertexID, LODPairIndex);
							continue;
						}
					}
				}
			}

			// Remove joints from the face mesh
			FaceMeshLOD = UGeometryScriptLibrary_MeshBoneWeightFunctions::DiscardBonesFromMesh(FaceMeshLOD);
			if (!FaceMeshLOD)
			{
				UE_LOGF(LogMetaHumanTechEditTools, Error, "Failed to discard bones from the face mesh for LOD pair %d", LODPairIndex);
				return nullptr;
			}

			// Append the face onto the body mesh. Overlapping verts will not be combined.
			UE::Geometry::FMeshIndexMappings FaceMeshToMergedMeshMappings;
			BodyMeshLOD->EditMesh([&FaceMeshLOD, &FaceMeshToMergedMeshMappings](FDynamicMesh3& BodyMeshLOD)
			{
				FaceMeshLOD->ProcessMesh([&BodyMeshLOD, &FaceMeshToMergedMeshMappings](const FDynamicMesh3& FaceMeshLOD)
				{
					FGeometryScriptAppendMeshOptions AppendOptions;
					AppendOptions.UpdateAttributesForCombineMode(BodyMeshLOD, FaceMeshLOD);

					UE::Geometry::FDynamicMeshEditor Editor(&BodyMeshLOD);
					Editor.AppendMesh(&FaceMeshLOD, FaceMeshToMergedMeshMappings);
				});
			});

			// Generate mappings from the original face and body mesh verts to the merged mesh verts
			if (OutMeshMapping)
			{
				// Body
				{
					const int32 NumBodyMeshDescVerts = InBodyMesh->GetMeshDescription(Pair.Key)->Vertices().Num();
					TArray<FVertexID>& OriginalMeshToMergedMesh = OutMeshMapping->BodyVertexMap.OriginalLODVertexMap[Pair.Key].OriginalMeshToMergedMesh;
					OriginalMeshToMergedMesh.Empty(NumBodyMeshDescVerts);
					OriginalMeshToMergedMesh.Init(FVertexID(INDEX_NONE), NumBodyMeshDescVerts);

					for (int32 DynamicVertIndex = 0; DynamicVertIndex < BodyDynamicToMeshDescVertexMap[LODPairIndex].Num(); DynamicVertIndex++)
					{
						const FVertexID MeshDescVertexID = BodyDynamicToMeshDescVertexMap[LODPairIndex][DynamicVertIndex];
						if (MeshDescVertexID.GetValue() < 0 || MeshDescVertexID.GetValue() >= NumBodyMeshDescVerts)
						{
							continue;
						}
						OriginalMeshToMergedMesh[MeshDescVertexID.GetValue()] = DynamicVertIndex;
					}
				}

				// Face
				{
					const int32 NumFaceMeshDescVerts = InFaceMesh->GetMeshDescription(Pair.Value)->Vertices().Num();
					TArray<FVertexID>& OriginalMeshToMergedMesh = OutMeshMapping->FaceVertexMap.OriginalLODVertexMap[Pair.Value].OriginalMeshToMergedMesh;
					OriginalMeshToMergedMesh.Empty(NumFaceMeshDescVerts);
					OriginalMeshToMergedMesh.Init(FVertexID(INDEX_NONE), NumFaceMeshDescVerts);

					for (const TPair<int32, int32>& MergedMeshToFaceMeshPair : FaceMeshToMergedMeshMappings.GetVertexMap().GetReverseMap())
					{
						const int32 FaceDynamicVertIndex = MergedMeshToFaceMeshPair.Value;
						if (!FaceDynamicToMeshDescVertexMap[LODPairIndex].IsValidIndex(FaceDynamicVertIndex))
						{
							continue;
						}
						const FVertexID MeshDescVertexID = FaceDynamicToMeshDescVertexMap[LODPairIndex][FaceDynamicVertIndex];
						if (MeshDescVertexID.GetValue() < 0 || MeshDescVertexID.GetValue() >= NumFaceMeshDescVerts)
						{
							continue;
						}
						OriginalMeshToMergedMesh[MeshDescVertexID.GetValue()] = MergedMeshToFaceMeshPair.Key;
					}
				}
			}

			MergedLODs.Add(BodyMeshLOD);
		}

		// Resulting skel mesh
		USkeletalMesh* MergedSkelMesh = nullptr;

		FString AssetPathAndName = InAssetPathAndName;

		// Generate unique path for the skeletal mesh, if not already provided
		if (!InOuter && AssetPathAndName.IsEmpty())
		{
			EGeometryScriptOutcomePins Result;
			FGeometryScriptUniqueAssetNameOptions Options;
			FString UniqueAssetName;

			UGeometryScriptLibrary_CreateNewAssetFunctions::CreateUniqueNewAssetPathName(
				FPackageName::GetLongPackagePath(InBodyMesh->GetPathName()),
				TEXT("CombinedSkelMesh"),
				AssetPathAndName,
				UniqueAssetName,
				Options,
				Result);

			if (Result != EGeometryScriptOutcomePins::Success)
			{
				return nullptr;
			}
		}

		// Create skel mesh asset
		{
			FGeometryScriptCreateNewSkeletalMeshAssetOptions Options;
			Options.bUseOriginalVertexOrder = true;
			Options.bUseMeshBoneProportions = true;

			EGeometryScriptOutcomePins Result;

			if (AssetPathAndName.IsEmpty())
			{
				MergedSkelMesh = CreateNewIncompleteSkeletalIncludingMeshDescriptions(
					InOuter,
					MergedLODs,
					TargetSkeleton,
					Options,
					Result);
			}
			else
			{
				MergedSkelMesh = UGeometryScriptLibrary_CreateNewAssetFunctions::CreateNewSkeletalMeshAssetFromMeshLODs(
					MergedLODs,
					TargetSkeleton,
					AssetPathAndName,
					Options,
					Result);
			}

			if (Result != EGeometryScriptOutcomePins::Success || MergedSkelMesh == nullptr)
			{
				return nullptr;
			}
		}

		// TODO: We need any material on the skel mesh to avoid raising exceptions, so this will suffice for now.
		MergedSkelMesh->SetMaterials(InBodyMesh->GetMaterials());

		return MergedSkelMesh;
	}
}

USkeletalMesh* FMetaHumanCharacterMeshMerge::MergeHeadAndBody_CreateAsset(
	TNotNull<USkeletalMesh*> InFaceMesh,
	TNotNull<USkeletalMesh*> InBodyMesh,
	const FString& InAssetPathAndName,
	ELodUpdateOption InLodUpdateOption,
	UE::MetaHuman::FMergedMeshMapping* OutMeshMapping)
{
	return UE::MetaHuman::MeshMerge::MergeHeadAndBody(
		InFaceMesh,
		InBodyMesh,
		nullptr,
		InAssetPathAndName,
		InLodUpdateOption,
		OutMeshMapping);
}

USkeletalMesh* FMetaHumanCharacterMeshMerge::MergeHeadAndBody_CreateTransient(
	TNotNull<USkeletalMesh*> InFaceMesh,
	TNotNull<USkeletalMesh*> InBodyMesh,
	TNotNull<UObject*> InOuter,
	ELodUpdateOption InLodUpdateOption,
	UE::MetaHuman::FMergedMeshMapping* OutMeshMapping)
{
	return UE::MetaHuman::MeshMerge::MergeHeadAndBody(
		InFaceMesh,
		InBodyMesh,
		InOuter,
		TEXT(""),
		InLodUpdateOption,
		OutMeshMapping);
}

#undef LOCTEXT_NAMESPACE