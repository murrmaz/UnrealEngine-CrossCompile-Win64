// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Delegates/Delegate.h"

class FRDGBuilder;

DECLARE_MULTICAST_DELEGATE_OneParam(FPreRenderDelegateEx, FRDGBuilder&);
DECLARE_MULTICAST_DELEGATE_OneParam(FPostRenderDelegateEx, FRDGBuilder&);

namespace UE::RenderScene
{

/** Broadcast on the render thread before a scene renders. */
RENDERSCENE_API FPreRenderDelegateEx& GetPreRenderDelegate();

/** Broadcast on the render thread after a scene renders. */
RENDERSCENE_API FPostRenderDelegateEx& GetPostRenderDelegate();

} // namespace UE::RenderScene
