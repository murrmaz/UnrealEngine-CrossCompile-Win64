// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/ArrayView.h"
#include "Misc/Optional.h"
#include "Templates/SharedPointer.h"
#include "VerseAssetActions.h"

namespace VerseContentBrowser
{
	/**
	 * Open the delete dialog of the Verse Browser for Items and for the loaded assets of AssetDelete, which can be null. Returns the choice of
	 * the user, or none after a cancel. The dialog lists every item, so one dialog covers Verse code and assets, and it keeps the steps of the
	 * delete dialog of the old Content Browser for assets which other assets use. The modal window waits for a user, so the caller skips it
	 * in an unattended editor
	 */
	TOptional<FVerseAssetDeleteChoice> OpenDeleteDialog(TConstArrayView<FVerseEditItem> Items, const TSharedPtr<FVerseAssetDelete>& AssetDelete);
} // namespace VerseContentBrowser
