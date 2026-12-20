// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	SceneCore.cpp: Core scene implementation.
=============================================================================*/

#include "SceneCore.h"
#include "SceneInterface.h"
#include "Misc/ConfigCacheIni.h"
#include "DepthRendering.h"
#include "SceneHitProxyRendering.h"
#include "VelocityRendering.h"
#include "BasePassRendering.h"
#include "MobileBasePassRendering.h"
#include "RendererModule.h"
#include "ScenePrivate.h"
#include "MaterialShared.h"
#include "HAL/LowLevelMemTracker.h"

int32 GUnbuiltPreviewShadowsInGame = 1;
FAutoConsoleVariableRef CVarUnbuiltPreviewShadowsInGame(
	TEXT("r.Shadow.UnbuiltPreviewInGame"),
	GUnbuiltPreviewShadowsInGame,
	TEXT("Whether to render unbuilt preview shadows in game.  When enabled and lighting is not built, expensive preview shadows will be rendered in game.  When disabled, lighting in game and editor won't match which can appear to be a bug."),
	ECVF_Scalability | ECVF_RenderThreadSafe
	);

// Mobile deferred shades opaque in the deferred pass, but translucency is forward shaded, so cached translucency commands bake the light dependent shaders
bool MobileCachedMeshDrawCommandsDependOnForwardLights(const FStaticShaderPlatform Platform)
{
	return !IsMobileDeferredShadingEnabled(Platform)
		|| EnumHasAnyFlags(FPassProcessorManager::GetPassFlags(EShadingPath::Mobile, EMeshPass::TranslucencyStandard), EMeshPassFlags::CachedMeshCommands);
}

// Only forward opaque picks the local light permutation per primitive
bool MobileRequiresStaticMeshUpdateOnLocalLightChange(const FStaticShaderPlatform Platform)
{
	return MobileForwardEnableLocalLights(Platform) && !MobileForwardEnableParticleLights(Platform) && !IsMobileDeferredShadingEnabled(Platform);
}
