// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialInstanceEditorEvents.h"

#include "Materials/MaterialCachedDataAnalysis.h"
#include "Materials/MaterialInterfaceEditorOnlyData.h"
#include "Serialization/Archive.h"
#include "UObject/FortniteMainBranchObjectVersion.h"
#include "UObject/UE5ReleaseStreamObjectVersion.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialInstanceEditorEvents)

#if WITH_EDITOR

void FMaterialInstanceEditorEvents::SerializeEditor(FArchive& Ar)
{
	UMaterialInstance& Instance = GetOwner();
	FStaticParameterSet& LegacyParameters = Instance.GetPartial<FMaterialInstanceLegacyBuildData>().StaticParameters_DEPRECATED;
	if (Ar.CustomVer(FUE5ReleaseStreamObjectVersion::GUID) < FUE5ReleaseStreamObjectVersion::MaterialLayerStacksAreNotParameters)
	{
		LegacyParameters.UpdateLegacyMaterialLayersData();
	}

	if (Ar.CustomVer(FFortniteMainBranchObjectVersion::GUID) < FFortniteMainBranchObjectVersion::TerrainLayerWeightsAreNotParameters)
	{
		LegacyParameters.UpdateLegacyTerrainLayerWeightData();
	}

	if (Ar.IsLoading() && !LegacyParameters.IsEmpty())
	{
		Instance.StaticParametersRuntime = MoveTemp(LegacyParameters.GetRuntime());
		Instance.GetEditorOnlyData()->StaticParameters = MoveTemp(LegacyParameters.EditorOnly);
		LegacyParameters.Empty();
	}
}

void FMaterialInstanceEditorEvents::SerializeLegacyStaticParameters(FArchive& Ar)
{
	UMaterialInstance& Instance = GetOwner();
	FStaticParameterSet LegacyParameters;
	LegacyParameters.SerializeLegacy(Ar);
	Instance.StaticParametersRuntime = MoveTemp(LegacyParameters.GetRuntime());
	Instance.GetEditorOnlyData()->StaticParameters = MoveTemp(LegacyParameters.EditorOnly);
}

void FMaterialInstanceEditorEvents::ValidateCachedExpressionData(FMaterialCachedExpressionData& CachedData)
{
	UE::MaterialBuild::ValidateMaterialCachedExpressionData(CachedData, GetOwner());
}

#endif // WITH_EDITOR
