// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_EDITOR

#include "Exporter/PVMeshExporter.h"

#include "DynamicWindImportData.h"
#include "DynamicWindSkeletalData.h"
#include "EngineAnalytics.h"
#include "MaterialDomain.h"
#include "ProceduralVegetation.h"
#include "ProceduralVegetationModule.h"
#include "PVWindSettings.h"
#include "RenderingThread.h"
#include "RenderUtils.h"
#include "SkeletalMeshAttributes.h"
#include "SkeletalMeshEngineData.h"
#include "StaticMeshEditorData.h"

#include "Animation/Skeleton.h"

#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/IAssetRegistry.h"

#include "DataTypes/PVLODData.h"

#include "DynamicMesh/DynamicMesh3.h"
#include "DynamicMesh/DynamicMeshAttributeSet.h"

#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAssetCommon.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshSourceData.h"

#include "Exporter/PVAssetHelpers.h"
#include "Exporter/PVExportEntry.h"
#include "Exporter/PVExportHelper.h"
#include "Exporter/PVNaniteAssemblyBuilder.h"

#include "Facades/PVAttributesNames.h"
#include "Facades/PVBoneFacade.h"

#include "GeometryCollection/ManagedArrayCollection.h"

#include "Helpers/PVAnalyticsHelper.h"
#include "Helpers/PVMeshBuffer.h"

#include "Implementations/PVBoneBuilder.h"

#include "Params/PVExportParams.h"

#include "PhysicsEngine/PhysicsAsset.h"

#include "ProfilingDebugging/CpuProfilerTrace.h"

#include "UObject/Package.h"

#define LOCTEXT_NAMESPACE "PVExportHelper"

namespace PV::Export
{
	namespace Internal
	{
		static void ZeroReductionSettings(FSkeletalMeshLODInfo& InOutLODInfo)
		{
			InOutLODInfo.ReductionSettings.NumOfTrianglesPercentage = 1.0f;
			InOutLODInfo.ReductionSettings.MaxNumOfTriangles = TNumericLimits<uint32>::Max();
			InOutLODInfo.ReductionSettings.MaxNumOfTrianglesPercentage = TNumericLimits<uint32>::Max();
			InOutLODInfo.ReductionSettings.NumOfVertPercentage = 1.0f;
			InOutLODInfo.ReductionSettings.MaxNumOfVerts = TNumericLimits<uint32>::Max();
			InOutLODInfo.ReductionSettings.MaxNumOfVertsPercentage = TNumericLimits<uint32>::Max();
			InOutLODInfo.ReductionSettings.MaxDeviationPercentage = 0.0f;
		}

		static float ResolveLODScreenSize(const int32 InLODIndex, const float InPreviousScreenSize)
		{
			if (InLODIndex == 0)
			{
				return 1.0f;
			}

			const float AutoScreenSize = FMath::Pow(0.75f, static_cast<float>(InLODIndex));
			return FMath::Clamp(AutoScreenSize, 0.0f, FMath::Max(InPreviousScreenSize - 0.01f, 0.0f));
		}

		static bool AppendFoliageMeshes(
			const TArray<FSoftObjectPath>& InFoliagePaths,
			const TArray<TArray<FTransform>>& InInstanceTransforms,
			const TArray<TArray<int32>>* const InInstanceParentBones,
			const int32 InNumInstances,
			FPVMeshBuffer& InOutBuffer
		)
		{
			TArray<FTransform> FoliageTransforms;
			FoliageTransforms.Reserve(InNumInstances);
			TArray<TSharedPtr<FMeshDescription>> FoliageMeshes;
			FoliageMeshes.Reserve(InNumInstances);
			TArray<TArray<FSoftObjectPath>> FoliageMaterials;
			FoliageMaterials.Reserve(InNumInstances);
			TArray<int32> FoliageParentBones;
			if (InInstanceParentBones)
			{
				FoliageParentBones.Reserve(InNumInstances);
			}

			for (int32 Index = 0; Index < InFoliagePaths.Num(); ++Index)
			{
				const TObjectPtr<UObject> MeshObject = InFoliagePaths[Index].TryLoad(nullptr, static_cast<ELoadFlags>(LOAD_NoWarn | LOAD_Quiet));
				TArray<FSoftObjectPath> CurrentFoliageMaterials;
				const TSharedPtr<FMeshDescription> FoliageMeshDescription =
					Internal::GetMeshDescriptionFromMesh(MeshObject, CurrentFoliageMaterials);
				if (!FoliageMeshDescription)
				{
					continue;
				}

				if (InInstanceParentBones
					&& (!InInstanceParentBones->IsValidIndex(Index)
						|| (*InInstanceParentBones)[Index].Num() != InInstanceTransforms[Index].Num()))
				{
					ensureMsgf(false, TEXT("Foliage instance transforms and parent bones are out of sync for foliage %d, aborting export."), Index);
					return false;
				}

				for (int32 FoliageInstanceIndex = 0; FoliageInstanceIndex < InInstanceTransforms[Index].Num(); ++FoliageInstanceIndex)
				{
					FoliageTransforms.Add(InInstanceTransforms[Index][FoliageInstanceIndex]);
					FoliageMeshes.Add(FoliageMeshDescription);
					FoliageMaterials.Add(CurrentFoliageMaterials);
					if (InInstanceParentBones)
					{
						FoliageParentBones.Add((*InInstanceParentBones)[Index][FoliageInstanceIndex]);
					}
				}
			}

			if (FoliageMeshes.IsEmpty())
			{
				return true;
			}

			FAppendFromMeshOptions Options;
			Options.bCopyBones = false;
			Options.bCreateDefaultBoneHierarchy = false;
			if (InInstanceParentBones)
			{
				Options.BoneParentCopyBehavior = EBoneParentCopyBehavior::UseBoneParents;
				Options.BoneParents = MoveTemp(FoliageParentBones);
			}
			Options.InstanceTransforms = MoveTemp(FoliageTransforms);
			Options.InstanceMaterials = MoveTemp(FoliageMaterials);
			InOutBuffer.AppendFromMeshDescriptions(FoliageMeshes, Options);

			return true;
		}

		static FAppendFromMeshOptions MakeLODAppendOptions(const FPVExportSource& InSource, const FPVExportLODSource& InLODSource, FPVMeshBuffer& InOutBuffer)
		{
			for (const FSoftObjectPath& MaterialSlot : InSource.MaterialSlots)
			{
				InOutBuffer.AddUniqueMaterial(MaterialSlot);
			}

			FAppendFromMeshOptions Options;
			Options.bCopyBones = false;
			Options.bCreateDefaultBoneHierarchy = false;
			Options.BoneParentCopyBehavior = EBoneParentCopyBehavior::CreateRootBones;
			Options.SetMaterials(InLODSource.MaterialPaths);
			return Options;
		}

		static int32 FindNonDenseBoneIndex(const TConstArrayView<Facades::FBoneNode> InBones)
		{
			for (int32 BoneIndex = 0; BoneIndex < InBones.Num(); ++BoneIndex)
			{
				if (InBones[BoneIndex].BoneIndex != BoneIndex)
				{
					return BoneIndex;
				}
			}

			return INDEX_NONE;
		}

		static bool NeedsBoneFallback(const FPVExportSource& InSource)
		{
			const TArray<Facades::FBoneNode> BoneNodes = Facades::FBoneFacade(*InSource.OriginalSkeleton).GetBoneDataFromCollection();
			if (BoneNodes.IsEmpty())
			{
				return true;
			}

			const int32 NonDensePosition = FindNonDenseBoneIndex(BoneNodes);
			if (NonDensePosition != INDEX_NONE)
			{
				UE_LOGF(LogProceduralVegetation, Warning,
					"Bone at position %i of the incoming skeleton reports index %i, so its skin weights cannot be trusted. "
					"Rebuilding the whole bone set; add a Bone Builder node upstream to control it.",
					NonDensePosition, BoneNodes[NonDensePosition].BoneIndex);
				return true;
			}

			for (const FPVExportLODSource& LODSource : InSource.LODs)
			{
				const UE::Geometry::FDynamicMesh3& Mesh = *LODSource.LODData->Mesh;
				if (!Mesh.HasAttributes()
					|| Mesh.Attributes()->GetSkinWeightsAttribute(FSkeletalMeshAttributes::DefaultSkinWeightProfileName) == nullptr)
				{
					return true;
				}
			}

			return false;
		}

		static bool BuildFallbackBonesAndSkinning(
			const FPVExportSource& InSource,
			FManagedArrayCollection& OutSkeleton,
			TArray<FPVLODData>& OutLODs,
			FPVExportSource& OutSource
		)
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(PV::Export::BuildFallbackBonesAndSkinning);

			UE_LOGF(LogProceduralVegetation, Log,
				"The mesh data reaching export carries no usable bone set or no skin weights; building them with default "
				"settings. Add a Bone Builder node upstream to control bone reduction per tier.");

			const FPVLODData& SourceLOD = *InSource.LODs[0].LODData;

			OutSkeleton = *InSource.OriginalSkeleton;
			if (!OutSkeleton.HasGroup(PV::GroupNames::PointGroup) || OutSkeleton.NumElements(PV::GroupNames::PointGroup) == 0)
			{
				if (!FPVBoneBuilder::RecreateOriginalSkeleton(SourceLOD.GetSkeletonCollection(), OutSkeleton))
				{
					UE_LOGF(LogProceduralVegetation, Error, "Failed to export skeletal mesh: no skeleton could be recreated from the source LOD.");
					return false;
				}
			}

			if (!FPVBoneBuilder::CreateBones(OutSkeleton, FPVBoneBuilderParams()))
			{
				UE_LOGF(LogProceduralVegetation, Error, "Failed to export skeletal mesh: no bones could be created from the growth data.");
				return false;
			}

			OutLODs.Reserve(InSource.NumLODs());
			for (const FPVExportLODSource& LODSource : InSource.LODs)
			{
				FPVLODData& LOD = OutLODs.Add_GetRef(*LODSource.LODData);
				LOD.UnshareMesh();
			}

			if (!FPVBoneBuilder::SkinLODs(OutSkeleton, OutLODs))
			{
				UE_LOGF(LogProceduralVegetation, Warning, "Not every LOD could be skinned; the ones that failed will render unskinned.");
			}

			OutSource.OriginalSkeleton = &OutSkeleton;
			OutSource.MaterialSlots = InSource.MaterialSlots;
			OutSource.LODs.Reserve(OutLODs.Num());
			for (int32 LODIndex = 0; LODIndex < OutLODs.Num(); ++LODIndex)
			{
				FPVExportLODSource& LODSource = OutSource.LODs.AddDefaulted_GetRef();
				LODSource.LODData = &OutLODs[LODIndex];
				LODSource.MaterialPaths = InSource.LODs[LODIndex].MaterialPaths;
			}

			return true;
		}
	}

	bool FPVExportSource::IsValid() const
	{
		if (OriginalSkeleton == nullptr || LODs.IsEmpty())
		{
			return false;
		}

		for (const FPVExportLODSource& LODSource : LODs)
		{
			if (LODSource.LODData == nullptr || !LODSource.LODData->IsValid())
			{
				return false;
			}
		}

		return true;
	}

	int32 FPVExportSource::NumLODs() const
	{
		return LODs.Num();
	}

	bool BuildExportSource(
		const FManagedArrayCollection& InOriginalSkeleton,
		const TConstArrayView<FPVLODData> InLODs,
		const bool bInMergesFoliageGeometry,
		FPVExportSource& OutSource
	)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(PV::Export::BuildExportSource);

		FPVExportSource Source;
		Source.OriginalSkeleton = &InOriginalSkeleton;
		Source.LODs.Reserve(InLODs.Num());

		for (int32 LODIndex = 0; LODIndex < InLODs.Num(); ++LODIndex)
		{
			const FPVLODData& LOD = InLODs[LODIndex];
			if (!LOD.IsValid())
			{
				UE_LOGF(LogProceduralVegetation, Error, "Cannot export LOD %i: it carries no mesh or no skeleton.", LODIndex);
				return false;
			}

			FPVExportLODSource& LODSource = Source.LODs.AddDefaulted_GetRef();
			LODSource.LODData = &LOD;
			LODSource.MaterialPaths = Internal::ResolveMaterialSlots(LOD.MaterialPaths, Internal::GetMaxMaterialID(*LOD.Mesh));

			for (const FSoftObjectPath& MaterialPath : LODSource.MaterialPaths)
			{
				Source.MaterialSlots.AddUnique(MaterialPath);
			}
		}

		if (bInMergesFoliageGeometry)
		{
			for (const FPVExportLODSource& LODSource : Source.LODs)
			{
				Internal::AppendFoliagePaletteMaterials(LODSource.LODData->GetSkeletonCollection(), Source.MaterialSlots);
			}
		}

		if (!Source.IsValid())
		{
			return false;
		}

		OutSource = MoveTemp(Source);
		return true;
	}

	bool ExportToStaticMesh(
		const TObjectPtr<UStaticMesh> ExportMesh,
		const FPVExportSource& Source,
		const FPVExportOptions& ExportOptions,
		TArray<UPackage*>& OutModifiedPackages,
		TArray<FText>& OutWarnings,
		FPVLODProgressReporter& ExportProgress
	)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(PV::Export::ExportToStaticMesh);

		if (ExportMesh->AreRenderingResourcesInitialized())
		{
			FlushRenderingCommands();
		}

		const int32 NumLODs = Source.NumLODs();
		ExportMesh->GetPartial<FStaticMeshEditorData>().SetNumSourceModels(NumLODs);
		ExportProgress.SetNumLODs(NumLODs);

		TArray<FSoftObjectPath> AssemblyFoliagePaths;
		TArray<TArray<FTransform>> AssemblyFoliageTransforms;

		for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
		{
			ExportProgress.BeginLOD(LODIndex);

			const FPVExportLODSource& LODSource = Source.LODs[LODIndex];
			const FPVLODData& LOD = *LODSource.LODData;

			FPVMeshBuffer VegetationMesh;
			VegetationMesh.DisableBones();

			const bool bGatherFoliage = ExportOptions.bShouldExportFoliage
				&& (LODIndex == 0 || !ExportOptions.Nanite.bBuildAssemblies);

			TArray<FSoftObjectPath> FoliagePaths;
			TArray<TArray<FTransform>> FoliageInstanceTransforms;
			bool bHasFoliage = false;
			if (bGatherFoliage)
			{
				bHasFoliage = Internal::GetFoliageInstances(
					LOD.GetSkeletonCollection(),
					*Source.OriginalSkeleton,
					FoliagePaths,
					FoliageInstanceTransforms
				);
				bHasFoliage &= !FoliagePaths.IsEmpty() && !FoliageInstanceTransforms.IsEmpty();
			}

			if (LODIndex == 0 && bHasFoliage && ExportOptions.Nanite.bBuildAssemblies)
			{
				AssemblyFoliagePaths = MoveTemp(FoliagePaths);
				AssemblyFoliageTransforms = MoveTemp(FoliageInstanceTransforms);
			}

			ExportProgress.UpdateStage(EExportMeshStage::InitializingExportMesh);
			{
				TRACE_CPUPROFILER_EVENT_SCOPE(PV::Export::EExportMeshStage::InitializingExportMesh);

				const FAppendFromMeshOptions Options = Internal::MakeLODAppendOptions(Source, LODSource, VegetationMesh);

				if (!ExportProgress.UpdateStageProgress(0.2f))
				{
					return false;
				}

				VegetationMesh.AppendFromDynamicMesh(*LOD.Mesh, Options);

				if (!ExportProgress.UpdateStageProgress(1.f))
				{
					return false;
				}
			}

			if (LODIndex == 0 && ExportOptions.bEnableCollision)
			{
				ExportProgress.UpdateStage(EExportMeshStage::AddingCollision);
				{
					TRACE_CPUPROFILER_EVENT_SCOPE(PV::Export::EExportMeshStage::AddingCollision);

					// TODO: Can be optimized
					Internal::AddCollisionToStaticMesh(*LOD.Mesh, ExportMesh);
					if (!ExportProgress.UpdateStageProgress(1.f))
					{
						return false;
					}
				}
			}

			ExportProgress.UpdateStage(EExportMeshStage::CombiningMeshes);
			{
				if (!ExportOptions.Nanite.bBuildAssemblies && ExportOptions.bShouldExportFoliage && bHasFoliage)
				{
					TRACE_CPUPROFILER_EVENT_SCOPE(PV::Export::EExportMeshStage::CombiningMeshes);

					if (!Internal::AppendFoliageMeshes(
						FoliagePaths,
						FoliageInstanceTransforms,
						nullptr,
						LOD.NumFoliageInstances(),
						VegetationMesh
					))
					{
						return false;
					}

					if (!ExportProgress.UpdateStageProgress(1.f))
					{
						return false;
					}
				}
			}

			ExportProgress.UpdateStage(EExportMeshStage::CopyingMeshDataToOutputMesh);
			{
				TRACE_CPUPROFILER_EVENT_SCOPE(PV::Export::EExportMeshStage::CopyingMeshDataToOutputMesh);

				VegetationMesh.CopyToStaticMesh(ExportMesh, LODIndex, ExportOptions.bTransactional);
				if (!ExportProgress.UpdateStageProgress(1.f))
				{
					return false;
				}
			}
		}

		ExportProgress.UpdateStage(EExportMeshStage::BuildingNaniteAssemblies);
		{
			if (ExportOptions.Nanite.bBuildAssemblies && ExportOptions.bShouldExportFoliage)
			{
				if (NaniteAssembliesSupported())
				{
					TRACE_CPUPROFILER_EVENT_SCOPE(PV::Export::EExportMeshStage::BuildingNaniteAssemblies);

					if (!AssemblyFoliagePaths.IsEmpty())
					{
						FPVNaniteAssemblyBuilderOptions Options;
						Options.PartInstances = MoveTemp(AssemblyFoliageTransforms);

						FPVNaniteAssemblyBuilder AssemblyBuilder(ExportMesh, AssemblyFoliagePaths, Options);
						if (!AssemblyBuilder.Build())
						{
							return false;
						}
						OutModifiedPackages.Append(AssemblyBuilder.GetCreatedPackages());
					}

					if (!ExportProgress.UpdateStageProgress(1.f))
					{
						return false;
					}
				}
				else
				{
					UE_LOGF(LogProceduralVegetation, Warning,
						"Failed to build Nanite Assemblies, because neither Nanite Foliage nor Nanite Assemblies are enabled for the project.");
				}
			}
		}

		ExportProgress.UpdateStage(EExportMeshStage::BuildingMesh);
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(PV::Export::EExportMeshStage::BuildingMesh);

			ExportMesh->bDoFastBuild = ExportOptions.bFastBuild;
			if (ExportOptions.bFastBuild)
			{
				ExportMesh->bGenerateMeshDistanceField = false;
				ExportMesh->bSupportRayTracing = false;
				ExportMesh->NeverStream = true;
			}

			for (int32 ModelIndex = 0; ModelIndex < ExportMesh->GetPartial<FStaticMeshEditorData>().GetNumSourceModels(); ++ModelIndex)
			{
				FStaticMeshSourceModel& SourceModel = ExportMesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(ModelIndex);
				SourceModel.BuildSettings.bRecomputeNormals = false;
				SourceModel.BuildSettings.bRecomputeTangents = false;
				SourceModel.ReductionSettings = FMeshReductionSettings();
			}

			FMeshNaniteSettings& NaniteSettings = ExportMesh->GetNaniteSettings();
			NaniteSettings.bEnabled = !ExportOptions.bFastBuild && ExportOptions.Nanite.bEnable;
			NaniteSettings.ShapePreservation = ExportOptions.Nanite.ShapePreservation;
			ExportMesh->Build(true);

			if (!ExportProgress.UpdateStageProgress(1.f))
			{
				return false;
			}
		}

		ExportProgress.UpdateStage(EExportMeshStage::Complete, 1.f);
		return true;
	}

	bool ExportToSkeletalMesh(
		const TObjectPtr<USkeletalMesh> ExportMesh,
		const FPVExportSource& Source,
		const FPVExportOptions& ExportOptions,
		TArray<UPackage*>& OutModifiedPackages,
		TArray<FText>& OutWarnings,
		FPVLODProgressReporter& ExportProgress
	)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(PV::Export::ExportToSkeletalMesh);

		if (ExportMesh->GetResourceForRendering() != nullptr)
		{
			FlushRenderingCommands();
		}

		FManagedArrayCollection FallbackSkeleton;
		TArray<FPVLODData> FallbackLODs;
		FPVExportSource FallbackSource;

		const bool bNeedsFallback = Internal::NeedsBoneFallback(Source);
		if (bNeedsFallback && !Internal::BuildFallbackBonesAndSkinning(Source, FallbackSkeleton, FallbackLODs, FallbackSource))
		{
			return false;
		}
		const FPVExportSource& ExportSource = bNeedsFallback ? FallbackSource : Source;

		const TArray<Facades::FBoneNode> BoneNodes = Facades::FBoneFacade(*ExportSource.OriginalSkeleton).GetBoneDataFromCollection();
		if (BoneNodes.IsEmpty())
		{
			UE_LOGF(LogProceduralVegetation, Error, "Failed to export skeletal mesh: no bones could be created from the growth data.");
			return false;
		}

		if (const int32 NonDensePosition = Internal::FindNonDenseBoneIndex(BoneNodes); NonDensePosition != INDEX_NONE)
		{
			UE_LOGF(LogProceduralVegetation, Error,
				"Failed to export skeletal mesh: bone at position %i reports index %i, so the plant bones are not the dense "
				"prefix skin weights and foliage bones address.",
				NonDensePosition, BoneNodes[NonDensePosition].BoneIndex);
			return false;
		}

		const int32 NumPlantBones = BoneNodes.Num();
		const int32 NumLODs = ExportSource.NumLODs();
		ExportMesh->SetNumSourceModels(NumLODs);
		ExportProgress.SetNumLODs(NumLODs);

		TArray<FSoftObjectPath> AssemblyFoliagePaths;
		TArray<TArray<FTransform>> AssemblyFoliageTransforms;
		TArray<TArray<int32>> AssemblyFoliageBindBones;

		const TArray<FTransform> PlantBoneWorldTransforms = Internal::BuildPlantBoneWorldTransforms(BoneNodes);

		const bool bWillMergeFoliage = ExportOptions.bShouldExportFoliage && !ExportOptions.Nanite.bBuildAssemblies;

		const bool bWillCreateFoliageBones = ExportOptions.bShouldExportFoliage && ExportOptions.bCreateFoliageBones;

		TArray<FSoftObjectPath> SourceFoliagePaths;
		TArray<TArray<FTransform>> SourceFoliageTransforms;
		TArray<TArray<int32>> SourceFoliageParentBones;
		TArray<TArray<int32>> SourceFoliageInstanceIDs;
		Internal::FFoliageBoneTable FoliageBoneTable;
		if (bWillCreateFoliageBones)
		{
			Internal::GetFoliageInstances(
				ExportSource.LODs[0].LODData->GetSkeletonCollection(),
				*ExportSource.OriginalSkeleton,
				SourceFoliagePaths,
				SourceFoliageTransforms,
				&BoneNodes,
				&SourceFoliageParentBones,
				&SourceFoliageInstanceIDs
			);

			FoliageBoneTable = Internal::BuildFoliageBoneTable(
				PlantBoneWorldTransforms.Num(), SourceFoliageTransforms, SourceFoliageParentBones, SourceFoliageInstanceIDs);

			UE_CLOGF(FoliageBoneTable.Num() > 0 && !FoliageBoneTable.bAllIdentified, LogProceduralVegetation, Warning,
				"%i of the source LOD's %i foliage instances carry no unique instance id and bind to their bones by ordinal.",
				FoliageBoneTable.Num() - FoliageBoneTable.BoneByInstanceID.Num(), FoliageBoneTable.Num());
		}

		float PreviousScreenSize = 1.0f;

		for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
		{
			ExportProgress.BeginLOD(LODIndex);

			const FPVExportLODSource& LODSource = ExportSource.LODs[LODIndex];
			const FPVLODData& LOD = *LODSource.LODData;

			FPVMeshBuffer VegetationMesh;

			const bool bGatherFoliage = ExportOptions.bShouldExportFoliage
				&& (LODIndex == 0 || !ExportOptions.Nanite.bBuildAssemblies);

			TArray<FSoftObjectPath> FoliagePaths;
			TArray<TArray<FTransform>> FoliageInstanceTransforms;
			TArray<TArray<int32>> FoliageInstancesParentBones;
			TArray<TArray<int32>> FoliageInstanceIDs;
			if (bGatherFoliage)
			{
				if (LODIndex == 0 && bWillCreateFoliageBones)
				{
					FoliagePaths = MoveTemp(SourceFoliagePaths);
					FoliageInstanceTransforms = MoveTemp(SourceFoliageTransforms);
					FoliageInstancesParentBones = MoveTemp(SourceFoliageParentBones);
					FoliageInstanceIDs = MoveTemp(SourceFoliageInstanceIDs);
				}
				else
				{
					Internal::GetFoliageInstances(
						LOD.GetSkeletonCollection(),
						*ExportSource.OriginalSkeleton,
						FoliagePaths,
						FoliageInstanceTransforms,
						&BoneNodes,
						&FoliageInstancesParentBones,
						&FoliageInstanceIDs
					);
				}
			}
			const bool bHasFoliage = !FoliagePaths.IsEmpty() && !FoliageInstanceTransforms.IsEmpty();

			if (LODIndex == 0 && bHasFoliage && ExportOptions.Nanite.bBuildAssemblies)
			{
				const int32 NumDropped = Internal::ResolveFoliageBindBones(FoliageBoneTable, NumPlantBones,
					ExportOptions.bCreateFoliageBones, FoliageInstancesParentBones, FoliageInstanceIDs,
					FoliageInstanceTransforms, AssemblyFoliageBindBones);

				if (NumDropped > 0)
				{
					const FText Warning = FText::Format(
						LOCTEXT("AssemblyFoliageInstancesDropped",
							"{0} Nanite assembly foliage instances resolved no bone and were not exported."), NumDropped);
					OutWarnings.Add(Warning);
					UE_LOGF(LogProceduralVegetation, Error, "%ls", *Warning.ToString());
				}

				AssemblyFoliagePaths = MoveTemp(FoliagePaths);
				AssemblyFoliageTransforms = MoveTemp(FoliageInstanceTransforms);
			}

			ExportProgress.UpdateStage(EExportMeshStage::InitializingExportMesh);
			{
				TRACE_CPUPROFILER_EVENT_SCOPE(PV::Export::EExportMeshStage::InitializingExportMesh);

				Internal::SeedChainBones(BoneNodes, PlantBoneWorldTransforms, FoliageBoneTable, VegetationMesh);

				const FAppendFromMeshOptions Options = Internal::MakeLODAppendOptions(ExportSource, LODSource, VegetationMesh);

				if (!ExportProgress.UpdateStageProgress(0.2f))
				{
					return false;
				}

				VegetationMesh.AppendFromDynamicMesh(*LOD.Mesh, Options);

				if (!ExportProgress.UpdateStageProgress(1.f))
				{
					return false;
				}
			}

			ExportProgress.UpdateStage(EExportMeshStage::CreatingSkeleton);
			{
				TRACE_CPUPROFILER_EVENT_SCOPE(PV::Export::EExportMeshStage::CreatingSkeleton);

				int32 NumUnskinnedVertices = 0;
				const Internal::EMeshSkinWeightsResult SkinWeightsResult =
					Internal::ApplyMeshSkinWeights(*LOD.Mesh, 0, NumPlantBones, VegetationMesh, NumUnskinnedVertices);

				if (SkinWeightsResult == Internal::EMeshSkinWeightsResult::Missing)
				{
					const FText Warning = FText::Format(
						LOCTEXT("LODCarriesNoSkinWeights",
							"LOD {0} carries no skin weights, so the whole LOD renders unskinned and will not move with the "
							"skeleton or the wind."),
						LODIndex);
					OutWarnings.Add(Warning);
					UE_LOGF(LogProceduralVegetation, Error, "%ls", *Warning.ToString());
				}
				else if (SkinWeightsResult == Internal::EMeshSkinWeightsResult::PartiallyApplied)
				{
					const FText Warning = FText::Format(
						LOCTEXT("LODVerticesLeftUnskinned",
							"LOD {0} has {1} of its {2} vertices with no usable skin weights, either naming a bone the {3} bone "
							"reference skeleton does not have or resolving to none at all, so they were left unskinned."),
						LODIndex, NumUnskinnedVertices, LOD.Mesh->VertexCount(), NumPlantBones);
					OutWarnings.Add(Warning);
					UE_LOGF(LogProceduralVegetation, Error, "%ls", *Warning.ToString());
				}

				if (!ExportProgress.UpdateStageProgress(0.5f))
				{
					return false;
				}

				if (!ExportOptions.bFastBuild && LODIndex == 0 && ExportOptions.PhysicsAsset)
				{
					// TODO: Can be optimized
					Internal::SetupPhysicAsset(*ExportSource.OriginalSkeleton, ExportOptions.CollisionGeneration, ExportOptions.PhysicsAsset,
						BoneNodes);
				}

				if (!ExportProgress.UpdateStageProgress(1.f))
				{
					return false;
				}
			}

			ExportProgress.UpdateStage(EExportMeshStage::CombiningMeshes);
			{
				if (bWillMergeFoliage && bHasFoliage)
				{
					TRACE_CPUPROFILER_EVENT_SCOPE(PV::Export::EExportMeshStage::CombiningMeshes);

					TArray<TArray<int32>> FoliageInstanceBones;
					const int32 NumDropped = Internal::ResolveFoliageBindBones(FoliageBoneTable, NumPlantBones,
						ExportOptions.bCreateFoliageBones, FoliageInstancesParentBones, FoliageInstanceIDs,
						FoliageInstanceTransforms, FoliageInstanceBones);

					if (NumDropped > 0)
					{
						const FText Warning = FText::Format(
							LOCTEXT("FoliageInstancesDropped",
								"LOD {0} carries {1} foliage instances the source LOD has no bone for, so they were not "
								"exported. Foliage a coarser LOD holds must also exist on the source LOD."),
							LODIndex, NumDropped);
						OutWarnings.Add(Warning);
						UE_LOGF(LogProceduralVegetation, Error, "%ls", *Warning.ToString());
					}

					if (!Internal::AppendFoliageMeshes(
						FoliagePaths,
						FoliageInstanceTransforms,
						&FoliageInstanceBones,
						LOD.NumFoliageInstances(),
						VegetationMesh
					))
					{
						return false;
					}

					if (!ensureMsgf(VegetationMesh.NumBones() == NumPlantBones + FoliageBoneTable.Num(),
						TEXT("LOD %d changed the chain's bone count from %d to %d, which would corrupt the shared reference skeleton."),
						LODIndex, NumPlantBones + FoliageBoneTable.Num(), VegetationMesh.NumBones()))
					{
						return false;
					}

					if (!ExportProgress.UpdateStageProgress(1.f))
					{
						return false;
					}
				}
			}

			ExportProgress.UpdateStage(EExportMeshStage::CopyingMeshDataToOutputMesh);
			{
				TRACE_CPUPROFILER_EVENT_SCOPE(PV::Export::EExportMeshStage::CopyingMeshDataToOutputMesh);

				VegetationMesh.CopyToSkeletalMesh(ExportMesh, LODIndex);

				PreviousScreenSize = Internal::ResolveLODScreenSize(LODIndex, PreviousScreenSize);

				if (FSkeletalMeshLODInfo* const LODInfo = ExportMesh->GetLODInfo(LODIndex))
				{
					Internal::ZeroReductionSettings(*LODInfo);
					LODInfo->ScreenSize.Default = PreviousScreenSize;
				}

				if (!ExportProgress.UpdateStageProgress(1.f))
				{
					return false;
				}
			}
		}

		ExportMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton()->RecreateBoneTree(ExportMesh);

		ExportProgress.UpdateStage(EExportMeshStage::BuildingNaniteAssemblies);
		{
			if (ExportOptions.Nanite.bBuildAssemblies && ExportOptions.bShouldExportFoliage)
			{
				if (NaniteAssembliesSupported())
				{
					TRACE_CPUPROFILER_EVENT_SCOPE(PV::Export::EExportMeshStage::BuildingNaniteAssemblies);

					if (!AssemblyFoliagePaths.IsEmpty())
					{
						FPVNaniteAssemblyBuilderOptions Options;
						Options.PartInstances = MoveTemp(AssemblyFoliageTransforms);
						Options.PartBoneParents = MoveTemp(AssemblyFoliageBindBones);

						FPVNaniteAssemblyBuilder AssemblyBuilder(ExportMesh, AssemblyFoliagePaths, Options);
						if (!AssemblyBuilder.Build())
						{
							return false;
						}
						OutModifiedPackages.Append(AssemblyBuilder.GetCreatedPackages());
					}

					if (!ExportProgress.UpdateStageProgress(1.f))
					{
						return false;
					}
				}
				else
				{
					UE_LOGF(LogProceduralVegetation, Warning,
						"Failed to build Nanite Assemblies, because neither Nanite Foliage nor Nanite Assemblies are enabled for the project.");
				}
			}
		}

		if (ExportOptions.bAddDynamicWind)
		{
			ExportProgress.UpdateStage(EExportMeshStage::ImportingDynamicWind);

			const TArray<int32> BranchSimulationGroups = Internal::ComputeBranchSimulationGroups(*ExportSource.OriginalSkeleton);
			if (BranchSimulationGroups.IsEmpty())
			{
				const FText Warning = FText::Format(
					LOCTEXT("NoBranchSimulationGroups",
						"\"{0}\" was exported without wind data, because its skeleton yielded no branch simulation groups."),
					FText::FromString(ExportMesh->GetName()));
				OutWarnings.Add(Warning);
				UE_LOGF(LogProceduralVegetation, Error, "%ls", *Warning.ToString());
			}
			else
			{
				const bool bWindDataExist = ExportMesh->HasAssetUserDataOfClass(UDynamicWindSkeletalData::StaticClass());
				const bool bOverwriteWindSettings = ExportOptions.WindSettings ? ExportOptions.WindSettings->bOverwriteExisting : false;

				const TArray<Internal::FJointRadiusProfile> JointRadiusProfiles =
					Internal::ComputeJointRadiusProfiles(*ExportSource.OriginalSkeleton, BoneNodes);

				FDynamicWindSkeletalImportData ImportData;
				Internal::BuildWindImportData(ImportData, BranchSimulationGroups, BoneNodes, JointRadiusProfiles);

				if (ExportOptions.WindSettings)
				{
					ImportData.SimulationGroups = ExportOptions.WindSettings->SimulationGroupData;
				}

				if (bWindDataExist && !bOverwriteWindSettings)
				{
					if (
						UDynamicWindSkeletalData* WindSkeletalData = Cast<UDynamicWindSkeletalData>(
							ExportMesh->GetAssetUserDataOfClass(UDynamicWindSkeletalData::StaticClass())
						)
					)
					{
						ImportData.SimulationGroups = WindSkeletalData->SimulationGroups;
					}
				}

				if (!DynamicWind::ImportSkeletalData(*ExportMesh, ImportData))
				{
					UE_LOGF(LogProceduralVegetation, Warning, "Failed to build wind data");
				}
			}

			if (!ExportProgress.UpdateStageProgress(1.f))
			{
				return false;
			}
		}

		ExportProgress.UpdateStage(EExportMeshStage::BuildingMesh);
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(PV::Export::EExportMeshStage::BuildingMesh);

			if (ExportOptions.bFastBuild)
			{
				ExportMesh->SetSupportRayTracing(false);
				ExportMesh->NeverStream = true;
			}

			for (int32 ModelIndex = 0; ModelIndex < ExportMesh->GetNumSourceModels(); ++ModelIndex)
			{
				FSkeletalMeshSourceModel& SourceModel = ExportMesh->GetSourceModel(ModelIndex);
				SourceModel.BuildSettings.bRecomputeNormals = false;
				SourceModel.BuildSettings.bRecomputeTangents = false;
				SourceModel.BuildSettings.BoneInfluenceLimit = 2;
				SourceModel.BuildSettings.bOptimizeForInstancing = !ExportOptions.Nanite.bBuildAssemblies;
			}

			FMeshNaniteSettings NaniteSettings = ExportMesh->GetNaniteSettings();
			NaniteSettings.bEnabled = !ExportOptions.bFastBuild && ExportOptions.Nanite.bEnable;
			NaniteSettings.ShapePreservation = ExportOptions.Nanite.ShapePreservation;
			ExportMesh->SetNaniteSettings(NaniteSettings);
			ExportMesh->Build();

			if (!ExportProgress.UpdateStageProgress(1.f))
			{
				return false;
			}
		}

		ExportProgress.UpdateStage(EExportMeshStage::Complete, 1.f);
		return true;
	}

	EExportResult ExportVegetationAsMesh(
		const TObjectPtr<UProceduralVegetation> InProceduralVegetation,
		const TObjectPtr<UPVExportEntry>& ExportEntry,
		TArray<FString>& OutCreatedAssets,
		TArray<FText>& OutWarnings,
		const FStatusReportCallback& StatusReportCallback
	)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(PV::Export::ExportVegetationAsMesh);

		const FPVExportParams& ExportParams = ExportEntry->Settings->ExportSettings;
		const FManagedArrayCollection& Collection = *ExportEntry->OutputCollection;
		const TConstArrayView<FPVLODData> InLODs = ExportEntry->LODs;

		TArray<UPackage*> ModifiedPackages;

		const FDateTime ExportStartTime = FDateTime::Now();

		TArray<FAnalyticsEventAttribute> AnalyticsEventAttribute = Analytics::GatherExportCommonAttributes(Collection, ExportParams, InLODs);
		Analytics::SendExportStartEvent(AnalyticsEventAttribute);

		const auto ExitWithResult = [&](EExportResult InResult) -> EExportResult
			{
				const static auto ExportResultToAnalyticsResult = [](EExportResult InExportResult)-> PV::Analytics::EExportResult
					{
						switch (InExportResult)
						{
						case EExportResult::Success:
							return PV::Analytics::EExportResult::Success;
						case EExportResult::Fail:
							return PV::Analytics::EExportResult::Failed;
						case EExportResult::Cancelled:
							return PV::Analytics::EExportResult::Failed;
						case EExportResult::Skipped:
							return PV::Analytics::EExportResult::Skipped;
						}
						ensure(false);
						return PV::Analytics::EExportResult::Failed;
					};

				if (InResult != EExportResult::Success)
				{
					PV::Utilities::CleanupPackages(ModifiedPackages);
				}

				const double ExportTime = (FDateTime::Now() - ExportStartTime).GetTotalSeconds();
				Analytics::SendExportFinishedEvent(MoveTemp(AnalyticsEventAttribute), ExportTime, ExportResultToAnalyticsResult(InResult));
				return InResult;
			};

		const auto ExitWithAssetPathResult = [&](const PV::Utilities::EGetValidAssetPathResult InAssetPathResult) -> EExportResult
			{
				if (InAssetPathResult == PV::Utilities::EGetValidAssetPathResult::SkipAsset)
				{
					return ExitWithResult(EExportResult::Skipped);
				}

				return ExitWithResult(EExportResult::Fail);
			};

		if (InLODs.IsEmpty())
		{
			UE_LOGF(LogProceduralVegetation, Error,
				"Cannot export \"%ls\": the mesh data reaching export carries no LODs. Connect a Mesh Builder node upstream.",
				*ExportParams.MeshName.ToString());
			return ExitWithResult(EExportResult::Fail);
		}

		const bool bShouldExportFoliage = ExportEntry->bExportFoliage;
		const bool bEnableNanite = ExportParams.bEnableNanite && PV::Utilities::IsNaniteSupported();
		const bool bCreateNaniteFoliage = bEnableNanite && ExportParams.bCreateNaniteFoliage && NaniteAssembliesSupported();

		const bool bMergesFoliageGeometry = bShouldExportFoliage && !bCreateNaniteFoliage;

		TConstArrayView<FPVLODData> ExportedLODs = InLODs;
		if (bEnableNanite && InLODs.Num() > 1)
		{
			UE_LOGF(LogProceduralVegetation, Log,
				"Nanite is enabled on \"%ls\", so only the source LOD of its %i authored LODs was written. Use a LOD Tier "
				"Splitter node to export a separate non-Nanite tier carrying the whole chain.",
				*ExportParams.MeshName.ToString(), InLODs.Num());
			ExportedLODs = InLODs.Left(1);
		}

		FPVExportSource Source;
		if (!BuildExportSource(Collection, ExportedLODs, bMergesFoliageGeometry, Source))
		{
			return ExitWithResult(EExportResult::Fail);
		}

		PV::Utilities::EGetValidAssetPathResult AssetPathResult;

		FString MeshName = ExportParams.MeshName.ToString();
		FString MeshPackageName = ExportParams.GetOutputMeshPackagePath();
		AssetPathResult = PV::Utilities::GetValidAssetPath(ExportParams.ReplacePolicy, ExportParams.GetMeshClass(), MeshPackageName, MeshName);
		if (AssetPathResult != PV::Utilities::EGetValidAssetPathResult::Success)
		{
			return ExitWithAssetPathResult(AssetPathResult);
		}

		const bool bEnableCollision = ExportParams.ExportMeshType == EPVExportMeshType::StaticMesh
			? ExportParams.bCollision
			: ExportParams.IsCollisionEnable();

		const bool bAddDynamicWind = ExportParams.ExportMeshType == EPVExportMeshType::SkeletalMesh
			&& ExportParams.bAddDynamicWind;

		FPVExportOptions Options;
		Options.bShouldExportFoliage = bShouldExportFoliage;
		Options.bCreateFoliageBones = ExportParams.bCreateFoliageBones;
		Options.Nanite.bEnable = bEnableNanite;
		Options.Nanite.bBuildAssemblies = bCreateNaniteFoliage;
		Options.Nanite.ShapePreservation = ExportParams.NaniteShapePreservation;
		Options.bEnableCollision = bEnableCollision;

		FExportProgressHandler ExportProgressHandler;
		if (bCreateNaniteFoliage)
		{
			EnumAddFlags(ExportProgressHandler.ExportMeshStageMask, EExportMeshStageMask::BuildNaniteAssemblies);
		}
		if (ExportParams.ExportMeshType == EPVExportMeshType::SkeletalMesh)
		{
			EnumAddFlags(ExportProgressHandler.ExportMeshStageMask, EExportMeshStageMask::ExportSkeletalMesh);
		}
		if (bAddDynamicWind)
		{
			EnumAddFlags(ExportProgressHandler.ExportMeshStageMask, EExportMeshStageMask::ImportDynamicWind);
		}
		if (bEnableCollision)
		{
			EnumAddFlags(ExportProgressHandler.ExportMeshStageMask, EExportMeshStageMask::AddCollision);
		}

		ExportProgressHandler.Initialize();

		FPVLODProgressReporter ExportProgress(ExportProgressHandler, StatusReportCallback);

		if (ExportParams.ExportMeshType == EPVExportMeshType::StaticMesh)
		{
			const TObjectPtr<UStaticMesh> ExportMesh = NewObject<UStaticMesh>(
				PV::Utilities::CreateAssetPackage(MeshPackageName),
				NAME_None,
				Utilities::NewObjectFlags
			);

			if (!PV::Export::ExportToStaticMesh(ExportMesh, Source, Options, ModifiedPackages, OutWarnings, ExportProgress))
			{
				ExportMesh->MarkAsGarbage();
				return ExitWithResult(EExportResult::Cancelled);
			}

			PV::Utilities::ReplaceAssetInPackage(ExportMesh);

			ModifiedPackages.Add(ExportMesh->GetOutermost());
			OutCreatedAssets.Add(MeshPackageName);

			PV::Utilities::AttachProceduralVegetationLink(ExportMesh, InProceduralVegetation);
		}
		else if (ExportParams.ExportMeshType == EPVExportMeshType::SkeletalMesh)
		{
			FString SkeletonName = ExportParams.GetOutputSkeletonName();
			FString SkeletonPackageName = ExportParams.GetOutputSkeletonPackagePath();
			AssetPathResult = PV::Utilities::GetValidAssetPath(ExportParams.ReplacePolicy, USkeleton::StaticClass(), SkeletonPackageName,
				SkeletonName);
			if (AssetPathResult != PV::Utilities::EGetValidAssetPathResult::Success)
			{
				return ExitWithAssetPathResult(AssetPathResult);
			}

			const TObjectPtr<USkeletalMesh> ExportMesh = NewObject<USkeletalMesh>(
				PV::Utilities::CreateAssetPackage(MeshPackageName),
				NAME_None,
				Utilities::NewObjectFlags
			);
			const TObjectPtr<USkeleton> ExportSkeleton = NewObject<USkeleton>(
				PV::Utilities::CreateAssetPackage(SkeletonPackageName),
				NAME_None,
				Utilities::NewObjectFlags
			);

			FSkeletalMeshEngineData& EngineData = ExportMesh->GetPartial<FSkeletalMeshEngineData>();
			EngineData.SetSkeleton(ExportSkeleton);

			FString PhysicsAssetName = ExportParams.GetOutputPhysicsAssetName();
			FString PhysicsPackageName = ExportParams.GetOutputPhysicsAssetPackagePath();
			AssetPathResult = PV::Utilities::GetValidAssetPath(
				ExportParams.ReplacePolicy,
				UPhysicsAsset::StaticClass(),
				PhysicsPackageName,
				PhysicsAssetName
			);
			if (AssetPathResult != PV::Utilities::EGetValidAssetPathResult::Success)
			{
				return ExitWithAssetPathResult(AssetPathResult);
			}

			TObjectPtr<UPhysicsAsset> PhysicsAsset = nullptr;
			if (ExportParams.IsCollisionEnable())
			{
				PhysicsAsset = NewObject<UPhysicsAsset>(PV::Utilities::CreateAssetPackage(PhysicsPackageName), NAME_None, Utilities::NewObjectFlags);
				EngineData.SetPhysicsAsset(PhysicsAsset);
				PhysicsAsset->SetPreviewMesh(ExportMesh, false);
			}

			Options.CollisionGeneration = ExportParams.CollisionGeneration;
			Options.bAddDynamicWind = bAddDynamicWind;
			Options.WindSettings = bAddDynamicWind ? ExportParams.WindSettings : nullptr;
			Options.PhysicsAsset = PhysicsAsset;

			if (!PV::Export::ExportToSkeletalMesh(ExportMesh, Source, Options, ModifiedPackages, OutWarnings, ExportProgress))
			{
				EngineData.SetSkeleton(nullptr);
				if (PhysicsAsset)
				{
					EngineData.SetPhysicsAsset(nullptr);
					PhysicsAsset->MarkAsGarbage();
				}

				ExportSkeleton->MarkAsGarbage();
				ExportMesh->MarkAsGarbage();

				return ExitWithResult(EExportResult::Cancelled);
			}

			if (PhysicsAsset)
			{
				PV::Utilities::ReplaceAssetInPackage(PhysicsAsset);
				PV::Utilities::AttachProceduralVegetationLink(PhysicsAsset, InProceduralVegetation);

				ModifiedPackages.Add(PhysicsAsset->GetOutermost());
				OutCreatedAssets.Add(PhysicsPackageName);
			}

			PV::Utilities::ReplaceAssetInPackage(ExportSkeleton);
			PV::Utilities::ReplaceAssetInPackage(ExportMesh);
			PV::Utilities::AttachProceduralVegetationLink(ExportMesh, InProceduralVegetation);
			PV::Utilities::AttachProceduralVegetationLink(ExportSkeleton, InProceduralVegetation);

			ModifiedPackages.Add(ExportMesh->GetOutermost());
			ModifiedPackages.Add(ExportSkeleton->GetOutermost());
			OutCreatedAssets.Add(MeshPackageName);
			OutCreatedAssets.Add(SkeletonPackageName);
		}

		for (UPackage* Package : ModifiedPackages)
		{
			Package->MarkPackageDirty();

			if (Package->HasAnyPackageFlags(PKG_NewlyCreated))
			{
				UObject* Asset = Package->FindAssetInPackage();
				if (Asset)
				{
					IAssetRegistry::Get()->AssetCreated(Asset);
				}
			}
		}

		return ExitWithResult(EExportResult::Success);
	}
}

#undef LOCTEXT_NAMESPACE

#endif // WITH_EDITOR
