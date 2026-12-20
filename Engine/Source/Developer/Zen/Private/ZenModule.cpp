// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ZenCurl.h"

#include "Async/Mutex.h"
#include "Async/UniqueLock.h"
#include "Modules/ModuleManager.h"
#include "ThirdParty/UECurl.h"

DEFINE_LOG_CATEGORY_STATIC(LogZenModule, Log, All);

namespace UE::Zen::Private
{

static FMutex CurlInitializeMutex;
static UE::Curl::FCurlInitializeData CurlInitializeData;

void InitializeCurl()
{
	TUniqueLock Lock(CurlInitializeMutex);
	CURLcode InitResult = (CURLcode)UE::Curl::ConditionalInitialize(CurlInitializeData);
	if (InitResult != CURLE_OK)
	{
		UE_LOGF(LogZenModule, Warning, "Zen could not initialize libcurl (result=%d).", (int32)InitResult);
	}
}

void ShutDownCurl()
{
	TUniqueLock Lock(CurlInitializeMutex);
	UE::Curl::ConditionalShutdown(CurlInitializeData);
}

} // namespace UE::Zen::Private

class FZenModule
	: public IModuleInterface
{
public:
	// IModuleInterface interface
	virtual void StartupModule() override
	{
		FModuleManager::Get().LoadModuleChecked(TEXT("Sockets"));
		UE::Zen::Private::InitializeCurl();
	}
	virtual void ShutdownModule() override
	{
		UE::Zen::Private::ShutDownCurl();
	}
};

IMPLEMENT_MODULE(FZenModule, Zen)
