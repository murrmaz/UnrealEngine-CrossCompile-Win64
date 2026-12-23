// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "PVMeshImportSettings.h"

#include "PVCommon.h"
#include "Implementations/PVMeshImport.h"
#include "DataTypes/PVGrowthData.h"
#include "DataTypes/PVImportedMeshData.h"
#include "ProceduralVegetationModule.h"

#include "PCGContext.h"
#include "PCGPin.h"
#include "Graph/IPCGGraphCache.h"
#include "Engine/StaticMesh.h"
#include "StaticMeshBuild/StaticMeshBuildEvents.h"
#include "StaticMeshResources.h"

#if WITH_EDITOR
#include "StaticMeshEditorData.h"
#endif

#define LOCTEXT_NAMESPACE "PVMeshImportSettings"

namespace PVMeshImportSettings::Private
{
	// Crc over exactly the inputs the extracted skeleton depends on, used to memoise it in the graph cache.
	//
	// SelectedLODs is DELIBERATELY omitted. The node's own cache entry is keyed on GetDependenciesCrc, which folds
	// in a whole-object Crc of the settings - so toggling a LOD invalidates it and re-executes the node, which is
	// correct (the output pin set changes). But the skeleton is LOD-independent, and re-tracing it is by far the
	// most expensive thing this node does, so it gets a second cache entry under a key that ignores the selection.
	FPCGCrc ComputeSkeletonCrc(const UPVMeshImportSettings* InSettings)
	{
		const FPVImportStaticMeshParams& Params = InSettings->Params;
		const FPVImportStaticMeshDebugParams& DebugParams = InSettings->DebugParams;

		const FString MeshPath = Params.StaticMeshAsset ? Params.StaticMeshAsset->GetPathName() : FString();
		FPCGCrc Crc(GetTypeHash(MeshPath));

		// Key on mesh CONTENT, not just asset identity. Unlike the node's own entry, this one survives SelectedLODs
		// edits, so without a content key a reimport of the same asset followed by a LOD toggle would keep serving
		// the stale skeleton.
#if WITH_EDITOR
		if (Params.StaticMeshAsset && Params.StaticMeshAsset->GetRenderData())
		{
			Crc.Combine(GetTypeHash(Params.StaticMeshAsset->GetPartial<FStaticMeshBuildEvents>().GetRenderDataDerivedDataKey()));
		}
#endif

		// Order-sensitive on purpose: a merely reordered filter re-traces rather than risking a stale hit.
		for (const FName MaterialName : Params.MaterialsToKeep)
		{
			Crc.Combine(GetTypeHash(MaterialName));
		}

		// The debug state changes which intermediate passes are captured, so it is part of the skeleton's identity.
		Crc.Combine(static_cast<uint32>(DebugParams.DebugState));
		Crc.Combine(DebugParams.bShowFoundTips ? 1u : 0u);
		Crc.Combine(DebugParams.bShowFoundBranchCurves ? 1u : 0u);

		return Crc;
	}

	// The import asks StaticMeshToDynamicMesh for SourceModel LODs, but SourceModels are editor-only data and the
	// conversion silently falls back to RenderData LODs in a cooked build. Count whichever family will actually be
	// indexed, so a LOD offered on a pin is one the import can really produce.
	int32 GetNumImportableLODs(const UStaticMesh* InStaticMesh)
	{
#if WITH_EDITOR
		return InStaticMesh->GetPartial<FStaticMeshEditorData>().GetNumSourceModels();
#else
		return InStaticMesh->GetNumLODs();
#endif
	}
}

#if WITH_EDITOR
FLinearColor UPVMeshImportSettings::GetNodeTitleColor() const
{
	return PV::NodeColors::InputOutput;
}

FText UPVMeshImportSettings::GetCategoryOverride() const
{
	return PV::Categories::InputOutput;
}

FText UPVMeshImportSettings::GetDefaultNodeTitle() const
{
	return LOCTEXT("NodeTitle", "Mesh Import");
}

FText UPVMeshImportSettings::GetNodeTooltipText() const
{
	return LOCTEXT("NodeTooltip",
		"Import a static mesh, extract a plant skeleton, and RETAIN the original geometry."
		"\n\n"
		"Unlike Extract from Mesh (which keeps only the skeleton), this node also binds each vertex to the "
		"skeleton and keeps the original mesh geometry. Each LOD selected in Selected LODs gets its own "
		"output pin carrying an Imported Mesh (that LOD's geometry + skin binding bound to its own copy of "
		"the extracted skeleton). Feed a pin through the usual skeleton-editing nodes and into the Mesh "
		"Builder: skeleton edits (motion, radius, growth) then deform the original mesh while preserving its "
		"topology. To use the imported mesh directly (e.g. with the Foliage Distributor) without the Mesh "
		"Builder, convert it first with Convert Import Mesh To PV Mesh Data."
	);
}
#endif

FName UPVMeshImportSettings::GetLODPinLabel(int32 InLODIndex)
{
	return FName(*FString::Printf(TEXT("LOD %d"), InLODIndex));
}

TArray<int32> UPVMeshImportSettings::GetSelectedLODIndices() const
{
	TArray<int32> SelectedLODIndices;

	// Without an assigned mesh the available-LOD count is unknown; show whatever bits are set so the node's
	// pins still reflect the authored selection before a mesh is picked. Once assigned, clamp to real LODs.
	const int32 NumAvailableLODs = Params.StaticMeshAsset
		? FMath::Min(PVMeshImportSettings::Private::GetNumImportableLODs(Params.StaticMeshAsset), NumPVMeshImportLODs)
		: NumPVMeshImportLODs;

	for (int32 LODIndex = 0; LODIndex < NumAvailableLODs; ++LODIndex)
	{
		if ((Params.SelectedLODs & (1 << LODIndex)) != 0)
		{
			SelectedLODIndices.Add(LODIndex);
		}
	}

	return SelectedLODIndices;
}

TArray<FPCGPinProperties> UPVMeshImportSettings::InputPinProperties() const
{
	return TArray<FPCGPinProperties>();
}

TArray<FPCGPinProperties> UPVMeshImportSettings::OutputPinProperties() const
{
	TArray<FPCGPinProperties> Properties;

	const FPCGDataTypeIdentifier PinType = GetOutputPinTypeIdentifier();
	for (const int32 LODIndex : GetSelectedLODIndices())
	{
		FPCGPinProperties& Pin = Properties.Emplace_GetRef(GetLODPinLabel(LODIndex), PinType);
		Pin.bAllowMultipleData = false;
#if WITH_EDITORONLY_DATA
		Pin.Tooltip = FText::Format(
			LOCTEXT("LODPinTooltip",
				"Imported Mesh for LOD {0}: that LOD's retained geometry + skin binding bound to its own copy "
				"of the extracted skeleton. Wire through the skeleton-editing nodes into the Mesh Builder, or "
				"into Convert Import Mesh To PV Mesh Data to use the geometry directly."),
			FText::AsNumber(LODIndex));
#endif
	}

	// Always expose at least one pin so the node has a wireable output even before a mesh / LOD is chosen.
	if (Properties.IsEmpty())
	{
		FPCGPinProperties& Pin = Properties.Emplace_GetRef(GetLODPinLabel(0), PinType);
		Pin.bAllowMultipleData = false;
	}

	return Properties;
}

FPCGDataTypeIdentifier UPVMeshImportSettings::GetOutputPinTypeIdentifier() const
{
	return FPCGDataTypeIdentifier{ FPVDataTypeInfoImportedMesh::AsId() };
}

FPCGElementPtr UPVMeshImportSettings::CreateElement() const
{
	return MakeShared<FPVMeshImportElement>();
}

bool FPVMeshImportElement::ExecuteInternal(FPCGContext* InContext) const
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FPVMeshImportElement::ExecuteInternal);

	check(InContext);

	const UPVMeshImportSettings* Settings = InContext->GetInputSettings<UPVMeshImportSettings>();
	check(Settings);

	if (!Settings->Params.StaticMeshAsset)
	{
		PCGLog::LogWarningOnGraph(LOCTEXT("MissingStaticMeshAsset", "Static Mesh asset not set"), InContext);
		return true;
	}

	if (Settings->Params.StaticMeshAsset->IsCompiling())
	{
		PCGLog::LogWarningOnGraph(LOCTEXT("StaticMeshAssetNotReady", "Static Mesh asset not ready"), InContext);
		return false;
	}

	if (Settings->Params.MaterialsToKeep.Num() == 0)
	{
		PCGLog::LogWarningOnGraph(LOCTEXT("NoMaterialsSelected", "No materials to keep set. Output will be empty"), InContext);
		return true;
	}

	const TArray<int32> SelectedLODIndices = Settings->GetSelectedLODIndices();
	if (SelectedLODIndices.IsEmpty())
	{
		PCGLog::LogWarningOnGraph(LOCTEXT("NoLODsSelected", "No LODs selected to import. Output will be empty"), InContext);
		return true;
	}

	// The skeleton is shared by every selected LOD, so trace it ONCE up front instead of once per LOD - it is the
	// dominant cost of this node, and the per-LOD results were byte-identical. It is additionally memoised in the
	// graph cache under a Crc that ignores SelectedLODs, so adding or removing a LOD pin re-binds geometry without
	// re-tracing. A cache miss (first run, eviction, or a dirtied cache) just falls back to tracing.
	FManagedArrayCollection SharedSkeleton;
	{
		const FPCGCrc SkeletonCrc = PVMeshImportSettings::Private::ComputeSkeletonCrc(Settings);
		const bool bUseCache = InContext->IsCacheEnabled() && SkeletonCrc.IsValid();

		bool bSkeletonReady = false;
		if (bUseCache)
		{
			const FPCGGetFromCacheParams CacheParams
			{
				.Node = InContext->Node,
				.Element = this,
				.ExecutionSource = InContext->ExecutionSource.Get(),
				.Crc = SkeletonCrc
			};

			FPCGDataCollection CachedSkeleton;
			if (InContext->GetFromCache(CacheParams, CachedSkeleton) && !CachedSkeleton.TaggedData.IsEmpty())
			{
				if (const UPVGrowthData* CachedGrowth = Cast<UPVGrowthData>(CachedSkeleton.TaggedData[0].Data))
				{
					SharedSkeleton = CachedGrowth->GetCollection();
					bSkeletonReady = true;
				}
			}
		}

		if (!bSkeletonReady)
		{
			const PV::MeshImport::EImportResult SkeletonResult =
				PV::MeshImport::ExtractSkeleton(Settings->Params, Settings->DebugParams, SharedSkeleton);

			if (SkeletonResult != PV::MeshImport::EImportResult::Success)
			{
				// One source mesh feeds every LOD, so a skeleton failure is all-or-nothing: retry the node once the
				// mesh is ready, otherwise there is nothing any LOD could bind to.
				if (SkeletonResult == PV::MeshImport::EImportResult::MeshNotReady)
				{
					return false;
				}
				PCGLog::LogWarningOnGraph(LOCTEXT("SkeletonExtractionFailed", "Failed to extract a skeleton from the Static Mesh. Output will be empty"), InContext);
				return true;
			}

			if (bUseCache)
			{
				UPVGrowthData* SkeletonData = FPCGContext::NewObject_AnyThread<UPVGrowthData>(InContext);
				SkeletonData->Initialize(FManagedArrayCollection(SharedSkeleton));

				FPCGDataCollection SkeletonCollection;
				SkeletonCollection.TaggedData.Emplace_GetRef().Data = SkeletonData;

				const FPCGStoreInCacheParams StoreParams{ .Element = this, .Crc = SkeletonCrc };
				InContext->StoreInCache(StoreParams, SkeletonCollection);
			}
		}
	}

	// Every LOD gets its OWN skeleton copy (no cross-object skeleton sharing) plus that LOD's retained
	// geometry, emitted as a distinct UPVImportedMeshData on its own pin.
	bool bAnyLODImported = false;
	bool bMeshStillCompiling = false;
	for (const int32 LODIndex : SelectedLODIndices)
	{
		// Copied, not moved: downstream skeleton-editing nodes mutate each LOD's skeleton independently, and the
		// shared one still has to serve the remaining LODs.
		FManagedArrayCollection GrowthCollection = SharedSkeleton;
		FManagedArrayCollection ImportedMeshCollection;
		const PV::MeshImport::EImportResult ImportResult = PV::MeshImport::ImportMeshAndBind(
			Settings->Params, GrowthCollection, LODIndex, ImportedMeshCollection);

		if (ImportResult != PV::MeshImport::EImportResult::Success)
		{
			// The LODs share one source mesh, so "still compiling" is all-or-nothing: remember it and, if
			// nothing imported, retry the whole node once the mesh is ready. Other failures skip that LOD.
			bMeshStillCompiling |= (ImportResult == PV::MeshImport::EImportResult::MeshNotReady);
			continue;
		}

		UPVImportedMeshData* OutImportedMesh = FPCGContext::NewObject_AnyThread<UPVImportedMeshData>(InContext);
		// Skeleton in the primary collection; retained geometry + skin binding kept as the separate mesh entry.
		OutImportedMesh->Initialize(MoveTemp(GrowthCollection));
#if WITH_EDITOR
		// The generic viewport-setup code only reads GetCollection() / GetVisualizationCollections(), not GetMesh(),
		// so the retained LOD geometry has to be surfaced here or the "Mesh" render type has nothing to draw.
		OutImportedMesh->AddVisualizationCollection(ImportedMeshCollection);
#endif
		OutImportedMesh->SetMesh(MoveTemp(ImportedMeshCollection));

		FPCGTaggedData& Output = InContext->OutputData.TaggedData.Emplace_GetRef();
		Output.Data = OutImportedMesh;
		Output.Pin = UPVMeshImportSettings::GetLODPinLabel(LODIndex);

		bAnyLODImported = true;
	}

	if (bMeshStillCompiling && !bAnyLODImported)
	{
		return false;
	}

	return true;
}

#undef LOCTEXT_NAMESPACE
