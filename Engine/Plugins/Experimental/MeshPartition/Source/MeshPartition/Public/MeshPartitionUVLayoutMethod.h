// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "UObject/ObjectMacros.h"

#include "MeshPartitionUVLayoutMethod.generated.h"

namespace UE::MeshPartition
{

UENUM()
enum class EChannelCollectionUVLayoutMethod : uint8
{
	// Box projection chosen per patch of connected triangles. Merges small patches into neighbors and splits self-overlapping islands.
	FastBoxProject			= 1		UMETA(DisplayName = "Fast Box Project"),
	// A reference box-projection implementation.
	ReferenceBoxProject		= 2,
	// Volumetric UVs, volume encoded or solved as a jointly optimized lattice embedding. Experimental.
	VolumeEncoded			= 3		UMETA(DisplayName = "Volumetric (Experimental)"),
	// Project all triangles onto a single plane.
	PlaneProject			= 4		UMETA(DisplayName = "Plane Project"),
	// Use the input mesh's source UVs as-is. Falls back to box projection for procedurally-added triangles or if source UVs are absent.
	KeepSource				= 5		UMETA(DisplayName = "Keep Source"),
};

// Source of the projection-plane normal for the PlaneProject UV layout method.
UENUM()
enum class EPlaneProjectionNormalSource : uint8
{
	// Use the area-weighted average of the section's triangle normals.
	AverageNormal,
	// Use a fixed normal supplied by the asset.
	FixedPlane,
};

} // namespace UE::MeshPartition
