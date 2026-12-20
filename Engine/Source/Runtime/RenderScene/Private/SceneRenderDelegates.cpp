// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SceneRenderDelegates.h"

FPreRenderDelegateEx& UE::RenderScene::GetPreRenderDelegate()
{
	static FPreRenderDelegateEx PreRenderDelegate;
	return PreRenderDelegate;
}

FPostRenderDelegateEx& UE::RenderScene::GetPostRenderDelegate()
{
	static FPostRenderDelegateEx PostRenderDelegate;
	return PostRenderDelegate;
}
