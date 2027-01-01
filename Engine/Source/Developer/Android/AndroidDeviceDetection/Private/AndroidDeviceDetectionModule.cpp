// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	AndroidDeviceDetectionModule.cpp: Implements the FAndroidDeviceDetectionModule class.
=============================================================================*/

#include "CoreTypes.h"

#if PLATFORM_MAC
#include "Mac/MacSystemIncludes.h"
#endif

#include "Async/EventCount.h"
#include "HAL/UnrealMemory.h"
#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "Containers/StringConv.h"
#include "Containers/Map.h"
#include "GenericPlatform/GenericPlatformStackWalk.h"
#include "HAL/PlatformProcess.h"
#include "Logging/LogMacros.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "HAL/Runnable.h"
#include "HAL/RunnableThread.h"
#include "Misc/ScopeLock.h"
#include "Modules/ModuleManager.h"
#include "Interfaces/IAndroidDeviceDetection.h"
#include "Interfaces/IAndroidDeviceDetectionModule.h"
#include "ITcpMessagingModule.h"
#include "Experimental/ZenServerInterface.h"

#include "Misc/FileHelper.h"
#include "Internationalization/Regex.h"

#include "String/ParseLines.h"

DEFINE_LOG_CATEGORY_STATIC(AndroidDeviceDetectionLog, Log, All);

static int32 GAndroidDeviceDetectionPollInterval = 10;
static FAutoConsoleVariableRef CVarAndroidDeviceDetectionPollInterval(
	TEXT("Android.DeviceDetectionPollInterval"),
	GAndroidDeviceDetectionPollInterval,
	TEXT("The number of seconds between polling for connected Android devices.\n")
	TEXT("Default: 10"),
	ECVF_Default
);

class FAndroidDeviceDetectionRunnable : public FRunnable
{
public:
	FAndroidDeviceDetectionRunnable(TMap<FString,FAndroidDeviceInfo>& InDeviceMap, FCriticalSection* InDeviceMapLock, FCriticalSection* InADBPathCheckLock) :
		DeviceMap(InDeviceMap),
		DeviceMapLock(InDeviceMapLock),
		ADBPathCheckLock(InADBPathCheckLock),
		bHasADBPath(false),
		bForceCheck(false)
	{
		TcpMessagingModule = FModuleManager::LoadModulePtr<ITcpMessagingModule>("TcpMessaging");
	}

public:

	// FRunnable interface.
	virtual bool Init(void) override 
	{ 
		return true; 
	}

	virtual void Exit(void) override 
	{
	}

	virtual void Stop() override
	{
		bStopRequested.store(true, std::memory_order_relaxed);
		StopEvent.Notify();
	}

	virtual uint32 Run() override
	{
		if (bStopRequested.load(std::memory_order_relaxed))
		{
			return 0;
		}

		for (int32 LoopCount = 10;;)
		{
			// query when we have waited 'GAndroidDeviceDetectionPollInterval' seconds.
			if (LoopCount++ >= GAndroidDeviceDetectionPollInterval || bForceCheck.load(std::memory_order_relaxed))
			{
				// Make sure we have an ADB path before checking
				FScopeLock PathLock(ADBPathCheckLock);
				if (bHasADBPath)
				{
					QueryConnectedDevices();
				}

				LoopCount = 0;
				bForceCheck = false;
			}

			{
				UE::FEventCountToken Token = StopEvent.PrepareWait();
				if (bStopRequested.load(std::memory_order_relaxed) || StopEvent.WaitFor(Token, UE::FMonotonicTimeSpan::FromSeconds(1.0)))
				{
					break;
				}
			}
		}

		return 0;
	}

	void UpdatePaths(FString InADBPath, FString InAvdHomePath, FString InGetPropCommand, bool InbGetExtensionsViaSurfaceFlinger)
	{
		ADBPath = MoveTemp(InADBPath);
		AvdHomePath = MoveTemp(InAvdHomePath);
		GetPropCommand = MoveTemp(InGetPropCommand);
		bGetExtensionsViaSurfaceFlinger = InbGetExtensionsViaSurfaceFlinger;

		bHasADBPath = !ADBPath.IsEmpty();
		// Force a check next time we go around otherwise it can take over 10sec to find devices
		bForceCheck = bHasADBPath;

		// If we have no path then clean the existing devices out
		if (!bHasADBPath && DeviceMap.Num() > 0)
		{
			DeviceMap.Reset();
		}
	}

private:
	bool ExecuteAdbCommand(const FString& CommandLine, FString* OutStdOut) const
	{
		if (bStopRequested.load(std::memory_order_relaxed) || !FPaths::FileExists(ADBPath))
		{
			return false;
		}

		UE::HAL::FInputPipe InputPipe = UE::HAL::NewPipe;
		if (!InputPipe)
		{
			return false;
		}
		
		UE::HAL::FProcess Process{{.Uri = *ADBPath, .Arguments = *CommandLine, .bDetached = true, .bHidden = true, .StdOut = InputPipe}};
		if (!Process)
		{
			return false;
		}
		
		int32 ExitCode = -1;
		
		for (UE::FMonotonicTimePoint MaxTime = UE::FMonotonicTimePoint::Now() + UE::FMonotonicTimeSpan::FromSeconds(10.0);;)
		{
			bool bIsRunning = Process.IsRunning();
			
			if (OutStdOut)
			{
				*OutStdOut += InputPipe.Read();
			}

			if (!bIsRunning)
			{
				ExitCode = *Process.GetExitCode();
				break;
			}

			FPlatformProcess::YieldThread();

			if (bStopRequested.load(std::memory_order_relaxed) || UE::FMonotonicTimePoint::Now() >= MaxTime)
			{
				Process.Kill();
				break;
			}
		}

		if (ExitCode != 0)
		{
			FPlatformMisc::LowLevelOutputDebugStringf(TEXT("The Android SDK command '%s' failed to run. Exit Code: %d\n"), *CommandLine, ExitCode);
			return false;
		}

		return true;
	}

	// searches for 'DPIString' and 
	int32 ExtractDPI(const FString& SurfaceFlingerOutput, const FString& DPIString)
	{
		int32 FoundDpi = INDEX_NONE;

		int32 DpiIndex = SurfaceFlingerOutput.Find(DPIString);
		if (DpiIndex != INDEX_NONE)
		{
			int32 StartIndex = INDEX_NONE;
			for (int32 i = DpiIndex; i < SurfaceFlingerOutput.Len(); ++i)
			{
				// if we somehow hit a line break character something went wrong and no digits were found on this line
				// we don't want to search the SurfaceFlinger feed so exit now
				if (FChar::IsLinebreak(SurfaceFlingerOutput[i]))
				{
					break;
				}

				// search for the first digit aka the beginning of the DPI value
				if (StartIndex == INDEX_NONE && FChar::IsDigit(SurfaceFlingerOutput[i]))
				{
					StartIndex = i;
				}
				// if we hit some non-numeric character extract the number and exit
				else if (StartIndex != INDEX_NONE && !FChar::IsDigit(SurfaceFlingerOutput[i]))
				{
					FString str = SurfaceFlingerOutput.Mid(StartIndex, i - StartIndex);
					FoundDpi = FCString::Atoi(*str);
					break;
				}
			}
		}

		return FoundDpi;
	}
	// retrieve the string between 'InOutStartIndex' and the start position of the next 'Token' substring
	// the white spaces of the resulting string are trimmed out at both ends 
	FString ExtractNextToken(int32& InOutStartIndex, const FString& SurfaceFlingerOutput, const FString& Token)
	{
		FString OutString;
		int32 StartIndex = InOutStartIndex;

		int32 EndIndex = SurfaceFlingerOutput.Find(Token, ESearchCase::IgnoreCase, ESearchDir::FromStart, StartIndex);

		if (EndIndex != INDEX_NONE)
		{
			InOutStartIndex = EndIndex + 1;
			// the index should point to the position before the token start
			--EndIndex;

			for (int32 i = StartIndex; i < EndIndex; ++i)
			{
				if (!FChar::IsWhitespace(SurfaceFlingerOutput[i]))
				{
					StartIndex = i;
					break;
				}
			}

			for (int32 i = EndIndex; i > StartIndex; --i)
			{
				if (!FChar::IsWhitespace(SurfaceFlingerOutput[i]))
				{
					EndIndex = i;
					break;
				}
			}

			OutString = SurfaceFlingerOutput.Mid(StartIndex, FMath::Max(0, EndIndex - StartIndex + 1));
		}

		return OutString;
	}

	void ExtractGPUInfo(FString& outGLVersion, FString& outGPUFamily, const FString& SurfaceFlingerOutput)
	{
		int32 FoundDpi = INDEX_NONE;

		int32 LineIndex = SurfaceFlingerOutput.Find(TEXT("GLES:"));
		if (LineIndex != INDEX_NONE)
		{
			int32 StartIndex = SurfaceFlingerOutput.Find(TEXT(":"), ESearchCase::IgnoreCase, ESearchDir::FromStart, LineIndex);
			if (StartIndex != INDEX_NONE)
			{
				++StartIndex;

				FString GPUVendorString = ExtractNextToken(StartIndex, SurfaceFlingerOutput, TEXT(","));
				outGPUFamily = ExtractNextToken(StartIndex, SurfaceFlingerOutput, TEXT(","));
				outGLVersion = ExtractNextToken(StartIndex, SurfaceFlingerOutput, TEXT("\n"));

				// ANGLE-based devices report the GL version as "ANGLE (<GPU Name>)"
				{
					FRegexPattern AnglePattern(TEXT("ANGLE\\s*\\((.+)\\)"));
					FRegexMatcher AngleMatcher(AnglePattern, outGLVersion);
					if (AngleMatcher.FindNext())
					{
						outGPUFamily = AngleMatcher.GetCaptureGroup(1);
					}
				}
			}
		}
	}

	void QueryConnectedDevices()
	{
		// grab the list of devices via adb
		FString StdOut;
		if (!ExecuteAdbCommand(TEXT("devices -l"), &StdOut))
		{
			return;
		}

		auto AbiToArchitecture = [](FStringView Abi) -> FStringView
		{
			if (Abi == TEXTVIEW("arm64-v8a"))
			{
				return TEXTVIEW("arm64");
			}
			else if (Abi == TEXTVIEW("armeabi-v7a"))
			{
				return TEXTVIEW("arm32");
			}
			else if (Abi == TEXTVIEW("x86_64"))
			{
				return TEXTVIEW("x64");
			}
			else if (Abi == TEXTVIEW("x86"))
			{
				return TEXTVIEW("x86");
			}
			else
			{
				return {};
			}
		};

		// separate out each line
		TArray<FString> DeviceStrings;
		StdOut = StdOut.Replace(TEXT("\r"), TEXT("\n"));
		StdOut.ParseIntoArray(DeviceStrings, TEXT("\n"), true);

		TArray<FString> AvdNames;
		IFileManager::Get().FindFiles(AvdNames, *AvdHomePath, TEXT("ini"));

		for (FString& AvdName : AvdNames)
		{
			AvdName.LeftChopInline(4);
		}

		// list of any existing port forwardings, filled in when we find a device we need to add.
		TArray<FString> PortForwardings;

		// a list containing all devices found this time, so we can remove anything not in this list
		TSet<FStringView> CurrentlyConnectedDevices;

		for (const FString& DeviceString : DeviceStrings)
		{
			if (bStopRequested.load(std::memory_order_relaxed))
			{
				return;
			}
			
			// skip over non-device lines
			if (DeviceString.StartsWith("* ") || DeviceString.StartsWith("List "))
			{
				continue;
			}

			int32 TabIndex;

			if (!DeviceString.FindChar(TCHAR(' '), TabIndex) && !DeviceString.FindChar(TCHAR('\t'), TabIndex))
			{
				continue;
			}

			FStringView Status = FStringView{DeviceString}.Mid(TabIndex + 1).TrimStart();

			if (int32 TabIndex2; Status.FindChar(TCHAR(' '), TabIndex2) || Status.FindChar(TCHAR('\t'), TabIndex2))
			{
				Status.LeftInline(TabIndex2);
			}

			bool bAuthorized = Status != TEXT("unauthorized");

			if (bAuthorized && Status != TEXT("device"))
			{
				continue;
			}

			FString SerialNumber = DeviceString.Left(TabIndex), DeviceId, AvdName;

			// Find the AVD name
			if (FString AvdNameOutput; SerialNumber.StartsWith("emulator-") && ExecuteAdbCommand(*(TEXT("-s ") + SerialNumber + TEXT(" emu avd name")), &AvdNameOutput))
			{
				const TCHAR* Ptr = *AvdNameOutput;
				FParse::Line(&Ptr, AvdName);
				DeviceId = TEXT("avd-") + AvdName;
				
				AvdNames.RemoveSingle(AvdName);
			}
			else
			{
				DeviceId = SerialNumber;
			}
			
			FAndroidDeviceInfo* Device = DeviceMap.Find(DeviceId);
			
			if (!Device || Device->bAuthorizedDevice != bAuthorized || Device->SerialNumber != SerialNumber)
			{
				FAndroidDeviceInfo NewDeviceInfo;

				if (!bAuthorized)
				{
					//note: AndroidTargetDevice::GetName() does not fetch this value, do not rely on this
					NewDeviceInfo.DeviceName = TEXT("Unauthorized - enable USB debugging");
				}
				else
				{
					// grab the Android version
					const FString AndroidVersionCommand = FString::Printf(TEXT("-s %s %s ro.build.version.release"), *SerialNumber, *GetPropCommand);
					if (!ExecuteAdbCommand(*AndroidVersionCommand, &NewDeviceInfo.HumanAndroidVersion))
					{
						continue;
					}
					NewDeviceInfo.HumanAndroidVersion = NewDeviceInfo.HumanAndroidVersion.Replace(TEXT("\r"), TEXT("")).Replace(TEXT("\n"), TEXT(""));
					NewDeviceInfo.HumanAndroidVersion.TrimStartAndEndInline();

					// grab the Android SDK version
					const FString SDKVersionCommand = FString::Printf(TEXT("-s %s %s ro.build.version.sdk"), *SerialNumber, *GetPropCommand);
					FString SDKVersionString;
					if (!ExecuteAdbCommand(*SDKVersionCommand, &SDKVersionString))
					{
						continue;
					}
					NewDeviceInfo.SDKVersion = FCString::Atoi(*SDKVersionString);
					if (NewDeviceInfo.SDKVersion <= 0)
					{
						NewDeviceInfo.SDKVersion = INDEX_NONE;
					}

					if (FString AbiOutput; !ExecuteAdbCommand(*FString::Printf(TEXT("-s %s shell getprop ro.product.cpu.abi"), *SerialNumber), &AbiOutput))
					{
						continue;
					}
					else
					{
						NewDeviceInfo.Architecture = AbiToArchitecture(FStringView{AbiOutput}.TrimStartAndEnd());
					}

					if (bGetExtensionsViaSurfaceFlinger)
					{
						// get the GL extensions string (and a bunch of other stuff)
						const FString ExtensionsCommand = FString::Printf(TEXT("-s %s shell dumpsys SurfaceFlinger"), *SerialNumber);
						if (!ExecuteAdbCommand(*ExtensionsCommand, &NewDeviceInfo.GLESExtensions))
						{
							continue;
						}

						// extract DPI information
						int32 XDpi = ExtractDPI(NewDeviceInfo.GLESExtensions, TEXT("x-dpi"));
						int32 YDpi = ExtractDPI(NewDeviceInfo.GLESExtensions, TEXT("y-dpi"));

						if (XDpi != INDEX_NONE && YDpi != INDEX_NONE)
						{
							NewDeviceInfo.DeviceDPI = (XDpi + YDpi) / 2;
						}

						// extract OpenGL version and GPU family name
						ExtractGPUInfo(NewDeviceInfo.OpenGLVersionString, NewDeviceInfo.GPUFamilyString, NewDeviceInfo.GLESExtensions);
					}

					// grab device brand
					{
						FString ExecCommand = FString::Printf(TEXT("-s %s %s ro.product.brand"), *SerialNumber, *GetPropCommand);

						FString RoProductBrand;
						ExecuteAdbCommand(*ExecCommand, &RoProductBrand);
						const TCHAR* Ptr = *RoProductBrand;
						FParse::Line(&Ptr, NewDeviceInfo.DeviceBrand);
					}

					// grab screen resolution
					{
						FString ResolutionString;
						const FString ExecCommand = FString::Printf(TEXT("-s %s shell wm size"), *SerialNumber);
						if (ExecuteAdbCommand(*ExecCommand, &ResolutionString))
						{
							bool bFoundResX = false;
							int32 StartIndex = INDEX_NONE;
							for (int32 Index = 0; Index < ResolutionString.Len(); ++Index)
							{
								if (StartIndex == INDEX_NONE && FChar::IsDigit(ResolutionString[Index]))
								{
									StartIndex = Index;
								}
								else if (StartIndex != INDEX_NONE && !FChar::IsDigit(ResolutionString[Index]))
								{
									FString str = ResolutionString.Mid(StartIndex, Index - StartIndex);

									if (bFoundResX)
									{
										NewDeviceInfo.ResolutionY = FCString::Atoi(*str);
										break;
									}
									else
									{
										NewDeviceInfo.ResolutionX = FCString::Atoi(*str);
										bFoundResX = true;
										StartIndex = INDEX_NONE;
									}
								}
							}
						}
					}

					// grab the GL ES version
					FString GLESVersionString;
					const FString GLVersionCommand = FString::Printf(TEXT("-s %s %s ro.opengles.version"), *SerialNumber, *GetPropCommand);
					if (!ExecuteAdbCommand(*GLVersionCommand, &GLESVersionString))
					{
						continue;
					}
					NewDeviceInfo.GLESVersion = FCString::Atoi(*GLESVersionString);

					// Find the device model
					{
						FRegexPattern Pattern(TEXT("\\smodel:(.*?)(?=\\s+\\w+:|$)"));
						FRegexMatcher Matcher(Pattern, DeviceString);
						if (Matcher.FindNext())
						{
							NewDeviceInfo.Model = Matcher.GetCaptureGroup(1).TrimStartAndEnd();
						}
					}
					// find the product model (this must match java's android.os.build.model)
					FString ModelCommand = FString::Printf(TEXT("-s %s %s ro.product.model"), *SerialNumber, *GetPropCommand);
					FString RoProductModel;
					if (ExecuteAdbCommand(*ModelCommand, &RoProductModel) )
					{
						if(!RoProductModel.IsEmpty())
						{
							NewDeviceInfo.Model = RoProductModel.TrimStartAndEnd();
						}
					}
					
					// Find the build ID
					FString BuildNumberString;
					const FString BuildNumberCommand = FString::Printf(TEXT("-s %s %s ro.build.display.id"), *SerialNumber, *GetPropCommand);
					if (ExecuteAdbCommand(*BuildNumberCommand, &BuildNumberString))
					{
						NewDeviceInfo.BuildNumber = BuildNumberString.TrimStartAndEnd();
					}

					// Scan lines looking for ContainsTerm
					auto FindLineContaining = [](const FString& SourceString, const FString& ContainsTerm)
					{
						FString result;
						UE::String::ParseLines(SourceString,
							[&result, &ContainsTerm](const FStringView& Line)
							{
								if (result.IsEmpty() && Line.Contains(ContainsTerm))
								{
									result = Line;
								}
							});

						return result;
					};

					// Parse vulkan version:
					auto MajorVK = [](uint32 Version) { return (((uint32_t)(Version) >> 22) & 0x7FU); };
					auto MinorVK = [](uint32 Version) { return (((uint32_t)(Version) >> 12) & 0x3FFU); };
					auto PatchVK = [](uint32 Version) { return ((uint32_t)(Version) & 0xFFFU); };
					FString FeaturesString;
					const FString FeaturesStringCommand = FString::Printf(TEXT("-s %s shell pm list features"), *SerialNumber);
					if (ExecuteAdbCommand(*FeaturesStringCommand, &FeaturesString))
					{
						FString VulkanVersionLine = FindLineContaining(FeaturesString, TEXT("android.hardware.vulkan.version"));
						const FRegexPattern RegexPattern(TEXT("android\\.hardware\\.vulkan\\.version=(\\d*)"));
						FRegexMatcher RegexMatcher(RegexPattern, *VulkanVersionLine);
						if (RegexMatcher.FindNext())
						{
							uint32 PackedVersion = (uint32)FCString::Atoi64(*RegexMatcher.GetCaptureGroup(1));
							NewDeviceInfo.VulkanVersion = FString::Printf(TEXT("%d.%d.%d"), MajorVK(PackedVersion), MinorVK(PackedVersion), PatchVK(PackedVersion));
						}
					}

					// try vkjson:
					FString VKJsonString;
					const FString VKJsonStringCommand = FString::Printf(TEXT("-s %s shell cmd gpu vkjson"), *SerialNumber);
					if (ExecuteAdbCommand(*VKJsonStringCommand, &VKJsonString))
					{
						FString VulkanVersionLine = FindLineContaining(VKJsonString, TEXT("apiVersion"));

						const FRegexPattern RegexPattern(TEXT("\"apiVersion\"\\s*:\\s*(\\d*)"));
 						FRegexMatcher RegexMatcher(RegexPattern, *VulkanVersionLine);
 						if (RegexMatcher.FindNext())
						{
							FString VulkanVersion = RegexMatcher.GetCaptureGroup(1);
							uint32 PackedVersion = (uint32)FCString::Atoi64(*VulkanVersion);
							if(PackedVersion>0)
							{
								NewDeviceInfo.VulkanVersion = FString::Printf(TEXT("%d.%d.%d"), MajorVK(PackedVersion), MinorVK(PackedVersion), PatchVK(PackedVersion));
							}
						}

						// Newer Android releases (e.g. Android 17 on Pixel) run SurfaceFlinger's RenderEngine on Vulkan, so the SurfaceFlinger
						// dump no longer contains a "GLES:" line or the GL extension list that the texture-format variants check against.
						// In that case derive the equivalent GL texture compression tokens from the Vulkan device features instead.
						if (bGetExtensionsViaSurfaceFlinger && !NewDeviceInfo.GLESExtensions.Contains(TEXT("GLES:")))
						{
							auto HasVulkanFeature = [&VKJsonString](const TCHAR* FeatureName)
							{
								const FRegexPattern FeaturePattern(FString::Printf(TEXT("\"%s\"\\s*:\\s*(1|true)"), FeatureName));
								FRegexMatcher FeatureMatcher(FeaturePattern, VKJsonString);
								return FeatureMatcher.FindNext();
							};

							FString VulkanDerivedExtensions;
							if (HasVulkanFeature(TEXT("textureCompressionASTC_LDR")))
							{
								VulkanDerivedExtensions += TEXT(" GL_KHR_texture_compression_astc_ldr");
							}
							if (HasVulkanFeature(TEXT("textureCompressionBC")))
							{
								VulkanDerivedExtensions += TEXT(" GL_EXT_texture_compression_s3tc");
							}

							if (!VulkanDerivedExtensions.IsEmpty())
							{
								NewDeviceInfo.GLESExtensions += TEXT("\nVulkan-derived extensions:") + VulkanDerivedExtensions + TEXT("\n");
							}
						}
					}
					
					if (NewDeviceInfo.VulkanVersion.IsEmpty())
					{
						NewDeviceInfo.VulkanVersion = TEXT("0.0.0");
					}

					// create the hardware field
					FString HardwareCommand = FString::Printf(TEXT("-s %s %s ro.hardware"), *SerialNumber, *GetPropCommand);
					FString RoHardware;
					{
						ExecuteAdbCommand(*HardwareCommand, &RoHardware);
						const TCHAR* Ptr = *RoHardware;
						FParse::Line(&Ptr, NewDeviceInfo.Hardware);
					}
					if (RoHardware.Contains(TEXT("qcom")))
					{
						HardwareCommand = FString::Printf(TEXT("-s %s %s ro.hardware.chipname"), *SerialNumber, *GetPropCommand);
						ExecuteAdbCommand(*HardwareCommand, &RoHardware);
						const TCHAR* Ptr = *RoHardware;
						FParse::Line(&Ptr, NewDeviceInfo.Hardware);
					}
					{
						HardwareCommand = FString::Printf(TEXT("-s %s %s ro.soc.model"), *SerialNumber, *GetPropCommand);
						FString RoSOCModelIn;
						FString RoSOCModelOut;
						ExecuteAdbCommand(*HardwareCommand, &RoSOCModelIn);
						const TCHAR* Ptr = *RoSOCModelIn;
						FParse::Line(&Ptr, RoSOCModelOut);
						NewDeviceInfo.SocModel = RoSOCModelOut;
						if (!RoSOCModelOut.IsEmpty())
						{
							NewDeviceInfo.Hardware = RoSOCModelOut;
						}
					}

					// Read hardware from cpuinfo:
					FString CPUInfoString;
					const FString CPUInfoCommand = FString::Printf(TEXT("-s %s shell cat /proc/cpuinfo"), *SerialNumber);
					if (ExecuteAdbCommand(*CPUInfoCommand, &CPUInfoString))
					{
						FString HardwareLine = FindLineContaining(CPUInfoString, TEXT("Hardware"));

						const FRegexPattern RegexPattern(TEXT("Hardware\\s*:\\s*(.*)"));
						FRegexMatcher RegexMatcher(RegexPattern, *HardwareLine);
						if (RegexMatcher.FindNext())
						{
							NewDeviceInfo.Hardware = RegexMatcher.GetCaptureGroup(1);
						}
					}

					// Total physical mem:
					FString MemTotalString;
					const FString MemTotalCommand = FString::Printf(TEXT("-s %s shell cat /proc/meminfo"), *SerialNumber);
					if (ExecuteAdbCommand(*MemTotalCommand, &MemTotalString))
					{
						FString MemTotalLine = FindLineContaining(MemTotalString, TEXT("MemTotal"));

						const FRegexPattern RegexPattern(TEXT("MemTotal:\\s*(\\d*)"));
						FRegexMatcher RegexMatcher(RegexPattern, *MemTotalLine);
						if (RegexMatcher.FindNext())
						{
							NewDeviceInfo.TotalPhysicalKB = (uint32)FCString::Atoi64(*RegexMatcher.GetCaptureGroup(1));
						}
					}

					// parse the device name
					{
						FRegexPattern Pattern(TEXT("\\sdevice:(.*?)(?=\\s+\\w+:|$)"));
						FRegexMatcher Matcher(Pattern, DeviceString);
						if (Matcher.FindNext())
						{
							NewDeviceInfo.DeviceName = Matcher.GetCaptureGroup(1).TrimStartAndEnd();
						}
					}
					
					if (NewDeviceInfo.DeviceName.IsEmpty())
					{
						FString DeviceCommand = FString::Printf(TEXT("-s %s %s ro.product.device"), *SerialNumber, *GetPropCommand);
						FString RoProductDevice;
						ExecuteAdbCommand(*DeviceCommand, &RoProductDevice);
						const TCHAR* Ptr = *RoProductDevice;
						FParse::Line(&Ptr, NewDeviceInfo.DeviceName);
					}

					// establish port forwarding if we're doing messaging
					if (TcpMessagingModule != nullptr)
					{
						// fill in the port forwarding array if needed
						if (PortForwardings.Num() == 0)
						{
							FString ForwardList;
							if (ExecuteAdbCommand(TEXT("forward --list"), &ForwardList))
							{
								ForwardList = ForwardList.Replace(TEXT("\r"), TEXT("\n"));
								ForwardList.ParseIntoArray(PortForwardings, TEXT("\n"), true);
							}
						}

						// check if this device already has port forwarding enabled for message bus, eg from another editor session
						for (FString& FwdString : PortForwardings)
						{
							const TCHAR* Ptr = *FwdString;
							FString FwdSerialNumber, FwdHostPortString, FwdDevicePortString;
							uint16 FwdHostPort, FwdDevicePort;
							if (FParse::Token(Ptr, FwdSerialNumber, false) && FwdSerialNumber == SerialNumber &&
								FParse::Token(Ptr, FwdHostPortString, false) && FParse::Value(*FwdHostPortString, TEXT("tcp:"), FwdHostPort) &&
								FParse::Token(Ptr, FwdDevicePortString, false) && FParse::Value(*FwdDevicePortString, TEXT("tcp:"), FwdDevicePort) && FwdDevicePort == 6666)
							{
								NewDeviceInfo.HostMessageBusPort = FwdHostPort;
								break;
							}
						}

						// if not, setup TCP port forwarding for message bus on first available TCP port above 6666
						if (NewDeviceInfo.HostMessageBusPort == 0)
						{
							uint16 HostMessageBusPort = 6666;
							bool bFoundPort;
							do
							{
								bFoundPort = true;
								for (auto It = DeviceMap.CreateConstIterator(); It; ++It)
								{
									if (HostMessageBusPort == It.Value().HostMessageBusPort)
									{
										bFoundPort = false;
										HostMessageBusPort++;
										break;
									}
								}
							} while (!bFoundPort);

							FString DeviceCommand = FString::Printf(TEXT("-s %s forward tcp:%d tcp:6666"), *SerialNumber, HostMessageBusPort);
							ExecuteAdbCommand(*DeviceCommand, nullptr);
							NewDeviceInfo.HostMessageBusPort = HostMessageBusPort;
						}

						TcpMessagingModule->AddOutgoingConnection(FString::Printf(TEXT("127.0.0.1:%d"), NewDeviceInfo.HostMessageBusPort));
					}

					// Add reverse port forwarding
					uint16 ReversePortMappings[]
					{
						41899,	// Network file server, DEFAULT_TCP_FILE_SERVING_PORT in NetworkMessage.h
						1981,	// Unreal Insights data collection, TraceInsightsModule.cpp
						UE::Zen::IsDefaultServicePresent() ? UE::Zen::GetDefaultServiceInstance().GetEndpoint().GetPort() : uint16(0), // Zen Store, usually defaults to 8558
						0 // end of list
					};

					for (int32 Idx=0; ReversePortMappings[Idx] > 0; Idx++)
					{
						FString DeviceCommand = FString::Printf(TEXT("-s %s reverse tcp:%d tcp:%d"), *SerialNumber, ReversePortMappings[Idx], ReversePortMappings[Idx]);
						// It doesn't really matter if a mapping already exists. There is no listening local port so no contention between multiple editor instances
						ExecuteAdbCommand(*DeviceCommand, nullptr);
					}

					FString WindowDisplaysOutput;
					const FString ExtensionsCommand = FString::Printf(TEXT("-s %s shell dumpsys window displays"), *SerialNumber);
					if (!ExecuteAdbCommand(*ExtensionsCommand, &WindowDisplaysOutput))
					{
						continue;
					}
					else
					{
						WindowDisplaysOutput = WindowDisplaysOutput.ToLower();
						const FRegexPattern RegexPattern(TEXT(".*initcutout.*insets=rect\\((\\d+)\\W*,\\s*(\\d+)\\W*-\\s*(\\d+)\\W*,\\s*(\\d+)\\W*\\)"));
						FRegexMatcher RegexMatcher(RegexPattern, *WindowDisplaysOutput);
						if (RegexMatcher.FindNext())
						{
							// store the insets independently from the resolution.
							NewDeviceInfo.InsetsLeft = FCString::Atof(*RegexMatcher.GetCaptureGroup(1)) / NewDeviceInfo.ResolutionX;
							NewDeviceInfo.InsetsTop = FCString::Atof(*RegexMatcher.GetCaptureGroup(2)) / NewDeviceInfo.ResolutionY;
							NewDeviceInfo.InsetsRight = FCString::Atof(*RegexMatcher.GetCaptureGroup(3)) / NewDeviceInfo.ResolutionX;
							NewDeviceInfo.InsetsBottom = FCString::Atof(*RegexMatcher.GetCaptureGroup(4)) / NewDeviceInfo.ResolutionY;
						}

						// The same initcutout line carries the cutout bounding rects; unused edges report zero-area rects.
						const int32 CutoutStart = WindowDisplaysOutput.Find(TEXT("initcutout"));
						if (CutoutStart != INDEX_NONE)
						{
							int32 LineEnd = WindowDisplaysOutput.Find(TEXT("\n"), ESearchCase::CaseSensitive, ESearchDir::FromStart, CutoutStart);
							if (LineEnd == INDEX_NONE)
							{
								LineEnd = WindowDisplaysOutput.Len();
							}
							const int32 BoundsStart = WindowDisplaysOutput.Find(TEXT("boundingrect"), ESearchCase::CaseSensitive, ESearchDir::FromStart, CutoutStart);
							if (BoundsStart != INDEX_NONE && BoundsStart < LineEnd)
							{
								const FString BoundsSegment = WindowDisplaysOutput.Mid(BoundsStart, LineEnd - BoundsStart);
								const FRegexPattern RectPattern(TEXT("rect\\((\\d+),\\s*(\\d+)\\s*-\\s*(\\d+),\\s*(\\d+)\\)"));
								FRegexMatcher RectMatcher(RectPattern, BoundsSegment);
								while (RectMatcher.FindNext())
								{
									FAndroidDeviceCutout Cutout;
									Cutout.Left = FCString::Atof(*RectMatcher.GetCaptureGroup(1));
									Cutout.Top = FCString::Atof(*RectMatcher.GetCaptureGroup(2));
									Cutout.Right = FCString::Atof(*RectMatcher.GetCaptureGroup(3));
									Cutout.Bottom = FCString::Atof(*RectMatcher.GetCaptureGroup(4));
									if (Cutout.Right - Cutout.Left > 0.0f && Cutout.Bottom - Cutout.Top > 0.0f)
									{
										NewDeviceInfo.Cutouts.Add(Cutout);
									}
								}
							}
						}
					}

					// Rounded corners live in the display dump (Android 12+); older devices simply report none.
					FString DisplayDumpOutput;
					const FString DisplayDumpCommand = FString::Printf(TEXT("-s %s shell dumpsys display"), *SerialNumber);
					if (ExecuteAdbCommand(*DisplayDumpCommand, &DisplayDumpOutput))
					{
						DisplayDumpOutput = DisplayDumpOutput.ToLower();
						// Corners for the primary panel only: cut at the second display record so foldable cover panels cannot contribute.
						const int32 FirstRecord = DisplayDumpOutput.Find(TEXT("displaydeviceinfo"));
						if (FirstRecord != INDEX_NONE)
						{
							const int32 SecondRecord = DisplayDumpOutput.Find(TEXT("displaydeviceinfo"), ESearchCase::CaseSensitive, ESearchDir::FromStart, FirstRecord + 1);
							if (SecondRecord != INDEX_NONE)
							{
								DisplayDumpOutput.LeftInline(SecondRecord);
							}
						}
						const FRegexPattern CornerPattern(TEXT("roundedcorner\\{position=(\\w+),\\s*radius=(\\d+),\\s*center=point\\((\\d+),\\s*(\\d+)\\)\\}"));
						FRegexMatcher CornerMatcher(CornerPattern, DisplayDumpOutput);
						int32 SeenPositionsMask = 0;
						while (CornerMatcher.FindNext())
						{
							const FString PositionName = CornerMatcher.GetCaptureGroup(1);
							int32 Position = INDEX_NONE;
							if (PositionName == TEXT("topleft")) { Position = 0; }
							else if (PositionName == TEXT("topright")) { Position = 1; }
							else if (PositionName == TEXT("bottomright")) { Position = 2; }
							else if (PositionName == TEXT("bottomleft")) { Position = 3; }
							// The dump can repeat the block; keep the first valid occurrence per position.
							if (Position == INDEX_NONE || (SeenPositionsMask & (1 << Position)) != 0)
							{
								continue;
							}

							FAndroidDeviceRoundedCorner Corner;
							Corner.Position = Position;
							Corner.Radius = FCString::Atof(*CornerMatcher.GetCaptureGroup(2));
							Corner.CenterX = FCString::Atof(*CornerMatcher.GetCaptureGroup(3));
							Corner.CenterY = FCString::Atof(*CornerMatcher.GetCaptureGroup(4));
							if (Corner.Radius > 0.0f)
							{
								SeenPositionsMask |= 1 << Position;
								NewDeviceInfo.RoundedCorners.Add(Corner);
							}
						}
					}
				}

				NewDeviceInfo.DeviceId = MoveTemp(DeviceId);
				NewDeviceInfo.AvdName = MoveTemp(AvdName);
				NewDeviceInfo.bAuthorizedDevice = bAuthorized;
				NewDeviceInfo.SerialNumber = MoveTemp(SerialNumber);

				// add the device to the map
				{
					FScopeLock ScopeLock(DeviceMapLock);

					if (!Device)
					{
						Device = &DeviceMap.Add(NewDeviceInfo.DeviceId);
					}

					*Device = MoveTemp(NewDeviceInfo);
				}
			}
			
			CurrentlyConnectedDevices.Add(Device->DeviceId);
		}

		for (FString& AvdName : AvdNames)
		{
			if (bStopRequested.load(std::memory_order_relaxed))
			{
				return;
			}

			FString DeviceId = TEXT("avd-") + AvdName;
			FAndroidDeviceInfo* Device = DeviceMap.Find(DeviceId);
			
			if (!Device || !Device->SerialNumber.IsEmpty())
			{
				FString Architecture;
				
				if (!FFileHelper::LoadFileToStringWithLineVisitor(*FPaths::Combine(AvdHomePath, AvdName + TEXT(".avd"), TEXT("config.ini")), [&](FStringView Line)
				{
					if (int32 Separator; Line.FindChar('=', Separator))
					{
						if (FStringView Key = Line.Left(Separator).TrimStartAndEnd(); Key == TEXT("hw.cpu.arch"))
						{
							Architecture = AbiToArchitecture(Line.RightChop(Separator + 1).TrimStartAndEnd());
						}
					}
				}))
				{
					continue;
				}

				FAndroidDeviceInfo NewDeviceInfo
				{
					.DeviceId = MoveTemp(DeviceId),
					.AvdName = MoveTemp(AvdName),
					.Architecture = MoveTemp(Architecture),
					.GLESExtensions = TEXT("GL_KHR_texture_compression_astc_ldr"),
					.GLESVersion = 0x30001,
					.bAuthorizedDevice = true,
					.VulkanVersion = TEXT("1.1.0")
				};
				
				{
					FScopeLock ScopeLock(DeviceMapLock);

					if (!Device)
					{
						Device = &DeviceMap.Add(NewDeviceInfo.DeviceId);
					}

					*Device = MoveTemp(NewDeviceInfo);
				}
			}
			
			CurrentlyConnectedDevices.Add(Device->DeviceId);
		}

		// loop through the previously connected devices list and remove any that aren't still connected from the updated DeviceMap
		TArray<FString> DevicesToRemove;

		for (const auto& Pair : DeviceMap)
		{
			if (!CurrentlyConnectedDevices.Contains(Pair.Key))
			{
				if (TcpMessagingModule && Pair.Value.HostMessageBusPort != 0)
				{
					TcpMessagingModule->RemoveOutgoingConnection(FString::Printf(TEXT("127.0.0.1:%d"), Pair.Value.HostMessageBusPort));
				}

				DevicesToRemove.Add(Pair.Key);
			}
		}

		{
			FScopeLock ScopeLock(DeviceMapLock);

			for (const FString& Device : DevicesToRemove)
			{
				DeviceMap.Remove(Device);
			}
		}
	}

private:
	mutable UE::FEventCount StopEvent;
	std::atomic_bool bStopRequested = false;

	// path to the adb command
	FString ADBPath;
	FString AvdHomePath;
	FString GetPropCommand;
	bool bGetExtensionsViaSurfaceFlinger;

	TMap<FString,FAndroidDeviceInfo>& DeviceMap;
	FCriticalSection* DeviceMapLock;

	FCriticalSection* ADBPathCheckLock;
	bool bHasADBPath;
	std::atomic_bool bForceCheck;

	ITcpMessagingModule* TcpMessagingModule;
};

class FAndroidDeviceDetection : public IAndroidDeviceDetection
{
public:

	FAndroidDeviceDetection() 
		: DetectionThread(nullptr)
		, DetectionThreadRunnable(nullptr)
	{
		// create and fire off our device detection thread
		DetectionThreadRunnable = new FAndroidDeviceDetectionRunnable(DeviceMap, &DeviceMapLock, &ADBPathCheckLock);
		DetectionThread = FRunnableThread::Create(DetectionThreadRunnable, TEXT("FAndroidDeviceDetectionRunnable"));
	}

	virtual ~FAndroidDeviceDetection()
	{
		if (DetectionThreadRunnable && DetectionThread)
		{
			DetectionThreadRunnable->Stop();
			DetectionThread->WaitForCompletion();
		}
	}

	virtual void Initialize(const TCHAR* InSDKDirectoryEnvVar, const TCHAR* InSDKRelativeExePath, const TCHAR* InGetPropCommand, bool InbGetExtensionsViaSurfaceFlinger) override
	{
		SDKDirEnvVar = InSDKDirectoryEnvVar;
		SDKRelativeExePath = InSDKRelativeExePath;
		GetPropCommand = InGetPropCommand;
		bGetExtensionsViaSurfaceFlinger = InbGetExtensionsViaSurfaceFlinger;
		UpdateADBPath();
	}

	virtual const TMap<FString,FAndroidDeviceInfo>& GetDeviceMap() override
	{
		return DeviceMap;
	}

	virtual FCriticalSection* GetDeviceMapLock() override
	{
		return &DeviceMapLock;
	}

	virtual FString GetADBPath() override
	{
		FScopeLock PathUpdateLock(&ADBPathCheckLock);
		return ADBPath;
	}

	virtual void UpdateADBPath() override
	{
		FScopeLock PathUpdateLock(&ADBPathCheckLock);

		FString AndroidHomeDirectory = FPlatformMisc::GetEnvironmentVariable(*SDKDirEnvVar);
		FString AndroidUserHomeDirectory = FPlatformMisc::GetEnvironmentVariable(TEXT("ANDROID_USER_HOME"));
		FString AndroidEmulatorHomeDirectory = FPlatformMisc::GetEnvironmentVariable(TEXT("ANDROID_EMULATOR_HOME"));
		FString AndroidAvdHomeDirectory = FPlatformMisc::GetEnvironmentVariable(TEXT("ANDROID_AVD_HOME"));

#if PLATFORM_MAC || PLATFORM_LINUX
		if (AndroidHomeDirectory.IsEmpty() || AndroidUserHomeDirectory.IsEmpty() || AndroidEmulatorHomeDirectory.IsEmpty() || AndroidAvdHomeDirectory.IsEmpty())
		{
#if PLATFORM_LINUX
			// didn't find ANDROID_HOME, so parse the .bashrc file on Linux
			FArchive* FileReader = IFileManager::Get().CreateFileReader(*FString("~/.bashrc"));
#else
			// didn't find ANDROID_HOME, so parse the .zshrc file on MAC
			FArchive* FileReader = IFileManager::Get().CreateFileReader(*FString([@"~/.zshrc" stringByExpandingTildeInPath]));
			if (!FileReader)
			{
				// Fallbacks
				FileReader = IFileManager::Get().CreateFileReader(*FString([@"~/.bashrc" stringByExpandingTildeInPath]));
				if (!FileReader)
				{
					FileReader = IFileManager::Get().CreateFileReader(*FString([@"~/.bash_profile" stringByExpandingTildeInPath]));
					UE_LOGF(LogCore, Warning, ".zshrc is missing. Falling back to .bash_profile.");
				}
				else
				{
					UE_LOGF(LogCore, Warning, ".zshrc is missing. Falling back to .bashrc.");
				}
			}
#endif
			if (FileReader)
			{
				const int64 FileSize = FileReader->TotalSize();
				ANSICHAR* AnsiContents = (ANSICHAR*)FMemory::Malloc(FileSize + 1);
				FileReader->Serialize(AnsiContents, FileSize);
				FileReader->Close();
				delete FileReader;

				AnsiContents[FileSize] = 0;
				TArray<FString> Lines;
				FString(ANSI_TO_TCHAR(AnsiContents)).ParseIntoArrayLines(Lines);
				FMemory::Free(AnsiContents);

				auto UpdateEnvironmentVariable = [](const FString& Line, const TCHAR* Key, FString& Value)
				{
					if (Value.IsEmpty() && Line.StartsWith(FString::Printf(TEXT("export %s="), Key)))
					{
						FString Directory;
						Line.Split(TEXT("="), NULL, &Directory);
						Directory.ReplaceInline(TEXT("\""), TEXT(""));
						Value = MoveTemp(Directory);
						setenv(TCHAR_TO_ANSI(Key), TCHAR_TO_ANSI(*Value), 1);
						return true;
					}

					return false;
				};

				for (int32 Index = Lines.Num()-1; Index >=0; Index--)
				{
					if (UpdateEnvironmentVariable(Lines[Index], *SDKDirEnvVar, AndroidHomeDirectory))
					{
						continue;
					}
					else if (UpdateEnvironmentVariable(Lines[Index], TEXT("ANDROID_USER_HOME"), AndroidUserHomeDirectory))
					{
						continue;
					}
					else if (UpdateEnvironmentVariable(Lines[Index], TEXT("ANDROID_EMULATOR_HOME"), AndroidEmulatorHomeDirectory))
					{
						continue;
					}
					else if (UpdateEnvironmentVariable(Lines[Index], TEXT("ANDROID_AVD_HOME"), AndroidAvdHomeDirectory))
					{
						continue;
					}
				}
			}
		}
#endif

		if (!AndroidHomeDirectory.IsEmpty())
		{
			ADBPath = FPaths::Combine(*AndroidHomeDirectory, SDKRelativeExePath);

			// if it doesn't exist then just clear the path as we might set it later
			if (!FPaths::FileExists(ADBPath))
			{
				ADBPath.Empty();
			}
		}
		else
		{
			ADBPath.Empty();
		}

		if (AndroidAvdHomeDirectory.IsEmpty())
		{
			if (AndroidEmulatorHomeDirectory.IsEmpty())
			{
				if (AndroidUserHomeDirectory.IsEmpty())
				{
					AndroidUserHomeDirectory = FPaths::Combine(FPlatformProcess::UserHomeDir(), TEXT(".android"));
				}
				
				AndroidEmulatorHomeDirectory = MoveTemp(AndroidUserHomeDirectory);
			}
			
			AndroidAvdHomeDirectory = FPaths::Combine(AndroidEmulatorHomeDirectory, TEXT("avd"));
		}

		AvdHomePath = MoveTemp(AndroidAvdHomeDirectory);
		
		DetectionThreadRunnable->UpdatePaths(ADBPath, AvdHomePath, GetPropCommand, bGetExtensionsViaSurfaceFlinger);
	}

private:

	// path to the adb command (local)
	FString ADBPath;

	FString SDKDirEnvVar;
	FString SDKRelativeExePath;
	FString AvdHomePath;
	FString GetPropCommand;
	bool bGetExtensionsViaSurfaceFlinger;

	FRunnableThread* DetectionThread;
	FAndroidDeviceDetectionRunnable* DetectionThreadRunnable;

	TMap<FString,FAndroidDeviceInfo> DeviceMap;
	FCriticalSection DeviceMapLock;
	FCriticalSection ADBPathCheckLock;
};


/**
 * Holds the target platform singleton.
 */
static TMap<FString, FAndroidDeviceDetection*> AndroidDeviceDetectionSingletons;


/**
 * Module for detecting android devices.
 */
class FAndroidDeviceDetectionModule : public IAndroidDeviceDetectionModule
{
public:
	/**
	 * Destructor.
	 */
	~FAndroidDeviceDetectionModule( )
	{
		for (auto It : AndroidDeviceDetectionSingletons)
		{
			delete It.Value;
		}
		AndroidDeviceDetectionSingletons.Empty();
	}

	virtual IAndroidDeviceDetection* GetAndroidDeviceDetection(const TCHAR* OverridePlatformName) override
	{
		FString Key(OverridePlatformName);
		FAndroidDeviceDetection* Value = AndroidDeviceDetectionSingletons.FindRef(Key);
		if (Value == nullptr)
		{
			Value = AndroidDeviceDetectionSingletons.Add(Key, new FAndroidDeviceDetection());
		}
		return Value;
	}
};


IMPLEMENT_MODULE( FAndroidDeviceDetectionModule, AndroidDeviceDetection);
