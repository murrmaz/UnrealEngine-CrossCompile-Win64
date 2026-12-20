// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Delegates/IDelegateInstance.h"
#include "Templates/SharedPointer.h"
#include "Templates/UnrealTemplate.h"

class FUICommandInfo;
class UClass;

namespace UE::CurveEditor
{
	class FPromotedFilterContainer;
}

namespace UE::MarkingMenus::SequencerMenus
{
	/**
	 * Gives every filter of GetCurveEditorFilterClasses() that the Curve Editor does not promote itself a command in
	 * CurveEditorFilterCommandContextName, and binds those commands in every Curve Editor created afterwards. Like the Curve
	 * Editor's Euler filter command, each one applies its filter at once, with the settings the Filter window last used, to
	 * the selected keys, or to every curve when no key is selected.
	 */
	class FCurveEditorFilterCommands : public FNoncopyable
	{
	public:
		/** Call once FCurveEditorCommands is registered: the commands' binding context is a child of its context. */
		FCurveEditorFilterCommands();
		~FCurveEditorFilterCommands();

	private:
		TSharedRef<UE::CurveEditor::FPromotedFilterContainer> Filters;
		FDelegateHandle EditorExtensionHandle;
	};

	/** The native Curve Editor filter classes that can be applied, sorted by name. */
	TArray<UClass*> GetCurveEditorFilterClasses();

	/** The command that applies InFilterClass, the Curve Editor's own or one FCurveEditorFilterCommands added, or null. */
	TSharedPtr<FUICommandInfo> FindCurveEditorFilterCommand(const UClass* InFilterClass);
}
