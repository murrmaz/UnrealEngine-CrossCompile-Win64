// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "NDIMediaModule.h"

#include "Containers/StringConv.h"
#include "GenericPlatform/GenericPlatformMisc.h"
#include "HAL/PlatformFile.h"
#include "HAL/PlatformProcess.h"
#include "IMediaIOCoreModule.h"
#include "IMediaModule.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/MessageDialog.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "NDIDeviceProvider.h"
#include "NDIMediaAPI.h"
#include "NDIMediaLog.h"
#include "NDIMediaSettings.h"
#include "NDISourceFinder.h"
#include "Player/NDIMediaStreamPlayer.h"
#include "Player/NDIStreamReceiverManager.h"

#if PLATFORM_LINUX
#include <dlfcn.h>
#elif PLATFORM_WINDOWS
#include "Windows/WindowsHWrapper.h"
#endif

DEFINE_LOG_CATEGORY(LogNDIMedia);

#define LOCTEXT_NAMESPACE "NDIMediaModule"

namespace UE::NDIMedia::Private
{
	/**
	 * Loads the NDI runtime library, reporting the platform's reason in OutFailureReason when it cannot be loaded.
	 *
	 * A missing NDI runtime is an expected condition rather than a failure, but FUnixPlatformProcess::GetDllHandle
	 * reports it as a warning, which alone is enough to raise a build health issue. It offers no silent variant
	 * and no way to return the reason, which dlopen exposes only through dlerror. Linux therefore calls dlopen
	 * directly so this module can report that reason at its own verbosity. The handle remains compatible with
	 * FreeDllHandle and GetDllExport, which are dlclose and dlsym on that platform.
	 *
	 * Only Unix needs this. FWindowsPlatformProcess::GetDllHandle already logs a failure at Log verbosity and
	 * FMacPlatformProcess::GetDllHandle does not log at all.
	 *
	 * The handle counts one reference to the library, which FNDIMediaRuntimeLibrary releases. Windows looks up a
	 * library that is already loaded for that: FWindowsPlatformProcess::GetDllHandle returns one loaded from the
	 * same path without counting a reference.
	 */
	void* LoadRuntimeLibrary(const FString& InLibraryPath, FString& OutFailureReason)
	{
#if PLATFORM_LINUX
		// Mirrors FUnixPlatformProcess::GetDllHandle: resolve the path, settle on RTLD_GLOBAL for a library that
		// is not an Unreal module, then let the loader search its own paths for a bare library name.
		const FString AbsolutePath = FPaths::ConvertRelativePathToFull(InLibraryPath);

		dlerror();
		void* Handle = dlopen(TCHAR_TO_UTF8(*AbsolutePath), RTLD_LAZY | RTLD_GLOBAL);
		if (Handle == nullptr && !InLibraryPath.Contains(TEXT("/")))
		{
			Handle = dlopen(TCHAR_TO_UTF8(*InLibraryPath), RTLD_LAZY | RTLD_GLOBAL);
		}

		if (Handle == nullptr)
		{
			if (const char* Error = dlerror())
			{
				OutFailureReason = UTF8_TO_TCHAR(Error);
			}
		}

		return Handle;
#else
#if PLATFORM_WINDOWS
		// The same test and the same path as GetDllHandle, so that it never finds a loaded library this missed.
		if (IPlatformFile::GetPlatformPhysical().FileExists(*InLibraryPath))
		{
			HMODULE Module = nullptr;
			if (::GetModuleHandleExW(0, *FPaths::ConvertRelativePathToFull(InLibraryPath), &Module))
			{
				return Module;
			}
		}
#endif
		return FPlatformProcess::GetDllHandle(*InLibraryPath);
#endif
	}
}

FNDIMediaRuntimeLibrary::FNDIMediaRuntimeLibrary(const FString& InLibraryPath)
{
	LibraryPath = InLibraryPath;

	if (LibraryPath.IsEmpty())
	{
		UE_LOGF(LogNDIMedia, Warning, "Unable to load NDI runtime library: Specified Path is empty.");
		LoadFailureReason = TEXT("The path of the NDI runtime library is empty.");
		return;
	}

	const FString LibraryDirectory = FPaths::GetPath(LibraryPath);
	FPlatformProcess::PushDllDirectory(*LibraryDirectory);
	FString FailureReason;
	LibHandle = UE::NDIMedia::Private::LoadRuntimeLibrary(LibraryPath, FailureReason);
	FPlatformProcess::PopDllDirectory(*LibraryDirectory);

	if (LibHandle)
	{
		typedef const NDIlib_v5* (*NDIlib_v5_load_ptr)(void);
		if (const NDIlib_v5_load_ptr NDILib_v5_load = reinterpret_cast<NDIlib_v5_load_ptr>(FPlatformProcess::GetDllExport(LibHandle, TEXT("NDIlib_v5_load"))))
		{
			Lib = NDILib_v5_load();
			if (Lib != nullptr)
			{
				// Not required, but "correct" (see the SDK documentation)
				if (Lib->initialize())
				{
					UE_LOGF(LogNDIMedia, Log, "NDI runtime library loaded and initialized: \"%ls\".", *LibraryPath);
				}
				else
				{
					Lib = nullptr;
					UE_LOGF(LogNDIMedia, Warning, "Unable to initialize NDI library from \"%ls\".", *LibraryPath);
					LoadFailureReason = FString::Printf(TEXT("The NDI library from \"%s\" could not be initialized."), *LibraryPath);
				}
			}
			else
			{
				UE_LOGF(LogNDIMedia, Warning, "Unable to load NDI runtime library interface via \"NDIlib_v5_load\" from \"%ls\".", *LibraryPath);
				LoadFailureReason = FString::Printf(TEXT("\"%s\" did not give its interface through NDIlib_v5_load."), *LibraryPath);
			}
		}
		else
		{
			UE_LOGF(LogNDIMedia, Warning, "Unable to load NDI runtime library entry point: \"NDIlib_v5_load\" from \"%ls\".", *LibraryPath);
			LoadFailureReason = FString::Printf(TEXT("\"%s\" has no NDIlib_v5_load entry point."), *LibraryPath);
		}
	}
	else if (FailureReason.IsEmpty())
	{
		// Below Warning because the library simply not being present is expected wherever the NDI SDK was never
		// installed. Everything above this point is a warning, since the library was found but is unusable.
		UE_LOGF(LogNDIMedia, Log, "Unable to load NDI runtime library: \"%ls\".", *LibraryPath);
		LoadFailureReason = FString::Printf(TEXT("\"%s\" could not be loaded. The log may have the cause."), *LibraryPath);
	}
	else
	{
		UE_LOGF(LogNDIMedia, Log, "Unable to load NDI runtime library: \"%ls\". %ls", *LibraryPath, *FailureReason);
		LoadFailureReason = FString::Printf(TEXT("\"%s\" could not be loaded. %s"), *LibraryPath, *FailureReason);
	}

	if (Lib == nullptr && LibHandle != nullptr)
	{
		FPlatformProcess::FreeDllHandle(LibHandle);
		LibHandle = nullptr;
	}
}

FNDIMediaRuntimeLibrary::~FNDIMediaRuntimeLibrary()
{
	if (Lib != nullptr)
	{
		// Not required, but nice.
		Lib->destroy();
	}

	// Free the dll handle
	if (LibHandle != nullptr)
	{
		FPlatformProcess::FreeDllHandle(LibHandle);
	}
}

void FNDIMediaModule::StartupModule()
{
	// supported platforms
	SupportedPlatforms.Add(TEXT("Windows"));
	SupportedPlatforms.Add(TEXT("Mac"));
	SupportedPlatforms.Add(TEXT("Linux"));

	// supported schemes
	SupportedUriSchemes.Add(TEXT("ndi")); // Also in NdiDeviceProvider.cpp
	
#if UE_EDITOR
	if (UNDIMediaSettings* Settings = GetMutableDefault<UNDIMediaSettings>())
	{
		Settings->OnSettingChanged().AddRaw(this, &FNDIMediaModule::OnNDIMediaSettingsChanged);
	}
#endif

	// register player factory
    if (IMediaModule* MediaModule = FModuleManager::LoadModulePtr<IMediaModule>("Media"))
    {
    	MediaModule->RegisterPlayerFactory(*this);
    }

	// Created before the runtime library check below so GetStreamReceiverManager() stays valid when NDI is unavailable.
	StreamReceiverManager = MakeShared<FNDIStreamReceiverManager>();

	if (!LoadModuleDependencies())
	{
		// An absent NDI runtime only means the feature is unavailable, which is expected without the SDK installed.
		// Logging an error would fail any commandlet, since a non-zero error count becomes a non-zero exit code.
		UE_LOGF(LogNDIMedia, Log, "Unable to load \"" NDILIB_LIBRARY_NAME "\" from the specified location(s).");
		return;
	}

	RegisterDeviceProvider();
}

void FNDIMediaModule::ShutdownModule()
{
#if UE_EDITOR
	if (UObjectInitialized())
	{
		UNDIMediaSettings* Settings = GetMutableDefault<UNDIMediaSettings>();
		Settings->OnSettingChanged().RemoveAll(this);
	}
#endif	

	// unregister player factory
	if (IMediaModule* MediaModule = FModuleManager::GetModulePtr<IMediaModule>("Media"))
	{
		MediaModule->UnregisterPlayerFactory(*this);
	}

	UnregisterDeviceProvider();

	StreamReceiverManager.Reset();

	NDILib.Reset();
}

void FNDIMediaModule::RegisterDeviceProvider()
{
	if (DeviceProvider.IsValid())
	{
		return;
	}

	DeviceProvider = MakeShared<FNDIDeviceProvider>();
	IMediaIOCoreModule::Get().RegisterDeviceProvider(DeviceProvider.Get());
}

void FNDIMediaModule::UnregisterDeviceProvider()
{
	if (!DeviceProvider.IsValid())
	{
		return;
	}

	if (IMediaIOCoreModule::IsAvailable())
	{
		IMediaIOCoreModule::Get().UnregisterDeviceProvider(DeviceProvider.Get());
	}

	DeviceProvider.Reset();
}

TSharedPtr<FNDISourceFinder> FNDIMediaModule::GetFindInstance()
{
	if (!FindInstance)
	{
		FindInstance = MakeShared<FNDISourceFinder>(NDILib);
	}
	else
	{
		FindInstance->Validate(NDILib);
	}
	return FindInstance;
}

bool FNDIMediaModule::CanPlayUrl(const FString& Url, const IMediaOptions* Options, TArray<FText>* OutWarnings, TArray<FText>* OutErrors) const
{
	return GetPlayabilityConfidenceScore(Url, Options, OutWarnings, OutErrors) > 0 ? true : false;
}

int32 FNDIMediaModule::GetPlayabilityConfidenceScore(const FString& Url, const IMediaOptions* Options, TArray<FText>* OutWarnings, TArray<FText>* OutErrors) const
{
	FString Scheme;
	FString Location;

	// check scheme
	if (!Url.Split(TEXT("://"), &Scheme, &Location, ESearchCase::CaseSensitive))
	{
		if (OutErrors != nullptr)
		{
			OutErrors->Add(LOCTEXT("NoSchemeFound", "No URI scheme found"));
		}

		return 0;
	}

	if (!SupportedUriSchemes.Contains(Scheme))
	{
		if (OutErrors != nullptr)
		{
			OutErrors->Add(FText::Format(LOCTEXT("SchemeNotSupported", "The URI scheme '{0}' is not supported"), FText::FromString(Scheme)));
		}

		return 0;
	}

	// Report no confidence while the runtime library is unloaded, rather than handing out players
	// that cannot receive anything.
	if (!NDILib.IsValid() || !NDILib->IsLoaded())
	{
		if (OutErrors != nullptr)
		{
			OutErrors->Add(LOCTEXT("RuntimeLibraryNotLoaded", "The NDI runtime library is not loaded"));
		}

		return 0;
	}

	return 100;
}

TSharedPtr<IMediaPlayer> FNDIMediaModule::CreatePlayer(IMediaEventSink& InEventSink)
{
	return MakeShared<FNDIMediaStreamPlayer>(InEventSink);
}

FText FNDIMediaModule::GetDisplayName() const
{
	return LOCTEXT("MediaPlayerFactory_DisplayName", "NDI");
}

FName FNDIMediaModule::GetPlayerName() const
{
	static FName PlayerName(TEXT("NDIMedia"));
	return PlayerName;
}

const FGuid FNDIMediaModule::PlayerPluginGUID(0xc25ed21c, 0x1a7f4320, 0x8e898ae5, 0xb0f6aea2);

FGuid FNDIMediaModule::GetPlayerPluginGUID() const
{
	return PlayerPluginGUID;
}

const TArray<FString>& FNDIMediaModule::GetSupportedPlatforms() const
{
	return SupportedPlatforms;
}

TArray<FString> FNDIMediaModule::GetSupportedUriSchemes() const
{
	return SupportedUriSchemes;
}

bool FNDIMediaModule::SupportsFeature(EMediaFeature Feature) const
{
	return Feature == EMediaFeature::AudioSamples ||
			Feature == EMediaFeature::MetadataTracks ||
			Feature == EMediaFeature::VideoSamples;
}

namespace UE::NDIMedia::Private
{
	static const TCHAR* DefaultLibraryName = TEXT(NDILIB_LIBRARY_NAME);
	static const TCHAR* DefaultVariableName = TEXT(NDILIB_REDIST_FOLDER);
	
	FString GetRuntimeLibraryFullPath(bool bInUseBundled = true, const FString& InPathOverride = FString())
	{
		FString LibraryPath;
	
		if (bInUseBundled)
		{
			LibraryPath = FPaths::Combine(IPluginManager::Get().FindPlugin(TEXT("NDIMedia"))->GetBaseDir(), TEXT("Binaries"), TEXT("ThirdParty"));
#if PLATFORM_WINDOWS
			LibraryPath = FPaths::Combine(LibraryPath, TEXT("Win64"));
#elif PLATFORM_MAC 
			LibraryPath = FPaths::Combine(LibraryPath, TEXT("Mac"));
#elif PLATFORM_LINUX
			LibraryPath = FPaths::Combine(LibraryPath, TEXT("Linux"));
#endif
		}
		else
		{
			LibraryPath = !InPathOverride.IsEmpty() ? InPathOverride : FPlatformMisc::GetEnvironmentVariable(DefaultVariableName);
		}

		return FPaths::Combine(LibraryPath, DefaultLibraryName);
	}

	void UpdateLibraryFullPath(UNDIMediaSettings* InSettings, const TSharedPtr<FNDIMediaRuntimeLibrary>& InNDILib)
	{
		if (InSettings)
		{
			if (InNDILib.IsValid() && InNDILib->IsLoaded())
			{
				InSettings->LibraryFullPath = InNDILib->LibraryPath;
			}
			else
			{
				InSettings->LibraryFullPath.Reset();
			}
		}
	}
}

bool FNDIMediaModule::LoadModuleDependencies()
{
	UNDIMediaSettings* Settings = GetMutableDefault<UNDIMediaSettings>();
	
	using namespace UE::NDIMedia::Private;
	FString LibraryPath = GetRuntimeLibraryFullPath(Settings->bUseBundledLibrary, Settings->LibraryDirectoryOverride);

	NDILib = MakeShared<FNDIMediaRuntimeLibrary>(LibraryPath);
	bool bIsLoaded = NDILib.IsValid() && NDILib->IsLoaded();

	// Fallback to bundled library if something was wrong with system one.
	if (!bIsLoaded && !Settings->bUseBundledLibrary)
	{
		LibraryPath = GetRuntimeLibraryFullPath();
		UE_LOGF(LogNDIMedia, Warning, "Falling back to bundled NDI runtime library: \"%ls\".", *LibraryPath);
		NDILib = MakeShared<FNDIMediaRuntimeLibrary>(LibraryPath);
		bIsLoaded = NDILib.IsValid() && NDILib->IsLoaded();
	}

	UpdateLibraryFullPath(Settings, NDILib);

	return bIsLoaded;
}

bool FNDIMediaModule::ReloadRuntimeLibrary(FString& OutFailureReason)
{
	using namespace UE::NDIMedia::Private;

	UNDIMediaSettings* Settings = GetMutableDefault<UNDIMediaSettings>();
	const FString LibraryPath = GetRuntimeLibraryFullPath(Settings->bUseBundledLibrary, Settings->LibraryDirectoryOverride);
	// The same file under another spelling must not be loaded again: both wrappers would share one handle.
	if (NDILib && NDILib->IsLoaded() && FPaths::IsSamePath(NDILib->LibraryPath, LibraryPath))
	{
		return true;
	}

	const TSharedPtr<FNDIMediaRuntimeLibrary> NewNDILib = MakeShared<FNDIMediaRuntimeLibrary>(LibraryPath);
	if (!NewNDILib->IsLoaded())
	{
		OutFailureReason = NewNDILib->LoadFailureReason;
		if (!NDILib || !NDILib->IsLoaded())
		{
			// No library is in use, so this one is kept for the reason of the most recent attempt.
			NDILib = NewNDILib;
			UpdateLibraryFullPath(Settings, NDILib);
		}
		return false;
	}

	NDILib = NewNDILib;
	UpdateLibraryFullPath(Settings, NDILib);

	// The library can become available after startup, and nothing is listed without the provider.
	RegisterDeviceProvider();
	return true;
}

#if UE_EDITOR
void FNDIMediaModule::OnNDIMediaSettingsChanged(UObject* InSettings, struct FPropertyChangedEvent& InPropertyChangedEvent)
{
	const UNDIMediaSettings* NDIMediaSettings = Cast<UNDIMediaSettings>(InSettings);
	if (!NDIMediaSettings)
	{
		return;
	}

	const FName Name = InPropertyChangedEvent.GetPropertyName();
	
	static const FName bUseBundledLibraryName = GET_MEMBER_NAME_CHECKED(UNDIMediaSettings, bUseBundledLibrary);
	static const FName LibraryDirectoryOverrideName = GET_MEMBER_NAME_CHECKED(UNDIMediaSettings, LibraryDirectoryOverride);

	if (Name == bUseBundledLibraryName || Name == LibraryDirectoryOverrideName)
	{
		OnRuntimeLibrarySettingsChanged(NDIMediaSettings);
	}
}

void FNDIMediaModule::OnRuntimeLibrarySettingsChanged(const UNDIMediaSettings* InSettings)
{
	using namespace UE::NDIMedia::Private;
	const FString NewLibraryPath = GetRuntimeLibraryFullPath(InSettings->bUseBundledLibrary, InSettings->LibraryDirectoryOverride);

	if (!NDILib || NDILib->LibraryPath != NewLibraryPath)
	{
		const TSharedPtr<FNDIMediaRuntimeLibrary> NewNDILib = MakeShared<FNDIMediaRuntimeLibrary>(NewLibraryPath);
		if (NewNDILib && NewNDILib->IsLoaded())
		{
			NDILib = NewNDILib;
			UpdateLibraryFullPath(GetMutableDefault<UNDIMediaSettings>(), NDILib);

			// The library can become available after startup, so the provider is registered here as
			// well. Without it the factory advertises full playability while GetDeviceProvider()
			// stays null, leaving source enumeration empty for the rest of the session.
			RegisterDeviceProvider();
		}
		else if (NDILib && NDILib->IsLoaded())
		{
			UE_LOGF(LogNDIMedia, Log, "Keeping current NDI runtime library: \"%ls\".", *NDILib->LibraryPath);
		}
		else
		{
			UE_LOGF(LogNDIMedia, Warning, "No NDI runtime library could be loaded.");
			UpdateLibraryFullPath(GetMutableDefault<UNDIMediaSettings>(), NDILib);

			// Defensive: a loaded library is never swapped out for one that fails, since that takes
			// the branch above and keeps the working library. Nothing can be enumerated without a
			// library, so do not leave a provider registered either way.
			UnregisterDeviceProvider();
		}
	}
	else
	{
		UE_LOGF(LogNDIMedia, Log, "NDI runtime library already loaded: \"%ls\".", *NewLibraryPath);
	}
}
#endif

#undef LOCTEXT_NAMESPACE
	
IMPLEMENT_MODULE(FNDIMediaModule, NDIMedia)
