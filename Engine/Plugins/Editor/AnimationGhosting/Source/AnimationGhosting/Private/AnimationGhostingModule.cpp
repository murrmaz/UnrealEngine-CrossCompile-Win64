// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AnimationGhostingModule.h"

#include "Modules/ModuleManager.h"

namespace UE
{
namespace AnimationGhosting
{

void FAnimationGhostingModule::StartupModule()
{
}

void FAnimationGhostingModule::ShutdownModule()
{
}

} // namespace AnimationGhosting
} // namespace UE

IMPLEMENT_MODULE(UE::AnimationGhosting::FAnimationGhostingModule, AnimationGhosting)
