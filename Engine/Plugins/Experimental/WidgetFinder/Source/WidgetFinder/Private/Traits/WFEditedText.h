// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/UnrealString.h"

namespace UE::WidgetFinder::Private
{
	class IWidgetWatcher;

	/**
	 * The text an editable widget shows. While its text is bound, GetText returns the bound value and only GetPlainText has what was typed.
	 * A read-only one can hold a whole log that its GetText leaves out, so its shown text is not copied. Text typed before
	 * it became read-only is therefore missing here, and a read-only rich text keeps its markup, which an editable one does not.
	 * GetPlainText joins lines with the platform's line ending, which is turned back into a line feed.
	 */
	template <typename EditableType>
	FString GetShownText(const EditableType& Editable, bool bIsReadOnly)
	{
		return bIsReadOnly ? Editable.GetText().ToString() : Editable.GetPlainText().ToString().Replace(LINE_TERMINATOR, TEXT("\n"), ESearchCase::CaseSensitive);
	}

	/** Has the focused editable text and the box around it extracted again as the user types, which invalidates neither when the text is bound. */
	IWidgetWatcher& GetEditedTextWatcher();
}
