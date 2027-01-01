// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "StaticMeshBuildDDCKey.h"
#include "Engine/MeshNaniteSettings.h"
#include "MeshReductionSettings.h"
#include "Serialization/Archive.h"

#if WITH_EDITOR
#include "Engine/ITextureBuildHost.h"
#include "Engine/Texture2D.h"
#include "Hash/xxhash.h"
#include "Serialization/MemoryHasher.h"
#endif

#if WITH_EDITOR
void UE::MeshBuild::SerializeNaniteSettingsForDDC(FArchive& Ar, FMeshNaniteSettings& NaniteSettings, bool bIsNaniteForceEnabled)
{
	bool bIsEnabled = NaniteSettings.bEnabled || bIsNaniteForceEnabled;

	// Note: this serializer is only used to build the mesh DDC key, no versioning is required
	FArchive_Serialize_BitfieldBool(Ar, bIsEnabled);
	FArchive_Serialize_BitfieldBool(Ar, NaniteSettings.bExplicitTangents);
	FArchive_Serialize_BitfieldBool(Ar, NaniteSettings.bLerpUVs);
	Ar << NaniteSettings.ShapePreservation;
	Ar << NaniteSettings.PositionPrecision;
	Ar << NaniteSettings.NormalPrecision;
	Ar << NaniteSettings.TangentPrecision;
	Ar << NaniteSettings.BoneWeightPrecision;
	Ar << NaniteSettings.TargetMinimumResidencyInKB;
	Ar << NaniteSettings.KeepPercentTriangles;
	Ar << NaniteSettings.TrimRelativeError;
	Ar << NaniteSettings.FallbackTarget;
	Ar << NaniteSettings.FallbackPercentTriangles;
	Ar << NaniteSettings.FallbackRelativeError;
	Ar << NaniteSettings.MaxEdgeLengthFactor;
	Ar << NaniteSettings.DisplacementUVChannel;

	{
		TMemoryHasher<FXxHash64Builder, FXxHash64> HashAr;
		HashAr.SetIsPersistent(true);
		NaniteSettings.NaniteAssemblyData.SerializeForDDC(HashAr);

		uint64 AssemblyDataHash = HashAr.Finalize().Hash;
		Ar << AssemblyDataHash;
	}

	if (NaniteSettings.ShapePreservation == ENaniteShapePreservation::Voxelize)
	{
		Ar << NaniteSettings.NumRays;
		Ar << NaniteSettings.VoxelLevel;
		Ar << NaniteSettings.RayBackUp;
		FArchive_Serialize_BitfieldBool(Ar, NaniteSettings.bSeparable);
		FArchive_Serialize_BitfieldBool(Ar, NaniteSettings.bVoxelNDF);
		FArchive_Serialize_BitfieldBool(Ar, NaniteSettings.bVoxelOpacity);
	}

	for (auto& DisplacementMap : NaniteSettings.DisplacementMaps)
	{
		if (IsValid(DisplacementMap.Texture))
		{
			FGuid TextureId = UTexture::GetBuildHost()->GetSourceId(*DisplacementMap.Texture);
			Ar << TextureId;
			Ar << DisplacementMap.Texture->AddressX;
			Ar << DisplacementMap.Texture->AddressY;
		}

		Ar << DisplacementMap.Magnitude;
		Ar << DisplacementMap.Center;
	}
}
#endif // WITH_EDITOR

void UE::MeshBuild::SerializeRayTracingProxySettingsForDDC(FArchive& Ar, FMeshRayTracingProxySettings& Settings)
{
	FArchive_Serialize_BitfieldBool(Ar, Settings.bEnabled);
	Ar << Settings.FallbackTarget;
	Ar << Settings.FallbackPercentTriangles;
	Ar << Settings.FallbackRelativeError;
	Ar << Settings.FoliageOverOcclusionBias;
}

void UE::MeshBuild::SerializeReductionSettingsForDDC(FArchive& Ar, FMeshReductionSettings& ReductionSettings)
{
	// Note: this serializer is only used to build the mesh DDC key, no versioning is required
	Ar << ReductionSettings.TerminationCriterion;
	Ar << ReductionSettings.PercentTriangles;
	Ar << ReductionSettings.MaxNumOfTriangles;
	Ar << ReductionSettings.PercentVertices;
	Ar << ReductionSettings.MaxNumOfVerts;
	Ar << ReductionSettings.MaxDeviation;
	Ar << ReductionSettings.PixelError;
	Ar << ReductionSettings.WeldingThreshold;
	Ar << ReductionSettings.HardAngleThreshold;
	Ar << ReductionSettings.SilhouetteImportance;
	Ar << ReductionSettings.TextureImportance;
	Ar << ReductionSettings.ShadingImportance;
	Ar << ReductionSettings.BaseLODModel;
	FArchive_Serialize_BitfieldBool(Ar, ReductionSettings.bRecalculateNormals);
}
