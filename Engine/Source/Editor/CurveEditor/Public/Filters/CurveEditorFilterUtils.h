// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/ContainersFwd.h"
#include "Templates/SharedPointerFwd.h"

#define UE_API CURVEEDITOR_API

class FCurveEditor;
class UCurveEditorFilterBase;

struct FCurveModelID;
struct FKeyHandleSet;

namespace UE::CurveEditor::FilterUtils
{
	/**
	 * Applies the filter as the filter dialog's Apply button does: to the selected keys, else to every key of every curve in the
	 * Curve Editor, inside one curve snapshot, then selects the keys the filter returns when keys were selected. Opens no
	 * transaction of its own; the caller opens one around it.
	 */
	UE_API void ApplyFilter(const TSharedRef<FCurveEditor>& InCurveEditor, UCurveEditorFilterBase& InFilter);

	/** Applies the filter to the supplied keys; with bResetSelection, selects the keys the filter returns in their place. */
	UE_API void ApplyFilter(
		const TSharedRef<FCurveEditor>& InCurveEditor,
		UCurveEditorFilterBase& InFilter,
		const TMap<FCurveModelID, FKeyHandleSet>& InSelectedKeys,
		bool bResetSelection
		);
}

#undef UE_API
