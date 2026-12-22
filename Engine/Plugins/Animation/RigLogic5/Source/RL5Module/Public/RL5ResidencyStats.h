// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "DNA3Asset.h"
#include "Misc/Optional.h"
#include "UObject/ObjectMacros.h"

#include "RL5ResidencyStats.generated.h"

// rl5::UnitRepresentation, enumerator for enumerator: what the rigs of a residency are made from.
UENUM(BlueprintType)
enum class ERL5UnitRepresentation : uint8
{
	Compiled,
	Source,
};

// What a DNA3 asset's rig holds now, as a.RigLogic5.ListResidencies prints it.
USTRUCT(BlueprintType)
struct FRL5ResidencyStats
{
	GENERATED_BODY()

	// The residency's name, the asset's path: a virtual path where a script reads it.
	UPROPERTY(BlueprintReadOnly, Category = "RigLogic 5")
	FString AssetPath;

	// The policies the residency was made with, held for its life.
	UPROPERTY(BlueprintReadOnly, Category = "RigLogic 5")
	EDNA3ResidencyPolicy ResidencyPolicy = FDNA3AssetSettings().ResidencyPolicy;

	UPROPERTY(BlueprintReadOnly, Category = "RigLogic 5")
	EDNA3EvictionPolicy EvictionPolicy = FDNA3AssetSettings().EvictionPolicy;

	UPROPERTY(BlueprintReadOnly, Category = "RigLogic 5")
	ERL5UnitRepresentation Representation = ERL5UnitRepresentation::Compiled;

	// The minimum mesh LOD, the finest, a node reported in use within the eviction delay; INDEX_NONE where none is.
	UPROPERTY(BlueprintReadOnly, Category = "RigLogic 5")
	int32 MinMeshLODInUse = INDEX_NONE;

	// The finest rig LOD the rig evaluates; INDEX_NONE where no rig stands.
	UPROPERTY(BlueprintReadOnly, Category = "RigLogic 5")
	int32 FirstResidentRigLOD = INDEX_NONE;

	UPROPERTY(BlueprintReadOnly, Category = "RigLogic 5")
	int32 NumRigLODs = 0;

	UPROPERTY(BlueprintReadOnly, Category = "RigLogic 5")
	bool bTaskInFlight = false;

	UPROPERTY(BlueprintReadOnly, Category = "RigLogic 5")
	bool bFetchInFlight = false;

	// Taken out of the asset's place: the residency ends once nothing needs what it holds.
	UPROPERTY(BlueprintReadOnly, Category = "RigLogic 5")
	bool bPendingRelease = false;
};

namespace UE::RL5Module
{
	// Unset where the asset has no residency. Game thread.
	RL5MODULE_API TOptional<FRL5ResidencyStats> GetResidencyStats(const UDNA3Asset& Asset);
}
