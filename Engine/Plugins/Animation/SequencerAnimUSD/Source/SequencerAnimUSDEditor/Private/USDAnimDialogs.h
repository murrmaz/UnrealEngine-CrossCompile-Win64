// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "Misc/FrameNumber.h"
#include "Misc/FrameRate.h"

class USequencerAnimUSDExportSettings;
class USequencerAnimUSDImportSettings;
struct FUSDAnimFile;

namespace UE::SequencerAnimUSD
{
	struct FImportRequest;

	/** What the export dialog lists about the export it sets up. */
	struct FExportDialogInfo
	{
		FString FilePath;
		FString SequenceName;
		TArray<FString> CharacterNames;
		FFrameRate DisplayRate;

		/** The display frames an export without a custom range bakes, end inclusive. */
		FFrameNumber PlaybackStart;
		FFrameNumber PlaybackEnd;
	};

	/** Shows the export settings in a details view, edited in place; returns false when the user cancels. */
	bool ShowExportDialog(const FExportDialogInfo& Info, USequencerAnimUSDExportSettings& Settings);

	/**
	 * Shows the file's header and the import settings, edited in place, next to a preview of what Request does with them that
	 * updates as they change. The specified frame starts at the file's export start. Each character row of the preview picks
	 * the character's target, which goes into Request.CharacterTargets. Returns false when the user cancels.
	 */
	bool ShowImportDialog(const FString& FilePath, const FUSDAnimFile& File, FImportRequest& Request, USequencerAnimUSDImportSettings& Settings);
}
