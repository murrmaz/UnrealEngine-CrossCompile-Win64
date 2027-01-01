// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MaterialCache/MaterialCacheCodeGen.h"

FString GenerateMaterialCacheDerivedAttributeResolveHLSL(TConstArrayView<FMaterialCacheLayer> Layers, const FString& Postfix)
{
	// The shade pass supplies the facet from its own vertices, the unwrap PS from a local position footprint
	FString Out;
	Out += FString::Printf(TEXT("void ResolveMaterialCacheDerivedAttributes_%s(inout FMaterialCacheABuffer_%s ABuffer, in FMaterialPixelParameters Parameters, float3 FacetNormal)\n"), *Postfix, *Postfix);
	Out += TEXT("{\n");
	Out += TEXT("\tABuffer.GeometricNormal = SelectMaterialCacheGeometricNormal(FacetNormal, Parameters.TangentToWorld[2]);\n");
	Out += TEXT("}\n\n");

	return Out;
}
