// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "DataStorage/Handles.h"
#include "Internationalization/Text.h"
#include "Templates/Function.h"
#include "Textures/SlateIcon.h"
#include "UObject/Object.h"
#include "UObject/ObjectMacros.h"

#include "ContentSourceAddNewMenuContext.generated.h"

namespace UE::Editor::ContentBrowser
{
	// An item to create in the current folder of a view, as the Add menu of SAssetView does: the view shows a new tile with the name
	// selected for the user to replace, then creates the item with the name the user commits
	struct UE_INTERNAL FNewItemRequest
	{
		// The name the tile starts with
		FString DefaultName;

		// The icon of the tile
		FSlateIcon Icon;

		// Returns false, with the reason, for a name the item can't take. The tile keeps the name until the user fixes it
		TFunction<bool(const FString& Name, FText& OutError)> VerifyName;

		// Creates the item with the committed name
		TFunction<void(const FString& Name)> Create;
	};
}

/** The context of the Add menu of a content source (IContentSource::GetAddNewMenuName): what it creates in, and how its entries start a new item */
UCLASS(MinimalAPI)
class UContentSourceAddNewMenuContext : public UObject
{
	GENERATED_BODY()

public:
	/** The folders the view shows, the current folder first. The menu creates in the first */
	TArray<UE::Editor::DataStorage::RowHandle> CurrentFolders;

	/** Shows the new tile of the request in the first of CurrentFolders */
	TFunction<void(UE::Editor::ContentBrowser::FNewItemRequest Request)> BeginNewItem;
};
