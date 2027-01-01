// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_ENGINE // the skeletal mesh render data is in Engine

#include "ClothingAsset.h"
#include "CoreTypes.h"
#include "Engine/MeshNaniteSettings.h"
#include "MeshDescription.h"
#include "NaniteBuilder.h"
#include "Rendering/SkeletalMeshLODImporterData.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "SkeletalMeshBuildOptions.h"
#include "SkeletalMeshTypes.h"
#include "Templates/UniquePtr.h"

#define UE_API MESHBUILDER_API

class FSkeletalMeshRenderData;
class ITargetPlatform;
class USkeletalMesh;
struct FScopedSlowTask;
struct FSkeletalMeshBuildParameters;
struct FSkeletalMeshLODInfo;

/**
 * The build of the LOD model and the Nanite data of one LOD of a skeletal mesh. Both builds of a skeletal mesh use it: the direct build
 * of all the LODs from their mesh descriptions (FSkeletalMeshBuilder::BuildLODs), and the import data build, which goes LOD by LOD
 * (IMeshUtilities::BuildSkeletalMeshLOD) and adds its own steps.
 */
class FSkeletalMeshLODBuildContext
{
public:
	USkeletalMesh*						SkeletalMesh			= nullptr;
	Nanite::IBuilderModule*				NaniteBuilder			= nullptr;
	const FSkeletalMeshLODInfo*			LODInfo					= nullptr;
	const FMeshDescription* 			SourceMeshDescription	= nullptr;
	FMeshDescription*					FallbackMeshDescription	= nullptr;
	const ITargetPlatform*				TargetPlatform			= nullptr;
	FSkeletalMeshImportData 			ImportData;
	FSkeletalMeshBuildOptions			Options;
	Nanite::FInputAssemblyData			NaniteAssemblyData;
	FMeshNaniteSettings 				NaniteSettings;
	TUniquePtr<FSkeletalMeshLODModel>	LODModelClone;
	/** The source with the UV channel generated for the Nanite deformation atlas, when the build continues from it (InitNaniteDeformationUVs). */
	TUniquePtr<FMeshDescription>		NaniteDeformationMeshDescription;
	/** The UV channel the Nanite deformation atlas is laid out over; INDEX_NONE on meshes that don't use it. */
	int32								NaniteDeformationUVChannel = INDEX_NONE;
	int32 								LODIndex				= INDEX_NONE;
	bool								bNaniteAssembly 		= false;
	bool								bNaniteAssemblyPart		= false;
	bool								bRegenDepLODs			= false;
	bool								bBuildNaniteResources 	= false;
	bool								bBuildNaniteFallback	= false;
	Nanite::FMeshDataSectionArray		NaniteFallbackMeshSections;
	const FSkeletalMeshUnifiedBoneIndices UnifiedBoneIndices;

	UE_API FSkeletalMeshLODBuildContext(
		const FSkeletalMeshBuildParameters& InBuildParameters,
		const FMeshDescription* InSourceMeshDescription,
		FMeshDescription* OutFallbackMeshDescription,
		bool bInBuildNaniteResources,
		bool bInBuildNaniteFallback,
		Nanite::FMeshDataSectionArray&& InNaniteFallbackMeshSections = {},
		TConstArrayView<uint16> UnifiedBoneMap = {}
	);

	bool IsNaniteBuildEnabled() const		{ return NaniteBuilder != nullptr; }
	bool IsNaniteAssemblyBuild() const		{ return bNaniteAssembly; }
	bool IsNaniteAssemblyPartBuild() const	{ return bNaniteAssemblyPart; }

	UE_API FSkeletalMeshLODModel& GetLODModel();

	int32 GetNumTexCoords() const
	{
		//We need to send rendering at least one tex coord buffer
		return FMath::Max<int32>(1, ImportData.NumTexCoords);
	}

	/** Builds the LOD model, from the mesh description or from the import data: the build version of the mesh chooses. */
	UE_API void BuildLODModel();

	/** Builds the Nanite data from the LOD model: the parts of an assembly first, then the mesh and its fallback mesh. */
	UE_API bool BuildNanite(FScopedSlowTask& SlowTask, FSkeletalMeshRenderData& OutRenderData);

protected:
	/** The clothing that was bound to the mesh before the build. The import data build fills it in; Nanite maps the bound sections onto the sim meshes. */
	TArray<ClothingAssetUtils::FClothingAssetMeshBinding> ClothingBindings;

private:
	FSkeletalMeshLODBuildContext(const FSkeletalMeshLODBuildContext& ParentContext, USkeletalMesh& AssemblyPartMesh);

	void Init(const FSkeletalMeshLODBuildContext* ParentContext = nullptr);
	void InitNaniteDeformationUVs();
	void InitNaniteBuildInput(Nanite::IBuilderModule::FInputMeshData& InputMeshData);
	void InitNaniteClothInput(Nanite::IBuilderModule::FInputMeshData& InputMeshData);

	bool BuildNaniteAssemblyData();
	Nanite::FAssemblyPartResourceRef BuildNaniteAssemblyPart();
	bool BuildNaniteMesh(FSkeletalMeshRenderData& OutRenderData);

	bool AllowFallbackGeneration() const
	{
		return IsNaniteBuildEnabled() && bBuildNaniteFallback && FallbackMeshDescription != nullptr;
	}
};

#undef UE_API

#endif // WITH_ENGINE
