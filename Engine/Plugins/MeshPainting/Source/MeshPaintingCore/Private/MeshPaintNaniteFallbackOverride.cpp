// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MeshPaintNaniteFallbackOverride.h"

#include "Containers/Set.h"
#include "DistanceFieldAtlas.h"
#include "Engine/Engine.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshSourceData.h"
#include "MeshCardBuild.h"
#include "Misc/ScopedSlowTask.h"
#include "PhysicsEngine/BodySetup.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "StaticMeshCompiler.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshEngineData.h"
#include "StaticMeshResources.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

#define LOCTEXT_NAMESPACE "MeshPaintNaniteFallbackOverride"

FMeshPaintNaniteFallbackOverride* FMeshPaintNaniteFallbackOverride::ActiveInstance = nullptr;

FMeshPaintNaniteFallbackOverride::FMeshPaintNaniteFallbackOverride()
{
	ensure(ActiveInstance == nullptr);
	ActiveInstance = this;
}

FMeshPaintNaniteFallbackOverride::~FMeshPaintNaniteFallbackOverride()
{
	for (TPair<TWeakObjectPtr<UStaticMesh>, FGeometryMesh>& Pair : GeometryMeshes)
	{
		ReleaseGeometryMesh(Pair.Key.Get(), Pair.Value);
	}

	if (ActiveInstance == this)
	{
		ActiveInstance = nullptr;
	}
}

void FMeshPaintNaniteFallbackOverride::SetOverriddenMeshes(TArray<UStaticMesh*> const& InStaticMeshes)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FMeshPaintNaniteFallbackOverride::SetOverriddenMeshes);

	for (TMap<TWeakObjectPtr<UStaticMesh>, FGeometryMesh>::TIterator It = GeometryMeshes.CreateIterator(); It; ++It)
	{
		UStaticMesh* SourceStaticMesh = It.Key().Get();
		if (!SourceStaticMesh || It.Value().bIsStale || !InStaticMeshes.Contains(SourceStaticMesh))
		{
			ReleaseGeometryMesh(SourceStaticMesh, It.Value());
			It.RemoveCurrent();
		}
	}
	bHasStaleGeometryMeshes = false;

	TArray<UStaticMesh*> SourceStaticMeshes;
	for (UStaticMesh* StaticMesh : InStaticMeshes)
	{
		if (!StaticMesh || GeometryMeshes.Contains(StaticMesh) || SourceStaticMeshes.Contains(StaticMesh))
		{
			continue;
		}

		// The duplicate must be taken from the settings and source data the current render data was built from.
		FStaticMeshCompilingManager::Get().FinishCompilation(MakeArrayView(&StaticMesh, 1));

		if (!CanOverrideMesh(StaticMesh))
		{
			continue;
		}

		SourceStaticMeshes.Add(StaticMesh);
	}

	if (SourceStaticMeshes.IsEmpty())
	{
		return;
	}

	TArray<UStaticMesh*> NewGeometryMeshes;
	{
		// Duplicating copies the source mesh data, so it is inside the dialog too.
		FScopedSlowTask SlowTask(2.0f, LOCTEXT("BuildingFullDetailMeshes", "Building full detail Nanite fallback meshes for painting..."));
		SlowTask.MakeDialogDelayed(0.5f);

		SlowTask.EnterProgressFrame(1.0f);
		for (UStaticMesh* SourceStaticMesh : SourceStaticMeshes)
		{
			NewGeometryMeshes.Add(CreateGeometryMesh(SourceStaticMesh));
		}

		SlowTask.EnterProgressFrame(1.0f);
		TRACE_CPUPROFILER_EVENT_SCOPE(FMeshPaintNaniteFallbackOverride::BuildGeometryMeshes);
		UStaticMesh::BatchBuild(NewGeometryMeshes, /*bInSilent*/ true);
		FStaticMeshCompilingManager::Get().FinishCompilation(NewGeometryMeshes);
	}

	// Distance fields and mesh cards cannot be disabled per mesh and are never used on the duplicates.
	TSet<UStaticMesh*> const NewGeometryMeshSet(NewGeometryMeshes);
	if (GDistanceFieldAsyncQueue)
	{
		GDistanceFieldAsyncQueue->CancelBuilds(NewGeometryMeshSet);
	}
	if (GCardRepresentationAsyncQueue)
	{
		GCardRepresentationAsyncQueue->CancelBuilds(NewGeometryMeshSet);
	}

	for (int32 Index = 0; Index < SourceStaticMeshes.Num(); ++Index)
	{
		UStaticMesh* SourceStaticMesh = SourceStaticMeshes[Index];
		FGeometryMesh& GeometryMesh = GeometryMeshes.Add(SourceStaticMesh);
		GeometryMesh.StaticMesh = NewGeometryMeshes[Index];
		GeometryMesh.SourcePostMeshBuildHandle = SourceStaticMesh->OnPostMeshBuild().AddRaw(this, &FMeshPaintNaniteFallbackOverride::OnSourceMeshBuilt);
	}
}

bool FMeshPaintNaniteFallbackOverride::Tick()
{
	// Deferred from OnSourceMeshBuilt, which runs inside the source mesh build where adapters are still bound to it.
	const bool bNeedsRefresh = bHasStaleGeometryMeshes;
	bHasStaleGeometryMeshes = false;
	return bNeedsRefresh;
}

UStaticMesh* FMeshPaintNaniteFallbackOverride::FindGeometryMesh(UStaticMesh* InStaticMesh)
{
	if (!ActiveInstance || !InStaticMesh)
	{
		return InStaticMesh;
	}

	FGeometryMesh const* GeometryMesh = ActiveInstance->GeometryMeshes.Find(InStaticMesh);
	if (!GeometryMesh || GeometryMesh->bIsStale || GeometryMesh->StaticMesh == nullptr || !GeometryMesh->StaticMesh->GetRenderData())
	{
		return InStaticMesh;
	}

	return GeometryMesh->StaticMesh;
}

void FMeshPaintNaniteFallbackOverride::AddReferencedObjects(FReferenceCollector& Collector)
{
	for (TPair<TWeakObjectPtr<UStaticMesh>, FGeometryMesh>& Pair : GeometryMeshes)
	{
		Collector.AddReferencedObject(Pair.Value.StaticMesh);
	}
}

FString FMeshPaintNaniteFallbackOverride::GetReferencerName() const
{
	return TEXT("FMeshPaintNaniteFallbackOverride");
}

bool FMeshPaintNaniteFallbackOverride::CanOverrideMesh(UStaticMesh const* InStaticMesh)
{
	// Assembly fallbacks are built from their parts, a zero error fallback of a large assembly can be enormous.
	if (!InStaticMesh->IsNaniteEnabled() || InStaticMesh->IsNaniteAssembly() || !InStaticMesh->GetRenderData())
	{
		return false;
	}

	// Nothing to gain when the fallback is already the full detail source mesh.
	FMeshNaniteSettings const& NaniteSettings = InStaticMesh->GetNaniteSettings();
	return !(NaniteSettings.FallbackTarget == ENaniteFallbackTarget::RelativeError
		&& NaniteSettings.FallbackPercentTriangles == 1.0f
		&& NaniteSettings.FallbackRelativeError == 0.0f
		&& NaniteSettings.KeepPercentTriangles == 1.0f
		&& NaniteSettings.TrimRelativeError == 0.0f);
}

UStaticMesh* FMeshPaintNaniteFallbackOverride::CreateGeometryMesh(UStaticMesh* InStaticMesh)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FMeshPaintNaniteFallbackOverride::CreateGeometryMesh);

	// GC must be able to free the duplicate and its subobjects, and nothing may record them in a transaction.
	FObjectDuplicationParameters Parameters = InitStaticDuplicateObjectParams(InStaticMesh, GetTransientPackage());
	Parameters.FlagMask &= ~(RF_Standalone | RF_Public | RF_Transactional);
	Parameters.ApplyFlags |= RF_Transient;

	// Share the source mesh data instead of copying it. Duplicating it loads, hashes and recompresses the whole payload,
	// and sharing the same objects also guarantees the duplicate's render data key matches across sessions.
	// The duplicate must never modify these objects: it is not post-loaded (post-load clears their cached mesh descriptions)
	// and nothing may call the source model setters on it (they rename the bulk data into the duplicate).
	TArray<UStaticMeshDescriptionBulkData*> SharedBulkData;
	for (FStaticMeshSourceModel const& SourceModel : InStaticMesh->GetPartial<FStaticMeshEditorData>().GetSourceModels())
	{
		SharedBulkData.Add(SourceModel.StaticMeshDescriptionBulkData);
	}
	SharedBulkData.Add(InStaticMesh->GetPartial<FStaticMeshEditorData>().GetHiResSourceModel().StaticMeshDescriptionBulkData);
	for (UStaticMeshDescriptionBulkData* BulkData : SharedBulkData)
	{
		if (BulkData)
		{
			Parameters.DuplicationSeed.Add(BulkData, BulkData);
		}
	}

	TMap<UObject*, UObject*> CreatedObjects;
	Parameters.bSkipPostLoad = true;
	Parameters.CreatedObjects = &CreatedObjects;

	UStaticMesh* GeometryMesh = CastChecked<UStaticMesh>(StaticDuplicateObjectEx(Parameters));

	// Nothing may post-load them later either. CreatedObjects excludes seeded objects, the outer check keeps the shared source objects untouched regardless.
	for (TPair<UObject*, UObject*> const& Pair : CreatedObjects)
	{
		if (Pair.Value == GeometryMesh || Pair.Value->IsIn(GeometryMesh))
		{
			Pair.Value->ClearFlags(RF_NeedPostLoad | RF_NeedPostLoadSubobjects);
		}
	}

	checkSlow(GeometryMesh->GetPartial<FStaticMeshEditorData>().GetHiResSourceModel().StaticMeshDescriptionBulkData == InStaticMesh->GetPartial<FStaticMeshEditorData>().GetHiResSourceModel().StaticMeshDescriptionBulkData);
	checkSlow(GeometryMesh->GetPartial<FStaticMeshEditorData>().GetNumSourceModels() == InStaticMesh->GetPartial<FStaticMeshEditorData>().GetNumSourceModels());
	checkSlow(GeometryMesh->GetPartial<FStaticMeshEditorData>().GetNumSourceModels() == 0 || GeometryMesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).StaticMeshDescriptionBulkData == InStaticMesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).StaticMeshDescriptionBulkData);

	// The build always creates collision. Skip cooking it, full detail complex collision is expensive and never used here.
	GeometryMesh->GetPartial<FStaticMeshEngineData>().MarkAsNotHavingNavigationData();
	GeometryMesh->GetPartial<FStaticMeshEngineData>().CreateBodySetup();
	GeometryMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->bNeverNeedsCookedCollisionData = true;

	// The Nanite builder only uses the source mesh as the fallback unsimplified when neither the fallback nor the Nanite mesh
	// itself is reduced, so trimming is disabled too. The duplicate's Nanite data is never rendered, only its LOD0 is read.
	// The render data key is content based, so duplicates of the same mesh share DDC entries across sessions.
	FMeshNaniteSettings& NaniteSettings = GeometryMesh->GetNaniteSettings();
	NaniteSettings.FallbackTarget = ENaniteFallbackTarget::RelativeError;
	NaniteSettings.FallbackPercentTriangles = 1.0f;
	NaniteSettings.FallbackRelativeError = 0.0f;
	NaniteSettings.KeepPercentTriangles = 1.0f;
	NaniteSettings.TrimRelativeError = 0.0f;

	return GeometryMesh;
}

void FMeshPaintNaniteFallbackOverride::ReleaseGeometryMesh(UStaticMesh* InSourceStaticMesh, FGeometryMesh& InGeometryMesh)
{
	if (InSourceStaticMesh)
	{
		InSourceStaticMesh->OnPostMeshBuild().Remove(InGeometryMesh.SourcePostMeshBuildHandle);
	}
	InGeometryMesh.StaticMesh = nullptr;
}

void FMeshPaintNaniteFallbackOverride::OnSourceMeshBuilt(UStaticMesh* InSourceStaticMesh)
{
	if (FGeometryMesh* GeometryMesh = GeometryMeshes.Find(InSourceStaticMesh))
	{
		GeometryMesh->bIsStale = true;
		bHasStaleGeometryMeshes = true;
	}
}

#undef LOCTEXT_NAMESPACE
