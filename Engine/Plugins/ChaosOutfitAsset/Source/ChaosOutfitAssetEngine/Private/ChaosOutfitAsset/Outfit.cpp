// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ChaosOutfitAsset/Outfit.h"
#include "Animation/ReferenceSkeletonModifier.h"
#include "Chaos/CollectionPropertyFacade.h"
#include "Chaos/PBDSphericalConstraint.h"
#include "ChaosClothAsset/ClothAsset.h"
#include "ChaosClothAsset/ClothEngineTools.h"
#include "ChaosClothAsset/ClothSimulationModel.h"
#include "ChaosClothAsset/CollectionClothFacade.h"
#include "ChaosOutfitAsset/BodyUserData.h"
#include "ChaosOutfitAsset/CollectionOutfitFacade.h"
#include "ChaosOutfitAsset/OutfitAsset.h"
#include "ChaosOutfitAsset/OutfitAssetPrivate.h"
#include "ChaosDeformableBase/DeformableRenderDataMerge.h"
#include "ChaosOutfitAsset/OutfitCollection.h"
#include "ChaosOutfitAsset/OutfitCrossClothSprings.h"
#include "ChaosOutfitAsset/SizedOutfitSource.h"
#include "Engine/SkeletalMesh.h"
#include "MeshResizing/RBFInterpolation.h"
#include "Misc/ScopedSlowTask.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Rendering/SkeletalMeshRenderDataInputs.h"
#include "StaticMeshResources.h"
#include "UObject/FortniteReleaseBranchCustomObjectVersion.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(Outfit)

#define LOCTEXT_NAMESPACE "ChaosOutfit"

struct UChaosOutfit::FLODRenderData
{
	// Half edge buffers are always regenerated on the last merge, a dummy buffer is used until then
	struct FDummyHalfEdgeBuffer
	{
		bool bHasHalfEdges = false;
		
		bool IsCPUDataValid() const
		{
			return bHasHalfEdges;
		}
		void CleanUp()
		{
			bHasHalfEdges = false;
		}
		void Init(const FRawStaticIndexBuffer16or32Interface&, const FPositionVertexBuffer&)
		{
			bHasHalfEdges = true;
		}
	};

	TArray<FSkelMeshRenderSection> RenderSections;
	FMultiSizeIndexContainer MultiSizeIndexContainer;
	FStaticMeshVertexBuffers StaticVertexBuffers;
	FSkinWeightVertexBuffer SkinWeightVertexBuffer;
	FSkeletalMeshVertexClothBuffer ClothVertexBuffer;
	FSkinWeightProfilesData SkinWeightProfilesData;
	TArray<FBoneIndexType> ActiveBoneIndices;
	TArray<FBoneIndexType> RequiredBones;
	FDummyHalfEdgeBuffer HalfEdgeBuffer;

	uint32 GetNumVertices() const
	{
		return StaticVertexBuffers.PositionVertexBuffer.GetNumVertices();
	}

	bool HasClothData() const
	{
		for (int32 SectionIdx = 0; SectionIdx < RenderSections.Num(); SectionIdx++)
		{
			if (RenderSections[SectionIdx].HasClothingData())
			{
				return true;
			}
		}
		return false;	
	}

	friend FArchive& operator<<(FArchive& Ar, UChaosOutfit::FLODRenderData& LODRenderData)
	{
		static const FName MultiSizeIndexContainerName(TEXT("UChaosOutfit::FLODRenderData.MultiSizeIndexContainer"));
		static const FName StaticPositionVertexBufferName(TEXT("UChaosOutfit::FLODRenderData.StaticVertexBuffers.PositionVertexBuffer"));
		static const FName StaticMeshVertexBufferName(TEXT("UChaosOutfit::FLODRenderData.StaticVertexBuffers.StaticMeshVertexBuffer"));
		static const FName StaticColorVertexBufferName(TEXT("UChaosOutfit::FLODRenderData.StaticVertexBuffers.ColorVertexBuffer"));
		static const FName ClothVertexBufferName(TEXT("UChaosOutfit::FLODRenderData.ClothVertexBuffer"));
		static const FName SourceRayTracingGeometryName(TEXT("UChaosOutfit::FLODRenderData.SourceRayTracingGeometry"));

		constexpr bool bNeedsCPUAccess = true;

		FSkelMeshRenderSection::SerializeArray(Ar, LODRenderData.RenderSections, UE::SkeletalMeshRenderData::GetSectionSerializeParams(Ar));

		LODRenderData.MultiSizeIndexContainer.Serialize(Ar, bNeedsCPUAccess);
		LODRenderData.MultiSizeIndexContainer.GetIndexBuffer()->SetResourceName(MultiSizeIndexContainerName);

		LODRenderData.StaticVertexBuffers.PositionVertexBuffer.Serialize(Ar, bNeedsCPUAccess);
		LODRenderData.StaticVertexBuffers.PositionVertexBuffer.SetResourceName(StaticPositionVertexBufferName);
		LODRenderData.StaticVertexBuffers.StaticMeshVertexBuffer.Serialize(Ar, bNeedsCPUAccess);
		LODRenderData.StaticVertexBuffers.StaticMeshVertexBuffer.SetResourceName(StaticMeshVertexBufferName);

		Ar << LODRenderData.SkinWeightVertexBuffer;
		if (LODRenderData.HasClothData()) // This requires that RenderSections have already been serialized/deserialized
		{
			Ar << LODRenderData.ClothVertexBuffer;
			LODRenderData.ClothVertexBuffer.SetResourceName(ClothVertexBufferName);
		}

		Ar << LODRenderData.ActiveBoneIndices;
		Ar << LODRenderData.RequiredBones;
		Ar << LODRenderData.HalfEdgeBuffer.bHasHalfEdges;

		return Ar;
	}
};

struct UChaosOutfit::FRenderData
{
	TIndirectArray<FLODRenderData> LODRenderData;
	uint8 NumInlinedLODs = 0;
	uint8 NumNonOptionalLODs = 0;
	bool bSupportRayTracing = false;

	friend FArchive& operator<<(FArchive& Ar, UChaosOutfit::FRenderData& InRenderData)
	{
		Ar << InRenderData.LODRenderData;
		Ar << InRenderData.NumInlinedLODs;
		Ar << InRenderData.NumNonOptionalLODs;
		Ar << InRenderData.bSupportRayTracing;

		return Ar;
	}
};

namespace UE::Chaos::OutfitAsset::Private
{
	template<typename T UE_REQUIRES(std::is_same_v<T, UChaosClothAssetBase> || std::is_same_v<T, TArray<FChaosOutfitPiece>>)>
	FChaosOutfitPiece Clone(const T& Pieces, int32 ModelIndex)
	{
		return FChaosOutfitPiece(Pieces, ModelIndex);
	}

	template<typename T UE_REQUIRES(std::is_same_v<T, UChaosClothAssetBase> || std::is_same_v<T, TArray<FChaosOutfitPiece>>)>
	FGuid GetAssetGuid(const T& Pieces, int32 ModelIndex);

	template<>
	FGuid GetAssetGuid<UChaosClothAssetBase>(const UChaosClothAssetBase& Pieces, int32 ModelIndex)
	{
		return Pieces.GetAssetGuid(ModelIndex);
	}

	template<>
	FGuid GetAssetGuid<TArray<FChaosOutfitPiece>>(const TArray<FChaosOutfitPiece>& Pieces, int32 ModelIndex)
	{
		return Pieces[ModelIndex].AssetGuid;
	}
}  // namespace UE::Chaos::OutfitAsset::Private

namespace UE::Chaos::OutfitAsset
{
	void SerializePieceCollections(FArchive& Ar, TArray<TSharedRef<const FManagedArrayCollection>>& Collections, const FString& PieceName, bool bTrimOnCook)
	{
		int32 NumCollections = Collections.Num();
		Ar << NumCollections;

		if (Ar.IsLoading())
		{
			Collections.Reset(NumCollections);
			for (int32 Index = 0; Index < NumCollections; ++Index)
			{
				TSharedRef<FManagedArrayCollection> NewCollection = MakeShared<FManagedArrayCollection>();
				NewCollection->Serialize(Ar);

				::Chaos::Softs::FCollectionPropertyMutableFacade MutablePropertyFacade(NewCollection);
				MutablePropertyFacade.PostSerialize(Ar);
				MutablePropertyFacade.SetAnimatable(::Chaos::Softs::FPBDSphericalBackstopConstraint::BackstopMeshNameName, true);  // The backstop mesh can now change at runtime, whatever flags the asset was saved with

				UE::Chaos::ClothAsset::FCollectionClothFacade ClothFacade(NewCollection);
				ClothFacade.PostSerialize(Ar);

				Collections.Emplace(MoveTemp(NewCollection));
			}
		}
		else
		{
#if WITH_EDITORONLY_DATA
			if (bTrimOnCook && Ar.IsCooking() && Ar.IsSaving())
			{
				// Strip render-mesh fields from each piece's collection on cook, mirroring UChaosClothAsset's cook-time trim
				const bool bLog = !Ar.IsObjectReferenceCollector();  // Suppress logs during the package harvester pass, the cooker calls Serialize again on the linker save pass
				const FString AssetPath = UE::Chaos::ClothAsset::FClothEngineTools::GetCookedAssetPath(Ar);
				for (int32 Index = 0; Index < NumCollections; ++Index)
				{
					const TSharedRef<const FManagedArrayCollection> Trimmed =
						UE::Chaos::ClothAsset::FClothEngineTools::TrimClothCollectionOnCook(
							FString::Printf(TEXT("%s Piece[%s]:[%d]"), *AssetPath, *PieceName, Index),
							Collections[Index],
							bLog);
					ConstCastSharedRef<FManagedArrayCollection>(Trimmed)->Serialize(Ar);
				}
			}
			else
#endif
			{
				for (int32 Index = 0; Index < NumCollections; ++Index)
				{
					ConstCastSharedRef<FManagedArrayCollection>(Collections[Index])->Serialize(Ar);
				}
			}
		}
	}

	void SerializeCrossPieceCollections(FArchive& Ar, TArray<TSharedRef<const FManagedArrayCollection>>& Collections)
	{
		int32 NumCollections = Collections.Num();
		Ar << NumCollections;

		if (Ar.IsLoading())
		{
			Collections.Reset(NumCollections);
			for (int32 Index = 0; Index < NumCollections; ++Index)
			{
				TSharedRef<FManagedArrayCollection> NewCollection = MakeShared<FManagedArrayCollection>();
				NewCollection->Serialize(Ar);

				::Chaos::Softs::FCollectionPropertyMutableFacade MutablePropertyFacade(NewCollection);
				MutablePropertyFacade.PostSerialize(Ar);

				Collections.Emplace(MoveTemp(NewCollection));
			}
		}
		else
		{
			for (int32 Index = 0; Index < NumCollections; ++Index)
			{
				ConstCastSharedRef<FManagedArrayCollection>(Collections[Index])->Serialize(Ar);  // Saving doesn't mutate the collection
			}
		}
	}
}  // namespace UE::Chaos::OutfitAsset

FChaosOutfitPiece::FChaosOutfitPiece()
	: ClothSimulationModel(MakeShared<FChaosClothSimulationModel>())
{
}

FChaosOutfitPiece::~FChaosOutfitPiece() = default;

FChaosOutfitPiece::FChaosOutfitPiece(
	FName InName,
	FGuid InAssetGuid,
	const UPhysicsAsset* InPhysicsAsset,
	const FChaosClothSimulationModel& InClothSimulationModel,
	const TArray<TSharedRef<const FManagedArrayCollection>>& InCollections)
	: FChaosDeformablePieceBase(InName, InAssetGuid, InPhysicsAsset, InCollections)
	, ClothSimulationModel(MakeShared<FChaosClothSimulationModel>(InClothSimulationModel))
{
}

FChaosOutfitPiece::FChaosOutfitPiece(const UChaosClothAssetBase& ClothAssetBase, int32 ModelIndex)
	: FChaosOutfitPiece(
		ClothAssetBase.GetSimulationModelName(ModelIndex),
		ClothAssetBase.GetAssetGuid(ModelIndex),
		ClothAssetBase.GetPhysicsAssetForModel(ModelIndex),
		*ClothAssetBase.GetClothSimulationModel(ModelIndex),
		ClothAssetBase.GetCollections(ModelIndex))
{}

FChaosOutfitPiece::FChaosOutfitPiece(const FChaosOutfitPiece& Other)
	: FChaosDeformablePieceBase(Other)
	, ClothSimulationModel(MakeShared<FChaosClothSimulationModel>(*Other.ClothSimulationModel))
{}

FChaosOutfitPiece::FChaosOutfitPiece(FChaosOutfitPiece&& Other)
	: FChaosDeformablePieceBase(MoveTemp(Other))
	, ClothSimulationModel(MoveTemp(Other.ClothSimulationModel))
{}

FChaosOutfitPiece& FChaosOutfitPiece::operator=(const FChaosOutfitPiece& Other)
{
	if (&Other != this)
	{
		FChaosDeformablePieceBase::operator=(Other);
		*ClothSimulationModel = *Other.ClothSimulationModel;
	}
	return *this;
}

FChaosOutfitPiece& FChaosOutfitPiece::operator=(FChaosOutfitPiece&& Other)
{
	if (&Other != this)
	{
		FChaosDeformablePieceBase::operator=(MoveTemp(Other));
		ClothSimulationModel = MoveTemp(Other.ClothSimulationModel);
	}
	return *this;
}

bool FChaosOutfitPiece::Serialize(FArchive& Ar)
{
	// Serialize what can be done with tagged properties
	{
		UScriptStruct* const Struct = FChaosOutfitPiece::StaticStruct();
		Struct->SerializeTaggedProperties(Ar, (uint8*)this, Struct, nullptr);
	}
	// Custom serialize the model since TSharedRef can't be declared as UPROPERTY
	{
		UScriptStruct* const Struct = FChaosClothSimulationModel::StaticStruct();
		Struct->SerializeTaggedProperties(Ar, (uint8*)&ClothSimulationModel.Get(), Struct, nullptr);
	}
	// Custom serialize the collections since TArray<TSharedRef> can't be declared as UPROPERTY
	constexpr bool bTrimOnCook = true;
	UE::Chaos::OutfitAsset::SerializePieceCollections(Ar, Collections, Name.ToString(), bTrimOnCook);
	return true;
}

void FChaosOutfitPiece::RemapBoneIndices(const TArray<int32>& BoneMap)
{
	ClothSimulationModel->RemapBoneIndices(BoneMap);
}

UChaosOutfit::UChaosOutfit(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Init(
		Pieces,
		ReferenceSkeleton,
		RenderData,
		Materials,
		OutfitCollection,
		CrossClothCollections);
}

UChaosOutfit::UChaosOutfit(FVTableHelper& Helper)
	: Super(Helper)
{}

UChaosOutfit::~UChaosOutfit() = default;

void UChaosOutfit::Append(const UChaosOutfit& Other, const FString& BodySizeNameFilter)
{
	Merge(
		Other.GetReferenceSkeleton(),
		Other.RenderData.Get(),
		Other.Materials,
		Other.OutfitCollection,
		Other.Pieces,
		Other.Pieces.Num(),
		Other.CrossClothCollections,
		BodySizeNameFilter,
		Pieces,
		ReferenceSkeleton,
		RenderData.Get(),
		Materials,
		OutfitCollection,
		CrossClothCollections);
}

void UChaosOutfit::Add(const UChaosClothAssetBase& ClothAssetBase)
{
	using namespace UE::Chaos::OutfitAsset;

	// Retrieve the input outfit collection
	TOptional<FManagedArrayCollection> InOutfitCollection;
	const FManagedArrayCollection* InOutfitCollectionPtr = nullptr;

	if (const UChaosClothAsset* ClothAsset = ExactCast<const UChaosClothAsset>(&ClothAssetBase))
	{
		// Build some outfit metadata for this cloth asset
		FCollectionOutfitFacade InOutfitFacade(InOutfitCollection.Emplace());
		InOutfitFacade.DefineSchema();

		const FGuid OutfitGuid = FGuid::NewGuid();
		const int32 BodySize = InOutfitFacade.FindOrAddBodySize(DefaultBodySize.ToString());  // TODO: Should the default body size be part of the schema?
		InOutfitFacade.AddOutfit(OutfitGuid, BodySize, ClothAssetBase);

		InOutfitCollectionPtr = &InOutfitCollection.GetValue();
	}
	else if(const UChaosOutfitAsset* const OutfitAsset = ExactCast<const UChaosOutfitAsset>(&ClothAssetBase))
	{
		InOutfitCollectionPtr = &OutfitAsset->GetOutfitCollection();
	}
	check(InOutfitCollectionPtr);

	// Add cloth/outfit asset
	Merge(
		ClothAssetBase.GetRefSkeleton(),
		ClothAssetBase.GetResourceForRendering(),
		ClothAssetBase.GetMaterials(),
		*InOutfitCollectionPtr,
		ClothAssetBase,
		ClothAssetBase.GetNumSimulationModels(),
		ClothAssetBase.GetCrossClothCollections(),
		{},
		Pieces,
		ReferenceSkeleton,
		RenderData.Get(),
		Materials,
		OutfitCollection,
		CrossClothCollections);
}

void UChaosOutfit::Add(const FChaosSizedOutfitSource& SizedOutfitSource, const FGuid& OutfitGuid)
{
	using namespace UE::Chaos::OutfitAsset;

	// Add body size
	FManagedArrayCollection InOutfitCollection;
	FCollectionOutfitFacade InOutfitFacade(InOutfitCollection);
	InOutfitFacade.DefineSchema();

	int32 BodySize = INDEX_NONE;

	const FString BodySizeName = SizedOutfitSource.GetBodySizeName();
	if (!BodySizeName.IsEmpty())
	{
		TArray<FSoftObjectPath> BodyPartsSkeletalMeshes;
		TArray<TArray<int32>> InterpolationData_SampleIndices;
		TArray<TArray<FVector3f>> InterpolationData_SampleRestPositions;
		TArray<TArray<float>> InterpolationData_InterpolationWeights;
		BodyPartsSkeletalMeshes.Reserve(SizedOutfitSource.SourceBodyParts.Num());
		TMap<FString, float> Measurements;
		for (const TObjectPtr<const USkeletalMesh>& SourceBodyPart : SizedOutfitSource.SourceBodyParts)
		{
			if (SourceBodyPart)
			{
				if (SourceBodyPart->GetAssetUserDataArray())
				{
					for (const UAssetUserData* const AssetUserData : *SourceBodyPart->GetAssetUserDataArray())  // Not using the simpler GetAssetUserDataOfClass here because it is not const
					{
						if (const UChaosOutfitAssetBodyUserData* const BodyAssetUserData =
							Cast<const UChaosOutfitAssetBodyUserData>(AssetUserData))
						{
							Measurements.Append(BodyAssetUserData->Measurements);
							break;
						}
					}
				}
				BodyPartsSkeletalMeshes.Emplace(SourceBodyPart->GetPathName());
#if WITH_EDITORONLY_DATA
				if (SizedOutfitSource.NumResizingInterpolationPoints > 0)
				{
					FMeshResizingRBFInterpolationData InterpData;
					if (const FMeshDescription* const MeshDescription = SourceBodyPart->GetMeshDescription(0))
					{
						constexpr float NumSteps = 1.f;
						FScopedSlowTask SlowTask(NumSteps);
						SlowTask.MakeDialog();  // Can't delay the dialog or it won't show up
						SlowTask.EnterProgressFrame(NumSteps, LOCTEXT("GeneratingRBFInterpolationWeights", "Generating RBF interpolation weights (please wait, this can take several minutes)..."));
						SlowTask.TickProgress();
						SlowTask.ForceRefresh();
						UE::MeshResizing::FRBFInterpolation::GenerateWeights(*MeshDescription, SizedOutfitSource.NumResizingInterpolationPoints, InterpData);
					}
					InterpolationData_SampleIndices.Emplace(MoveTemp(InterpData.SampleIndices));
					InterpolationData_SampleRestPositions.Emplace(MoveTemp(InterpData.SampleRestPositions));
					InterpolationData_InterpolationWeights.Emplace(MoveTemp(InterpData.InterpolationWeights));
				}
#endif
			}
		}
		FCollectionOutfitConstFacade::FRBFInterpolationDataWrapper InterpolationData;
		InterpolationData.SampleIndices = TConstArrayView<TArray<int32>>(InterpolationData_SampleIndices);
		InterpolationData.SampleRestPositions = TConstArrayView<TArray<FVector3f>>(InterpolationData_SampleRestPositions);
		InterpolationData.InterpolationWeights = TConstArrayView<TArray<float>>(InterpolationData_InterpolationWeights);
		BodySize = InOutfitFacade.AddBodySize(BodySizeName, BodyPartsSkeletalMeshes, Measurements, InterpolationData);
	}
	else
	{
		BodySize = InOutfitFacade.FindOrAddBodySize(DefaultBodySize.ToString());
	}

	// Add source asset pieces
	if (const UChaosClothAssetBase* const ClothAssetBase = SizedOutfitSource.SourceAsset)
	{
		// Move the entire set of outfit pieces under the new size/GUID
		InOutfitFacade.AddOutfit(OutfitGuid, BodySize, *ClothAssetBase);

		// Add cloth/outfit asset
		Merge(
			ClothAssetBase->GetRefSkeleton(),
			ClothAssetBase->GetResourceForRendering(),
			ClothAssetBase->GetMaterials(),
			InOutfitCollection,
			*ClothAssetBase,
			ClothAssetBase->GetNumSimulationModels(),
			ClothAssetBase->GetCrossClothCollections(),
			{},
			Pieces,
			ReferenceSkeleton,
			RenderData.Get(),
			Materials,
			OutfitCollection,
			CrossClothCollections);
	}
	else
	{
		// Only add the size
		FCollectionOutfitFacade OutfitFacade(OutfitCollection);
		OutfitFacade.Append(InOutfitFacade);
	}
}

void UChaosOutfit::CopyTo(
	TArray<FChaosOutfitPiece>& OutPieces,
	FReferenceSkeleton& OutReferenceSkeleton,
	TUniquePtr<FSkeletalMeshRenderData>& OutSkeletalMeshRenderData,
	TArray<FSkeletalMaterial>& OutMaterials,
	FManagedArrayCollection& OutOutfitCollection,
	TArray<TSharedRef<const FManagedArrayCollection>>& OutCrossClothCollections) const
{
	Init(
		OutPieces,
		OutReferenceSkeleton,
		OutSkeletalMeshRenderData,
		OutMaterials,
		OutOutfitCollection,
		OutCrossClothCollections);

	Merge(
		ReferenceSkeleton,
		RenderData.Get(),
		Materials,
		OutfitCollection,
		Pieces,
		Pieces.Num(),
		CrossClothCollections,
		{},
		OutPieces,
		OutReferenceSkeleton,
		OutSkeletalMeshRenderData.Get(),
		OutMaterials,
		OutOutfitCollection,
		OutCrossClothCollections);
}

int32 UChaosOutfit::GetNumLods() const
{
	int32 NumLods = 0;
	for (const FChaosOutfitPiece& Piece : Pieces)
	{
		NumLods = FMath::Max(Piece.Collections.Num(), NumLods);
	}
	return NumLods;
}

TArray<TSharedRef<const FManagedArrayCollection>> UChaosOutfit::GetClothCollections(int32 StartLodIndex) const
{
	int32 NumLods;
	if (StartLodIndex == INDEX_NONE)
	{
		// Get all LODs
		NumLods = GetNumLods();
		StartLodIndex = 0;
	}
	else
	{
		NumLods = 1;
	}

	TArray<TSharedRef<const FManagedArrayCollection>> ClothCollections;
	ClothCollections.Reserve(NumLods * Pieces.Num());

	TSharedRef<FManagedArrayCollection> EmptyClothCollection = MakeShared<FManagedArrayCollection>();
	UE::Chaos::ClothAsset::FCollectionClothFacade ClothFacade(EmptyClothCollection);
	ClothFacade.DefineSchema();

	for (const FChaosOutfitPiece& Piece : Pieces)
	{
		for (int32 LodIndex = StartLodIndex; LodIndex < StartLodIndex + NumLods; ++LodIndex)
		{
			ClothCollections.Emplace(Piece.Collections.IsValidIndex(LodIndex) ?
				Piece.Collections[LodIndex] :
				EmptyClothCollection);
		}
	}
	return ClothCollections;
}

bool UChaosOutfit::HasBodySize(const FString& SizeName) const
{
	UE::Chaos::OutfitAsset::FCollectionOutfitConstFacade OutfitFacade(OutfitCollection);
	return OutfitFacade.IsValid() && OutfitFacade.HasBodySize(SizeName);
}

void UChaosOutfit::Serialize(FArchive& Ar)
{
	Super::Serialize(Ar);

	Ar << ReferenceSkeleton;
	Ar << *RenderData;
	if (Ar.IsLoading())
	{
		UE::Chaos::OutfitAsset::FCollectionOutfitFacade OutfitFacade(OutfitCollection);
		OutfitFacade.PostSerialize(Ar);
	}
	SerializeCrossClothCollections(Ar, CrossClothCollections);
}

void UChaosOutfit::SerializeCrossClothCollections(FArchive& Ar, TArray<TSharedRef<const FManagedArrayCollection>>& InOutCrossClothCollections)
{
	Ar.UsingCustomVersion(FFortniteReleaseBranchCustomObjectVersion::GUID);
	if (Ar.CustomVer(FFortniteReleaseBranchCustomObjectVersion::GUID) < FFortniteReleaseBranchCustomObjectVersion::ChaosOutfitCrossClothCollections)
	{
		InOutCrossClothCollections.Reset();
		return;
	}
	UE::Chaos::OutfitAsset::SerializeCrossPieceCollections(Ar, InOutCrossClothCollections);
}

template<typename RenderDataType UE_REQUIRES_DEFINITION(std::is_same_v<RenderDataType, FSkeletalMeshRenderData> || std::is_same_v<RenderDataType, UChaosOutfit::FRenderData>)>
void UChaosOutfit::Init(
	TArray<FChaosOutfitPiece>& OutPieces,
	FReferenceSkeleton& OutReferenceSkeleton,
	TUniquePtr<RenderDataType>& OutSkeletalMeshRenderData,
	TArray<FSkeletalMaterial>& OutMaterials,
	FManagedArrayCollection& OutOutfitCollection,
	TArray<TSharedRef<const FManagedArrayCollection>>& OutCrossClothCollections)
{
	OutPieces.Reset();
	OutReferenceSkeleton.Empty();
	OutSkeletalMeshRenderData = MakeUnique<RenderDataType>();
	OutMaterials.Reset();
	OutOutfitCollection.Reset();
	OutCrossClothCollections.Reset();

	// Create a default valid reference skeleton
	OutReferenceSkeleton.Empty(1);
	FReferenceSkeletonModifier ReferenceSkeletonModifier(OutReferenceSkeleton, nullptr);
	FMeshBoneInfo MeshBoneInfo;
	constexpr const TCHAR* RootName = TEXT("Root");
	MeshBoneInfo.ParentIndex = INDEX_NONE;
#if WITH_EDITORONLY_DATA
	MeshBoneInfo.ExportName = RootName;
#endif
	MeshBoneInfo.Name = FName(RootName);
	ReferenceSkeletonModifier.Add(MeshBoneInfo, FTransform::Identity);

	// Set default values for the empty render data that can be usefully used in a merge
	OutSkeletalMeshRenderData->bSupportRayTracing = false;

	// Init outfit collection
	UE::Chaos::OutfitAsset::FCollectionOutfitFacade OutfitFacade(OutOutfitCollection);
	OutfitFacade.DefineSchema();
}

template<typename InRenderDataType, typename OutRenderDataType, typename PiecesType>
void UChaosOutfit::Merge(
	const FReferenceSkeleton& InReferenceSkeleton,
	const InRenderDataType* const InSkeletalMeshRenderData,
	const TArray<FSkeletalMaterial>& InMaterials,
	const FManagedArrayCollection& InOutfitCollection,
	const PiecesType& Pieces,
	const int32 NumPieces,
	TConstArrayView<TSharedRef<const FManagedArrayCollection>> InCrossClothCollections,
	const FString& BodySizeNameFilter,
	TArray<FChaosOutfitPiece>& OutPieces,
	FReferenceSkeleton& OutReferenceSkeleton,
	OutRenderDataType* const OutSkeletalMeshRenderData,
	TArray<FSkeletalMaterial>& OutMaterials,
	FManagedArrayCollection& OutOutfitCollection,
	TArray<TSharedRef<const FManagedArrayCollection>>& OutCrossClothCollections)
{
	using namespace UE::Chaos::OutfitAsset;

	// Filter the body size pieces to merge, or select all pieces
	TArray<FGuid> AssetGuidsFilter;

	const FCollectionOutfitConstFacade InOutfitFacade(InOutfitCollection);
	FCollectionOutfitFacade OutOutfitFacade(OutOutfitCollection);
	check(InOutfitFacade.IsValid());
	check(OutOutfitFacade.IsValid());
	
	if (!BodySizeNameFilter.IsEmpty())
	{
		// Filter to the requested body size
		const int32 BodySize = InOutfitFacade.FindBodySize(BodySizeNameFilter);
		if (BodySize == INDEX_NONE)
		{
			UE_LOGF(LogChaosOutfitAsset, Display, "The requested body size [%ls] isn't available to merge.", *BodySizeNameFilter);
			return;
		}

		// Find all pieces assigned to this body size
		TMap<FGuid, FString> OutfitPieces;
		for (const FGuid& Guid : InOutfitFacade.GetOutfitGuids())
		{
			OutfitPieces.Append(InOutfitFacade.GetOutfitPieces(Guid, BodySize));
		}
		OutfitPieces.GetKeys(AssetGuidsFilter);

		// Merge collection, but only the requested body size
		OutOutfitFacade.Append(InOutfitFacade, BodySize);
	}
	else
	{
		// Add all pieces to the merge
		AssetGuidsFilter = InOutfitFacade.GetOutfitPiecesGuids();

		// Merge the entire collection
		OutOutfitFacade.Append(InOutfitFacade);
	}

	// Select the pieces to merge
	TArray<FChaosOutfitPiece> MergedPieces;
	MergedPieces.Reserve(NumPieces);
	for (int32 PieceIndex = 0; PieceIndex < NumPieces; ++PieceIndex)
	{
		if (AssetGuidsFilter.Contains(Private::GetAssetGuid(Pieces, PieceIndex)))
		{
			FChaosOutfitPiece& Piece = MergedPieces.Add_GetRef(Private::Clone(Pieces, PieceIndex));
			// TODO: Fix case where a piece already exists in the outfit as to not mess up the LODRenderData piece indices
			UE_CLOGF(OutPieces.ContainsByPredicate([&Piece](const FChaosOutfitPiece& OutPiece) { return OutPiece.AssetGuid == Piece.AssetGuid; }),
				LogChaosOutfitAsset, Warning, "Piece [%ls] already exists in this Outfit!", *Piece.Name.ToString());
		}
	}

	// Merge skeleton, pieces, materials and render data, only for existing LODs
	// Note: This does not create LODs for the added sections when they are missing
	//       as it would require to duplicate data and add new LODBias clothing data.
	TArray<FGuid> AssetGuids;
	UE::Chaos::DeformableAssetBase::MergeSourceAsset(
		InReferenceSkeleton,
		InSkeletalMeshRenderData,
		InMaterials,
		MoveTemp(MergedPieces),
		OutReferenceSkeleton,
		OutSkeletalMeshRenderData,
		OutMaterials,
		OutPieces,
		AssetGuids);

	// Merge the data spanning pieces, dropping the spring sets whose pieces were filtered out
	AppendCrossPieceCollections(InCrossClothCollections, &AssetGuids, OutCrossClothCollections);
}

#undef LOCTEXT_NAMESPACE
