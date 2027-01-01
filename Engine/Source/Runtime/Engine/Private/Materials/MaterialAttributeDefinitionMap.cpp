// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialAttributeDefinitionMap.h"

#if WITH_EDITOR

#include "MaterialCompiler.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpressionCustomOutput.h"
#include "Materials/MaterialExpressionMaterialCache.h"
#include "Materials/MaterialExpressionShadingModel.h"
#include "Misc/DelayedAutoRegister.h"
#include "Misc/ScopeRWLock.h"
#include "RenderUtils.h"

#define LOCTEXT_NAMESPACE "MaterialShared"

int32 FMaterialAttributeDefinitionMap::CompileDefaultValue(const FMaterialAttributeDefinition& Attribute, FMaterialCompiler* Compiler)
{
	const EMaterialProperty Property = Attribute.Property;
	const EMaterialValueType ValueType = Attribute.ValueType;
	const FVector4& DefaultValue = Attribute.DefaultValue;
	const int32 TexCoordIndex = Attribute.TexCoordIndex;

	int32 Ret;

	// TWOSIDEDFOLIAGE_SUBSURFACECOLOR_HACK
	// For TwoSidedFoliage we default SubsurfaceColor to (0,0,0) instead of the DefaultValue (1,1,1).
	if (Property == MP_SubsurfaceColor && Compiler->GetCompiledShadingModels().HasShadingModel(MSM_TwoSidedFoliage))
	{
		check(ValueType == MCT_Float3);
		return Compiler->Constant3(0, 0, 0);
	}

	if (Property == MP_ShadingModel)
	{
		check(ValueType == MCT_ShadingModel);
		// Default to the first shading model of the material. If the material is using a single shading model selected through the dropdown, this is how it gets written to the shader as a constant (optimizing out all the dynamic branches)
		return Compiler->ShadingModel(Compiler->GetMaterialShadingModels().GetFirstShadingModel());
	}

	if (Property == MP_Normal)
	{
		if (Compiler->IsTangentSpaceNormal())
		{
			return Compiler->Constant3(0.0f, 0.0f, 1.0f);	// Tangent space normal
		}
		return Compiler->VertexNormal();					// World space normal
	}

	if (Property == MP_Tangent)
	{
		if (Compiler->IsTangentSpaceNormal())
		{
			return Compiler->Constant3(1.0f, 0.0f, 0.0f);	// Tangent space tangent
		}
		return Compiler->VertexTangent();					// World space tangent
	}

	if (Property == MP_FrontMaterial)
	{
		check(ValueType == MCT_Substrate);
		return Compiler->SubstrateCreateAndRegisterNullMaterial();
	}

	if (Property == MP_Displacement)
	{
		// Initialize displacement with an out of bounds value so we can detect that it's not been hooked up
		return Compiler->Constant(-1.0f);
	}

	if (TexCoordIndex == INDEX_NONE)
	{
		// Standard value type
		switch (ValueType)
		{
		case MCT_Float:
		case MCT_Float1: Ret = Compiler->Constant(DefaultValue.X); break;
		case MCT_Float2: Ret = Compiler->Constant2(DefaultValue.X, DefaultValue.Y); break;
		case MCT_Float3: Ret = Compiler->Constant3(DefaultValue.X, DefaultValue.Y, DefaultValue.Z); break;
		default: Ret = Compiler->Constant4(DefaultValue.X, DefaultValue.Y, DefaultValue.Z, DefaultValue.W);
		}
	}
	else
	{
		// Texture coordinates allow pass through for default	
		Ret = Compiler->TextureCoordinate(TexCoordIndex, false, false);
	}

	return Ret;
}

//////////////////////////////////////////////////////////////////////////

void FMaterialAttributeDefinitionMap::RegisterEngineParts()
{
	FWriteScopeLock WriteScopeLock(UE::MaterialAttributeDefinitionMap::GlobalDDCStringLock);

	GMaterialPropertyAttributesMap.Find(MP_ShadingModel)->BlendFunction = &CompileShadingModelBlendFunction;

	const FGuid MaterialCacheID(0x6B1237CA, 0x1B8C43C2, 0xA9C8A020, 0x430F1258);
	FMaterialCustomOutputAttributeDefinition* MaterialCache = GMaterialPropertyAttributesMap.CustomAttributes.FindByPredicate(
		[&MaterialCacheID](const FMaterialCustomOutputAttributeDefinition& Attribute) { return Attribute.AttributeID == MaterialCacheID; });
	check(MaterialCache);
	MaterialCache->ExpressionClass = UMaterialExpressionMaterialCache::StaticClass();
}

static FDelayedAutoRegisterHelper GRegisterMaterialAttributeEngineParts(EDelayedRegisterRunPhase::StartOfEnginePreInit, &FMaterialAttributeDefinitionMap::RegisterEngineParts);

/** Compiles the default expression for a material attribute */
int32 FMaterialAttributeDefinitionMap::CompileDefaultExpression(FMaterialCompiler* Compiler, EMaterialProperty Property)
{
	FReadScopeLock ReadScopeLock(UE::MaterialAttributeDefinitionMap::GlobalDDCStringLock);

	FMaterialAttributeDefinition* Attribute = GMaterialPropertyAttributesMap.Find(Property);
	return CompileDefaultValue(*Attribute, Compiler);
}

/** Compiles the default expression for a material attribute */
int32 FMaterialAttributeDefinitionMap::CompileDefaultExpression(FMaterialCompiler* Compiler, const FGuid& AttributeID)
{
	FReadScopeLock ReadScopeLock(UE::MaterialAttributeDefinitionMap::GlobalDDCStringLock);

	FMaterialAttributeDefinition* Attribute = GMaterialPropertyAttributesMap.Find(AttributeID);
	return CompileDefaultValue(*Attribute, Compiler);
}

uint64 FMaterialAttributeDefinitionMap::GetCustomOutputNodesBitmask(TConstArrayView<UMaterialExpressionCustomOutput*> Expressions)
{
	uint64 Out = 0ull;
	FReadScopeLock ReadScopeLock(UE::MaterialAttributeDefinitionMap::GlobalDDCStringLock);

	for (const UMaterialExpressionCustomOutput* Expression : Expressions)
	{
		if (Expression)
		{
			// Skip custom outputs with no connected input - they compile to nothing, so
			// counting them as "used" would trip the missing-shader-type assert. This mirrors
			// the connection check in MaterialCachedData.cpp.
			bool bHasConnectedInput = false;
			for (int32 InputIndex = 0, NumInputs = Expression->CountInputs(); InputIndex < NumInputs; ++InputIndex)
			{
				const FExpressionInput* ExpressionInput = Expression->GetInput(InputIndex);
				if (ExpressionInput && ExpressionInput->IsConnected())
				{
					bHasConnectedInput = true;
					break;
				}
			}
			if (!bHasConnectedInput)
			{
				continue;
			}

			for (auto& Attribute : GMaterialPropertyAttributesMap.CustomAttributes)
			{
				if (Expression->IsA(Attribute.GetExpressionClass()))
				{
					Out |= GetBitmaskInLock(Attribute.AttributeID);
				}
			}
		}
	}
	return Out;
}

#undef LOCTEXT_NAMESPACE

#endif // WITH_EDITOR
