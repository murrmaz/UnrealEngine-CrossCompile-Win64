// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Nanite/NaniteMeshDataSection.h"

#if WITH_EDITORONLY_DATA

#include "StaticMeshSection.h"

namespace Nanite
{

// The static mesh conversions copy MAX_STATIC_TEXCOORDS UV channels between the two section types
static_assert(MAX_MESH_DATA_TEXCOORDS == MAX_STATIC_TEXCOORDS);

FMeshDataSectionArray BuildMeshSections(const FStaticMeshSectionArray& InSections)
{
	FMeshDataSectionArray Sections;
	Sections.Reserve(InSections.Num());

	for (const FStaticMeshSection& InSection : InSections)
	{
		FMeshDataSection& Section = Sections.Emplace_GetRef();
		FMemory::Memzero(Section);

		Section.Flags = EMeshDataSectionFlags::None;

		if (InSection.bEnableCollision)
		{
			Section.Flags |= EMeshDataSectionFlags::EnableCollision;
		}

		if (InSection.bCastShadow)
		{
			Section.Flags |= EMeshDataSectionFlags::CastShadow;
		}

		if (InSection.bForceOpaque)
		{
			Section.Flags |= EMeshDataSectionFlags::ForceOpaque;
		}

		if (InSection.bAffectDistanceFieldLighting)
		{
			Section.Flags |= EMeshDataSectionFlags::AffectDistanceFieldLighting;
		}

		if (InSection.bVisibleInRayTracing)
		{
			Section.Flags |= EMeshDataSectionFlags::VisibleInRayTracing;
		}

		Section.MaterialIndex = InSection.MaterialIndex;
		Section.FirstIndex = InSection.FirstIndex;
		Section.NumTriangles = InSection.NumTriangles;
		Section.MinVertexIndex = InSection.MinVertexIndex;
		Section.MaxVertexIndex = InSection.MaxVertexIndex;

		for (uint32 Index = 0; Index < MAX_STATIC_TEXCOORDS; ++Index)
		{
			Section.Weights[Index] = InSection.Weights[Index];
			Section.UVDensities[Index] = InSection.UVDensities[Index];
		}
	}

	return Sections;
}

FStaticMeshSectionArray BuildStaticMeshSections(const FMeshDataSectionArray& InSections)
{
	FStaticMeshSectionArray Sections;
	Sections.Reserve(InSections.Num());

	for (const FMeshDataSection& InSection : InSections)
	{
		FStaticMeshSection& Section = Sections.Emplace_GetRef();
		FMemory::Memzero(Section);

		Section.bEnableCollision				= EnumHasAnyFlags(InSection.Flags, EMeshDataSectionFlags::EnableCollision);
		Section.bCastShadow						= EnumHasAnyFlags(InSection.Flags, EMeshDataSectionFlags::CastShadow);
		Section.bForceOpaque					= EnumHasAnyFlags(InSection.Flags, EMeshDataSectionFlags::ForceOpaque);
		Section.bAffectDistanceFieldLighting	= EnumHasAnyFlags(InSection.Flags, EMeshDataSectionFlags::AffectDistanceFieldLighting);
		Section.bVisibleInRayTracing			= EnumHasAnyFlags(InSection.Flags, EMeshDataSectionFlags::VisibleInRayTracing);

		Section.MaterialIndex = InSection.MaterialIndex;
		Section.FirstIndex = InSection.FirstIndex;
		Section.NumTriangles = InSection.NumTriangles;
		Section.MinVertexIndex = InSection.MinVertexIndex;
		Section.MaxVertexIndex = InSection.MaxVertexIndex;

		for (uint32 Index = 0; Index < MAX_STATIC_TEXCOORDS; ++Index)
		{
			Section.Weights[Index] = InSection.Weights[Index];
			Section.UVDensities[Index] = InSection.UVDensities[Index];
		}
	}

	return Sections;
}

} // namespace Nanite

#endif // WITH_EDITORONLY_DATA
