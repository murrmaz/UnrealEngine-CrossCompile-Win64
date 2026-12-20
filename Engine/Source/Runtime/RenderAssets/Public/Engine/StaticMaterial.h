// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "MeshUVChannelInfo.h"
#include "UObject/ObjectMacros.h"
#include "UObject/ObjectPtr.h"

#include "StaticMaterial.generated.h"

#define UE_API RENDERASSETS_API

class UMaterialInterface;

//~ Begin Material Interface for UStaticMesh - contains a material and other stuff
USTRUCT(BlueprintType, ScriptPackage=Engine)
struct FStaticMaterial
{
	GENERATED_USTRUCT_BODY()

	UE_API FStaticMaterial();

	UE_API FStaticMaterial(class UMaterialInterface* InMaterialInterface
		, FName InMaterialSlotName = NAME_None
#if WITH_EDITORONLY_DATA
		, FName InImportedMaterialSlotName = NAME_None
#endif
		, class UMaterialInterface* InOverlayMaterialInterface = nullptr
		);

	UE_API friend FArchive& operator<<(FArchive& Ar, FStaticMaterial& Elem);

	/**
	 * Serializes the materials in the same format as operator<< on the array. bEditorOnlyFields says whether the stream
	 * holds the editor-only fields of each material: on load it must match what was saved.
	 */
	UE_API static void SerializeArray(FArchive& Ar, TArray<FStaticMaterial>& Materials, bool bEditorOnlyFields);

	UE_API friend bool operator==(const FStaticMaterial& LHS, const FStaticMaterial& RHS);
	UE_API friend bool operator==(const FStaticMaterial& LHS, const UMaterialInterface& RHS);
	UE_API friend bool operator==(const UMaterialInterface& LHS, const FStaticMaterial& RHS);

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = StaticMesh)
	TObjectPtr<class UMaterialInterface> MaterialInterface;

	/*This name should be use by the gameplay to avoid error if the skeletal mesh Materials array topology change*/
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = StaticMesh)
	FName MaterialSlotName;

	/*This name should be use when we re-import a skeletal mesh so we can order the Materials array like it should be*/
	UPROPERTY(VisibleAnywhere, Category = StaticMesh)
	FName ImportedMaterialSlotName;

	/** Data used for texture streaming relative to each UV channels. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = StaticMesh)
	FMeshUVChannelInfo			UVChannelData;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = StaticMesh)
	TObjectPtr<class UMaterialInterface> OverlayMaterialInterface;
};

#undef UE_API
