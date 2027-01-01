// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_EDITOR

#include "Exporter/PVNaniteAssemblyBuilder.h"

#include "ProceduralVegetationModule.h"
#include "SkeletalMeshAttributes.h"
#include "SkeletalMeshEngineData.h"
#include "SkinnedAssetCompiler.h"
#include "SkinWeightsAttributesRef.h"
#include "StaticMeshCompiler.h"
#include "StaticMeshEditorData.h"

#include "Animation/Skeleton.h"

#include "Engine/NaniteAssemblyData.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshSourceData.h"

#include "Exporter/PVAssetHelpers.h"

#include "HAL/FileManager.h"

#include "Materials/MaterialInterface.h"

#include "Misc/PackageName.h"
#include "Misc/Paths.h"

#include "Rendering/SkeletalMeshModel.h"

#include "UObject/MetaData.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "UObject/UObjectGlobals.h"

using namespace PV::Export;

namespace
{
	// Package metadata key recording the part a clone was generated from
	const TCHAR* PVSourcePartKey = TEXT("PVSourcePart");
}

FPVNaniteAssemblyBuilder::FPVNaniteAssemblyBuilder(
	const TObjectPtr<UStaticMesh> InSourceMesh,
	const TArray<FSoftObjectPath>& InPartMeshes,
	const FPVNaniteAssemblyBuilderOptions& InBuilderOptions
)
	: SourceObject(InSourceMesh)
	, SourceStaticMesh(InSourceMesh)
	, SourceSkeletalMesh(nullptr)
	, PartMeshes(InPartMeshes)
	, BuilderOptions(InBuilderOptions)
{
	check(SourceObject);
}

FPVNaniteAssemblyBuilder::FPVNaniteAssemblyBuilder(
	const TObjectPtr<USkeletalMesh> InSourceMesh,
	const TArray<FSoftObjectPath>& InPartMeshes,
	const FPVNaniteAssemblyBuilderOptions& InBuilderOptions
)
	: SourceObject(InSourceMesh)
	, SourceStaticMesh(nullptr)
	, SourceSkeletalMesh(InSourceMesh)
	, PartMeshes(InPartMeshes)
	, BuilderOptions(InBuilderOptions)
{
	check(SourceObject);
}

bool FPVNaniteAssemblyBuilder::Build()
{
	if (BuilderOptions.PartInstances.Num() != PartMeshes.Num())
	{
		UE_LOGF(LogProceduralVegetation, Error, "BuilderOptions.PartInstances should be equal in length to PartMeshes");
		return false;
	}

	if (SourceSkeletalMesh && BuilderOptions.PartBoneParents.Num() != PartMeshes.Num())
	{
		UE_LOGF(LogProceduralVegetation, Error, "BuilderOptions.PartBoneParents should be equal in length to PartMeshes");
		return false;
	}

	for (TObjectPtr<UMaterialInterface> MaterialInterface : GetMeshMaterials(SourceObject))
	{
		AssemblyBuilder.AddMaterialSlot(MaterialInterface);
	}

	const FString ClonePath = ResolveClonePath();

	TArray<TObjectPtr<UObject>> ClonedParts;
	ClonedParts.Reserve(PartMeshes.Num());
	for (const FSoftObjectPath& PartMeshPath : PartMeshes)
	{
		TObjectPtr<UObject> ClonedPart = CachePartMesh(PartMeshPath, ClonePath);
		if (!ClonedPart)
		{
			DeleteClonedMeshes();
			return false;
		}
		ClonedParts.Add(ClonedPart);
	}

	FStaticMeshCompilingManager::Get().FinishAllCompilation();
	FSkinnedAssetCompilingManager::Get().FinishAllCompilation();

	for (int32 PartId = 0; PartId < ClonedParts.Num(); ++PartId)
	{
		const TObjectPtr<UObject>& ClonedPart = ClonedParts[PartId];

		if (const TObjectPtr<USkeletalMesh> SkeletalClone = Cast<USkeletalMesh>(ClonedPart))
		{
			if (!SkeletalClone->GetPartial<FSkeletalMeshEngineData>().GetSkeleton() && !SetupSkeleton(SkeletalClone, ClonePath))
			{
				DeleteClonedMeshes();
				return false;
			}
		}

		const int32 PartIndex = AssemblyBuilder.FindOrAddPart(FSoftObjectPath(ClonedPart));

		TArray<int32>* PartBoneParents = nullptr;
		if (SourceSkeletalMesh)
		{
			PartBoneParents = &BuilderOptions.PartBoneParents[PartId];
		}

		const TArray<FTransform>& PartInstances = BuilderOptions.PartInstances[PartId];
		if (PartBoneParents && PartInstances.Num() != PartBoneParents->Num())
		{
			DeleteClonedMeshes();
			return false;
		}

		for (int32 InstanceIndex = 0; InstanceIndex < PartInstances.Num(); ++InstanceIndex)
		{
			const FTransform3f InstanceTransform = static_cast<FTransform3f>(PartInstances[InstanceIndex]);
			if (SourceSkeletalMesh)
			{
				FNaniteAssemblyBoneInfluence Influence;
				Influence.BoneIndex = (*PartBoneParents)[InstanceIndex];
				Influence.BoneWeight = 1.0f;
				AssemblyBuilder.AddNode(PartIndex, InstanceTransform, ENaniteAssemblyNodeTransformSpace::Local, {Influence});
			}
			else if (SourceStaticMesh)
			{
				AssemblyBuilder.AddNode(PartIndex, InstanceTransform, ENaniteAssemblyNodeTransformSpace::Local);
			}
		}

		int32 LocalMaterialIndex = 0;
		for (const TObjectPtr<UMaterialInterface>& PartMaterial : GetMeshMaterials(ClonedPart))
		{
			int32 MaterialIndex = AssemblyBuilder.GetMaterialSlots().IndexOfByPredicate(
				[&PartMaterial](const FNaniteAssemblyDataBuilder::FMaterialSlot& Slot)
					{
						return Slot.Material == PartMaterial;
					}
			);
			if (MaterialIndex == INDEX_NONE)
			{
				MaterialIndex = AssemblyBuilder.AddMaterialSlot(PartMaterial);
			}

			AssemblyBuilder.RemapPartMaterial(PartIndex, LocalMaterialIndex, MaterialIndex);
			++LocalMaterialIndex;
		}
	}

	bool bSuccess = false;
	if (SourceSkeletalMesh && AssemblyBuilder.ApplyToSkeletalMesh(*SourceSkeletalMesh))
	{
		FMeshNaniteSettings NaniteSettings = SourceSkeletalMesh->GetNaniteSettings();
		NaniteSettings.bEnabled = true;
		NaniteSettings.ShapePreservation = BuilderOptions.ShapePreservation;
		SourceSkeletalMesh->SetNaniteSettings(NaniteSettings);
		bSuccess = true;
	}
	else if (SourceStaticMesh && AssemblyBuilder.ApplyToStaticMesh(*SourceStaticMesh))
	{
		FMeshNaniteSettings NaniteSettings = SourceStaticMesh->GetNaniteSettings();
		NaniteSettings.bEnabled = true;
		NaniteSettings.ShapePreservation = BuilderOptions.ShapePreservation;
		SourceStaticMesh->SetNaniteSettings(NaniteSettings);
		bSuccess = true;
	}

	if (!bSuccess)
	{
		DeleteClonedMeshes();
		return false;
	}

	SourceObject->PostEditChange();

	if (!SaveClonedPackages())
	{
		DeleteClonedMeshes();
		return false;
	}

	return true;
}

const TArray<TObjectPtr<UPackage>>& FPVNaniteAssemblyBuilder::GetCreatedPackages()
{
	return CreatedPackages;
}

TObjectPtr<UObject> FPVNaniteAssemblyBuilder::CachePartMesh(const FSoftObjectPath& InPartPath, const FString& InClonePath)
{
	const TObjectPtr<UObject> PartObject = InPartPath.TryLoad(nullptr, static_cast<ELoadFlags>(LOAD_NoWarn | LOAD_Quiet));
	const TObjectPtr<UStaticMesh> PartStaticMesh = Cast<UStaticMesh>(PartObject);
	const TObjectPtr<USkeletalMesh> PartSkeletalMesh = PartStaticMesh ? nullptr : Cast<USkeletalMesh>(PartObject);
	if (!PartStaticMesh && !PartSkeletalMesh)
	{
		return nullptr;
	}

	// The part can stand in for its own clone only when it already is the type the clone would be, and isn't the mesh being assembled
	const bool bPartMatchesCloneType = SourceSkeletalMesh ? PartSkeletalMesh != nullptr : PartStaticMesh != nullptr;
	const bool bAllowPartPackage = bPartMatchesCloneType && PartObject != SourceObject;

	FString ClonePackagePath;
	FString CloneAssetName;
	MakeClonePackageName(
		PartObject,
		SourceSkeletalMesh ? TEXT("SKM_") : TEXT("SM_"),
		InClonePath,
		bAllowPartPackage,
		ClonePackagePath,
		CloneAssetName
	);
	const FString CloneObjectPath = FString::Printf(TEXT("%s.%s"), *ClonePackagePath, *CloneAssetName);

	if (ClonePackagePath == PartObject->GetPackage()->GetName())
	{
		if (!bAllowPartPackage)
		{
			UE_LOGF(LogProceduralVegetation, Error, "Nanite assembly part %ls cannot be cloned over itself", *InPartPath.ToString());
			return nullptr;
		}

		// The part already lives where its clone would go, so build it in place rather than cloning it onto itself
		const bool bBuilt = PartSkeletalMesh ? ApplyBuildSettingsAndBuild(PartSkeletalMesh) : ApplyBuildSettingsAndBuild(PartStaticMesh);
		if (!bBuilt)
		{
			return nullptr;
		}

		CreatedPackages.AddUnique(PartObject->GetPackage());
		return PartObject;
	}

	TObjectPtr<UObject> ClonedMesh = nullptr;
	if (SourceSkeletalMesh)
	{
		TObjectPtr<USkeletalMesh> SkeletalClone = LoadObject<USkeletalMesh>(nullptr, *CloneObjectPath, nullptr, LOAD_NoWarn | LOAD_Quiet);
		// An existing clone is only reusable when it still holds everything a freshly built clone would
		const bool bCloneUsable = SkeletalClone
			&& SkeletalClone->GetPartial<FSkeletalMeshEngineData>().GetSkeleton()
			&& SkeletalClone->GetLODNum() > 0
			&& SkeletalClone->HasMeshDescription(0)
			&& SkeletalClone->GetNaniteSettings().bEnabled;
		if (bCloneUsable && IsCloneUpToDate(PartObject, SkeletalClone))
		{
			return SkeletalClone;
		}

		const bool bReuse = SkeletalClone != nullptr;
		if (!bReuse)
		{
			const TObjectPtr<UPackage> ClonePackage = PV::Utilities::CreateAssetPackage(ClonePackagePath);
			CreatedPackages.AddUnique(ClonePackage);
			if (PartSkeletalMesh)
			{
				FObjectDuplicationParameters DuplicationParams(PartSkeletalMesh, ClonePackage);
				DuplicationParams.DestName = FName(*CloneAssetName);
				SkeletalClone = Cast<USkeletalMesh>(StaticDuplicateObjectEx(DuplicationParams));
			}
			else
			{
				SkeletalClone = NewObject<USkeletalMesh>(ClonePackage, FName(*CloneAssetName), PV::Utilities::NewObjectFlags);
			}
		}
		else
		{
			CreatedPackages.AddUnique(SkeletalClone->GetPackage());
		}
		if (!SkeletalClone)
		{
			return nullptr;
		}

		const bool bConverted = PartSkeletalMesh
			? (bReuse ? CopySkeletalMeshGeometry(SkeletalClone, PartSkeletalMesh) : true)
			: ConvertStaticMeshToSkeletalMesh(SkeletalClone, PartStaticMesh);
		if (!bConverted)
		{
			return nullptr;
		}

		if (!ApplyBuildSettingsAndBuild(SkeletalClone))
		{
			return nullptr;
		}

		ClonedMesh = SkeletalClone;
	}
	else if (SourceStaticMesh)
	{
		TObjectPtr<UStaticMesh> StaticClone = LoadObject<UStaticMesh>(nullptr, *CloneObjectPath, nullptr, LOAD_NoWarn | LOAD_Quiet);
		// An existing clone is only reusable when it still holds everything a freshly built clone would
		const bool bCloneUsable = StaticClone && StaticClone->GetPartial<FStaticMeshEditorData>().IsMeshDescriptionValid(0) && StaticClone->GetNaniteSettings().bEnabled;
		if (bCloneUsable && IsCloneUpToDate(PartObject, StaticClone))
		{
			return StaticClone;
		}

		const bool bReuse = StaticClone != nullptr;
		if (!bReuse)
		{
			const TObjectPtr<UPackage> ClonePackage = PV::Utilities::CreateAssetPackage(ClonePackagePath);
			CreatedPackages.AddUnique(ClonePackage);
			if (PartStaticMesh)
			{
				FObjectDuplicationParameters DuplicationParams(PartStaticMesh, ClonePackage);
				DuplicationParams.DestName = FName(*CloneAssetName);
				StaticClone = Cast<UStaticMesh>(StaticDuplicateObjectEx(DuplicationParams));
			}
			else
			{
				StaticClone = NewObject<UStaticMesh>(ClonePackage, FName(*CloneAssetName), PV::Utilities::NewObjectFlags);
			}
		}
		else
		{
			CreatedPackages.AddUnique(StaticClone->GetPackage());
		}
		if (!StaticClone)
		{
			return nullptr;
		}

		const bool bConverted = PartSkeletalMesh
			? ConvertSkeletalMeshToStaticMesh(StaticClone, PartSkeletalMesh)
			: (bReuse ? CopyStaticMeshGeometry(StaticClone, PartStaticMesh) : true);
		if (!bConverted)
		{
			return nullptr;
		}

		if (!ApplyBuildSettingsAndBuild(StaticClone))
		{
			return nullptr;
		}

		ClonedMesh = StaticClone;
	}

	if (ClonedMesh)
	{
		ClonedMesh->GetPackage()->GetMetaData().SetValue(ClonedMesh, PVSourcePartKey, *PartObject->GetPackage()->GetName());
	}

	return ClonedMesh;
}

bool FPVNaniteAssemblyBuilder::SetupSkeleton(const TObjectPtr<USkeletalMesh> InMesh, const FString& InClonePath)
{
	if (!InMesh)
	{
		return false;
	}

	FString SkeletonAssetName = FPackageName::GetShortName(InMesh->GetPackage()->GetName());
	SkeletonAssetName.RemoveFromStart(TEXT("SKM_"));
	SkeletonAssetName = TEXT("SK_") + SkeletonAssetName;
	const FString SkeletonPackagePath = FPaths::Combine(InClonePath, SkeletonAssetName);
	const FString SkeletonObjectPath = FString::Printf(TEXT("%s.%s"), *SkeletonPackagePath, *SkeletonAssetName);

	TObjectPtr<USkeleton> Skeleton = LoadObject<USkeleton>(nullptr, *SkeletonObjectPath, nullptr, LOAD_NoWarn | LOAD_Quiet);
	if (!Skeleton)
	{
		const TObjectPtr<UPackage> SkeletonPackage = PV::Utilities::CreateAssetPackage(SkeletonPackagePath);
		Skeleton = NewObject<USkeleton>(SkeletonPackage, FName(*SkeletonAssetName), PV::Utilities::NewObjectFlags);
	}

	CreatedPackages.AddUnique(Skeleton->GetPackage());

	if (!Skeleton->MergeAllBonesToBoneTree(InMesh, false))
	{
		return false;
	}
	InMesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Skeleton);
	return true;
}

bool FPVNaniteAssemblyBuilder::ApplyBuildSettingsAndBuild(const TObjectPtr<UStaticMesh> InMesh)
{
	if (!InMesh || !InMesh->GetPartial<FStaticMeshEditorData>().IsSourceModelValid(0))
	{
		return false;
	}

	FMeshBuildSettings BuildSettings;
	BuildSettings.bRecomputeNormals = false;
	BuildSettings.bRecomputeTangents = false;
	InMesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings = BuildSettings;

	FMeshNaniteSettings NaniteSettings;
	NaniteSettings.bEnabled = true;
	NaniteSettings.ShapePreservation = BuilderOptions.ShapePreservation;
	InMesh->SetNaniteSettings(NaniteSettings);

	InMesh->Build(true);
	return true;
}

bool FPVNaniteAssemblyBuilder::ApplyBuildSettingsAndBuild(const TObjectPtr<USkeletalMesh> InMesh)
{
	if (!InMesh || !InMesh->IsSourceModelValid(0))
	{
		return false;
	}

	if (FSkeletalMeshLODInfo* LODInfo = InMesh->GetLODInfo(0))
	{
		FSkeletalMeshBuildSettings BuildSettings;
		BuildSettings.bRecomputeNormals = false;
		BuildSettings.bRecomputeTangents = false;
		BuildSettings.BoneInfluenceLimit = 1;
		BuildSettings.bOptimizeForInstancing = true;
		LODInfo->BuildSettings = BuildSettings;
	}

	FMeshNaniteSettings NaniteSettings;
	NaniteSettings.bEnabled = true;
	NaniteSettings.ShapePreservation = BuilderOptions.ShapePreservation;
	InMesh->SetNaniteSettings(NaniteSettings);

	InMesh->Build();
	return true;
}

FString FPVNaniteAssemblyBuilder::ResolveClonePath() const
{
	if (!BuilderOptions.ClonePath.IsEmpty())
	{
		return BuilderOptions.ClonePath;
	}

	const FString SourcePackagePath = SourceObject->GetPackage()->GetName();
	return SourcePackagePath + "_NaniteParts";
}

bool FPVNaniteAssemblyBuilder::SaveClonedPackages()
{
	bool bAllSaved = true;
	for (const TObjectPtr<UPackage>& ClonePackage : CreatedPackages)
	{
		if (!ClonePackage)
		{
			continue;
		}

		ClonePackage->MarkPackageDirty();

		const FString PackageFileName = FPackageName::LongPackageNameToFilename(
			ClonePackage->GetName(), FPackageName::GetAssetPackageExtension());

		FSavePackageArgs SaveArgs;
		SaveArgs.TopLevelFlags = RF_Public | RF_Standalone;
		if (!UPackage::SavePackage(ClonePackage, ClonePackage->FindAssetInPackage(), *PackageFileName, SaveArgs))
		{
			bAllSaved = false;
		}
	}
	return bAllSaved;
}

void FPVNaniteAssemblyBuilder::DeleteClonedMeshes()
{
	for (const TObjectPtr<UPackage>& ClonePackage : CreatedPackages)
	{
		if (ClonePackage && ClonePackage->HasAnyPackageFlags(PKG_NewlyCreated))
		{
			PV::Utilities::DeletePackage(ClonePackage);
		}
	}
	CreatedPackages.Empty();
}

bool FPVNaniteAssemblyBuilder::ConvertStaticMeshToSkeletalMesh(
	const TObjectPtr<USkeletalMesh> OutSkeletalMesh,
	const TObjectPtr<UStaticMesh> InStaticMesh,
	const int32 LODIndex
)
{
	if (!OutSkeletalMesh || !InStaticMesh || !InStaticMesh->GetPartial<FStaticMeshEditorData>().IsMeshDescriptionValid(LODIndex))
	{
		return false;
	}

	FMeshDescription MeshDesc;
	const bool bUseHiRes = LODIndex == 0 && InStaticMesh->IsNaniteEnabled() && InStaticMesh->GetPartial<FStaticMeshEditorData>().IsHiResMeshDescriptionValid();
	if (bUseHiRes && !InStaticMesh->GetPartial<FStaticMeshEditorData>().CloneHiResMeshDescription(MeshDesc))
	{
		return false;
	}
	if (!bUseHiRes && !InStaticMesh->GetPartial<FStaticMeshEditorData>().CloneMeshDescription(LODIndex, MeshDesc))
	{
		return false;
	}

	FSkeletalMeshAttributes Attributes(MeshDesc);
	Attributes.Register(true);

	const FName RootBoneName(TEXT("Root"));
	const FBoneID RootBoneID = Attributes.CreateBone();
	Attributes.GetBoneNames().Set(RootBoneID, RootBoneName);
	Attributes.GetBoneParentIndices().Set(RootBoneID, INDEX_NONE);
	Attributes.GetBonePoses().Set(RootBoneID, FTransform::Identity);

	FSkinWeightsVertexAttributesRef SkinWeights = Attributes.GetVertexSkinWeights();
	const UE::AnimationCore::FBoneWeight RootInfluence(0, 1.0f);
	const TArray<UE::AnimationCore::FBoneWeight, TInlineAllocator<1>> Influences{RootInfluence};
	for (const FVertexID VertexID : MeshDesc.Vertices().GetElementIDs())
	{
		SkinWeights.Set(VertexID, Influences);
	}

	FReferenceSkeleton RefSkeleton;
	{
		FReferenceSkeletonModifier Modifier(RefSkeleton, nullptr);
		Modifier.Add(FMeshBoneInfo(RootBoneName, RootBoneName.ToString(), INDEX_NONE), FTransform::Identity);
	}
	OutSkeletalMesh->SetRefSkeleton(RefSkeleton);
	OutSkeletalMesh->CalculateInvRefMatrices();

	if (OutSkeletalMesh->GetNumSourceModels() == 0)
	{
		OutSkeletalMesh->SetNumSourceModels(1);
	}
	if (OutSkeletalMesh->GetLODInfo(0) == nullptr)
	{
		OutSkeletalMesh->AddLODInfo();
	}
	OutSkeletalMesh->GetImportedModel()->LODModels.Empty();
	
	OutSkeletalMesh->CreateMeshDescription(0, MoveTemp(MeshDesc));
	OutSkeletalMesh->GetImportedModel()->LODModels.Add(new FSkeletalMeshLODModel);
	OutSkeletalMesh->CommitMeshDescription(0);

	OutSkeletalMesh->GetMaterials().Reset();
	for (const FStaticMaterial& StaticMaterial : InStaticMesh->GetStaticMaterials())
	{
		FSkeletalMaterial SkeletalMaterial(StaticMaterial.MaterialInterface, true, false, StaticMaterial.MaterialSlotName);
		OutSkeletalMesh->GetMaterials().Add(SkeletalMaterial);
	}

	return true;
}

bool FPVNaniteAssemblyBuilder::ConvertSkeletalMeshToStaticMesh(
	const TObjectPtr<UStaticMesh> OutStaticMesh,
	const TObjectPtr<USkeletalMesh> InSkeletalMesh,
	const int32 LODIndex
)
{
	if (!OutStaticMesh || !InSkeletalMesh || !InSkeletalMesh->HasMeshDescription(LODIndex))
	{
		return false;
	}

	FMeshDescription MeshDesc;
	if (!InSkeletalMesh->CloneMeshDescription(LODIndex, MeshDesc))
	{
		return false;
	}

	if (!OutStaticMesh->AreRenderingResourcesInitialized())
	{
		OutStaticMesh->InitResources();
	}
	OutStaticMesh->SetLightingGuid();

	if (OutStaticMesh->GetPartial<FStaticMeshEditorData>().GetNumSourceModels() == 0)
	{
		OutStaticMesh->GetPartial<FStaticMeshEditorData>().SetNumSourceModels(1);
	}
	OutStaticMesh->GetPartial<FStaticMeshEditorData>().CreateMeshDescription(0, MoveTemp(MeshDesc));
	OutStaticMesh->GetPartial<FStaticMeshEditorData>().CommitMeshDescription(0);

	OutStaticMesh->GetStaticMaterials().Reset();
	for (const FSkeletalMaterial& SkeletalMaterial : InSkeletalMesh->GetMaterials())
	{
		const FStaticMaterial StaticMaterial(SkeletalMaterial.MaterialInterface, SkeletalMaterial.MaterialSlotName);
		OutStaticMesh->GetStaticMaterials().Add(StaticMaterial);
	}

	return true;
}

bool FPVNaniteAssemblyBuilder::CopyStaticMeshGeometry(
	const TObjectPtr<UStaticMesh> OutMesh,
	const TObjectPtr<UStaticMesh> InMesh,
	const int32 LODIndex
)
{
	if (!OutMesh || !InMesh || !InMesh->GetPartial<FStaticMeshEditorData>().IsMeshDescriptionValid(LODIndex))
	{
		return false;
	}

	FMeshDescription MeshDesc;
	const bool bUseHiRes = LODIndex == 0 && InMesh->IsNaniteEnabled() && InMesh->GetPartial<FStaticMeshEditorData>().IsHiResMeshDescriptionValid();
	if (bUseHiRes && !InMesh->GetPartial<FStaticMeshEditorData>().CloneHiResMeshDescription(MeshDesc))
	{
		return false;
	}
	if (!bUseHiRes && !InMesh->GetPartial<FStaticMeshEditorData>().CloneMeshDescription(LODIndex, MeshDesc))
	{
		return false;
	}

	if (OutMesh->GetPartial<FStaticMeshEditorData>().GetNumSourceModels() == 0)
	{
		OutMesh->GetPartial<FStaticMeshEditorData>().SetNumSourceModels(1);
	}
	OutMesh->GetPartial<FStaticMeshEditorData>().CreateMeshDescription(0, MoveTemp(MeshDesc));
	OutMesh->GetPartial<FStaticMeshEditorData>().CommitMeshDescription(0);

	OutMesh->GetStaticMaterials() = InMesh->GetStaticMaterials();
	return true;
}

bool FPVNaniteAssemblyBuilder::CopySkeletalMeshGeometry(
	const TObjectPtr<USkeletalMesh> OutMesh,
	const TObjectPtr<USkeletalMesh> InMesh,
	const int32 LODIndex
)
{
	if (!OutMesh || !InMesh || !InMesh->HasMeshDescription(LODIndex))
	{
		return false;
	}

	FMeshDescription MeshDesc;
	if (!InMesh->CloneMeshDescription(LODIndex, MeshDesc))
	{
		return false;
	}

	if (OutMesh->GetNumSourceModels() == 0)
	{
		OutMesh->SetNumSourceModels(1);
	}
	if (OutMesh->GetLODInfo(0) == nullptr)
	{
		OutMesh->AddLODInfo();
	}
	OutMesh->CreateMeshDescription(0, MoveTemp(MeshDesc));
	OutMesh->CommitMeshDescription(0);

	OutMesh->GetMaterials() = InMesh->GetMaterials();
	return true;
}

void FPVNaniteAssemblyBuilder::MakeClonePackageName(
	const TObjectPtr<UObject>& InPartObject,
	const FString& InPrefix,
	const FString& InClonePath,
	const bool bInAllowPartPackage,
	FString& OutPackagePath,
	FString& OutAssetName
)
{
	// Key off the loaded object so parts reached through a redirector share one clone
	const FSoftObjectPath PartPath(InPartObject);
	if (const FString* ExistingName = CloneAssetNamesByPath.Find(PartPath))
	{
		OutAssetName = *ExistingName;
		OutPackagePath = FPaths::Combine(InClonePath, OutAssetName);
		return;
	}

	const FString PartPackageName = InPartObject->GetPackage()->GetName();

	// A part may already be named for the mesh type it was authored as, which won't match the type it gets cloned to
	FString PartAssetName = FPackageName::GetShortName(PartPackageName);
	if (!PartAssetName.RemoveFromStart(TEXT("SKM_")))
	{
		PartAssetName.RemoveFromStart(TEXT("SM_"));
	}

	const FString BaseName = InPrefix + PartAssetName;

	OutAssetName = BaseName;
	OutPackagePath = FPaths::Combine(InClonePath, OutAssetName);

	// Only hand back the part's own package when the caller is able to use the part in place
	for (int32 Suffix = 1; UsedCloneAssetNames.Contains(OutAssetName) || (!bInAllowPartPackage && OutPackagePath == PartPackageName); ++Suffix)
	{
		OutAssetName = FString::Printf(TEXT("%s_%d"), *BaseName, Suffix);
		OutPackagePath = FPaths::Combine(InClonePath, OutAssetName);
	}

	UsedCloneAssetNames.Add(OutAssetName);
	CloneAssetNamesByPath.Add(PartPath, OutAssetName);
}

bool FPVNaniteAssemblyBuilder::IsCloneUpToDate(const TObjectPtr<UObject>& InPartObject, const TObjectPtr<UObject>& InCloneObject)
{
	const UPackage* PartPackage = InPartObject->GetPackage();
	UPackage* ClonePackage = InCloneObject->GetPackage();
	if (PartPackage->IsDirty())
	{
		return false;
	}

	// A clone name can be handed to a different part between runs, so only trust a clone that recorded this part as its source
	const FString* SourcePart = ClonePackage->GetMetaData().FindValue(InCloneObject, PVSourcePartKey);
	if (!SourcePart || *SourcePart != PartPackage->GetName())
	{
		return false;
	}

	// Both assets must be on disk for their timestamps to mean anything
	FString PartFileName;
	FString CloneFileName;
	if (!FPackageName::DoesPackageExist(PartPackage->GetName(), &PartFileName)
		|| !FPackageName::DoesPackageExist(ClonePackage->GetName(), &CloneFileName))
	{
		return false;
	}

	const FFileStatData PartStat = IFileManager::Get().GetStatData(*PartFileName);
	const FFileStatData CloneStat = IFileManager::Get().GetStatData(*CloneFileName);
	if (!PartStat.bIsValid || !CloneStat.bIsValid)
	{
		return false;
	}

	return CloneStat.ModificationTime >= PartStat.ModificationTime;
}

TArray<TObjectPtr<UMaterialInterface>> FPVNaniteAssemblyBuilder::GetMeshMaterials(const TObjectPtr<UObject>& InMesh)
{
	TArray<TObjectPtr<UMaterialInterface>> Materials;
	if (const TObjectPtr<UStaticMesh> StaticMesh = Cast<UStaticMesh>(InMesh))
	{
		for (const FStaticMaterial& Material : StaticMesh->GetStaticMaterials())
		{
			Materials.Add(Material.MaterialInterface);
		}
	}
	else if (const TObjectPtr<USkeletalMesh> SkeletalMesh = Cast<USkeletalMesh>(InMesh))
	{
		for (const FSkeletalMaterial& Material : SkeletalMesh->GetMaterials())
		{
			Materials.Add(Material.MaterialInterface);
		}
	}
	return Materials;
}

#endif // WITH_EDITOR
