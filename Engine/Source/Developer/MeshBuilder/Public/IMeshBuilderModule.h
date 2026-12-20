// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Modules/ModuleInterface.h"
#include "Modules/ModuleManager.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"

#include "Editor/IEditorMeshBuilderProvider.h"

class FSkeletalMeshRenderData;
class FStaticMeshRenderData;
class FStaticMeshSectionArray;
class USkeletalMesh;
class USkinnedAsset;
struct FSkeletalMeshBuildParameters;
struct FStaticMeshBuildParameters;
struct FStaticMeshSection;

class IMeshBuilderModule : public IModuleInterface
{
public:
	static inline IMeshBuilderModule& GetForPlatform(const ITargetPlatform* TargetPlatform)
	{
		check(TargetPlatform);
		return FModuleManager::LoadModuleChecked<IMeshBuilderModule>(TargetPlatform->GetMeshBuilderModuleName());
	}

	static inline IMeshBuilderModule& GetForRunningPlatform()
	{
		const ITargetPlatform* TargetPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
		return GetForPlatform(TargetPlatform);
	}

	virtual void AppendToDDCKey(FString& DDCKey, EMeshBuilderDDCKeyFlags Flags) { }

	UE_DEPRECATED(6.0, "Use the EMeshBuilderDDCKeyFlags overload of AppendToDDCKey instead.")
	virtual void AppendToDDCKey(FString& DDCKey, bool bSkeletal) final
	{
		AppendToDDCKey(DDCKey, bSkeletal ? EMeshBuilderDDCKeyFlags::Skeletal : EMeshBuilderDDCKeyFlags::None);
	}

	virtual bool BuildMesh(class FStaticMeshRenderData& OutRenderData, const struct FStaticMeshBuildParameters& BuildParameters) = 0;

	virtual bool BuildMeshVertexPositions(class UObject* StaticMesh, TArray<uint32>& Indices, TArray<FVector3f>& Vertices, FStaticMeshSectionArray& Sections) = 0;

	virtual bool BuildSkeletalMesh(class FSkeletalMeshRenderData& OutRenderData, const struct FSkeletalMeshBuildParameters& SkeletalMeshBuildParameters) = 0;

	/**
	 * Builds the LOD models of every LOD of a skeletal mesh that builds its render mesh directly from its mesh descriptions,
	 * along with the Nanite data of LOD 0. Unlike BuildSkeletalMesh, this is called once for the whole mesh.
	 * @return false if the mesh could not be built.
	 */
	virtual bool BuildSkeletalMeshLODs(class FSkeletalMeshRenderData& OutRenderData, class USkeletalMesh* SkeletalMesh, const ITargetPlatform* TargetPlatform) = 0;

	virtual void PostBuildSkeletalMesh(class FSkeletalMeshRenderData* SkeletalMeshRenderData, class USkinnedAsset* SkinnedAsset) { }
};
