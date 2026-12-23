// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Containers/IndirectArray.h"
#include "Modules/ModuleInterface.h"
#include "Modules/ModuleManager.h"
#include "Components.h"
#include "Engine/NaniteAssemblyData.h"
#include "Nanite/NaniteMeshDataSection.h"
#include "Rendering/NaniteResourceData.h"
#include "Math/Bounds.h"

struct FMeshBuildVertexView;
struct FMeshNaniteSettings;

namespace Nanite
{

const int32 MaxSectionArraySize = 64;

struct FResources;
struct FIntermediateResources;
struct FNaniteMeshDataStats;
using FAssemblyPartResourceRef = TSharedPtr<FIntermediateResources>;
using FMaterialRemapTable = TStaticArray<uint32, MaxSectionArraySize>;

struct FInputAssemblyData
{
	struct FBuiltPartData
	{
		FAssemblyPartResourceRef Resource;
		FMaterialRemapTable MaterialRemap;
	};

	bool IsValid() const { return Nodes.Num() > 0 && Parts.Num() > 0; }

	TArray<FNaniteAssemblyNode> Nodes;
	TArray<FBuiltPartData> Parts;
	TArray<FMatrix44f> ComposedRefPose; // Skinned assemblies only

	// Optional per-skeleton-bone remap from skeleton index to unified bone index. When the
	// containing skeletal mesh uses unified bone maps (bOptimizeForInstancing), assembly bone
	// influences must be remapped from skeleton space into unified space at DAG build time so
	// downstream consumers (vertex bone buffers, fallback decode) see consistent indices.
	// Empty when unified bone maps are not in use, in which case bone indices stay in skeleton space.
	// Indexed by skeleton bone index; value is the unified bone index, or INDEX_NONE (0xFFFF)
	// for skeleton bones that aren't in the unified map.
	TArray<uint16> SkeletonToUnifiedBoneIndex;
};

// Simulation mesh a clothing asset's render vertices are mapped onto: the rest pose in mesh space. Normals are derived from the triangles,
// like the simulation's.
struct FClothDomainInput
{
	TArray<FVector3f>	Positions;
	TArray<uint32>		Indices;
};

struct FRayTracingFallbackBuildSettings
{
	float FallbackPercentTriangles = 1.0f;
	float FallbackRelativeError = 2.0f;
	float FoliageOverOcclusionBias = 0.0f;

	bool IsFallbackReduced() const
	{
		return FallbackPercentTriangles < 1.0f
			|| FallbackRelativeError > 0.0f
			|| FoliageOverOcclusionBias > 0.0f;
	}
};

class IBuilderModule : public IModuleInterface
{
public:
	/**
	 * Singleton-like access to this module's interface.  This is just for convenience!
	 * Beware of calling this during the shutdown phase, though.  Your module might have been unloaded already.
	 *
	 * @return Returns singleton instance, loading the module on demand if needed
	 */
	static inline IBuilderModule& Get()
	{
		return FModuleManager::LoadModuleChecked<IBuilderModule>("NaniteBuilder");
	}

	/**
	 * Checks to see if this module is loaded and ready.  It is only valid to call Get() if IsAvailable() returns true.
	 *
	 * @return True if the module is loaded and ready to use
	 */
	static inline bool IsAvailable()
	{
		return FModuleManager::Get().IsModuleLoaded("NaniteBuilder");
	}

	virtual const FString& GetVersionString() const = 0;

	struct FInputMeshData
	{
		// Asset path of the source mesh, used only to identify the mesh in build log messages.
		// Not part of the build inputs and not hashed into any DDC key.
		FString DebugName;

		FMeshBuildVertexData Vertices;
		TArray<uint32> TriangleIndices;
		TArray<uint32> TriangleCounts;
		TArray<int32>  MaterialIndices;
		FMeshDataSectionArray Sections;
		FBounds3f VertexBounds;
		uint8 NumTexCoords = 0;
		uint8 NumBoneInfluences = 0;
		float PercentTriangles = 1.0f;
		float MaxDeviation = 0.0f;
		
		// Curve
		TArray<uint32> CurveCounts; 		// Equivalent of TriangleCounts (i.e. separate curve set)
		TArray<FCurveIndex> CurveIndices;	// Offset/Count: Curve's vertices are stored contiguously
		TArray<uint32> CurveSkinningIndex;	// Equivalent of BoneIndex for skinning curve. Constant per curve

		// Cloth (optional). Simulation meshes of the clothing assets, indexed by Vertices.ClothDomain: cloth vertices are mapped onto their
		// clothing asset's simulation mesh. Clustering and simplification ignore the cloth domain.
		TArray<FClothDomainInput> ClothDomains;

		// Deformation (optional). UV channel of a UV space deformation field the mesh can be deformed by at runtime (the Nanite
		// deformation atlas), INDEX_NONE without one. Clusters get the UV rectangles of their groups in it.
		int32 DeformationUVChannel = INDEX_NONE;
	};

	struct FOutputMeshData
	{
		FMeshBuildVertexData Vertices;
		TArray<uint32> TriangleIndices;
		FMeshDataSectionArray Sections;
	};

	/**
	 * Serializes a builder output mesh for storage in a cache record. Deliberately unversioned:
	 * the record key carries a schema version that orphans old records on layout changes.
	 * Editor-only section skinning data and UV densities are not serialized — skinning is
	 * skeletal-only and UV densities are recomputed after the build (ComputeUVDensities).
	 */
	static void SerializeOutputMeshDataForCache(FArchive& Ar, FOutputMeshData& MeshData)
	{
		if (Ar.IsSaving())
		{
			// Static mesh outputs carry no skinning or curve channels.
			check(MeshData.Vertices.BoneIndices.IsEmpty() && MeshData.Vertices.BoneWeights.IsEmpty() && MeshData.Vertices.CurveRadius.IsEmpty());
		}

		Ar << MeshData.Vertices.Position;
		Ar << MeshData.Vertices.TangentX;
		Ar << MeshData.Vertices.TangentY;
		Ar << MeshData.Vertices.TangentZ;
		Ar << MeshData.Vertices.Color;

		int32 NumUVChannels = MeshData.Vertices.UVs.Num();
		Ar << NumUVChannels;
		if (Ar.IsLoading())
		{
			MeshData.Vertices.UVs.SetNum(NumUVChannels);
		}
		for (int32 UVIndex = 0; UVIndex < NumUVChannels; ++UVIndex)
		{
			Ar << MeshData.Vertices.UVs[UVIndex];
		}

		Ar << MeshData.TriangleIndices;

		int32 NumSections = MeshData.Sections.Num();
		Ar << NumSections;
		if (Ar.IsLoading())
		{
			MeshData.Sections.SetNum(NumSections);
		}
		for (FMeshDataSection& Section : MeshData.Sections)
		{
			Ar << Section.MaterialIndex;
			Ar << Section.FirstIndex;
			Ar << Section.NumTriangles;
			Ar << Section.MinVertexIndex;
			Ar << Section.MaxVertexIndex;

			uint32 SectionFlags = static_cast<uint32>(Section.Flags);
			Ar << SectionFlags;
			Section.Flags = static_cast<EMeshDataSectionFlags>(SectionFlags);

#if WITH_EDITORONLY_DATA
			if (Ar.IsLoading())
			{
				FMemory::Memzero(Section.UVDensities);
				FMemory::Memzero(Section.Weights);
			}
#endif
		}
	}

	virtual FAssemblyPartResourceRef BuildAssemblyPart(
		FInputMeshData& InputMeshData,
		const FMeshNaniteSettings& Settings)
	{
		return nullptr;
	}

	virtual bool Build(
		FResources& Resources,
		FInputMeshData& InputMeshData,
		FOutputMeshData* OutFallbackMeshData,
		FOutputMeshData* OutRayTracingFallbackMeshData,
		const FRayTracingFallbackBuildSettings* RayTracingFallbackBuildSettings,
		const FMeshNaniteSettings& Settings,
		FInputAssemblyData* AssemblyData = nullptr,
		// Opt-in diagnostic: when non-null, receives the per-category GPU byte breakdown of the
		// built mesh (see FNaniteMeshDataStats). Null (the default) adds no overhead.
		FNaniteMeshDataStats* OutStats = nullptr)
	{
		return false;
	}

	virtual bool BuildFallbackMesh(
		FInputMeshData& InputMeshData,
		FOutputMeshData& OutFallbackMeshData,
		FOutputMeshData* OutRayTracingFallbackMeshData,
		const FRayTracingFallbackBuildSettings* RayTracingFallbackBuildSettings,
		const FMeshNaniteSettings& Settings,
		FInputAssemblyData* AssemblyData = nullptr)
	{
		return false;
	}

	virtual bool BuildMaterialIndices(
		const FMeshDataSectionArray& SectionArray,
		const uint32 TriangleCount,
		TArray<int32>& OutMaterialIndices,
		const FString& DebugName = FString())
	{
		return false;
	}
};

} // namespace Nanite