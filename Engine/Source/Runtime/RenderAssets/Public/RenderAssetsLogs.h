// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Logging/LogMacros.h"

#define UE_API RENDERASSETS_API

UE_API DECLARE_LOG_CATEGORY_EXTERN(LogMaterial, Log, All);
UE_API DECLARE_LOG_CATEGORY_EXTERN(LogSkeletalMesh, Log, All);
UE_API DECLARE_LOG_CATEGORY_EXTERN(LogStaticMesh, Log, All);
UE_API DECLARE_LOG_CATEGORY_EXTERN(LogTexture, Log, All);
UE_API DECLARE_LOG_CATEGORY_EXTERN(LogTextureUpload, Log, All);

#undef UE_API
