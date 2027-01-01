// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/ArrayView.h"
#include "Containers/UnrealString.h"
#include "MaterialCache/MaterialCacheAttribute.h"
#include "MaterialValueType.h"

#define UE_API MATERIALBUILD_API

inline EMaterialValueType GetMaterialCacheAttributeValueType(EMaterialCacheAttribute Attribute)
{
	switch (Attribute)
	{
	case EMaterialCacheAttribute::BaseColor:
		return MCT_Float3;
	case EMaterialCacheAttribute::Normal:
		return MCT_Float3;
	case EMaterialCacheAttribute::Roughness:
		return MCT_Float1;
	case EMaterialCacheAttribute::Specular:
		return MCT_Float1;
	case EMaterialCacheAttribute::Metallic:
		return MCT_Float1;
	case EMaterialCacheAttribute::Opacity:
		return MCT_Float1;
	case EMaterialCacheAttribute::WorldPosition:
		return MCT_Float3;
	case EMaterialCacheAttribute::WorldHeight:
		return MCT_Float1;
	case EMaterialCacheAttribute::SurfaceDistance:
		return MCT_Float1;
	case EMaterialCacheAttribute::Mask:
		return MCT_Float1;
	case EMaterialCacheAttribute::Float:
		return MCT_Float1;
	case EMaterialCacheAttribute::Displacement:
		return MCT_Float1;
	}

	checkNoEntry();
	return MCT_Unknown;
}

inline FString GetMaterialCacheAttributePinSpaceSuffix(const FMaterialCacheTagLayout& Layout, FName Name)
{
	for (const FMaterialCacheLayer& Layer : Layout.Layers)
	{
		for (const FMaterialCacheAttributeDecl& Declaration : Layer.Attributes)
		{
			if (Declaration.Name != Name || Declaration.Attribute != EMaterialCacheAttribute::Normal)
			{
				continue;
			}

			return Layer.bWorldSpaceNormals ? TEXT(" (WS)") : TEXT(" (TS)");
		}
	}

	return FString();
}

/** Whether Layout stores a world space normal, whose layer also packs the geometric normal's plane axis */
inline bool HasMaterialCacheGeometricNormal(const FMaterialCacheTagLayout& Layout)
{
	for (const FMaterialCacheLayer& Layer : Layout.Layers)
	{
		if (Layer.bWorldSpaceNormals && Layer.Attributes.ContainsByPredicate([](const FMaterialCacheAttributeDecl& Declaration) { return Declaration.Attribute == EMaterialCacheAttribute::Normal; }))
		{
			return true;
		}
	}

	return false;
}

template<typename A>
int32 FindMaterialCacheLayersPackedAttribute(const TArray<FMaterialCacheLayer, A>& Layers, EMaterialCacheAttribute Attribute)
{
	int32 PackedIndex = 0;

	for (const FMaterialCacheLayer& Layer : Layers)
	{
		for (const FMaterialCacheAttributeDecl& Declaration : Layer.Attributes)
		{
			if (Declaration.Attribute == Attribute)
			{
				return PackedIndex;
			}

			PackedIndex++;
		}
	}

	return INDEX_NONE;
}

template<typename A>
FString GetMaterialCacheSurfaceDistanceError(const TArray<FMaterialCacheLayer, A>& Layers)
{
	if (FindMaterialCacheLayersPackedAttribute(Layers, EMaterialCacheAttribute::SurfaceDistance) == INDEX_NONE)
	{
		return FString();
	}

	// Must have a normal attribute
	for (const FMaterialCacheLayer& Layer : Layers)
	{
		for (const FMaterialCacheAttributeDecl& Declaration : Layer.Attributes)
		{
			if (Declaration.Attribute != EMaterialCacheAttribute::Normal)
			{
				continue;
			}

			if (!Layer.bWorldSpaceNormals)
			{
				return TEXT("Surface Distance reconstructs a plane from the cached normal, which must be in world space. Enable World Space Normals on the tag.");
			}

			return FString();
		}
	}

	return TEXT("Surface Distance reconstructs a plane from the cached normal, so the tag must also declare a Normal attribute.");
}

UE_API FString GenerateMaterialCacheDerivedAttributeResolveHLSL(TConstArrayView<FMaterialCacheLayer> Layers, const FString& Postfix);

#undef UE_API
