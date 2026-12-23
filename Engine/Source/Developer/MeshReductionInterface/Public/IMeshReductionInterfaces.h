// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "IMeshReduction.h"
#include "IMeshReductionModule.h"
#include "MeshMerge/MeshProxySettings.h"

/** Data used for passing back the data resulting from a completed mesh merging operation*/
struct FMergeCompleteData
{
	/** Outer object to store/save UObjects */
	class UPackage* InOuter;
	/** Base package name for the proxy mesh UObjects */
	FString ProxyBasePackageName;
	/** Merge/Proxy settings structure */
	FMeshProxySettings InProxySettings;
	/** Callback delegate object used as a callback when the job finishes */
	FCreateProxyDelegate CallbackDelegate;
	/** List of Components containing imposter LODs */
	TArray<const UStaticMeshComponent*> ImposterComponents;
	/** List of Components incorporated into the Proxy Mesh */
	TArray<UStaticMeshComponent*> StaticMeshComponents;
	/** Base material to instance for the proxy material */
	UMaterialInterface* BaseMaterial;
};
