// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// 
// Log categories used by the Engine

#pragma once

#include "RenderAssetsLogs.h"
#include "Logging/LogMacros.h"

#define UE_API ENGINE_API

class Error;

UE_API DECLARE_LOG_CATEGORY_EXTERN(LogPath, Warning, All);
UE_API DECLARE_LOG_CATEGORY_EXTERN(LogController, Warning, All);
UE_API DECLARE_LOG_CATEGORY_EXTERN(LogPhysics, Warning, All);
UE_API DECLARE_LOG_CATEGORY_EXTERN(LogBlueprint, Warning, All);
UE_API DECLARE_LOG_CATEGORY_EXTERN(LogBlueprintUserMessages, Log, All);
UE_API DECLARE_LOG_CATEGORY_EXTERN(LogAnimation, Warning, All);
UE_API DECLARE_LOG_CATEGORY_EXTERN(LogRootMotion, Warning, All);
UE_API DECLARE_LOG_CATEGORY_EXTERN(LogLevel, Log, All);
UE_API DECLARE_LOG_CATEGORY_EXTERN(LogNet, Log, All);
UE_API DECLARE_LOG_CATEGORY_EXTERN(LogNetLifecycle, Warning, All);
UE_API DECLARE_LOG_CATEGORY_EXTERN(LogNetSubObject, Log, All);
UE_API DECLARE_LOG_CATEGORY_EXTERN(LogRep, Log, All);
UE_API DECLARE_LOG_CATEGORY_EXTERN(LogNetPlayerMovement, Warning, All);
UE_API DECLARE_LOG_CATEGORY_EXTERN(LogNetTraffic, Warning, All);
UE_API DECLARE_LOG_CATEGORY_EXTERN(LogRepTraffic, Warning, All);
UE_API DECLARE_LOG_CATEGORY_EXTERN(LogNetDormancy, Warning, All);
UE_API DECLARE_LOG_CATEGORY_EXTERN(LogSkeletalControl, Warning, All);
UE_API DECLARE_LOG_CATEGORY_EXTERN(LogSubtitle, Log, All);
UE_API DECLARE_LOG_CATEGORY_EXTERN(LogPlayerManagement, Error, All);
UE_API DECLARE_LOG_CATEGORY_EXTERN(LogSecurity, Warning, All);
UE_API DECLARE_LOG_CATEGORY_EXTERN(LogEngineSessionManager, Log, All);
UE_API DECLARE_LOG_CATEGORY_EXTERN(LogViewport, Log, All);

#undef UE_API
