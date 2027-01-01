// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ChaosClothAsset/ClothAssetToolset.h"

#include "ChaosClothAsset/ClothAsset.h"
#include "ChaosClothAsset/ClothAssetBase.h"
#include "ChaosClothAsset/ClothAssetSKMClothingAsset.h"
#include "ChaosClothAsset/LegacyClothingConverter.h"
#include "ClothCollisionData.h"
#include "ClothingAsset.h"
#include "ClothingAssetBase.h"
#include "ClothingAssetFactoryInterface.h"
#include "ClothingSimulationInstance.h"
#include "ClothingSimulationInterface.h"
#include "ClothingSystemEditorInterfaceModule.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/Engine.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "Kismet/KismetSystemLibrary.h"
#include "Modules/ModuleManager.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshModel.h"
#include "ScopedTransaction.h"
#include "SkeletalMeshClothingSystemUtilities.h"
#include "SkeletalMeshEngineData.h"
#include "SkeletalMeshTypes.h"
#include "ToolsetRegistry/ToolsetLibrary.h"
#include "UObject/IsSavingPackageIgnoreScope.h"
#include "UObject/SoftObjectPath.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectIterator.h"

namespace UE::ClothAssetToolset::Private
{
void RaiseError(const FString& Message)
{
	UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("ClothAssetToolset: %s"), *Message));
}

// Loading is fatal during a package write or while garbage collection holds the object hash lock. During a write an already
// loaded mesh is still read, as reading does not modify it; anything else raises a retryable error.
const USkeletalMesh* ResolveSkeletalMeshSafe(const FString& SkeletalMeshPath, bool& bOutRetryableError)
{
	bOutRetryableError = false;
	const FSoftObjectPath ObjectPath(SkeletalMeshPath);
	if (UE::IsFindObjectAllowed())
	{
		return Cast<USkeletalMesh>(ObjectPath.TryLoad());
	}

	const bool bIsSavingPackage = UE::IsSavingPackage();
	const USkeletalMesh* Mesh = nullptr;
	if (bIsSavingPackage)
	{
		UE::FIsSavingPackageIgnoreScope IsSavingPackageIgnoreScope;
		// ResolveObject never loads; the find stays illegal while garbage collection holds the object hash lock.
		if (UE::IsFindObjectAllowed())
		{
			Mesh = Cast<USkeletalMesh>(ObjectPath.ResolveObject());
		}
	}
	// Reading a mesh that is still compiling finishes its compilation, whose PostCompilation broadcasts property changes to
	// listeners that find objects. A mesh that is still loading has incomplete clothing data.
	if (Mesh && !Mesh->IsCompiling() && !Mesh->HasAnyFlags(RF_NeedLoad | RF_NeedPostLoad | RF_NeedPostLoadSubobjects | RF_WillBeLoaded))
	{
		return Mesh;
	}
	bOutRetryableError = true;
	RaiseError(FString::Printf(TEXT("The skeletal mesh '%s' cannot be read while %s"), *SkeletalMeshPath,
		bIsSavingPackage ? TEXT("a package is saving; retry when the save finishes") : TEXT("garbage collection is running; retry when it finishes")));
	return nullptr;
}
}


TArray<FString> UChaosClothAssetToolset::CreateClothingAsset(
	const FString& SkeletalMeshPath, const FString& ChaosClothAssetPath)
{
	using namespace UE::ClothAssetToolset::Private;

	TArray<FString> Result;

	USkeletalMesh* Mesh = Cast<USkeletalMesh>(FSoftObjectPath(SkeletalMeshPath).TryLoad());
	if (!Mesh)
	{
		RaiseError(FString::Printf(TEXT("Failed to load skeletal mesh '%s'"), *SkeletalMeshPath));
		return Result;
	}

	UChaosClothAssetBase* ClothAsset = Cast<UChaosClothAssetBase>(FSoftObjectPath(ChaosClothAssetPath).TryLoad());
	if (!ClothAsset)
	{
		RaiseError(FString::Printf(TEXT("Failed to load ChaosClothAsset '%s'"), *ChaosClothAssetPath));
		return Result;
	}

	FClothingSystemEditorInterfaceModule& ClothingEditorModule =
		FModuleManager::LoadModuleChecked<FClothingSystemEditorInterfaceModule>("ClothingSystemEditorInterface");

	UClothingAssetFactoryBase* Factory = nullptr;
	for (UClothingAssetFactoryBase* Candidate : ClothingEditorModule.GetClothingAssetFactories())
	{
		if (Candidate && Candidate->GetSupportedSourceAssetType() == UChaosClothAssetBase::StaticClass())
		{
			Factory = Candidate;
			break;
		}
	}

	if (!Factory)
	{
		RaiseError(TEXT("No clothing asset factory found that supports UChaosClothAssetBase."));
		return Result;
	}

	FScopedTransaction Transaction(
		NSLOCTEXT("ChaosClothAssetToolset", "CreateClothingAsset", "Create ChaosCloth Asset"));
	Mesh->Modify();

	TArray<UClothingAssetBase*> CreatedAssets = Factory->CreateFromSourceAsset(Mesh, ClothAsset);
	if (CreatedAssets.IsEmpty())
	{
		RaiseError(TEXT("Factory returned no clothing assets."));
		return Result;
	}

	Result.Reserve(CreatedAssets.Num());
	FSkeletalMeshEngineData& EngineData = Mesh->GetPartial<FSkeletalMeshEngineData>();
	for (UClothingAssetBase* Asset : CreatedAssets)
	{
		if (Asset)
		{
			EngineData.AddClothingAsset(Asset);
			Result.Add(Asset->GetName());
		}
	}

	return Result;
}

bool UChaosClothAssetToolset::AssignClothingToSection(
	const FString& SkeletalMeshPath, const FString& ClothingAssetName, int32 LodIndex, int32 SectionIndex, int32 ClothingLodIndex)
{
	using namespace UE::ClothAssetToolset::Private;
	USkeletalMesh* Mesh = Cast<USkeletalMesh>(FSoftObjectPath(SkeletalMeshPath).TryLoad());
	if (!Mesh)
	{
		RaiseError(FString::Printf(TEXT("Failed to load skeletal mesh '%s'"), *SkeletalMeshPath));
		return false;
	}

	UClothingAssetBase* Asset = nullptr;
	for (UClothingAssetBase* Candidate : Mesh->GetPartial<FSkeletalMeshEngineData>().GetMeshClothingAssets())
	{
		if (Candidate && Candidate->GetName() == ClothingAssetName)
		{
			Asset = Candidate;
			break;
		}
	}

	if (!Asset)
	{
		RaiseError(FString::Printf(TEXT("No clothing asset found with name '%s'"), *ClothingAssetName));
		return false;
	}
	FString ErrorMessage;
	const bool bSuccess = FSkeletalMeshClothingSystemUtilities::AssignClothingToSection(Mesh, Asset, LodIndex, SectionIndex, ClothingLodIndex, &ErrorMessage);
	if (!bSuccess && !ErrorMessage.IsEmpty())
	{
		RaiseError(ErrorMessage);
	}
	return bSuccess;
}

bool UChaosClothAssetToolset::RemoveClothingFromSection(
	const FString& SkeletalMeshPath, int32 LodIndex, int32 SectionIndex)
{
	using namespace UE::ClothAssetToolset::Private;
	USkeletalMesh* Mesh = Cast<USkeletalMesh>(FSoftObjectPath(SkeletalMeshPath).TryLoad());
	FString ErrorMessage;
	const bool bSuccess = FSkeletalMeshClothingSystemUtilities::RemoveClothingFromSection(Mesh, LodIndex, SectionIndex, &ErrorMessage);
	if (!bSuccess && !ErrorMessage.IsEmpty())
	{
		RaiseError(ErrorMessage);
	}
	return bSuccess;
}

TArray<FClothingAssetInfo> UChaosClothAssetToolset::ListClothingAssets(const FString& SkeletalMeshPath)
{
	TArray<FClothingAssetInfo> Result;

	using namespace UE::ClothAssetToolset::Private;

	bool bRetryableError = false;
	const USkeletalMesh* Mesh = ResolveSkeletalMeshSafe(SkeletalMeshPath, bRetryableError);
	if (!Mesh)
	{
		return Result;
	}

	for (const UClothingAssetBase* Asset : Mesh->GetPartial<FSkeletalMeshEngineData>().GetMeshClothingAssets())
	{
		if (Asset)
		{
			FClothingAssetInfo& Info = Result.AddDefaulted_GetRef();
			Info.AssetName = Asset->GetName();
			if (const UClothingAssetCommon* AssetCommon = Cast<UClothingAssetCommon>(Asset))
			{
				Info.bRequiresMatchingLodIndex = false;
				PRAGMA_DISABLE_DEPRECATION_WARNINGS
				Info.NumClothingLods = AssetCommon->GetNumLods();
				PRAGMA_ENABLE_DEPRECATION_WARNINGS
			}
		}
	}

	return Result;
}

FString UChaosClothAssetToolset::GetSectionClothing(
	const FString& SkeletalMeshPath, int32 LodIndex, int32 SectionIndex)
{
	using namespace UE::ClothAssetToolset::Private;

	FString Result;
	bool bRetryableError = false;
	const USkeletalMesh* Mesh = ResolveSkeletalMeshSafe(SkeletalMeshPath, bRetryableError);
	if (!Mesh)
	{
		if (bRetryableError)
		{
			return Result;
		}
		RaiseError(FString::Printf(TEXT("Failed to load skeletal mesh '%s'"), *SkeletalMeshPath));
		return Result;
	}

	if (const UClothingAssetBase* Asset = Mesh->GetPartial<FSkeletalMeshEngineData>().GetSectionClothingAsset(LodIndex, SectionIndex))
	{
		Result = Asset->GetName();
	}
	return Result;
}

FString UChaosClothAssetToolset::ConvertClothingAssetCommonToChaosClothAsset(
	const FString& SkeletalMeshPath,
	const FString& ClothingAssetName,
	const FString& OutputPackagePath,
	const FString& AssetName)
{
	using namespace UE::ClothAssetToolset::Private;

	const USkeletalMesh* const Mesh = Cast<USkeletalMesh>(FSoftObjectPath(SkeletalMeshPath).TryLoad());
	if (!Mesh)
	{
		RaiseError(FString::Printf(TEXT("Failed to load skeletal mesh '%s'"), *SkeletalMeshPath));
		return FString();
	}

	const UClothingAssetCommon* SourceAsset = nullptr;
	for (const UClothingAssetBase* Candidate : Mesh->GetPartial<FSkeletalMeshEngineData>().GetMeshClothingAssets())
	{
		if (Candidate && Candidate->GetName() == ClothingAssetName)
		{
			if (Candidate->IsA<UChaosClothAssetBase>())
			{
				RaiseError(FString::Printf(
					TEXT("Clothing asset '%s' is already a UChaosClothAsset-derived type; nothing to convert."),
					*ClothingAssetName));
				return FString();
			}
			SourceAsset = Cast<UClothingAssetCommon>(Candidate);
			break;
		}
	}

	if (!SourceAsset)
	{
		RaiseError(FString::Printf(
			TEXT("No legacy UClothingAssetCommon named '%s' found on '%s'."),
			*ClothingAssetName, *SkeletalMeshPath));
		return FString();
	}

	if (OutputPackagePath.IsEmpty())
	{
		RaiseError(TEXT("OutputPackagePath must not be empty."));
		return FString();
	}

	if (!UToolsetLibrary::ValidateAssetPath(OutputPackagePath))
	{
		return FString();
	}

	const UE::Chaos::ClothAsset::FLegacyClothingConverterResult Result =
		UE::Chaos::ClothAsset::FLegacyClothingConverter::Convert(SourceAsset, OutputPackagePath, AssetName);

	if (!Result.CreatedAsset)
	{
		RaiseError(Result.ErrorText.IsEmpty()
			? TEXT("Conversion failed for unknown reasons.")
			: Result.ErrorText.ToString());
		return FString();
	}

	return Result.CreatedAssetPath;
}

TArray<FClothSimulationLiveStats> UChaosClothAssetToolset::GetLiveClothSimulationStats()
{
	TArray<FClothSimulationLiveStats> Result;

	if (!GEngine)
	{
		return Result;
	}

	TSet<const UWorld*> PIEWorlds;
	for (const FWorldContext& Context : GEngine->GetWorldContexts())
	{
		if (Context.WorldType == EWorldType::PIE && Context.World())
		{
			PIEWorlds.Add(Context.World());
		}
	}

	if (PIEWorlds.IsEmpty())
	{
		return Result;
	}

	for (TObjectIterator<USkeletalMeshComponent> ComponentIt; ComponentIt; ++ComponentIt)
	{
		const USkeletalMeshComponent* Component = *ComponentIt;
		if (!Component)
		{
			continue;
		}

		// Also filters out class default objects and other templates, whose GetWorld() is null and so
		// can never match a PIE world.
		const UWorld* World = Component->GetWorld();
		if (!PIEWorlds.Contains(World))
		{
			continue;
		}

		for (const FClothingSimulationInstance& Instance : Component->GetClothingSimulationInstances())
		{
			const IClothingSimulationInterface* Simulation = Instance.GetClothingSimulation();
			if (!Simulation)
			{
				continue;
			}

			FClothSimulationLiveStats& Stats = Result.AddDefaulted_GetRef();
			Stats.WorldName = World->GetName();
			Stats.ActorName = Component->GetOwner() ? Component->GetOwner()->GetName() : FString();
			Stats.ComponentName = Component->GetName();
			Stats.SkeletalMeshName = Component->GetSkeletalMeshAsset() ? Component->GetSkeletalMeshAsset()->GetName() : FString();
			Stats.NumCloths = Simulation->GetNumCloths();
			Stats.NumDynamicParticles = Simulation->GetNumDynamicParticles();
			Stats.NumKinematicParticles = Simulation->GetNumKinematicParticles();
			Stats.NumIterations = Simulation->GetNumIterations();
			Stats.NumSubsteps = Simulation->GetNumSubsteps();

			const FClothCollisionCounts ColliderCounts = Simulation->GetColliderCounts();
			Stats.bCollidersSupported = ColliderCounts.bIsSupported;
			Stats.NumColliderSpheres = ColliderCounts.NumSpheres;
			Stats.NumColliderSphereConnections = ColliderCounts.NumSphereConnections;
			Stats.NumColliderConvexes = ColliderCounts.NumConvexes;
			Stats.NumColliderBoxes = ColliderCounts.NumBoxes;
			Stats.NumColliderExtrudedTaperedCapsules = ColliderCounts.NumExtrudedTaperedCapsules;
		}
	}

	return Result;
}

bool UChaosClothAssetToolset::IsToolsetHidden_Implementation(const TScriptInterface<IToolsetPermissionProvider>& Provider) const
{
	return Provider->IsRestricted();
}
