// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ChaosDeformable/DeformableAsset.h"
#include "ChaosDeformable/DeformableAssetPrivate.h"
#include "ChaosDeformable/DeformableFleshSimulationModel.h"
#include "ChaosDeformable/DeformableSolverLODProperties.h"
#include "ChaosClothAsset/ClothAssetBase.h"
#include "ChaosDeformableBase/DeformableRenderDataMerge.h"
#include "ChaosDeformableBase/DeformableSimulationModelBase.h"
#include "ChaosOutfitAsset/Outfit.h"
#include "ChaosOutfitAsset/OutfitCrossClothSprings.h"
#include "Chaos/CollectionPropertyFacade.h"
#include "ChaosFlesh/FleshAsset.h"
#include "ReferenceSkeleton.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "ComponentReregisterContext.h"
#include "Engine/Engine.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAssetAsyncCompileUtils.h"
#include "HAL/IConsoleManager.h"
#include "ProfilingDebugging/ResourceSize.h"
#include "GeometryCollection/ManagedArrayCollection.h"
#include "PhysicsEngine/PhysicsAsset.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "SkinnedMeshComponentScopes.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectIterator.h"

#if WITH_EDITORONLY_DATA
#include "DerivedDataCacheKey.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(DeformableAsset)

// If Chaos deformable asset derived data needs to be rebuilt (new format, serialization differences, etc.) replace the version GUID below with a new one. 
// In case of merge conflicts with DDC versions, you MUST generate a new GUID and set this new GUID as the version.
#define CHAOS_DEFORMABLE_ASSET_DERIVED_DATA_VERSION TEXT("803D14D9EF1243C89E3F044F07CD0146")

#define LOCTEXT_NAMESPACE "DeformableAsset"

namespace UE::Chaos::Deformable::Private
{
	// Inactive until IsMinLodQualityLevelEnable is turned on, see its TODO
	const TCHAR* MinLodQualityLevelCVarName = TEXT("p.DeformableAsset.MinLodQualityLevel");
	const TCHAR* MinLodQualityLevelScalabilitySection = TEXT("ViewDistanceQuality");
	int32 MinLodQualityLevel = -1;
	FAutoConsoleVariableRef CVarDeformableAssetMinLodQualityLevel(
		MinLodQualityLevelCVarName,
		MinLodQualityLevel,
		TEXT("The quality level for the Min stripping LOD. \n"),
		FConsoleVariableDelegate::CreateLambda([](IConsoleVariable* /*Variable*/)
			{
#if WITH_EDITOR || PLATFORM_DESKTOP
				for (TObjectIterator<UDeformableAsset> It; It; ++It)
				{
					UDeformableAsset* const DeformableAsset = *It;
					if (DeformableAsset && DeformableAsset->IsMinLodQualityLevelEnable() && DeformableAsset->GetQualityLevelMinLod().PerQuality.Num() > 0)
					{
						FSkinnedMeshComponentRecreateRenderStateContext Context(DeformableAsset, false);
					}
				}
#endif
			}),
		ECVF_Scalability);

#if !UE_BUILD_SHIPPING
	FAutoConsoleCommandWithArgsAndOutputDevice CmdDeformableMemoryReport(
		TEXT("p.DeformableAsset.MemoryReport"),
		TEXT("Outputs memory usage for the provided deformable asset name"),
		FConsoleCommandWithArgsAndOutputDeviceDelegate::CreateLambda([](TArray<FString> Args, FOutputDevice& Ar)
		{
			if (Args.Num() != 1)
			{
				Ar.Logf(TEXT("Invalid usage, should be: p.DeformableAsset.MemoryReport <ObjectName>"));
				return;
			}

			const FString& ObjectName = Args[0];
			UDeformableAsset* const Obj = FindFirstObject<UDeformableAsset>(*ObjectName, EFindFirstObjectOptions::None, ELogVerbosity::Warning, TEXT("p.DeformableAsset.MemoryReport"));
			if (Obj)
			{
				UE_LOGF(LogChaosDeformableAsset, Display, "\n%ls", *Obj->BuildMemoryReport());
			}
		}),
		ECVF_Cheat
	);
#endif  // !UE_BUILD_SHIPPING
}

UDeformableAsset::UDeformableAsset(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	MinQualityLevelLOD.SetQualityLevelCVarForCooking(UE::Chaos::Deformable::Private::MinLodQualityLevelCVarName, UE::Chaos::Deformable::Private::MinLodQualityLevelScalabilitySection);
}

UDeformableAsset::UDeformableAsset(FVTableHelper& Helper)
	: Super(Helper)
{
}

PRAGMA_DISABLE_DEPRECATION_WARNINGS
UDeformableAsset::~UDeformableAsset() = default;
PRAGMA_ENABLE_DEPRECATION_WARNINGS

void UDeformableAsset::Serialize(FArchive& Ar)
{
	LLM_SCOPE_BYNAME(TEXT("Physics/Deformable"));
	Super::Serialize(Ar);  // walks Pieces (-> FChaosDeformablePiece::Serialize) and base (RefSkeleton)

	// NOTE(deformable-legacy): assets saved before the per-LOD collections (or the cross piece collections) are incompatible; delete and rebuild from the dataflow graph.
	UE::Chaos::OutfitAsset::SerializeCrossPieceCollections(Ar, DeformableCollections);  // Same layout as the cross piece collections: per-LOD collections with properties
	UE::Chaos::OutfitAsset::SerializeCrossPieceCollections(Ar, CrossPieceCollections);

	bool bCooked = Ar.IsCooking();
	Ar << bCooked;  // Asset on disk has this byte; do not drop without re-saving or version-gating.

	// Render data is embedded only in cooked packages (editor packages keep it in the DDC via StoreDerivedData / CacheDerivedData).
	// NOTE(deformable-legacy): legacy editor packages with inline render data must be deleted and re-created (no version gate).
	if (bCooked && !IsTemplate() && !Ar.IsCountingMemory())  // Counting of these resources is done in GetResourceSizeEx
	{
		LLM_SCOPE_BYNAME(TEXT("Physics/DeformableRendering"));
		SerializeCookedRenderData(Ar);
	}
}

void UDeformableAsset::PostSerializeCookedRenderData()
{
	MatchLODInfoToCookedRenderData();
}

void UDeformableAsset::PostLoad()
{
	LLM_SCOPE_BYNAME(TEXT("Physics/Deformable"));
	Super::PostLoad();
}

#if WITH_EDITOR
void UDeformableAsset::ExecuteBuildInternal(FSkinnedAssetBuildContext& Context)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UDeformableAsset::ExecuteBuildInternal);

	// This scope allows us to use any locked properties without causing stalls
	FSkinnedAssetAsyncBuildScope AsyncBuildScope(this);

	// This async-build pass only refreshes texture-streamer data (deformable render data is built and DDC-stored in the dataflow terminal's Build).

	// Build the material channel data used by the texture streamer
	UpdateUVChannelData(true);
}

void UDeformableAsset::BeginPostLoadAssetImpl(FSkinnedAssetPostLoadContext& Context)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UDeformableAsset::BeginPostLoadAssetImpl);

	// We're done touching Pieces/DeformableCollection, so unlock for read
	ReleaseAsyncProperty(EDeformableAssetAsyncProperties::DeformableCollection, ESkinnedAssetAsyncPropertyLockType::WriteOnly);

	ConvertMinLodToQualityLevel();
}

void UDeformableAsset::ExecutePostLoadAssetImpl(FSkinnedAssetPostLoadContext& Context)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UDeformableAsset::ExecutePostLoadAssetImpl);

	// Fetch the merged render data from the DDC, which editor packages rely on instead of embedding it inline.
	if (!GetOutermost()->bIsCookedForEditor && GetResourceForRendering() == nullptr)
	{
		CacheDerivedData(&Context);
		Context.bHasCachedDerivedData = true;

		// A miss cannot self-heal: Build needs the source assets' render data, which the asset does not retain
		if (Pieces.Num() > 0 && (GetResourceForRendering() == nullptr || GetResourceForRendering()->LODRenderData.IsEmpty()))
		{
			UE_LOGF(LogChaosDeformableAsset, Warning,
				"[%ls] no cached render data (DDC miss, e.g. after a derived data version change): the asset renders nothing until its Dataflow is re-evaluated and the package re-saved.",
				*GetName());
		}
	}
}
#endif // #if WITH_EDITOR

FString UDeformableAsset::GetAsyncPropertyName(uint64 Property) const
{
	return GetAsyncPropertyNameWithDerived<EDeformableAssetAsyncProperties>(Property);
}

#if WITH_EDITOR
FString UDeformableAsset::BuildDerivedDataKey(const ITargetPlatform* TargetPlatform)
{
	FString KeySuffix;
	KeySuffix += AssetGuid.ToString();

	for (const FChaosDeformablePiece& Piece : Pieces)
	{
		KeySuffix += Piece.AssetGuid.ToString();
	}

	AppendBuildSettingsToDDCKey(KeySuffix, TargetPlatform);

	return UE::DerivedData::BuildLegacyCacheKeyString(
		GetDerivedDataPrefix(),
		GetDerivedDataVersion(),
		KeySuffix
	);
}

const TCHAR* UDeformableAsset::GetDerivedDataVersion() const
{
	return CHAOS_DEFORMABLE_ASSET_DERIVED_DATA_VERSION;
}
#endif // WITH_EDITOR

void UDeformableAsset::MergeSourceAsset(const FReferenceSkeleton& InRefSkeleton, const FSkeletalMeshRenderData* InRenderData, TConstArrayView<FSkeletalMaterial> InMaterials,
	TArray<FChaosDeformablePiece>&& InPieces, TConstArrayView<TSharedRef<const FManagedArrayCollection>> InCrossPieceCollections,
	FSkeletalMeshRenderData& OutRenderData)
{
	// Same merge as the outfit: the merged LOD count is the max across sources, a source with fewer LODs has no sections at the higher LODs
	TArray<FGuid> MergedPieceGuids;
	UE::Chaos::DeformableAssetBase::MergeSourceAsset(
		InRefSkeleton, InRenderData, InMaterials, MoveTemp(InPieces),
		GetRefSkeleton(), &OutRenderData, Materials, Pieces, MergedPieceGuids);

	// Keep the data spanning the merged pieces, same rule as the outfit merge
	UE::Chaos::OutfitAsset::AppendCrossPieceCollections(InCrossPieceCollections, &MergedPieceGuids, CrossPieceCollections);
}

TConstArrayView<TSharedRef<const FManagedArrayCollection>> UDeformableAsset::GetCrossPieceCollections() const
{
	WaitUntilAsyncPropertyReleased(EDeformableAssetAsyncProperties::DeformableCollection, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
	return CrossPieceCollections;
}

void UDeformableAsset::Build(const TArray<TObjectPtr<UObject>>& InAssets)
{
	FinishAsyncCompilation();

	// Unregister dependent components, the context will reregister them at the end of the scope
	const FMultiComponentReregisterContext MultiComponentReregisterContext(GetDependentComponents());

	// Stop the rendering
	ReleaseResources();

	// A new guid per build so the DDC key changes even when the source assets are rebuilt with the same guids
	AssetGuid = FGuid::NewGuid();

	// Start from empty pieces and a root-only skeleton, the source assets are merged in below
	Pieces.Reset();
	Materials.Reset();
	SetReferenceSkeleton(nullptr);
	TUniquePtr<FSkeletalMeshRenderData> TempSkeletalMeshRenderData = MakeUnique<FSkeletalMeshRenderData>();
	TempSkeletalMeshRenderData->bSupportRayTracing = false;  // Each merged source enables it if it supports it
	CrossPieceCollections.Reset();

	// Per-source LOD counts for the warning below; the merge itself keeps the max across sources, so flesh (always 1 LOD) renders and simulates at LOD 0 only
	TArray<int32> NumSourceLODs;
	NumSourceLODs.SetNumZeroed(InAssets.Num());
	int32 MaxNumLODs = 0;
	for (int32 AssetIndex = 0; AssetIndex < InAssets.Num(); ++AssetIndex)
	{
		const UObject* const InAsset = InAssets[AssetIndex];
		if (const UChaosDeformableAssetBase* InDeformableAssetBase = Cast<UChaosDeformableAssetBase>(InAsset))  // Cloth, outfit and deformable assets
		{
			NumSourceLODs[AssetIndex] = InDeformableAssetBase->GetResourceForRendering() ? InDeformableAssetBase->GetResourceForRendering()->LODRenderData.Num() : 0;
		}
		else if (Cast<UFleshAsset>(InAsset))
		{
			NumSourceLODs[AssetIndex] = 1;
		}
		MaxNumLODs = FMath::Max(MaxNumLODs, NumSourceLODs[AssetIndex]);
	}
	MaxNumLODs = FMath::Max(MaxNumLODs, 1);

	for (int32 AssetIndex = 0; AssetIndex < InAssets.Num(); ++AssetIndex)
	{
		UObject* const InAsset = InAssets[AssetIndex];
		const int32 NumPiecesBefore = Pieces.Num();
		if (UChaosClothAssetBase* InClothAssetBase = Cast<UChaosClothAssetBase>(InAsset))
		{
			TArray<FChaosDeformablePiece> SourcePieces;
			for (int32 ModelIdx = 0; ModelIdx < InClothAssetBase->GetNumSimulationModels(); ++ModelIdx)
			{
				SourcePieces.Emplace(*InClothAssetBase, ModelIdx);
			}
			MergeSourceAsset(InClothAssetBase->GetRefSkeleton(), InClothAssetBase->GetResourceForRendering(), InClothAssetBase->GetMaterials(),
				MoveTemp(SourcePieces), InClothAssetBase->GetCrossClothCollections(),
				*TempSkeletalMeshRenderData);
		}
		else if (UFleshAsset* InFleshAsset = Cast<UFleshAsset>(InAsset))
		{
			const UE::Chaos::Deformable::Private::FFleshPieceSkeleton FleshSkeleton = UE::Chaos::Deformable::Private::MakeFleshPieceSkeleton(*InFleshAsset);
			FSkeletalMeshRenderData FleshRenderData;
#if WITH_EDITOR
			InFleshAsset->BuildResourceForRendering(FleshRenderData);
#endif
			UE::Chaos::Deformable::Private::RemapFleshRenderBones(FleshSkeleton.TransformToBoneIndex, FleshRenderData);
			TArray<FChaosDeformablePiece> SourcePieces;
			SourcePieces.Emplace(*InFleshAsset, 0);
			MergeSourceAsset(FleshSkeleton.ReferenceSkeleton, &FleshRenderData, InFleshAsset->GetMaterials(),
				MoveTemp(SourcePieces), {}, *TempSkeletalMeshRenderData);
		}
		else if (UDeformableAsset* InDeformableAsset = Cast<UDeformableAsset>(InAsset))
		{
			TArray<FChaosDeformablePiece> SourcePieces(InDeformableAsset->GetPieces());
			MergeSourceAsset(InDeformableAsset->GetRefSkeleton(), InDeformableAsset->GetResourceForRendering(), InDeformableAsset->GetMaterials(),
				MoveTemp(SourcePieces), InDeformableAsset->GetCrossPieceCollections(), *TempSkeletalMeshRenderData);
		}

		const int32 NumLODs = NumSourceLODs[AssetIndex];
		if (NumLODs > 0 && NumLODs < MaxNumLODs && !Cast<UFleshAsset>(InAsset))  // Sources without render data merge nothing; flesh has no LODs to author
		{
			for (int32 PieceIndex = NumPiecesBefore; PieceIndex < Pieces.Num(); ++PieceIndex)
			{
				UE_LOGF(LogChaosDeformableAsset, Warning, "[%ls] Piece [%ls] has %d LOD(s); it will not render or simulate at LOD %d to %d.",
					*GetName(), *Pieces[PieceIndex].Name.ToString(), NumLODs, NumLODs, MaxNumLODs - 1);
			}
		}
	}

	CalculateInvRefMatrices();

	// Create the render data
	if (!TempSkeletalMeshRenderData->LODRenderData.Num())
	{
		TempSkeletalMeshRenderData->LODRenderData.Add(new FSkeletalMeshLODRenderData());  // Always needs at least one LOD when rendering
		TempSkeletalMeshRenderData->LODRenderData[0].StaticVertexBuffers.PositionVertexBuffer.Init(0);  //  Required for serialization
		TempSkeletalMeshRenderData->LODRenderData[0].StaticVertexBuffers.StaticMeshVertexBuffer.Init(0, 0);  //  Required for serialization
	}

	ReleaseResourcesFence.Wait();  // Make sure the release resources fence has completed before deleting/replacing the render data
	SetResourceForRendering(MoveTemp(TempSkeletalMeshRenderData));
	CalculateBounds();
	const int32 NumLODs = GetResourceForRendering()->LODRenderData.Num();  // The render data will always look for at least one default LOD 0
	LODInfo.Reset(NumLODs);
	LODInfo.SetNum(NumLODs);
	SetDefaultScreenSizes(0);  // Matching UChaosClothAsset::Build (authoring them is a shared follow-up)

	// Resolved after LODInfo is sized from the merged render data, since consumers size against LODInfo
	ResolveSolverPropertyCollections(NumLODs);

#if WITH_EDITOR
	// Persist the merged render data to the DDC for editor reloads to fetch via CacheDerivedData (avoids re-running the dataflow).
	StoreDerivedData();
#endif

	if (FApp::CanEverRender())
	{
		InitResources();
	}

	// Update any components using this asset
	constexpr bool bReregisterComponents = false;  // Do not reregister twice, this is already done at the function scope
	OnAssetChanged(bReregisterComponents);
}

bool UDeformableAsset::HasValidSimulationModels() const
{
	for (const FChaosDeformablePiece& Piece : GetPieces())
	{
		if (Piece.SimulationModel->GetNumLods())
		{
			return true;
		}
	}
	return false;
}

TSharedPtr<const FChaosDeformableSimulationModelBase> UDeformableAsset::GetSimulationModel(int32 ModelIndex) const
{
	return GetPieces()[ModelIndex].SimulationModel;
}

int32 UDeformableAsset::GetNumSimulationModels() const
{
	return GetPieces().Num();
}

FName UDeformableAsset::GetSimulationModelName(int32 ModelIndex) const
{
	return GetPieces()[ModelIndex].Name;
}

const TArray<TSharedRef<const FManagedArrayCollection>>& UDeformableAsset::GetCollections(int32 ModelIndex) const
{
	return GetPieces()[ModelIndex].Collections;
}

const UPhysicsAsset* UDeformableAsset::GetPhysicsAssetForModel(int32 ModelIndex) const
{
	return GetPieces()[ModelIndex].PhysicsAsset;
}

FGuid UDeformableAsset::GetAssetGuid(int32 ModelIndex) const
{
	return GetPieces()[ModelIndex].AssetGuid;
}

EChaosDeformablePieceAssetType UDeformableAsset::GetAssetType(int32 ModelIndex) const
{
	return GetPieces()[ModelIndex].Type;
}

const TArray<FChaosDeformablePiece>& UDeformableAsset::GetPieces() const
{
	WaitUntilAsyncPropertyReleased(EDeformableAssetAsyncProperties::DeformableCollection, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
	return Pieces;
}

const TArray<TSharedRef<const FManagedArrayCollection>>& UDeformableAsset::GetDeformableCollections() const
{
	WaitUntilAsyncPropertyReleased(EDeformableAssetAsyncProperties::DeformableCollection, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
	return DeformableCollections;
}

TSharedPtr<const FManagedArrayCollection> UDeformableAsset::GetLODInvariantCollection() const
{
	const TArray<TSharedRef<const FManagedArrayCollection>>& Collections = GetDeformableCollections();
	return Collections.IsValidIndex(0) ? Collections[0].ToSharedPtr() : TSharedPtr<const FManagedArrayCollection>();
}

bool UDeformableAsset::HasAnySimulationMeshData(int32 LodIndex) const
{
	for (int32 ModelIndex = 0; ModelIndex < GetNumSimulationModels(); ++ModelIndex)
	{
		if (GetAssetType(ModelIndex) == EChaosDeformablePieceAssetType::Flesh)
		{
			// Flesh pieces carry their simulation geometry in the tetrahedral collections
			if (GetCollections(ModelIndex).IsValidIndex(LodIndex))
			{
				return true;
			}
		}
		else if (const TSharedPtr<const FChaosDeformableSimulationModelBase> Model = GetSimulationModel(ModelIndex))
		{
			if (Model->GetNumVertices(LodIndex) > 0)
			{
				return true;
			}
		}
	}
	return false;
}

void UDeformableAsset::SetDeformableCollections(TArray<FManagedArrayCollection>&& InCollections)
{
	WaitUntilAsyncPropertyReleased(EDeformableAssetAsyncProperties::DeformableCollection, ESkinnedAssetAsyncPropertyLockType::WriteOnly);
	DeformableCollections.Reset(InCollections.Num());
	for (FManagedArrayCollection& Collection : InCollections)
	{
		DeformableCollections.Add(MakeShared<FManagedArrayCollection>(MoveTemp(Collection)));
	}
	// The resolved per-LOD solver collections derive from the per-LOD collections; lazily re-resolved on next access
	SolverPropertyCollections.Reset();
}

bool UDeformableAsset::UpdateCollectionProperties(TArray<FManagedArrayCollection>&& InDeformableCollections, const TArray<TArray<TSharedRef<const FManagedArrayCollection>>>& InPieceCollections)
{
	WaitUntilAsyncPropertyReleased(EDeformableAssetAsyncProperties::DeformableCollection, ESkinnedAssetAsyncPropertyLockType::WriteOnly);

	// Validate the full layout before consuming any input so a false return leaves the asset untouched
	if (InDeformableCollections.Num() != DeformableCollections.Num() || InPieceCollections.Num() != Pieces.Num())
	{
		return false;
	}
	for (int32 ModelIndex = 0; ModelIndex < Pieces.Num(); ++ModelIndex)
	{
		if (InPieceCollections[ModelIndex].Num() != Pieces[ModelIndex].Collections.Num())
		{
			return false;
		}
	}

	SetDeformableCollections(MoveTemp(InDeformableCollections));

	for (int32 ModelIndex = 0; ModelIndex < Pieces.Num(); ++ModelIndex)
	{
		for (int32 LODIndex = 0; LODIndex < Pieces[ModelIndex].Collections.Num(); ++LODIndex)
		{
			// Copy-and-replace so a collection shared with a running simulation isn't mutated in place
			TSharedRef<FManagedArrayCollection> Collection = MakeShared<FManagedArrayCollection>(*Pieces[ModelIndex].Collections[LODIndex]);
			::Chaos::Softs::FCollectionPropertyFacade Properties(Collection);
			Properties.UpdateProperties(InPieceCollections[ModelIndex][LODIndex].ToSharedPtr());
			Pieces[ModelIndex].Collections[LODIndex] = MoveTemp(Collection);
		}
	}

	// Re-resolve so the per-LOD solver collections pick up the new values before components are notified
	ResolveSolverPropertyCollections(FMath::Max(LODInfo.Num(), 1));

	OnPropertyChanged(/*bReregisterComponents =*/ false);
	return true;
}

const TArray<TSharedRef<const FManagedArrayCollection>>& UDeformableAsset::GetSolverPropertyCollections() const
{
	WaitUntilAsyncPropertyReleased(EDeformableAssetAsyncProperties::DeformableCollection, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
	if (SolverPropertyCollections.IsEmpty())
	{
		// Lazy first resolve covers load and duplication (resolution is deterministic, so it isn't serialized)
		const_cast<UDeformableAsset*>(this)->ResolveSolverPropertyCollections(FMath::Max(LODInfo.Num(), 1));
	}
	return SolverPropertyCollections;
}

void UDeformableAsset::ResolveSolverPropertyCollections(int32 NumLODs)
{
	using namespace ::Chaos::Softs;
	using namespace UE::Chaos::Deformable;

	NumLODs = FMath::Max(NumLODs, 1);
	SolverPropertyCollections.Reset(NumLODs);

	const TSharedPtr<const FManagedArrayCollection> LODInvariantCollection = GetLODInvariantCollection();
	const TConstArrayView<FName> PerLODNames = SolverLODProperties::GetPerLODPropertyNames();

	auto CopyProperty = [](const FCollectionPropertyConstFacade& Source, int32 SourceIndex, FCollectionPropertyMutableFacade& Target, FName TargetKey)
	{
		const int32 TargetIndex = Target.AddProperty(TargetKey, Source.GetFlags(SourceIndex));
		Target.SetLowValue(TargetIndex, Source.GetLowValue<FVector3f>(SourceIndex));
		Target.SetHighValue(TargetIndex, Source.GetHighValue<FVector3f>(SourceIndex));
		Target.SetStringValue(TargetIndex, Source.GetStringValue(SourceIndex));
	};

	TSharedPtr<const FManagedArrayCollection> PreviousLODCollection;
	for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
	{
		TSharedRef<FManagedArrayCollection> LODCollection = MakeShared<FManagedArrayCollection>();
		FCollectionPropertyMutableFacade Properties(LODCollection);
		Properties.DefineSchema();

		// The LOD-invariant keys live in the LOD 0 collection only (stored and resolved); readers use GetLODInvariantProperties()
		if (LODIndex == 0 && LODInvariantCollection)
		{
			const FCollectionPropertyConstFacade LODInvariantProperties(LODInvariantCollection);
			if (LODInvariantProperties.IsValid())
			{
				for (int32 KeyIndex = 0; KeyIndex < LODInvariantProperties.Num(); ++KeyIndex)
				{
					const FName KeyName = LODInvariantProperties.GetKeyName(KeyIndex);
					if (!PerLODNames.Contains(KeyName))
					{
						CopyProperty(LODInvariantProperties, KeyIndex, Properties, KeyName);
					}
				}
			}
		}

		// Winning per-LOD block: this LOD's authored entry > cloth import (first piece) > previous LOD
		bool bBlockFound = false;
		if (DeformableCollections.IsValidIndex(LODIndex))
		{
			const FCollectionPropertyConstFacade LODProperties(DeformableCollections[LODIndex].ToSharedPtr());
			if (LODProperties.IsValid())
			{
				for (const FName& BaseName : PerLODNames)
				{
					const int32 KeyIndex = LODProperties.GetKeyNameIndex(BaseName);
					if (KeyIndex != INDEX_NONE)
					{
						CopyProperty(LODProperties, KeyIndex, Properties, BaseName);
						bBlockFound = true;
					}
				}
			}
		}
		if (!bBlockFound)
		{
			for (const FChaosDeformablePiece& Piece : Pieces)
			{
				// First *cloth* piece only: nested deformable pieces carry copied cloth keys and would otherwise win on ordering
				if (Piece.Type != EChaosDeformablePieceAssetType::Cloth || !Piece.Collections.IsValidIndex(LODIndex))
				{
					continue;
				}
				const FCollectionPropertyConstFacade PieceProperties(Piece.Collections[LODIndex].ToSharedPtr());
				if (!PieceProperties.IsValid())
				{
					continue;
				}
				for (const FName& BaseName : PerLODNames)
				{
					const int32 KeyIndex = PieceProperties.GetKeyNameIndex(BaseName);
					if (KeyIndex != INDEX_NONE)
					{
						CopyProperty(PieceProperties, KeyIndex, Properties, BaseName);
						bBlockFound = true;
					}
				}
				if (bBlockFound)
				{
					break;  // Strict per-LOD block: the first piece with solver settings wins this whole LOD
				}
			}
		}
		if (!bBlockFound && PreviousLODCollection)
		{
			const FCollectionPropertyConstFacade PreviousProperties(PreviousLODCollection);
			for (const FName& BaseName : PerLODNames)
			{
				const int32 KeyIndex = PreviousProperties.GetKeyNameIndex(BaseName);
				if (KeyIndex != INDEX_NONE)
				{
					CopyProperty(PreviousProperties, KeyIndex, Properties, BaseName);
				}
			}
		}

		PreviousLODCollection = LODCollection;
		SolverPropertyCollections.Add(LODCollection);
	}

	// Surface authored entries that can never activate (targeting LODs beyond this asset)
	if (DeformableCollections.Num() > NumLODs)
	{
		UE_LOGF(LogChaosDeformableAsset, Display,
			"[%ls] ignored authored solver settings/constraints for LODs %d..%d (this asset has %d LOD(s)).",
			*GetName(), NumLODs, DeformableCollections.Num() - 1, NumLODs);
	}
}

bool UDeformableAsset::IsValidLODIndex(int32 Index) const
{
	// LODInfo can be sized independently of the render data, so require a valid render LOD too.
	if (!LODInfo.IsValidIndex(Index))
	{
		return false;
	}
	const FSkeletalMeshRenderData* const RenderData = GetResourceForRendering();
	return RenderData && RenderData->LODRenderData.IsValidIndex(Index);
}

int32 UDeformableAsset::GetMinLodQualityLevel() const
{
	return UE::Chaos::Deformable::Private::MinLodQualityLevel;
}

bool UDeformableAsset::IsMinLodQualityLevelEnable() const
{
	// TODO: enable once a UEngine::UseDeformableAssetMinLODPerQualityLevels flag exists; off by default for now.
	return false;
}


FChaosDeformablePiece::FChaosDeformablePiece()
	: SimulationModel(MakeShared<FChaosDeformableSimulationModelBase>())
{
}

FChaosDeformablePiece::~FChaosDeformablePiece() = default;

FChaosDeformablePiece::FChaosDeformablePiece(
	FName InName,
	FGuid InAssetGuid,
	const UPhysicsAsset* InPhysicsAsset,
	const FChaosDeformableSimulationModelBase& InSimulationModel,
	const TArray<TSharedRef<const FManagedArrayCollection>>& InCollections,
	EChaosDeformablePieceAssetType InType)
	: FChaosDeformablePieceBase(InName, InAssetGuid, InPhysicsAsset, InCollections)
	, SimulationModel(MakeShared<FChaosDeformableSimulationModelBase>(InSimulationModel))
	, Type(InType)
{
}

FChaosDeformablePiece::FChaosDeformablePiece(const UChaosClothAssetBase& ClothAssetBase, int32 ModelIndex)
	: FChaosDeformablePiece(
		ClothAssetBase.GetSimulationModelName(ModelIndex),
		ClothAssetBase.GetAssetGuid(ModelIndex),
		ClothAssetBase.GetPhysicsAssetForModel(ModelIndex),
		*ClothAssetBase.GetSimulationModel(ModelIndex),
		ClothAssetBase.GetCollections(ModelIndex),
		EChaosDeformablePieceAssetType::Cloth)
{
}

FChaosDeformablePiece::FChaosDeformablePiece(const UFleshAsset& FleshAsset, int32 ModelIndex)
	: FChaosDeformablePiece(
		FleshAsset.GetFName(),
		FleshAsset.GetAssetGuid(),
		/*PhysicsAsset = */ nullptr,
		UE::Chaos::Deformable::Private::MakeFleshSimulationModel(FleshAsset.GetFleshCollection().IsValid() ? 1 : 0, UE::Chaos::Deformable::Private::MakeFleshPieceSkeleton(FleshAsset)),
		UE::Chaos::Deformable::Private::GetFleshCollections(FleshAsset),
		EChaosDeformablePieceAssetType::Flesh)
{
}

FChaosDeformablePiece::FChaosDeformablePiece(const FChaosDeformablePiece& Other)
	: FChaosDeformablePieceBase(Other)
	, SimulationModel(MakeShared<FChaosDeformableSimulationModelBase>(*Other.SimulationModel))
	, Type(Other.Type)
{
}

FChaosDeformablePiece::FChaosDeformablePiece(FChaosDeformablePiece&& Other)
	: FChaosDeformablePieceBase(MoveTemp(Other))
	, SimulationModel(MoveTemp(Other.SimulationModel))
	, Type(Other.Type)
{
}

FChaosDeformablePiece& FChaosDeformablePiece::operator=(const FChaosDeformablePiece& Other)
{
	if (&Other != this)
	{
		FChaosDeformablePieceBase::operator=(Other);
		*SimulationModel = *Other.SimulationModel;
		Type = Other.Type;
	}
	return *this;
}

FChaosDeformablePiece& FChaosDeformablePiece::operator=(FChaosDeformablePiece&& Other)
{
	if (&Other != this)
	{
		FChaosDeformablePieceBase::operator=(MoveTemp(Other));
		SimulationModel = MoveTemp(Other.SimulationModel);
		Type = Other.Type;
	}
	return *this;
}

// TODO(deformable-skinweights): legacy load-time skin-weight validation/fixup is dropped pending per-piece equivalent.
bool FChaosDeformablePiece::Serialize(FArchive& Ar)
{
	// Serialize what can be done with tagged properties
	{
		UScriptStruct* const Struct = FChaosDeformablePiece::StaticStruct();
		Struct->SerializeTaggedProperties(Ar, (uint8*)this, Struct, nullptr);
	}
	// Custom serialize the model since TSharedRef can't be declared as UPROPERTY
	{
		UScriptStruct* const Struct = FChaosDeformableSimulationModelBase::StaticStruct();
		Struct->SerializeTaggedProperties(Ar, (uint8*)&SimulationModel.Get(), Struct, nullptr);
	}
	// Custom serialize the collections since TArray<TSharedRef> can't be declared as UPROPERTY
	// Cloth pieces cook like the outfit pieces, flesh pieces keep their whole collections since their simulation data only lives there
	const bool bTrimOnCook = Type == EChaosDeformablePieceAssetType::Cloth;
	UE::Chaos::OutfitAsset::SerializePieceCollections(Ar, Collections, Name.ToString(), bTrimOnCook);
	return true;
}

void FChaosDeformablePiece::RemapBoneIndices(const TArray<int32>& BoneMap)
{
	SimulationModel->RemapBoneIndices(BoneMap);
}
#undef LOCTEXT_NAMESPACE
