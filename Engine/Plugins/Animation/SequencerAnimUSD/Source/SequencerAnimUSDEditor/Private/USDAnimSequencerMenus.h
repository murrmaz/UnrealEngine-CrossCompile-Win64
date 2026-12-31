// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Delegates/IDelegateInstance.h"

namespace UE::SequencerAnimUSD
{
	/** The USD Animation entries of Sequencer's binding context menu, added through the Sequencer module's extender. */
	class FSequencerMenus
	{
	public:
		void Register();
		void Unregister();

	private:
		FDelegateHandle BindingMenuExtenderHandle;
	};
}
