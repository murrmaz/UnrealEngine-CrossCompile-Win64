// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialInterfaceEditorEvents.h"

#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstance.h"
#include "Serialization/Archive.h"
#include "UObject/ObjectVersion.h"
#include "UObject/RenderingObjectVersion.h"
#include "UObject/UE5MainStreamObjectVersion.h"
#include "UObject/UE5ReleaseStreamObjectVersion.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialInterfaceEditorEvents)

#if WITH_EDITORONLY_DATA
void FMaterialInterfaceEditorEvents::SerializeEditor(FArchive& Ar)
{
	// Modern saves and CDO DeclareCustomVersions serialize no editor data here; only legacy archives need MaterialBuild.
	const bool bLegacySavedCachedData =
		Ar.CustomVer(FUE5MainStreamObjectVersion::GUID) >= FUE5MainStreamObjectVersion::MaterialSavedCachedData &&
		Ar.CustomVer(FUE5ReleaseStreamObjectVersion::GUID) < FUE5ReleaseStreamObjectVersion::MaterialInterfaceSavedCachedData;
	checkf(!bLegacySavedCachedData && (!Ar.IsLoading() || Ar.UEVer() >= VER_UE4_ADD_LINEAR_COLOR_SAMPLER),
		TEXT("Loading a legacy material archive needs MaterialBuild, which reads its editor data"));
	checkf(!Ar.IsLoading() || !GetOwner().IsA<UMaterialInstance>() || Ar.CustomVer(FUE5ReleaseStreamObjectVersion::GUID) >= FUE5ReleaseStreamObjectVersion::MaterialLayerStacksAreNotParameters,
		TEXT("Loading a legacy material instance archive needs MaterialBuild, which reads its static parameters"));
}

void FMaterialInterfaceEditorEvents::SerializeLegacyStaticParameters(FArchive& Ar)
{
	checkf(false, TEXT("Loading a legacy material instance archive needs MaterialBuild, which reads its static parameters"));
}

void FMaterialInterfaceEditorEvents::SerializeEditorOnly(FArchive& Ar)
{
	// Only loading old MD_Volume materials upgrades data here; modern saves and CDO DeclareCustomVersions serialize nothing.
	const UMaterial* Material = Cast<UMaterial>(&GetOwner());
	checkf(!Ar.IsLoading() || !Material || Material->MaterialDomain != MD_Volume || Ar.CustomVer(FRenderingObjectVersion::GUID) >= FRenderingObjectVersion::VolumeExtinctionBecomesRGB,
		TEXT("Loading a legacy volume material needs MaterialBuild, which upgrades its inputs"));
}
#endif // WITH_EDITORONLY_DATA
