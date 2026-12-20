// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Modules/ModuleManager.h"

namespace UE::DerivedData::Private
{

class FNetworkCacheStoresModule final : public IModuleInterface
{
public:
	void StartupModule() final
	{
		FModuleManager& ModuleManager = FModuleManager::Get();

		// Required to guarantee that DesktopPlatform shuts down after the network cache stores.
		// Without this, waiting for active cache requests on shutdown can fail to reauthenticate.
		ModuleManager.LoadModuleChecked("DesktopPlatform");

		// Required to guarantee that SSL shuts down after the network cache stores.
		// Without this, waiting for active cache requests on shutdown can crash when accessing SSL.
		ModuleManager.LoadModuleChecked("SSL");

		// Required to guarantee that Zen starts up before the first cache store uses it and shuts down after
		// the network cache stores. Linking to Zen does not start it, and without this the Zen cache store can
		// send requests after Zen has shut down its HTTP client.
		ModuleManager.LoadModuleChecked("Zen");
	}
};

} // UE::DerivedData::Private

IMPLEMENT_MODULE(UE::DerivedData::Private::FNetworkCacheStoresModule, NetworkCacheStores);
