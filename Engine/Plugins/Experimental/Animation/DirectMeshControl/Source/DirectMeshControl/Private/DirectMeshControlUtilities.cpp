// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "DirectMeshControlUtilities.h"

#include "Animation/Skeleton.h"
#include "Async/ParallelFor.h"
#include "DMCMeshGenerationSubsystem.h"
#include "DynamicMesh/NonManifoldMappingSupport.h"
#include "DynamicMeshToMeshDescription.h"
#include "DynamicSubmesh3.h"
#include "Engine/SkinnedAssetCommon.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Notifications/NotificationManager.h"
#include "HAL/IConsoleManager.h"
#include "Misc/App.h"
#include "Logging/LogScopedVerbosityOverride.h"
#include "Materials/Material.h"
#include "MeshConversionOptions.h"
#include "MeshDescription.h"
#include "Misc/ScopedSlowTask.h"
#include "OptimusDeformer.h"
#include "Polygroups/GroupSetAdapter.h"
#include "Polygroups/PolygroupUtil.h"
#include "SkeletalMeshAttributes.h"
#include "SkeletalMeshEngineData.h"
#include "SkinnedAssetCompiler.h"
#include "SkinnedMeshComponentScopes.h"
#include "SkinWeightsAttributesRef.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Spatial/PointHashGrid3.h"
#include "StaticToSkeletalMeshConverter.h"
#include "Styling/AppStyle.h"
#include "UObject/Package.h"
#include "Util/ColorConstants.h"
#include "Widgets/Notifications/SNotificationList.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(DirectMeshControlUtilities)

DEFINE_LOG_CATEGORY_STATIC(LogDirectMeshControl, Log, All);

namespace UE::DMC
{

void NotifyWarning(const FText& InNotification)
{
	// output log notification
	UE_LOGF(LogDirectMeshControl, Warning, "%ls", *InNotification.ToString());

	if (FApp::IsUnattended() || !FSlateApplication::IsInitialized())
	{
		return;
	}

	// editor notification
	FNotificationInfo Info(InNotification);
	Info.Image = FAppStyle::GetBrush(TEXT("MessageLog.Warning"));
	Info.ExpireDuration = 5.0f;

	FSlateNotificationManager::Get().AddNotification(Info);
}

const FName& GetSubToSourceAttrName()
{
	static FName VtxMappingAttrName(TEXT("SubToSource"));
	return VtxMappingAttrName;
}

const FName& GetColorVarName()
{
	static FName VtxColorAttrName(TEXT("OverlayColor"));
	return VtxColorAttrName;
}

UMaterial* GetMaterial()
{
	static TWeakObjectPtr<UMaterial> Material = nullptr;
	if (!Material.IsValid())
	{
		static FString MaterialPath(TEXT("/DirectMeshControl/Materials/M_DirectMeshControl"));
		Material = LoadObject<UMaterial>(nullptr, MaterialPath);
		ensure(Material.IsValid());
	}
	return Material.Get();
}

USkeleton* GetSkeleton()
{
	static TWeakObjectPtr<USkeleton> WeakSkeleton = nullptr;
	if (!WeakSkeleton.IsValid())
	{
		UDMCMeshGenerationSubsystem* Subsystem = UDMCMeshGenerationSubsystem::Get();
		if (ensure(Subsystem))
		{
			WeakSkeleton = NewObject<USkeleton>(Subsystem);
			{
				const TCHAR* RootBoneName = TEXT("Root"); 
				FTransform RootTransform(FTransform::Identity);
				FReferenceSkeletonModifier Modifier(WeakSkeleton.Get());
				Modifier.Add(FMeshBoneInfo(RootBoneName, RootBoneName, INDEX_NONE), RootTransform);
			}
		}
	}
	return WeakSkeleton.Get();
}

UOptimusDeformer* GetDeformer()
{
	static TWeakObjectPtr<UOptimusDeformer> Deformer = nullptr;
	if (!Deformer.IsValid())
	{
		static FString DeformerPath(TEXT("/DirectMeshControl/Deformers/DG_DirectMeshControl"));
		Deformer = LoadObject<UOptimusDeformer>(nullptr, DeformerPath);
		ensure(Deformer.IsValid());
	}
	return Deformer.Get();
}
	
const FGroupSubMeshes& GetSubMeshes(USkeletalMesh* InSkeletalMesh, const FName LayerName)
{
	static const FGroupSubMeshes Dummy;
	constexpr int32 LOD = 0;
	if (!InSkeletalMesh || !InSkeletalMesh->HasMeshDescription(LOD))
	{
		return Dummy;
	}

	UDMCMeshGenerationSubsystem* Subsystem = UDMCMeshGenerationSubsystem::Get();
	if (!ensure(Subsystem))
	{
		return Dummy;
	}

	return Subsystem->GenerationManager ? Subsystem->GenerationManager->GetSubMeshes(InSkeletalMesh, LayerName) : Dummy;
}

USkeletalMesh* GetSkinnedSubMesh(const USkeletalMesh* InSubMesh, USkeletalMesh*& OutSourceMesh)
{
	OutSourceMesh = nullptr;
	UDMCMeshGenerationSubsystem* Subsystem = UDMCMeshGenerationSubsystem::Get();
	return Subsystem && Subsystem->GenerationManager ? Subsystem->GenerationManager->GetSkinnedSubMesh(InSubMesh, OutSourceMesh) : nullptr;
}
	
}

using namespace UE::DMC;
using namespace UE::Geometry;

void FGroupSubMeshes::Rebuild(USkeletalMesh* InSkeletalMesh, const FDynamicMesh3* Mesh, const FName LayerName)
{
	Reset();

	UDMCMeshGenerationSubsystem* Subsystem = UDMCMeshGenerationSubsystem::Get();
	if (!ensure(Subsystem))
	{
		return;
	}

	const FDynamicMeshTriangleLabelAttribute* SelectionLayer = FindTriangleLabelLayerByName(*Mesh, LayerName);
	if (!ensure(SelectionLayer))
	{
		return;
	}

	const FTriangleReadOnlyLabelAdapter Adapter(Mesh, SelectionLayer);
	
	TMap<int32, TArray<int32>> PolyGroupToTri;
	TMap<int32, FName> PolyGroupToName;
	for (const int32 TriIndex: Mesh->TriangleIndicesItr())
	{
		const int32 GroupID = Adapter.GetGroup(TriIndex);
		const int32 Index = PolyGroupToTri.FindOrAdd(GroupID).Add(TriIndex);
		if (Index == 0)
		{
			PolyGroupToName.Emplace(GroupID, SelectionLayer->GetValue(TriIndex));
		}
	}

	if (PolyGroupToTri.IsEmpty())
	{
		return;
	}
	
	FSkeletalMeshModel* SkeletalMeshModel = InSkeletalMesh->GetImportedModel();
	if (!SkeletalMeshModel || SkeletalMeshModel->LODModels.IsEmpty())
	{
		return;
	}

	USkeleton* Skeleton = GetSkeleton();
	UMaterial* Material = GetMaterial();
	if (!Skeleton || !Material)
	{
		return;
	}
	
	const FSkeletalMeshLODModel& LODModel = SkeletalMeshModel->LODModels[0];
	const TArray<uint32>& RenderToImportedMap = LODModel.GetRawPointIndices();

	uint32 MaxImportedIndex = 0;
	for (const uint32 ImportedIndex : RenderToImportedMap)
	{
		MaxImportedIndex = FMath::Max(MaxImportedIndex, ImportedIndex);
	}

	const FSkeletalMeshLODInfo* LODInfo = InSkeletalMesh->GetLODInfo(0);
	const bool bIndexMappingTrusted =
		RenderToImportedMap.Num() == static_cast<int32>(LODModel.NumVertices) &&
		(!LODInfo || !LODInfo->bHasBeenSimplified) &&
		static_cast<int32>(MaxImportedIndex) < Mesh->VertexCount();

	if (!bIndexMappingTrusted)
	{
		if (LODInfo && LODInfo->bHasBeenSimplified)
		{
			NotifyWarning(FText::Format(NSLOCTEXT("DirectMeshControl", "DirectMeshControl_ReducedVertexIndexMapping",
				"'{0}': LOD0 has been reduced, which prevents DMC generation. Clear the LOD0 reduction settings to enable DMC."),
				FText::FromString(InSkeletalMesh->GetName())));
		}
		else
		{
			NotifyWarning(FText::Format(NSLOCTEXT("DirectMeshControl", "DirectMeshControl_NoVertexIndexMapping",
				"'{0}': LOD0 has no usable render-to-source vertex index mapping due to non-standard import data, so DMC is not supported."),
				FText::FromString(InSkeletalMesh->GetName())));
		}
		return;
	}
	
	TArray<int32> ImportedToRenderMap;
	ImportedToRenderMap.Init(INDEX_NONE, Mesh->MaxVertexID());
	for (int32 RenderIndex = RenderToImportedMap.Num() - 1; RenderIndex >= 0; --RenderIndex)
	{
		const uint32 ImportedIndex = RenderToImportedMap[RenderIndex];
		if (ImportedIndex < static_cast<uint32>(ImportedToRenderMap.Num()))
		{
			ImportedToRenderMap[ImportedIndex] = RenderIndex;
		}
	}

	const FNonManifoldMappingSupport SourceVertexMapping(*Mesh);

	// vertices split from non-manifold ones are never looked up, their original vertex is
	auto IsUnmappedSourceVertex = [&ImportedToRenderMap, Mesh, &SourceVertexMapping](const int32 ImportedIndex)
	{
		return ImportedToRenderMap[ImportedIndex] == INDEX_NONE &&
			Mesh->IsVertex(ImportedIndex) &&
			!SourceVertexMapping.IsNonManifoldVertexID(ImportedIndex);
	};

	bool bHasUnmappedSourceVertex = false;
	for (int32 ImportedIndex = 0; ImportedIndex < ImportedToRenderMap.Num() && !bHasUnmappedSourceVertex; ++ImportedIndex)
	{
		bHasUnmappedSourceVertex = IsUnmappedSourceVertex(ImportedIndex);
	}

	// the build welds identical coincident vertices, map the dropped ones to the welded render vertex (see SkeletalMeshTools::BuildSkeletalMeshChunks)
	if (bHasUnmappedSourceVertex)
	{
		UE_LOGF(LogDirectMeshControl, Log,
			"'%ls': some source vertices have no render vertex (INDEX_NONE), building a hash grid to resolve them by position.",
			*InSkeletalMesh->GetName());

		TArray<FSoftSkinVertex> RenderVertices;
		LODModel.GetVertices(RenderVertices);

		// welding compares per axis, cover the threshold box diagonal (see PointsEqual in MeshBuild.h)
		const float ThresholdPosition = LODInfo ? LODInfo->BuildSettings.ThresholdPosition : UE_THRESH_POINTS_ARE_SAME;
		const float SearchRadius = 2.f * FMath::Max(ThresholdPosition, UE_SMALL_NUMBER);

		TPointHashGrid3f<int32> RenderVertexGrid(SearchRadius, INDEX_NONE);
		RenderVertexGrid.Reserve(RenderVertices.Num());
		for (int32 RenderIndex = 0; RenderIndex < RenderVertices.Num(); ++RenderIndex)
		{
			RenderVertexGrid.InsertPointUnsafe(RenderIndex, RenderVertices[RenderIndex].Position);
		}

		// coincident render vertices may be skinned differently, welding requires equal influences (see SkeletalMeshTools::AreSkelMeshVerticesEqual)
		const FSkeletalMeshConstAttributes SourceAttributes(*InSkeletalMesh->GetMeshDescription(0));
		const FSkinWeightsVertexAttributesConstRef SourceSkinWeights = SourceAttributes.GetVertexSkinWeights();
		auto HaveSameSkinWeights = [&SourceSkinWeights](const int32 VertexA, const int32 VertexB)
		{
			const FVertexBoneWeightsConst WeightsA = SourceSkinWeights.Get(FVertexID(VertexA));
			const FVertexBoneWeightsConst WeightsB = SourceSkinWeights.Get(FVertexID(VertexB));
			if (WeightsA.Num() != WeightsB.Num())
			{
				return false;
			}
			for (int32 Index = 0; Index < WeightsA.Num(); ++Index)
			{
				if (!(WeightsA[Index] == WeightsB[Index]))
				{
					return false;
				}
			}
			return true;
		};

		for (int32 ImportedIndex = 0; ImportedIndex < ImportedToRenderMap.Num(); ++ImportedIndex)
		{
			if (IsUnmappedSourceVertex(ImportedIndex))
			{
				const FVector3f Position(Mesh->GetVertex(ImportedIndex));
				auto DistanceSquared = [&RenderVertices, &Position](const int32& RenderIndex)
				{
					return FVector3f::DistSquared(RenderVertices[RenderIndex].Position, Position);
				};

				int32 RenderIndex =
					RenderVertexGrid.FindNearestInRadius(Position, SearchRadius, DistanceSquared, [&HaveSameSkinWeights, &RenderToImportedMap, ImportedIndex](const int32& Candidate)
					{
						return !HaveSameSkinWeights(ImportedIndex, static_cast<int32>(RenderToImportedMap[Candidate]));
					}).Key;

				if (RenderIndex == INDEX_NONE)
				{
					RenderIndex = RenderVertexGrid.FindNearestInRadius(Position, SearchRadius, DistanceSquared).Key;
				}
				ImportedToRenderMap[ImportedIndex] = RenderIndex;
			}
		}
	}

	const TArray<FSkeletalMaterial> Materials({Material});
	const TArray<FName> AttributesToEnableForRender({GetSubToSourceAttrName()});
	
	FStaticToSkeletalMeshConverter::FInitializationParams Parameters;
	Parameters.Materials = Materials;
	Parameters.bRecomputeNormals = false;
	Parameters.bRecomputeTangents = false;
	Parameters.bCacheOptimize = true;
	Parameters.VertexAttributesForRender = AttributesToEnableForRender;
	Parameters.bBuildImportedModel = false;
	
	// no need for useless logs
	LOG_SCOPE_VERBOSITY_OVERRIDE(LogSkeletalMesh, ELogVerbosity::Warning);
	
	TArray<int32> GroupIDs;
	PolyGroupToTri.GetKeys(GroupIDs);
	const int32 NumGroups = GroupIDs.Num();

	// one frame for the sub-mesh descriptions, one per skeletal mesh and one for the build
	FScopedSlowTask SlowTask(static_cast<float>(NumGroups + 2),
		NSLOCTEXT("DirectMeshControl", "DirectMeshControl_Rebuild", "Generating Direct Mesh Controls..."));
	SlowTask.MakeDialogDelayed(1.f);

	// the sub-mesh descriptions only read the source mesh so they can be generated in parallel, unlike the skeletal meshes
	SlowTask.EnterProgressFrame();
	TArray<FMeshDescription> SubMeshDescriptions;
	SubMeshDescriptions.SetNum(NumGroups);
	const FName SubToSourceAttrName = GetSubToSourceAttrName();
	ParallelFor(NumGroups, [Mesh, &PolyGroupToTri, &GroupIDs, &SubMeshDescriptions, &SourceVertexMapping, &ImportedToRenderMap, SubToSourceAttrName](const int32 GroupIndex)
	{
		const int32 GroupID = GroupIDs[GroupIndex];
		FMeshDescription& MeshDescription = SubMeshDescriptions[GroupIndex];

		FDynamicSubmesh3 SubMesh(Mesh, PolyGroupToTri.FindChecked(GroupID));
		if (FDynamicMeshAttributeSet* SubAttributes = SubMesh.GetSubmesh().Attributes())
		{
			SubAttributes->DisableMaterialID();
			SubAttributes->DisableBones();
			SubAttributes->RemoveAllSkinWeightsAttributes();
			SubAttributes->RemoveAllMorphTargetAttributes();
		}

		// Full binding to the root bone.
		FSkeletalMeshAttributes Attributes(MeshDescription);
		Attributes.Register();
		FConversionToMeshDescriptionOptions ConverterOptions;
		ConverterOptions.bSetPolyGroups = false;
		ConverterOptions.MaxValidMaterialID = 0;
		FDynamicMeshToMeshDescription Converter(ConverterOptions);
		Converter.Convert(&SubMesh.GetSubmesh(), MeshDescription);

		// Full binding to the root bone.
		Attributes.Bones().Reset();
		const FBoneID BoneID = Attributes.CreateBone();
		Attributes.GetBoneNames().Set(BoneID, TEXT("Root"));
		Attributes.GetBoneParentIndices().Set(BoneID, INDEX_NONE);
		Attributes.GetBonePoses().Set(BoneID, FTransform::Identity);

		constexpr int32 RootBoneIndex = 0;
		FSkinWeightsVertexAttributesRef SkinWeights = Attributes.GetVertexSkinWeights();
		UE::AnimationCore::FBoneWeight RootInfluence(RootBoneIndex, 1.0f);
		UE::AnimationCore::FBoneWeights RootBinding = UE::AnimationCore::FBoneWeights::Create({ RootInfluence });
		for (const FVertexID VertexID : MeshDescription.Vertices().GetElementIDs())
		{
			SkinWeights.Set(VertexID, RootBinding);
		}

		// vertex mapping attributes
		MeshDescription.VertexAttributes().RegisterAttribute<float>(SubToSourceAttrName, 1, 0.5f, EMeshAttributeFlags::None);
		TVertexAttributesRef<float> VtxMappingAttr = MeshDescription.VertexAttributes().GetAttributesRef<float>(SubToSourceAttrName);

		for (const FVertexID VertexID : MeshDescription.Vertices().GetElementIDs())
		{
			const int32 BaseVertexIndex = SubMesh.MapVertexToBaseMesh(VertexID);
			if (Mesh->IsVertex(BaseVertexIndex))
			{
				const int32 SourceVertexIndex = SourceVertexMapping.GetOriginalNonManifoldVertexID(BaseVertexIndex);
				const int32 RenderIndex = ImportedToRenderMap.IsValidIndex(SourceVertexIndex) ? ImportedToRenderMap[SourceVertexIndex] : INDEX_NONE;
				if (ensure(RenderIndex != INDEX_NONE))
				{
					VtxMappingAttr.Set(VertexID, static_cast<float>(RenderIndex) + 0.5f);
				}
			}
		}

		// vertex colors
		const FVector4f Color(LinearColors::SelectFColor(GroupID));
		TVertexInstanceAttributesRef<FVector4f> VertexColor = Attributes.GetVertexInstanceColors();
		for (int32 ColorIndex = 0; ColorIndex < VertexColor.GetNumElements(); ColorIndex++)
		{
			VertexColor.Set(ColorIndex, Color);
		}
	});

	for (int32 GroupIndex = 0; GroupIndex < NumGroups; ++GroupIndex)
	{
		SlowTask.EnterProgressFrame();
		const int32 GroupID = GroupIDs[GroupIndex];

		const FString Name = FString::Printf(TEXT("%s_%s_%d"), *InSkeletalMesh->GetName(), *LayerName.ToString(), GroupID);
		const bool bFound = StaticFindObjectFastInternal(USkeletalMesh::StaticClass(), Subsystem->GenerationManager, *Name) != nullptr;
		const FName UniqueName = bFound ? MakeUniqueObjectName(Subsystem->GenerationManager, USkeletalMesh::StaticClass(), *Name) : *Name;
		
		USkeletalMesh* SubSkeletalMesh = NewObject<USkeletalMesh>(Subsystem->GenerationManager, UniqueName, RF_NoFlags);
		{			
			// increment the PostEditChangeStackCounter to batch-build the render data ourselves
			constexpr bool bNoPostEditChange = false, bNoReregister = false;
			FScopedSkeletalMeshPostEditChange Dummy(SubSkeletalMesh, bNoPostEditChange, bNoReregister);
			
			TArray<FMeshDescription> MeshDescriptions;
			MeshDescriptions.Add(MoveTemp(SubMeshDescriptions[GroupIndex]));
			FStaticToSkeletalMeshConverter::InitializeSkeletalMeshFromMeshDescriptions(
				SubSkeletalMesh,
				MoveTemp(MeshDescriptions),
				Skeleton->GetReferenceSkeleton(),
				Parameters);
		}
		SubSkeletalMesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Skeleton);
		
		GroupsLabels.Add(PolyGroupToName[GroupID]);
		const int32 Index = SubSkeletalMeshes.Add(SubSkeletalMesh);
		GroupIdToSubMesh.Emplace(GroupID, Index);
	}

	// batch-build the render data
	SlowTask.EnterProgressFrame();
	if (!SubSkeletalMeshes.IsEmpty())
	{
		TArray<USkinnedAsset*> MeshesToFinalize;
		MeshesToFinalize.Reserve(SubSkeletalMeshes.Num());
		for (const TObjectPtr<USkeletalMesh>& SkeletalMeshPtr: SubSkeletalMeshes)
		{
			USkeletalMesh* SkeletalMesh = SkeletalMeshPtr.Get();
			if (ensure(SkeletalMesh))
			{
				SkeletalMesh->Build();
				MeshesToFinalize.Add(SkeletalMesh);
			}
		}
		
		if (!MeshesToFinalize.IsEmpty())
		{
			FSkinnedAssetCompilingManager::Get().FinishCompilation(MeshesToFinalize);
		}
	}
}

void FGroupSubMeshes::RebuildSkinned(USkeletalMesh* InSkeletalMesh, const FDynamicMesh3* Mesh, const FName LayerName)
{
	ResetSkinned();
	bSkinnedBuilt = true;

	UDMCMeshGenerationSubsystem* Subsystem = UDMCMeshGenerationSubsystem::Get();
	const FDynamicMeshTriangleLabelAttribute* SelectionLayer = Mesh ? FindTriangleLabelLayerByName(*Mesh, LayerName) : nullptr;
	USkeleton* SourceSkeleton = InSkeletalMesh ? InSkeletalMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton() : nullptr;
	UMaterial* Material = GetMaterial();
	if (!Subsystem || !SelectionLayer || !SourceSkeleton || !Material || SubSkeletalMeshes.IsEmpty())
	{
		return;
	}

	const FTriangleReadOnlyLabelAdapter Adapter(Mesh, SelectionLayer);
	TMap<int32, TArray<int32>> PolyGroupToTri;
	for (const int32 TriIndex : Mesh->TriangleIndicesItr())
	{
		PolyGroupToTri.FindOrAdd(Adapter.GetGroup(TriIndex)).Add(TriIndex);
	}

	TArray<int32> GroupIDs;
	for (const TPair<int32, int32>& GroupAndSubMesh : GroupIdToSubMesh)
	{
		if (PolyGroupToTri.Contains(GroupAndSubMesh.Key) && SubSkeletalMeshes.IsValidIndex(GroupAndSubMesh.Value))
		{
			GroupIDs.Add(GroupAndSubMesh.Key);
		}
	}
	const int32 NumGroups = GroupIDs.Num();
	if (NumGroups == 0)
	{
		return;
	}

	const FReferenceSkeleton& RefSkeleton = InSkeletalMesh->GetRefSkeleton();
	const TArray<FSkeletalMaterial> Materials({Material});

	FStaticToSkeletalMeshConverter::FInitializationParams Parameters;
	Parameters.Materials = Materials;
	Parameters.bRecomputeNormals = false;
	Parameters.bRecomputeTangents = false;
	Parameters.bCacheOptimize = true;
	Parameters.bBuildImportedModel = false;

	// no need for useless logs
	LOG_SCOPE_VERBOSITY_OVERRIDE(LogSkeletalMesh, ELogVerbosity::Warning);

	// one frame for the sub-mesh descriptions, one per skeletal mesh and one for the build
	FScopedSlowTask SlowTask(static_cast<float>(NumGroups + 2),
		NSLOCTEXT("DirectMeshControl", "DirectMeshControl_RebuildSkinned", "Generating Direct Mesh Control ghosts..."));
	SlowTask.MakeDialogDelayed(1.f);

	SlowTask.EnterProgressFrame();
	TArray<FMeshDescription> SubMeshDescriptions;
	SubMeshDescriptions.SetNum(NumGroups);
	ParallelFor(NumGroups, [Mesh, &PolyGroupToTri, &GroupIDs, &SubMeshDescriptions, &RefSkeleton](const int32 GroupIndex)
	{
		FMeshDescription& MeshDescription = SubMeshDescriptions[GroupIndex];
		FDynamicSubmesh3 SubMesh(Mesh, PolyGroupToTri.FindChecked(GroupIDs[GroupIndex]));

		FSkeletalMeshAttributes Attributes(MeshDescription);
		Attributes.Register();
		FConversionToMeshDescriptionOptions ConverterOptions;
		ConverterOptions.bSetPolyGroups = false;
		ConverterOptions.MaxValidMaterialID = 0;
		FDynamicMeshToMeshDescription Converter(ConverterOptions);
		Converter.Convert(&SubMesh.GetSubmesh(), MeshDescription);

		// bones of the source reference skeleton, which the copied skin weights index
		Attributes.Bones().Reset();
		const TArray<FMeshBoneInfo>& BoneInfos = RefSkeleton.GetRawRefBoneInfo();
		const TArray<FTransform>& BonePoses = RefSkeleton.GetRawRefBonePose();
		for (int32 BoneIndex = 0; BoneIndex < BoneInfos.Num(); ++BoneIndex)
		{
			const FBoneID BoneID = Attributes.CreateBone();
			Attributes.GetBoneNames().Set(BoneID, BoneInfos[BoneIndex].Name);
			Attributes.GetBoneParentIndices().Set(BoneID, BoneInfos[BoneIndex].ParentIndex);
			Attributes.GetBonePoses().Set(BoneID, BonePoses[BoneIndex]);
		}
	});

	SkinnedSubSkeletalMeshes.SetNum(SubSkeletalMeshes.Num());
	TArray<USkinnedAsset*> MeshesToFinalize;
	MeshesToFinalize.Reserve(NumGroups);
	for (int32 GroupIndex = 0; GroupIndex < NumGroups; ++GroupIndex)
	{
		SlowTask.EnterProgressFrame();
		const int32 GroupID = GroupIDs[GroupIndex];

		const FString Name = FString::Printf(TEXT("%s_%s_%d_Skinned"), *InSkeletalMesh->GetName(), *LayerName.ToString(), GroupID);
		const FName UniqueName = MakeUniqueObjectName(Subsystem->GenerationManager, USkeletalMesh::StaticClass(), *Name);

		USkeletalMesh* SkinnedSubMesh = NewObject<USkeletalMesh>(Subsystem->GenerationManager, UniqueName, RF_NoFlags);
		bool bInitialized = false;
		{
			// increment the PostEditChangeStackCounter to batch-build the render data ourselves
			constexpr bool bNoPostEditChange = false, bNoReregister = false;
			FScopedSkeletalMeshPostEditChange Dummy(SkinnedSubMesh, bNoPostEditChange, bNoReregister);

			TArray<FMeshDescription> MeshDescriptions;
			MeshDescriptions.Add(MoveTemp(SubMeshDescriptions[GroupIndex]));
			bInitialized = FStaticToSkeletalMeshConverter::InitializeSkeletalMeshFromMeshDescriptions(
				SkinnedSubMesh,
				MoveTemp(MeshDescriptions),
				RefSkeleton,
				Parameters);
		}
		if (!bInitialized)
		{
			SkinnedSubMesh->MarkAsGarbage();
			continue;
		}
		SkinnedSubMesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(SourceSkeleton);

		SkinnedSubSkeletalMeshes[GroupIdToSubMesh.FindChecked(GroupID)] = SkinnedSubMesh;
		MeshesToFinalize.Add(SkinnedSubMesh);
	}

	// batch-build the render data
	SlowTask.EnterProgressFrame();
	if (!MeshesToFinalize.IsEmpty())
	{
		for (USkinnedAsset* SkinnedAsset : MeshesToFinalize)
		{
			CastChecked<USkeletalMesh>(SkinnedAsset)->Build();
		}
		FSkinnedAssetCompilingManager::Get().FinishCompilation(MeshesToFinalize);
	}
}

void FGroupSubMeshes::ResetSkinned()
{
	for (TObjectPtr<USkeletalMesh>& SkinnedSubMesh : SkinnedSubSkeletalMeshes)
	{
		if (SkinnedSubMesh.Get())
		{
			SkinnedSubMesh->Rename(nullptr, GetTransientPackage(), REN_DoNotDirty | REN_DontCreateRedirectors | REN_NonTransactional);
			SkinnedSubMesh->MarkAsGarbage();
			SkinnedSubMesh = nullptr;
		}
	}
	SkinnedSubSkeletalMeshes.Reset();
	bSkinnedBuilt = false;
}

void FGroupSubMeshes::Reset()
{
	ResetSkinned();
	for (TObjectPtr<USkeletalMesh>& WeakSubMesh: SubSkeletalMeshes)
	{
		if (WeakSubMesh.Get())
		{
			WeakSubMesh->Rename(nullptr, GetTransientPackage(), REN_DoNotDirty | REN_DontCreateRedirectors | REN_NonTransactional);
			WeakSubMesh->MarkAsGarbage();
			WeakSubMesh = nullptr;
		}
	}
	SubSkeletalMeshes.Reset();
	GroupIdToSubMesh.Reset();
	GroupsLabels.Reset();
}

const TArray<TObjectPtr<USkeletalMesh>>& FGroupSubMeshes::GetSubSkeletalMeshes() const
{
	return SubSkeletalMeshes;
}

const TArray<TObjectPtr<USkeletalMesh>>& FGroupSubMeshes::GetSkinnedSubSkeletalMeshes() const
{
	return SkinnedSubSkeletalMeshes;
}

bool FGroupSubMeshes::HasBuiltSkinned() const
{
	return bSkinnedBuilt;
}
	
const TMap<int32, int32>& FGroupSubMeshes::GetGroupIdToSubMesh() const
{
	return GroupIdToSubMesh;
}

const TArray<FName>& FGroupSubMeshes::GetGroupLabels() const
{
	return GroupsLabels;
}