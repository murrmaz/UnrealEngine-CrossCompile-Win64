// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "HAL/Platform.h"

class FStaticMeshLODGroup;
class FStaticMeshNaniteBuildData;
class ITargetPlatform;
class UStaticMesh;
struct FStaticMeshBuildOutputs;
namespace UE::DerivedData { struct FCacheKey; }

/** What a mesh builder needs to build the render data of a static mesh for one target platform. */
struct FStaticMeshBuildParameters
{
	FStaticMeshBuildParameters(UStaticMesh* InStaticMesh, const ITargetPlatform* InTargetPlatform, const FStaticMeshLODGroup& InLODGroup)
		: StaticMesh(InStaticMesh)
		, TargetPlatform(InTargetPlatform)
		, LODGroup(InLODGroup)
	{}

	UStaticMesh* StaticMesh;
	const ITargetPlatform* TargetPlatform;
	const FStaticMeshLODGroup& LODGroup;

#if WITH_EDITOR
	/** Receives the outputs that the build hands back to the mesh; null when the caller doesn't take them. */
	FStaticMeshBuildOutputs* BuildOutputs = nullptr;

	/** Receives the build output of the Nanite data: its cache state, size estimates and byte breakdown; null when the caller doesn't take it. */
	FStaticMeshNaniteBuildData* NaniteBuildData = nullptr;

	/**
	 * The key of the mesh's Nanite build record in the derived data cache, which the build reads before it builds Nanite data
	 * and writes after. Null when the mesh has no record for this platform, or the caller doesn't use the record.
	 */
	const UE::DerivedData::FCacheKey* NaniteMeshCacheKey = nullptr;
#endif
};
