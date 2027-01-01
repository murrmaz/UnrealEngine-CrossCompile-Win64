// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "StaticMeshBuild/StaticMeshBuildEvents.h"

#include "AI/Navigation/NavCollisionBase.h"
#include "DistanceFieldAtlas.h"
#include "Engine/StaticMesh.h"
#include "EngineLogs.h"
#include "MeshCardBuild.h"
#include "MeshDescription.h"
#include "PhysicsEngine/BodySetup.h"
#include "SceneInterface.h"
#include "StaticMeshEngineData.h"
#include "StaticMeshResources.h"

#if WITH_EDITOR
#include "Async/Async.h"
#include "Components/ActorComponent.h"
#include "Components/ComponentInterfaces.h"
#include "Cooker/CookDependency.h"
#include "Editor/IEditorMeshBuilderProvider.h"
#include "Engine/StaticMeshEditorExtension.h"
#include "Engine/StaticMeshSourceData.h"
#include "Framework/Docking/TabManager.h"
#include "Framework/Notifications/NotificationManager.h"
#include "HAL/IConsoleManager.h"
#include "IMeshReductionManagerModule.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Logging/StructuredLog.h"
#include "MeshUtilities.h"
#include "MeshUtilitiesCommon.h"
#include "Misc/PackageAccessTracking.h"
#include "Misc/PackageAccessTrackingOps.h"
#include "Misc/ScopedSlowTask.h"
#include "ObjectCacheContext.h"
#include "RenderingThread.h"
#include "ScopedTransaction.h"
#include "Serialization/MemoryHasher.h"
#include "StaticMeshBuild/IStaticMeshBuildHost.h"
#include "StaticMeshBuild/StaticMeshDerivedDataKey.h"
#include "StaticMeshCompiler.h"
#include "StaticMeshDerivedData.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshEngineRenderData.h"
#include "StaticMeshLODGroup.h"
#include "Styling/AppStyle.h"
#include "UObject/SoftObjectPath.h"
#include "Widgets/Notifications/SNotificationList.h"
#endif // WITH_EDITOR

#include UE_INLINE_GENERATED_CPP_BY_NAME(StaticMeshBuildEvents)

#if WITH_EDITOR

// Uses the StaticMeshEditor namespace so the build messages keep their existing localization keys.
#define LOCTEXT_NAMESPACE "StaticMeshEditor"

namespace UE::StaticMesh::Private
{
	/**
	 * Check the render data for the provided mesh and return true if the mesh
	 * contains degenerate tangent bases.
	 */
	static bool HasBadNTB(UStaticMesh* Mesh, bool &bZeroNormals, bool &bZeroTangents, bool &bZeroBinormals)
	{
		bZeroTangents = false;
		bZeroNormals = false;
		bZeroBinormals = false;
		bool bBadTangents = false;
		if (Mesh && Mesh->GetRenderData())
		{
			int32 NumLODs = Mesh->GetNumLODs();
			for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
			{
				FStaticMeshLODResources& LOD = Mesh->GetRenderData()->LODResources[LODIndex];
				int32 NumVerts = LOD.VertexBuffers.PositionVertexBuffer.GetNumVertices();
				for (int32 VertIndex = 0; VertIndex < NumVerts; ++VertIndex)
				{
					const FVector3f TangentX = LOD.VertexBuffers.StaticMeshVertexBuffer.VertexTangentX(VertIndex);
					const FVector3f TangentY = LOD.VertexBuffers.StaticMeshVertexBuffer.VertexTangentY(VertIndex);
					const FVector3f TangentZ = LOD.VertexBuffers.StaticMeshVertexBuffer.VertexTangentZ(VertIndex);

					if (TangentX.IsNearlyZero(UE_KINDA_SMALL_NUMBER))
					{
						bZeroTangents = true;
					}
					if (TangentY.IsNearlyZero(UE_KINDA_SMALL_NUMBER))
					{
						bZeroBinormals = true;
					}
					if (TangentZ.IsNearlyZero(UE_KINDA_SMALL_NUMBER))
					{
						bZeroNormals = true;
					}
					if ((TangentX - TangentZ).IsNearlyZero(1.0f / 255.0f))
					{
						bBadTangents = true;
					}
				}
			}
		}
		return bBadTangents;
	}

	/** Returns whether the mesh can be built: it isn't a template and it has between one and the maximum number of source models. */
	static bool CanBuild(const UStaticMesh& Mesh)
	{
		if (Mesh.IsTemplate())
		{
			return false;
		}

		const FStaticMeshEditorData& EditorData = Mesh.GetPartial<FStaticMeshEditorData>();

		if (EditorData.GetNumSourceModels() <= 0)
		{
			UE_LOGF(LogStaticMesh, Warning, "Static mesh has no source models: %ls", *Mesh.GetPathName());
			return false;
		}

		if (EditorData.GetNumSourceModels() > MAX_STATIC_MESH_LODS)
		{
			UE_LOGF(LogStaticMesh, Warning, "Cannot build LOD %d.  The maximum allowed is %d.  Skipping.", EditorData.GetNumSourceModels(), MAX_STATIC_MESH_LODS);
			return false;
		}

		// Mesh descriptions are unlikely at runtime but UStaticMesh::Build can still be called
		if (FApp::IsGame())
		{
			if (!EditorData.IsMeshDescriptionValid(0))
			{
				return false;
			}
		}

		return true;
	}

	static TAutoConsoleVariable<int32> CVarStaticMeshDisableThreadedBuild(
		TEXT("r.StaticMesh.DisableThreadedBuild"),
		0,
		TEXT("Activate to force static mesh building from a single thread.\n"),
		ECVF_Default);
}

void FStaticMeshBuildEvents::BatchBuild(const TArray<UStaticMesh*>& InStaticMeshes, const UStaticMesh::FBuildParameters& BuildParameters, TFunction<bool(UStaticMesh*)> InProgressCallback)
{
	check(IsInGameThread());
	TRACE_CPUPROFILER_EVENT_SCOPE(UStaticMesh::BatchBuild);

	FObjectCacheContextScope ObjectCacheScope;

	TSet<UStaticMesh*> StaticMeshesToProcess;
	StaticMeshesToProcess.Reserve(InStaticMeshes.Num());

	bool bIsFinishCompilationRequired = false;
	for (UStaticMesh* StaticMesh : InStaticMeshes)
	{
		if (StaticMesh && UE::StaticMesh::Private::CanBuild(*StaticMesh))
		{
			bIsFinishCompilationRequired |= StaticMesh->IsCompiling();
			StaticMeshesToProcess.Add(StaticMesh);
		}
	}

	if (StaticMeshesToProcess.Num())
	{
		if (bIsFinishCompilationRequired)
		{
			FStaticMeshCompilingManager::Get().FinishCompilation(StaticMeshesToProcess.Array());
		}

		// Make sure the target platform is properly initialized before accessing it from multiple threads
		ITargetPlatformManagerModule& TargetPlatformManager = GetTargetPlatformManagerRef();
		ITargetPlatform* RunningPlatform = TargetPlatformManager.GetRunningTargetPlatform();
		check(RunningPlatform);

		// Ensure those modules are loaded on the main thread - we'll need them in async tasks
		FModuleManager::Get().LoadModuleChecked<IMeshUtilities>(TEXT("MeshUtilities"));
		FModuleManager::Get().LoadModuleChecked<IMeshReductionManagerModule>(TEXT("MeshReductionInterface"));
		IEditorMeshBuilderProvider* MeshBuilderProvider = GetEditorMeshBuilderProvider();
		MeshBuilderProvider->LoadForPlatform(nullptr);
		for (const ITargetPlatform* TargetPlatform : TargetPlatformManager.GetActiveTargetPlatforms())
		{
			MeshBuilderProvider->LoadForPlatform(TargetPlatform);
		}

		if (GDistanceFieldAsyncQueue)
		{
			GDistanceFieldAsyncQueue->CancelBuilds(StaticMeshesToProcess);
		}

		if (GCardRepresentationAsyncQueue)
		{
			GCardRepresentationAsyncQueue->CancelBuilds(StaticMeshesToProcess);
		}

		TMap<UStaticMesh*, TArray<IStaticMeshComponent*>> StaticMeshComponents;
		StaticMeshComponents.Reserve(InStaticMeshes.Num());

		TSet<FSceneInterface*> Scenes;

		for (UStaticMesh* StaticMesh : InStaticMeshes)
		{
			if (StaticMesh)
			{
				StaticMeshComponents.Add(StaticMesh);

				for (IStaticMeshComponent* Component : ObjectCacheScope.GetContext().GetStaticMeshComponents(StaticMesh))
				{
					Component->PreStaticMeshCompilation();

					IPrimitiveComponent* PrimitiveComponent = Component->GetPrimitiveComponentInterface();

					// Detach all instances of those static meshes from the scene.
					if (PrimitiveComponent->IsRenderStateCreated())
					{
						PrimitiveComponent->DestroyRenderState();
						Scenes.Add(PrimitiveComponent->GetScene());
					}

					if (PrimitiveComponent->IsRegistered())
					{
						StaticMeshComponents[StaticMesh].Add(Component);
					}
				}
			}
		}

		// Only flush rendering commands if necessary
		if (Scenes.Num())
		{
			UpdateAllPrimitiveSceneInfosForScenes(MoveTemp(Scenes));

			// Flush the rendering commands generated by the detachments.
			// The static mesh scene proxies reference the UStaticMesh, and this ensures that they are cleaned up before the UStaticMesh changes.
			FlushRenderingCommands();
		}

		auto FinalizeStaticMesh =
			[&Scenes, &StaticMeshComponents](UStaticMesh* StaticMesh)
			{
				if (TArray<IStaticMeshComponent*>* MeshComponents = StaticMeshComponents.Find(StaticMesh))
				{
					for (IStaticMeshComponent* Component : *MeshComponents)
					{
						IPrimitiveComponent* PrimitiveComponent = Component->GetPrimitiveComponentInterface();

						if (PrimitiveComponent->IsRegistered() && !PrimitiveComponent->IsRenderStateCreated() && PrimitiveComponent->ShouldCreateRenderState())
						{
							PrimitiveComponent->CreateRenderState(nullptr);
							Scenes.Add(PrimitiveComponent->GetScene());
						}
					}
				}
			};

		auto LaunchAsyncBuild =
			[BuildParameters](UStaticMesh* StaticMesh)
			{
				// Without a host, property access cannot wait for a background build.
				if (BuildParameters.OutErrors == nullptr && IStaticMeshBuildHost::IsRegistered() && FStaticMeshCompilingManager::Get().IsAsyncCompilationAllowed(StaticMesh))
				{
					AutoRTFM::UnreachableIfClosed("#jira SOL-10005 - Can't start async compilation within a transaction");
					const int64 BuildRequiredMemory = StaticMesh->GetPartial<FStaticMeshEditorData>().GetBuildRequiredMemoryEstimate();
					TUniquePtr<FStaticMeshBuildContext> Context = MakeUnique<FStaticMeshBuildContext>(BuildParameters);
					StaticMesh->BeginBuildInternal(Context.Get());

					FQueuedThreadPool* StaticMeshThreadPool = FStaticMeshCompilingManager::Get().GetThreadPool();
					EQueuedWorkPriority BasePriority = FStaticMeshCompilingManager::Get().GetBasePriority(StaticMesh);
					check(StaticMesh->AsyncTask == nullptr);
					StaticMesh->AsyncTask = MakeUnique<FStaticMeshAsyncBuildTask>(StaticMesh, MoveTemp(Context));
					if (!StaticMesh->HasAnyDependenciesCompiling())
					{
						StaticMesh->AsyncTask->StartBackgroundTask(StaticMeshThreadPool, BasePriority, EQueuedWorkFlags::DoNotRunInsideBusyWait, BuildRequiredMemory, TEXT("StaticMesh"));
					}

					if (StaticMesh->IsNaniteAssembly())
					{
						// This static mesh has other static mesh dependencies that the compiler must keep track of
						FStaticMeshCompilingManager::Get().AddStaticMeshesWithDependencies({ StaticMesh });
					}
					else
					{
						FStaticMeshCompilingManager::Get().AddStaticMeshes({ StaticMesh });
					}
					return true;
				}

				return false;
			};

		if (StaticMeshesToProcess.Num() > 1 && UE::StaticMesh::Private::CVarStaticMeshDisableThreadedBuild.GetValueOnAnyThread() == 0)
		{
			FCriticalSection OutErrorsLock;

			struct FStaticMeshTask
			{
				UStaticMesh*  StaticMesh;
				TFuture<bool> Future;

				FStaticMeshTask(UStaticMesh* InStaticMesh, TFuture<bool>&& InFuture)
					: StaticMesh(InStaticMesh)
					, Future(MoveTemp(InFuture))
				{
				}
			};

			// Start async tasks to build the static meshes in parallel
			TArray<FStaticMeshTask> AsyncTasks;
			AsyncTasks.Reserve(StaticMeshesToProcess.Num());
			std::atomic<bool> bCancelled(false);

			for (UStaticMesh* StaticMesh : StaticMeshesToProcess)
			{
				// Preferably launch as an async build, if it fails, fallback on the old behavior
				const bool bAsyncBuildSucceeded = LaunchAsyncBuild(StaticMesh);
				if (!bAsyncBuildSucceeded)
				{
					StaticMesh->BeginBuildInternal();

					AsyncTasks.Emplace(
						StaticMesh,
						Async(
							EAsyncExecution::LargeThreadPool,
							[StaticMesh, BuildParameters, &OutErrorsLock, &bCancelled]()
							{
								if (bCancelled.load(std::memory_order_relaxed))
								{
									return false;
								}

								TArray<FText> Errors;
								const bool bHasRenderDataChanged = StaticMesh->ExecuteBuildInternal(BuildParameters);
								if (BuildParameters.OutErrors)
								{
									FScopeLock ScopeLock(&OutErrorsLock);
									BuildParameters.OutErrors->Append(Errors);
								}

								return bHasRenderDataChanged;
							}
						)
					);
				}
			}

			for (FStaticMeshTask& Task : AsyncTasks)
			{
				if (InProgressCallback && !InProgressCallback(Task.StaticMesh))
				{
					bCancelled = true;
				}

				// Wait the result of the async task
				const bool bHasRenderDataChanged = Task.Future.Get();

				Task.StaticMesh->FinishBuildInternal(StaticMeshComponents.FindChecked(Task.StaticMesh), bHasRenderDataChanged);
				FinalizeStaticMesh(Task.StaticMesh);
			}
		}
		else
		{
			for (UStaticMesh* StaticMesh : StaticMeshesToProcess)
			{
				// Preferably launch as an async build, if it fails, fallback on the old behavior
				const bool bAsyncBuildSucceeded = LaunchAsyncBuild(StaticMesh);
				if (!bAsyncBuildSucceeded)
				{
					if (InProgressCallback && !InProgressCallback(StaticMesh))
					{
						break;
					}

					StaticMesh->BeginBuildInternal();

					const bool bHasRenderDataChanged = StaticMesh->ExecuteBuildInternal(BuildParameters);

					StaticMesh->FinishBuildInternal(StaticMeshComponents.FindChecked(StaticMesh), bHasRenderDataChanged);
					FinalizeStaticMesh(StaticMesh);
				}
			}
		}

		if (Scenes.Num())
		{
			UpdateAllPrimitiveSceneInfosForScenes(MoveTemp(Scenes));
		}
	}
}

void FStaticMeshBuildEvents::BeginBuild(FStaticMeshBuildContext* Context)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UStaticMesh::PreBuildInternal);
	UStaticMesh& Mesh = GetOwner();
	check(Mesh.AsyncTask == nullptr);

	Mesh.PreMeshBuild.Broadcast(&Mesh);

	// Regenerating UVs for lightmaps, use the latest version. The lightmap UV version feeds the
	// derived data key, so set it here on the game thread before the build starts rather than on
	// the build worker: no key input may change once CacheDerivedData has begun.
	Mesh.SetLightmapUVVersion((int32)ELightmapUVVersion::Latest);

	if (!Mesh.HasCachedNaniteAssemblyReferences())
	{
		Mesh.RecacheNaniteAssemblyReferences(false);
	}

	// Ensure we have a bodysetup.
	Mesh.GetPartial<FStaticMeshEngineData>().CreateBodySetup();
	check(Mesh.GetPartial<FStaticMeshEngineData>().GetBodySetup() != nullptr);

	// Make sure the object is created on the game-thread before going async
	if (Mesh.bHasNavigationData && Mesh.GetPartial<FStaticMeshEngineData>().GetBodySetup() != nullptr)
	{
		if (Mesh.GetPartial<FStaticMeshEngineData>().GetNavCollision() == nullptr)
		{
			Mesh.GetPartial<FStaticMeshEngineData>().SetNavCollision(UNavCollisionBase::ConstructNew(Mesh));
		}
	}

	// Release the static mesh's resources.
	Mesh.ReleaseResources();

	// Flush the resource release commands to the rendering thread to ensure that the build doesn't occur while a resource is still
	// allocated, and potentially accessing the UStaticMesh.
	Mesh.ReleaseResourcesFence.Wait();

	// Having a context means we're running async
	if (Context)
	{
		// Lock all the async properties that could be modified during async build
		Mesh.AcquireAsyncProperty();

		// Ensure that anything we perform here doesn't cause stalls
		FStaticMeshAsyncBuildScope AsyncBuildScope(&Mesh);

		// Extended bounds are super important to avoid many stalls since a lot of different
		// systems rely on mesh bounds. If mesh description is available and doesn't require being
		// loaded, compute bounds right now so we can unlock the property before going async.
		if (Mesh.IsNaniteAssembly())
		{
			Mesh.CachedMeshDescriptionBounds.Reset(); // Nanite Assembly bounds must come from Nanite build
		}
		else if (Mesh.GetPartial<FStaticMeshEditorData>().IsSourceModelValid(0) && Mesh.GetPartial<FStaticMeshEditorData>().GetSourceModel(0).GetCachedMeshDescription() != nullptr)
		{
			Mesh.CachedMeshDescriptionBounds = Mesh.GetPartial<FStaticMeshEditorData>().GetSourceModel(0).GetCachedMeshDescription()->GetBounds();
		}

		// CommitMeshDescription will also fill out CachedMeshDescriptionBounds
		// so the bounds might be available even if ClearMeshDescriptions has been called.
		if (Mesh.CachedMeshDescriptionBounds.IsSet())
		{
			Mesh.CalculateExtendedBounds();
			Context->bShouldComputeExtendedBounds = false;

			// Release the property now that it contains valid values to avoid game-thread stalls while we do the rest async
			Mesh.ReleaseAsyncProperty(EStaticMeshAsyncProperties::ExtendedBounds);
		}
		else
		{
			Context->bShouldComputeExtendedBounds = true;
		}
	}
}

bool FStaticMeshBuildEvents::ExecuteBuild(const UStaticMesh::FBuildParameters& BuildParameters)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UStaticMesh::ExecuteBuildInternal);
	UStaticMesh& Mesh = GetOwner();

#if WITH_EDITORONLY_DATA
	check(Mesh.EditableMesh_DEPRECATED == nullptr);
#endif

	FFormatNamedArguments Args;
	Args.Add( TEXT("Path"), FText::FromString( Mesh.GetPathName() ) );
	const FText StatusUpdate = FText::Format( LOCTEXT("BeginStaticMeshBuildingTask", "({Path}) Building"), Args );
	FScopedSlowTask StaticMeshBuildingSlowTask(1, StatusUpdate);
	StaticMeshBuildingSlowTask.EnterProgressFrame(1);

	// Remember the derived data key of our current render data if any.
	FStaticMeshDerivedData& DerivedData = Mesh.GetPartial<FStaticMeshDerivedData>();
	FString ExistingDerivedDataKey = DerivedData.GetRenderDataDerivedDataKey();

	// Free existing render data and recache.
	DerivedData.CacheDerivedData();

	if (UE::Tasks::FCancellationTokenScope::IsCurrentWorkCanceled())
	{
		return false;
	}

	DerivedData.PrepareDerivedDataForActiveTargetPlatforms();

	if (UE::Tasks::FCancellationTokenScope::IsCurrentWorkCanceled())
	{
		return false;
	}

	if (BuildParameters.bInEnforceLightmapRestrictions)
	{
		Mesh.EnforceLightmapRestrictions();
	}

	if (BuildParameters.bInRebuildUVChannelData)
	{
		Mesh.UpdateUVChannelData(true);
	}

	// InitResources will send commands to other threads that will
	// use our RenderData, we must mark it as ready to be used since
	// we're not going to modify it anymore
	Mesh.ReleaseAsyncProperty(EStaticMeshAsyncProperties::RenderData);

	// UpdateUVChannelData above was the last StaticMaterials writer in the async build; release it early
	// so game-thread readers such as UStaticMesh::GetMaterial don't force a full FinishCompilation.
	Mesh.ReleaseAsyncProperty(EStaticMeshAsyncProperties::StaticMaterials);

	if( Mesh.GetPartial<FStaticMeshEditorData>().GetNumSourceModels() )
	{
		// Rescale simple collision if the user changed the mesh build scale
		Mesh.GetPartial<FStaticMeshEngineData>().GetBodySetup()->RescaleSimpleCollision( Mesh.GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings.BuildScale3D );
	}

	// Invalidate physics data if this has changed.
	// TODO_STATICMESH: Not necessary any longer?
	Mesh.GetPartial<FStaticMeshEngineData>().GetBodySetup()->InvalidatePhysicsData();
	Mesh.GetPartial<FStaticMeshEngineData>().GetBodySetup()->CreatePhysicsMeshes();

	// Update nav collision
	Mesh.GetPartial<FStaticMeshEngineData>().CreateNavCollision(/*bIsUpdate=*/true);

	// Compare the derived data keys to see if renderable mesh data has actually changed.
	check(Mesh.GetRenderData());
	bool bHasRenderDataChanged = Mesh.GetPartial<FStaticMeshDerivedData>().GetRenderDataDerivedDataKey() != ExistingDerivedDataKey;

	if (bHasRenderDataChanged)
	{
		// Warn the user if the new mesh has degenerate tangent bases.
		bool bZeroNormals, bZeroTangents, bZeroBinormals;
		if (UE::StaticMesh::Private::HasBadNTB(&Mesh, bZeroNormals, bZeroTangents, bZeroBinormals))
		{
			//Issue the tangent message in case tangent are zero
			if (bZeroTangents || bZeroBinormals)
			{
				const FStaticMeshSourceModel& SourceModelLOD0 = Mesh.GetPartial<FStaticMeshEditorData>().GetSourceModel(0);
				bool bIsUsingMikktSpace = SourceModelLOD0.BuildSettings.bUseMikkTSpace && (SourceModelLOD0.BuildSettings.bRecomputeTangents || SourceModelLOD0.BuildSettings.bRecomputeNormals);
				// Only suggest Recompute Tangents if the import hasn't already tried it
				FFormatNamedArguments Arguments;
				Arguments.Add(TEXT("Meshname"), FText::FromString(Mesh.GetName()));
				Arguments.Add(TEXT("Options"), SourceModelLOD0.BuildSettings.bRecomputeTangents ? FText::GetEmpty() : LOCTEXT("MeshRecomputeTangents", "Consider enabling Recompute Tangents in the mesh's Build Settings."));
				Arguments.Add(TEXT("MikkTSpace"), bIsUsingMikktSpace ? LOCTEXT("MeshUseMikkTSpace", "MikkTSpace relies on tangent bases and may result in mesh corruption, consider disabling this option.") : FText::GetEmpty());
				const FText WarningMsg = FText::Format(LOCTEXT("MeshHasDegenerateTangents", "{Meshname} has degenerate tangent bases which will result in incorrect shading. {Options} {MikkTSpace}"), Arguments);
				//Automation and unattended log display instead of warning for tangents
				if (FApp::IsUnattended())
				{
					UE_LOGF(LogStaticMesh, Display, "%ls", *WarningMsg.ToString());
				}
				else
				{
					UE_LOGF(LogStaticMesh, Warning, "%ls", *WarningMsg.ToString());
				}

				if (!BuildParameters.bInSilent && BuildParameters.OutErrors)
				{
					BuildParameters.OutErrors->Add(WarningMsg);
				}
			}
		}

		FText ToleranceArgument = FText::FromString(TEXT("1E-4"));
		if (bZeroNormals)
		{
			FFormatNamedArguments Arguments;
			Arguments.Add(TEXT("Meshname"), FText::FromString(Mesh.GetName()));
			Arguments.Add(TEXT("Tolerance"), ToleranceArgument);
			const FText WarningMsg = FText::Format(LOCTEXT("MeshHasSomeZeroNormals", "{Meshname} has some nearly zero normals which can create some issues. (Tolerance of {Tolerance})"), Arguments);
			//Automation and unattended log display instead of warning for normals
			if (FApp::IsUnattended())
			{
				UE_LOGF(LogStaticMesh, Display, "%ls", *WarningMsg.ToString());
			}
			else
			{
				UE_LOGF(LogStaticMesh, Warning, "%ls", *WarningMsg.ToString());
			}
			if (!BuildParameters.bInSilent && BuildParameters.OutErrors)
			{
				BuildParameters.OutErrors->Add(WarningMsg);
			}
		}

		if (bZeroTangents)
		{
			FFormatNamedArguments Arguments;
			Arguments.Add(TEXT("Meshname"), FText::FromString(Mesh.GetName()));
			Arguments.Add(TEXT("Tolerance"), ToleranceArgument);
			const FText WarningMsg = FText::Format(LOCTEXT("MeshHasSomeZeroTangents", "{Meshname} has some nearly zero tangents which can create some issues. (Tolerance of {Tolerance})"), Arguments);
			//Automation and unattended log display instead of warning for tangents
			if (FApp::IsUnattended())
			{
				UE_LOGF(LogStaticMesh, Display, "%ls", *WarningMsg.ToString());
			}
			else
			{
				UE_LOGF(LogStaticMesh, Warning, "%ls", *WarningMsg.ToString());
			}

			if (!BuildParameters.bInSilent && BuildParameters.OutErrors)
			{
				BuildParameters.OutErrors->Add(WarningMsg);
			}
		}

		if (bZeroBinormals)
		{
			FFormatNamedArguments Arguments;
			Arguments.Add(TEXT("Meshname"), FText::FromString(Mesh.GetName()));
			Arguments.Add(TEXT("Tolerance"), ToleranceArgument);
			const FText WarningMsg = FText::Format(LOCTEXT("MeshHasSomeZeroBiNormals", "{Meshname} has some nearly zero bi-normals which can create some issues. (Tolerance of {Tolerance})"), Arguments);
			//Automation and unattended log display instead of warning for tangents
			if (FApp::IsUnattended())
			{
				UE_LOGF(LogStaticMesh, Display, "%ls", *WarningMsg.ToString());
			}
			else
			{
				UE_LOGF(LogStaticMesh, Warning, "%ls", *WarningMsg.ToString());
			}

			if (!BuildParameters.bInSilent && BuildParameters.OutErrors)
			{
				BuildParameters.OutErrors->Add(WarningMsg);
			}
		}

		ensureMsgf(ComputeDeterministicLightingGuid(),
			TEXT("ComputeDeterministicLightingGuid failed for %s immediately after render data build (missing RenderData or empty DerivedDataKey); LightingGuid may be stale/non-deterministic."),
			*Mesh.GetPathName());
	}
	else
	{
		// Render data was a cache hit (no geometry rebuild), but a change that feeds the lighting guid yet not the
		// derived data key - LightMapResolution, LightMapCoordinateIndex, or a section's Cast Shadow flag - may
		// still have occurred. Recompute here, on the build path where the render data is already in hand, so that
		// callers (PostEditChangeProperty, PostDuplicate) do not have to recompute it themselves and force a
		// blocking wait on the async build to keep the guid current (which hangs the editor during interactive edits).
		ComputeDeterministicLightingGuid();
	}

	return bHasRenderDataChanged;
}

bool FStaticMeshBuildEvents::ComputeDeterministicLightingGuid()
{
	UStaticMesh& Mesh = GetOwner();
	FStaticMeshRenderData* LocalRenderData = Mesh.GetRenderData();
	const FString& RenderDataDerivedDataKey = Mesh.GetPartial<FStaticMeshDerivedData>().GetRenderDataDerivedDataKey();
	if (!LocalRenderData || RenderDataDerivedDataKey.IsEmpty())
	{
		UE_LOGF(LogStaticMesh, Verbose, "ComputeDeterministicLightingGuid: render data unavailable for %ls; keeping existing LightingGuid %ls",
			*Mesh.GetPathName(), *Mesh.GetLightingGuid().ToString());
		return false;
	}

	// Deterministic content hash of the inputs that should invalidate static lighting
	FMemoryHasherBlake3 Hasher;
	Hasher << const_cast<FString&>(RenderDataDerivedDataKey);
	int32 LocalLightMapCoordinate = Mesh.GetPartial<FStaticMeshEngineData>().GetLightMapCoordinateIndex();
	int32 LocalLightMapResolution = Mesh.GetPartial<FStaticMeshEngineData>().GetLightMapResolution();
	Hasher << LocalLightMapCoordinate;
	Hasher << LocalLightMapResolution;

	for (int32 LODIndex = 0; LODIndex < LocalRenderData->LODResources.Num(); ++LODIndex)
	{
		// Same generated-LOD rule as FStaticMeshDerivedData::ResolveSectionInfo: generated LODs inherit the
		// base LOD's section flags, so their SectionInfoMap entries (seeded only on a DDC miss) do not apply.
		const bool bIsGeneratedLOD = LODIndex > 0 && (!Mesh.GetPartial<FStaticMeshEditorData>().IsMeshDescriptionValid(LODIndex) || Mesh.GetPartial<FStaticMeshEditorData>().IsReductionActive(LODIndex));
		const int32 FlagLODIndex = bIsGeneratedLOD ? 0 : LODIndex;

		const FStaticMeshLODResources& LOD = LocalRenderData->LODResources[LODIndex];
		for (int32 SectionIndex = 0; SectionIndex < LOD.Sections.Num(); ++SectionIndex)
		{
			uint8 bSectionCastShadow = Mesh.GetSectionInfoMap().Get(FlagLODIndex, SectionIndex).bCastShadow ? 1 : 0;
			Hasher << bSectionCastShadow;
		}
	}

	Mesh.SetLightingGuid(FGuid::NewGuidFromHash(Hasher.Finalize()));
	return true;
}

bool FStaticMeshBuildEvents::HasNaniteFallbackMesh(const FStaticMeshRenderData& RenderData, EShaderPlatform ShaderPlatform) const
{
	return UE::StaticMesh::FRenderDataEngine::HasNaniteFallbackMesh(RenderData, ShaderPlatform, GetOwner().GetPartial<FStaticMeshDerivedData>().FindBuildData(RenderData));
}

void FStaticMeshBuildEvents::BlockUntilCardRepresentationBuilt()
{
	GCardRepresentationAsyncQueue->BlockUntilBuildComplete(&GetOwner(), false);
}

void FStaticMeshBuildEvents::BlockUntilDistanceFieldBuilt()
{
	GDistanceFieldAsyncQueue->BlockUntilBuildComplete(&GetOwner(), false);
}

void FStaticMeshBuildEvents::OnNaniteAssemblyReferenceBuilt()
{
	UStaticMesh& Mesh = GetOwner();

	// Called from another mesh's notification; what the rebuild reads is a build input of this mesh's package.
	UE_TRACK_REFERENCING_PACKAGE_SCOPED(&Mesh, PackageAccessTrackingOps::NAME_CookerBuildObject);
	if (!Mesh.IsCompiling())
	{
		// Check to see if we need to rebuild and recache render data for the running platform
		const ITargetPlatform* TargetPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
		const FStaticMeshLODGroup& PlatformLODGroup = TargetPlatform->GetStaticMeshLODSettings().GetLODGroup(Mesh.GetLODGroup());
		FString CurrentDDCKey = UE::Private::StaticMesh::BuildStaticMeshDerivedDataKey(TargetPlatform, &Mesh, PlatformLODGroup);
		FStaticMeshDerivedData& DerivedData = Mesh.GetPartial<FStaticMeshDerivedData>();
		bool bHasRenderDataForKey = DerivedData.GetRenderDataDerivedDataKey() == CurrentDDCKey;
		DerivedData.ForEachCachedPlatformRenderData([&DerivedData, &CurrentDDCKey, &bHasRenderDataForKey](FStaticMeshRenderData& PlatformRenderData)
		{
			const FStaticMeshRenderDataBuildData* PlatformBuildData = DerivedData.FindBuildData(PlatformRenderData);
			bHasRenderDataForKey |= PlatformBuildData && PlatformBuildData->DerivedDataKey == CurrentDDCKey;
		});

		if (!bHasRenderDataForKey)
		{
			Mesh.Build();
		}
	}
}

void FStaticMeshBuildEvents::FinishBuild(const TArray<IStaticMeshComponent*>& InAffectedComponents, bool bHasRenderDataChanged, bool bShouldComputeExtendedBounds)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UStaticMesh::PostBuildInternal);
	UStaticMesh& Mesh = GetOwner();

	// Note: meshes can be built during automated importing.  We should not create resources in that case
	// as they will never be released when this object is deleted
	if (FApp::CanEverRender())
	{
		// Reinitialize the static mesh's resources.
		Mesh.InitResources();
	}

	{
		// Refreshing the asset's users is not a build input of the package in scope.
		UE_COOK_DISABLE_PACKAGE_ACCESS_TRACKING_SCOPED();
		for (IStaticMeshComponent* Component : InAffectedComponents)
		{
			Component->OnMeshRebuild(bHasRenderDataChanged);
		}
	}

	// If extended bounds were already calculated in the PreBuild step and are unlocked,
	// we will only validate here to avoid modifying the value while another thread could read it.
	if (bShouldComputeExtendedBounds)
	{
		// Calculate extended bounds
		Mesh.CalculateExtendedBounds();
	}

	// Async build is finished, we can unlock everything now.
	Mesh.ReleaseAsyncProperty();

	// Listeners are not build inputs of the package in scope.
	UE_COOK_DISABLE_PACKAGE_ACCESS_TRACKING_SCOPED();
	Mesh.PostMeshBuild.Broadcast(&Mesh);
}

void FStaticMeshBuildEvents::PostInitProperties()
{
	if (GetOwner().HasAnyFlags(RF_ClassDefaultObject))
	{
		// Ensure modules are loaded and statics are initialized on the main thread before usage in other threads
		GetStaticMeshDerivedDataVersion();
		FString NaniteBuilderVersion;
		GetEditorMeshBuilderProvider()->AppendToDDCKey(nullptr, NaniteBuilderVersion, EMeshBuilderDDCKeyFlags::NaniteBuildVersion);
	}
}

void FStaticMeshBuildEvents::CancelDistanceFieldAndCardBuilds()
{
	UStaticMesh& Mesh = GetOwner();

	// The render data is released and replaced, but async distance field and card representation tasks reference it from worker threads
	if (GDistanceFieldAsyncQueue)
	{
		GDistanceFieldAsyncQueue->CancelBuild(&Mesh);
	}
	if (GCardRepresentationAsyncQueue)
	{
		GCardRepresentationAsyncQueue->CancelBuild(&Mesh);
	}
}

bool FStaticMeshBuildEvents::HasOutstandingDistanceFieldOrCardBuilds() const
{
	const UStaticMesh* Mesh = &GetOwner();
	return (GDistanceFieldAsyncQueue != nullptr && GDistanceFieldAsyncQueue->GetNumOutstandingTasks(Mesh) > 0) ||
		(GCardRepresentationAsyncQueue != nullptr && GCardRepresentationAsyncQueue->GetNumOutstandingTasks(Mesh) > 0);
}

void FStaticMeshBuildEvents::BeginDistanceFieldAndCardBuilds(FStaticMeshRenderData& RenderData, const ITargetPlatform* TargetPlatform)
{
	UStaticMesh* Owner = &GetOwner();

	static const auto CVar = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.GenerateMeshDistanceFields"));

	if (CVar->GetValueOnAnyThread(true) != 0 || Owner->bGenerateMeshDistanceField)
	{
		if (RenderData.LODResources.IsValidIndex(0))
		{
			if (!RenderData.LODResources[0].DistanceFieldData)
			{
				RenderData.LODResources[0].DistanceFieldData = new FDistanceFieldVolumeData();
				RenderData.LODResources[0].DistanceFieldData->AssetName = Owner->GetFName();
			}

			// Only generate distance fields and card representations for the base render data, not platform render data.
			if (&RenderData == Owner->GetRenderData())
			{
				const FMeshBuildSettings& BuildSettings = Owner->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings;
				UStaticMesh* MeshToGenerateFrom = BuildSettings.DistanceFieldReplacementMesh ? ToRawPtr(BuildSettings.DistanceFieldReplacementMesh) : Owner;

				if (BuildSettings.DistanceFieldReplacementMesh)
				{
					// Make sure dependency is postloaded
					BuildSettings.DistanceFieldReplacementMesh->ConditionalPostLoad();
				}

				CacheDistanceFieldDerivedData(*RenderData.LODResources[0].DistanceFieldData, Owner, MeshToGenerateFrom, BuildSettings.DistanceFieldResolutionScale, BuildSettings.bGenerateDistanceFieldAsIfTwoSided);
			}
			else
			{
				// If base data is already built (implying it was loaded from DDC), copy that to platform data, otherwise
				// it will be copied later when the async queue finishes generating it.
				if (Owner->GetRenderData()->LODResources.IsValidIndex(0))
				{
					FDistanceFieldVolumeData* BaseDistanceFieldData = Owner->GetRenderData()->LODResources[0].DistanceFieldData;
					if (BaseDistanceFieldData && BaseDistanceFieldData->bAsyncBuilding == false)
					{
						*RenderData.LODResources[0].DistanceFieldData = *BaseDistanceFieldData;
					}
				}
				else
				{
					UE_LOGFMT(LogStaticMesh, Error, "{StaticMesh}: Failed to fetch distance field data from LOD 0 on base render data for platform {PlatformName}",
						FSoftObjectPath(Owner), TargetPlatform->PlatformName());
				}

				// For platform data, this either copies the base render data, or allocates a placeholder structure for data to be copied into
				// later when the distance field task of the base render data completes.  For base render data (the
				// "if" case above), this call is deferred until after distance fields are built.
				BeginCacheMeshCardRepresentation(Owner, RenderData, FString());
			}
		}
		else
		{
			UE_LOGF(LogStaticMesh, Error, "Failed to generate distance field data for %ls due to missing LODResource for LOD 0.", *Owner->GetPathName());
		}
	}
	else
	{
		BeginCacheMeshCardRepresentation(Owner, RenderData, Owner->GetPartial<FStaticMeshDerivedData>().GetRenderDataDerivedDataKey());
	}
}

void FStaticMeshBuildEvents::PreEditChange(FProperty* PropertyAboutToChange)
{
	UStaticMesh& Mesh = GetOwner();

	// Stall for compilation of this mesh and any other mesh that might be reading from it concurrently
	FStaticMeshCompilingManager::FFinishCompilationOptions FinishCompilationOptions;
	FinishCompilationOptions.bIncludeDependentMeshes = true;
	FStaticMeshCompilingManager::Get().FinishCompilation({ &Mesh }, FinishCompilationOptions);

	// We need to cancel these builds manually since they rely on PostGC reachability analysis to delete invalid tasks themselves.
	// If the mesh is invalidated and the async task executes before GC we may attempt to build with invalid data.
	// PostEditChange will enqueue builds for each of these again so it's okay to cancel them completely here.
	if (GDistanceFieldAsyncQueue)
	{
		GDistanceFieldAsyncQueue->CancelBuild(&Mesh);
	}
	if (GCardRepresentationAsyncQueue)
	{
		GCardRepresentationAsyncQueue->CancelBuild(&Mesh);
	}

	// Release the static mesh's resources.
	Mesh.ReleaseResources();

	// Invalidate the render data for any components using this static mesh. This is essentially the same work done by the
	// FStaticMeshComponentRecreateRenderStateContext constructor, but we don't want to re-create the render state immediately.
	TSet<FSceneInterface*> Scenes;
	FObjectCacheContextScope ObjectCacheScope;
	for (IStaticMeshComponent* Component : ObjectCacheScope.GetContext().GetStaticMeshComponents(&Mesh))
	{
		IPrimitiveComponent* PrimComponent = Component->GetPrimitiveComponentInterface();

		if (PrimComponent->IsRenderStateCreated())
		{
			PrimComponent->DestroyRenderState();
			Scenes.Add(PrimComponent->GetScene());
		}
	}

	UpdateAllPrimitiveSceneInfosForScenes(MoveTemp(Scenes));

	// Flush the resource release commands to the rendering thread to ensure that the edit change doesn't occur while a resource is still
	// allocated, and potentially accessing the UStaticMesh.
	Mesh.ReleaseResourcesFence.Wait();
}

void FStaticMeshBuildEvents::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	UStaticMesh& Mesh = GetOwner();

	FProperty* PropertyThatChanged = PropertyChangedEvent.Property;
	const FName PropertyName = PropertyThatChanged ? PropertyThatChanged->GetFName() : NAME_None;

	if (PropertyName == UStaticMesh::GetLODGroupMemberName())
	{
		// Force an update of LOD group settings

		// Don't rebuild inside here.  We're doing that below.
		constexpr bool bRebuild = false;
		Mesh.GetPartial<FStaticMeshEditorData>().SetLODGroup(Mesh.GetLODGroup(), bRebuild);
	}
#if WITH_EDITORONLY_DATA
	if (PropertyName == GET_MEMBER_NAME_CHECKED(UStaticMesh, ComplexCollisionMesh) && Mesh.ComplexCollisionMesh != &Mesh)
	{
		if (Mesh.GetPartial<FStaticMeshEngineData>().GetBodySetup())
		{
			Mesh.GetPartial<FStaticMeshEngineData>().GetBodySetup()->InvalidatePhysicsData();
			Mesh.GetPartial<FStaticMeshEngineData>().GetBodySetup()->CreatePhysicsMeshes();
		}
	}

	if (PropertyName == GET_MEMBER_NAME_CHECKED(UStaticMesh, bSupportPhysicalMaterialMasks))
	{
		if (Mesh.GetPartial<FStaticMeshEngineData>().GetBodySetup())
		{
			Mesh.GetPartial<FStaticMeshEngineData>().GetBodySetup()->bSupportUVsAndFaceRemap = Mesh.bSupportPhysicalMaterialMasks;
			Mesh.GetPartial<FStaticMeshEngineData>().GetBodySetup()->InvalidatePhysicsData();
			Mesh.GetPartial<FStaticMeshEngineData>().GetBodySetup()->CreatePhysicsMeshes();
		}
	}
#endif

	if (PropertyName == FStaticMeshEngineData::GetLightMapResolutionName())
	{
		Mesh.GetPartial<FStaticMeshEngineData>().SetLightMapResolution(FMath::Max(Mesh.GetPartial<FStaticMeshEngineData>().GetLightMapResolution(), 0));
	}

	if (PropertyChangedEvent.MemberProperty
		&& (PropertyChangedEvent.MemberProperty->GetFName() == UStaticMesh::GetPositiveBoundsExtensionName() ||
			PropertyChangedEvent.MemberProperty->GetFName() == UStaticMesh::GetNegativeBoundsExtensionName()))
	{
		// Update the extended bounds
		Mesh.CalculateExtendedBounds();
	}

	if (!Mesh.GetAutoComputeLODScreenSize()
		&& Mesh.GetRenderData()
		&& PropertyName == UStaticMesh::GetAutoComputeLODScreenSizeMemberName())
	{
		FStaticMeshEditorData& EditorData = Mesh.GetPartial<FStaticMeshEditorData>();
		for (int32 LODIndex = 1; LODIndex < EditorData.GetNumSourceModels(); ++LODIndex)
		{
			EditorData.GetSourceModel(LODIndex).ScreenSize = Mesh.GetRenderData()->ScreenSize[LODIndex];
		}
	}

	if (PropertyName == UStaticMesh::GetNaniteSettingsMemberName())
	{
		CheckForMissingShaderModels();

		if (Mesh.GetNaniteSettings().bEnabled)
		{
			// If Nanite was enabled we can no longer do fast build
			Mesh.bDoFastBuild = false;
		}
	}

	UStaticMesh::FBuildParameters BuildParameters;
	BuildParameters.bInSilent = true;
	BuildParameters.bInRebuildUVChannelData = true;
	BuildParameters.bInEnforceLightmapRestrictions = true;
	Mesh.Build(BuildParameters);

	if (PropertyName == GET_MEMBER_NAME_CHECKED(UStaticMesh, bHasNavigationData)
		|| PropertyName == FStaticMeshEngineData::GetBodySetupName())
	{
		// Build called above will result in creation, update or destruction
		// of NavCollision. We need to let related StaticMeshComponents know
		Mesh.GetPartial<FStaticMeshEngineData>().BroadcastNavCollisionChange();
	}
}

bool FStaticMeshBuildEvents::IsReadyForFinishDestroy()
{
	UStaticMesh& Mesh = GetOwner();

	// We're being garbage collected and might still have async tasks pending
	if (!Mesh.TryCancelAsyncTasks())
	{
		return false;
	}

	if (Mesh.GetRenderData())
	{
		if (GDistanceFieldAsyncQueue)
		{
			GDistanceFieldAsyncQueue->CancelBuild(&Mesh);
		}

		if (GCardRepresentationAsyncQueue)
		{
			GCardRepresentationAsyncQueue->CancelBuild(&Mesh);
		}
	}

	return true;
}

void FStaticMeshBuildEvents::AppendToClassSchema(FAppendToClassSchemaContext& Context)
{
	// Adding this invalidates static mesh cook data when render data serialization changes
	const FString& StaticMeshVersion = GetStaticMeshDerivedDataVersion();
	Context.Update(*StaticMeshVersion, StaticMeshVersion.Len() * sizeof(**StaticMeshVersion));

	// Also let changes to Nanite builder version invalidate cook data, as it can invalidate a subset of meshes
	FString NaniteBuilderVersion;
	GetEditorMeshBuilderProvider()->AppendToDDCKey(nullptr, NaniteBuilderVersion, EMeshBuilderDDCKeyFlags::NaniteBuildVersion);
	Context.Update(*NaniteBuilderVersion, NaniteBuilderVersion.Len() * sizeof(**NaniteBuilderVersion));

	AppendMeshCardConstantsToClassSchema(Context);
	AppendDistanceFieldConstantsToClassSchema(Context);
}

#undef LOCTEXT_NAMESPACE
#define LOCTEXT_NAMESPACE "StaticMesh"

static void ShowNaniteAssembliesDisabledWarningNotification()
{
	static std::atomic<bool> bSuppressNotification = false;
	if (bSuppressNotification.load())
	{
		return;
	}

	if (!IsInGameThread())
	{
		// Show the notification on the game thread only
		AsyncTask(ENamedThreads::GameThread, ShowNaniteAssembliesDisabledWarningNotification);
		return;
	}

	static const FText NaniteAssembliesWarningText = LOCTEXT("NaniteAssembliesDisabledWarning",
		"A Nanite Assembly asset was encountered while Nanite Assemblies are currently disabled. It may not appear as expected. "
		"Enable Nanite Foliage in Project Settings to enable support for Nanite Assemblies.");
	static const FText DontShowAgainMessageText = LOCTEXT("NaniteAssembliesEnabledWarningDoNotShow", "Don't show this again");
	static const FText DismissButtonText = LOCTEXT("NaniteAssembliesEnabledWarningDismiss", "Dismiss");
	static TWeakPtr<SNotificationItem> CurrentNotification;

	if (CurrentNotification.IsValid())
	{
		return;
	}

	FNotificationInfo Info(NaniteAssembliesWarningText);
	Info.Image = FAppStyle::GetBrush("Icons.WarningWithColor");
	Info.bFireAndForget = false;
	Info.CheckBoxText = DontShowAgainMessageText;
	Info.CheckBoxState = ECheckBoxState::Unchecked;
	Info.CheckBoxStateChanged = FOnCheckStateChanged::CreateLambda(
		[&](ECheckBoxState CheckboxValue)
		{
			bSuppressNotification.store(CheckboxValue == ECheckBoxState::Checked);
		}
	);
	Info.HyperlinkText = LOCTEXT("ProjectSettingsHyperlinkText", "Open Project Settings");
	Info.Hyperlink = FSimpleDelegate::CreateLambda(
		[]()
		{
			FGlobalTabmanager::Get()->TryInvokeTab(FName("ProjectSettings"));
		}
	);
	Info.ButtonDetails.Emplace(
		DismissButtonText,
		FText::GetEmpty(),
		FSimpleDelegate::CreateLambda(
			[&]()
			{
				if (TSharedPtr<SNotificationItem> Notification = CurrentNotification.Pin())
				{
					Notification->ExpireAndFadeout();
					CurrentNotification.Reset();
				}
			}
		),
		SNotificationItem::CS_None
	);
	CurrentNotification = FSlateNotificationManager::Get().AddNotification(Info);
}

namespace UE::StaticMesh::Private
{
	struct FStaticMeshBuildHost final : IStaticMeshBuildHost
	{
		FStaticMeshBuildHost()
		{
			IStaticMeshBuildHost::Set(this);
		}

		~FStaticMeshBuildHost()
		{
			IStaticMeshBuildHost::Set(nullptr);
		}

		virtual void FinishCompilation(UStaticMesh& Mesh, bool bIncludeDependentMeshes) override
		{
			FStaticMeshCompilingManager::FFinishCompilationOptions Options;
			Options.bIncludeDependentMeshes = bIncludeDependentMeshes;
			FStaticMeshCompilingManager::Get().FinishCompilation({ &Mesh }, Options);
		}

		virtual void MarkAsCanceled(UE::Tasks::FCancellationToken& Token) override
		{
			if (FStaticMeshCompilingManager::Get().IsAsyncCompilationCancelable())
			{
				Token.Cancel();
			}
		}

		virtual bool TryStartAsyncPostLoad(UStaticMesh& Mesh, TUniquePtr<FStaticMeshPostLoadContext>& Context) override
		{
			FStaticMeshCompilingManager& Manager = FStaticMeshCompilingManager::Get();
			if (!Manager.IsAsyncCompilationAllowed(&Mesh))
			{
				return false;
			}

			AutoRTFM::UnreachableIfClosed("#jira SOL-10005 - Can't start async compilation within a transaction");
			FModuleManager::Get().LoadModuleChecked<IMeshUtilities>(TEXT("MeshUtilities"));

			// Load the mesh builder module in order to cache data for the running platform.
			ITargetPlatformManagerModule& TargetPlatformManager = GetTargetPlatformManagerRef();
			ITargetPlatform* RunningPlatform = TargetPlatformManager.GetRunningTargetPlatform();
			check(RunningPlatform);
			IEditorMeshBuilderProvider* MeshBuilderProvider = GetEditorMeshBuilderProvider();
			MeshBuilderProvider->LoadForPlatform(RunningPlatform);

			// Additionally, load the mesh builder modules for any other platforms we care about.
			const TArray<ITargetPlatform*>& TargetPlatforms = TargetPlatformManager.GetActiveTargetPlatforms();
			for (ITargetPlatform* Platform : TargetPlatforms)
			{
				if (Platform != RunningPlatform)
				{
					MeshBuilderProvider->LoadForPlatform(Platform);
				}
			}

			FQueuedThreadPool* StaticMeshThreadPool = Manager.GetThreadPool();
			EQueuedWorkPriority BasePriority = Manager.GetBasePriority(&Mesh);

			// An async build cannot stall waiting for the render data of the collision mesh.
			if (Mesh.ComplexCollisionMesh && Mesh.ComplexCollisionMesh->IsCompiling())
			{
				Manager.FinishCompilation({ Mesh.ComplexCollisionMesh });
			}

			Mesh.AsyncTask = MakeUnique<FStaticMeshAsyncBuildTask>(&Mesh, MoveTemp(Context));
			if (!Mesh.HasAnyDependenciesCompiling())
			{
				const IStaticMeshEditorExtension* Extension = Cast<IStaticMeshEditorExtension>(&Mesh);
				const int64 RequiredMemory = Extension ? Extension->GetBuildRequiredMemoryEstimate() : -1;
				Mesh.AsyncTask->StartBackgroundTask(StaticMeshThreadPool, BasePriority, EQueuedWorkFlags::DoNotRunInsideBusyWait, RequiredMemory, TEXT("StaticMesh"));
			}

			if (Mesh.IsNaniteAssembly())
			{
				Manager.AddStaticMeshesWithDependencies({ &Mesh });
			}
			else
			{
				Manager.AddStaticMeshes({ &Mesh });
			}
			return true;
		}

		virtual void ShowNaniteAssembliesDisabledWarning() override
		{
			ShowNaniteAssembliesDisabledWarningNotification();
		}

		virtual TUniquePtr<ITransaction> BeginTransaction(const FText& Description) override
		{
			struct FTransactionScope final : ITransaction
			{
				explicit FTransactionScope(const FText& Text) : Transaction(Text) {}
				FScopedTransaction Transaction;
			};
			return MakeUnique<FTransactionScope>(Description);
		}
	};

	static FStaticMeshBuildHost GStaticMeshBuildHost;
}

#undef LOCTEXT_NAMESPACE

#endif // WITH_EDITOR
