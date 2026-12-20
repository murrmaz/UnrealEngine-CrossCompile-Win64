// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#include "Profile/MediaProfileManager.h"
#include "MediaProfileModule.h"

#include "Engine/Engine.h"
#include "Modules/ModuleManager.h"
#include "MediaAssets/ProxyMediaOutput.h"
#include "MediaAssets/ProxyMediaSource.h"
#include "Misc/App.h"
#include "Misc/PackageName.h"
#include "Profile/MediaProfile.h"
#include "Profile/MediaProfileSettings.h"

#if WITH_EDITOR
#include "CoreGlobals.h"
#include "Editor.h"
#endif


IMediaProfileManager& IMediaProfileManager::Get()
{
	static FName NAME_MediaProfileModule = TEXT("MediaProfile");
	return FModuleManager::GetModuleChecked<IMediaProfileModule>(NAME_MediaProfileModule).GetProfileManager();
}


FMediaProfileManager::FMediaProfileManager()
	: CurrentMediaProfile(nullptr)
{
	if (UObjectInitialized())
	{
		if (FApp::CanEverRender() && GEngine && GEngine->IsInitialized())
		{
			MediaSourceProxies = ObjectPtrWrap(GetDefault<UMediaProfileSettings>()->LoadMediaSourceProxies());
			MediaOutputProxies = ObjectPtrWrap(GetDefault<UMediaProfileSettings>()->LoadMediaOutputProxies());
		}

#if WITH_EDITOR
		GetMutableDefault<UMediaProfileSettings>()->OnMediaProxiesChanged.AddRaw(this, &FMediaProfileManager::OnMediaProxiesChanged);
#endif
	}
}


FMediaProfileManager::~FMediaProfileManager()
{
#if WITH_EDITOR
	if (UObjectInitialized())
	{
		GetMutableDefault<UMediaProfileSettings>()->OnMediaProxiesChanged.RemoveAll(this);
	}
#endif
}


void FMediaProfileManager::AddReferencedObjects(FReferenceCollector& Collector)
{
	Collector.AddReferencedObject(CurrentMediaProfile);
	Collector.AddReferencedObjects(MediaSourceProxies);
	Collector.AddReferencedObjects(MediaOutputProxies);
}


UMediaProfile* FMediaProfileManager::GetCurrentMediaProfile() const
{
	return CurrentMediaProfile;
}


TArray<UProxyMediaSource*> FMediaProfileManager::GetAllMediaSourceProxy() const
{
	return ObjectPtrDecay(MediaSourceProxies);
}


TArray<UProxyMediaOutput*> FMediaProfileManager::GetAllMediaOutputProxy() const
{
	return ObjectPtrDecay(MediaOutputProxies);
}


void FMediaProfileManager::SetCurrentMediaProfile(UMediaProfile* InMediaProfile)
{
	MediaSourceProxies = ObjectPtrWrap(GetDefault<UMediaProfileSettings>()->LoadMediaSourceProxies());
	MediaOutputProxies = ObjectPtrWrap(GetDefault<UMediaProfileSettings>()->LoadMediaOutputProxies());

	UMediaProfile* Previous = CurrentMediaProfile;
	if (InMediaProfile != Previous)
	{
		if (Previous)
		{
			Previous->Reset();
		}

		if (InMediaProfile)
		{
#if WITH_EDITOR
			MatchMediaProxiesToMediaProfile(*InMediaProfile);
#endif
			InMediaProfile->Apply();
		}

		CurrentMediaProfile = InMediaProfile;
		MediaProfileChangedDelegate.Broadcast(Previous, InMediaProfile);
	}
}


FMediaProfileManager::FOnMediaProfileChanged& FMediaProfileManager::OnMediaProfileChanged()
{
	return MediaProfileChangedDelegate;
}


#if WITH_EDITOR
void FMediaProfileManager::OnMediaProxiesChanged()
{
	MediaSourceProxies = ObjectPtrWrap(GetDefault<UMediaProfileSettings>()->LoadMediaSourceProxies());
	MediaOutputProxies = ObjectPtrWrap(GetDefault<UMediaProfileSettings>()->LoadMediaOutputProxies());

	if (CurrentMediaProfile)
	{
		CurrentMediaProfile->Reset();
		CurrentMediaProfile->Apply();
	}
}

void FMediaProfileManager::MatchMediaProxiesToMediaProfile(const UMediaProfile& InMediaProfile)
{
	const bool bIsEditing = GIsEditor && !IsRunningCommandlet() && GEditor != nullptr && !GEditor->IsPlaySessionInProgress();
	// The default proxies are content of the MediaFrameworkUtilities plugin.
	if (!bIsEditing || !FPackageName::MountPointExists(TEXT("/MediaFrameworkUtilities/")))
	{
		return;
	}

	UMediaProfileSettings* Settings = GetMutableDefault<UMediaProfileSettings>();
	// Silent: the notification would apply the previous media profile again.
	constexpr bool bSilent = true;
	if (MediaSourceProxies.Num() != InMediaProfile.NumMediaSources())
	{
		Settings->FillDefaultMediaSourceProxies(InMediaProfile.NumMediaSources(), bSilent);
		MediaSourceProxies = ObjectPtrWrap(Settings->LoadMediaSourceProxies());
	}
	if (MediaOutputProxies.Num() != InMediaProfile.NumMediaOutputs())
	{
		Settings->FillDefaultMediaOutputProxies(InMediaProfile.NumMediaOutputs(), bSilent);
		MediaOutputProxies = ObjectPtrWrap(Settings->LoadMediaOutputProxies());
	}
}
#endif
