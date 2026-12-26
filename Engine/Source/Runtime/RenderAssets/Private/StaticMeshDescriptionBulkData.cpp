// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Engine/StaticMeshDescriptionBulkData.h"

#include "StaticMeshDescription.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(StaticMeshDescriptionBulkData)

UStaticMeshDescriptionBulkData::UStaticMeshDescriptionBulkData()
{
#if WITH_EDITORONLY_DATA
	const bool bTransient = true;
	PreallocatedMeshDescription = CreateDefaultSubobject<UStaticMeshDescription>(TEXT("MeshDescription"), bTransient);
#endif
}
