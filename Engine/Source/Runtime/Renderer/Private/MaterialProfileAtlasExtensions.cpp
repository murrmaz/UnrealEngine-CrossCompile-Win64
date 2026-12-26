// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RendererModuleExtensions.h"
#include "Engine/SpecularProfile.h"
#include "Engine/SubsurfaceProfile.h"
#include "Rendering/ToonProfileAtlas.h"

/**
 * Drive the material profile atlases. Profile changes reach the atlases through render commands enqueued
 * by the profile assets, which run before the scope opens, so the phase alone sees every change.
 */

class FSubsurfaceProfileAtlasExtension : public IRendererModuleExtension
{
	DECLARE_RENDERER_MODULE_EXTENSION(, FSubsurfaceProfileAtlasExtension);

public:
	using IRendererModuleExtension::IRendererModuleExtension;

	virtual void RunPhase(FRendererModulePhaseContext& Context) override
	{
		SubsurfaceProfile::UpdateSubsurfaceProfileTexture(Context.GraphBuilder, Context.ShaderPlatform);
	}
};

IMPLEMENT_RENDERER_MODULE_EXTENSION(FSubsurfaceProfileAtlasExtension);

class FSpecularProfileAtlasExtension : public IRendererModuleExtension
{
	DECLARE_RENDERER_MODULE_EXTENSION(, FSpecularProfileAtlasExtension);

public:
	using IRendererModuleExtension::IRendererModuleExtension;

	virtual void RunPhase(FRendererModulePhaseContext& Context) override
	{
		SpecularProfile::UpdateSpecularProfileTextureAtlas(Context.GraphBuilder, Context.ShaderPlatform);
	}
};

IMPLEMENT_RENDERER_MODULE_EXTENSION(FSpecularProfileAtlasExtension);

class FToonProfileAtlasExtension : public IRendererModuleExtension
{
	DECLARE_RENDERER_MODULE_EXTENSION(, FToonProfileAtlasExtension);

public:
	using IRendererModuleExtension::IRendererModuleExtension;

	virtual void RunPhase(FRendererModulePhaseContext& Context) override
	{
		ToonProfile::UpdateToonProfileTextureAtlas(Context.GraphBuilder, Context.ShaderPlatform);
	}
};

IMPLEMENT_RENDERER_MODULE_EXTENSION(FToonProfileAtlasExtension);
