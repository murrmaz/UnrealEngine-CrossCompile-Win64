// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "UObject/Object.h"
#include "Runtime/RenderAssets/Internal/MaterialCache/MaterialCacheAttribute.h"
#include "MaterialCacheVirtualTextureTag.generated.h"

#define UE_API ENGINE_API

UCLASS(MinimalAPI, Experimental)
class UMaterialCacheVirtualTextureTag : public UObject
{
	GENERATED_UCLASS_BODY()

public:
	/** All stored attributes, in declaration order */
	UPROPERTY(EditAnywhere, Category="Material Cache")
	TArray<FMaterialCacheAttributeDecl> Attributes;

	/** Optional, general multiplier to the tile counts of virtual textures using this tag */
	UPROPERTY(EditAnywhere, Category="Material Cache")
	FIntPoint TileCountMultiplier = FIntPoint(1, 1);

	/** Enable compression for all attributes? */
	UPROPERTY(EditAnywhere, Category="Material Cache")
	bool bEnableCompression = true;

	/** Enable high quality base colors? Uses YCoCg for base color, higher memory pressure */
	UPROPERTY(EditAnywhere, Category="Material Cache", meta = (EditCondition = "bEnableCompression"))
	bool bEnableBaseColorHQ = true;

	/** Enable high quality normals? Separates storage into 8:8 octahedron */
	UPROPERTY(EditAnywhere, Category="Material Cache", meta = (EditCondition = "bEnableCompression"))
	bool bEnableNormalHQ = true;

	/** 
	 * Store normals in world or tangent space.
	 * If the normals do not deviate significantly from the aggregate dominant normal, this is fine.
	 * However, if the normals are not sensibly reducible, this should be left disabled.
	 **/
	UPROPERTY(EditAnywhere, Category="Material Cache")
	bool bWorldSpaceNormals = true;

	/** Number of streaming low mips to build */
	UPROPERTY(EditAnywhere, Category="Material Cache", meta = (UIMin = "0", UIMax = "12", DisplayName = "Streaming Low Mips"))
	int32 StreamLowMips = 0;

	/** Generated, the packed runtime layers of this tag */
	UPROPERTY(VisibleAnywhere, Category="Material Cache", AdvancedDisplay)
	TArray<FMaterialCacheLayer> RuntimeLayers;

	/** Internal guid for associations */
	UPROPERTY(VisibleAnywhere, Category="Material Cache", AdvancedDisplay, meta = (IgnoreForMemberInitializationTest))
	FGuid Guid = FGuid::NewGuid();

public:
	/** Get the thread-safe runtime layout of this tag */
	UE_API FMaterialCacheTagLayout GetRuntimeLayout();

	UE_API TArray<FMaterialCacheAttributeDecl> GetResolvedAttributes() const;

	/** Gets the attributes of Tag in declaration order, and its runtime layout. A null Tag gives the default attributes. */
	static UE_API void GetLayout(UMaterialCacheVirtualTextureTag* Tag, TArray<FMaterialCacheAttributeDecl>& OutAttributes, FMaterialCacheTagLayout& OutLayout);

public: /** UObject */
	virtual void PostLoad() override;

#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
#endif // WITH_EDITOR

private:
	void PackRuntimeLayers();

};

#undef UE_API
