// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "UObject/ObjectMacros.h"

#include "MaterialExposedTextureProperty.generated.h"

/** Selects the texture property to output */
UENUM(ScriptPackage=Engine)
enum EMaterialExposedTextureProperty : int
{
	/* The texture's size. */
	TMTM_TextureSize UMETA(DisplayName="Texture Size"),

	/* The texture's texel size in the UV space (1 / Texture Size) */
	TMTM_TexelSize UMETA(DisplayName="Texel Size"),

	/* The currently bound texture dimensions (GetDimensions), which can change with streaming. Only supports 2D, 2D array and volume textures. */
	TMTM_ResidentTextureSize UMETA(DisplayName="Resident Texture Size"),
	
	TMTM_MAX,
};
