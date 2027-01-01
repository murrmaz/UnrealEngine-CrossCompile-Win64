// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Engine/Texture.h"
#include "Engine/TextureCollection.h"
#include "MaterialValueType.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionTextureSampleParameter.h"
#include "Materials/MaterialExpressionVectorParameter.h"

#include "MaterialParameterExpressionTestTypes.generated.h"

/**
 * A vector parameter used as a channel mask, for the MaterialBuild tests. Outside these tests Engine's channel mask parameter
 * is one, and the tests don't link Engine. MaterialBuild.Build.cs keeps Tests/ out of MaterialBuild itself, so this class
 * exists only in the tests.
 */
UCLASS()
class UMaterialBuildTestChannelMaskParameter : public UMaterialExpressionVectorParameter
{
	GENERATED_BODY()

public:
	virtual bool IsUsedAsChannelMask() const override { return true; }
};

/**
 * A scalar parameter used as a curve atlas position, for the MaterialBuild tests. Outside these tests Engine's curve atlas row
 * parameter is one, and the tests don't link Engine.
 */
UCLASS()
class UMaterialBuildTestAtlasPositionParameter : public UMaterialExpressionScalarParameter
{
	GENERATED_BODY()

public:
	virtual bool IsUsedAsAtlasPosition() const override { return true; }
};

/**
 * A texture sample parameter that takes 2D textures, for the MaterialBuild tests. Outside these tests Engine's 2D texture
 * parameter is one, and the tests don't link Engine.
 */
UCLASS()
class UMaterialBuildTestTextureParameter : public UMaterialExpressionTextureSampleParameter
{
	GENERATED_BODY()

public:
	virtual bool TextureIsValid(UTexture* InTexture, FString& OutMessage) override
	{
		if (!InTexture || !(InTexture->GetMaterialType() & MCT_Texture2D))
		{
			OutMessage = TEXT("Test parameter requires Texture2D");
			return false;
		}
		return true;
	}
};

/**
 * A texture collection of virtual textures, for the MaterialBuild tests. Outside these tests Engine's virtual texture
 * collection is one, and the tests don't link Engine.
 */
UCLASS()
class UMaterialBuildTestVirtualTextureCollection : public UTextureCollection
{
	GENERATED_BODY()

public:
	virtual bool IsVirtualCollection() const override { return true; }
};
