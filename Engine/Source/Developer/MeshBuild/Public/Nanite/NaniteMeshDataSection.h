// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Templates/PimplPtr.h"

#define UE_API MESHBUILD_API

// The mesh sections and curve ranges the Nanite builder reads. Static mesh sections convert to and from these here;
// Engine converts skeletal mesh sections (Nanite::BuildMeshSections in NaniteResources.h). A cooked game never reads
// them: the built Nanite data keeps only what the GPU reads.

class FStaticMeshSectionArray;

namespace Nanite
{

struct FCurveIndex
{
	uint32 Offset;
	uint32 Count;
};

enum class EMeshDataSectionFlags : uint32
{
	None = 0x0,

	// If set, collision is enabled for this section.
	EnableCollision = 1 << 1,

	// If set, this section will cast a shadow.
	CastShadow = 1 << 2, // Shared

	// If set, this section will be visible in ray tracing effects.
	VisibleInRayTracing = 1 << 3, // Shared

	// If set, this section will affect lighting methods that use distance fields.
	AffectDistanceFieldLighting = 1 << 4,

	// If set, this section will be considered opaque in ray tracing effects.
	ForceOpaque = 1 << 5,

	// If set, this section is selected.
	Selected = 1 << 6, // Skel

	// If set, this selection will recompute tangents at runtime.
	RecomputeTangents = 1 << 7, // Skel

	// If set, this section will store bone indices as 16 bit (as opposed to 8 bit).
	Use16BitBoneIndices = 1 << 8, // Skel

	// If set, this section will not be rendered.
	Disabled = 1 << 9, // Skel
};
ENUM_CLASS_FLAGS(EMeshDataSectionFlags)

// Must match MAX_STATIC_TEXCOORDS; the static mesh section conversions (NaniteMeshDataSection.cpp) assert it
#define MAX_MESH_DATA_TEXCOORDS 8

#if WITH_EDITOR
// The skinning and cloth data of a skeletal mesh section, defined in the Engine module with the skeletal mesh types.
struct FMeshSkinningData;
#endif

struct FMeshDataSection
{
	/** The index of the material with which to render this section. */
	int32 MaterialIndex; // Shared

	/** Range of vertices and indices used when rendering this section. */
	uint32 FirstIndex; // BaseIndex
	uint32 NumTriangles; // Shared
	uint32 MinVertexIndex; // BaseVertexIndex
	uint32 MaxVertexIndex;

	EMeshDataSectionFlags Flags = EMeshDataSectionFlags::None;

#if WITH_EDITOR
	// Set only for a section built from a skeletal mesh section; null for a static mesh section. Copying the section copies the data.
	TPimplPtr<FMeshSkinningData, EPimplPtrMode::DeepCopy> Skinning;
#endif

#if WITH_EDITORONLY_DATA
	// The UV channel density in LocalSpaceUnit / UV Unit.
	float UVDensities[MAX_MESH_DATA_TEXCOORDS];

	// The weights to apply to the UV density, based on the area.
	float Weights[MAX_MESH_DATA_TEXCOORDS];
#endif
};

class FMeshDataSectionArray : public TArray<FMeshDataSection, TInlineAllocator<1>>
{
	using Super = TArray<FMeshDataSection, TInlineAllocator<1>>;
public:
	using Super::Super;
};

#if WITH_EDITORONLY_DATA

// Converts static mesh sections to and from the builder's sections, copying the flags, ranges, UV densities and weights.
// The Nanite displaced mesh also converts when it loads its cooked sections with editor-only data.
UE_API FMeshDataSectionArray BuildMeshSections(const FStaticMeshSectionArray& InSections);
UE_API FStaticMeshSectionArray BuildStaticMeshSections(const FMeshDataSectionArray& InSections);

#endif // WITH_EDITORONLY_DATA

} // namespace Nanite

template <>
struct TIsZeroConstructType<Nanite::FMeshDataSectionArray> : TIsZeroConstructType<TArray<Nanite::FMeshDataSection, TInlineAllocator<1>>>
{
};

template <>
struct TIsContiguousContainer<Nanite::FMeshDataSectionArray> : TIsContiguousContainer<TArray<Nanite::FMeshDataSection, TInlineAllocator<1>>>
{
};

#undef UE_API
