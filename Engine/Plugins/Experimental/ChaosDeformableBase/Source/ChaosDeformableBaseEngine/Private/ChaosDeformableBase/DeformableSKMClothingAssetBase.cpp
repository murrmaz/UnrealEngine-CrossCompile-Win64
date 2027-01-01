// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ChaosDeformableBase/DeformableSKMClothingAssetBase.h"
#include "ChaosDeformableBase/DeformableAssetBase.h"
#include "ChaosDeformableBase/DeformableSimulationModelBase.h"
#include "UObject/FortniteMainBranchObjectVersion.h"

#if WITH_EDITOR
#include "ComponentReregisterContext.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/SkinnedAssetAsyncCompileUtils.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "SkeletalMeshEngineData.h"
#include "SkinnedMeshComponentScopes.h"
#include "Utils/ClothingMeshUtils.h"
#include "ClothingAsset.h"
#include "Framework/Notifications/NotificationManager.h"
#include "Widgets/Notifications/SNotificationList.h"
#endif  // #if WITH_EDITOR

#include UE_INLINE_GENERATED_CPP_BY_NAME(DeformableSKMClothingAssetBase)

DEFINE_LOG_CATEGORY_STATIC(LogChaosDeformableSKMClothing, Log, All);

#define LOCTEXT_NAMESPACE "DeformableSKMClothingAssetBase"

namespace UE::Chaos::Deformable::Private
{
	static FString MakeSimulationModelIdString(const FName Name, const FGuid Guid)
	{
		return FString::Format(TEXT("{0}-{1}"), { Name.ToString(), Guid.ToString() });
	}

#if WITH_EDITOR
	// Modified version of FLODUtilities::UnbindClothingAndBackup to only unbind specified assets
	static void UnbindClothingAndBackup(USkeletalMesh& SkeletalMesh, const UDeformableSKMClothingAssetBase& ClothingAsset, TArray<ClothingAssetUtils::FClothingAssetMeshBinding>& ClothingBindings)
	{
		ClothingBindings.Reset();

		if (SkeletalMesh.GetImportedModel())
		{
			auto UnbindClothingLODAndBackup = [&SkeletalMesh, &ClothingAsset](const int32 LODIndex, TArray<ClothingAssetUtils::FClothingAssetMeshBinding>& ClothingLODBindings)
				{
					ClothingLODBindings.Reset();

					TIndirectArray<FSkeletalMeshLODModel>& LODModels = SkeletalMesh.GetImportedModel()->LODModels;
					if (LODModels.IsValidIndex(LODIndex))
					{
						FSkeletalMeshLODModel& LODModel = LODModels[LODIndex];

						// Store and unbind this asset's bindings, including the sections bound without mapping data
						for (int32 SectionIndex = 0; SectionIndex < LODModel.Sections.Num(); ++SectionIndex)
						{
							FSkelMeshSection& Section = LODModel.Sections[SectionIndex];
							UClothingAssetBase* const SectionAsset = SkeletalMesh.GetPartial<FSkeletalMeshEngineData>().GetClothingAsset(Section.ClothingData.AssetGuid);
							if (SectionAsset == &ClothingAsset)
							{
								ClothingAssetUtils::FClothingAssetMeshBinding& Binding = ClothingLODBindings.AddDefaulted_GetRef();
								Binding.Asset = SectionAsset;
								Binding.LODIndex = LODIndex;
								Binding.SectionIndex = Section.OriginalDataSectionIndex;
								Binding.AssetInternalLodIndex = Section.ClothingData.AssetLodIndex;

								Binding.Asset->UnbindFromSkeletalMesh(&SkeletalMesh, LODIndex, SectionIndex);

								// Clear a section bound without mapping data, which the unbind leaves untouched
								Section.ClothingData.AssetGuid = FGuid();
								Section.ClothingData.AssetLodIndex = INDEX_NONE;
								Section.CorrespondClothAssetIndex = INDEX_NONE;

								FSkelMeshSourceSectionUserData& SectionUserData = LODModel.UserSectionsData.FindChecked(Binding.SectionIndex);
								SectionUserData.ClothingData.AssetGuid = FGuid();
								SectionUserData.ClothingData.AssetLodIndex = INDEX_NONE;
								SectionUserData.CorrespondClothAssetIndex = INDEX_NONE;
							}
						}
					}
				};

			for (int32 LODIndex = 0; LODIndex < SkeletalMesh.GetImportedModel()->LODModels.Num(); ++LODIndex)
			{
				TArray<ClothingAssetUtils::FClothingAssetMeshBinding> ClothingLODBindings;
				UnbindClothingLODAndBackup(LODIndex, ClothingLODBindings);
				ClothingBindings.Append(ClothingLODBindings);
			}
		}
	}

	// Modified version of FLODUtilities::RestoreClothingFromBackup to only rebind specified assets
	static void RestoreClothingFromBackup(USkeletalMesh& SkeletalMesh, const UDeformableSKMClothingAssetBase& ClothingAsset, TArray<ClothingAssetUtils::FClothingAssetMeshBinding>& ClothingBindings)
	{
		if (SkeletalMesh.GetImportedModel())
		{
			auto RestoreClothingLODFromBackup = [&SkeletalMesh, &ClothingAsset](const int32 LODIndex, TArray<ClothingAssetUtils::FClothingAssetMeshBinding>& ClothingBindings)
				{
					TIndirectArray<FSkeletalMeshLODModel>& LODModels = SkeletalMesh.GetImportedModel()->LODModels;
					if (LODModels.IsValidIndex(LODIndex))
					{
						FSkeletalMeshLODModel& LODModel = SkeletalMesh.GetImportedModel()->LODModels[LODIndex];
						for (ClothingAssetUtils::FClothingAssetMeshBinding& Binding : ClothingBindings)
						{
							if (Binding.LODIndex == LODIndex && Binding.Asset == &ClothingAsset)
							{
								for (int32 SectionIndex = 0; SectionIndex < LODModel.Sections.Num(); ++SectionIndex)
								{
									if (LODModel.Sections[SectionIndex].OriginalDataSectionIndex == Binding.SectionIndex)
									{
										if (Binding.Asset->BindToSkeletalMesh(&SkeletalMesh, Binding.LODIndex, SectionIndex, Binding.AssetInternalLodIndex))
										{
											// If successful set back the section user data
											FSkelMeshSourceSectionUserData& SectionUserData = LODModel.UserSectionsData.FindChecked(Binding.SectionIndex);
											SectionUserData.CorrespondClothAssetIndex = LODModel.Sections[SectionIndex].CorrespondClothAssetIndex;
											SectionUserData.ClothingData = LODModel.Sections[SectionIndex].ClothingData;
										}
										break;  // Found the section, next binding
									}
								}
							}
						}
					}
				};

			for (int32 LODIndex = 0; LODIndex < SkeletalMesh.GetImportedModel()->LODModels.Num(); ++LODIndex)
			{
				RestoreClothingLODFromBackup(LODIndex, ClothingBindings);
			}
		}
	}
#endif
}

#if WITH_EDITOR
namespace UE::Chaos::Deformable::Private
{
	constexpr uint16 FullySkinnedBlend = TNumericLimits<uint16>::Max();  // Blend word of a render vertex the simulation leaves skinned
	constexpr int32 MaxSourceVertexCount = 0xFFFF;  // FMeshToMeshVertData::SourceMeshVertIndices stores source vertices as uint16

	// Record of a render vertex the simulation leaves skinned
	static const FMeshToMeshVertData FullySkinnedVertData =
		{ FVector4f::Zero(), FVector4f::Zero(), FVector4f::Zero(), { 0, 0, 0, FullySkinnedBlend } };

	// A deformer mapping over the bound section's vertices, with the sim indices rebased into the concatenated simulation mesh on read
	struct FSectionDeformerMapping
	{
		int32 AssetModelIndex = INDEX_NONE;  // Bind order index of the owning asset model, for conflict counting. INDEX_NONE means no model set yet
		int32 NumInfluences = 0;  // Records per section vertex, zero until a mapping is set
		int32 VertexOffset = 0;  // Start of the owning model's vertices in the concatenated simulation mesh
		TConstArrayView<FVector3f> SimPositions;  // The owning model's simulation positions at the bound LOD
		TArray<FMeshToMeshVertData> ClothVertData;  // Section vertex major, NumInfluences records per vertex

		uint16 GetBlend(int32 SectionVertexIndex, int32 Influence) const
		{
			return ClothVertData[SectionVertexIndex * NumInfluences + Influence].SourceMeshVertIndices[3];
		}

		// Rebase a record's sim indices into the concatenated simulation mesh
		void Rebase(FMeshToMeshVertData& VertData) const
		{
			for (int32 Corner = 0; Corner < 3; ++Corner)
			{
				VertData.SourceMeshVertIndices[Corner] = (uint16)(VertData.SourceMeshVertIndices[Corner] + VertexOffset);
			}
		}

		FMeshToMeshVertData GetVertData(int32 SectionVertexIndex, int32 Influence) const
		{
			FMeshToMeshVertData VertData = ClothVertData[SectionVertexIndex * NumInfluences + Influence];
			Rebase(VertData);
			return VertData;
		}

		// Whether a record contributes to its render vertex, since a zero weight slot of a multi influence record may have no triangle
		bool IsWeighted(const FMeshToMeshVertData& VertData) const
		{
			return NumInfluences == 1 || VertData.Weight > 0.f;
		}

		// Whether a record deforms its render vertex
		bool IsDeforming(const FMeshToMeshVertData& VertData) const
		{
			return VertData.SourceMeshVertIndices[3] < FullySkinnedBlend && IsWeighted(VertData);
		}

		// Whether a weighted record of the section vertex lies over its simulation triangle, skinned or not.
		// A fully skinned fill record has zero barycentrics and covers nothing.
		bool IsCovering(int32 SectionVertexIndex) const
		{
			constexpr float BarycentricTolerance = 0.3f;  // Slack past a triangle edge as a fraction of the triangle height, so a vertex just outside a border or crease still counts
			for (int32 Influence = 0; Influence < NumInfluences; ++Influence)
			{
				const FMeshToMeshVertData& VertData = ClothVertData[SectionVertexIndex * NumInfluences + Influence];
				const FVector4f& BarycentricCoords = VertData.PositionBaryCoordsAndDist;
				if (IsWeighted(VertData) &&
					!FMath::IsNearlyZero(BarycentricCoords.X + BarycentricCoords.Y + BarycentricCoords.Z) &&
					FMath::Min3(BarycentricCoords.X, BarycentricCoords.Y, BarycentricCoords.Z) >= -BarycentricTolerance)
				{
					return true;
				}
			}
			return false;
		}

		// Whether every deforming record indexes the owning model's simulation vertices, since a stale mapping must not read another model's particles
		bool HasValidSimIndices(int32 NumModelVertices) const
		{
			for (const FMeshToMeshVertData& VertData : ClothVertData)
			{
				if (IsDeforming(VertData) &&
					FMath::Max3(VertData.SourceMeshVertIndices[0], VertData.SourceMeshVertIndices[1], VertData.SourceMeshVertIndices[2]) >= NumModelVertices)
				{
					return false;
				}
			}
			return true;
		}

		// Squared distance from a section vertex to the nearest simulation triangle of its deforming records
		double GetDistSquared(int32 SectionVertexIndex, const FVector3f& SectionPosition) const
		{
			const FVector Position(SectionPosition);
			double MinDistSquared = TNumericLimits<double>::Max();
			if (SimPositions.IsEmpty())
			{
				return MinDistSquared;  // A copied mapping of a model without a surface simulation mesh can't be measured
			}
			for (int32 Influence = 0; Influence < NumInfluences; ++Influence)
			{
				const FMeshToMeshVertData& VertData = ClothVertData[SectionVertexIndex * NumInfluences + Influence];
				if (IsDeforming(VertData))
				{
					const FVector PointOnTriangle = FMath::ClosestPointOnTriangleToPoint(
						Position,
						(FVector)SimPositions[VertData.SourceMeshVertIndices[0]],
						(FVector)SimPositions[VertData.SourceMeshVertIndices[1]],
						(FVector)SimPositions[VertData.SourceMeshVertIndices[2]]);
					MinDistSquared = FMath::Min(MinDistSquared, FVector::DistSquared(Position, PointOnTriangle));
				}
			}
			return MinDistSquared;
		}

		// Every record rebased into the concatenated simulation mesh
		TArray<FMeshToMeshVertData> ToSectionVertData() const
		{
			TArray<FMeshToMeshVertData> VertData = ClothVertData;
			for (FMeshToMeshVertData& Record : VertData)
			{
				Rebase(Record);
			}
			return VertData;
		}
	};

	// Whether the authored render vertices are the section's vertices in the same order, so the authored records already follow the section vertices
	static bool IsAlignedToSection(TConstArrayView<FVector3f> SectionPositions, TConstArrayView<FVector3f> AuthoredPositions)
	{
		bool bIsAligned = AuthoredPositions.Num() == SectionPositions.Num();
		for (int32 VertexIndex = 0; bIsAligned && VertexIndex < SectionPositions.Num(); ++VertexIndex)
		{
			bIsAligned = FVector3f::DistSquared(SectionPositions[VertexIndex], AuthoredPositions[VertexIndex]) <= UE_SMALL_NUMBER;
		}
		return bIsAligned;
	}

	// Select one deforming candidate per render vertex, by order of preference: 1) lowest average skinning blend, 2) covering the vertex, 3) nearest simulation triangle.
	// A vertex that no candidate deforms stays skinned.
	static TArray<FMeshToMeshVertData> ComposeDeformerMappings(TConstArrayView<FSectionDeformerMapping> Candidates, TConstArrayView<FVector3f> SectionPositions, int32& OutNumConflicts)
	{
		int32 NumInfluences = 0;
		for (const FSectionDeformerMapping& Candidate : Candidates)
		{
			NumInfluences = FMath::Max(NumInfluences, Candidate.NumInfluences);
		}

		const int32 NumSectionVertices = SectionPositions.Num();
		TArray<FMeshToMeshVertData> VertData;
		VertData.Init(FullySkinnedVertData, NumSectionVertices * NumInfluences);
		OutNumConflicts = 0;

		struct FRankedDeformer
		{
			const FSectionDeformerMapping* Mapping = nullptr;
			int32 Deformation = 0;  // Sum of the deforming influences' (FullySkinnedBlend - blend), compared as a stride average
			bool bIsCovering = false;
			double DistSquared = -1.;  // Negative until a tie measures it
		};
		// Cross multiplication compares the average blends of different strides.
		// Strict tests keep a full tie on the first candidate.
		auto RankDeformer = [SectionPositions](FRankedDeformer& Best, const FSectionDeformerMapping& Candidate, int32 Deformation, int32 VertexIndex)
			{
				bool bIsBetter = true;
				const bool bIsCovering = Candidate.IsCovering(VertexIndex);
				double DistSquared = -1.;
				if (const FSectionDeformerMapping* const BestMapping = Best.Mapping)
				{
					const int32 DeformationDifference = Deformation * BestMapping->NumInfluences - Best.Deformation * Candidate.NumInfluences;
					const bool bIsCoverageTie = !DeformationDifference && bIsCovering == Best.bIsCovering;
					if (bIsCoverageTie)
					{
						if (Best.DistSquared < 0.)
						{
							Best.DistSquared = BestMapping->GetDistSquared(VertexIndex, SectionPositions[VertexIndex]);
						}
						DistSquared = Candidate.GetDistSquared(VertexIndex, SectionPositions[VertexIndex]);
					}
					bIsBetter = DeformationDifference > 0 ||
						(!DeformationDifference && bIsCovering && !Best.bIsCovering) ||
						(bIsCoverageTie && DistSquared < Best.DistSquared);
				}
				if (bIsBetter)
				{
					Best = { &Candidate, Deformation, bIsCovering, DistSquared };
				}
			};

		TArray<int32, TInlineAllocator<8>> ClaimingAssetModels;
		for (int32 VertexIndex = 0; VertexIndex < NumSectionVertices; ++VertexIndex)
		{
			FRankedDeformer Selected;
			ClaimingAssetModels.Reset();
			for (const FSectionDeformerMapping& Candidate : Candidates)
			{
				int32 Deformation = 0;
				for (int32 Influence = 0; Influence < Candidate.NumInfluences; ++Influence)
				{
					const uint16 Blend = Candidate.GetBlend(VertexIndex, Influence);
					if (Blend < FullySkinnedBlend)
					{
						Deformation += FullySkinnedBlend - Blend;
					}
				}
				if (Deformation > 0)
				{
					ClaimingAssetModels.AddUnique(Candidate.AssetModelIndex);
					RankDeformer(Selected, Candidate, Deformation, VertexIndex);
				}
			}
			if (ClaimingAssetModels.Num() > 1)
			{
				++OutNumConflicts;
			}
			if (const FSectionDeformerMapping* const Winner = Selected.Mapping)  // An empty selection leaves the vertex on its fully skinned initial records
			{
				FMeshToMeshVertData* const OutVertData = VertData.GetData() + VertexIndex * NumInfluences;
				for (int32 Influence = 0; Influence < Winner->NumInfluences; ++Influence)
				{
					OutVertData[Influence] = Winner->GetVertData(VertexIndex, Influence);
				}
				if (NumInfluences > Winner->NumInfluences)
				{
					// The shader ignores the weight at stride one, so a promoted single record takes the full weight
					if (Winner->NumInfluences == 1)
					{
						OutVertData[0].Weight = 1.f;
					}
					// Pad the stride at zero weight with the winner's average blend, since the shader averages the blend over the whole stride.
					// The template is the first weighted slot, since a zero weight slot may have no triangle.
					int32 TemplateInfluence = 0;
					while (TemplateInfluence + 1 < Winner->NumInfluences && OutVertData[TemplateInfluence].Weight <= 0.f)
					{
						++TemplateInfluence;
					}
					FMeshToMeshVertData PadVertData = OutVertData[TemplateInfluence];
					PadVertData.Weight = 0.f;
					PadVertData.SourceMeshVertIndices[3] = (uint16)(FullySkinnedBlend - Selected.Deformation / Winner->NumInfluences);
					for (int32 Influence = Winner->NumInfluences; Influence < NumInfluences; ++Influence)
					{
						OutVertData[Influence] = PadVertData;
					}
				}
			}
		}
		return VertData;
	}
}  // End namespace UE::Chaos::Deformable::Private
#endif  // #if WITH_EDITOR

UDeformableSKMClothingAssetBase::UDeformableSKMClothingAssetBase(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	if (!IsTemplate())
	{
		UClothingAssetBase::AssetGuid = FGuid::NewGuid();
	}
}

int32 UDeformableSKMClothingAssetBase::GetNumSimulationModels(const UChaosDeformableAssetBase* Asset) const
{
	return Asset ? Asset->GetNumSimulationModels() : 0;
}

FName UDeformableSKMClothingAssetBase::GetSimulationModelNameForIndex(const UChaosDeformableAssetBase* Asset, int32 ModelIndex) const
{
	return Asset ? Asset->GetSimulationModelName(ModelIndex) : NAME_None;
}

FGuid UDeformableSKMClothingAssetBase::GetSimulationModelGuidForIndex(const UChaosDeformableAssetBase* Asset, int32 ModelIndex) const
{
	return Asset ? Asset->GetAssetGuid(ModelIndex) : FGuid();
}

bool UDeformableSKMClothingAssetBase::ModelHasBindableData(const UChaosDeformableAssetBase* Asset, int32 ModelIndex, int32 LODIndex) const
{
	if (Asset && ModelIndex >= 0 && ModelIndex < Asset->GetNumSimulationModels())
	{
		if (const TSharedPtr<const FChaosDeformableSimulationModelBase> SimulationModel = Asset->GetSimulationModel(ModelIndex))
		{
			if (LODIndex == INDEX_NONE)
			{
				return SimulationModel->GetNumLods() > 0;
			}
			return
				SimulationModel->IsValidLodIndex(LODIndex) &&
				SimulationModel->GetNumVertices(LODIndex) > 0 &&
				SimulationModel->GetNumTriangles(LODIndex) > 0;
		}
	}
	return false;
}

int32 UDeformableSKMClothingAssetBase::GetModelNumSimulationVertices(const UChaosDeformableAssetBase* Asset, int32 ModelIndex, int32 LODIndex) const
{
	const TSharedPtr<const FChaosDeformableSimulationModelBase> SimulationModel = (Asset && ModelIndex >= 0 && ModelIndex < Asset->GetNumSimulationModels()) ? Asset->GetSimulationModel(ModelIndex) : nullptr;
	return SimulationModel && SimulationModel->IsValidLodIndex(LODIndex) ? SimulationModel->GetNumVertices(LODIndex) : 0;
}

#if WITH_EDITOR
FPointWeightMap UDeformableSKMClothingAssetBase::GetModelMaxDistances(const UChaosDeformableAssetBase* /*Asset*/, int32 /*ModelIndex*/, int32 /*LODIndex*/, int32 NumModelVertices) const
{
	return FPointWeightMap(NumModelVertices, TNumericLimits<float>::Max());  // One entry per model vertex, every vertex free to move
}

bool UDeformableSKMClothingAssetBase::GetModelSourceMesh(const UChaosDeformableAssetBase* Asset, int32 ModelIndex, int32 LODIndex, TConstArrayView<FVector3f>& OutPositions, TArray<uint32>& OutIndices) const
{
	const TSharedPtr<const FChaosDeformableSimulationModelBase> SimulationModel = (Asset && ModelIndex >= 0 && ModelIndex < Asset->GetNumSimulationModels()) ? Asset->GetSimulationModel(ModelIndex) : nullptr;
	if (!SimulationModel || !SimulationModel->IsValidLodIndex(LODIndex))
	{
		return false;
	}
	OutPositions = SimulationModel->GetPositions(LODIndex);
	OutIndices = SimulationModel->GetIndices(LODIndex);
	return OutPositions.Num() && OutIndices.Num();
}

TArray<UDeformableSKMClothingAssetBase::FBindableAssetModel> UDeformableSKMClothingAssetBase::GatherBindableAssetModels(int32 LODIndex) const
{
	TArray<FBindableAssetModel> BindableAssetModels;
	int32 NumConcatenatedVertices = 0;
	for (int32 AssetModelIndex = 0; AssetModelIndex < GetNumAssetModels(); ++AssetModelIndex)
	{
		const UChaosDeformableAssetBase* const Asset = GetAssetModelAsset(AssetModelIndex);
		const int32 SimulationModelIndex = GetSimulationModelIndex(AssetModelIndex);

		// A model contributes only with bindable data at this LOD, the same rule as the runtime recomposition
		if (ModelHasBindableData(Asset, SimulationModelIndex, LODIndex))
		{
			FBindableAssetModel& BindableAssetModel = BindableAssetModels.AddDefaulted_GetRef();
			BindableAssetModel.Asset = Asset;
			BindableAssetModel.SimulationModelIndex = SimulationModelIndex;
			BindableAssetModel.SimulationModel = Asset->GetSimulationModel(SimulationModelIndex);
			BindableAssetModel.NumVertices = GetModelNumSimulationVertices(Asset, SimulationModelIndex, LODIndex);
			BindableAssetModel.VertexOffset = NumConcatenatedVertices;
			NumConcatenatedVertices += BindableAssetModel.NumVertices;
		}
	}
	return BindableAssetModels;
}
#endif  // #if WITH_EDITOR

TArray<FName> UDeformableSKMClothingAssetBase::GetModelUsedBoneNames(const UChaosDeformableAssetBase* Asset, int32 ModelIndex) const
{
	if (Asset && ModelIndex >= 0 && ModelIndex < Asset->GetNumSimulationModels())
	{
		if (const TSharedPtr<const FChaosDeformableSimulationModelBase> SimulationModel = Asset->GetSimulationModel(ModelIndex))
		{
			return SimulationModel->UsedBoneNames;
		}
	}
	return {};
}

void UDeformableSKMClothingAssetBase::Serialize(FArchive& Ar)
{
	Super::Serialize(Ar);

	Ar.UsingCustomVersion(FFortniteMainBranchObjectVersion::GUID);

#if WITH_EDITORONLY_DATA
	if (Ar.IsLoading())
	{
PRAGMA_DISABLE_DEPRECATION_WARNINGS
		// Move the pre-array asset and model selection into a single asset model, but only when there was a selection to migrate
		const bool bHasLegacySelection = Asset_DEPRECATED || SimulationModelIndex_DEPRECATED != INDEX_NONE || !SimulationModelId_DEPRECATED.IsEmpty();
		if (bHasLegacySelection && !AssetModels.Num())
		{
			FDeformableSKMClothingAssetModel& Model = AssetModels.AddDefaulted_GetRef();
			Model.SimulationModelIndex = SimulationModelIndex_DEPRECATED;
			Model.SimulationModelId = MoveTemp(SimulationModelId_DEPRECATED);
			Model.Asset = Asset_DEPRECATED;
		}
		SimulationModelIndex_DEPRECATED = INDEX_NONE;
		SimulationModelId_DEPRECATED.Reset();
		Asset_DEPRECATED = nullptr;
PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}
#endif
}

bool UDeformableSKMClothingAssetBase::UsesAsset(const UChaosDeformableAssetBase* InAsset) const
{
	for (int32 AssetModelIndex = 0; AssetModelIndex < GetNumAssetModels(); ++AssetModelIndex)
	{
		if (GetAssetModelAsset(AssetModelIndex) == InAsset)
		{
			return true;
		}
	}
	return false;
}

TSharedPtr<const FChaosDeformableSimulationModelBase> UDeformableSKMClothingAssetBase::GetAssetModelTransientSimulationModel(int32 AssetModelIndex) const
{
	return TransientSimulationModels.IsValidIndex(AssetModelIndex) ? TransientSimulationModels[AssetModelIndex] : nullptr;
}

void UDeformableSKMClothingAssetBase::RebuildTransientSimulationModel(const USkeletalMesh& SkeletalMesh, int32 AssetModelIndex)
{
	if (TransientSimulationModels.Num() != GetNumAssetModels())
	{
		TransientSimulationModels.SetNum(GetNumAssetModels());
	}
	if (!TransientSimulationModels.IsValidIndex(AssetModelIndex))
	{
		return;
	}
	// Always create a new transient simulation model to prevent races with other references
	if (const TSharedPtr<FChaosDeformableSimulationModelBase> RemappedModel = CopyAssetModelSimulationModel(AssetModelIndex))
	{
		FChaosDeformableBoneRemapTables BoneRemapTables;
		if (RemappedModel->BuildBoneRemapTables(SkeletalMesh, BoneRemapTables))
		{
			RemappedModel->ApplyBoneRemapTables(MoveTemp(BoneRemapTables));
			TransientSimulationModels[AssetModelIndex] = RemappedModel;
		}
	}
}

FGuid UDeformableSKMClothingAssetBase::GetRenderDataKeyGuid() const
{
	// Rolls whenever a bound simulation model is rebuilt, folding every asset model so a change to any bound model re-keys the render data
	auto AssetModelGuid = [this](int32 AssetModelIndex) -> FGuid
		{
			const UChaosDeformableAssetBase* const Asset = GetAssetModelAsset(AssetModelIndex);
			const int32 SimulationModelIndex = GetSimulationModelIndex(AssetModelIndex);
			return (Asset && SimulationModelIndex >= 0 && SimulationModelIndex < Asset->GetNumSimulationModels()) ?
				Asset->GetAssetGuid(SimulationModelIndex) : FGuid();
		};

	const int32 NumAssetModels = GetNumAssetModels();
	if (NumAssetModels <= 1)
	{
		return NumAssetModels == 1 ? AssetModelGuid(0) : FGuid();  // A single asset model keeps the raw guid, so existing content does not re-key
	}

	FGuid CombinedGuid;
	for (int32 AssetModelIndex = 0; AssetModelIndex < NumAssetModels; ++AssetModelIndex)
	{
		CombinedGuid = FGuid::CombineValid(CombinedGuid, AssetModelGuid(AssetModelIndex));  // Skips invalid entries and stays invalid when none contribute
	}
	return CombinedGuid;
}

bool UDeformableSKMClothingAssetBase::HasAnySimulationMeshData(const int32 LODIndex) const
{
	for (int32 AssetModelIndex = 0; AssetModelIndex < AssetModels.Num(); ++AssetModelIndex)
	{
		if (ModelHasBindableData(AssetModels[AssetModelIndex].Asset, AssetModels[AssetModelIndex].SimulationModelIndex, LODIndex))
		{
			return true;
		}
	}
	return false;
}

bool UDeformableSKMClothingAssetBase::IsValid() const
{
	for (int32 AssetModelIndex = 0; AssetModelIndex < AssetModels.Num(); ++AssetModelIndex)
	{
		if (AssetModels[AssetModelIndex].SimulationModelIndex != INDEX_NONE)
		{
			return true;
		}
	}
	return false;
}

TArray<FString> UDeformableSKMClothingAssetBase::GetAssetModelSimulationModelIds(int32 AssetModelIndex) const
{
	using namespace UE::Chaos::Deformable::Private;

	TArray<FString> SimulationModelIds;
	if (AssetModels.IsValidIndex(AssetModelIndex))
	{
		const UChaosDeformableAssetBase* const Asset = AssetModels[AssetModelIndex].Asset;
		const int32 NumSimulationModels = GetNumSimulationModels(Asset);
		for (int32 ModelIndex = 0; ModelIndex < NumSimulationModels; ++ModelIndex)
		{
			if (ModelHasBindableData(Asset, ModelIndex, INDEX_NONE))
			{
				SimulationModelIds.AddUnique(MakeSimulationModelIdString(
					GetSimulationModelNameForIndex(Asset, ModelIndex),
					GetSimulationModelGuidForIndex(Asset, ModelIndex)));
			}
		}
	}
	return SimulationModelIds;
}

TArray<FString> UDeformableSKMClothingAssetBase::GetSimulationModelIds() const
{
	// Union of every asset model's simulation model ids
	TArray<FString> SimulationModelIds;
	for (int32 AssetModelIndex = 0; AssetModelIndex < AssetModels.Num(); ++AssetModelIndex)
	{
		for (const FString& SimulationModelId : GetAssetModelSimulationModelIds(AssetModelIndex))
		{
			SimulationModelIds.AddUnique(SimulationModelId);
		}
	}
	return SimulationModelIds;
}

void UDeformableSKMClothingAssetBase::RefreshBoneMapping(USkeletalMesh* SkeletalMesh)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UDeformableSKMClothingAssetBase::RefreshBoneMapping);

	// Remove the transient simulation models. They are always recreated if a bone remap is needed.
	ResetTransientSimulationModels();

	if (!SkeletalMesh)
	{
		return;
	}

	for (int32 AssetModelIndex = 0; AssetModelIndex < AssetModels.Num(); ++AssetModelIndex)
	{
		if (AssetModels[AssetModelIndex].Asset && AssetModels[AssetModelIndex].SimulationModelIndex != INDEX_NONE)
		{
			RebuildTransientSimulationModel(*SkeletalMesh, AssetModelIndex);
		}
	}
}

#if WITH_EDITOR
bool UDeformableSKMClothingAssetBase::ValidateAssetModel(int32 AssetModelIndex, bool& bOutDiscardedMismatchedAsset)
{
	bOutDiscardedMismatchedAsset = false;
	if (!AssetModels.IsValidIndex(AssetModelIndex))
	{
		return false;
	}
	FDeformableSKMClothingAssetModel& Model = AssetModels[AssetModelIndex];

	// Drop a wrong-family asset that the typed accessor reads as null, before resolving its model. The picker does not enforce the family for a paste or a programmatic SetAsset.
	if (Model.Asset && !GetAssetModelAsset(AssetModelIndex))
	{
		UE_LOGF(LogChaosDeformableSKMClothing, Warning, "Clothing Data [%ls]: asset [%ls] is not a valid type for this Clothing Data and has been cleared.",
			*GetName(), *Model.Asset->GetName());
		Model.Asset = nullptr;
		bOutDiscardedMismatchedAsset = true;
	}

	// If the asset has changed, check whether the current specified model still exists in this new asset, otherwise update the model guid
	const UChaosDeformableAssetBase* const Asset = Model.Asset;
	const FGuid SimulationModelGuid = GetSimulationModelGuid(AssetModelIndex);
	FGuid ModelGuid;
	int32 ModelIndex = INDEX_NONE;

	if (Asset)
	{
		if (const int32 NumSimulationModels = GetNumSimulationModels(Asset))
		{
			// Find a matching model GUID
			for (ModelIndex = 0; ModelIndex < NumSimulationModels; ++ModelIndex)
			{
				if (GetSimulationModelGuidForIndex(Asset, ModelIndex) == SimulationModelGuid)
				{
					break;
				}
			}

			if (ModelIndex == NumSimulationModels)
			{
				// Try locate a model with a similar name to update to a valid GUID if possible
				const FName SimulationModelName = GetSimulationModelName(AssetModelIndex);

				for (ModelIndex = 0; ModelIndex < NumSimulationModels; ++ModelIndex)
				{
					if (GetSimulationModelNameForIndex(Asset, ModelIndex) == SimulationModelName)
					{
						break;
					}
				}

				if (ModelIndex == NumSimulationModels)
				{
					// Or keep the current model index, since a rebuilt asset can renew every model's guid and name.
					// Reset to the first model when the current index is out of range.
					ModelIndex = (Model.SimulationModelIndex >= 0 && Model.SimulationModelIndex < NumSimulationModels) ? Model.SimulationModelIndex : 0;
				}
			}

			ModelGuid = GetSimulationModelGuidForIndex(Asset, ModelIndex);
		}
	}

	const bool bChanged = (Model.SimulationModelIndex != ModelIndex) || (SimulationModelGuid != ModelGuid);
	Model.SimulationModelIndex = ModelIndex;
	return bChanged || bOutDiscardedMismatchedAsset;
}

void UDeformableSKMClothingAssetBase::OnAssetChanged(const bool bReregisterComponents, const bool bForceInvalidate)
{
	// Re-resolve every asset model against its asset, clearing any wrong-family assets on the way
	bool bAnyModelChanged = bForceInvalidate;
	bool bAnyMismatchedAssetDiscarded = false;
	for (int32 AssetModelIndex = 0; AssetModelIndex < AssetModels.Num(); ++AssetModelIndex)
	{
		bool bDiscardedMismatchedAsset = false;
		bAnyModelChanged |= ValidateAssetModel(AssetModelIndex, bDiscardedMismatchedAsset);
		bAnyMismatchedAssetDiscarded |= bDiscardedMismatchedAsset;
	}

	// One notification covers a paste of several wrong-family assets; the per-asset details are already logged
	if (bAnyMismatchedAssetDiscarded)
	{
		FNotificationInfo NotificationInfo(LOCTEXT("WarningMismatchedAssetType",
			"An assigned asset is not a valid type for this Clothing Data and has been cleared."));
		NotificationInfo.ExpireDuration = 10.f;
		FSlateNotificationManager::Get().AddNotification(NotificationInfo);
	}

	// Notify the model has changed
	if (bAnyModelChanged)
	{
		OnModelChanged();
	}

	if (const USkeletalMesh* const OwnerMesh = Cast<USkeletalMesh>(GetOuter()))
	{
		if (bReregisterComponents)
		{
			for (TObjectIterator<USkeletalMeshComponent> It; It; ++It)
			{
				if (USkeletalMeshComponent* const Component = *It)
				{
					if (Component->GetSkeletalMeshAsset() == OwnerMesh)
					{
						FComponentReregisterContext Context(Component);
						// Context goes out of scope, causing Component to be re-registered
					}
				}
			}
		}
	}
}

void UDeformableSKMClothingAssetBase::PostLoad()
{
	Super::PostLoad();
	
	// Subscribe to PostMeshCached to keep the stored model id in sync when the Skeletal Mesh reloads or rebuilds
	if (USkeletalMesh* const SkeletalMesh = Cast<USkeletalMesh>(GetOuter()))
	{
		SkeletalMesh->OnPostMeshCached().AddUObject(this, &UDeformableSKMClothingAssetBase::OnPostMeshCached);
	}
}

void UDeformableSKMClothingAssetBase::BeginDestroy()
{
	Super::BeginDestroy();

	if (USkeletalMesh* const SkeletalMesh = Cast<USkeletalMesh>(GetOuter()))
	{
		SkeletalMesh->OnPostMeshCached().RemoveAll(this);
	}
}

void UDeformableSKMClothingAssetBase::OnPostMeshCached(USkeletalMesh* /*SkeletalMesh*/)
{
#if WITH_EDITORONLY_DATA
	// The mesh derived data was just cached against the live model guids, so re-sync the stored ids here.
	// Assign directly, no OnModelChanged (would re-enter the build) and no Modify (the ids re-derive every load).
	using namespace UE::Chaos::Deformable::Private;
	for (FDeformableSKMClothingAssetModel& Model : AssetModels)
	{
		Model.SimulationModelId = (Model.SimulationModelIndex >= 0 && Model.SimulationModelIndex < GetNumSimulationModels(Model.Asset)) ?
			MakeSimulationModelIdString(
				GetSimulationModelNameForIndex(Model.Asset, Model.SimulationModelIndex),
				GetSimulationModelGuidForIndex(Model.Asset, Model.SimulationModelIndex)) :
			FString();
	}
#endif
}

void UDeformableSKMClothingAssetBase::SetAsset(const UChaosDeformableAssetBase* InAsset)
{
	if (!AssetModels.Num())
	{
		if (!InAsset)
		{
			return;  // Nothing to assign and no asset model to create
		}
		AssetModels.AddDefaulted();
	}
	FDeformableSKMClothingAssetModel& Model = AssetModels[0];
	if (Model.Asset != InAsset)
	{
		Model.Asset = InAsset;
		constexpr bool bReregisterComponents = true;
		constexpr bool bForceInvalidate = true;  // A new asset rebinds even when it carries the same model index and guid
		OnAssetChanged(bReregisterComponents, bForceInvalidate);  // Validates the entry, clearing InAsset again if it is the wrong family
	}
}

void UDeformableSKMClothingAssetBase::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);

	const FName PropertyName = PropertyChangedEvent.GetPropertyName();

	if (PropertyName == GET_MEMBER_NAME_CHECKED(FDeformableSKMClothingAssetModel, Asset))
	{
		constexpr bool bReregisterComponents = true;
		constexpr bool bForceInvalidate = true;  // A new asset rebinds even when it carries the same model index and guid
		OnAssetChanged(bReregisterComponents, bForceInvalidate);  // Validates the changed entry, clearing a wrong-family asset
	}
	else if (PropertyName == GET_MEMBER_NAME_CHECKED(UDeformableSKMClothingAssetBase, AssetModels))
	{
		// Enforce the family's asset model limit. Families whose runtime doesn't recompose keep a single asset model.
		const int32 MaxAssetModels = FMath::Max(1, GetMaxAssetModels());
		if (AssetModels.Num() > MaxAssetModels)
		{
			AssetModels.SetNum(MaxAssetModels);
			FNotificationInfo NotificationInfo(FText::Format(
				LOCTEXT("WarningTooManyAssetModels", "This Clothing Data supports at most {0} asset models; the extra asset models were removed."),
				MaxAssetModels));
			NotificationInfo.ExpireDuration = 10.f;
			FSlateNotificationManager::Get().AddNotification(NotificationInfo);
			UE_LOGF(LogChaosDeformableSKMClothing, Warning, "%ls", *NotificationInfo.Text.Get().ToString());
		}

		constexpr bool bReregisterComponents = true;
		constexpr bool bForceInvalidate = true;  // A whole asset model reset or paste bypasses the delta check; force the rebind
		OnAssetChanged(bReregisterComponents, bForceInvalidate);  // Validates every entry, clearing wrong-family assets
	}
#if WITH_EDITORONLY_DATA
	else if (PropertyName == GET_MEMBER_NAME_CHECKED(FDeformableSKMClothingAssetModel, SimulationModelId))
	{
		// Resolve the new model index first, otherwise OnModelChanged rewrites the Id from the stale index and the dropdown selection reverts
		const int32 AssetModelIndex = PropertyChangedEvent.GetArrayIndex(FPropertyChangeEventContainerKey(PropertyChangedEvent.MemberProperty));
		if (AssetModels.IsValidIndex(AssetModelIndex))
		{
			ResolveModelIndexFromId(AssetModelIndex);
		}
		else
		{
			// A change routed without array indices re-resolves every asset model, a no-op for the unchanged ones
			for (int32 ModelIndex = 0; ModelIndex < AssetModels.Num(); ++ModelIndex)
			{
				ResolveModelIndexFromId(ModelIndex);
			}
		}
		OnModelChanged();
	}
#endif
}

void UDeformableSKMClothingAssetBase::ResolveModelIndexFromId(int32 AssetModelIndex)
{
	if (!AssetModels.IsValidIndex(AssetModelIndex))
	{
		return;
	}
	int32& SimulationModelIndex = AssetModels[AssetModelIndex].SimulationModelIndex;
	SimulationModelIndex = INDEX_NONE;
	const UChaosDeformableAssetBase* const Asset = AssetModels[AssetModelIndex].Asset;
	if (!Asset)
	{
		return;
	}
	const FGuid ModelGuid = GetSimulationModelGuid(AssetModelIndex);
	const int32 NumSimulationModels = GetNumSimulationModels(Asset);
	for (int32 ModelIndex = 0; ModelIndex < NumSimulationModels; ++ModelIndex)
	{
		if (GetSimulationModelGuidForIndex(Asset, ModelIndex) == ModelGuid)
		{
			SimulationModelIndex = ModelIndex;
			return;
		}
	}
	// Fallback to a name match when the GUID isn't found
	const FName ModelName = GetSimulationModelName(AssetModelIndex);
	for (int32 ModelIndex = 0; ModelIndex < NumSimulationModels; ++ModelIndex)
	{
		if (GetSimulationModelNameForIndex(Asset, ModelIndex) == ModelName)
		{
			SimulationModelIndex = ModelIndex;
			return;
		}
	}
}

void UDeformableSKMClothingAssetBase::OnModelChanged()
{
#if WITH_EDITORONLY_DATA
	// Update each asset model's model id dropdown from its resolved index
	using namespace UE::Chaos::Deformable::Private;
	for (FDeformableSKMClothingAssetModel& Model : AssetModels)
	{
		Model.SimulationModelId = (Model.SimulationModelIndex != INDEX_NONE) ?
			MakeSimulationModelIdString(GetSimulationModelNameForIndex(Model.Asset, Model.SimulationModelIndex), GetSimulationModelGuidForIndex(Model.Asset, Model.SimulationModelIndex)) :
			FString();
	}
#endif

	// Unbind/rebind clothing with the new GUIDs
	if (USkeletalMesh* const SkeletalMesh = Cast<USkeletalMesh>(GetOuter()))
	{
		FScopedSkeletalMeshPostEditChange ScopedPostEditChange(SkeletalMesh);  // Prevent the skeletal mesh from rebuilding until the unbind/rebind operation is complete

		TArray<ClothingAssetUtils::FClothingAssetMeshBinding> ClothingBindings;
		UE::Chaos::Deformable::Private::UnbindClothingAndBackup(*SkeletalMesh, *this, ClothingBindings);
		UE::Chaos::Deformable::Private::RestoreClothingFromBackup(*SkeletalMesh, *this, ClothingBindings);
		SkeletalMesh->InvalidateDeriveDataCacheGUID();  // Force the render data to rebuild
	}

	// Invalidate the transient simulation models.
	ResetTransientSimulationModels();
}

FGuid UDeformableSKMClothingAssetBase::GetSimulationModelGuid(int32 AssetModelIndex) const
{
#if WITH_EDITORONLY_DATA
	if (!AssetModels.IsValidIndex(AssetModelIndex))
	{
		return FGuid();
	}
	const FString& SimulationModelId = AssetModels[AssetModelIndex].SimulationModelId;
	int32 DashIndex;
	return SimulationModelId.FindLastChar(TEXT('-'), DashIndex) ?
		FGuid(SimulationModelId.RightChop(DashIndex + 1)) : FGuid();
#else
	return FGuid();
#endif
}

FName UDeformableSKMClothingAssetBase::GetSimulationModelName(int32 AssetModelIndex) const
{
#if WITH_EDITORONLY_DATA
	if (!AssetModels.IsValidIndex(AssetModelIndex))
	{
		return FName();
	}
	const FString& SimulationModelId = AssetModels[AssetModelIndex].SimulationModelId;
	int32 DashIndex;
	return SimulationModelId.FindLastChar(TEXT('-'), DashIndex) ?
		FName(SimulationModelId.LeftChop(SimulationModelId.Len() - DashIndex)) : FName();
#else
	return FName();
#endif
}

bool UDeformableSKMClothingAssetBase::BindToSkeletalMesh(USkeletalMesh* SkeletalMesh, const int32 MeshLodIndex, const int32 SectionIndex, const int32 AssetLodIndex)
{
	if (!ensure(SkeletalMesh) ||
		!ensure(SkeletalMesh == GetOuter()) ||
		!ensure(SkeletalMesh->GetImportedModel()) ||
		!ensure(SkeletalMesh->GetImportedModel()->LODModels.IsValidIndex(MeshLodIndex)) ||
		!ensure(SkeletalMesh->GetImportedModel()->LODModels[MeshLodIndex].Sections.IsValidIndex(SectionIndex)) ||
		!ensure(MeshLodIndex == AssetLodIndex))
	{
		return false;
	}

	// A bind from within this mesh's own build only logs its issues, since notifying on every rebuild would be noise.
	// It also skips cache invalidation, since the rebuilt data is about to be cached under the current key.
	const bool bIsInsideThisMeshBuild = !FSkinnedAssetAsyncBuildScope::ShouldWaitOnLockedProperties(SkeletalMesh);
	auto ReportBindingIssue = [this, bIsInsideThisMeshBuild](const FText& LogText, const FText& NotificationText = FText())
		{
			if (bIsInsideThisMeshBuild || !NotificationText.IsEmpty())
			{
				UE_LOGF(LogChaosDeformableSKMClothing, Warning, "%ls", *LogText.ToString());
			}
			if (!bIsInsideThisMeshBuild)
			{
				WarningNotification(NotificationText.IsEmpty() ? LogText : NotificationText);  // Also logs the notification text
			}
		};

	// Reject the bind at every LOD when any LOD's concatenation overflows the mapping's index range, so no bound LOD maps its ray tracing LOD bias into an empty source.
	// This runs ahead of the bind, since a single asset model copies its mapping without generating the section mappings.
	int32 NumLods = 0;
	for (int32 AssetModelIndex = 0; AssetModelIndex < GetNumAssetModels(); ++AssetModelIndex)
	{
		const UChaosDeformableAssetBase* const Asset = GetAssetModelAsset(AssetModelIndex);
		const int32 SimulationModelIndex = GetSimulationModelIndex(AssetModelIndex);
		if (ModelHasBindableData(Asset, SimulationModelIndex, INDEX_NONE))
		{
			NumLods = FMath::Max(NumLods, Asset->GetSimulationModel(SimulationModelIndex)->GetNumLods());
		}
	}
	for (int32 LodIndex = 0; LodIndex < NumLods; ++LodIndex)
	{
		const int32 NumConcatenatedVertices = FBindableAssetModel::GetNumConcatenatedVertices(GatherBindableAssetModels(LodIndex));
		if (NumConcatenatedVertices > UE::Chaos::Deformable::Private::MaxSourceVertexCount)
		{
			ReportBindingIssue(FText::Format(
				LOCTEXT("ConcatenatedSimMeshTooLarge",
					"Clothing Data [{0}]: the combined simulation meshes have {1} vertices at LOD{2}, over the {3} limit, so it cannot be bound."),
				FText::FromString(GetName()),
				NumConcatenatedVertices,
				LodIndex,
				UE::Chaos::Deformable::Private::MaxSourceVertexCount));
			return false;
		}
	}

	// When FScopedSkeletalMeshPostEditChange goes out of scope it causes the postedit change and components to be re-registered and the mesh to rebuild
	FScopedSkeletalMeshPostEditChange SkeletalMeshPostEditChange(SkeletalMesh);

	// Get the original render section
	FSkeletalMeshLODModel& SkeletalMeshLODModel = SkeletalMesh->GetImportedModel()->LODModels[MeshLodIndex];
	FSkelMeshSection& SkelMeshSection = SkeletalMeshLODModel.Sections[SectionIndex];

	// Detect a partial binding state
	// The GUID is already set but no mapping data was ever generated (e.g. if the asset was null on the first bind).
	// Assigning the same GUID will not change the DDC key, so an explicit invalidation is done at the end unless the bind is part of a build.
	const bool bWasPartiallyBound = (SkelMeshSection.ClothingData.AssetGuid == AssetGuid) && !SkelMeshSection.HasClothingData();

	// Clear the proxy deformer mappings data now in case the simulation model is invalid
	SkelMeshSection.ClothMappingDataLODs.Reset();

	// Set the asset guid
	SkelMeshSection.ClothingData.AssetGuid = AssetGuid;
	SkelMeshSection.ClothingData.AssetLodIndex = AssetLodIndex;

	// Set the asset index, used during rendering to pick the correct sim mesh buffer
	int32 AssetIndex = INDEX_NONE;
	verify(SkeletalMesh->GetPartial<FSkeletalMeshEngineData>().GetMeshClothingAssets().Find(this, AssetIndex));
	SkelMeshSection.CorrespondClothAssetIndex = (int16)AssetIndex;

	// Gather the valid asset models in bind order. This is the order the runtime recomposes the group's data in.
	struct FValidAssetModel
	{
		const UChaosDeformableAssetBase* Asset;
		int32 ModelIndex;
	};
	TArray<FValidAssetModel, TInlineAllocator<1>> ValidAssetModels;
	for (int32 AssetModelIndex = 0; AssetModelIndex < AssetModels.Num(); ++AssetModelIndex)
	{
		const UChaosDeformableAssetBase* const ModelAsset = AssetModels[AssetModelIndex].Asset;
		const int32 ModelIndex = AssetModels[AssetModelIndex].SimulationModelIndex;

		// An asset model that contributes no vertices here must contribute none at runtime, or later asset models' mapping indices shift
		if (!ModelAsset)
		{
			const FText Text = FText::Format(
				LOCTEXT("NoAssetHasBeenSet", "Clothing Data [{0}]: asset model {1} has no Asset assigned, so it will not simulate."),
				FText::FromString(GetName()),
				AssetModelIndex);
			ReportBindingIssue(Text);
			continue;
		}
		if (ModelIndex == INDEX_NONE)
		{
			const FText LogText = FText::Format(
				LOCTEXT("NotASimulationModelOfAssetLog", "Clothing Data [{0}]: asset model {1} Simulation Model [{2}] does not exist in Asset [{3}]."),
				FText::FromString(GetName()),
				AssetModelIndex,
				FText::FromName(GetSimulationModelName(AssetModelIndex)),
				FText::FromName(ModelAsset->GetFName()));
			const FText NotificationText = FText::Format(
				LOCTEXT("NotASimulationModelOfAsset", "Clothing Data [{0}]: a Simulation Model is missing from its Asset, so it will not simulate."),
				FText::FromString(GetName()));
			ReportBindingIssue(LogText, NotificationText);
			continue;
		}
		if (!ModelHasBindableData(ModelAsset, ModelIndex, AssetLodIndex))
		{
			const FText LogText = FText::Format(
				LOCTEXT("EmptySimulationModelLog", "Clothing Data [{0}]: asset model {1} Simulation Model [{2}] of Asset [{3}] has no bindable data for section {4} at LOD{5}."),
				FText::FromString(GetName()),
				AssetModelIndex,
				FText::FromName(GetSimulationModelName(AssetModelIndex)),
				FText::FromName(ModelAsset->GetFName()),
				SectionIndex,
				AssetLodIndex);
			const FText NotificationText = FText::Format(
				LOCTEXT("EmptySimulationModel", "Clothing Data [{0}]: the Asset has fewer simulation LODs than the skeletal mesh has render LODs, so it will not simulate at LOD{1}."),
				FText::FromString(GetName()),
				AssetLodIndex);
			ReportBindingIssue(LogText, NotificationText);
			continue;
		}
		ValidAssetModels.Add({ ModelAsset, ModelIndex });
	}

	if (!ValidAssetModels.Num())
	{
		return true;  // Nothing valid to bind at this LOD; the section stays fully skinned
	}

	// Set the new section bone map, adding every valid asset model's simulation model bones
	TArray<FBoneIndexType> BoneMap = SkelMeshSection.BoneMap;
	for (const FValidAssetModel& ValidAssetModel : ValidAssetModels)
	{
		for (const FName BoneName : GetModelUsedBoneNames(ValidAssetModel.Asset, ValidAssetModel.ModelIndex))
		{
			const int32 BoneIndex = SkeletalMesh->GetRefSkeleton().FindBoneIndex(BoneName);
			if (BoneIndex != INDEX_NONE)
			{
				BoneMap.AddUnique(BoneIndex);
			}
		}
	}

	SkelMeshSection.BoneMap = MoveTemp(BoneMap);

	bool bRequireBoneChange = false;
	for (FBoneIndexType& BoneIndex : SkelMeshSection.BoneMap)
	{
		if (!SkeletalMeshLODModel.RequiredBones.Contains(BoneIndex))
		{
			bRequireBoneChange = true;
			if (SkeletalMesh->GetRefSkeleton().IsValidIndex(BoneIndex))
			{
				SkeletalMeshLODModel.RequiredBones.Add(BoneIndex);
				SkeletalMeshLODModel.ActiveBoneIndices.AddUnique(BoneIndex);
			}
		}
	}
	if (bRequireBoneChange)
	{
		SkeletalMeshLODModel.RequiredBones.Sort();
		SkeletalMesh->GetRefSkeleton().EnsureParentsExistAndSort(SkeletalMeshLODModel.ActiveBoneIndices);
	}

	// Set the deformer mappings. A single asset model copies the mapping from the asset's own matching render section; GenerateDeformerMappings builds every other case.
	int32 MatchingDeformerSectionIndex = INDEX_NONE;
	if (ValidAssetModels.Num() == 1)
	{
		const UChaosDeformableAssetBase* const Asset = ValidAssetModels[0].Asset;
		const int32 SimulationModelIndex = ValidAssetModels[0].ModelIndex;
		if (const FSkeletalMeshRenderData* const AssetRenderData = Asset->GetResourceForRendering())
		{
			if (AssetRenderData->LODRenderData.IsValidIndex(AssetLodIndex))
			{
				const FSkeletalMeshLODRenderData& AssetLODRenderData = AssetRenderData->LODRenderData[AssetLodIndex];
				const FPositionVertexBuffer& AssetPositionVertexBuffer = AssetLODRenderData.StaticVertexBuffers.PositionVertexBuffer;

				TArray<FSoftSkinVertex> SkelMeshVertices;
				SkeletalMeshLODModel.GetVertices(SkelMeshVertices);
				const int32 SkelMeshVertexOffset = SkelMeshSection.BaseVertexIndex;

				for (int32 DeformerSectionIndex = 0; DeformerSectionIndex < AssetLODRenderData.RenderSections.Num(); ++DeformerSectionIndex)
				{
					const FSkelMeshRenderSection& AssetRenderSection = AssetLODRenderData.RenderSections[DeformerSectionIndex];
					if (AssetRenderSection.CorrespondClothAssetIndex == SimulationModelIndex &&  // The asset's own sections are keyed by model index
						AssetRenderSection.HasClothingData() &&  // The section must have mapping to copy from
						AssetRenderSection.GetNumVertices() == SkelMeshSection.GetNumVertices())
					{
						const int32 AssetVertexOffset = AssetRenderSection.BaseVertexIndex;

						bool bVertexPositionsMatch = true;
						for (int32 VertexIndex = 0; VertexIndex < AssetRenderSection.GetNumVertices(); ++VertexIndex)
						{
							const int32 SkelMeshVertexIndex = SkelMeshVertexOffset + VertexIndex;
							const int32 AssetVertexIndex = AssetVertexOffset + VertexIndex;

							if (UE_SMALL_NUMBER < FVector3f::DistSquared(
								AssetPositionVertexBuffer.VertexPosition(AssetVertexIndex),
								SkelMeshVertices[SkelMeshVertexIndex].Position))
							{
								bVertexPositionsMatch = false;
								break;
							}
						}
						if (bVertexPositionsMatch)
						{
							SkelMeshSection.ClothMappingDataLODs.SetNum(1);
							SkelMeshSection.ClothMappingDataLODs[0] = AssetRenderSection.ClothMappingDataLODs[0];
							MatchingDeformerSectionIndex = DeformerSectionIndex;
							break;
						}
					}
				}
				if (MatchingDeformerSectionIndex == INDEX_NONE && AssetLODRenderData.RenderSections.Num())
				{
					const FText LogText = FText::Format(
						LOCTEXT("NoMatchingRenderDeformerSectionLog",
							"Clothing Data [{0}]: no matching render section in Asset [{1}] to copy render deformer data for section {2} at LOD{3}; the mapping will be recomputed."),
						FText::FromString(GetName()),
						FText::FromName(Asset->GetFName()),
						SectionIndex,
						AssetLodIndex);
					const FText NotificationText = FText::Format(
						LOCTEXT("NoMatchingRenderDeformerSection", "Clothing Data [{0}]: could not reuse the Asset's render mapping, so it will be recomputed."),
						FText::FromString(GetName()));
					ReportBindingIssue(LogText, NotificationText);
				}
			}
		}
	}
	if (MatchingDeformerSectionIndex == INDEX_NONE)
	{
		// Rebuild the deformer mappings from every asset model's authored or computed data if no section was copied
		if (!GenerateDeformerMappings(*SkeletalMesh, SkeletalMeshLODModel, SkelMeshSection, AssetLodIndex))
		{
			return true;  // Must return true, this is to avoid breaking the binding; the section stays fully skinned
		}
	}

	// Update the extra deformer mapping LOD bias using this clothing data
	ClothingAssetUtils::UpdateLODBiasMappings(*this, SkeletalMesh, MeshLodIndex, SectionIndex);

	// Invalidate the skeletal mesh for when the GUID was already set but the mapping data was missing
	// Partially bound sections can only be fixed on the GameThread and from the Persona Editor anyway.
	if (bWasPartiallyBound && IsInGameThread() && !bIsInsideThisMeshBuild)
	{
		SkeletalMesh->InvalidateDeriveDataCacheGUID();
	}

	return true;
}

bool UDeformableSKMClothingAssetBase::GenerateDeformerMappings(USkeletalMesh& SkeletalMesh, FSkeletalMeshLODModel& SkeletalMeshLODModel, FSkelMeshSection& SkelMeshSection, int32 AssetLodIndex)
{
	using namespace UE::Chaos::Deformable;

	const TArray<FBindableAssetModel> BindableAssetModels = GatherBindableAssetModels(AssetLodIndex);
	if (!BindableAssetModels.Num())
	{
		return false;  // No data at this LOD; the section stays skinned
	}

	const bool bIsInsideThisMeshBuild = !FSkinnedAssetAsyncBuildScope::ShouldWaitOnLockedProperties(&SkeletalMesh);
	auto ReportIssue = [this, bIsInsideThisMeshBuild](const FText& Text)
		{
			// A bind from within this mesh's own build only logs its issues, since notifying on every rebuild would be noise
			if (bIsInsideThisMeshBuild)
			{
				UE_LOGF(LogChaosDeformableSKMClothing, Warning, "%ls", *Text.ToString());
			}
			else
			{
				WarningNotification(Text);  // Also logs the text
			}
		};

	const int32 NumIndices = SkelMeshSection.NumTriangles * 3;
	const int32 NumVertices = SkelMeshSection.SoftVertices.Num();
	const uint32 BaseIndex = SkelMeshSection.BaseIndex;
	const uint32 BaseVertexIndex = SkelMeshSection.BaseVertexIndex;

	TArray<FVector3f> RenderPositions;
	TArray<FVector3f> RenderNormals;
	TArray<FVector3f> RenderTangents;
	RenderPositions.Reserve(NumVertices);
	RenderNormals.Reserve(NumVertices);
	RenderTangents.Reserve(NumVertices);
	for (const FSoftSkinVertex& SoftSkinVertex : SkelMeshSection.SoftVertices)
	{
		RenderPositions.Add(SoftSkinVertex.Position);
		RenderNormals.Add(SoftSkinVertex.TangentZ);
		RenderTangents.Add(SoftSkinVertex.TangentX);
	}

	const TConstArrayView<uint32> SectionRenderIndices(SkeletalMeshLODModel.IndexBuffer.GetData() + BaseIndex, NumIndices);
	TArray<uint32> RenderIndices;
	RenderIndices.Reserve(SectionRenderIndices.Num());
	for (const uint32 SectionRenderIndex : SectionRenderIndices)
	{
		RenderIndices.Add(SectionRenderIndex - BaseVertexIndex);
	}

	const ClothingMeshUtils::ClothMeshDesc TargetMesh(RenderPositions, RenderNormals, RenderTangents, RenderIndices);

	// Each model's surface mesh, which a computed mapping and the candidates' distance ranking are against
	struct FModelSourceMesh
	{
		TConstArrayView<FVector3f> Positions;
		TArray<uint32> Indices;
		bool bIsValid = false;
	};
	TArray<FModelSourceMesh> ModelSourceMeshes;
	ModelSourceMeshes.SetNum(BindableAssetModels.Num());
	for (int32 AssetModelIndex = 0; AssetModelIndex < BindableAssetModels.Num(); ++AssetModelIndex)
	{
		const FBindableAssetModel& BindableAssetModel = BindableAssetModels[AssetModelIndex];
		FModelSourceMesh& ModelSourceMesh = ModelSourceMeshes[AssetModelIndex];
		ModelSourceMesh.bIsValid = GetModelSourceMesh(BindableAssetModel.Asset, BindableAssetModel.SimulationModelIndex, AssetLodIndex, ModelSourceMesh.Positions, ModelSourceMesh.Indices) &&
			ModelSourceMesh.Positions.Num() == BindableAssetModel.NumVertices;  // The mapping indexes the simulation vertices
	}

	// Compute a mapping against the model's surface mesh, the fallback when the model has no authored Proxy Deformer mapping for this section
	auto ComputeDeformerMapping = [this, &TargetMesh, &ModelSourceMeshes, NumVertices, AssetLodIndex](const FBindableAssetModel& BindableAssetModel, int32 AssetModelIndex)
		{
			// TODO: Embed flesh render vertices in the tetrahedra instead of on the surface triangles
			const FModelSourceMesh& ModelSourceMesh = ModelSourceMeshes[AssetModelIndex];
			const ClothingMeshUtils::ClothMeshDesc SourceMesh(ModelSourceMesh.Positions, ModelSourceMesh.Indices);  // Let it calculate the averaged normals as to match the simulation data output

			const FPointWeightMap MaxDistances = GetModelMaxDistances(
				BindableAssetModel.Asset,
				BindableAssetModel.SimulationModelIndex,
				AssetLodIndex,
				BindableAssetModel.NumVertices);

			constexpr bool bSmoothTransition = true;
			constexpr bool bUseMultipleInfluences = false;
			constexpr float SkinningKernelRadius = 100.f;
			Private::FSectionDeformerMapping Mapping;
			Mapping.AssetModelIndex = AssetModelIndex;
			Mapping.VertexOffset = BindableAssetModel.VertexOffset;
			Mapping.SimPositions = SourceMesh.GetPositions();
			ClothingMeshUtils::GenerateMeshToMeshVertData(
				Mapping.ClothVertData, TargetMesh, SourceMesh, &MaxDistances,
				bSmoothTransition, bUseMultipleInfluences, SkinningKernelRadius);
			Mapping.NumInfluences = NumVertices ? Mapping.ClothVertData.Num() / NumVertices : 0;
			return Mapping;
		};

	// Gather one candidate mapping per authored source in bind order: the asset's own render sections, else the collection's authored mappings, else a computed mapping
	TArray<Private::FSectionDeformerMapping> Candidates;
	for (int32 AssetModelIndex = 0; AssetModelIndex < BindableAssetModels.Num(); ++AssetModelIndex)
	{
		const FBindableAssetModel& BindableAssetModel = BindableAssetModels[AssetModelIndex];
		TArray<Private::FSectionDeformerMapping> ModelCandidates;
		bool bRejectedAuthoredMapping = false;  // One stale source discards the model's authored mappings as a whole, so no region is left silently skinned

		// Keep an authored mapping aligned to the section, unless its indices do not fit the model
		auto AddAuthoredCandidate = [this, &ModelCandidates, &bRejectedAuthoredMapping, &BindableAssetModel, &ModelSourceMeshes, AssetModelIndex, AssetLodIndex, NumVertices](TArray<FMeshToMeshVertData>&& ClothVertData)
			{
				Private::FSectionDeformerMapping Candidate;
				Candidate.AssetModelIndex = AssetModelIndex;
				Candidate.NumInfluences = NumVertices ? ClothVertData.Num() / NumVertices : 0;
				Candidate.VertexOffset = BindableAssetModel.VertexOffset;
				Candidate.SimPositions = ModelSourceMeshes[AssetModelIndex].bIsValid ? ModelSourceMeshes[AssetModelIndex].Positions : TConstArrayView<FVector3f>();
				Candidate.ClothVertData = MoveTemp(ClothVertData);
				if (Candidate.HasValidSimIndices(BindableAssetModel.NumVertices))
				{
					ModelCandidates.Add(MoveTemp(Candidate));
				}
				else
				{
					bRejectedAuthoredMapping = true;
					UE_LOGF(LogChaosDeformableSKMClothing, Error, "Clothing Data [%ls]: Asset [%ls] has a Proxy Deformer mapping indexing past its simulation mesh at LOD%d, so its authored mappings are ignored.",
						*GetName(), *BindableAssetModel.Asset->GetName(), AssetLodIndex);
				}
			};

		if (const FSkeletalMeshRenderData* const AssetRenderData = BindableAssetModel.Asset->GetResourceForRendering())
		{
			if (AssetRenderData->LODRenderData.IsValidIndex(AssetLodIndex))
			{
				const FSkeletalMeshLODRenderData& AssetLODRenderData = AssetRenderData->LODRenderData[AssetLodIndex];
				const FPositionVertexBuffer& AssetPositionVertexBuffer = AssetLODRenderData.StaticVertexBuffers.PositionVertexBuffer;

				for (const FSkelMeshRenderSection& AssetRenderSection : AssetLODRenderData.RenderSections)
				{
					// The asset's own sections are keyed by model index, and must have a mapping to copy from
					if (AssetRenderSection.CorrespondClothAssetIndex == BindableAssetModel.SimulationModelIndex &&
						AssetRenderSection.HasClothingData() &&
						AssetRenderSection.GetNumVertices() == NumVertices)
					{
						TArray<FVector3f> AssetPositions;
						AssetPositions.Reserve(NumVertices);
						for (int32 VertexIndex = 0; VertexIndex < NumVertices; ++VertexIndex)
						{
							AssetPositions.Add(AssetPositionVertexBuffer.VertexPosition(AssetRenderSection.BaseVertexIndex + (uint32)VertexIndex));
						}
						if (Private::IsAlignedToSection(RenderPositions, AssetPositions))
						{
							AddAuthoredCandidate(TArray<FMeshToMeshVertData>(AssetRenderSection.ClothMappingDataLODs[0]));
						}
					}
				}
			}
		}

		// Stripped render data can still provide the authored mappings from the collection
		if (!ModelCandidates.Num() && !bRejectedAuthoredMapping)
		{
			TArray<TPair<TConstArrayView<FVector3f>, TArray<FMeshToMeshVertData>>> CollectionMappings;
			GetModelCollectionDeformerMappings(BindableAssetModel.Asset, BindableAssetModel.SimulationModelIndex, AssetLodIndex, CollectionMappings);
			for (TPair<TConstArrayView<FVector3f>, TArray<FMeshToMeshVertData>>& CollectionMapping : CollectionMappings)
			{
				if (Private::IsAlignedToSection(RenderPositions, CollectionMapping.Key))
				{
					AddAuthoredCandidate(MoveTemp(CollectionMapping.Value));
				}
			}
		}

		if (ModelCandidates.Num() && !bRejectedAuthoredMapping)
		{
			Candidates.Append(MoveTemp(ModelCandidates));
		}
		else if (ModelSourceMeshes[AssetModelIndex].bIsValid)
		{
			UE_LOGF(LogChaosDeformableSKMClothing, Log, "Clothing Data [%ls]: Asset [%ls] has no Proxy Deformer mapping aligned to the bound section at LOD%d, so one is computed against its simulation mesh.",
				*GetName(), *BindableAssetModel.Asset->GetName(), AssetLodIndex);
			Candidates.Add(ComputeDeformerMapping(BindableAssetModel, AssetModelIndex));
		}
		else
		{
			// A model whose mapping can only be copied would leave a hole in the concatenated mesh, so the whole section stays skinned
			ReportIssue(FText::Format(
				LOCTEXT("NoDeformerSourceMesh",
					"Clothing Data [{0}]: no matching render section found in Asset [{1}] to copy the deformer bindings from, and its simulation model has no surface mesh at LOD{2} to compute them against; the section will stay skinned."),
				FText::FromString(GetName()),
				FText::FromName(BindableAssetModel.Asset->GetFName()),
				AssetLodIndex));
			return false;
		}
	}

	// A lone candidate keeps its records verbatim, several select per vertex by blend word, coverage, then distance
	const int32 SectionIndex = UE_PTRDIFF_TO_INT32(&SkelMeshSection - SkeletalMeshLODModel.Sections.GetData());
	TArray<FMeshToMeshVertData> MeshToMeshVertData;
	if (Candidates.Num() == 1)
	{
		MeshToMeshVertData = Candidates[0].ToSectionVertData();
	}
	else
	{
		int32 NumConflicts = 0;
		MeshToMeshVertData = Private::ComposeDeformerMappings(Candidates, RenderPositions, NumConflicts);
		if (NumConflicts)
		{
			ReportIssue(FText::Format(
				LOCTEXT("MultiAssetModelDeformerConflict",
					"Clothing Data [{0}]: {1} render vertices of section {2} at LOD{3} are deformed by more than one asset model; the one with the lowest SkinningBlend weight took precedence, then a model whose simulation mesh lies under the vertex, then the nearest one."),
				FText::FromString(GetName()),
				NumConflicts,
				SectionIndex,
				AssetLodIndex));
		}
	}
	if (!MeshToMeshVertData.Num())
	{
		return false;  // An empty mapping must not be installed, or the section is left partially bound
	}

	// Log the vertices no asset model deforms, since the vertices out of every simulation mesh's reach stay skinned by design
	const int32 NumInfluences = NumVertices ? MeshToMeshVertData.Num() / NumVertices : 0;
	int32 NumSkinnedVertices = 0;
	for (int32 VertexIndex = 0; VertexIndex < NumVertices; ++VertexIndex)
	{
		bool bIsSkinned = true;
		for (int32 Influence = 0; Influence < NumInfluences && bIsSkinned; ++Influence)
		{
			bIsSkinned = MeshToMeshVertData[VertexIndex * NumInfluences + Influence].SourceMeshVertIndices[3] == Private::FullySkinnedBlend;
		}
		NumSkinnedVertices += bIsSkinned ? 1 : 0;
	}
	UE_CLOGF(NumSkinnedVertices, LogChaosDeformableSKMClothing, Log, "Clothing Data [%ls]: %d of %d render vertices of section %d at LOD%d are deformed by no asset model and stay skinned.",
		*GetName(), NumSkinnedVertices, NumVertices, SectionIndex, AssetLodIndex);

	SkelMeshSection.ClothMappingDataLODs.SetNum(1);
	SkelMeshSection.ClothMappingDataLODs[0] = MoveTemp(MeshToMeshVertData);

	return true;
}

void UDeformableSKMClothingAssetBase::GetSimulationMesh(const int32 InMeshLodIndex, TArray<FVector3f>& OutPositions, TArray<uint32>& OutIndices, TArray<float>& OutMaxDistances) const
{
	OutPositions.Reset();
	OutIndices.Reset();
	OutMaxDistances.Reset();

	// An over-limit concatenation was already reported by the bind, which refused every LOD
	const TArray<FBindableAssetModel> BindableAssetModels = GatherBindableAssetModels(InMeshLodIndex);
	if (FBindableAssetModel::GetNumConcatenatedVertices(BindableAssetModels) > UE::Chaos::Deformable::Private::MaxSourceVertexCount)
	{
		return;
	}

	// Concatenate every bound asset model's simulation mesh in bind order. This must stay the order the runtime recomposes the group's data in.
	for (const FBindableAssetModel& BindableAssetModel : BindableAssetModels)
	{
		TConstArrayView<FVector3f> ModelPositions;
		TArray<uint32> ModelIndices;
		if (!GetModelSourceMesh(BindableAssetModel.Asset, BindableAssetModel.SimulationModelIndex, InMeshLodIndex, ModelPositions, ModelIndices))
		{
			ModelPositions = TConstArrayView<FVector3f>();
			ModelIndices.Reset();
		}
		const uint32 VertexOffset = (uint32)OutPositions.Num();  // A model without a surface mesh adds no vertices
		OutPositions.Append(ModelPositions);

		OutIndices.Reserve(OutIndices.Num() + ModelIndices.Num());
		for (const uint32 Index : ModelIndices)
		{
			OutIndices.Add(Index + VertexOffset);
		}

		OutMaxDistances.Append(GetModelMaxDistances(
			BindableAssetModel.Asset,
			BindableAssetModel.SimulationModelIndex,
			InMeshLodIndex,
			ModelPositions.Num()).Values);
	}
}

TArray<TPair<FText, FText>> UDeformableSKMClothingAssetBase::GetStats() const
{
	TArray<TPair<FText, FText>> Stats;
	for (int32 AssetModelIndex = 0; AssetModelIndex < GetNumAssetModels(); ++AssetModelIndex)
	{
		const UChaosDeformableAssetBase* const Asset = GetAssetModelAsset(AssetModelIndex);
		const int32 SimulationModelIndex = GetSimulationModelIndex(AssetModelIndex);
		if (!Asset || SimulationModelIndex < 0 || SimulationModelIndex >= Asset->GetNumSimulationModels())
		{
			continue;
		}
		if (const TSharedPtr<const FChaosDeformableSimulationModelBase> SimulationModel = Asset->GetSimulationModel(SimulationModelIndex))
		{
			if (GetNumAssetModels() > 1)
			{
				Stats.Emplace(FText::Format(LOCTEXT("AssetModelLabel", "Asset Model {0}: {1}"), FText::AsNumber(AssetModelIndex), FText::FromName(Asset->GetFName())), FText{});
			}
			for (int32 LodIndex = 0; LodIndex < SimulationModel->GetNumLods(); ++LodIndex)
			{
				Stats.Emplace(FText::Format(LOCTEXT("LodIndexLabel", "LOD {0}"), FText::AsNumber(LodIndex)), FText{});
				Stats.Emplace(LOCTEXT("VertexCount", "Vertices"), FText::AsNumber(SimulationModel->GetNumVertices(LodIndex)));
				Stats.Emplace(LOCTEXT("TriangleCount", "Triangles"), FText::AsNumber(SimulationModel->GetNumTriangles(LodIndex)));
				const FChaosDeformableSimulationLodModel& SimulationLodModel = SimulationModel->DeformableSimulationLodModels[LodIndex];
				Stats.Emplace(LOCTEXT("WeightMapCount", "Weight Maps"), FText::AsNumber(SimulationLodModel.WeightMaps.Num()));
				Stats.Emplace(LOCTEXT("MaxBoneWeights", "Bone Weights"), FText::AsNumber(SimulationLodModel.CalcMaxBoneInfluences()));
			}
		}
	}
	return Stats;
}

void UDeformableSKMClothingAssetBase::GetSkinnedAssetDependencies(TArray<USkinnedAsset*>& OutDependencies) const
{
	for (int32 AssetModelIndex = 0; AssetModelIndex < GetNumAssetModels(); ++AssetModelIndex)
	{
		if (USkinnedAsset* const Dependency = const_cast<UChaosDeformableAssetBase*>(GetAssetModelAsset(AssetModelIndex)))
		{
			OutDependencies.AddUnique(Dependency);
		}
	}
}

void UDeformableSKMClothingAssetBase::UnbindFromSkeletalMesh(USkeletalMesh* SkeletalMesh, const int32 MeshLodIndex, const int32 SectionIndex)
{
	if (SkeletalMesh)
	{
		ClothingAssetUtils::UnbindFromSkeletalMesh(*this, *SkeletalMesh, MeshLodIndex, SectionIndex);
	}
}

void UDeformableSKMClothingAssetBase::UpdateAllLODBiasMappings(USkeletalMesh* SkeletalMesh)
{
	check(SkeletalMesh);

	if (FSkeletalMeshModel* const SkeletalMeshModel = SkeletalMesh->GetImportedModel())
	{
		// Iterate through all source LODs with cloth that could lead to upper (raytraced) sections needing some additional mapping
		TIndirectArray<FSkeletalMeshLODModel>& LODModels = SkeletalMeshModel->LODModels;

		for (int32 LODIndex = LODModels.Num() - 1; LODIndex >= 0; --LODIndex)  // Iterate in reverse order to allow shrinking the mapping array first
		{
			// Go through all sections to find the one(s?) that uses this asset and clear the existing bias mappings
			TArray<FSkelMeshSection>& Sections = LODModels[LODIndex].Sections;

			for (int32 SectionIndex = 0; SectionIndex < Sections.Num(); ++SectionIndex)
			{
				if (Sections[SectionIndex].ClothingData.AssetGuid == GetAssetGuid() && Sections[SectionIndex].HasClothingData())  // A bind with no valid asset model keeps the guid without a mapping to bias
				{
					Sections[SectionIndex].ClothMappingDataLODs.SetNum(1);  // Only keep ClothMappingDataLODs[0] that is the same LOD mapping to remove LOD bias mappings

					if (SkeletalMesh->GetSupportRayTracing())  // This conditional is inside the loop so that the SetNum(1) can removed the unused bias mappings
					{
						// Updates the upper LODs mappings of the specified section from this LODIndex
						ClothingAssetUtils::UpdateLODBiasMappings(*this, SkeletalMesh, LODIndex, SectionIndex);
					}
				}
			}
		}
	}
}
#endif  // #if WITH_EDITOR

#undef LOCTEXT_NAMESPACE
