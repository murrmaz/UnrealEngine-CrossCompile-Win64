// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Materials/MaterialInstance.h"
#include "Materials/MaterialInterfaceEditorEvents.h"
#include "StaticParameterSet.h"

#include "MaterialInstanceEditorEvents.generated.h"

#if WITH_EDITORONLY_DATA
/** The static parameters of UMaterialInstance as old assets saved them. FMaterialInstanceEditorEvents moves them where they are now while the asset loads. */
UPARTIAL(UMaterialInstance)
struct FMaterialInstanceLegacyBuildData
{
	GENERATED_BODY()

	UPROPERTY()
	FStaticParameterSet StaticParameters_DEPRECATED;
};
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
/** The editor build steps of material instances: the load of legacy data, and the check of their cached expression data before the cook saves it. */
UPARTIAL(UMaterialInstance)
struct FMaterialInstanceEditorEvents : public FMaterialInterfaceEditorEvents
{
	GENERATED_BODY()

	virtual void SerializeEditor(FArchive& Ar) override;
	virtual void SerializeLegacyStaticParameters(FArchive& Ar) override;
	virtual void ValidateCachedExpressionData(FMaterialCachedExpressionData& CachedData) override;
};
#endif // WITH_EDITOR
