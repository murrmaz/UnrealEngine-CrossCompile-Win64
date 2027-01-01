// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/UnrealString.h"

#define UE_API ANDROIDDEVICEPROFILESELECTOR_API

#if WITH_EDITOR

struct FAndroidDeviceInfo;

namespace UE::AndroidDeviceProfile
{

/**
 * Writes the preview device json file for a detected device.
 * The caller holds the device map lock while DeviceInfo comes from the device map.
 * Writes nothing for a device without OpenGL ES 3, or when Android device detection is not compiled in.
 */
UE_API void ExportPreviewDevice(const FAndroidDeviceInfo& DeviceInfo, const FString& OutPath);

} // namespace UE::AndroidDeviceProfile

#endif // WITH_EDITOR

#undef UE_API
