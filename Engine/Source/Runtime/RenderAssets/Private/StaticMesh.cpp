// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	StaticMesh.cpp: Static mesh class implementation.
=============================================================================*/

#include "Engine/StaticMesh.h"
#include "Serialization/LargeMemoryWriter.h"
#include "Serialization/MemoryHasher.h"
#include "Misc/ConfigCacheIni.h"
#include "RenderingAvailable.h"
#include "Misc/EnumClassFlags.h"
#include "Misc/PackageAccessTracking.h"
#include "Misc/PackageAccessTrackingOps.h"
#include "RenderAssetsLogs.h"
#include "Misc/ScopedSlowTask.h"
#include "Math/ScaleRotationTranslationMatrix.h"
#include "Serialization/MemoryReader.h"
#include "UObject/AssetRegistryTagsContext.h"
#include "UObject/EditorObjectVersion.h"
#include "UObject/FrameworkObjectVersion.h"
#include "RenderUtils.h"
#include "UObject/Package.h"
#include "UObject/DevObjectVersion.h"
#include "UObject/DebugSerializationFlags.h"
#include "UObject/UE5ReleaseStreamObjectVersion.h"
#include "UObject/FortniteMainBranchObjectVersion.h"
#include "UObject/UObjectAnnotation.h"
#include "UObject/UObjectPartials.h"
#include "UObject/ICookInfo.h"
#include "Engine/AssetUserData.h"
#include "Engine/StaticMeshEditorExtension.h"
#include "Engine/StaticMeshExtension.h"
#include "Engine/StaticMeshInternal.h"
#include "Engine/StaticMeshMinLODSettings.h"
#include "Engine/StaticMeshRenderResources.h"
#include "StaticMeshLODResources.h"
#include "StaticMeshPrivateConstants.h"
#include "StaticMeshRenderData.h"
#include "Streaming/TextureStreamingLimits.h"
#include "StripDataFlags.h"
#include "StaticMeshDescription.h"
#include "StaticMeshOperations.h"
#include "RayTracingGeometryManagerInterface.h"
#include "SpeedTreeWind.h"
#include "MeshCardRepresentation.h"
#include "Async/Async.h"
#include "UObject/UObjectIterator.h"
#include "IO/IoStatus.h"

#if WITH_EDITORONLY_DATA
#include "DerivedDataCache.h"
#include "DerivedDataCacheKey.h"
#include "DerivedDataCacheKeyBuilder.h"
#include "DerivedDataRequestOwner.h"
#endif

#if WITH_EDITOR
#include "Cooker/CookEvents.h"
#include "Interfaces/ITargetPlatform.h"
#include "Misc/ConfigAccessTracking.h"
#include "Misc/DataValidation.h"
#include "Engine/Texture2D.h"
#include "Hash/xxhash.h"
#include "DataDrivenShaderPlatformInfo.h"
#else
#include "Interfaces/ITargetPlatform.h"
#endif // #if WITH_EDITOR

#include "MaterialCachedData.h"
#include "StaticMeshNaniteData.h"
#include "Engine/StaticMeshBuildEditorEvents.h"
#include "Engine/StaticMeshDerivedDataEvents.h"
#include "Engine/StaticMeshSocket.h"
#include "MaterialDomain.h"
#include "ProfilingDebugging/CookStats.h"
#include "Logging/MessageLog.h"
#include "Logging/StructuredLog.h"
#include "Misc/AxisDisplayInfo.h"
#include "Misc/UObjectToken.h"
#include "Streaming/StaticMeshUpdate.h"
#include "ProfilingDebugging/IoStoreTrace.h"
#include "Materials/MaterialInstance.h"

#if WITH_EDITOR
#include "StaticMeshBuild/IStaticMeshBuildHost.h"
#endif

#if WITH_EDITORONLY_DATA
#include "Materials/Material.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(StaticMesh)

#define LOCTEXT_NAMESPACE "StaticMesh"

DECLARE_MEMORY_STAT( TEXT( "StaticMesh Total Memory" ), STAT_StaticMeshTotalMemory2, STATGROUP_MemoryStaticMesh );

DECLARE_MEMORY_STAT( TEXT( "StaticMesh Total Memory" ), STAT_StaticMeshTotalMemory, STATGROUP_Memory );


DECLARE_FLOAT_ACCUMULATOR_STAT(TEXT("UStaticMesh::Serialize"), STAT_StaticMesh_SerializeFull, STATGROUP_LoadTime);
DECLARE_FLOAT_ACCUMULATOR_STAT(TEXT("UStaticMesh_SerializeParent"), STAT_StaticMesh_SerializeParent, STATGROUP_LoadTime);
DECLARE_FLOAT_ACCUMULATOR_STAT(TEXT("UStaticMesh_RenderDataLoad"), STAT_StaticMesh_RenderData, STATGROUP_LoadTime);
DECLARE_FLOAT_ACCUMULATOR_STAT(TEXT("UStaticMesh_RenderDataFixup"), STAT_StaticMesh_RenderDataFixup, STATGROUP_LoadTime);

static TAutoConsoleVariable<int32> CVarForceEnableNaniteMeshes(
	TEXT("r.Nanite.ForceEnableMeshes"),
	0,
	TEXT("Force enables all meshes to also build Nanite data, regardless of the enabled flag on the asset."),
	ECVF_ReadOnly | ECVF_RenderThreadSafe);

static TAutoConsoleVariable<bool> CVarStaticMeshDefaultMeshPaintTextureSupport(
	TEXT("r.StaticMesh.DefaultMeshPaintTextureSupport"),
	true,
	TEXT("Default setting for whether static mesh assets support mesh paint textures."),
	ECVF_Default);

#if WITH_EDITOR

bool UE::StaticMesh::Private::ShouldStripNaniteFallbackMesh(const ITargetPlatform* TargetPlatform, const UStaticMesh* StaticMesh)
{
	return DoesTargetPlatformSupportNanite(TargetPlatform)
		&& TargetPlatform->ShouldStripNaniteFallbackMeshes()
		&& StaticMesh->GetNaniteSettings().GenerateFallback != ENaniteGenerateFallback::Enabled
		&& StaticMesh->HasValidNaniteData()
		&& !StaticMesh->bAllowCPUAccess
		&& !TargetPlatform->HasEditorOnlyData();
}

static void FillMaterialName(const TArray<FStaticMaterial>& StaticMaterials, TMap<int32, FName>& OutMaterialMap)
{
	OutMaterialMap.Empty(StaticMaterials.Num());

	for (int32 MaterialIndex = 0; MaterialIndex < StaticMaterials.Num(); ++MaterialIndex)
	{
		FName MaterialName = StaticMaterials[MaterialIndex].ImportedMaterialSlotName;
		if (MaterialName == NAME_None)
		{
			MaterialName = *(TEXT("MaterialSlot_") + FString::FromInt(MaterialIndex));
		}
		OutMaterialMap.Add(MaterialIndex, MaterialName);
	}
}

#endif // WITH_EDITOR


/*-----------------------------------------------------------------------------
	FStaticMeshAsyncBuildWorker
-----------------------------------------------------------------------------*/

#if WITH_EDITOR

void FStaticMeshAsyncBuildWorker::DoWork()
{
	FStaticMeshAsyncBuildScope AsyncBuildScope(StaticMesh);
	UE_LOG_CONTEXT("StaticMesh", FSoftObjectPath(StaticMesh));

	if (PostLoadContext.IsValid())
	{
		UE::Tasks::FCancellationTokenScope CancellationScope(PostLoadContext->CancellationToken);
		StaticMesh->ExecutePostLoadInternal(*PostLoadContext);
	}

	if (BuildContext.IsValid())
	{
		UE::Tasks::FCancellationTokenScope CancellationScope(BuildContext->CancellationToken);
		BuildContext->bHasRenderDataChanged = StaticMesh->ExecuteBuildInternal(BuildContext->BuildParameters);
	}
}

void FStaticMeshAsyncBuildWorker::MarkAsCanceled()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FStaticMeshAsyncBuildWorker::MarkAsCanceled);
	if (PostLoadContext)
	{
		IStaticMeshBuildHost::Get().MarkAsCanceled(PostLoadContext->CancellationToken);
	}
	if (BuildContext)
	{
		IStaticMeshBuildHost::Get().MarkAsCanceled(BuildContext->CancellationToken);
	}
}

FStaticMeshAsyncBuildScope::FStaticMeshAsyncBuildScope(const UStaticMesh* StaticMesh)
{
	PreviousScope = StaticMeshBeingAsyncCompiled;
	StaticMeshBeingAsyncCompiled = StaticMesh;
}

FStaticMeshAsyncBuildScope::~FStaticMeshAsyncBuildScope()
{
	check(StaticMeshBeingAsyncCompiled);
	StaticMeshBeingAsyncCompiled = PreviousScope;
}

bool FStaticMeshAsyncBuildScope::ShouldWaitOnLockedProperties(const UStaticMesh* StaticMesh)
{
	return StaticMeshBeingAsyncCompiled != StaticMesh;
}

#endif // #if WITH_EDITOR

void UStaticMesh::RequestUpdateCachedRenderState() const
{
#if RHI_RAYTRACING
	if (IsRayTracingAllowed() && bSupportRayTracing)
	{
		if (GetRenderData()->RayTracingProxy->bUsingRenderingLODs)
		{
			GRayTracingGeometryManager->SetRayTracingGeometryGroupCurrentFirstLODIndex(FRHICommandListImmediate::Get(), GetRenderData()->RayTracingGeometryGroupHandle, GetRenderData()->CurrentFirstLODIdx);
		}

		// TODO: this could be skipped in some cases
		// - compressed offline BLAS (since build request handle it)
		// - FStaticMeshLODResources doesn't own the ray tracing geometry
		GRayTracingGeometryManager->RequestUpdateCachedRenderState(GetRenderData()->RayTracingGeometryGroupHandle);
	}
#endif

	// TODO: Need to mark all DynamicRayTracingGeometries used in FStaticMeshSceneProxy referencing this StaticMesh as either invalid or request a recreation (UE-139474)
}

#if WITH_EDITOR

float UStaticMesh::ComputeLODScreenSize(int32 LODIndex, float PreviousLODScreenSize /*= -1.0f*/)
{
	using namespace UE::StaticMesh::Private;

	if (PreviousLODScreenSize < 0.0f)
	{
		// Provides a good upper bound
		PreviousLODScreenSize = Constants::LOD0ScreenSize;
	}

	if (LODIndex <= 0)
	{
		return Constants::LOD0ScreenSize;
	}

	const float AutoDisplayFactor = FMath::Pow(Constants::AutoComputeLODPowerBase, LODIndex);
	// Make sure this fits in with the previous LOD
	return FMath::Clamp(AutoDisplayFactor, 0.0f, PreviousLODScreenSize - Constants::Tolerance);
}

#endif // #if WITH_EDITOR

/*-----------------------------------------------------------------------------
UStaticMesh
-----------------------------------------------------------------------------*/

#if WITH_EDITORONLY_DATA
const float UStaticMesh::MinimumAutoLODPixelError = UE_SMALL_NUMBER;
#endif	//#if WITH_EDITORONLY_DATA

UStaticMesh::UStaticMesh(const FObjectInitializer& ObjectInitializer)
	: UStreamableRenderAsset(ObjectInitializer)
#if WITH_EDITOR
	, LockedProperties((uint32)EStaticMeshAsyncProperties::None)
#endif
{
	ElementToIgnoreForTexFactor = -1;
	bHasNavigationData=true;
#if WITH_EDITORONLY_DATA
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	bAutoComputeLODScreenSize=true;
	ImportVersion = EImportStaticMeshVersion::BeforeImportStaticMeshVersionWasAdded;
	NumStreamedLODs.Default = -1;
	SetLegacyTangentScaling(false);
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
#endif // #if WITH_EDITORONLY_DATA
	SetMinLOD(0);

	bDoFastBuild = false;
	bSupportUniformlyDistributedSampling = false;

	bSupportRayTracing = true;

	bRenderingResourcesInitialized = false;
#if WITH_EDITOR
	BuildCacheAutomationTestGuid.Invalidate();
#endif
	SetQualityLevelMinLOD(0);
	MinQualityLevelLOD.SetQualityLevelCVarForCooking(UE::StaticMesh::FStaticMeshMinLODSettings::MinLodQualityLevelCVarName, UE::StaticMesh::FStaticMeshMinLODSettings::MinLodQualityLevelScalabilitySection);
}

// We don't care if the default implementation of the destructor is cleaning up 
// deprecated fields... The UObject has been properly destroyed by the garbage
// collect anyway.
PRAGMA_DISABLE_DEPRECATION_WARNINGS
UStaticMesh::~UStaticMesh()
{
	AutoRTFM::UnreachableIfClosed("Can't destruct a `UStaticMesh` within a transaction");

	// The render data dies with the member. The render resources partial freed the vertex factories it and its ray tracing proxy point to
	// when the partials were destroyed, in FinishDestroy.
}
PRAGMA_ENABLE_DEPRECATION_WARNINGS

#if WITH_EDITOR

thread_local const UStaticMesh* FStaticMeshAsyncBuildScope::StaticMeshBeingAsyncCompiled = nullptr;

void UStaticMesh::WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties AsyncProperties) const
{
	// Async static mesh builds are only supported on editor, no-op for other builds
	if (IsCompiling() && (LockedProperties & (uint32)AsyncProperties) != 0 && FStaticMeshAsyncBuildScope::ShouldWaitOnLockedProperties(this))
	{
		TRACE_CPUPROFILER_EVENT_SCOPE_TEXT(*FString::Printf(TEXT("StaticMeshCompilationStall %s"), ToString(AsyncProperties)));
		
		if (IsInGameThread())
		{
			UE_LOGF(
				LogStaticMesh,
				Verbose,
				"Accessing property %ls of the StaticMesh while it is still being built asynchronously will force it to be compiled before continuing. "
				"For better performance, consider making the caller async aware so it can wait until the static mesh is ready to access this property."
				"To better understand where those calls are coming from, you can use Editor.AsyncAssetDumpStallStacks on the console.",
				ToString(AsyncProperties)
			);

			IStaticMeshBuildHost::Get().FinishCompilation(*const_cast<UStaticMesh*>(this));
		}
		else
		{
			// Trying to access a property from another thread that cannot force finish the compilation is invalid
			ensureMsgf(
				false,
				TEXT("Accessing property %s of the StaticMesh while it is still being built asynchronously is only supported on the game-thread. "
					 "To avoid any race-condition, consider finishing the compilation before pushing tasks to other threads or making higher-level game-thread code async aware so it "
					 "schedules the task only when the static mesh's compilation is finished. If this is a blocker, you can disable async static mesh from the editor experimental settings."),
				ToString(AsyncProperties)
			);
		}
	}
}

#endif // WITH_EDITOR

#if WITH_EDITOR

bool UStaticMesh::HasAnyDependenciesCompiling() const
{
	for (const TObjectPtr<UStaticMesh>& AssemblyRef : AssemblyReferenceCache)
	{
		if (AssemblyRef && AssemblyRef->IsCompiling())
		{
			return true;
		}
	}

	return false;
}

#endif

FStaticMeshRenderData* UStaticMesh::GetRenderData()
{
	WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::RenderData);

	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	return RenderData.Get();
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

const FStaticMeshRenderData* UStaticMesh::GetRenderData() const
{
	WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::RenderData);

	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	return RenderData.Get();
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

void UStaticMesh::SetRenderData(TUniquePtr<class FStaticMeshRenderData>&& InRenderData)
{
	SetRenderDataInternal(MoveTemp(InRenderData), /*bNotifyExtension*/ true);
}

void UStaticMesh::SetRenderDataInternal(TUniquePtr<class FStaticMeshRenderData>&& InRenderData, bool bNotifyExtension)
{
	WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::RenderData);

#if WITH_EDITOR
	// Before the old render data goes: its build data may be loading Nanite streaming pages into it.
	IStaticMeshDerivedDataEvents::Get(this).ResetRunningRenderDataBuildData();
#endif

	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	if (RenderData && RenderData.Get() != InRenderData.Get())
	{
		// The old render data dies with the assignment: free the vertex factories it and its ray tracing proxy point to.
		// A mesh without the render resources partial never made any, so there is nothing to free.
		if (IStaticMeshRenderResources* RenderResources = Cast<IStaticMeshRenderResources>(this))
		{
			RenderResources->FreeVertexFactories(*RenderData);
		}
		else
		{
			checkf(RenderData->LODVertexFactories == nullptr, TEXT("'%s' has vertex factories but no render resources partial to free them."), *GetPathName());
		}
	}
#if WITH_EDITORONLY_DATA
	const bool bReplaced = RenderData.Get() != InRenderData.Get();
#endif
	RenderData = MoveTemp(InRenderData);
	PRAGMA_ENABLE_DEPRECATION_WARNINGS

#if WITH_EDITORONLY_DATA
	if (bNotifyExtension && bReplaced)
	{
		if (IStaticMeshExtension* Extension = Cast<IStaticMeshExtension>(this))
		{
			Extension->OnRenderDataReplaced();
		}
	}
#endif
}

void UStaticMesh::PostInitProperties()
{
#if WITH_EDITORONLY_DATA
	if (!HasAnyFlags(RF_ClassDefaultObject))
	{
		// Derived meshes can use or replace their import data as soon as Super returns.
		if (IStaticMeshExtension* Extension = Cast<IStaticMeshExtension>(this))
		{
			Extension->InitializeAssetImportData();
		}
	}
#endif

	Super::PostInitProperties();
}

#if WITH_EDITOR
// Meshes create their render resources at the end of PostLoad or of a build, only when the process can render.
static UE::RenderCore::FOnRenderingAvailableRegistration GStaticMeshesRenderingAvailable(ERenderingAvailablePhase::Resources, []()
{
	UE::RenderCore::RedoForAllObjects<UStaticMesh>([](UStaticMesh& Mesh)
	{
		if (Mesh.GetRenderData() && !Mesh.GetRenderData()->IsInitialized())
		{
			Mesh.InitResources();
		}
	});
});
#endif // WITH_EDITOR

/**
 * Initializes the static mesh's render resources.
 */
void UStaticMesh::InitResources()
{
	LLM_SCOPE_BYNAME(TEXT("StaticMesh/InitResources")); // This is an important test case for SCOPE_BYNAME without a matching LLM_DEFINE_TAG

	bRenderingResourcesInitialized = true;

	UpdateUVChannelData(false);

	CachedSRRState.Clear();
	if (FStaticMeshRenderData* RenderDataLocal = GetRenderData())
	{
		{
			const int32 NumLODs = GetNumLODs();
			const int32 MinFirstLOD = GetMinLODIdx(true);

			CachedSRRState.NumNonStreamingLODs = RenderDataLocal->NumInlinedLODs;
			CachedSRRState.NumNonOptionalLODs = RenderDataLocal->GetNumNonOptionalLODs();
			// Limit the number of LODs based on MinLOD value.
			CachedSRRState.MaxNumLODs = FMath::Clamp<int32>(NumLODs - MinFirstLOD, RenderDataLocal->NumInlinedLODs, NumLODs);
			CachedSRRState.AssetLODBias = MinFirstLOD;
			UpdateStreamingLODBiasModifier();
			// The optional LOD might be culled now.
			CachedSRRState.NumNonOptionalLODs = FMath::Min(CachedSRRState.NumNonOptionalLODs, CachedSRRState.MaxNumLODs);
			// Set LOD count to fit the current state.
			CachedSRRState.NumResidentLODs = NumLODs - RenderDataLocal->CurrentFirstLODIdx;
			CachedSRRState.NumRequestedLODs = CachedSRRState.NumResidentLODs;
			// Set whether the mips can be streamed.
			CachedSRRState.bSupportsStreaming = !NeverStream && CachedSRRState.NumNonStreamingLODs != CachedSRRState.MaxNumLODs;
		}

		// TODO : Update RenderData->CurrentFirstLODIdx based on whether IStreamingManager::Get().IsRenderAssetStreamingEnabled(EStreamableRenderAssetType::StaticMesh).
		// TODO : This will require to refactor code in FStaticMeshLODResources::Serialize() and UE::StaticMesh::CacheRenderData() around bBuffersInlined (in cooked).

		RenderDataLocal->InitResources(this);
		CachedSRRState.bHasPendingInitHint = true;
	}

#if (WITH_EDITOR && DO_CHECK)
	if (GetRenderData() && CachedSRRState.bSupportsStreaming && !GetOutermost()->bIsCookedForEditor)
	{
		const int32 NumLODs = GetNumLODs();
		const FStaticMeshRenderData* MeshRenderData = GetRenderData();

		for (int32 LODIdx = 0; LODIdx < NumLODs; ++LODIdx)
		{
			check(MeshRenderData->LODResources[LODIdx].bBuffersInlined || !MeshRenderData->LODEditorData[LODIdx].DerivedDataKey.IsEmpty());
		}
	}
#endif

	LinkStreaming();

#if	STATS
	// Compute size on the current thread to avoid the render thread causing a stall on accessing RenderData
	// before it is released from async duty
	const uint32 StaticMeshResourceSize = GetResourceSizeBytes(EResourceSizeMode::Exclusive);
	ENQUEUE_RENDER_COMMAND(UpdateMemoryStats)(
		[StaticMeshResourceSize](FRHICommandList& RHICmdList)
		{
			INC_DWORD_STAT_BY( STAT_StaticMeshTotalMemory, StaticMeshResourceSize );
			INC_DWORD_STAT_BY( STAT_StaticMeshTotalMemory2, StaticMeshResourceSize );
		} );
#endif // STATS
}

void UStaticMesh::GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize)
{
	Super::GetResourceSizeEx(CumulativeResourceSize);

	if (GetRenderData())
	{
		GetRenderData()->GetResourceSizeEx(CumulativeResourceSize);
	}

#if WITH_EDITOR
	// When render data for other platforms is loaded, count it too.
	IStaticMeshDerivedDataEvents::Get(this).GetCachedPlatformRenderDataResourceSizeEx(CumulativeResourceSize);
#endif
}

int32 UStaticMesh::GetNumVertices(int32 LODIndex) const
{
	int32 NumVertices = 0;
	if (GetRenderData() && GetRenderData()->LODResources.IsValidIndex(LODIndex))
	{
		NumVertices = GetRenderData()->LODResources[LODIndex].GetNumVertices();
	}
	return NumVertices;
}

int32 UStaticMesh::GetNumTriangles(int32 LODIndex) const
{
	int32 NumTriangles = 0;
	if (GetRenderData() && GetRenderData()->LODResources.IsValidIndex(LODIndex))
	{
		NumTriangles = GetRenderData()->LODResources[LODIndex].GetNumTriangles();
	}
	return NumTriangles;
}

int32 UStaticMesh::GetNumTexCoords(int32 LODIndex) const
{
	int32 NumTexCoords = 0;
	if (GetRenderData() && GetRenderData()->LODResources.IsValidIndex(LODIndex))
	{
		NumTexCoords = GetRenderData()->LODResources[LODIndex].GetNumTexCoords();
	}
	return NumTexCoords;
}

int32 UStaticMesh::GetNumNaniteVertices() const
{
	int32 NumVertices = 0;
	if (HasValidNaniteData())
	{
		const Nanite::FResources& Resources = *GetRenderData()->GetNaniteResources();
		if (Resources.RootData.Num() > 0)
		{
			NumVertices = Resources.NumInputVertices;
		}
	}
	return NumVertices;
}

int32 UStaticMesh::GetNumNaniteTriangles() const
{
	int32 NumTriangles = 0;
	if (HasValidNaniteData())
	{
		const Nanite::FResources& Resources = *GetRenderData()->GetNaniteResources();
		if (Resources.RootData.Num() > 0)
		{
			NumTriangles = Resources.NumInputTriangles;
		}
	}
	return NumTriangles;
}

int32 UStaticMesh::GetNumLODs() const
{
	int32 NumLODs = 0;
	if (GetRenderData())
	{
		NumLODs = GetRenderData()->LODResources.Num();
	}
	return NumLODs;
}

// pass false for bCheckLODForVerts for any runtime code that can handle empty LODs, for example due to them being stripped
//  as a result of minimum LOD setup on the static mesh; in cooked builds, those verts are stripped, but systems still need to
//  be able to handle these cases; to check specifically for an LOD, pass true (default arg), and an LOD index (default arg implies MinLOD)
//
bool UStaticMesh::HasValidRenderData(bool bCheckLODForVerts, int32 LODIndex) const
{
	if (GetRenderData() && GetRenderData()->LODResources.Num() && GetRenderData()->LODResources.GetData())
	{
		if (bCheckLODForVerts)
		{
			if (LODIndex == INDEX_NONE)
			{
				LODIndex = FMath::Clamp<int32>(GetMinLODIdx(), 0, GetRenderData()->LODResources.Num() - 1);
			}

			return (GetRenderData()->LODResources[LODIndex].VertexBuffers.StaticMeshVertexBuffer.GetNumVertices() > 0);
		}
		else
		{
			return true;
		}
	}
	return false;
}

bool UStaticMesh::HasValidNaniteData() const
{
	if (const FStaticMeshRenderData* SMRenderData = GetRenderData())
	{
		return SMRenderData->HasValidNaniteData();
	}

	return false;
}

bool UStaticMesh::HasNaniteFallbackMesh(EShaderPlatform ShaderPlatform) const
{	
	if (const FStaticMeshRenderData* SMRenderData = GetRenderData())
	{
#if WITH_EDITOR
		return IStaticMeshBuildEditorEvents::Get(this).HasNaniteFallbackMesh(*SMRenderData, ShaderPlatform);
#else
		return SMRenderData->HasNaniteFallbackMesh(ShaderPlatform);
#endif
	}

	return false;
}

FBoxSphereBounds UStaticMesh::GetBounds() const
{
	return GetExtendedBounds();
}

FBox UStaticMesh::GetBoundingBox() const
{
	return GetExtendedBounds().GetBox();
}

int32 UStaticMesh::GetNumSections(int32 InLOD) const
{
	int32 NumSections = 0;
	if (GetRenderData() && GetRenderData()->LODResources.IsValidIndex(InLOD))
	{
		const FStaticMeshLODResources& LOD = GetRenderData()->LODResources[InLOD];
		NumSections = LOD.Sections.Num();
	}
	return NumSections;
}

void UStaticMesh::UpdateUVChannelData(bool bRebuildAll)
{
#if WITH_EDITORONLY_DATA
	TRACE_CPUPROFILER_EVENT_SCOPE(UStaticMesh::UpdateUVChannelData);

#if WITH_EDITOR
	// Without a build partial, the running render data can be empty while the cook builds the render data of its platforms.
	// It would give densities of zero that count as valid.
	if (GetRenderData() && GetRenderData()->LODResources.IsEmpty() && !Cast<IStaticMeshBuildEditorEvents>(this))
	{
		return;
	}
#endif

	// Once cooked, the data required to compute the scales will not be CPU accessible.
	if (FPlatformProperties::HasEditorOnlyData() && GetRenderData())
	{
		bool bDensityChanged = false;

		for (int32 MaterialIndex = 0; MaterialIndex < GetStaticMaterials().Num(); ++MaterialIndex)
		{
			FMeshUVChannelInfo& UVChannelData = GetStaticMaterials()[MaterialIndex].UVChannelData;

			// Skip it if we want to keep it.
			if (UVChannelData.IsInitialized() && (!bRebuildAll || UVChannelData.bOverrideDensities))
			{
				continue;
			}

			float WeightedUVDensities[TEXSTREAM_MAX_NUM_UVCHANNELS] = {0, 0, 0, 0};
			float Weights[TEXSTREAM_MAX_NUM_UVCHANNELS] = {0, 0, 0, 0};

			// Parse all LOD-SECTION using this material index.
			for (const FStaticMeshLODResources& LODModel : GetRenderData()->LODResources)
			{
				const int32 NumTexCoords = FMath::Min<int32>(LODModel.GetNumTexCoords(), TEXSTREAM_MAX_NUM_UVCHANNELS);
				for (const FStaticMeshSection& SectionInfo : LODModel.Sections)
				{
					if (SectionInfo.MaterialIndex == MaterialIndex)
					{
						for (int32 UVIndex = 0; UVIndex < NumTexCoords; ++UVIndex)
						{
							WeightedUVDensities[UVIndex] += SectionInfo.UVDensities[UVIndex] * SectionInfo.Weights[UVIndex];
							Weights[UVIndex] += SectionInfo.Weights[UVIndex];
						}

						// If anything needs to be updated, also update the lightmap densities.
						bDensityChanged = true;
					}
				}
			}

			UVChannelData.bInitialized = true;
			UVChannelData.bOverrideDensities = false;
			for (int32 UVIndex = 0; UVIndex < TEXSTREAM_MAX_NUM_UVCHANNELS; ++UVIndex)
			{
				UVChannelData.LocalUVDensities[UVIndex] = (Weights[UVIndex] > UE_SMALL_NUMBER) ? (WeightedUVDensities[UVIndex] / Weights[UVIndex]) : 0;
			}
		}

		if (bDensityChanged || bRebuildAll)
		{
			if (IStaticMeshExtension* Extension = Cast<IStaticMeshExtension>(this))
			{
				Extension->OnUVChannelDataUpdated();
			}
		}

		// Update the data for the renderthread debug viewmodes
		GetRenderData()->SyncUVChannelData(GetStaticMaterials());
	}
#endif
}

#if WITH_EDITORONLY_DATA
static void AccumulateBounds(FBox& Bounds, const FStaticMeshLODResources& LODModel, const FStaticMeshSection& SectionInfo, const FTransform& Transform)
{
	const int32 FirstIndex = SectionInfo.FirstIndex;
	const int32 LastIndex = FirstIndex + SectionInfo.NumTriangles * 3;
	const int32 NumIndices = LODModel.IndexBuffer.GetNumIndices();

	if (LastIndex < NumIndices)
	{
		const FIndexArrayView IndexBuffer = LODModel.IndexBuffer.GetArrayView();
		for (int32 Index = FirstIndex; Index < LastIndex; ++Index)
		{
			Bounds += Transform.TransformPosition(FVector(LODModel.VertexBuffers.PositionVertexBuffer.VertexPosition(IndexBuffer[Index])));
		}
	}
}
#endif

FBox UStaticMesh::GetMaterialBox(int32 MaterialIndex, const FTransform& Transform) const
{
	FBox MaterialBounds(ForceInit);

#if WITH_EDITORONLY_DATA
	// Once cooked, the data requires to compute the scales will not be CPU accessible.
	if (FPlatformProperties::HasEditorOnlyData() && GetRenderData())
	{
		for (const FStaticMeshLODResources& LODModel : GetRenderData()->LODResources)
		{
			for (const FStaticMeshSection& SectionInfo : LODModel.Sections)
			{
				if (SectionInfo.MaterialIndex != MaterialIndex)
					continue;

				AccumulateBounds(MaterialBounds, LODModel, SectionInfo, Transform);
			}
		}
	}
#endif

	if (!MaterialBounds.IsValid)
	{
		// Fallback back using the full bounds.
		MaterialBounds = GetBoundingBox().TransformBy(Transform);
	}

	return MaterialBounds;
}

const FMeshUVChannelInfo* UStaticMesh::GetUVChannelData(int32 MaterialIndex) const
{
	if (GetStaticMaterials().IsValidIndex(MaterialIndex))
	{
		ensure(GetStaticMaterials()[MaterialIndex].UVChannelData.bInitialized);
		return &GetStaticMaterials()[MaterialIndex].UVChannelData;
	}

	return nullptr;
}

/**
 * Releases the static mesh's render resources.
 */
void UStaticMesh::ReleaseResources()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UStaticMesh::ReleaseResources);
#if STATS
	uint32 StaticMeshResourceSize = GetResourceSizeBytes(EResourceSizeMode::Exclusive);
	DEC_DWORD_STAT_BY( STAT_StaticMeshTotalMemory, StaticMeshResourceSize );
	DEC_DWORD_STAT_BY( STAT_StaticMeshTotalMemory2, StaticMeshResourceSize );
#endif

	if (GetRenderData())
	{
		GetRenderData()->ReleaseResources(this);

		// insert a fence to signal when these commands completed
		ReleaseResourcesFence.BeginFence();
	}

	bRenderingResourcesInitialized = false;
}

#if WITH_EDITOR
void UStaticMesh::PreEditChange(FProperty* PropertyAboutToChange)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UStaticMesh::PreEditChange);

	if (bIsInPostEditChange)
	{
		//Ignore re-entrant PostEditChange calls
		return;
	}

	// The partials stall for the async build before Super's Modify records the mesh
	UE::CoreUObject::Partials::PreEditChange(*StaticClass(), *this, PropertyAboutToChange);

	Super::PreEditChange(PropertyAboutToChange);
}

void UStaticMesh::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UStaticMesh::PostEditChangeProperty);

	if (bIsInPostEditChange)
	{
		//Ignore re-entrant PostEditChange calls
		return;
	}
	TGuardValue<bool> PostEditChangeGuard(bIsInPostEditChange, true);

	// The partials apply the change and rebuild the mesh
	UE::CoreUObject::Partials::PostEditChangeProperty(*StaticClass(), *this, PropertyChangedEvent);

	for (UAssetUserData* Datum : AssetUserData)
	{
		if (Datum != nullptr)
		{
			Datum->PostEditChangeOwner(PropertyChangedEvent);
		}
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);

	OnMeshChanged.Broadcast();
}

void UStaticMesh::PostEditUndo()
{
	// The super will cause a Build() via PostEditChangeProperty().
	Super::PostEditUndo();
}


#if WITH_EDITOR
EDataValidationResult UStaticMesh::IsDataValid(FDataValidationContext& Context) const
{
	EDataValidationResult ValidationResult = Super::IsDataValid(Context);

	// The editor-data partial validates the source models
	ValidationResult = CombineDataValidationResults(ValidationResult, UE::CoreUObject::Partials::IsDataValid(*StaticClass(), *this, Context));

	{
		// check the MinLOD values are all within range
		FPerQualityLevelInt QualityLocalMinLOD;
		FPerPlatformInt LocalMinLOD;
		int32 MinAvailableLOD = INDEX_NONE;
		TArray<TPair<int32, FName>> InvalidMinLODs;
		CheckForValidMinLODs(QualityLocalMinLOD, LocalMinLOD, MinAvailableLOD, InvalidMinLODs);
		if (InvalidMinLODs.Num() > 0)
		{
			for (const TPair<int32, FName>& InvalidMinLOD : InvalidMinLODs)
			{
				const int32 LODIdx = InvalidMinLOD.Key;
				const FName OverrideName = InvalidMinLOD.Value;

				FFormatNamedArguments Arguments;
				Arguments.Add(TEXT("MinLOD"), FText::AsNumber(LODIdx));
				Arguments.Add(TEXT("MinAvailLOD"), FText::AsNumber(MinAvailableLOD));
				Arguments.Add(TEXT("OverrideName"), FText::FromName(OverrideName));

				if (OverrideName.IsNone())
				{
					Context.AddWarning(FText::Format(LOCTEXT("LoadError_BadMinLOD", "Min LOD value of {MinLOD} is out of range 0..{MinAvailLOD}."), Arguments));
				}
				else
				{
					Context.AddWarning(FText::Format(LOCTEXT("LoadError_BadMinLODWithOverride", "Min LOD override of {MinLOD} for {OverrideName} is out of range 0..{MinAvailLOD}."), Arguments));
				}
			}
			// Validation should not fail here, since MinLOD gets fixed up when the asset is loaded
		}
	}

	return ValidationResult;
}
#endif


FMeshSectionInfoMap& UStaticMesh::GetSectionInfoMap()
{
	WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::SectionInfoMap);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	return SectionInfoMap; 
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

const FMeshSectionInfoMap& UStaticMesh::GetSectionInfoMap() const
{
	WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::SectionInfoMap);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	return SectionInfoMap; 
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

FMeshSectionInfoMap& UStaticMesh::GetOriginalSectionInfoMap()
{
	WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::OriginalSectionInfoMap);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	return OriginalSectionInfoMap; 
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

const FMeshSectionInfoMap& UStaticMesh::GetOriginalSectionInfoMap() const
{ 
	WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::OriginalSectionInfoMap);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	return OriginalSectionInfoMap; 
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

bool UStaticMesh::TryCancelAsyncTasks()
{
	// We can't cancel async tasks from within a transaction.
	if (AutoRTFM::IsClosed())
	{
		return false;
	}

	if (AsyncTask)
	{
		if (AsyncTask->IsIdle() || AsyncTask->IsDone() || AsyncTask->Cancel())
		{
			AsyncTask.Reset();
			ReleaseAsyncProperty();
		}
	}

	return AsyncTask == nullptr;
}

#endif // WITH_EDITOR

void UStaticMesh::BeginDestroy()
{
#if WITH_EDITORONLY_DATA
	ClearCachedNaniteAssemblyReferences();
#endif

	Super::BeginDestroy();

	if (!HasPendingInitOrStreaming() && bRenderingResourcesInitialized)
	{
		ReleaseResources();
	}
}

bool UStaticMesh::IsReadyForFinishDestroy()
{
	// The partials cancel the async build and drop its data before the render data is freed with the mesh
	if (!UE::CoreUObject::Partials::IsReadyForFinishDestroy(*StaticClass(), *this))
	{
		return false;
	}

	// Tick base class to make progress on the streaming before calling HasPendingInitOrStreaming().
	if (!Super::IsReadyForFinishDestroy())
	{
		return false;
	}

	// Match BeginDestroy() by checking for HasPendingInitOrStreaming().
	if (HasPendingInitOrStreaming())
	{
		return false;
	}
	if (bRenderingResourcesInitialized)
	{
		ReleaseResources();
	}
	return ReleaseResourcesFence.IsFenceComplete();
}

int32 UStaticMesh::GetNumSectionsWithCollision() const
{
#if WITH_EDITOR
	int32 NumSectionsWithCollision = 0;

	if (GetRenderData() && GetRenderData()->LODResources.Num() > 0)
	{
		// Find how many sections have collision enabled
		const int32 UseLODIndex = FMath::Clamp(LODForCollision, 0, GetRenderData()->LODResources.Num() - 1);
		const FStaticMeshLODResources& CollisionLOD = GetRenderData()->LODResources[UseLODIndex];
		for (int32 SectionIndex = 0; SectionIndex < CollisionLOD.Sections.Num(); ++SectionIndex)
		{
			if (GetSectionInfoMap().Get(UseLODIndex, SectionIndex).bEnableCollision)
			{
				NumSectionsWithCollision++;
			}
		}
	}

	return NumSectionsWithCollision;
#else
	return 0;
#endif
}

void UStaticMesh::GetAssetRegistryTags(FAssetRegistryTagsContext Context) const
{
#if WITH_EDITORONLY_DATA
	Context.AddTag(FAssetRegistryTag("NaniteEnabled", IsNaniteEnabled() ? TEXT("True") : TEXT("False"), FAssetRegistryTag::TT_Alphabetical));
	Context.AddTag(FAssetRegistryTag("NaniteFallbackPercent", FString::Printf(TEXT("%.1f"), GetNaniteSettings().FallbackPercentTriangles * 100.0f), FAssetRegistryTag::TT_Numerical));

	if (const IStaticMeshExtension* Extension = Cast<IStaticMeshExtension>(this))
	{
		Extension->GetCompileIndependentAssetRegistryTags(Context);
	}
#endif

	// Avoid accessing properties being compiled, this function will get called again after compilation is finished.
	if (IsCompiling())
	{
		return;
	}

	int32 NumTriangles = 0;
	int32 NumVertices = 0;
	int32 NumUVChannels = 0;
	int32 NumLODs = 0;

	if (GetRenderData() && GetRenderData()->LODResources.Num() > 0)
	{
		const FStaticMeshLODResources& LOD = GetRenderData()->LODResources[0];
		NumTriangles = LOD.IndexBuffer.GetNumIndices() / 3;
		NumVertices = LOD.VertexBuffers.StaticMeshVertexBuffer.GetNumVertices();
		NumUVChannels = LOD.VertexBuffers.StaticMeshVertexBuffer.GetNumTexCoords();
		NumLODs = GetRenderData()->LODResources.Num();
	}

	int32 NumSectionsWithCollision = GetNumSectionsWithCollision();

	FBoxSphereBounds Bounds(ForceInit);
	if (GetRenderData())
	{
		Bounds = GetRenderData()->Bounds;
	}
	const FString ApproxSizeStr = AxisDisplayInfo::FormatSpatialExtent(Bounds.BoxExtent * 2.0f);

	int32 NumNaniteTriangles = GetNumNaniteTriangles();
	int32 NumNaniteVertices = GetNumNaniteVertices();

	Context.AddTag(FAssetRegistryTag("NaniteTriangles", FString::FromInt(NumNaniteTriangles), FAssetRegistryTag::TT_Numerical));
	Context.AddTag(FAssetRegistryTag("NaniteVertices", FString::FromInt(NumNaniteVertices), FAssetRegistryTag::TT_Numerical));
	Context.AddTag(FAssetRegistryTag("Triangles", FString::FromInt(NumTriangles), FAssetRegistryTag::TT_Numerical) );
	Context.AddTag(FAssetRegistryTag("Vertices", FString::FromInt(NumVertices), FAssetRegistryTag::TT_Numerical) );
	Context.AddTag(FAssetRegistryTag("UVChannels", FString::FromInt(NumUVChannels), FAssetRegistryTag::TT_Numerical) );
	Context.AddTag(FAssetRegistryTag("Materials", FString::FromInt(GetStaticMaterials().Num()), FAssetRegistryTag::TT_Numerical) );
	Context.AddTag(FAssetRegistryTag(GetStaticMaterialsName(), ExportStaticMaterialsInfo(), FAssetRegistryTag::TT_Numerical));
	Context.AddTag(FAssetRegistryTag("ApproxSize", ApproxSizeStr, FAssetRegistryTag::TT_Dimensional) );
	Context.AddTag(FAssetRegistryTag("LODs", FString::FromInt(NumLODs), FAssetRegistryTag::TT_Numerical));
	Context.AddTag(FAssetRegistryTag("MinLOD", GetMinLOD().ToString(), FAssetRegistryTag::TT_Alphabetical));
	Context.AddTag(FAssetRegistryTag("QualityLevelMinLOD", GetQualityLevelMinLOD().ToString(), FAssetRegistryTag::TT_Alphabetical));
	Context.AddTag(FAssetRegistryTag("SectionsWithCollision", FString::FromInt(NumSectionsWithCollision), FAssetRegistryTag::TT_Numerical));

	// The partials add the hi-res mesh, build memory, collision, distance field and compressed size tags
	UE::CoreUObject::Partials::GetAssetRegistryTags(*StaticClass(), *this, Context);

#if WITH_EDITORONLY_DATA
	// Allow asset user data to output tags
	for (const UAssetUserData* AssetUserDataItem : *GetAssetUserDataArray())
	{
		if (AssetUserDataItem)
		{
			AssetUserDataItem->GetAssetRegistryTags(Context);
		}
	}
#endif

	Super::GetAssetRegistryTags(Context);
}

#if WITH_EDITOR
void UStaticMesh::GetAssetRegistryTagMetadata(TMap<FName, FAssetRegistryTagMetadata>& OutMetadata) const
{
	Super::GetAssetRegistryTagMetadata(OutMetadata);

	OutMetadata.Add("NaniteEnabled",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("UStaticMesh", "NaniteEnabled_Label", "Nanite Enabled"))
		);

	OutMetadata.Add("NaniteFallbackPercent",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("UStaticMesh", "NaniteFallbackPercent_Label", "Nanite Fallback Percent"))
		);
	
	OutMetadata.Add("NaniteTriangles",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("UStaticMesh", "NaniteTriangles_Label", "Nanite Triangles"))
		);

	OutMetadata.Add("NaniteVertices",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("UStaticMesh", "NaniteVertices_Label", "Nanite Vertices"))
		);
	
	OutMetadata.Add("Triangles",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("UStaticMesh", "Triangles_Label", "Triangles"))
		);

	OutMetadata.Add("Vertices",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("UStaticMesh", "Vertices_Label", "Vertices"))
		);

	OutMetadata.Add("UVChannels",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("UStaticMesh", "UVChannels_Label", "UV Channels"))
		);

	OutMetadata.Add("Materials",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("UStaticMesh", "Materials_Label", "Materials"))
		);
	
	OutMetadata.Add(GetStaticMaterialsName(),
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("UStaticMesh", "StaticMaterials_Label", "Static Materials"))
		);

	OutMetadata.Add("ApproxSize",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("UStaticMesh", "ApproxSize_Label", "Approximate Size"))
		);

	OutMetadata.Add("CollisionPrims",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("UStaticMesh", "CollisionPrims_Label", "Collision Primitives"))
			.SetTooltip(NSLOCTEXT("UStaticMesh", "CollisionPrims_Tooltip", "The number of collision primitives in the static mesh"))
			.SetImportantValue(TEXT("0"))
		);

	OutMetadata.Add("LODs",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("UStaticMesh", "LODs_Label", "LODs"))
		);

	OutMetadata.Add("MinLOD",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("UStaticMesh", "MinLOD_Label", "Min LOD"))
		);

	OutMetadata.Add("QualityLevelMinLOD",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("UStaticMesh", "QualityLevelMinLOD_Label", "Quality Level Min LOD"))
		);

	OutMetadata.Add("SectionsWithCollision",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("UStaticMesh", "SectionsWithCollision_Label", "Sections With Collision"))
		);

	OutMetadata.Add("DefaultCollision",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("UStaticMesh", "DefaultCollision_Label", "Default Collision"))
		);

	OutMetadata.Add("CollisionComplexity",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("UStaticMesh", "CollisionComplexity_Label", "Collision Complexity"))
		);

	OutMetadata.Add("DistanceFieldSize",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("UStaticMesh", "DistanceFieldSize_Label", "Distance Field Size"))
		);

	OutMetadata.Add("EstTotalCompressedSize",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("UStaticMesh", "EstTotalCompressedSize_Label", "Estimated Total Compressed Size"))
		);

	OutMetadata.Add("EstNaniteCompressedSize",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("UStaticMesh", "EstNaniteCompressedSize_Label", "Estimated Nanite Compressed Size"))
		);

	OutMetadata.Add("HasHiResMesh",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("UStaticMesh", "HasHiResMesh_Label", "Has HiRes Mesh"))
		);

	OutMetadata.Add("PhysicsSize",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("UStaticMesh", "PhysicsSize_Label", "Physics Size"))
		);

	OutMetadata.Add("BuildRequiredMemoryEstimate",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("UStaticMesh", "BuildRequiredMemoryEstimate_Label", "Build Required Memory Estimate"))
		);
}
#endif


/*------------------------------------------------------------------------------
	FStaticMeshSourceModel
------------------------------------------------------------------------------*/


/*------------------------------------------------------------------------------
	FMeshSectionInfoMap
------------------------------------------------------------------------------*/

#if WITH_EDITORONLY_DATA
	
bool operator==(const FMeshSectionInfo& A, const FMeshSectionInfo& B)
{
	return A.MaterialIndex == B.MaterialIndex
		&& A.bCastShadow == B.bCastShadow
		&& A.bEnableCollision == B.bEnableCollision;
}

bool operator!=(const FMeshSectionInfo& A, const FMeshSectionInfo& B)
{
	return !(A == B);
}
	
static uint32 GetMeshMaterialKey(int32 LODIndex, int32 SectionIndex)
{
	return ((LODIndex & 0xffff) << 16) | (SectionIndex & 0xffff);
}

void FMeshSectionInfoMap::Clear()
{
	Map.Empty();
}

int32 FMeshSectionInfoMap::GetSectionNumber(int32 LODIndex) const
{
	int32 SectionCount = 0;
	for (auto kvp : Map)
	{
		if (((kvp.Key & 0xffff0000) >> 16) == LODIndex)
		{
			SectionCount++;
		}
	}
	return SectionCount;
}

bool FMeshSectionInfoMap::IsValidSection(int32 LODIndex, int32 SectionIndex) const
{
	uint32 Key = GetMeshMaterialKey(LODIndex, SectionIndex);
	return (Map.Find(Key) != nullptr);
}

FMeshSectionInfo FMeshSectionInfoMap::Get(int32 LODIndex, int32 SectionIndex) const
{
	uint32 Key = GetMeshMaterialKey(LODIndex, SectionIndex);
	const FMeshSectionInfo* InfoPtr = Map.Find(Key);
	if (InfoPtr == NULL)
	{
		Key = GetMeshMaterialKey(0, SectionIndex);
		InfoPtr = Map.Find(Key);
	}
	if (InfoPtr != NULL)
	{
		return *InfoPtr;
	}
	return FMeshSectionInfo(SectionIndex);
}

void FMeshSectionInfoMap::Set(int32 LODIndex, int32 SectionIndex, FMeshSectionInfo Info)
{
	uint32 Key = GetMeshMaterialKey(LODIndex, SectionIndex);
	Map.Add(Key, Info);
}

void FMeshSectionInfoMap::Remove(int32 LODIndex, int32 SectionIndex)
{
	uint32 Key = GetMeshMaterialKey(LODIndex, SectionIndex);
	Map.Remove(Key);
}

void FMeshSectionInfoMap::CopyFrom(const FMeshSectionInfoMap& Other)
{
	for (TMap<uint32,FMeshSectionInfo>::TConstIterator It(Other.Map); It; ++It)
	{
		Map.Add(It.Key(), It.Value());
	}
}

bool FMeshSectionInfoMap::AnySectionHasCollision(int32 LodIndex) const
{
	for (TMap<uint32,FMeshSectionInfo>::TConstIterator It(Map); It; ++It)
	{
		uint32 Key = It.Key();
		int32 KeyLODIndex = (int32)(Key >> 16);
		if (KeyLODIndex == LodIndex && It.Value().bEnableCollision)
		{
			return true;
		}
	}
	return false;
}

FArchive& operator<<(FArchive& Ar, FMeshSectionInfo& Info)
{
	Ar << Info.MaterialIndex;
	Ar << Info.bEnableCollision;
	Ar << Info.bCastShadow;
	return Ar;
}

void FMeshSectionInfoMap::Serialize(FArchive& Ar)
{
	Ar.UsingCustomVersion(FReleaseObjectVersion::GUID);
	Ar.UsingCustomVersion(FEditorObjectVersion::GUID);

	if ( Ar.CustomVer(FReleaseObjectVersion::GUID) < FReleaseObjectVersion::UPropertryForMeshSectionSerialize // Release-4.15 change
		&& Ar.CustomVer(FEditorObjectVersion::GUID) < FEditorObjectVersion::UPropertryForMeshSectionSerialize) // Dev-Editor change
	{
		Ar << Map;
	}
}

#endif // #if WITH_EDITORONLY_DATA

/**
 * Registers the mesh attributes required by the mesh description for a static mesh.
 */
void UStaticMesh::RegisterMeshAttributes(FMeshDescription& MeshDescription)
{
	FStaticMeshAttributes Attributes(MeshDescription);
	Attributes.Register();
}


#if WITH_EDITOR
FStaticMeshRenderData& UStaticMesh::GetPlatformStaticMeshRenderData(UStaticMesh* Mesh, const ITargetPlatform* Platform)
{
	if (FStaticMeshRenderData* Data = IStaticMeshDerivedDataEvents::Get(Mesh).BuildPlatformRenderData(Platform))
	{
		return *Data;
	}
	FStaticMeshRenderData* RunningData = Mesh->GetRenderData();
	checkf(RunningData, TEXT("%s has no render data and no derived data partial to build it."), *Mesh->GetPathName());
	return *RunningData;
}

void UStaticMesh::WillNeverCacheCookedPlatformDataAgain()
{
}

void UStaticMesh::ClearCachedCookedPlatformData(const ITargetPlatform* TargetPlatform)
{
	UE::CoreUObject::Partials::ClearCachedCookedPlatformData(*StaticClass(), *this, TargetPlatform);
}

void UStaticMesh::ClearAllCachedCookedPlatformData()
{
	UE::CoreUObject::Partials::ClearAllCachedCookedPlatformData(*StaticClass(), *this);
}

void UStaticMesh::BeginCacheForCookedPlatformData(const ITargetPlatform* TargetPlatform)
{
}

bool UStaticMesh::IsCachedCookedPlatformDataLoaded(const ITargetPlatform* TargetPlatform)
{
	return UE::CoreUObject::Partials::IsCachedCookedPlatformDataLoaded(*StaticClass(), *this, TargetPlatform);
}

#endif // #if WITH_EDITORONLY_DATA

void UStaticMesh::CalculateExtendedBounds()
{
	FBoxSphereBounds Bounds(ForceInit);
#if WITH_EDITOR
	if (CachedMeshDescriptionBounds.IsSet())
	{
		Bounds = CachedMeshDescriptionBounds.GetValue();
	}
	else
#endif // #if WITH_EDITOR
	{
		if (GetRenderData())
		{
			Bounds = GetRenderData()->Bounds;
		}
	}

	// Only apply bound extension if necessary, as it will result in a larger bounding sphere radius than retrieved from the render data
	if (!GetNegativeBoundsExtension().IsZero() || !GetPositiveBoundsExtension().IsZero())
	{
		// Convert to Min and Max
		FVector Min = Bounds.Origin - Bounds.BoxExtent;
		FVector Max = Bounds.Origin + Bounds.BoxExtent;
		// Apply bound extensions
		Min -= GetNegativeBoundsExtension();
		Max += GetPositiveBoundsExtension();
		// Convert back to Origin, Extent and update SphereRadius
		Bounds.Origin = (Min + Max) / 2;
		Bounds.BoxExtent = (Max - Min) / 2;
		Bounds.SphereRadius = Bounds.BoxExtent.Size();
	}

	SetExtendedBounds(Bounds);
}

FName UStaticMesh::GetLODPathName(const UStaticMesh* Mesh, int32 LODIndex)
{
#if RHI_ENABLE_RESOURCE_INFO
	return FName(FString::Printf(TEXT("%s [LOD%d]"), Mesh ? *Mesh->GetPathName() : TEXT("UnknownStaticMesh"), LODIndex));
#else
	return NAME_None;
#endif
}

#if WITH_EDITORONLY_DATA
FUObjectAnnotationSparseBool UE::StaticMesh::Private::GStaticMeshesThatNeedMaterialFixup;
#endif // #if WITH_EDITORONLY_DATA

void UStaticMesh::SerializeExtension(FArchive& Ar, EStaticMeshSerializePoint Point)
{
	IStaticMeshExtension* Extension = Cast<IStaticMeshExtension>(this);
#if !WITH_ENGINE
	// Only Engine has an extension. Without it, a load drops the two object references reserved for the extension and a save writes
	// null ones. With Engine a missing extension is a bug, and dropping the references would lose them at the next save.
	if (!Extension && Point == EStaticMeshSerializePoint::Asset)
	{
		UObject* FirstReference = nullptr;
		Ar << FirstReference;
		if (Ar.UEVer() >= VER_UE4_STATIC_MESH_STORE_NAV_COLLISION)
		{
			UObject* SecondReference = nullptr;
			Ar << SecondReference;
		}
		return;
	}
#endif
	if (!Extension)
	{
		UE_LOGF(LogStaticMesh, Fatal, "%ls has no extension to serialize its data at point %d of its stream, which can be neither written nor skipped without it.", *GetPathName(), (int32)Point);
	}
	Extension->SerializeExtension(Ar, Point);
}

void UStaticMesh::SerializeAssetMembers(FArchive& Ar, const FStripDataFlags& StripFlags)
{
	SerializeExtension(Ar, EStaticMeshSerializePoint::Asset);

#if WITH_EDITORONLY_DATA
	if( !StripFlags.IsEditorDataStripped() && Ar.IsLoading() )
	{
		if ( Ar.UEVer() < VER_UE4_DEPRECATED_STATIC_MESH_THUMBNAIL_PROPERTIES_REMOVED )
		{
			FRotator DummyThumbnailAngle;
			float DummyThumbnailDistance;
			Ar << DummyThumbnailAngle;
			Ar << DummyThumbnailDistance;
		}

		if (Ar.CustomVer(FRenderingObjectVersion::GUID) < FRenderingObjectVersion::DeprecatedHighResSourceMesh)
		{
			FString Deprecated_HighResSourceMeshName;
			uint32 Deprecated_HighResSourceMeshCRC;

			Ar << Deprecated_HighResSourceMeshName;
			Ar << Deprecated_HighResSourceMeshCRC;
		}
	}
#endif // #if WITH_EDITORONLY_DATA

	FGuid LocalLightingGuid = GetLightingGuid();
	Ar << LocalLightingGuid;
	SetLightingGuid(LocalLightingGuid);
	Ar << Sockets;
}

const FGuid& UStaticMesh::GetLightingGuid() const
{
#if WITH_EDITORONLY_DATA
	WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::LightingGuid);
	return LightingGuid;
#else
	static constexpr FGuid NullGuid( 0, 0, 0, 0 );
	return NullGuid;
#endif // WITH_EDITORONLY_DATA
}

void UStaticMesh::SetLightingGuid(const FGuid& InLightingGuid)
{
#if WITH_EDITORONLY_DATA
	WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::LightingGuid);
	LightingGuid = InLightingGuid;
#endif // WITH_EDITORONLY_DATA
}

LLM_DEFINE_TAG(StaticMesh_Serialize); // This is an important test case for LLM_DEFINE_TAG

/**
 *	UStaticMesh::Serialize
 */
void UStaticMesh::Serialize(FArchive& Ar)
{
	LLM_SCOPE_BYNAME(TEXT("StaticMesh/Serialize")); // This is an important test case for SCOPE_BYNAME with a matching LLM_DEFINE_TAG

	DECLARE_SCOPE_CYCLE_COUNTER( TEXT("UStaticMesh::Serialize"), STAT_StaticMesh_Serialize, STATGROUP_LoadTime );

	TRACE_CPUPROFILER_EVENT_SCOPE(UStaticMesh::Serialize);

	SCOPE_MS_ACCUMULATOR(STAT_StaticMesh_SerializeFull);

	// Skip serialization during compilation if told to do so.
	if (IsCompiling() && Ar.ShouldSkipCompilingAssets())
	{
		return;
	}

#if WITH_EDITOR
	// Don't try to finish compilation while still in the loader as we can't possibly have our mesh being compiled if it has not been loaded yet.
	if (!IsInAsyncLoadingThread() && !IsInParallelLoadingThread())
	{
		// Since UPROPERTY are accessed directly by offset during serialization instead of using accessors, 
		// the protection put in place to automatically finish compilation if a locked property is accessed will not work. 
		// We have no choice but to force finish the compilation here to avoid potential race conditions between 
		// async compilation and the serialization.
		// Wait for dependent meshes if we're about to edit this one.
		IStaticMeshBuildHost::Get().FinishCompilation(*this, /*bIncludeDependentMeshes*/ Ar.IsLoading());
	}
#endif

	{
		SCOPE_MS_ACCUMULATOR(STAT_StaticMesh_SerializeParent);
		Super::Serialize(Ar);
	}

	Ar.UsingCustomVersion(FEditorObjectVersion::GUID);
	Ar.UsingCustomVersion(FFrameworkObjectVersion::GUID);
	Ar.UsingCustomVersion(FRenderingObjectVersion::GUID);
	Ar.UsingCustomVersion(FReleaseObjectVersion::GUID);
	Ar.UsingCustomVersion(FUE5MainStreamObjectVersion::GUID);
	Ar.UsingCustomVersion(FUE5ReleaseStreamObjectVersion::GUID);
	Ar.UsingCustomVersion(FFortniteMainBranchObjectVersion::GUID);

	FStripDataFlags StripFlags( Ar );

	bool bCooked = Ar.IsCooking();
	Ar << bCooked;

#if WITH_EDITORONLY_DATA
	if (Ar.IsLoading() && Ar.UEVer() < VER_UE4_REMOVE_ZERO_TRIANGLE_SECTIONS)
	{
		UE::StaticMesh::Private::GStaticMeshesThatNeedMaterialFixup.Set(this);
	}
#endif // #if WITH_EDITORONLY_DATA

	SerializeAssetMembers(Ar, StripFlags);

	// The source models' bulk data follows, written by the editor-data partial (FStaticMeshEditorData). It takes the strip flags from
	// the owner, which shows that it ran: a stream saved without that part couldn't be loaded.
#if WITH_EDITORONLY_DATA
	const FStripDataFlags* OuterSerializeStripFlags = SerializeStripFlags;
	SerializeStripFlags = &StripFlags;
#endif
	UE::CoreUObject::Partials::Serialize(*StaticClass(), *this, Ar);
#if WITH_EDITORONLY_DATA
	ensureMsgf(SerializeStripFlags == nullptr, TEXT("%s: the editor-data partial of UStaticMesh didn't serialize the source models"), *GetPathName());
	SerializeStripFlags = OuterSerializeStripFlags;
#endif

	// Inline the derived data for cooked builds. Never include render data when
	// counting memory as it is included by GetResourceSize.
	if (bCooked && !IsTemplate() && !Ar.IsCountingMemory())
	{	
		if (Ar.IsLoading())
		{
			SCOPE_MS_ACCUMULATOR(STAT_StaticMesh_RenderData);
			TUniquePtr<class FStaticMeshRenderData> LocalRenderData = MakeUnique<FStaticMeshRenderData>();
			LocalRenderData->Serialize(Ar, this, bCooked);
#if WITH_EDITOR
			bLoadedCookedRenderData = true;
#endif
			if (FApp::CanEverRender() || !FPlatformProperties::RequiresCookedData())	// cooked assets can be loaded also in the headless editor commandlets
			{
				// The extension's data for the render data was loaded with it: the extension isn't told of the swap, which would drop it
				SetRenderDataInternal(MoveTemp(LocalRenderData), /*bNotifyExtension*/ false);
			}
		}
#if WITH_EDITOR
		else if (Ar.IsSaving())
		{
			if (GetRenderData())
			{
				FStaticMeshRenderData& PlatformRenderData = GetPlatformStaticMeshRenderData(this, Ar.CookingTarget());
				PlatformRenderData.Serialize(Ar, this, bCooked);
			}
			else
			{
				if (!Ar.IsObjectReferenceCollector()) // The save collects the references first, then writes the mesh
				{
					UE_LOGF(LogStaticMesh, Error, "%ls can't be cooked: it has no render data, and nothing in this process builds it.", *GetPathName());
				}
				Ar.SetError();
			}
		}
#endif
	}

	if (Ar.UEVer() >= VER_UE4_SPEEDTREE_STATICMESH)
	{
		bool bHasSpeedTreeWind = SpeedTreeWind.IsValid();
		Ar << bHasSpeedTreeWind;

		if (bHasSpeedTreeWind)
		{
			if (!SpeedTreeWind.IsValid())
			{
				SpeedTreeWind = TSharedPtr<FSpeedTreeWind>(new FSpeedTreeWind);
			}

			Ar << *SpeedTreeWind;
		}
	}

#if WITH_EDITORONLY_DATA
	if (Ar.IsLoading() && Ar.CustomVer(FRenderingObjectVersion::GUID) < FRenderingObjectVersion::NaniteFallbackTarget)
	{
		if( GetNaniteSettings().FallbackRelativeError != 1.0f )
		{
			GetNaniteSettings().FallbackTarget = ENaniteFallbackTarget::RelativeError;
		}
		else if( GetNaniteSettings().FallbackPercentTriangles != 1.0f )
		{
			GetNaniteSettings().FallbackTarget = ENaniteFallbackTarget::PercentTriangles;
		}
	}

	if (Ar.CustomVer(FEditorObjectVersion::GUID) >= FEditorObjectVersion::RefactorMeshEditorMaterials)
#endif // WITH_EDITORONLY_DATA
	{
		TArray<FStaticMaterial>& StaticMaterialsArray = GetStaticMaterials();
		// Editor-only fields follow the stream's own strip flags: a package saved with editor-only properties kept but
		// editor data stripped (an automatic optional package of a cook) has none, and is loaded unfiltered.
		bool bEditorOnlyFields = false;
#if WITH_EDITORONLY_DATA
		bEditorOnlyFields = !Ar.IsFilterEditorOnly() && !StripFlags.IsEditorDataStripped();
#endif
		FStaticMaterial::SerializeArray(Ar, StaticMaterialsArray, bEditorOnlyFields);
		UpdateStaticMaterialsInfoCache(StaticMaterialsArray);
	}
#if WITH_EDITORONLY_DATA
	else if (Ar.IsLoading())
	{
		TArray<UMaterialInterface*> Unique_Materials_DEPRECATED;
		TArray<FName> MaterialSlotNames;
		TArray<FStaticMaterial>& StaticMaterialsArray = GetStaticMaterials();
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		for (UMaterialInterface *MaterialInterface : Materials_DEPRECATED)
		{
			FName MaterialSlotName = MaterialInterface != nullptr ? MaterialInterface->GetFName() : NAME_None;
			int32 NameCounter = 1;
			if (MaterialInterface)
			{
				while (MaterialSlotName != NAME_None && MaterialSlotNames.Find(MaterialSlotName) != INDEX_NONE)
				{
					FString MaterialSlotNameStr = MaterialInterface->GetName() + TEXT("_") + FString::FromInt(NameCounter);
					MaterialSlotName = FName(*MaterialSlotNameStr);
					NameCounter++;
				}
			}
			MaterialSlotNames.Add(MaterialSlotName);
			StaticMaterialsArray.Add(FStaticMaterial(MaterialInterface, MaterialSlotName));
			int32 UniqueIndex = Unique_Materials_DEPRECATED.AddUnique(MaterialInterface);
#if WITH_EDITOR
			//We must cleanup the material list since we have a new way to build static mesh
			bCleanUpRedundantMaterialPostLoad = GetStaticMaterials().Num() > 1;
#endif
		}
		UpdateStaticMaterialsInfoCache(StaticMaterialsArray);
		Materials_DEPRECATED.Empty();
		PRAGMA_ENABLE_DEPRECATION_WARNINGS

	}
#endif // WITH_EDITORONLY_DATA


#if WITH_EDITOR
	// The source models are fixed up after the materials: a SpeedTree billboard LOD takes the last one
	if (IStaticMeshEditorExtension* EditorExtension = Cast<IStaticMeshEditorExtension>(this))
	{
		EditorExtension->FixUpLoadedSourceModels(Ar, SpeedTreeWind.IsValid());
	}
#endif // WITH_EDITOR
}

bool UStaticMesh::IsPostLoadThreadSafe() const
{
	return false;
}

#if WITH_EDITOR

bool UStaticMesh::IsAsyncTaskComplete() const
{
	return AsyncTask == nullptr || AsyncTask->IsWorkDone();
}

void UStaticMesh::AcquireAsyncProperty(EStaticMeshAsyncProperties AsyncProperties)
{
	LockedProperties |= (uint32)AsyncProperties;
}

void UStaticMesh::ReleaseAsyncProperty(EStaticMeshAsyncProperties AsyncProperties)
{
	LockedProperties &= ~(uint32)AsyncProperties;
}

#endif // WITH_EDITOR

//
//	UStaticMesh::PostLoad
//
void UStaticMesh::PostLoad()
{
	LLM_SCOPE(ELLMTag::StaticMesh);
	Super::PostLoad();

#if WITH_EDITOR
	FStaticMeshAsyncBuildScope AsyncBuildScope(this);
#endif

	// Scope for the FStaticMeshPostLoadContext
	{
		TUniquePtr<FStaticMeshPostLoadContext> Context = MakeUnique<FStaticMeshPostLoadContext>();
		BeginPostLoadInternal(*Context);

	#if WITH_EDITOR
		if (!IStaticMeshBuildHost::Get().TryStartAsyncPostLoad(*this, Context))
	#endif
		{
			ExecutePostLoadInternal(*Context);
			FinishPostLoadInternal(*Context);
		}
	}
}

#if WITH_EDITORONLY_DATA
void UStaticMesh::DeclareConstructClasses(TArray<FTopLevelAssetPath>& OutConstructClasses, const UClass* SpecificSubclass)
{
	Super::DeclareConstructClasses(OutConstructClasses, SpecificSubclass);
	UE::CoreUObject::Partials::DeclareConstructClasses(*StaticClass(), OutConstructClasses, SpecificSubclass);
	OutConstructClasses.Add(FTopLevelAssetPath(TEXT("/Script/NavigationSystem.NavCollision")));
}
void UStaticMesh::AppendToClassSchema(FAppendToClassSchemaContext& Context)
{
	Super::AppendToClassSchema(Context);
	UE::CoreUObject::Partials::AppendToClassSchema(*StaticClass(), Context);

	// Packages cooked before the card stripping rule changed don't record it as a cook dependency.
	const int32 CardRepresentationForCookVersion = UE::StaticMesh::Private::StaticMeshCardRepresentationForCookVersion;
	Context.Update(&CardRepresentationForCookVersion, sizeof(CardRepresentationForCookVersion));
}
#endif

#if WITH_EDITOR
void UStaticMesh::OnCookEvent(UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& CookContext)
{
	Super::OnCookEvent(CookEvent, CookContext);
	UE::CoreUObject::Partials::OnCookEvent(*StaticClass(), *this, CookEvent, CookContext);
	if (CookEvent == UE::Cook::ECookEvent::PlatformCookDependencies && CookContext.IsCooking())
	{
		IStaticMeshBuildEditorEvents::Get(this).RecordPlatformCookDependencies(CookContext);
	}
}

bool UStaticMesh::DoesTargetPlatformUseRayTracing(const ITargetPlatform* TargetPlatform)
{
	// This is read on conditional cook paths (e.g. only on DDC misses), so letting the cook's config-access tracker
	// record the underlying config read would produce non-deterministic per-package dependencies; the dependency is
	// instead recorded explicitly for every static mesh in OnCookEvent.
	UE::ConfigAccessTracking::FIgnoreScope IgnoreConfigTrackingScope;
	return TargetPlatform && TargetPlatform->UsesRayTracing();
}
#endif

void UStaticMesh::BeginPostLoadInternal(FStaticMeshPostLoadContext& Context)
{
#if WITH_EDITOR
	TRACE_CPUPROFILER_EVENT_SCOPE(UStaticMesh::BeginPostLoadInternal);

	IStaticMeshBuildEditorEvents::Get(this).BeginPostLoad(Context);
#endif
	
#if WITH_EDITORONLY_DATA
	Context.bNeedsMeshUVDensityFix = GetLinkerCustomVersion(FRenderingObjectVersion::GUID) < FRenderingObjectVersion::FixedMeshUVDensity;

	// If any, make sure the ComplexCollisionMesh is loaded before creating the NavCollision
	if (ComplexCollisionMesh && ComplexCollisionMesh != this)
	{
		ComplexCollisionMesh->ConditionalPostLoad();
	}

	// Cache the assembly references, but don't sync on the compile, the async compiler will schedule it appropriately
	RecacheNaniteAssemblyReferences(false);
#endif //WITH_EDITORONLY_DATA
}

#if WITH_EDITOR
bool UStaticMesh::IsLoadedFromCookedPackage() const
{
	const UPackage* Package = GetOutermost();
	return bLoadedCookedRenderData || Package->bIsCookedForEditor || Package->HasAnyPackageFlags(PKG_Cooked);
}

void UStaticMesh::RebuildSectionInfoMap()
{
	// The material assignment is sourced from data that does NOT depend on the (possibly
	// derived-data-cache-fetched) render data, so built output cannot feed back into the
	// derived data key (the LOD0 section material indices are a key input via
	// BuildStaticMeshDerivedDataKeySuffix and TryMakeNaniteMeshCacheKey). Precedence:
	//   1. the persisted SectionInfoMap when its material index is still valid (keeps the
	//      user-edited per-section flags), then
	//   2. OriginalSectionInfoMap — the import-time, source-derived material assignment (material
	//      compaction at load deliberately leaves LOD0 untouched, so the LOD0 entries that feed
	//      the key are never made stale by it), then
	//   3. as a last resort for legacy assets carrying neither, the render data — which warrants
	//      a resave so the asset builds deterministically.
	auto GetOriginalSectionMaterialIndex = [this](int32 LODResourceIndex, int32 SectionIndex, int32& OutMaterialIndex) -> bool
	{
		if (GetOriginalSectionInfoMap().IsValidSection(LODResourceIndex, SectionIndex))
		{
			const int32 MaterialIndex = GetOriginalSectionInfoMap().Get(LODResourceIndex, SectionIndex).MaterialIndex;
			if (GetStaticMaterials().IsValidIndex(MaterialIndex))
			{
				OutMaterialIndex = MaterialIndex;
				return true;
			}
		}
		return false;
	};

	// A failed build leaves no LODs. Keep the persisted map in that case: clearing it here would
	// replace the section assignments and user-edited flags with nothing, and a save would persist that.
	if (GetRenderData() == nullptr || GetRenderData()->LODResources.IsEmpty())
	{
		return;
	}

	FMeshSectionInfoMap TempOldSectionInfoMap = GetSectionInfoMap();
	GetSectionInfoMap().Clear();
	bool bUsedRenderDataFallback = false;
	for (int32 LODResourceIndex = 0; LODResourceIndex < GetRenderData()->LODResources.Num(); ++LODResourceIndex)
	{
		FStaticMeshLODResources& LOD = GetRenderData()->LODResources[LODResourceIndex];
		for (int32 SectionIndex = 0; SectionIndex < LOD.Sections.Num(); ++SectionIndex)
		{
			int32 OriginalMaterialIndex = INDEX_NONE;
			const bool bHasOriginalMaterial = GetOriginalSectionMaterialIndex(LODResourceIndex, SectionIndex, OriginalMaterialIndex);

			if (TempOldSectionInfoMap.IsValidSection(LODResourceIndex, SectionIndex))
			{
				FMeshSectionInfo Info = TempOldSectionInfoMap.Get(LODResourceIndex, SectionIndex);
				if (GetStaticMaterials().IsValidIndex(Info.MaterialIndex))
				{
					//Reuse the valid persisted data (includes user-edited section flags)
					GetSectionInfoMap().Set(LODResourceIndex, SectionIndex, Info);
				}
				else if (bHasOriginalMaterial)
				{
					//The persisted material index is stale; restore it from the import-time
					//source assignment while keeping the persisted flags.
					Info.MaterialIndex = OriginalMaterialIndex;
					GetSectionInfoMap().Set(LODResourceIndex, SectionIndex, Info);
				}
				else
				{
					//Legacy fallback: neither the persisted nor the import-time material index
					//is usable, so derive from the render data (load-dependent — resave to fix).
					const int32 MaterialIndex = LOD.Sections[SectionIndex].MaterialIndex;
					if (GetStaticMaterials().IsValidIndex(MaterialIndex))
					{
						Info.MaterialIndex = MaterialIndex;
						GetSectionInfoMap().Set(LODResourceIndex, SectionIndex, Info);
						bUsedRenderDataFallback = true;
					}
				}
			}
			else if (bHasOriginalMaterial)
			{
				//No persisted entry: derive from the import-time source assignment.
				GetSectionInfoMap().Set(LODResourceIndex, SectionIndex, GetOriginalSectionInfoMap().Get(LODResourceIndex, SectionIndex));
			}
			else
			{
				//Legacy fallback: create from the render data.
				const int32 MaterialIndex = LOD.Sections[SectionIndex].MaterialIndex;
				if (GetStaticMaterials().IsValidIndex(MaterialIndex))
				{
					GetSectionInfoMap().Set(LODResourceIndex, SectionIndex, FMeshSectionInfo(MaterialIndex));
					bUsedRenderDataFallback = true;
				}
			}
			//Make sure the OriginalSectionInfoMap has some information, the post load only add missing slot, this data should be set when importing/re-importing the asset
			if (!GetOriginalSectionInfoMap().IsValidSection(LODResourceIndex, SectionIndex))
			{
				GetOriginalSectionInfoMap().Set(LODResourceIndex, SectionIndex, GetSectionInfoMap().Get(LODResourceIndex, SectionIndex));
			}
		}
	}

	if (bUsedRenderDataFallback)
	{
		//UE_LOGF(LogStaticMesh, Warning, "Mesh %ls derived section material assignments from cached render data because its source section info is incomplete. Please resave %ls so it builds deterministically.", *GetName(), *GetPathName());
	}
}
#endif // WITH_EDITOR

void UStaticMesh::ExecutePostLoadInternal(FStaticMeshPostLoadContext& Context)
{
#if WITH_EDITOR
	TRACE_CPUPROFILER_EVENT_SCOPE(UStaticMesh::ExecutePostLoadInternal)

	if (!IStaticMeshBuildEditorEvents::Get(this).ExecutePostLoad(Context))
	{
		return;
	}

	// A build partial has prepared and built the mesh in the call above
	if (!IsLoadedFromCookedPackage() && !Cast<IStaticMeshBuildEditorEvents>(this))
	{
		IStaticMeshDerivedDataEvents::Get(this).PrepareLoadedMeshForCook();
	}
#endif // #if WITH_EDITOR

#if WITH_EDITORONLY_DATA
	if (Context.bNeedsMeshUVDensityFix)
	{
		UpdateUVChannelData(true);
	}
#endif

	EnforceLightmapRestrictions();

#if WITH_EDITOR
	IStaticMeshBuildEditorEvents::Get(this).FinishExecutePostLoad(Context);
#endif // #if WITH_EDITOR
}

#if WITH_EDITOR
void UStaticMesh::CheckForValidMinLODs(FPerQualityLevelInt& QualityLocalMinLOD, FPerPlatformInt& LocalMinLOD, int32& OutMinAvailableLOD, TArray<TPair<int32, FName>>& OutInvalidMinLODs) const
{
	const FStaticMeshRenderData* LocalRenderData = GetRenderData();
	if (!LocalRenderData)
	{
		return;
	}

	OutMinAvailableLOD = FMath::Max<int32>(LocalRenderData->LODResources.Num() - 1, 0);

	auto CheckValidMinLOD = [LocalRenderData, OutMinAvailableLOD, &OutInvalidMinLODs](int32& LODIdx, FName OverrideName)
	{
		if (!LocalRenderData->LODResources.IsValidIndex(LODIdx))
		{
			OutInvalidMinLODs.Emplace(LODIdx, OverrideName);
			LODIdx = OutMinAvailableLOD;
		}
	};

	if (IsMinLodQualityLevelEnable())
	{
		QualityLocalMinLOD = GetQualityLevelMinLOD();
		CheckValidMinLOD(QualityLocalMinLOD.Default, NAME_None);

		for (TMap<int32, int32>::TIterator It(QualityLocalMinLOD.PerQuality); It; ++It)
		{
			CheckValidMinLOD(It.Value(), QualityLevelProperty::QualityLevelToFName(It.Key()));
		}
	}
	else
	{
		LocalMinLOD = GetMinLOD();
		CheckValidMinLOD(LocalMinLOD.Default, NAME_None);

		for (TMap<FName, int32>::TIterator It(LocalMinLOD.PerPlatform); It; ++It)
		{
			CheckValidMinLOD(It.Value(), It.Key());
		}
	}
}
#endif

void UStaticMesh::FinishPostLoadInternal(FStaticMeshPostLoadContext& Context)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UStaticMesh::FinishPostLoad);

	if( FApp::CanEverRender() && !HasAnyFlags(RF_ClassDefaultObject) )
	{
		// InitResources will send commands to other threads that will
		// use our RenderData, we must mark it as ready to be used since
		// we're not going to modify it anymore
		ReleaseAsyncProperty(EStaticMeshAsyncProperties::RenderData);
		InitResources();
	}
	else
	{
		// Update any missing data when cooking.
		UpdateUVChannelData(false);
#if WITH_EDITOR
		if (GetRenderData())
		{
			IStaticMeshDerivedDataEvents::Get(this).ResolveSectionInfo(*GetRenderData());
		}
#endif
		ReleaseAsyncProperty(EStaticMeshAsyncProperties::RenderData);
	}

	ReleaseAsyncProperty();
}

void UStaticMesh::BuildFromMeshDescription(const FMeshDescription& MeshDescription, FStaticMeshLODResources& LODResources)
{
	FStaticMeshConstAttributes MeshDescriptionAttributes(MeshDescription);

	// Fill vertex buffers

	int32 NumVertexInstances = MeshDescription.VertexInstances().GetArraySize();
	int32 NumTriangles = MeshDescription.Triangles().Num();

	if (NumVertexInstances == 0 || NumTriangles == 0)
	{
		return;
	}

	TArray<FStaticMeshBuildVertex> StaticMeshBuildVertices;
	StaticMeshBuildVertices.SetNum(NumVertexInstances);

	TVertexAttributesConstRef<FVector3f> VertexPositions = MeshDescriptionAttributes.GetVertexPositions();
	TVertexInstanceAttributesConstRef<FVector3f> VertexInstanceNormals = MeshDescriptionAttributes.GetVertexInstanceNormals();
	TVertexInstanceAttributesConstRef<FVector3f> VertexInstanceTangents = MeshDescriptionAttributes.GetVertexInstanceTangents();
	TVertexInstanceAttributesConstRef<float> VertexInstanceBinormalSigns = MeshDescriptionAttributes.GetVertexInstanceBinormalSigns();
	TVertexInstanceAttributesConstRef<FVector4f> VertexInstanceColors = MeshDescriptionAttributes.GetVertexInstanceColors();
	TVertexInstanceAttributesConstRef<FVector2f> VertexInstanceUVs = MeshDescriptionAttributes.GetVertexInstanceUVs();

	for (FVertexInstanceID VertexInstanceID : MeshDescription.VertexInstances().GetElementIDs())
	{
		FStaticMeshBuildVertex& StaticMeshVertex = StaticMeshBuildVertices[VertexInstanceID.GetValue()];

		StaticMeshVertex.Position = VertexPositions[MeshDescription.GetVertexInstanceVertex(VertexInstanceID)];
		StaticMeshVertex.TangentX = VertexInstanceTangents[VertexInstanceID];
		StaticMeshVertex.TangentY = FVector3f::CrossProduct(VertexInstanceNormals[VertexInstanceID], VertexInstanceTangents[VertexInstanceID]).GetSafeNormal() * VertexInstanceBinormalSigns[VertexInstanceID];
		StaticMeshVertex.TangentZ = VertexInstanceNormals[VertexInstanceID];

		for (int32 UVIndex = 0; UVIndex < VertexInstanceUVs.GetNumChannels(); ++UVIndex)
		{
			StaticMeshVertex.UVs[UVIndex] = VertexInstanceUVs.Get(VertexInstanceID, UVIndex);
		}
	}

	bool bHasVertexColors = false;
	if (VertexInstanceColors.IsValid())
	{
		for (FVertexInstanceID VertexInstanceID : MeshDescription.VertexInstances().GetElementIDs())
		{
			FStaticMeshBuildVertex& StaticMeshVertex = StaticMeshBuildVertices[VertexInstanceID.GetValue()];

			FLinearColor Color(VertexInstanceColors[VertexInstanceID]);
			if (Color != FLinearColor::White)
			{
				bHasVertexColors = true;
				StaticMeshVertex.Color = Color.ToFColor(true);
			}
			else
			{
				StaticMeshVertex.Color = FColor::White;
			}
		}
	}

	LODResources.VertexBuffers.PositionVertexBuffer.Init(StaticMeshBuildVertices);

	FStaticMeshVertexBufferFlags StaticMeshVertexBufferFlags;
	StaticMeshVertexBufferFlags.bNeedsCPUAccess = true;
	StaticMeshVertexBufferFlags.bUseBackwardsCompatibleF16TruncUVs = false;
	LODResources.VertexBuffers.StaticMeshVertexBuffer.Init(StaticMeshBuildVertices, VertexInstanceUVs.GetNumChannels(), StaticMeshVertexBufferFlags);

	LODResources.bHasColorVertexData = bHasVertexColors;
	FColorVertexBuffer& ColorVertexBuffer = LODResources.VertexBuffers.ColorVertexBuffer;
	if (bHasVertexColors)
	{
		ColorVertexBuffer.Init(StaticMeshBuildVertices);
	}
	else
	{
		ColorVertexBuffer.InitFromSingleColor(FColor::White, NumVertexInstances);
	}

	// Fill index buffer and sections array

	int32 NumPolygonGroups = MeshDescription.PolygonGroups().Num();

	TPolygonGroupAttributesConstRef<FName> MaterialSlotNames = MeshDescriptionAttributes.GetPolygonGroupMaterialSlotNames();

	TArray<uint32> IndexBuffer;
	IndexBuffer.SetNumZeroed(NumTriangles * 3);

	FStaticMeshSectionArray& Sections = LODResources.Sections;

	int32 SectionIndex = 0;
	int32 IndexBufferIndex = 0;
	EIndexBufferStride::Type IndexBufferStride = EIndexBufferStride::Force16Bit;

	for (FPolygonGroupID PolygonGroupID : MeshDescription.PolygonGroups().GetElementIDs())
	{
		// Skip empty polygon groups - we do not want to build empty sections
		if (MeshDescription.GetNumPolygonGroupPolygons(PolygonGroupID) == 0)
		{
			continue;
		}

		FStaticMeshSection& Section = Sections.AddDefaulted_GetRef();
		Section.FirstIndex = IndexBufferIndex;

		int32 TriangleCount = 0;
		uint32 MinVertexIndex = TNumericLimits<uint32>::Max();
		uint32 MaxVertexIndex = TNumericLimits<uint32>::Min();

		for (FTriangleID TriangleID : MeshDescription.GetPolygonGroupTriangles(PolygonGroupID))
		{
			for (FVertexInstanceID TriangleVertexInstanceIDs : MeshDescription.GetTriangleVertexInstances(TriangleID))
			{
				uint32 VertexIndex = static_cast<uint32>(TriangleVertexInstanceIDs.GetValue());
				MinVertexIndex = FMath::Min(MinVertexIndex, VertexIndex);
				MaxVertexIndex = FMath::Max(MaxVertexIndex, VertexIndex);
				IndexBuffer[IndexBufferIndex] = VertexIndex;
				IndexBufferIndex++;
			}

			TriangleCount++;
		}

		Section.NumTriangles = TriangleCount;
		Section.MinVertexIndex = MinVertexIndex;
		Section.MaxVertexIndex = MaxVertexIndex;

		const int32 MaterialIndex = GetStaticMaterials().IndexOfByPredicate(
			[&MaterialSlotName = MaterialSlotNames[PolygonGroupID]](const FStaticMaterial& StaticMaterial) { return StaticMaterial.MaterialSlotName == MaterialSlotName; }
		);

		Section.MaterialIndex = MaterialIndex;
		Section.bEnableCollision = true;
		Section.bCastShadow = true;

		if (MaxVertexIndex > TNumericLimits<uint16>::Max())
		{
			IndexBufferStride = EIndexBufferStride::Force32Bit;
		}

		SectionIndex++;
	}
	check(IndexBufferIndex == NumTriangles * 3);

	LODResources.IndexBuffer.SetIndices(IndexBuffer, IndexBufferStride);
	LODResources.bHasColorVertexData = true;

	const bool bDepthOnlyIndexBuffers = FStaticMeshLODResources::AreDepthOnlyIndexBuffersEnabled();
	const bool bReversedIndexBuffers = FStaticMeshLODResources::AreReversedIndexBuffersEnabled();

	// Fill depth only index buffer

	TArray<uint32> DepthOnlyIndexBuffer(IndexBuffer);
	if (bDepthOnlyIndexBuffers)
	{
		for (uint32& Index : DepthOnlyIndexBuffer)
		{
			// Compress all vertex instances into the same instance for each vertex
			Index = MeshDescription.GetVertexVertexInstanceIDs(MeshDescription.GetVertexInstanceVertex(FVertexInstanceID(Index)))[0].GetValue();
		}

		LODResources.bHasDepthOnlyIndices = true;
		LODResources.DepthOnlyIndexBuffer.SetIndices(DepthOnlyIndexBuffer, IndexBufferStride);
		LODResources.DepthOnlyNumTriangles = DepthOnlyIndexBuffer.Num() / 3;
	}

	// Fill reversed index buffer
	if (bReversedIndexBuffers)
	{
		TArray<uint32> ReversedIndexBuffer(IndexBuffer);
		for (int32 ReversedIndexBufferIndex = 0; ReversedIndexBufferIndex < IndexBuffer.Num(); ReversedIndexBufferIndex += 3)
		{
			Swap(ReversedIndexBuffer[ReversedIndexBufferIndex + 0], ReversedIndexBuffer[ReversedIndexBufferIndex + 2]);
		}

		LODResources.AdditionalIndexBuffers = new FAdditionalStaticMeshIndexBuffers();
		LODResources.bHasReversedIndices = true;
		LODResources.AdditionalIndexBuffers->ReversedIndexBuffer.SetIndices(ReversedIndexBuffer, IndexBufferStride);

		if (bDepthOnlyIndexBuffers)
		{
			// Fill reversed depth index buffer
			TArray<uint32> ReversedDepthOnlyIndexBuffer(DepthOnlyIndexBuffer);
			for (int32 ReversedIndexBufferIndex = 0; ReversedIndexBufferIndex < IndexBuffer.Num(); ReversedIndexBufferIndex += 3)
			{
				Swap(ReversedDepthOnlyIndexBuffer[ReversedIndexBufferIndex + 0], ReversedDepthOnlyIndexBuffer[ReversedIndexBufferIndex + 2]);
			}

			LODResources.bHasReversedDepthOnlyIndices = true;
			LODResources.AdditionalIndexBuffers->ReversedDepthOnlyIndexBuffer.SetIndices(ReversedDepthOnlyIndexBuffer, IndexBufferStride);
		}
	}
}

void UStaticMesh::ExportStaticMeshLOD(const FStaticMeshLODResources& InLODResources, FMeshDescription& OutMeshDescription) const
{
	const int32 NumWedges = InLODResources.IndexBuffer.GetNumIndices();
	const int32 NumVertexPositions = InLODResources.VertexBuffers.PositionVertexBuffer.GetNumVertices();
	const int32 NumFaces = NumWedges / 3;

	OutMeshDescription.Empty();

	if (NumVertexPositions <= 0 || InLODResources.VertexBuffers.StaticMeshVertexBuffer.GetNumVertices() <= 0)
	{
		return;
	}

	FStaticMeshAttributes Attributes(OutMeshDescription);
	Attributes.Register();

	TVertexAttributesRef<FVector3f> VertexPositions = Attributes.GetVertexPositions();
	TEdgeAttributesRef<bool> EdgeHardnesses = Attributes.GetEdgeHardnesses();
	TPolygonGroupAttributesRef<FName> PolygonGroupImportedMaterialSlotNames = Attributes.GetPolygonGroupMaterialSlotNames();
	TVertexInstanceAttributesRef<FVector3f> VertexInstanceNormals = Attributes.GetVertexInstanceNormals();
	TVertexInstanceAttributesRef<FVector3f> VertexInstanceTangents = Attributes.GetVertexInstanceTangents();
	TVertexInstanceAttributesRef<float> VertexInstanceBinormalSigns = Attributes.GetVertexInstanceBinormalSigns();
	TVertexInstanceAttributesRef<FVector4f> VertexInstanceColors = Attributes.GetVertexInstanceColors();
	TVertexInstanceAttributesRef<FVector2f> VertexInstanceUVs = Attributes.GetVertexInstanceUVs();

	OutMeshDescription.ReserveNewVertices(NumVertexPositions);
	OutMeshDescription.ReserveNewVertexInstances(NumWedges);
	OutMeshDescription.ReserveNewPolygons(NumFaces);
	OutMeshDescription.ReserveNewEdges(NumWedges);

	const int32 NumTexCoords = InLODResources.VertexBuffers.StaticMeshVertexBuffer.GetNumTexCoords();
	VertexInstanceUVs.SetNumChannels(NumTexCoords);

	TMap<int32, FPolygonGroupID> SectionToPolygonGroupMap;

	for (int32 SectionIndex = 0; SectionIndex < InLODResources.Sections.Num(); ++SectionIndex)
	{
		const FStaticMeshSection& Section = InLODResources.Sections[SectionIndex];

		// Skip empty sections
		if (Section.NumTriangles == 0)
		{
			continue;
		}

		FPolygonGroupID CurrentPolygonGroupID = OutMeshDescription.CreatePolygonGroup();
		SectionToPolygonGroupMap.Emplace(SectionIndex, CurrentPolygonGroupID);

		if (GetStaticMaterials().IsValidIndex(Section.MaterialIndex))
		{
			PolygonGroupImportedMaterialSlotNames[CurrentPolygonGroupID] = GetStaticMaterials()[Section.MaterialIndex].ImportedMaterialSlotName;
		}
		else
		{
			PolygonGroupImportedMaterialSlotNames[CurrentPolygonGroupID] = FName(*(TEXT("MeshMergeMaterial_") + FString::FromInt(SectionIndex)));
		}
	}

	//Create the vertex
	for (int32 VertexIndex = 0; VertexIndex < NumVertexPositions; ++VertexIndex)
	{
		FVertexID VertexID = OutMeshDescription.CreateVertex();
		VertexPositions[VertexID] = InLODResources.VertexBuffers.PositionVertexBuffer.VertexPosition(VertexIndex);
	}

	//Create the vertex instances
	for (int32 TriangleIndex = 0; TriangleIndex < NumFaces; ++TriangleIndex)
	{
		FPolygonGroupID CurrentPolygonGroupID = INDEX_NONE;
		for (int32 SectionIndex = 0; SectionIndex < InLODResources.Sections.Num(); ++SectionIndex)
		{
			const FStaticMeshSection& Section = InLODResources.Sections[SectionIndex];
			uint32 BeginTriangle = Section.FirstIndex / 3;
			uint32 EndTriangle = BeginTriangle + Section.NumTriangles;
			if ((uint32)TriangleIndex >= BeginTriangle && (uint32)TriangleIndex < EndTriangle)
			{
				CurrentPolygonGroupID = SectionToPolygonGroupMap[SectionIndex];
				break;
			}
		}
		check(CurrentPolygonGroupID != INDEX_NONE);

		FVertexID VertexIDs[3];
		TArray<FVertexInstanceID> VertexInstanceIDs;
		VertexInstanceIDs.SetNum(3);

		for (int32 Corner = 0; Corner < 3; ++Corner)
		{
			int32 WedgeIndex = InLODResources.IndexBuffer.GetIndex(TriangleIndex * 3 + Corner);
			FVertexID VertexID(WedgeIndex);
			FVertexInstanceID VertexInstanceID = OutMeshDescription.CreateVertexInstance(VertexID);
			VertexIDs[Corner] = VertexID;
			VertexInstanceIDs[Corner] = VertexInstanceID;

			//NTBs
			FVector TangentX = FVector4(InLODResources.VertexBuffers.StaticMeshVertexBuffer.VertexTangentX(WedgeIndex));
			FVector TangentY = FVector(InLODResources.VertexBuffers.StaticMeshVertexBuffer.VertexTangentY(WedgeIndex));
			FVector TangentZ = FVector4(InLODResources.VertexBuffers.StaticMeshVertexBuffer.VertexTangentZ(WedgeIndex));
			VertexInstanceTangents[VertexInstanceID] = (FVector3f)TangentX;
			VertexInstanceBinormalSigns[VertexInstanceID] = GetBasisDeterminantSign(TangentX, TangentY, TangentZ);
			VertexInstanceNormals[VertexInstanceID] = (FVector3f)TangentZ;

			// Vertex colors
			if (InLODResources.VertexBuffers.ColorVertexBuffer.GetNumVertices() > 0)
			{
				VertexInstanceColors[VertexInstanceID] = FLinearColor(InLODResources.VertexBuffers.ColorVertexBuffer.VertexColor(WedgeIndex));
			}
			else
			{
				VertexInstanceColors[VertexInstanceID] = FLinearColor::White;
			}

			//Tex coord
			for (int32 TexCoodIdx = 0; TexCoodIdx < NumTexCoords; ++TexCoodIdx)
			{
				VertexInstanceUVs.Set(VertexInstanceID, TexCoodIdx, InLODResources.VertexBuffers.StaticMeshVertexBuffer.GetVertexUV(WedgeIndex, TexCoodIdx));
			}
		}
		//Create a polygon from this triangle
		const FPolygonID NewPolygonID = OutMeshDescription.CreatePolygon(CurrentPolygonGroupID, VertexInstanceIDs);
	}
}


UStaticMeshDescription* UStaticMesh::CreateStaticMeshDescription(UObject* Outer)
{
	if (Outer == nullptr)
	{
		Outer = GetTransientPackage();
	}

	UStaticMeshDescription* StaticMeshDescription = NewObject<UStaticMeshDescription>(Outer, NAME_None, RF_Transient);
	StaticMeshDescription->RegisterAttributes();
	return StaticMeshDescription;
}



void UStaticMesh::BuildFromStaticMeshDescriptions(const TArray<UStaticMeshDescription*>& StaticMeshDescriptions, bool bBuildSimpleCollision, bool bFastBuild)
{
	TArray<const FMeshDescription*> MeshDescriptions;
	MeshDescriptions.Reserve(StaticMeshDescriptions.Num());

	for (UStaticMeshDescription* StaticMeshDescription : StaticMeshDescriptions)
	{
		MeshDescriptions.Emplace(&StaticMeshDescription->GetMeshDescription());
	}

	FBuildMeshDescriptionsParams Params;
	Params.bBuildSimpleCollision = bBuildSimpleCollision;
	Params.bFastBuild = bFastBuild;
	BuildFromMeshDescriptions(MeshDescriptions, Params);
}


bool UStaticMesh::BuildFromMeshDescriptions(const TArray<const FMeshDescription*>& MeshDescriptions, const FBuildMeshDescriptionsParams& Params)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UStaticMesh::BuildFromMeshDescriptions);

	const int32 NewNumLODs = FMath::Min(MeshDescriptions.Num(), MAX_STATIC_MESH_LODS);

	// Set up
	NeverStream = true;

#if !WITH_EDITOR
	// In non-Editor builds, we can only perform fast mesh builds
	check(Params.bFastBuild);
#endif
	if (Params.bFastBuild)
	{
		bDoFastBuild = true;
	}

	check(Params.bCommitMeshDescription || Params.bFastBuild);

#if WITH_EDITOR
	// RenderData is released and replaced below, but async distance field and card representation tasks reference
	// it from worker threads, so they must be canceled first.  Finish any in-flight compile before canceling, as
	// its PostCompile can launch these tasks.  Same FinishCompilation/CancelBuild ordering as UStaticMesh::BatchBuild.
	if (IsInGameThread())
	{
		if (IsCompiling())
		{
			IStaticMeshBuildHost::Get().FinishCompilation(*this);
		}

		IStaticMeshBuildEditorEvents::Get(this).CancelDistanceFieldAndCardBuilds();
	}
#endif

	const bool bHadRenderResources = AreRenderingResourcesInitialized();
	IStaticMeshExtension* Extension = Cast<IStaticMeshExtension>(this);
	if (Extension)
	{
		Extension->OnBeginBuildFromMeshDescriptions(bHadRenderResources);
	}
	if (bHadRenderResources)
	{
		ReleaseResources();
		ReleaseResourcesFence.Wait();
	}

	#if WITH_EDITOR
	if (Params.bCommitMeshDescription)
	{
		if (IStaticMeshEditorExtension* EditorExtension = Cast<IStaticMeshEditorExtension>(this))
		{
			EditorExtension->CommitMeshDescriptionsForBuild(MeshDescriptions, NewNumLODs, Params);
		}
	}
	#endif

	SetRenderData(MakeUnique<FStaticMeshRenderData>());
	GetRenderData()->AllocateLODResources(NewNumLODs);

	FStaticMeshLODResourcesArray& LODResourcesArray = GetRenderData()->LODResources;
	for (int32 LODIndex = 0; LODIndex < LODResourcesArray.Num(); ++LODIndex)
	{
		LODResourcesArray[LODIndex].IndexBuffer.TrySetAllowCPUAccess(bAllowCPUAccess || Params.bAllowCpuAccess);
		if (Params.PerLODOverrides.IsValidIndex(LODIndex))
		{
			const FBuildMeshDescriptionsLODParams& LODParams = Params.PerLODOverrides[LODIndex];
			LODResourcesArray[LODIndex].VertexBuffers.StaticMeshVertexBuffer.SetUseHighPrecisionTangentBasis(LODParams.bUseHighPrecisionTangentBasis);
			LODResourcesArray[LODIndex].VertexBuffers.StaticMeshVertexBuffer.SetUseFullPrecisionUVs(LODParams.bUseFullPrecisionUVs);
		}
	}

	// Build render data from each mesh description

#if WITH_EDITOR
	if (Params.bFastBuild)
#endif
	{
		for (int32 LODIndex = 0; LODIndex < NewNumLODs; LODIndex++)
		{
			check(MeshDescriptions[LODIndex] != nullptr);
			FStaticMeshLODResources& LODResources = GetRenderData()->LODResources[LODIndex];

			BuildFromMeshDescription(*MeshDescriptions[LODIndex], LODResources);
		}

		bool bInitializeRayTracingRepresentation = bSupportRayTracing;

#if !WITH_EDITOR
		// non-editor build -> only initialize ray tracing representation if ray tracing is allowed
		// editor build -> initialize because we don't know TargetPlatform, but might be stripped later during serialization
		if (!IsRayTracingAllowed())
		{
			bInitializeRayTracingRepresentation = false;
		}
#endif

		if(bInitializeRayTracingRepresentation)
		{
			GetRenderData()->InitializeRayTracingRepresentationFromRenderingLODs();
		}

		InitResources();

		// Set up RenderData bounds and LOD data
		GetRenderData()->Bounds = MeshDescriptions[0]->GetBounds();
		CalculateExtendedBounds();

		for (int32 LOD = 0; LOD < NewNumLODs; ++LOD)
		{
			// @todo: some way of customizing LOD screen size and/or calculate it based on mesh bounds
			#if 1
			{
				const float LODPowerBase = 0.75f;
				GetRenderData()->ScreenSize[LOD].Default = FMath::Pow(LODPowerBase, LOD);
			}
			#else
			{
				// Possible model for flexible LODs
				const float MaxDeviation = 100.0f; // specify
				const float PixelError = UE_SMALL_NUMBER;
				const float ViewDistance = (MaxDeviation * 960.0f) / PixelError;

				// Generate a projection matrix.
				const float HalfFOV = UE_PI * 0.25f;
				const float ScreenWidth = 1920.0f;
				const float ScreenHeight = 1080.0f;
				const FPerspectiveMatrix ProjMatrix(HalfFOV, ScreenWidth, ScreenHeight, 1.0f);

				GetRenderData()->ScreenSize[LOD].Default = ComputeBoundsScreenSize(FVector::ZeroVector, GetRenderData()->Bounds.SphereRadius, FVector(0.0f, 0.0f, ViewDistance + GetRenderData()->Bounds.SphereRadius), ProjMatrix);
			}
			#endif
		}
	}
#if WITH_EDITOR
	else
	{
		Build(true);
	}

	for (int32 LODIndex = 0; LODIndex < NewNumLODs; LODIndex++)
	{
		FStaticMeshLODResources& LODResources = GetRenderData()->LODResources[LODIndex];
		for (int32 SectionIndex = 0; SectionIndex < LODResources.Sections.Num(); SectionIndex++)
		{
			const FStaticMeshSection& StaticMeshSection = LODResources.Sections[SectionIndex];
			FMeshSectionInfo SectionInfo;
			SectionInfo.MaterialIndex = StaticMeshSection.MaterialIndex;
			SectionInfo.bEnableCollision = StaticMeshSection.bEnableCollision;
			SectionInfo.bCastShadow = StaticMeshSection.bCastShadow;
			GetSectionInfoMap().Set(LODIndex, SectionIndex, SectionInfo);
		}
	}
#endif

	if (Extension)
	{
		Extension->OnBuiltFromMeshDescriptions(Params, bHadRenderResources);
	}

	return true;
}

bool UStaticMesh::CanBeClusterRoot() const
{
	return false;
}

int32 UStaticMesh::CalcCumulativeLODSize(int32 NumLODs) const
{
	uint32 Accum = 0;
	const int32 LODCount = GetNumLODs();
	const int32 LastLODIdx = LODCount - NumLODs;
	for (int32 Idx = LODCount - 1; Idx >= LastLODIdx; --Idx)
	{
		Accum += GetRenderData()->LODResources[Idx].BuffersSize;
	}
	return Accum;
}

FIoFilenameHash UStaticMesh::GetMipIoFilenameHash(const int32 MipIndex) const
{
	if (GetRenderData() && GetRenderData()->LODResources.IsValidIndex(MipIndex))
	{
		return GetRenderData()->LODResources[MipIndex].StreamingBulkData.GetIoFilenameHash();
	}
	else
	{
		return INVALID_IO_FILENAME_HASH;
	}
}

bool UStaticMesh::DoesMipDataExist(const int32 MipIndex) const
{
	return GetRenderData() && GetRenderData()->LODResources.IsValidIndex(MipIndex) && GetRenderData()->LODResources[MipIndex].StreamingBulkData.DoesExist();
}

bool UStaticMesh::HasPendingRenderResourceInitialization() const
{
	// Verify we're not compiling before accessing the renderdata to avoid forcing the compilation
	// to finish during garbage collection. If we're still compiling, the render data has not
	// yet been created, hence it is not possible we're actively streaming anything from it...

	// Only check !bReadyForStreaming if the render data is initialized from FStaticMeshRenderData::InitResources(), 
	// otherwise no render commands are pending and the state will never resolve.
	// Note that bReadyForStreaming is set on the renderthread.
	return !IsCompiling() && GetRenderData() && GetRenderData()->IsInitialized() && !GetRenderData()->bReadyForStreaming;
}

bool UStaticMesh::StreamOut(int32 NewMipCount)
{
	check(IsInGameThread());
	if (!HasPendingInitOrStreaming() && CachedSRRState.StreamOut(NewMipCount))
	{
		// We need to keep the CPU data in non cook in order to be able for tools to work correctly.
		PendingUpdate = new FStaticMeshStreamOut(this, bAllowCPUAccess && !FPlatformProperties::HasEditorOnlyData());
		return !PendingUpdate->IsCancelled();
	}
	return false;
}

bool UStaticMesh::StreamIn(int32 NewMipCount, bool bHighPrio)
{
	check(IsInGameThread());
	if (!HasPendingInitOrStreaming() && CachedSRRState.StreamIn(NewMipCount))
	{
		FRenderAssetUpdate::EThreadType CreateResourcesThread = GRHISupportsAsyncTextureCreation
			? FRenderAssetUpdate::TT_Async
			: FRenderAssetUpdate::TT_Render;

#if WITH_EDITOR
		if (FPlatformProperties::HasEditorOnlyData())
		{
			PendingUpdate = new FStaticMeshStreamIn_DDC(this, CreateResourcesThread);
		}
		else
#endif
		{
			PendingUpdate = new FStaticMeshStreamIn_IO(this, bHighPrio, CreateResourcesThread);
		}
		return !PendingUpdate->IsCancelled();
	}
	return false;
}

EStreamableRenderAssetType UStaticMesh::GetRenderAssetType() const
{
	return EStreamableRenderAssetType::StaticMesh;
}

void UStaticMesh::CancelAllPendingStreamingActions()
{
	FlushRenderingCommands();

	for (TObjectIterator<UStaticMesh> It; It; ++It)
	{
		UStaticMesh* StaticMesh = *It;
		StaticMesh->CancelPendingStreamingRequest();
	}

	FlushRenderingCommands();
}

//
//	UStaticMesh::GetDesc
//

/** 
 * Returns a one line description of an object for viewing in the thumbnail view of the generic browser
 */
FString UStaticMesh::GetDesc()
{
	int32 NumTris = 0;
	int32 NumVerts = 0;
	int32 NumLODs = GetRenderData() ? GetRenderData()->LODResources.Num() : 0;
	if (NumLODs > 0)
	{
		NumTris = GetRenderData()->LODResources[0].GetNumTriangles();
		NumVerts = GetRenderData()->LODResources[0].GetNumVertices();
	}
	return FString::Printf(
		TEXT("%d LODs, %d Tris, %d Verts"),
		NumLODs,
		NumTris,
		NumVerts
		);
}


void UStaticMesh::AddAssetUserData(UAssetUserData* InUserData)
{
	if(InUserData != NULL)
	{
		UAssetUserData* ExistingData = GetAssetUserDataOfClass(InUserData->GetClass());
		if(ExistingData != NULL)
		{
			AssetUserData.Remove(ExistingData);
		}
		AssetUserData.Add(InUserData);
	}
}

UAssetUserData* UStaticMesh::GetAssetUserDataOfClass(TSubclassOf<UAssetUserData> InUserDataClass)
{
	for(int32 DataIdx=0; DataIdx<AssetUserData.Num(); DataIdx++)
	{
		UAssetUserData* Datum = AssetUserData[DataIdx];
		if(Datum != NULL && Datum->IsA(InUserDataClass))
		{
			return Datum;
		}
	}
	return NULL;
}

void UStaticMesh::RemoveUserDataOfClass(TSubclassOf<UAssetUserData> InUserDataClass)
{
	for(int32 DataIdx=0; DataIdx<AssetUserData.Num(); DataIdx++)
	{
		UAssetUserData* Datum = AssetUserData[DataIdx];
		if(Datum != NULL && Datum->IsA(InUserDataClass))
		{
			AssetUserData.RemoveAt(DataIdx);
			return;
		}
	}
}

const TArray<UAssetUserData*>* UStaticMesh::GetAssetUserDataArray() const 
{
	return &ToRawPtrTArrayUnsafe(AssetUserData);
}

void UStaticMesh::EnforceLightmapRestrictions(bool bUseRenderData)
{
	// The extension keeps the light map settings; a mesh without one has none to restrict.
	IStaticMeshExtension* Extension = Cast<IStaticMeshExtension>(this);
	if (!Extension)
	{
		return;
	}

	// Legacy content may contain a lightmap resolution of 0, which was valid when vertex lightmaps were supported, but not anymore with only texture lightmaps
	Extension->SetLightMapResolution(FMath::Max(Extension->GetLightMapResolution(), 4));

	// Lightmass only supports 4 UVs from Lightmass::MAX_TEXCOORDS
	int32 NumUVs = 4;

#if !WITH_EDITOR
	if (!bUseRenderData)
	{
		//The source models are only available in the editor, fallback on the render data.
		UE_ASSET_LOG(LogStaticMesh, Warning, this, TEXT("Trying to enforce lightmap restrictions using the static mesh SourceModels outside of the Editor."))
		bUseRenderData = true;
	}
#endif //WITH_EDITOR

	if (bUseRenderData)
	{
		if (GetRenderData())
		{
			for (int32 LODIndex = 0; LODIndex < GetRenderData()->LODResources.Num(); ++LODIndex)
			{
				const FStaticMeshLODResources& LODResource = GetRenderData()->LODResources[LODIndex];
				if (LODResource.GetNumVertices() > 0) // skip LOD that was stripped (eg. MinLOD)
				{
					NumUVs = FMath::Min(LODResource.GetNumTexCoords(), NumUVs);
				}
			}
		}
		else
		{
			NumUVs = 1;
		}
	}
#if WITH_EDITOR
	else
	{
		const IStaticMeshEditorExtension* EditorExtension = Cast<IStaticMeshEditorExtension>(this);
		NumUVs = EditorExtension ? EditorExtension->GetNumLightmapUVChannels(NumUVs) : 1;
	}
#endif //WITH_EDITOR

	// A mesh with vertex data but no UV channels would zero NumUVs; fall back to a single channel like the other missing-data cases instead of asserting
	if (NumUVs == 0)
	{
		UE_ASSET_LOG(LogStaticMesh, Warning, this, TEXT("Static mesh has LODs with vertices but no UV channels; clamping LightMapCoordinateIndex to 0."))
		NumUVs = 1;
	}

	// Clamp LightMapCoordinateIndex to be valid for all lightmap uvs
	Extension->SetLightMapCoordinateIndex(FMath::Clamp(Extension->GetLightMapCoordinateIndex(), 0, NumUVs - 1));
}

UMaterialInterface* UStaticMesh::GetMaterial(int32 MaterialIndex) const
{
	if (GetStaticMaterials().IsValidIndex(MaterialIndex))
	{
		return GetStaticMaterials()[MaterialIndex].MaterialInterface;
	}

	return nullptr;
}

void UStaticMesh::GetUsedMaterials(TArray<UMaterialInterface*>& OutMaterials, TFunctionRef<UMaterialInterface*(int32)> OverrideMaterial) const
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UStaticMesh::GetUsedMaterials);

	if (const FStaticMeshRenderData* ThisRenderData = GetRenderData())
	{
		TBitArray<TInlineAllocator<2>> UsedMaterialIndices;
		bool bHasInvalidMaterialIndex = false;
		for (const FStaticMeshLODResources& LODResources : ThisRenderData->LODResources)
		{
			for (const FStaticMeshSection& Section : LODResources.Sections)
			{
				const int32 MaterialIndex = Section.MaterialIndex;
				if (MaterialIndex < 0)
				{
					bHasInvalidMaterialIndex = true;
					continue;
				}
				UsedMaterialIndices.PadToNum(MaterialIndex + 1, false);
				UsedMaterialIndices[MaterialIndex] = true;
			}
		}

		if (bHasInvalidMaterialIndex)
		{
			OutMaterials.Add(OverrideMaterial(INDEX_NONE));
		}
		for (TConstSetBitIterator<TInlineAllocator<2>> It(UsedMaterialIndices); It; ++It)
		{
			OutMaterials.Add(OverrideMaterial(It.GetIndex()));
		}
	}

	// Each slot material's stand-in counts as used: it is what streaming and PSO precaching have to know about
	// once the mesh draws with it. AddUnique because slots can share a stand-in, and a stand-in can be a slot
	// material in its own right - the list built above holds each material once and this keeps it that way.
	const int32 NumSlotMaterials = OutMaterials.Num();
	for (int32 MaterialIndex = 0; MaterialIndex < NumSlotMaterials; ++MaterialIndex)
	{
		if (UMaterialInterface* LODMaterial = UE::MaterialLOD::GetLODMaterial(OutMaterials[MaterialIndex]))
		{
			OutMaterials.AddUnique(LODMaterial);
		}
	}
}


FName UStaticMesh::AddMaterial(UMaterialInterface* Material)
{
	if (Material == nullptr)
	{
		return NAME_None;
	}

	// Create a unique slot name for the material
	FName MaterialName = Material->GetFName();

	// Transient materials (e.g. a UMaterialInstanceDynamic created via MakeUniqueObjectName by a procedural mesh
	// builder such as the Water plugin's WaterInfoMesh/WaterBodyMesh) have a non-deterministic numeric suffix in
	// their object name. Using that name as the material slot name bakes the volatile suffix into the cooked
	// StaticMaterials array and makes the cooked package non-deterministic from run to run. When cooking, derive a
	// stable slot name from the slot index instead; the slot is referenced by index at runtime, not by this name.
	if (IsRunningCookCommandlet() && Material->HasAnyFlags(RF_Transient))
	{
		MaterialName = FName(*FString::Printf(TEXT("MaterialSlot_%d"), GetStaticMaterials().Num()));
	}

	for (const FStaticMaterial& StaticMaterial : GetStaticMaterials())
	{
		const FName ExistingName = StaticMaterial.MaterialSlotName;
		if (ExistingName.GetComparisonIndex() == MaterialName.GetComparisonIndex())
		{
			MaterialName = FName(MaterialName, FMath::Max(MaterialName.GetNumber(), ExistingName.GetNumber() + 1));
		}
	}

#if WITH_EDITORONLY_DATA
	FStaticMaterial& StaticMaterial = GetStaticMaterials().Emplace_GetRef(Material, MaterialName, MaterialName);
#else
	FStaticMaterial& StaticMaterial = GetStaticMaterials().Emplace_GetRef(Material, MaterialName);
#endif

	StaticMaterial.UVChannelData = FMeshUVChannelInfo(1.0f);

	return MaterialName;
}


int32 UStaticMesh::GetMaterialIndex(FName MaterialSlotName) const
{
	for (int32 MaterialIndex = 0; MaterialIndex < GetStaticMaterials().Num(); ++MaterialIndex)
	{
		const FStaticMaterial &StaticMaterial = GetStaticMaterials()[MaterialIndex];
		if (StaticMaterial.MaterialSlotName == MaterialSlotName)
		{
			return MaterialIndex;
		}
	}
	return INDEX_NONE;
}

#if WITH_EDITOR
void UStaticMesh::SetMaterial(int32 MaterialIndex, UMaterialInterface* NewMaterial)
{
	if (GetStaticMaterials().IsValidIndex(MaterialIndex))
	{
		// Ensure mesh descriptions are loaded before starting the transaction
		if (IStaticMeshEditorExtension* EditorExtension = Cast<IStaticMeshEditorExtension>(this))
		{
			EditorExtension->LoadMeshDescriptions();
		}

		const TUniquePtr<IStaticMeshBuildHost::ITransaction> ScopeTransaction =
			IStaticMeshBuildHost::Get().BeginTransaction(LOCTEXT("StaticMeshMaterialChanged", "StaticMesh: Material changed"));

		// flag the property (Materials) we're modifying so that not all of the object is rebuilt.
		FProperty* ChangedProperty = FindFProperty<FProperty>(UStaticMesh::StaticClass(), UStaticMesh::GetStaticMaterialsName());
		check(ChangedProperty);
		PreEditChange(ChangedProperty);
		UMaterialInterface* CancelOldMaterial = GetStaticMaterials()[MaterialIndex].MaterialInterface;
		GetStaticMaterials()[MaterialIndex].MaterialInterface = NewMaterial;
		if (NewMaterial != nullptr)
		{
			//Set the Material slot name to a good default one
			if (GetStaticMaterials()[MaterialIndex].MaterialSlotName == NAME_None)
			{
				GetStaticMaterials()[MaterialIndex].MaterialSlotName = NewMaterial->GetFName();
			}
			
			//Set the original fbx material name so we can re-import correctly, ensure the name is unique
			if (GetStaticMaterials()[MaterialIndex].ImportedMaterialSlotName == NAME_None)
			{
				auto IsMaterialNameUnique = [this, MaterialIndex](const FName TestName)
				{
					for (int32 MatIndex = 0; MatIndex < GetStaticMaterials().Num(); ++MatIndex)
					{
						if (MatIndex == MaterialIndex)
						{
							continue;
						}
						if (GetStaticMaterials()[MatIndex].ImportedMaterialSlotName == TestName)
						{
							return false;
						}
					}
					return true;
				};

				int32 MatchNameCounter = 0;
				//Make sure the name is unique for imported material slot name
				bool bUniqueName = false;
				FString MaterialSlotName = NewMaterial->GetName();
				while (!bUniqueName)
				{
					bUniqueName = true;
					if (!IsMaterialNameUnique(FName(*MaterialSlotName)))
					{
						bUniqueName = false;
						MatchNameCounter++;
						MaterialSlotName = NewMaterial->GetName() + TEXT("_") + FString::FromInt(MatchNameCounter);
					}
				}
				GetStaticMaterials()[MaterialIndex].ImportedMaterialSlotName = FName(*MaterialSlotName);
			}
		}

		if (ChangedProperty)
		{
			FPropertyChangedEvent PropertyUpdateStruct(ChangedProperty);
			PostEditChangeProperty(PropertyUpdateStruct);
		}
		else
		{
			Modify();
			PostEditChange();
		}
	}
}
#endif //WITH_EDITOR

int32 UStaticMesh::GetMaterialIndexFromImportedMaterialSlotName(FName ImportedMaterialSlotName) const
{
	for (int32 MaterialIndex = 0; MaterialIndex < GetStaticMaterials().Num(); ++MaterialIndex)
	{
		const FStaticMaterial &StaticMaterial = GetStaticMaterials()[MaterialIndex];
		if (StaticMaterial.ImportedMaterialSlotName == ImportedMaterialSlotName)
		{
			return MaterialIndex;
		}
	}
	return INDEX_NONE;
}

/**
 * Returns the render data to use for exporting the specified LOD. This method should always
 * be called when exporting a static mesh.
 */
const FStaticMeshLODResources& UStaticMesh::GetLODForExport(int32 LODIndex) const
{
	check(GetRenderData());
	LODIndex = FMath::Clamp<int32>( LODIndex, 0, GetRenderData()->LODResources.Num()-1 );
	// TODO_STATICMESH: Don't allow exporting simplified meshes?
	return GetRenderData()->LODResources[LODIndex];
}

#if WITH_EDITOR
#endif // #if WITH_EDITOR

void UStaticMesh::AddSocket(UStaticMeshSocket* Socket)
{
	Sockets.AddUnique(Socket);
}

UStaticMeshSocket* UStaticMesh::FindSocket(FName InSocketName) const
{
	if(InSocketName == NAME_None)
	{
		return NULL;
	}

	for(int32 i=0; i<Sockets.Num(); i++)
	{
		UStaticMeshSocket* Socket = Sockets[i];
		if(Socket && Socket->SocketName == InSocketName)
		{
			return Socket;
		}
	}
	return NULL;
}

void UStaticMesh::RemoveSocket(UStaticMeshSocket* Socket)
{
	Sockets.Remove(Socket);
}

TArray<UStaticMeshSocket*> UStaticMesh::GetSocketsByTag(const FString& InSocketTag) const
{
	TArray<UStaticMeshSocket*> FoundSockets;

	for (int32 i = 0; i < Sockets.Num(); ++i)
	{
		UStaticMeshSocket* Socket = Sockets[i];
		if (Socket && Socket->Tag == InSocketTag)
		{
			FoundSockets.Add(Socket);
		}
	}

	return FoundSockets;
}

int32 UStaticMesh::GetDefaultMinLOD() const
{
	if (IsMinLodQualityLevelEnable())
	{
		return GetQualityLevelMinLOD().GetDefault();
	}
	else
	{
		return GetMinLOD().GetDefault();
	}
}

int32 UStaticMesh::GetMinLODIdx(bool bForceLowestLODIdx) const
{
	if (IsMinLodQualityLevelEnable())
	{
		int32 CurrentMinLodQualityLevel = UE::StaticMesh::FStaticMeshMinLODSettings::GetMinLodQualityLevel();
#if PLATFORM_DESKTOP
		if (GUseMobileLODBiasOnDesktopES31 != 0 && GetRuntimeSwitchedFeatureLevel() == ERHIFeatureLevel::ES3_1)
		{
			CurrentMinLodQualityLevel = (int32)EPerQualityLevels::Low;
		}
#endif
		return bForceLowestLODIdx ? GetQualityLevelMinLOD().GetLowestValue() : GetQualityLevelMinLOD().GetValue(CurrentMinLodQualityLevel);
	}
	else
	{
		return GetMinLOD().GetValue();
	}
}

void UStaticMesh::SetMinLODIdx(int32 InMinLOD)
{
	if (IsMinLodQualityLevelEnable())
	{
		SetQualityLevelMinLOD(InMinLOD);
	}
	else
	{
		SetMinLOD(InMinLOD);
	}
}

/** Check the QualitLevel property is enabled for MinLod. */
bool UStaticMesh::IsMinLodQualityLevelEnable() const
{
	return UE::StaticMesh::FStaticMeshMinLODSettings::UsePerQualityLevel();
}

void UStaticMesh::SetQualityLevelMinLOD(FPerQualityLevelInt InMinLOD)
{
	MinQualityLevelLOD = MoveTemp(InMinLOD);
	// Live edits recreate component render state without reinitializing resources.
	if (CachedSRRState.IsValid())
	{
		if (IsStreamable())
		{
			// The overlapped streaming update reads the cached state off the game thread.
			FlushAsyncStreamingWork();
		}
		UpdateStreamingLODBiasModifier();
	}
}

void UStaticMesh::UpdateStreamingLODBiasModifier()
{
	if (const FStaticMeshRenderData* RenderDataLocal = GetRenderData())
	{
		CachedSRRState.LODBiasModifier = RenderDataLocal->LODBiasModifier;
#if PLATFORM_DESKTOP
		if (IsMinLodQualityLevelEnable())
		{
			// Apply the Low-quality streaming cap even when components override MinLOD to request finer detail.
			const int32 LowQualityMinLOD = GetQualityLevelMinLOD().GetValue(static_cast<int32>(EPerQualityLevels::Low));
			CachedSRRState.LODBiasModifier = FMath::Clamp<int32>(RenderDataLocal->LODBiasModifier + LowQualityMinLOD - CachedSRRState.AssetLODBias, 0, MAX_uint8);
		}
#endif
	}
}

#if WITH_EDITORONLY_DATA

bool UStaticMesh::IsNaniteEnabled() const
{
	return GetNaniteSettings().bEnabled || IsNaniteForceEnabled();
}

bool UStaticMesh::IsNaniteForceEnabled() const
{
	static const bool bForceEnabled = !!CVarForceEnableNaniteMeshes.GetValueOnAnyThread();
	return bForceEnabled;
}

bool UStaticMesh::IsNaniteAssembly() const
{
	return IsNaniteEnabled() && GetNaniteSettings().NaniteAssemblyData.IsValid();
}

void UStaticMesh::RecacheNaniteAssemblyReferences(bool bWaitForAsyncCompile)
{
	if (AssemblyReferenceCache.Num() > 0)
	{
		ClearCachedNaniteAssemblyReferences();
	}

	if (!IsNaniteAssembly())
	{
		return;
	}

	check(IsInGameThread());

	// Load referenced static meshes for the Nanite assembly build
	// TODO: Nanite-Assemblies - Handle assemblies of assemblies
	// TODO: Nanite-Assemblies - Detect and error on cyclic dependencies

	AssemblyReferenceCache.Reserve(GetNaniteSettings().NaniteAssemblyData.Parts.Num());
	for (const FNaniteAssemblyPart& PartData : GetNaniteSettings().NaniteAssemblyData.Parts)
	{
		FCookLoadScope Scope(ECookLoadType::EditorOnly);
		UStaticMesh* Ref = (UStaticMesh*)StaticLoadAsset(UStaticMesh::StaticClass(), PartData.MeshObjectPath.GetAssetPath());
		if (Ref == nullptr)
		{
			UE_LOGF(
				LogStaticMesh, Warning,
				"Failed to load static mesh %ls when precaching Nanite Assembly references for %ls.",
				*PartData.MeshObjectPath.GetAssetPathString(), *GetPathName()
			);
		}
		AssemblyReferenceCache.Add(Ref);
	}

	for (UStaticMesh* Ref : AssemblyReferenceCache)
	{
		if (Ref)
		{
			if (bWaitForAsyncCompile)
			{
				Ref->WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::All);
			}
		#if WITH_EDITOR
			Ref->OnPostMeshBuild().AddUObject(this, &UStaticMesh::OnNaniteAssemblyReferenceBuilt);
		#endif
		}
	}
}

bool UStaticMesh::HasCachedNaniteAssemblyReferences() const
{
	return !IsNaniteAssembly() || AssemblyReferenceCache.Num() == GetNaniteSettings().NaniteAssemblyData.Parts.Num();
}

const TArray<TObjectPtr<UStaticMesh>>& UStaticMesh::GetCachedNaniteAssemblyReferences() const
{
	return AssemblyReferenceCache;
}

void UStaticMesh::ClearCachedNaniteAssemblyReferences()
{
	check(IsInGameThread());

#if WITH_EDITOR
	for (UStaticMesh* Ref : AssemblyReferenceCache)
	{
		if (Ref)
		{
			Ref->OnPostMeshBuild().RemoveAll(this);
		}
	}
#endif
	AssemblyReferenceCache.Empty();
}

#endif

#if WITH_EDITOR

void UStaticMesh::OnNaniteAssemblyReferenceBuilt(UStaticMesh* Reference)
{
	IStaticMeshBuildEditorEvents::Get(this).OnNaniteAssemblyReferenceBuilt();
}

#endif

void UStaticMesh::Build(const FBuildParameters& BuildParameters)
{
#if WITH_EDITOR
	FFormatNamedArguments Args;
	Args.Add(TEXT("Path"), FText::FromString(GetPathName()));
	const FText StatusUpdate = FText::Format(NSLOCTEXT("StaticMeshEditor", "BeginStaticMeshBuildingTask", "({Path}) Building"), Args);
	FScopedSlowTask StaticMeshBuildingSlowTask(1, StatusUpdate);
	if (!BuildParameters.bInSilent)
	{
		StaticMeshBuildingSlowTask.MakeDialogDelayed(1.0f);
	}
	StaticMeshBuildingSlowTask.EnterProgressFrame(1);
#endif // #if WITH_EDITOR

	BatchBuild({ this }, BuildParameters, nullptr);
}

void UStaticMesh::BatchBuild(const TArray<UStaticMesh*>& InStaticMeshes, const FBuildParameters& BuildParameters, TFunction<bool(UStaticMesh*)> InProgressCallback)
{
#if WITH_EDITOR
	// The batch build covers a set of meshes, not one, so it runs on the class default object.
	IStaticMeshBuildEditorEvents::Get(GetMutableDefault<UStaticMesh>()).BatchBuild(InStaticMeshes, BuildParameters, MoveTemp(InProgressCallback));
#else
	UE_LOGF(LogStaticMesh, Fatal, "UStaticMesh::Build should not be called on non-editor builds.");
#endif
}

void UStaticMesh::Build(bool bInSilent, TArray<FText>* OutErrors)
{
	FBuildParameters BuildParameters;
	BuildParameters.bInSilent = bInSilent;
	BuildParameters.OutErrors = OutErrors;
	Build(BuildParameters);
}

void UStaticMesh::BatchBuild(const TArray<UStaticMesh*>& InStaticMeshes, bool bInSilent, TFunction<bool(UStaticMesh*)> InProgressCallback, TArray<FText>* OutErrors)
{
	FBuildParameters BuildParameters;
	BuildParameters.bInSilent = bInSilent;
	BuildParameters.OutErrors = OutErrors;
	BatchBuild(InStaticMeshes, BuildParameters, InProgressCallback);
}

#if WITH_EDITOR

void UStaticMesh::BeginBuildInternal(FStaticMeshBuildContext* Context)
{
	IStaticMeshBuildEditorEvents::Get(this).BeginBuild(Context);
}

bool UStaticMesh::ExecuteBuildInternal(const FBuildParameters& BuildParameters)
{
	return IStaticMeshBuildEditorEvents::Get(this).ExecuteBuild(BuildParameters);
}

void UStaticMesh::FinishBuildInternal(const TArray<IStaticMeshComponent*>& InAffectedComponents, bool bHasRenderDataChanged, bool bShouldComputeExtendedBounds)
{
	IStaticMeshBuildEditorEvents::Get(this).FinishBuild(InAffectedComponents, bHasRenderDataChanged, bShouldComputeExtendedBounds);
}

#endif // #if WITH_EDITOR

void UStaticMesh::UpdateStaticMaterialsInfoCache(const TArray<FStaticMaterial>& InMaterials)
{
	UE::TScopeLock Lock(MaterialsInfoCriticalSection);
	StaticMaterialsInfoCache.Reset();
	for (int32 Index = 0; Index < InMaterials.Num(); Index++)
	{
		FName MaterialSlotName = InMaterials[Index].MaterialSlotName;
		FString MaterialObjectPath = InMaterials[Index].MaterialInterface ? InMaterials[Index].MaterialInterface->GetPathName() : FString();
		StaticMaterialsInfoCache.Add(FStaticMaterialMinimalInfo(MaterialSlotName, MaterialObjectPath));
	}
}

#define MATERIAL_SLOT_DELIMITER TEXT(">")
#define MATERIAL_SLOT_PAIR_DELIMITER TEXT(",")
const FString UStaticMesh::ExportStaticMaterialsInfo() const
{
	UE::TScopeLock Lock(MaterialsInfoCriticalSection);
	FString OutText;
	for (const FStaticMaterialMinimalInfo& Slot : StaticMaterialsInfoCache)
	{
		OutText += Slot.MaterialSlotName.ToString();
		OutText += MATERIAL_SLOT_PAIR_DELIMITER;
		OutText += FString::Printf(TEXT("\'%s\'"), *Slot.MaterialObjectPath);  // Add quotes so object path is recognized during asset header patching
		OutText += MATERIAL_SLOT_DELIMITER;
	}
	return OutText;
}

const TArray<FStaticMaterialMinimalInfo> UStaticMesh::ImportStaticMaterialsInfo(const FString& InData)
{
	TArray<FStaticMaterialMinimalInfo> OutArray;
	if (!InData.IsEmpty())
	{
		TArray<FString> Slot;
		const int32 NumPairs = InData.ParseIntoArray(Slot, MATERIAL_SLOT_DELIMITER, true);
		for (int32 Index = 0; Index < NumPairs; Index++)
		{
			TArray<FString> Pair;
			int32 NumEntries = Slot[Index].ParseIntoArray(Pair, MATERIAL_SLOT_PAIR_DELIMITER, true);
			if (NumEntries == 2)
			{
				// Remove quotes
				Pair[1].RemoveFromStart(TEXT("\'"));
				Pair[1].RemoveFromEnd(TEXT("\'"));

				OutArray.Add(FStaticMaterialMinimalInfo(FName(Pair[0]), Pair[1]));
			}
		}
	}
	return OutArray;
}

bool UStaticMesh::CanMeshPaintTextureColors() const
{
	if (StaticMeshPaintSupport == EStaticMeshPaintSupport::Default)
	{
		return CVarStaticMeshDefaultMeshPaintTextureSupport.GetValueOnGameThread();
	}
	return StaticMeshPaintSupport != EStaticMeshPaintSupport::Disabled;
}

FStaticMeshCompilationContext::FStaticMeshCompilationContext() 
{
	// Remember if the editor was loading a package when initiating the build so that we can temporarily restore that state when 
	//  executing FinishBuildInternal on the game thread at the end of the build :
	bIsEditorLoadingPackage = UE::GetIsEditorLoadingPackage();
}

#undef LOCTEXT_NAMESPACE
