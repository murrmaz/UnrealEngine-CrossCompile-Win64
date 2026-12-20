// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "HAL/Platform.h"
#include "HAL/UnrealMemory.h"
#include "Misc/CoreMiscDefines.h"
#include "Components.h"
#include "Containers/Array.h"
#include "Containers/ContainerAllocationPolicies.h"

#define UE_API RENDERASSETS_API

class FArchive;
template <typename T> struct TIsContiguousContainer;
template <typename T> struct TIsZeroConstructType;

/**
 * A set of static mesh triangles which are rendered with the same material.
 */
struct FStaticMeshSection
{
	/** The index of the material with which to render this section. */
	int32 MaterialIndex;

	/** Range of vertices and indices used when rendering this section. */
	uint32 FirstIndex;
	uint32 NumTriangles;
	uint32 MinVertexIndex;
	uint32 MaxVertexIndex;

	/** If true, collision is enabled for this section. */
	bool bEnableCollision;

	/** If true, this section will cast a shadow. */
	bool bCastShadow;
	/** If true, this section will be visible in ray tracing effects. */
	bool bVisibleInRayTracing;
	/** If true, this section will affect lighting methods that use Distance Fields. */
	bool bAffectDistanceFieldLighting;
	/** If true, this section will be considered opaque in ray tracing effects. */
	bool bForceOpaque;
#if WITH_EDITORONLY_DATA
	/** The UV channel density in LocalSpaceUnit / UV Unit. */
	float UVDensities[MAX_STATIC_TEXCOORDS];

	/** The weights to apply to the UV density, based on the area. */
	float Weights[MAX_STATIC_TEXCOORDS];
#endif

	/** Constructor. */
	FStaticMeshSection()
		: MaterialIndex(0)
		, FirstIndex(0)
		, NumTriangles(0)
		, MinVertexIndex(0)
		, MaxVertexIndex(0)
		, bEnableCollision(false)
		, bCastShadow(true)
		, bVisibleInRayTracing(true)
		, bAffectDistanceFieldLighting(true)
		, bForceOpaque(false)
	{
#if WITH_EDITORONLY_DATA
		FMemory::Memzero(UVDensities);
		FMemory::Memzero(Weights);
#endif
	}

	/** Serializer. */
	UE_API friend FArchive& operator<<(FArchive& Ar,FStaticMeshSection& Section);
};

class FStaticMeshSectionArray : public TArray<FStaticMeshSection, TInlineAllocator<1>>
{
	using Super = TArray<FStaticMeshSection, TInlineAllocator<1>>;
public:
	using Super::Super;
};

template <>
struct TIsZeroConstructType<FStaticMeshSectionArray> : TIsZeroConstructType<TArray<FStaticMeshSection, TInlineAllocator<1>>>
{
};
template <>
struct TIsContiguousContainer<FStaticMeshSectionArray> : TIsContiguousContainer<TArray<FStaticMeshSection, TInlineAllocator<1>>>
{
};

/**
 * Serializes the sections in the same format as operator<< on the array. bEditorOnlyFields says whether the stream holds
 * the editor-only fields of each section: on load it must match what was saved.
 */
UE_API void SerializeStaticMeshSections(FArchive& Ar, FStaticMeshSectionArray& Sections, bool bEditorOnlyFields);

#undef UE_API
