// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "Materials/MaterialSharedInternal.h"

#if WITH_EDITOR
#include "Containers/Array.h"
#include "MaterialQualityLevel.h"
#include "Containers/ArrayView.h"
#include "Containers/UnrealString.h"
#include "Engine/EngineTypes.h"
#include "Engine/TextureDefines.h"
#include "MaterialShared.h"
#include "Materials/MaterialShaderMapBuild.h"
#include "Materials/Translation/MaterialSceneTextureTranslation.h"
#include "RHIFeatureLevel.h"
#include "RHIShaderPlatform.h"
#include "SceneTypes.h"
#include "ShaderParameterMetadata.h"
#include "Serialization/CompactBinary.h"
#include "Serialization/CompactBinaryWriter.h"

class UMaterialExpressionCustom;

/** Recompiles the special engine materials, which the renderer falls back to, and waits for them. Game thread. */
void RecompileSpecialEngineMaterialsForLateTypes();

/** Recompiles the materials queued with QueueLateShaderMaterialRecompile. Game thread, once per frame. Returns the number recompiled. */
int32 ProcessLateShaderMaterialRecompiles();

namespace MaterialTranslation
{
	// Fixup for SceneTexture and UserSceneTexture inputs to custom HLSL. See implementation for more info.
	// OutScannedSceneTextureRefs receives inline scene-texture helper calls found in the (pre-fixup) Code.
	FString CustomExpressionSceneTextureInputFixup(
		const UMaterialExpressionCustom* Custom,
		const TCHAR* Code,
		TArray<int8>& OutSceneTextureInfo,
		TArray<FCustomHLSLSceneTextureRef>& OutScannedSceneTextureRefs);
} // namespace MaterialTranslation

#endif // WITH_EDITOR
