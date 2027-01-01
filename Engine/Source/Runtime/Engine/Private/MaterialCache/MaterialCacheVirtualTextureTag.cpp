// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MaterialCache/MaterialCacheVirtualTextureTag.h"
#include "VirtualTexturing.h"
#include "ComponentRecreateRenderStateContext.h"
#include "MaterialCache/IMaterialCacheTagProvider.h"
#include "MaterialCache/MaterialCacheVirtualTexture.h"
#include "UObject/UObjectIterator.h"

#if WITH_EDITOR
#include "MaterialCache/MaterialCacheCodeGen.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialCacheVirtualTextureTag)

UMaterialCacheVirtualTextureTag::UMaterialCacheVirtualTextureTag(const FObjectInitializer& ObjectInitializer) : Super(ObjectInitializer)
{
	// Pack default layers
	Attributes.Append(DefaultMaterialCacheAttributes, UE_ARRAY_COUNT(DefaultMaterialCacheAttributes));
	PackRuntimeLayers();
}

FMaterialCacheTagLayout UMaterialCacheVirtualTextureTag::GetRuntimeLayout()
{
	FMaterialCacheTagLayout Out;
	Out.Guid = Guid;
	Out.Layers = RuntimeLayers;
	return Out;
}

TArray<FMaterialCacheAttributeDecl> UMaterialCacheVirtualTextureTag::GetResolvedAttributes() const
{
	TArray<FMaterialCacheAttributeDecl> Out(Attributes);
	ResolveMaterialCacheAttributeNames(Out);

	return Out;
}

void UMaterialCacheVirtualTextureTag::GetLayout(UMaterialCacheVirtualTextureTag* Tag, TArray<FMaterialCacheAttributeDecl>& OutAttributes, FMaterialCacheTagLayout& OutLayout)
{
	if (Tag)
	{
		OutAttributes = Tag->GetResolvedAttributes();
		OutLayout = Tag->GetRuntimeLayout();
		return;
	}

	OutAttributes.Reset();
	OutAttributes.Append(DefaultMaterialCacheAttributes, UE_ARRAY_COUNT(DefaultMaterialCacheAttributes));
	ResolveMaterialCacheAttributeNames(OutAttributes);

	OutLayout.Guid = FGuid();
	OutLayout.Layers.Reset();
	PackMaterialCacheAttributeLayers(TConstArrayView<FMaterialCacheAttributeDecl>(OutAttributes), OutLayout.Layers);
}

void UMaterialCacheVirtualTextureTag::PostLoad()
{
	Super::PostLoad();

#if WITH_EDITOR
	PackRuntimeLayers();
#endif // WITH_EDITOR
}

#if WITH_EDITOR
void UMaterialCacheVirtualTextureTag::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	const FName PropertyName = PropertyChangedEvent.GetMemberPropertyName();
	
	// Low mips do not invalidate material data, so dont invalidate the GUID
	if (PropertyName == GET_MEMBER_NAME_CHECKED(UMaterialCacheVirtualTextureTag, StreamLowMips))
	{
		UObject::PostEditChangeProperty(PropertyChangedEvent);
		return;
	}

	// Treat this as an entirely new tag type
	Guid = FGuid::NewGuid();
	
	// Repack
	PackRuntimeLayers();

	// Materials compiled against the old guid are stale from here on
	UObject::PostEditChangeProperty(PropertyChangedEvent);
	
	// Since the tag layout has changed, recreating the allocation isn't enough
	// We need to invalidate the entire resource, and recreate the proxy associations
	for (TObjectIterator<UMaterialCacheVirtualTexture> It(RF_ClassDefaultObject, EInternalObjectFlags::Garbage); It; ++It)
	{
		It->UpdateResource();
	}
	
	// Reassociate to the new resources
	FGlobalComponentRecreateRenderStateContext Context;
}
#endif // WITH_EDITOR

void UMaterialCacheVirtualTextureTag::PackRuntimeLayers()
{
	FMaterialCachePackInfo PackInfo;
	PackInfo.bEnableCompression = bEnableCompression;
	PackInfo.bEnableBaseColorHQ = bEnableCompression && bEnableBaseColorHQ;
	PackInfo.bEnableNormalHQ    = bEnableCompression && bEnableNormalHQ;
	PackInfo.bWorldSpaceNormals = bWorldSpaceNormals;
	
	// Repack with new attributes
	RuntimeLayers.Reset();
	PackMaterialCacheAttributeLayers(TConstArrayView<FMaterialCacheAttributeDecl>(Attributes), PackInfo,RuntimeLayers);

	// Must have at least one attribute
	if (RuntimeLayers.IsEmpty())
	{
		UE_LOGF(LogVirtualTexturing, Error, "Invalid material cache tag, must have at least one layer.");
	}

	// Validate against physical limits
	if (RuntimeLayers.Num() > MaterialCacheMaxRuntimeLayers)
	{
		UE_LOGF(LogVirtualTexturing, Error, "Invalid material cache tag, too many layers (max %u). Consider removing attributes or splitting it into separate tags.", MaterialCacheMaxRuntimeLayers);
		RuntimeLayers.Empty();
	}

#if WITH_EDITOR
	// Reported here as well as at material compile
	const FString SurfaceDistanceError = GetMaterialCacheSurfaceDistanceError(RuntimeLayers);
	if (!SurfaceDistanceError.IsEmpty())
	{
		UE_LOGF(LogVirtualTexturing, Error, "Invalid material cache tag '%ls', %ls", *GetName(), *SurfaceDistanceError);
	}
#endif // WITH_EDITOR
}
