// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once
#include "Component/AnimNextComponent.h"
#include "Module/AnimNextModule.h"
#include "Module/UAFWeakSystemReference.h"
#include "UAF/UAFAssetData.h"

struct FAnimMixerUtils
{
	static void RegisterUAFSystem(UUAFComponent* InComponent)
	{
		if (InComponent)
		{
			InComponent->RegisterSystem();
		}
	}

	static void UnregisterUAFSystem(UUAFComponent* InComponent)
	{
		if (InComponent)
		{
			InComponent->UnregisterSystem();
		}
	}

	static void SetUAFComponentModule(UUAFComponent* InComponent, TObjectPtr<const UUAFSystem> InModule)
	{
		if (InComponent && InModule)
		{
			InComponent->SetAssetFromObject(InModule);
		}
	}

	static UE::UAF::FSystemAssetHandle GetUAFComponentAssetData(UUAFComponent* InComponent)
	{
		return InComponent ? InComponent->AssetData : UE::UAF::FSystemAssetHandle();
	}

	static void SetUAFComponentAssetData(UUAFComponent* InComponent, const UE::UAF::FSystemAssetHandle& InAssetData)
	{
		if (InComponent)
		{
			InComponent->SetAssetInternal(UE::UAF::FSystemAssetHandle(InAssetData));
		}
	}

	static bool IsUAFModuleValid(UUAFComponent* InComponent)
	{
		return InComponent ? InComponent->IsModuleValid() : false;
	}

	// Null when the component has no running system
	static TObjectPtr<const UUAFSystem> GetUAFModule(UUAFComponent* InComponent)
	{
		return IsUAFModuleValid(InComponent) ? InComponent->GetSystemReference().GetSystem() : nullptr;
	}
	
};
