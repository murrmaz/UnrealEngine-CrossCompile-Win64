// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Modules/ModuleManager.h"

#include "DataStorage/Features.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"

#include "VerseContentBrowserFactory.h"
#include "VerseContentBrowserStyle.h"

class FVerseTedsContentBrowserModule : public IModuleInterface
{
public:
	virtual void StartupModule() override
	{
		// The edits of the Verse content source call these modules of the VerseCodeModel plugin, which VerseContentBrowser.uplugin enables
		// and which loads in the same phase as this module, so the modules load here before any edit
		FModuleManager::Get().LoadModuleChecked("VerseCodeModel");
		FModuleManager::Get().LoadModuleChecked("VerseCodeModelTextEditor");
		FModuleManager::Get().LoadModuleChecked("VerseCodeModelTransactions");
		FModuleManager::Get().LoadModuleChecked("VerseCodeModelUtilities");

		// UVerseContentBrowserFactory registers the Verse content source after TEDS registers its factories
		FVerseContentBrowserStyle::Register();
	}

	virtual void ShutdownModule() override
	{
		using namespace UE::Editor::DataStorage;

		ICoreProvider* Storage = GetMutableDataStorageFeature<ICoreProvider>(StorageFeatureName);
		if (Storage && Storage->IsAvailable())
		{
			if (UVerseContentBrowserFactory* Factory = Storage->FindFactory<UVerseContentBrowserFactory>())
			{
				Factory->Shutdown();
			}
		}

		FVerseContentBrowserStyle::Unregister();
	}
};

IMPLEMENT_MODULE(FVerseTedsContentBrowserModule, VerseTedsContentBrowser);
