// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AndroidPreviewDeviceExport.h"

#if WITH_EDITOR

#include "Dom/JsonObject.h"
#include "JsonObjectConverter.h"
#include "Logging/LogMacros.h"
#include "Misc/FileHelper.h"
#include "PIEPreviewDeviceSpecification.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#if WITH_ANDROID_DEVICE_DETECTION
#include "Interfaces/IAndroidDeviceDetection.h"
#endif

namespace UE::AndroidDeviceProfile
{

void ExportPreviewDevice(const FAndroidDeviceInfo& DeviceInfo, const FString& OutPath)
{
#if WITH_ANDROID_DEVICE_DETECTION
	// OpenGL ES 2.0 devices are no longer supported.
	if (!DeviceInfo.OpenGLVersionString.Contains(TEXT("OpenGL ES 3")))
	{
		UE_LOGF(LogCore, Warning, "Cannot export device info, a minimum of OpenGL ES 3 is required.");
		return;
	}

	FPIEPreviewDeviceSpecifications DeviceSpecs;

	// generic values
	DeviceSpecs.DevicePlatform = EPIEPreviewDeviceType::Android;
	DeviceSpecs.ResolutionX = DeviceInfo.ResolutionX;
	DeviceSpecs.ResolutionY = DeviceInfo.ResolutionY;
	DeviceSpecs.InsetsLeft = DeviceInfo.InsetsLeft;
	DeviceSpecs.InsetsTop = DeviceInfo.InsetsTop;
	DeviceSpecs.InsetsRight = DeviceInfo.InsetsRight;
	DeviceSpecs.InsetsBottom = DeviceInfo.InsetsBottom;
	DeviceSpecs.ResolutionYImmersiveMode = 0;
	DeviceSpecs.PPI = DeviceInfo.DeviceDPI;
	DeviceSpecs.ScaleFactors = { 0.25f, 0.5f, 0.75f, 1.0f };

	// Physical screen geometry for the preview overlay, when the device reported it.
	for (const FAndroidDeviceRoundedCorner& Corner : DeviceInfo.RoundedCorners)
	{
		FPIEPreviewDeviceRoundedCorner& OutCorner = DeviceSpecs.RoundedCorners.AddDefaulted_GetRef();
		OutCorner.Position = Corner.Position;
		OutCorner.Radius = Corner.Radius;
		OutCorner.CenterX = Corner.CenterX;
		OutCorner.CenterY = Corner.CenterY;
	}
	for (const FAndroidDeviceCutout& Cutout : DeviceInfo.Cutouts)
	{
		FPIEPreviewDeviceCutout& OutCutout = DeviceSpecs.Cutouts.AddDefaulted_GetRef();
		OutCutout.Left = Cutout.Left;
		OutCutout.Top = Cutout.Top;
		OutCutout.Right = Cutout.Right;
		OutCutout.Bottom = Cutout.Bottom;
	}
	PIEPreviewDeviceGeometry::NormalizeCutoutRects(DeviceSpecs.Cutouts, (float)DeviceSpecs.ResolutionX, (float)DeviceSpecs.ResolutionY);

	// Android specific values
	DeviceSpecs.AndroidProperties.Version = ANDROID_DEVICE_PROPERTIES_VERSION;
	DeviceSpecs.AndroidProperties.AndroidVersion = DeviceInfo.HumanAndroidVersion;
	DeviceSpecs.AndroidProperties.DeviceModel = DeviceInfo.Model;
	DeviceSpecs.AndroidProperties.DeviceMake = DeviceInfo.DeviceBrand;
	DeviceSpecs.AndroidProperties.GLVersion = DeviceInfo.OpenGLVersionString;
	DeviceSpecs.AndroidProperties.GPUFamily = DeviceInfo.GPUFamilyString;
	DeviceSpecs.AndroidProperties.VulkanVersion = DeviceInfo.VulkanVersion;
	DeviceSpecs.AndroidProperties.Hardware = DeviceInfo.Hardware;
	DeviceSpecs.AndroidProperties.SocModel = DeviceInfo.SocModel;
	DeviceSpecs.AndroidProperties.DeviceBuildNumber = DeviceInfo.BuildNumber;
	// this is used in the same way as PlatformMemoryBucket..
	// to establish the nearest GB Android has a different rounding algo (hence 384 used here). See GenericPlatformMemory::GetMemorySizeBucket.
	DeviceSpecs.AndroidProperties.TotalPhysicalGB = FString::Printf(TEXT("%" UINT64_FMT), (((uint64)DeviceInfo.TotalPhysicalKB + 384 * 1024 - 1) / 1024 / 1024));

	DeviceSpecs.AndroidProperties.UsingHoudini = false;
	DeviceSpecs.AndroidProperties.VulkanAvailable = !(DeviceInfo.VulkanVersion.IsEmpty() || DeviceInfo.VulkanVersion.Contains(TEXT("0.0.0")));

	// create a JSon object from the above structure
	TSharedPtr<FJsonObject> JsonObject = FJsonObjectConverter::UStructToJsonObject<FPIEPreviewDeviceSpecifications>(DeviceSpecs);

	// remove IOS and switch fields
	JsonObject->RemoveField(TEXT("IOSProperties"));
	JsonObject->RemoveField(TEXT("switchProperties"));

	// serialize the JSon object to string
	FString OutputString;
	TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&OutputString);
	FJsonSerializer::Serialize(JsonObject.ToSharedRef(), Writer);

	// export file to disk
	FFileHelper::SaveStringToFile(OutputString, *OutPath);
#endif // WITH_ANDROID_DEVICE_DETECTION
}

} // namespace UE::AndroidDeviceProfile

#endif // WITH_EDITOR
