// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "StaticMeshSection.h"

#include "Interfaces/ITargetPlatform.h"
#include "Serialization/Archive.h"
#include "UObject/RenderingObjectVersion.h"

static void SerializeSection(FArchive& Ar, FStaticMeshSection& Section, bool bEditorOnlyFields)
{
	// Note: this is all derived data, native versioning is not needed, but be sure to bump STATICMESH_DERIVEDDATA_VER when modifying!
	Ar << Section.MaterialIndex;
	Ar << Section.FirstIndex;
	Ar << Section.NumTriangles;
	Ar << Section.MinVertexIndex;
	Ar << Section.MaxVertexIndex;
	Ar << Section.bEnableCollision;
	Ar << Section.bCastShadow;

	if(
		!(Ar.IsLoading() &&
		  Ar.CustomVer(FRenderingObjectVersion::GUID) < FRenderingObjectVersion::StaticMeshSectionForceOpaqueField)
	  )
	{
		Ar << Section.bForceOpaque;
	}

#if WITH_EDITORONLY_DATA
	if (bEditorOnlyFields)
	{
		for (int32 UVIndex = 0; UVIndex < MAX_STATIC_TEXCOORDS; ++UVIndex)
		{
			Ar << Section.UVDensities[UVIndex];
			Ar << Section.Weights[UVIndex];
		}
	}
#endif

	Ar << Section.bVisibleInRayTracing;
	Ar << Section.bAffectDistanceFieldLighting;
}

FArchive& operator<<(FArchive& Ar, FStaticMeshSection& Section)
{
	bool bEditorOnlyFields = false;
#if WITH_EDITORONLY_DATA
	bEditorOnlyFields = (!Ar.IsCooking() && !Ar.IsFilterEditorOnly()) || (Ar.IsCooking() && Ar.CookingTarget()->HasEditorOnlyData());
#endif
	SerializeSection(Ar, Section, bEditorOnlyFields);
	return Ar;
}

void SerializeStaticMeshSections(FArchive& Ar, FStaticMeshSectionArray& Sections, bool bEditorOnlyFields)
{
	Sections.CountBytes(Ar);

	int32 Num = Sections.Num();
	Ar << Num;
	if (Ar.IsLoading())
	{
		if (Num < 0)
		{
			Ar.SetError();
			return;
		}
		Sections.Empty(Num);
		Sections.AddDefaulted(Num);
	}

	for (FStaticMeshSection& Section : Sections)
	{
		SerializeSection(Ar, Section, bEditorOnlyFields);
	}
}
