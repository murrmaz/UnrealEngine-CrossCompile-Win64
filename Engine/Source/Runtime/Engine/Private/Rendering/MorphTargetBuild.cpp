// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Rendering/MorphTargetBuild.h"

#include "Rendering/MorphTargetData.h"
#include "Rendering/SkeletalMeshLODRenderData.h"

#if WITH_EDITOR
#include "Rendering/SkeletalMeshLODModel.h"
#endif

extern int32 GSkinCacheRecomputeTangents;

namespace UE::MorphTargetBuild
{

bool NeedsTangents(bool bRecomputeTangents, ESkinVertexColorChannel VertexMaskChannel)
{
	if (GSkinCacheRecomputeTangents > 0 && (bRecomputeTangents || GSkinCacheRecomputeTangents == 1))
	{
		return VertexMaskChannel != ESkinVertexColorChannel::None;
	}
	return true;
}

TArray<FMorphTargetVertexRange, TInlineAllocator<16>> GetVertexRanges(TConstArrayView<FSkelMeshRenderSection> RenderSections)
{
	TArray<FMorphTargetVertexRange, TInlineAllocator<16>> Ranges;
	Ranges.Reserve(RenderSections.Num());
	for (const FSkelMeshRenderSection& RenderSection : RenderSections)
	{
		FMorphTargetVertexRange& Range = Ranges.AddDefaulted_GetRef();
		Range.FirstVertex = RenderSection.BaseVertexIndex;
		Range.NumVertices = RenderSection.NumVertices;
		Range.bNeedsTangents = NeedsTangents(RenderSection.bRecomputeTangent, RenderSection.RecomputeTangentsVertexMaskChannel);
		Range.bCanSkipTangentsOnGPU = RenderSection.bRecomputeTangent && RenderSection.RecomputeTangentsVertexMaskChannel == ESkinVertexColorChannel::None;
	}
	return Ranges;
}

#if WITH_EDITOR
void PopulateDeltas(
	FMorphTargetLODModel& OutModel,
	TConstArrayView<FMorphTargetDelta> Deltas,
	TConstArrayView<FSkelMeshSection> Sections,
	bool bCompareNormal,
	bool bGeneratedByReductionSetting,
	float InPositionThreshold)
{
	const FMorphTargetDelta* ExistingBegin = OutModel.Vertices.GetData();
	const FMorphTargetDelta* ExistingEnd = ExistingBegin + OutModel.Vertices.Num();
	const FMorphTargetDelta* InputBegin = Deltas.GetData();
	const FMorphTargetDelta* InputEnd = InputBegin + Deltas.Num();
	const bool bAliasesExistingVertices =
		Deltas.Num() > 0 &&
		OutModel.Vertices.Num() > 0 &&
		InputBegin < ExistingEnd &&
		ExistingBegin < InputEnd;

	TArray<FMorphTargetDelta> AliasedDeltasCopy;
	if (bAliasesExistingVertices)
	{
		AliasedDeltasCopy.Append(Deltas.GetData(), Deltas.Num());
		Deltas = AliasedDeltasCopy;
	}
	else
	{
		OutModel.NumBaseMeshVerts = Deltas.Num();
	}

	OutModel.Vertices.Reset(Deltas.Num());
	OutModel.SectionIndices.Reset();
	OutModel.bGeneratedByEngine = bGeneratedByReductionSetting;

	const float PositionThresholdSquared = FMath::Square(InPositionThreshold);
	for (const FMorphTargetDelta& Delta : Deltas)
	{
		if (Delta.PositionDelta.SizeSquared() > PositionThresholdSquared ||
			(bCompareNormal && Delta.TangentZDelta.SizeSquared() > 0.01f))
		{
			OutModel.Vertices.Add(Delta);
			for (int32 SectionIdx = 0; SectionIdx < Sections.Num(); ++SectionIdx)
			{
				if (OutModel.SectionIndices.Contains(SectionIdx))
				{
					continue;
				}
				const uint32 BaseVertexBufferIndex = static_cast<uint32>(Sections[SectionIdx].GetVertexBufferIndex());
				const uint32 LastVertexBufferIndex = BaseVertexBufferIndex + Sections[SectionIdx].GetNumVertices();
				if (BaseVertexBufferIndex <= Delta.SourceIdx && Delta.SourceIdx < LastVertexBufferIndex)
				{
					OutModel.SectionIndices.AddUnique(SectionIdx);
					break;
				}
			}
		}
	}

	// Sequential base-mesh vertex order is required by CPU blend iterators and codec batch encoding.
	OutModel.Vertices.Sort(
		[](const FMorphTargetDelta& A, const FMorphTargetDelta& B)
		{
			return A.SourceIdx < B.SourceIdx;
		});

	OutModel.Vertices.Shrink();
	OutModel.NumVertices = OutModel.Vertices.Num();
}
#endif // WITH_EDITOR

}
