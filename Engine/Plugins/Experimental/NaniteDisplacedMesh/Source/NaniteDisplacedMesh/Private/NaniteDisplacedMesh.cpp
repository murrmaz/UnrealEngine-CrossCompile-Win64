// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "NaniteDisplacedMesh.h"
#include "Engine/Texture2D.h"
#include "NaniteDisplacedMeshLog.h"
#include "Engine/StaticMesh.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Misc/ConfigCacheIni.h"
#include "Rendering/NaniteResources.h"
#include "RenderingAvailable.h"
#include "RenderUtils.h"

#if WITH_EDITORONLY_DATA
#include "Nanite/NaniteMeshDataSection.h"
#include "RenderCooker/TextureBuildData.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(NaniteDisplacedMesh)

#if WITH_EDITOR
#include "AssetToolsModule.h"
#include "DerivedDataCache.h"
#include "DerivedDataRequestOwner.h"
#include "Engine/StaticMeshSourceData.h"
#include "Experimental/Misc/ExecutionResource.h"
#include "MeshDescriptionHelper.h"
#include "Misc/NamePermissionList.h"
#include "Misc/PackageAccessTracking.h"
#include "Misc/PackageAccessTrackingOps.h"
#include "Nanite/NaniteMeshDataStats.h"
#include "NaniteBuilder.h"
#include "NaniteDisplacedMeshAlgo.h"
#include "NaniteDisplacedMeshCompiler.h"
#include "NaniteMeshDataStatsTrailer.h"
#include "Serialization/MemoryHasher.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshBuild/StaticMeshBuildEvents.h"
#include "StaticMeshBuilder.h"
#include "StaticMeshCompiler.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshLODGroup.h"
#include "Misc/ScopeRWLock.h"
#endif

// Determinism-diagnostic CRC logging toggle. Mirrors NANITE_LOG_BUILD_CRC in the NaniteBuilder
// module's ClusterDAG.h — the builder and this displaced-mesh path are separate modules, so each
// carries the same #ifndef default (0 = off). Enable it globally (a -D define or a Build.cs
// GlobalDefinition) to compile the CRC computations + logging into both at once.
#ifndef NANITE_LOG_BUILD_CRC
	#define NANITE_LOG_BUILD_CRC 0
#endif

#if WITH_EDITOR && WITH_EDITORONLY_DATA

namespace UE::NaniteDisplacedMesh::Private
{
	static int32 EnforcePermissionListSetting = 3;
	TAutoConsoleVariable<int32> CVarEnforcePermissionListRules(
		TEXT("NaniteDisplacedMeshes.PermissionListSettings"),
		EnforcePermissionListSetting,
		TEXT("Enables the enforcing of the permission list for the displaced meshes.\n")
		TEXT(" 0: Do not enforce the permission settings\n")
		TEXT(" 1: Restrict to visible folders only\n")
		TEXT(" 2: Restrict to writable folders only\n")
		TEXT(" 3: Restrict to writable and visible folders. (Default)")
	);

	
	static TAutoConsoleVariable<bool> CVarNaniteDisplacedMeshEstimate(
		TEXT("r.CookMemory.NaniteDisplacedMeshEstimate"), true,
		TEXT("Enable memory estimates for nanite displaced mesh asset cooks"),
		ECVF_ReadOnly
	);

	static int32 GNaniteDisplacedMeshDefaultMaxTriangleCount = 0;
	static FAutoConsoleVariableRef CVarNaniteDisplacedMeshDefaultMaxTriangleCount(
		TEXT("r.NaniteDisplacedMesh.DefaultMaxTriangleCount"),
		GNaniteDisplacedMeshDefaultMaxTriangleCount,
		TEXT("Global default cap on the output triangle count for displaced-mesh builds, applied when an\n")
		TEXT("asset's FNaniteDisplacedMeshParams::MaxTriangleCount is 0 (unset). 0 = unlimited (default).\n")
		TEXT("The effective value is folded into the DDC key, so setting the project default (see below) rebuilds\n")
		TEXT("all displaced meshes capped at cook - without resaving or renaming any content assets. A per-asset\n")
		TEXT("MaxTriangleCount > 0 always overrides this.\n")
		TEXT("NOTE on delivery: this module registers after the engine's startup ini CVar pass, so a project\n")
		TEXT("[ConsoleVariables] entry never reaches this CVar via the normal deferred apply (the CVar stays 0).\n")
		TEXT("The project default is therefore read from the [NaniteDisplacedMesh] config section by\n")
		TEXT("GetGlobalDefaultMaxTriangleCount(); this CVar is honored only as a runtime/command-line override."),
		ECVF_Default
	);

	// Project-wide default cap. The CVar above wins when explicitly set (> 0) so a runtime 'set' or a
	// command-line override still works, but because this plugin's CVar registers AFTER the engine's
	// startup ini pass, the deferred [ConsoleVariables] -> CVar apply never reaches it (empirically the
	// CVar stays 0 even when the ini specifies a value). Worse, [ConsoleVariables] is consumed by that
	// apply pass and is NOT reliably readable back via GConfig either. So the project default lives in its
	// own dedicated [NaniteDisplacedMesh] config section, which GConfig reads reliably. Cached on first use
	// (config is fully loaded before any build runs) - a stable snapshot also keeps the DDC key from
	// desyncing from the build. Logged once so a cook/build makes the resolved value auditable.
	static int32 GetGlobalDefaultMaxTriangleCount()
	{
		if (GNaniteDisplacedMeshDefaultMaxTriangleCount > 0)
		{
			return GNaniteDisplacedMeshDefaultMaxTriangleCount;
		}

		static const int32 IniDefaultMaxTriangleCount = []()
		{
			int32 Value = 0;
			if (GConfig)
			{
				GConfig->GetInt(TEXT("NaniteDisplacedMesh"), TEXT("DefaultMaxTriangleCount"), Value, GEngineIni);
			}
			Value = FMath::Max(0, Value);
			UE_LOGF(LogNaniteDisplacedMesh, Display,
				"Global default MaxTriangleCount resolved to %d (from [NaniteDisplacedMesh] DefaultMaxTriangleCount in %ls).",
				Value, *GEngineIni);
			return Value;
		}();

		return IniDefaultMaxTriangleCount;
	}

	// Returns the triangle cap actually applied to a build: the per-asset value when set (> 0), otherwise
	// the global default. Must be evaluated on a thread where config/CVar is available (game/cook thread)
	// and the result threaded into the build via the task's Parameters copy - the out-of-line build must
	// never re-read it, or it could disagree with the DDC key.
	static int32 GetEffectiveMaxTriangleCount(const FNaniteDisplacedMeshParams& InParameters)
	{
		return InParameters.MaxTriangleCount > 0
			? InParameters.MaxTriangleCount
			: GetGlobalDefaultMaxTriangleCount();
	}
}

void UE::NaniteDisplacedMesh::Private::WriteMeshDataStatsTrailer(FArchive& Ar, const Nanite::FNaniteMeshDataStats* MeshDataStats)
{
	Nanite::FNaniteMeshDataStats Stats = MeshDataStats ? *MeshDataStats : Nanite::FNaniteMeshDataStats();
	uint32 TrailerVersion = NaniteMeshDataStatsTrailerVersion;
	int32 StatsSize = (int32)sizeof(Nanite::FNaniteMeshDataStats);
	Ar << TrailerVersion;
	Ar << StatsSize;
	Ar.Serialize(&Stats, StatsSize);
}

TPimplPtr<Nanite::FNaniteMeshDataStats> UE::NaniteDisplacedMesh::Private::ReadMeshDataStatsTrailer(FArchive& Ar)
{
	if (Ar.AtEnd())
	{
		return nullptr;
	}

	uint32 TrailerVersion = 0;
	int32 StatsSize = 0;
	Ar << TrailerVersion;
	Ar << StatsSize;
	if (Ar.IsError() || TrailerVersion != NaniteMeshDataStatsTrailerVersion || StatsSize != (int32)sizeof(Nanite::FNaniteMeshDataStats))
	{
		return nullptr;
	}

	TPimplPtr<Nanite::FNaniteMeshDataStats> Stats = MakePimpl<Nanite::FNaniteMeshDataStats>();
	Ar.Serialize(Stats.Get(), StatsSize);
	return Ar.IsError() ? nullptr : MoveTemp(Stats);
}

class FNaniteDisplacedMeshAsyncBuildWorker : public FNonAbandonableTask
{
	FNaniteBuildAsyncCacheTask* Owner;
	FIoHash IoHash;
public:
	FNaniteDisplacedMeshAsyncBuildWorker(
		FNaniteBuildAsyncCacheTask* InOwner,
		const FIoHash& InIoHash)
		: Owner(InOwner)
		, IoHash(InIoHash)
	{
	}

	FORCEINLINE TStatId GetStatId() const
	{
		RETURN_QUICK_DECLARE_CYCLE_STAT(FNaniteDisplacedMeshAsyncBuildWorker, STATGROUP_ThreadPoolAsyncTasks);
	}

	void DoWork();
};

struct FNaniteDisplacedMeshAsyncBuildTask : public FAsyncTask<FNaniteDisplacedMeshAsyncBuildWorker>
{
	FNaniteDisplacedMeshAsyncBuildTask(
		FNaniteBuildAsyncCacheTask* InOwner,
		const FIoHash& InIoHash)
		: FAsyncTask<FNaniteDisplacedMeshAsyncBuildWorker>(InOwner, InIoHash)
	{
	}
};

class FNaniteBuildAsyncCacheTask
{
public:
	FNaniteBuildAsyncCacheTask(
		const FIoHash& InKeyHash,
		FNaniteData* InData,
		UNaniteDisplacedMesh& InDisplacedMesh,
		const ITargetPlatform* TargetPlatform
	);

	inline void Wait()
	{
		if (bIsWaitingOnMeshCompilation)
		{
			WaitForDependenciesAndBeginCache();
		}

		if (BuildTask != nullptr)
		{
			BuildTask->EnsureCompletion();
		}

		Owner.Wait();
	}

	inline bool WaitWithTimeout(float TimeLimitSeconds)
	{
		if (bIsWaitingOnMeshCompilation)
		{
			if (!WaitForDependenciesAndBeginCacheWithTimeout(TimeLimitSeconds))
			{
				return false;
			}
		}

		if (BuildTask != nullptr && !BuildTask->WaitCompletionWithTimeout(TimeLimitSeconds))
		{
			return false;
		}

		return Owner.Poll();
	}

	inline bool Poll()
	{
		if (bIsWaitingOnMeshCompilation)
		{
			BeginCacheIfDependenciesAreFree();
			return false;
		}

		if (BuildTask && !BuildTask->IsDone())
		{
			return false;
		}

		return Owner.Poll();
	}

	inline void Cancel()
	{
		// Cancel the waiting on the static mesh build
		bIsWaitingOnMeshCompilation = false;

		if (BuildTask)
		{
			BuildTask->Cancel();
		}

		Owner.Cancel();
	}

	void Reschedule(FQueuedThreadPool* InThreadPool, EQueuedWorkPriority InPriority);

private:
	bool ShouldWaitForBaseMeshCompilation() const;

	void BeginCacheIfDependenciesAreFree();
	void WaitForDependenciesAndBeginCache();
	bool WaitForDependenciesAndBeginCacheWithTimeout(float TimeLimitSeconds);

	void BeginCache(const FIoHash& KeyHash);
	void EndCache(UE::DerivedData::FCacheGetValueResponse&& Response);
	bool BuildData(const UE::FSharedString& Name, const UE::DerivedData::FCacheKey& Key);

private:
	friend class FNaniteDisplacedMeshAsyncBuildWorker;
	TUniquePtr<FNaniteDisplacedMeshAsyncBuildTask> BuildTask;
	FNaniteData* Data;
	TWeakObjectPtr<UNaniteDisplacedMesh> WeakDisplacedMesh;

	// Raw for now (The compilation is protected by the NaniteDisplacedMeshEditorSubsystem (todo update this so that it is safe even when the editor subsystem is not present))
	FNaniteDisplacedMeshParams Parameters;

	UE::DerivedData::FRequestOwner Owner;
	TRefCountPtr<IExecutionResource> ExecutionResource;

	bool bIsWaitingOnMeshCompilation;
	FIoHash KeyHash;
};

FNaniteBuildAsyncCacheTask::FNaniteBuildAsyncCacheTask(
	const FIoHash& InKeyHash,
	FNaniteData* InData,
	UNaniteDisplacedMesh& InDisplacedMesh,
	const ITargetPlatform* TargetPlatform
)
	: Data(InData)
	, WeakDisplacedMesh(&InDisplacedMesh)
	, Parameters(InDisplacedMesh.Parameters)
	// Once we pass the BeginCache throttling gate, we want to finish as fast as possible
	// to avoid holding on to memory for a long time. We use the high priority since it will go fast,
	// but also it will avoid starving the critical threads in the subsequent task.
	, Owner(UE::DerivedData::EPriority::High)
	, bIsWaitingOnMeshCompilation(ShouldWaitForBaseMeshCompilation())
	, KeyHash(InKeyHash)
{
	// Fold the global default triangle cap (r.NaniteDisplacedMesh.DefaultMaxTriangleCount) into this build's
	// parameters up front, here on the game/cook thread where the CVar is available. The async build reads
	// Parameters.MaxTriangleCount (tessellator budget in DisplaceNaniteMesh + the DAG trim below), so baking
	// the effective value into this copy keeps the build in agreement with the DDC key without the out-of-line
	// worker ever touching the CVar. A per-asset value > 0 is returned unchanged, so this is a no-op for it.
	Parameters.MaxTriangleCount = UE::NaniteDisplacedMesh::Private::GetEffectiveMaxTriangleCount(Parameters);

	/**
	 * Unfortunately our async builds are not made to handle the assets that use data from other assets
	 * This will delay the start of the actual cache until the build of the base static is done
	 * This will fix a race condition with the static mesh build without blocking the game thread by default.
	 * Note: This is not a perfect solution since it also delay the DDC data pull.
	 */
	if (!bIsWaitingOnMeshCompilation)
	{
		BeginCache(InKeyHash);
	}
}

static FStaticMeshSourceModel& GetBaseMeshSourceModel(UStaticMesh& BaseMesh)
{
	const bool bHasHiResSourceModel = BaseMesh.GetPartial<FStaticMeshEditorData>().IsHiResMeshDescriptionValid();
	return bHasHiResSourceModel ? BaseMesh.GetPartial<FStaticMeshEditorData>().GetHiResSourceModel() : BaseMesh.GetPartial<FStaticMeshEditorData>().GetSourceModel(0);
}

void FNaniteDisplacedMeshAsyncBuildWorker::DoWork()
{
	using namespace UE::DerivedData;
	if (UNaniteDisplacedMesh* DisplacedMesh = Owner->WeakDisplacedMesh.Get())
	{
		// Grab any execution resources currently assigned to this worker so that we maintain
		// concurrency limit and memory pressure until the whole multi-step task is done.
		Owner->ExecutionResource = FExecutionResourceContext::Get();

		static const FCacheBucket Bucket("NaniteDisplacedMesh");
		GetCache().GetValue({ {{DisplacedMesh->GetPathName()}, {Bucket, IoHash}} }, Owner->Owner,
			  [Task = Owner](FCacheGetValueResponse&& Response) { Task->EndCache(MoveTemp(Response)); });
	}
}

bool FNaniteBuildAsyncCacheTask::ShouldWaitForBaseMeshCompilation() const 
{
	if (UNaniteDisplacedMesh* DisplacedMesh = WeakDisplacedMesh.Get())
	{
		// If the mesh is still waiting for a post load call, let it build it stuff first to avoid blocking the Game Thread
		if (DisplacedMesh->Parameters.BaseMesh->HasAnyFlags(RF_NeedPostLoad))
		{
			return true;
		}

		return DisplacedMesh->Parameters.BaseMesh->IsCompiling();
	}

	return false;
}

void FNaniteBuildAsyncCacheTask::BeginCacheIfDependenciesAreFree()
{
	if (UNaniteDisplacedMesh* DisplacedMesh = WeakDisplacedMesh.Get())
	{
		if (!ShouldWaitForBaseMeshCompilation())
		{
			bIsWaitingOnMeshCompilation = false;
			BeginCache(KeyHash);
		}
	}
	else
	{
		bIsWaitingOnMeshCompilation = false;
	}
}

void FNaniteBuildAsyncCacheTask::WaitForDependenciesAndBeginCache()
{
	if (UNaniteDisplacedMesh* DisplacedMesh = WeakDisplacedMesh.Get())
	{
		if (DisplacedMesh->Parameters.BaseMesh->HasAnyFlags(RF_NeedPostLoad))
		{
			DisplacedMesh->Parameters.BaseMesh->ConditionalPostLoad();
		}

		FStaticMeshCompilingManager::Get().FinishCompilation({DisplacedMesh->Parameters.BaseMesh});

		bIsWaitingOnMeshCompilation = false;
		BeginCache(KeyHash);
	}
	else
	{
		bIsWaitingOnMeshCompilation = false;
	}
}

bool FNaniteBuildAsyncCacheTask::WaitForDependenciesAndBeginCacheWithTimeout(float TimeLimitSeconds)
{
	if (UNaniteDisplacedMesh* DisplacedMesh = WeakDisplacedMesh.Get())
	{
		if (DisplacedMesh->Parameters.BaseMesh->IsCompiling() && !DisplacedMesh->Parameters.BaseMesh->AsyncTask->WaitCompletionWithTimeout(TimeLimitSeconds))
		{
			return false;
		}
	}

	// Performs any necessary cleanup now that the async task (if any) is complete
	WaitForDependenciesAndBeginCache();

	return true;
}

void FNaniteBuildAsyncCacheTask::BeginCache(const FIoHash& InKeyHash)
{
	using namespace UE::DerivedData;

	if (UNaniteDisplacedMesh* DisplacedMesh = WeakDisplacedMesh.Get())
	{
		// The build can start while another package waits for it; what it reads is a build input of this asset's package.
		UE_TRACK_REFERENCING_PACKAGE_SCOPED(DisplacedMesh, PackageAccessTrackingOps::NAME_CookerBuildObject);
		// Queue this launch through the thread pool so that we benefit from fair scheduling and memory throttling
		FQueuedThreadPool* ThreadPool = FNaniteDisplacedMeshCompilingManager::Get().GetThreadPool();
		EQueuedWorkPriority BasePriority = FNaniteDisplacedMeshCompilingManager::Get().GetBasePriority(DisplacedMesh);

		int64 RequiredMemory = -1;

		if (UE::NaniteDisplacedMesh::Private::CVarNaniteDisplacedMeshEstimate.GetValueOnAnyThread())
		{
			UStaticMesh* BaseMesh = Parameters.BaseMesh;

			if (IsValid(BaseMesh) && BaseMesh->GetPartial<FStaticMeshEditorData>().IsMeshDescriptionValid(0))
			{
				FStaticMeshSourceModel& SourceModel = GetBaseMeshSourceModel(*BaseMesh);
	
				if (SourceModel.StaticMeshDescriptionBulkData != nullptr)
				{
					FMeshDescriptionBulkData& BulkData = SourceModel.StaticMeshDescriptionBulkData->GetBulkData();
					RequiredMemory = static_cast<int64>(BulkData.GetBulkDataSize() * 1.5f);
				}
			}
		}

		check(BuildTask == nullptr);
		BuildTask = MakeUnique<FNaniteDisplacedMeshAsyncBuildTask>(this, InKeyHash);
		BuildTask->StartBackgroundTask(ThreadPool, BasePriority, EQueuedWorkFlags::DoNotRunInsideBusyWait, RequiredMemory, TEXT("NaniteDisplacedMesh"));
	}
}

void FNaniteBuildAsyncCacheTask::EndCache(UE::DerivedData::FCacheGetValueResponse&& Response)
{
	using namespace UE::DerivedData;

	if (Response.Status == EStatus::Ok)
	{
		Owner.LaunchTask(TEXT("NaniteDisplacedMeshSerialize"), [this, Value = MoveTemp(Response.Value)]
		{
			// Release execution resource as soon as the task is done
			ON_SCOPE_EXIT { ExecutionResource = nullptr; };

			if (UNaniteDisplacedMesh* DisplacedMesh = WeakDisplacedMesh.Get())
			{
				FSharedBuffer RecordData = Value.GetData().Decompress();
				FMemoryReaderView Ar(RecordData, /*bIsPersistent*/ true);
				Nanite::SerializeResources(Ar, *Data->ResourcesPtr, DisplacedMesh, /*bCooked*/ false);

				FStaticMeshSectionArray SMSections;
				Ar << SMSections;
				Data->MeshSections = Nanite::BuildMeshSections(SMSections);

				Data->MeshDataStats = UE::NaniteDisplacedMesh::Private::ReadMeshDataStatsTrailer(Ar);

				// The initialization of the resources is done by FNaniteDisplacedMeshCompilingManager to avoid race conditions
			}
		});
	}
	else if (Response.Status == EStatus::Error)
	{
		Owner.LaunchTask(TEXT("NaniteDisplacedMeshBuild"), [this, Name = Response.Name, Key = Response.Key]
		{
			// Release execution resource as soon as the task is done
			ON_SCOPE_EXIT { ExecutionResource = nullptr; };

			if (!BuildData(Name, Key))
			{
				return;
			}
			if (UNaniteDisplacedMesh* DisplacedMesh = WeakDisplacedMesh.Get())
			{
				InitNaniteResources(Data->ResourcesPtr);

				TArray64<uint8> RecordData;
				FMemoryWriter64 Ar(RecordData, /*bIsPersistent*/ true);
				Nanite::SerializeResources(Ar, *Data->ResourcesPtr, DisplacedMesh, /*bCooked*/ false);

				FStaticMeshSectionArray SMSections = Nanite::BuildStaticMeshSections(Data->MeshSections);
				Ar << SMSections;

				UE::NaniteDisplacedMesh::Private::WriteMeshDataStatsTrailer(Ar, Data->MeshDataStats.Get());

				GetCache().PutValue({ {Name, Key, FValue::Compress(MakeSharedBufferFromArray(MoveTemp(RecordData)))} }, Owner);

				// The initialization of the resources is done by FNaniteDisplacedMeshCompilingManager to avoid race conditions
			}
		});
	}
	else
	{
		// Release execution resource as soon as the task is done
		ExecutionResource = nullptr;
	}
}

bool FNaniteBuildAsyncCacheTask::BuildData(const UE::FSharedString& Name, const UE::DerivedData::FCacheKey& Key)
{
	using namespace UE::DerivedData;

	UNaniteDisplacedMesh* DisplacedMesh = WeakDisplacedMesh.Get();
	if (!DisplacedMesh)
	{
		return false;
	}

	TRACE_CPUPROFILER_EVENT_SCOPE(FNaniteBuildAsyncCacheTask::BuildData);

	Nanite::IBuilderModule& NaniteBuilderModule = Nanite::IBuilderModule::Get();

	ClearNaniteResources(Data->ResourcesPtr);
	Data->MeshSections.Empty();

	UStaticMesh* BaseMesh = Parameters.BaseMesh;

	if (!IsValid(BaseMesh))
	{
		UE_LOGF(LogNaniteDisplacedMesh, Error, "Cannot find a valid base mesh to build the displaced mesh asset.");
		return false;
	}

	if (!BaseMesh->GetPartial<FStaticMeshEditorData>().IsMeshDescriptionValid(0))
	{
		UE_LOGF(LogNaniteDisplacedMesh, Error, "Cannot find a valid mesh description to build the displaced mesh asset.");
		return false;
	}

	FStaticMeshSourceModel& SourceModel = GetBaseMeshSourceModel(*BaseMesh);
	
	FMeshDescription MeshDescription; 
	if (!SourceModel.CloneMeshDescription(MeshDescription))
	{
		UE_LOGF(LogNaniteDisplacedMesh, Error, "Cannot find a valid mesh description to build the displaced mesh asset.");
		return false;
	}

	// Note: We intentionally ignore BaseMesh->NaniteSettings so we don't couple against a mesh that may
	// not ever render as Nanite directly. It is expected that anyone using a Nanite displaced mesh asset
	// will always want Nanite unless the platform, runtime, or "Disallow Nanite" on SMC prevents it.
	FMeshNaniteSettings NaniteSettings;
	NaniteSettings.bEnabled = true;
	NaniteSettings.bExplicitTangents = BaseMesh->GetNaniteSettings().bExplicitTangents;	// TODO: Expose directly instead of inheriting from base mesh?
	NaniteSettings.TrimRelativeError = Parameters.RelativeError;

	FMeshBuildSettings& BuildSettings = SourceModel.BuildSettings;
	FMeshDescriptionHelper MeshDescriptionHelper(&BuildSettings);
	MeshDescriptionHelper.SetupRenderMeshDescription(BaseMesh, MeshDescription, true, NaniteSettings.bExplicitTangents);

	const FMeshSectionInfoMap BeforeBuildSectionInfoMap = BaseMesh->GetSectionInfoMap();
	const FMeshSectionInfoMap BeforeBuildOriginalSectionInfoMap = BaseMesh->GetOriginalSectionInfoMap();

	const int32 NumSourceModels = BaseMesh->GetPartial<FStaticMeshEditorData>().GetNumSourceModels();

	TArray<FMeshDescription> MeshDescriptions;
	MeshDescriptions.SetNum(NumSourceModels);

	Nanite::IBuilderModule::FInputMeshData InputMeshData;

	TArray<int32> RemapVerts;
	TArray<int32> WedgeMap;

	TArray<TArray<uint32>> PerSectionIndices;
	PerSectionIndices.AddDefaulted(MeshDescription.PolygonGroups().Num());

	FStaticMeshSectionArray StaticMeshSections;
	StaticMeshSections.Empty(MeshDescription.PolygonGroups().Num());

	FBoxSphereBounds MeshBounds;
	UE::Private::StaticMeshBuilder::BuildVertexBuffer(
		BaseMesh,
		MeshDescription,
		BuildSettings,
		WedgeMap,
		StaticMeshSections,
		PerSectionIndices,
		InputMeshData.Vertices,
		MeshDescriptionHelper.GetOverlappingCorners(),
		RemapVerts,
		MeshBounds,
		NaniteSettings.bExplicitTangents /* bNeedTangents */,
		false /* bNeedWedgeMap */
	);

#if NANITE_LOG_BUILD_CRC
	// Determinism diagnostic: CRC the raw post-BuildVertexBuffer position stream so we can
	// bisect "non-determinism comes from before displacement" vs "from within displacement".
	// Paired with DispMesh.BaseMesh.PostDisplace.Position CRC below — if these two CRCs
	// match across runs but the post-displace CRC differs, the displacement step itself is
	// the source. If pre-displace already differs, BuildVertexBuffer / MeshDescriptionHelper
	// is non-deterministic.
	UE_LOGF(LogNaniteDisplacedMesh, Log, "DispMesh.BaseMesh.PreDisplace.Position CRC %u (count=%d)",
		FCrc::MemCrc32(InputMeshData.Vertices.Position.GetData(),
			InputMeshData.Vertices.Position.Num() * InputMeshData.Vertices.Position.GetTypeSize()),
		InputMeshData.Vertices.Position.Num());
#endif

	if (Owner.IsCanceled())
	{
		return false;
	}

	const uint32 NumTextureCoord = MeshDescription.VertexInstanceAttributes().GetAttributesRef<FVector2f>(MeshAttribute::VertexInstance::TextureCoordinate).GetNumChannels();

	// Only the render data and vertex buffers will be used from now on unless we have more than one source models
	// This will help with memory usage for Nanite Mesh by releasing memory before doing the build
	MeshDescription.Empty();

	TArray<uint32> CombinedIndices;
	bool bNeeds32BitIndices = false;
	UE::Private::StaticMeshBuilder::BuildCombinedSectionIndices(
		PerSectionIndices,
		StaticMeshSections,
		InputMeshData.TriangleIndices,
		bNeeds32BitIndices
	);

#if NANITE_LOG_BUILD_CRC
	// Determinism diagnostic: indices should be identical across runs of the same mesh.
	// If this CRC differs while pre-displace positions also differ, the mesh-description
	// → vertex-buffer conversion is non-deterministic (e.g., section-iteration order).
	UE_LOGF(LogNaniteDisplacedMesh, Log, "DispMesh.BaseMesh.Indices CRC %u (count=%d)",
		FCrc::MemCrc32(InputMeshData.TriangleIndices.GetData(),
			InputMeshData.TriangleIndices.Num() * InputMeshData.TriangleIndices.GetTypeSize()),
		InputMeshData.TriangleIndices.Num());
#endif

	if (Owner.IsCanceled())
	{
		return false;
	}

	InputMeshData.Sections = Nanite::BuildMeshSections(StaticMeshSections);

	// Nanite build requires the section material indices to have already been resolved from the SectionInfoMap
	// as the indices are baked into the FMaterialTriangles.
	for (int32 SectionIndex = 0; SectionIndex < InputMeshData.Sections.Num(); SectionIndex++)
	{
		InputMeshData.Sections[SectionIndex].MaterialIndex = BaseMesh->GetSectionInfoMap().Get(0, SectionIndex).MaterialIndex;
	}
	
	{
		InputMeshData.MaterialIndices.Reserve( InputMeshData.TriangleIndices.Num() / 3 );

		for (const Nanite::FMeshDataSection& Section : InputMeshData.Sections)
		{
			if (Section.NumTriangles > 0)
			{
				Data->MeshSections.Add(Section);
			}

			for (uint32 TriIndex = 0; TriIndex < Section.NumTriangles; ++TriIndex)
			{
				InputMeshData.MaterialIndices.Add(Section.MaterialIndex);
			}
		}
	}

	// Perform displacement mapping against base mesh using supplied parameterization
	if (!UE::NaniteDisplacedMesh::DisplaceNaniteMesh(
			Parameters,
			InputMeshData.Vertices,
			InputMeshData.TriangleIndices,
			InputMeshData.MaterialIndices,
			InputMeshData.VertexBounds)
		)
	{
		UE_LOGF(LogNaniteDisplacedMesh, Error, "Failed to build perform displacement mapping for Nanite displaced mesh asset.");
		return false;
	}

#if NANITE_LOG_BUILD_CRC
	// Determinism diagnostic: positions and indices both post-displacement. If pre-displace
	// CRC matched but this differs, DisplaceNaniteMesh (the AdaptiveTessellator + crack-free
	// + displacement-apply pipeline) is the non-determinism source. Index count may rise
	// here because tessellation can subdivide triangles.
	UE_LOGF(LogNaniteDisplacedMesh, Log, "DispMesh.BaseMesh.PostDisplace.Position CRC %u (count=%d)",
		FCrc::MemCrc32(InputMeshData.Vertices.Position.GetData(),
			InputMeshData.Vertices.Position.Num() * InputMeshData.Vertices.Position.GetTypeSize()),
		InputMeshData.Vertices.Position.Num());
	UE_LOGF(LogNaniteDisplacedMesh, Log, "DispMesh.BaseMesh.PostDisplace.Indices CRC %u (count=%d)",
		FCrc::MemCrc32(InputMeshData.TriangleIndices.GetData(),
			InputMeshData.TriangleIndices.Num() * InputMeshData.TriangleIndices.GetTypeSize()),
		InputMeshData.TriangleIndices.Num());
#endif

	if (Owner.IsCanceled())
	{
		return false;
	}

	InputMeshData.TriangleCounts.Add(InputMeshData.TriangleIndices.Num() / 3);
	InputMeshData.NumTexCoords = NumTextureCoord;

	// Enforce the triangle budget through Nanite's existing DAG trim. FClusterDAG::FindCut takes the min of the
	// relative-error target (TrimRelativeError, above) and this triangle-count target, so the mesh is trimmed to
	// whichever is coarser. KeepPercentTriangles is relative to the post-tessellation input triangle count.
	if (Parameters.MaxTriangleCount > 0)
	{
		const int32 NumTessellatedTriangles = InputMeshData.TriangleIndices.Num() / 3;
		NaniteSettings.KeepPercentTriangles = NumTessellatedTriangles > 0
			? FMath::Clamp((float)Parameters.MaxTriangleCount / (float)NumTessellatedTriangles, 0.0f, 1.0f)
			: 1.0f;
	}

	// Pass displaced mesh over to Nanite to build the bulk data
	Data->MeshDataStats = MakePimpl<Nanite::FNaniteMeshDataStats>();
	if (!NaniteBuilderModule.Build(
			*Data->ResourcesPtr.Get(),
			InputMeshData,
			nullptr, // OutFallbackMeshData
			nullptr, // OutRayTracingFallbackMeshData
			nullptr, // RayTracingFallbackBuildSettings
			NaniteSettings,
			nullptr, // AssemblyData
			Data->MeshDataStats.Get()) // diagnostic byte breakdown, carried through the DDC value below
		)
	{
		UE_LOGF(LogNaniteDisplacedMesh, Error, "Failed to build Nanite for displaced mesh asset.");
		return false;
	}

	if (Owner.IsCanceled())
	{
		return false;
	}

	return true;
}

void FNaniteBuildAsyncCacheTask::Reschedule(FQueuedThreadPool* InThreadPool, EQueuedWorkPriority InPriority)
{
	if (BuildTask)
	{
		BuildTask->Reschedule(InThreadPool, InPriority);
	}
}

void FNaniteDisplacedMeshParams::ClearInvalidAssetsForDisplacement()
{
	for (FNaniteDisplacedMeshDisplacementMap& DisplacementMap : DisplacementMaps)
	{
		if (!CanUseAssetForDisplacement(DisplacementMap.Texture))
		{
			DisplacementMap.Texture = nullptr;
		}
	}

	if (!CanUseAssetForDisplacement(BaseMesh))
	{
		BaseMesh = nullptr;
	}
}

bool FNaniteDisplacedMeshParams::IsDisplacementRequired() const
{
	// We always need a valid base mesh for displacement, and non-zero magnitude on at least one displacement map
	bool bApplyDisplacement = false;
	for (const FNaniteDisplacedMeshDisplacementMap& DisplacementMap : DisplacementMaps)
	{
		bApplyDisplacement = bApplyDisplacement || (DisplacementMap.Magnitude > 0.0f && CanUseAssetForDisplacement(DisplacementMap.Texture));
	}

	if (!CanUseAssetForDisplacement(BaseMesh) || !bApplyDisplacement || RelativeError <= 0.0f)
	{
		return false;
	}

	return true;
}

bool FNaniteDisplacedMeshParams::CanUseAssetForDisplacement(const UObject* InAsset)
{
	if (!IsValid(InAsset))
	{
		return false;
	}

	if (UPackage* AssetPackage = InAsset->GetPackage())
	{
		if (AssetPackage->HasAnyPackageFlags(PKG_Cooked))
		{
			return false;
		}
	}
	else
	{
		return false;
	}

	return true;
}

bool FValidatedNaniteDisplacedMeshParams::IsDisplacementRequired() const
{
	// We always need a valid base mesh for displacement, and non-zero magnitude on at least one displacement map
	bool bApplyDisplacement = false;
	for (const FNaniteDisplacedMeshDisplacementMap& DisplacementMap : ValidatedParams.DisplacementMaps)
	{
		bApplyDisplacement = bApplyDisplacement || (DisplacementMap.Magnitude > 0.0f && IsValid(DisplacementMap.Texture));
	}

	if (!IsValid(ValidatedParams.BaseMesh) || !bApplyDisplacement || ValidatedParams.RelativeError <= 0.0f)
	{
		return false;
	}

	return true;
}

UNaniteDisplacedMesh::FOnNaniteDisplacmentMeshDependenciesChanged UNaniteDisplacedMesh::OnDependenciesChanged;

#endif


UNaniteDisplacedMesh::UNaniteDisplacedMesh(const FObjectInitializer& Init)
: Super(Init)
{
	ClearNaniteResources(Data.ResourcesPtr);
}

void UNaniteDisplacedMesh::Serialize(FArchive& Ar)
{
	Super::Serialize(Ar);

	if (Ar.IsFilterEditorOnly() && !Ar.IsObjectReferenceCollector() && !Ar.ShouldSkipBulkData())
	{
	#if WITH_EDITOR
		if (Ar.IsCooking())
		{
			bool bPublished = false;
			const FNaniteData* CookedData = nullptr;
			{
				FReadScopeLock ReadLock(CookedDataLock);
				if (const FNaniteData* const* PublishedData = CookedDataByPlatform.Find(Ar.CookingTarget()))
				{
					bPublished = true;
					CookedData = *PublishedData;
				}
			}

			if (!bPublished && IsInGameThread())
			{
				// Nothing is published for objects the cooker never polled, such as objects created during another object's
				// PreSave. Saves on the game thread build the data synchronously.
				if (IsCompiling())
				{
					FNaniteDisplacedMeshCompilingManager::Get().FinishCompilation({this});
				}
				bPublished = true;
				CookedData = &CacheDerivedData(Ar.CookingTarget());
			}

			if (bPublished)
			{
				// Saving resources temporarily changes their bulk data flags, so empty data is local to each save instead of
				// shared between concurrent saves of different meshes.
				FNaniteData EmptyData;
				if (!CookedData)
				{
					InitNaniteResources(EmptyData.ResourcesPtr);
					CookedData = &EmptyData;
				}

				Nanite::SerializeResources(Ar, *CookedData->ResourcesPtr, this, /*bCooked*/ true);

				FStaticMeshSectionArray SMSections;
				SMSections = Nanite::BuildStaticMeshSections(CookedData->MeshSections);
				Ar << SMSections;
			}
			else
			{
				UE_LOGF(LogNaniteDisplacedMesh, Error, "Nanite displaced mesh '%ls' (%ls) has no cooked data for %ls; it was saved off the game thread before IsCachedCookedPlatformDataLoaded succeeded.",
					*GetPathName(), *GetClass()->GetName(), *Ar.CookingTarget()->PlatformName());
				Ar.SetError();
			}
		}
		else
	#endif
		{
			InitNaniteResources(Data.ResourcesPtr);
			Nanite::SerializeResources(Ar, *Data.ResourcesPtr, this, /*bCooked*/ true);

			FStaticMeshSectionArray SMSections;
			Ar << SMSections;
#if WITH_EDITORONLY_DATA
			Data.MeshSections = Nanite::BuildMeshSections(SMSections);
#endif
		}
	}
}

void UNaniteDisplacedMesh::PostLoad()
{
	InitNaniteResources(Data.ResourcesPtr);

	if (FApp::CanEverRender())
	{
		// Only valid for cooked builds or assets
		if (Data.ResourcesPtr->PageStreamingStates.Num() > 0)
		{
			InitResources();
		}
	#if WITH_EDITOR
		else if (ITargetPlatform* RunningPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform())
		{
			Parameters.ClearInvalidAssetsForDisplacement();
			BeginCacheDerivedData(RunningPlatform);
			OnDependenciesChanged.Broadcast(this);
		}
	#endif
	}

	Super::PostLoad();
}

void UNaniteDisplacedMesh::BeginDestroy()
{
	Super::BeginDestroy();

	ReleaseResources();

	#if WITH_EDITOR
		OnDependenciesChanged.Broadcast(this);
	#endif
}

bool UNaniteDisplacedMesh::IsReadyForFinishDestroy()
{
	if (!Super::IsReadyForFinishDestroy())
	{
		return false;
	}

#if WITH_EDITOR
	if (!TryCancelAsyncTasks())
	{
		return false;
	}
#endif

	return ReleaseResourcesFence.IsFenceComplete();
}

bool UNaniteDisplacedMesh::NeedsLoadForTargetPlatform(const ITargetPlatform* TargetPlatform) const
{
	return DoesTargetPlatformSupportNanite(TargetPlatform);
}

void UNaniteDisplacedMesh::InitResources()
{
	if (!FApp::CanEverRender())
	{
		return;
	}

	if (!bIsInitialized)
	{
		Nanite::InitResources(*Data.ResourcesPtr, this);
		bIsInitialized = true;
	}
}

void UNaniteDisplacedMesh::ReleaseResources()
{
	if (!bIsInitialized)
	{
		return;
	}

	if (Nanite::ReleaseResources(*Data.ResourcesPtr))
	{
		// Make sure the renderer is done processing the command,
		// and done using the Nanite resources before we overwrite the data.
		ReleaseResourcesFence.BeginFence();
	}

	bIsInitialized = false;
}

#if WITH_EDITOR
// PostLoad and finished builds init the resources, and PostLoad starts the editor build, only when the process can render.
UE::RenderCore::FOnRenderingAvailableRegistration UNaniteDisplacedMesh::RenderingAvailableRegistration(ERenderingAvailablePhase::Resources, &UNaniteDisplacedMesh::HandleRenderingAvailable);

void UNaniteDisplacedMesh::HandleRenderingAvailable()
{
	UE::RenderCore::RedoForAllObjects<UNaniteDisplacedMesh>([](UNaniteDisplacedMesh& Mesh)
	{
		if (Mesh.bIsInitialized)
		{
			return;
		}
		// A running-platform build in flight is still writing Data, and inits the resources when it finishes.
		const bool bBuildInFlight = Mesh.CacheTasksByKeyHash.Contains(Mesh.DataKeyHash);
		if (!bBuildInFlight && !Mesh.DivertedRunningPlatformKeyHash.IsZero())
		{
			// Data is stale while a newer running-platform build is diverted because a cook publishes Data.
			Mesh.RebuildDivertedRunningPlatformData();
		}
		else if (!bBuildInFlight && Mesh.Data.ResourcesPtr->PageStreamingStates.Num() > 0)
		{
			Mesh.InitResources();
		}
		// Builds for other platforms write their own data and can clear unpublished Data without rebuilding it.
		else if (!bBuildInFlight)
		{
			if (ITargetPlatform* RunningPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform())
			{
				Mesh.Parameters.ClearInvalidAssetsForDisplacement();
				// Nothing builds the empty Data, so a key it holds is stale: a build for another platform clears unpublished
				// Data without resetting it, and BeginCacheDerivedData would take the matching key as built.
				if (Mesh.CookedDataByPlatform.FindKey(&Mesh.Data) == nullptr)
				{
					Mesh.DataKeyHash = FIoHash();
				}
				const FIoHash KeyHash = Mesh.CreateDerivedDataKeyHash(RunningPlatform);
				if (!KeyHash.IsZero() && KeyHash != Mesh.DataKeyHash && Mesh.DataByPlatformKeyHash.Contains(KeyHash))
				{
					// A cook for another platform with the running platform's key holds its data, which BeginCacheDerivedData
					// would also take as built. As diverted running-platform data, it is rebuilt into Data now, or once no
					// platform publishes it.
					Mesh.DivertedRunningPlatformKeyHash = KeyHash;
					Mesh.RebuildDivertedRunningPlatformData();
				}
				else
				{
					Mesh.BeginCacheDerivedData(RunningPlatform);
				}
			}
		}
		// PostLoad registers a loaded mesh's dependencies with the editor along with the build it skipped, and whatever built
		// Data or is building it since need not have.
		if (Mesh.HasAnyFlags(RF_WasLoaded))
		{
			OnDependenciesChanged.Broadcast(&Mesh);
		}
	});
}
#endif // WITH_EDITOR

bool UNaniteDisplacedMesh::HasValidNaniteData() const
{
	return bIsInitialized && Data.ResourcesPtr->PageStreamingStates.Num() > 0;
}

#if WITH_EDITOR

void UNaniteDisplacedMesh::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Parameters.ClearInvalidAssetsForDisplacement();

	Super::PostEditChangeProperty(PropertyChangedEvent);

	OnDependenciesChanged.Broadcast(this);

	// TODO: Add delegates for begin and end build events to safely reload scene proxies, etc.

	// Synchronously build the new data. This calls InitResources.
	ITargetPlatform* RunningPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	BeginCacheDerivedData(RunningPlatform);
}

void UNaniteDisplacedMesh::BeginCacheForCookedPlatformData(const ITargetPlatform* TargetPlatform)
{
	Super::BeginCacheForCookedPlatformData(TargetPlatform);
	BeginCacheDerivedData(TargetPlatform);
}

bool UNaniteDisplacedMesh::IsCachedCookedPlatformDataLoaded(const ITargetPlatform* TargetPlatform)
{
	// Starts the build if the inputs changed after BeginCacheForCookedPlatformData, so the data published below is the data
	// a save would build.
	const FIoHash KeyHash = BeginCacheDerivedData(TargetPlatform);
	if (!KeyHash.IsZero())
	{
		if (!PollCacheDerivedData(KeyHash))
		{
			return false;
		}

		EndCacheDerivedData(KeyHash);
	}

	PublishCookedData(TargetPlatform, KeyHash);
	return true;
}

void UNaniteDisplacedMesh::PublishCookedData(const ITargetPlatform* TargetPlatform, const FIoHash& KeyHash)
{
	// Resolves the key the way CacheDerivedData does. A zero key that is not the main data's key (a platform without
	// Nanite while the editor built running-platform data) has empty data, published as null.
	FNaniteData* CookedData = nullptr;
	if (DataKeyHash == KeyHash)
	{
		CookedData = &Data;
	}
	else if (const TUniquePtr<FNaniteData>* PlatformData = DataByPlatformKeyHash.Find(KeyHash))
	{
		CookedData = PlatformData->Get();
	}

	if (CookedData)
	{
		InitNaniteResources(CookedData->ResourcesPtr);
	}

	FWriteScopeLock WriteLock(CookedDataLock);
	if (CookedData || KeyHash.IsZero())
	{
		CookedDataByPlatform.Add(TargetPlatform, CookedData);
	}
	else
	{
		CookedDataByPlatform.Remove(TargetPlatform);
	}
}

void UNaniteDisplacedMesh::ClearCachedCookedPlatformData(const ITargetPlatform* TargetPlatform)
{
	Super::ClearCachedCookedPlatformData(TargetPlatform);

	{
		FWriteScopeLock WriteLock(CookedDataLock);
		CookedDataByPlatform.Remove(TargetPlatform);
	}
	RebuildDivertedRunningPlatformData();
}

void UNaniteDisplacedMesh::ClearAllCachedCookedPlatformData()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UNaniteDisplacedMesh::ClearAllCachedCookedPlatformData);

	{
		FWriteScopeLock WriteLock(CookedDataLock);
		CookedDataByPlatform.Empty();
	}

	// This is not ideal because we must wait for the tasks to finish or be canceled. They might work with an ptr to the FNaniteData contained in the DataByPlatformKeyHash map and we can't safely disarm them at moment. 
	if (!TryCancelAsyncTasks())
	{
		FinishAsyncTasks();
	}

	/**
	 * TryCancelAsyncTasks or FinishAsyncTasks should have been able to clear all tasks.If any tasks remain
	 * then they must still be running, and we would crash when attempting to delete them.
	 */
	check(CacheTasksByKeyHash.IsEmpty()); 

	DataByPlatformKeyHash.Empty();
	Super::ClearAllCachedCookedPlatformData();
	RebuildDivertedRunningPlatformData();
}

void UNaniteDisplacedMesh::RebuildDivertedRunningPlatformData()
{
	if (DivertedRunningPlatformKeyHash.IsZero() || CookedDataByPlatform.FindKey(&Data) != nullptr)
	{
		return;
	}

	const FIoHash KeyHash = DivertedRunningPlatformKeyHash;
	const TUniquePtr<FNaniteData>* RunningPlatformData = DataByPlatformKeyHash.Find(KeyHash);
	if (RunningPlatformData && CookedDataByPlatform.FindKey(RunningPlatformData->Get()) != nullptr)
	{
		// Another platform with the same key still publishes it; retried when that platform is cleared.
		return;
	}

	// Only the game thread writes CookedDataByPlatform, so nothing reads Data or the entry now.
	DivertedRunningPlatformKeyHash = FIoHash();
	EndCacheDerivedData(KeyHash);
	DataByPlatformKeyHash.Remove(KeyHash);
	BeginCacheDerivedData(GetTargetPlatformManagerRef().GetRunningTargetPlatform());
}

FDelegateHandle UNaniteDisplacedMesh::RegisterOnRenderingDataChanged(const FOnRebuild& Delegate)
{
	return OnRenderingDataChanged.Add(Delegate);
}

void UNaniteDisplacedMesh::UnregisterOnRenderingDataChanged(FDelegateUserObject Unregister)
{
	OnRenderingDataChanged.RemoveAll(Unregister);
}

void UNaniteDisplacedMesh::UnregisterOnRenderingDataChanged(FDelegateHandle Handle)
{
	OnRenderingDataChanged.Remove(Handle);
}

void UNaniteDisplacedMesh::NotifyOnRenderingDataChanged()
{
	OnRenderingDataChanged.Broadcast();
}

namespace UE::NaniteDisplacedMesh::Private
{
	// Diagnostic salt used by determinism-investigation tools (DumpNaniteFingerprint -Iterations).
	// Set/cleared by UNaniteDisplacedMesh::SetDiagnosticDDCKeySalt; sequential set→build→wait
	// usage means no concurrent access in practice, so a plain static FString is sufficient.
	static FString GDiagnosticDDCKeySalt;
}

void UNaniteDisplacedMesh::SetDiagnosticDDCKeySalt(FStringView Salt)
{
	UE::NaniteDisplacedMesh::Private::GDiagnosticDDCKeySalt = FString(Salt);
}

FString UNaniteDisplacedMesh::GetDiagnosticDDCKeySalt()
{
	return UE::NaniteDisplacedMesh::Private::GDiagnosticDDCKeySalt;
}

FIoHash UNaniteDisplacedMesh::CreateDerivedDataKeyHash(const ITargetPlatform* TargetPlatform)
{
	if (!DoesTargetPlatformSupportNanite(TargetPlatform) || !Parameters.IsDisplacementRequired())
	{
		return FIoHash::Zero;
	}

	FMemoryHasherBlake3 Writer;

	FGuid DisplacedMeshVersionGuid(0x30E6E166, 0xB41F49F7, 0xBD245D08, 0x62B124DB);
	Writer << DisplacedMeshVersionGuid;

	FGuid NaniteVersionGuid = FDevSystemGuids::GetSystemGuid(FDevSystemGuids::Get().NANITE_DERIVEDDATA_VER);
	Writer << NaniteVersionGuid;

	const FStaticMeshLODSettings& PlatformLODSettings = TargetPlatform->GetStaticMeshLODSettings();

	if (FNaniteDisplacedMeshParams::CanUseAssetForDisplacement(Parameters.BaseMesh))
	{
		const FStaticMeshLODGroup& LODGroup = PlatformLODSettings.GetLODGroup(Parameters.BaseMesh->GetLODGroup());
		FString StaticMeshKey = UE::Private::StaticMesh::BuildStaticMeshDerivedDataKey(TargetPlatform, Parameters.BaseMesh, LODGroup);
		Writer << StaticMeshKey;
	}

	Writer << Parameters.RelativeError;

	// Hash the effective cap, not the raw stored value: this folds in the global default
	// (r.NaniteDisplacedMesh.DefaultMaxTriangleCount) so that setting it per project changes the key for
	// every displaced mesh - forcing a capped rebuild at cook with no resave. When both the per-asset value
	// and the CVar are 0 the effective value is 0 and this block is skipped, so current assets keep their
	// existing key (no DDC invalidation). A per-asset value > 0 hashes identically to before.
	int32 EffectiveMaxTriangleCount = UE::NaniteDisplacedMesh::Private::GetEffectiveMaxTriangleCount(Parameters);
	if (EffectiveMaxTriangleCount != 0 || Parameters.MinFeatureSize != 0.0f)
	{
		// Version guid so these optional settings are distinguishable in the key stream, and so default
		// (0/0) meshes keep the existing key (no DDC invalidation for current assets).
		FGuid TessellationLimitsGuid(0x3b8e2d1f, 0x6a94c057, 0xe21f7d38, 0x9c5a04b6);
		Writer << TessellationLimitsGuid;
		Writer << EffectiveMaxTriangleCount;
		Writer << Parameters.MinFeatureSize;
	}

	for( auto& DisplacementMap : Parameters.DisplacementMaps )
	{
		if (FNaniteDisplacedMeshParams::CanUseAssetForDisplacement(DisplacementMap.Texture))
		{
			FGuid TextureId = DisplacementMap.Texture->GetPartial<FTextureBuildData>().Source.GetId();
			Writer << TextureId;
			Writer << DisplacementMap.Texture->AddressX;
			Writer << DisplacementMap.Texture->AddressY;

			if (DisplacementMap.Texture->AddressX == TA_Mirror || DisplacementMap.Texture->AddressY == TA_Mirror)
			{
				// TA_Mirror sampling was fixed (previously sampled as wrap). The stored AddressX/AddressY value is
				// unchanged, so mix in a version guid to invalidate cached mirror-tiled meshes. Only written when a
				// map actually uses mirror addressing, so wrap/clamp meshes keep their existing key (no recook).
				FGuid MirrorAddressFixGuid(0x1d7f4a2c, 0x8b3e6091, 0xa45c2f78, 0x0e91d6b3);
				Writer << MirrorAddressFixGuid;
			}
		}

		Writer << DisplacementMap.Magnitude;
		Writer << DisplacementMap.Center;
		if (DisplacementMap.UVChannel != 0 || DisplacementMap.MaskUVChannel != 1)
		{
			// Serializing a unique guid here to differenciate these optional settings being
			// serialized from potential future bools that could be added to the serialization past this point.
			FGuid CustomUVChannelGuid(0x52fe3faf, 0xff02595b, 0x65b59ac1, 0x458d62f5);
			Writer << CustomUVChannelGuid;
			Writer << DisplacementMap.UVChannel;
			Writer << DisplacementMap.MaskUVChannel;
		}

		if (DisplacementMap.UVScale != FVector2f(1.0f, 1.0f) || DisplacementMap.UVBias != FVector2f(0.0f, 0.0f))
		{
			// Unique guid (as above) so these optional settings are distinguishable in the key stream, and
			// so default (1,1)/(0,0) maps keep the existing key (no DDC invalidation for current assets).
			FGuid UVTransformGuid(0x7a3c1e94, 0x4d2b5f81, 0x9e0a6c37, 0x12f8b4d6);
			Writer << UVTransformGuid;
			Writer << DisplacementMap.UVScale.X;
			Writer << DisplacementMap.UVScale.Y;
			Writer << DisplacementMap.UVBias.X;
			Writer << DisplacementMap.UVBias.Y;
		}
	}

#if PLATFORM_CPU_ARM_FAMILY
	// Separate out arm keys as x64 and arm64 clang do not generate the same data for a given
	// input. Add the arm specifically so that a) we avoid rebuilding the current DDC and
	// b) we can remove it once we get arm64 to be consistent.
	FString ArmSuffix(TEXT("_arm64"));
	Writer << ArmSuffix;
#endif

	// Optional diagnostic salt to force the DDC key to differ across otherwise-identical
	// builds. Used by DumpNaniteFingerprint -Iterations to make each iteration a natural
	// cache miss so the builder actually runs. Intentionally not surfaced in
	// GetDerivedDataKeyDescription so the description stays comparable across iterations.
	FString DiagnosticSalt = GetDiagnosticDDCKeySalt();
	if (!DiagnosticSalt.IsEmpty())
	{
		Writer << DiagnosticSalt;
	}

	return Writer.Finalize();
}

FIoHash UNaniteDisplacedMesh::BeginCacheDerivedData(const ITargetPlatform* TargetPlatform)
{
	const FIoHash KeyHash = CreateDerivedDataKeyHash(TargetPlatform);

	if (KeyHash.IsZero() || DataKeyHash == KeyHash || DataByPlatformKeyHash.Contains(KeyHash))
	{
		return KeyHash;
	}

	// Make sure we finish the previous build before starting another one
	UNaniteDisplacedMesh* LValueThis = this;
	FNaniteDisplacedMeshCompilingManager::Get().FinishCompilation(TArrayView<UNaniteDisplacedMesh* const>(&LValueThis, 1));

	// Published data must not change while cook saves may read it, so a new key builds into its own entry instead.
	// Only the game thread writes CookedDataByPlatform.
	const bool bDataPublished = CookedDataByPlatform.FindKey(&Data) != nullptr;
	if (!bDataPublished)
	{
		// Make sure the GPU is no longer referencing the current Nanite resource data.
		ReleaseResources();
		ReleaseResourcesFence.Wait();
		ClearNaniteResources(Data.ResourcesPtr);
		Data.MeshSections.Empty();

		NotifyOnRenderingDataChanged();
	}

	FNaniteData* TargetData = nullptr;
	if (TargetPlatform->IsRunningPlatform() && !bDataPublished)
	{
		DataKeyHash = KeyHash;
		TargetData = &Data;
	}
	else
	{
		if (TargetPlatform->IsRunningPlatform())
		{
			DivertedRunningPlatformKeyHash = KeyHash;
		}
		TargetData = DataByPlatformKeyHash.Emplace(KeyHash, MakeUnique<FNaniteData>()).Get();
	}

	InitNaniteResources(TargetData->ResourcesPtr);
	CacheTasksByKeyHash.Emplace(KeyHash, MakePimpl<FNaniteBuildAsyncCacheTask>(KeyHash, TargetData, *this, TargetPlatform));

	// The compiling manager provides throttling, notification manager, etc... for the asset being built.
	FNaniteDisplacedMeshCompilingManager::Get().AddNaniteDisplacedMeshes({this});

	return KeyHash;
}

void UNaniteDisplacedMesh::FinishAsyncTasks()
{
	for (auto It = CacheTasksByKeyHash.CreateIterator(); It; ++It)
	{
		It->Value->Wait();
		It.RemoveCurrent();
	}
}

bool UNaniteDisplacedMesh::IsCompiling() const
{
	return CacheTasksByKeyHash.Num() > 0;
}

bool UNaniteDisplacedMesh::TryCancelAsyncTasks()
{
	bool bHadCachedTaskForRunningPlatform = CacheTasksByKeyHash.Contains(DataKeyHash);
	
	for (auto It = CacheTasksByKeyHash.CreateIterator(); It; ++It)
	{
		if (It->Value->Poll())
		{
			It.RemoveCurrent();
		}
		else
		{
			It->Value->Cancel();

			// Try to see if we can remove the task now that it might have been canceled
			if (It->Value->Poll())
			{
				It.RemoveCurrent();
			}
		}
	}
	

	if (bHadCachedTaskForRunningPlatform && !CacheTasksByKeyHash.Contains(DataKeyHash))
	{
		// Reset the cached Key for the running platform since we won't have any rendering data
		DataKeyHash = FIoHash();
	}

	return CacheTasksByKeyHash.IsEmpty();
}

bool UNaniteDisplacedMesh::WaitForAsyncTasks(float TimeLimitSeconds)
{
	double StartTimeSeconds = FPlatformTime::Seconds();
	for (auto& Pair : CacheTasksByKeyHash)
	{
		// Clamp to 0 as it implies polling
		const float TimeLimit = FMath::Min(0.0f, TimeLimitSeconds - (FPlatformTime::Seconds() - StartTimeSeconds));
		if (!Pair.Value->WaitWithTimeout(TimeLimit))
		{
			return false;
		}
	}
	return true;
}

bool UNaniteDisplacedMesh::IsAsyncTaskComplete() const
{
	for (auto& Pair : CacheTasksByKeyHash)
	{
		if (!Pair.Value->Poll())
		{
			return false;
		}
	}

	return true;
}

void UNaniteDisplacedMesh::Reschedule(FQueuedThreadPool* InThreadPool, EQueuedWorkPriority InPriority)
{
	for (auto& Pair : CacheTasksByKeyHash)
	{
		Pair.Value->Reschedule(InThreadPool, InPriority);
	}
}

bool UNaniteDisplacedMesh::PollCacheDerivedData(const FIoHash& KeyHash) const
{
	if (KeyHash.IsZero())
	{
		return true;
	}

	if (const TPimplPtr<FNaniteBuildAsyncCacheTask>* Task = CacheTasksByKeyHash.Find(KeyHash))
	{
		return (*Task)->Poll();
	}

	return true;
}

void UNaniteDisplacedMesh::EndCacheDerivedData(const FIoHash& KeyHash)
{
	if (KeyHash.IsZero())
	{
		return;
	}

	TPimplPtr<FNaniteBuildAsyncCacheTask> Task;
	if (CacheTasksByKeyHash.RemoveAndCopyValue(KeyHash, Task))
	{
		Task->Wait();
	}
}

FString UNaniteDisplacedMesh::GetDerivedDataKeyDescription(const ITargetPlatform* TargetPlatform) const
{
	if (!TargetPlatform || !DoesTargetPlatformSupportNanite(TargetPlatform) || !Parameters.IsDisplacementRequired())
	{
		return FString();
	}

	// Mirrors CreateDerivedDataKeyHash above. Anything that goes into the Blake3 hasher
	// there should appear as a labeled line here. Keep the two in sync.
	FString Out;
	const FGuid DisplacedMeshVersionGuid(0x30E6E166, 0xB41F49F7, 0xBD245D08, 0x62B124DB);
	Out += FString::Printf(TEXT("displaced_mesh_version_guid = %s\n"), *DisplacedMeshVersionGuid.ToString());

	const FGuid NaniteVersionGuid = FDevSystemGuids::GetSystemGuid(FDevSystemGuids::Get().NANITE_DERIVEDDATA_VER);
	Out += FString::Printf(TEXT("nanite_version_guid         = %s\n"), *NaniteVersionGuid.ToString());

	const FStaticMeshLODSettings& PlatformLODSettings = TargetPlatform->GetStaticMeshLODSettings();
	if (FNaniteDisplacedMeshParams::CanUseAssetForDisplacement(Parameters.BaseMesh))
	{
		const FStaticMeshLODGroup& LODGroup = PlatformLODSettings.GetLODGroup(Parameters.BaseMesh->GetLODGroup());
		const FString StaticMeshKey = UE::Private::StaticMesh::BuildStaticMeshDerivedDataKey(TargetPlatform, Parameters.BaseMesh, LODGroup);
		Out += FString::Printf(TEXT("base_mesh_static_mesh_key   = %s\n"), *StaticMeshKey);
	}

	// %.9g is the round-trip precision for a 32-bit float (FLT_DECIMAL_DIG), so distinct values
	// that hash differently in CreateDerivedDataKeyHash also render as distinct text here. %.6f
	// would collapse near-identical floats (e.g. two values ~1.9e-9 apart near 0.03) to one string.
	Out += FString::Printf(TEXT("relative_error              = %.9g\n"), Parameters.RelativeError);

	// Mirrors the TessellationLimitsGuid block in CreateDerivedDataKeyHash. max_triangle_count is the
	// effective value (per-asset override, else r.NaniteDisplacedMesh.DefaultMaxTriangleCount), so this
	// line reflects the global default cap exactly as it enters the key.
	const int32 EffectiveMaxTriangleCount = UE::NaniteDisplacedMesh::Private::GetEffectiveMaxTriangleCount(Parameters);
	if (EffectiveMaxTriangleCount != 0 || Parameters.MinFeatureSize != 0.0f)
	{
		Out += FString::Printf(TEXT("max_triangle_count          = %d\n"), EffectiveMaxTriangleCount);
		Out += FString::Printf(TEXT("min_feature_size            = %.9g\n"), Parameters.MinFeatureSize);
	}

	for (int32 i = 0; i < Parameters.DisplacementMaps.Num(); ++i)
	{
		const FNaniteDisplacedMeshDisplacementMap& Map = Parameters.DisplacementMaps[i];
		if (FNaniteDisplacedMeshParams::CanUseAssetForDisplacement(Map.Texture))
		{
			const FGuid TextureId = Map.Texture->GetPartial<FTextureBuildData>().Source.GetId();
			Out += FString::Printf(TEXT("disp_map[%d].texture_id      = %s\n"), i, *TextureId.ToString());
			Out += FString::Printf(TEXT("disp_map[%d].address_x       = %d\n"), i, (int32)Map.Texture->AddressX);
			Out += FString::Printf(TEXT("disp_map[%d].address_y       = %d\n"), i, (int32)Map.Texture->AddressY);
			if (Map.Texture->AddressX == TA_Mirror || Map.Texture->AddressY == TA_Mirror)
			{
				// Mirrors the MirrorAddressFixGuid written into the hash for mirror-addressed maps.
				Out += FString::Printf(TEXT("disp_map[%d].mirror_addr_fix = 1\n"), i);
			}
		}
		Out += FString::Printf(TEXT("disp_map[%d].magnitude       = %.9g\n"), i, Map.Magnitude);
		Out += FString::Printf(TEXT("disp_map[%d].center          = %.9g\n"), i, Map.Center);
		if (Map.UVChannel != 0 || Map.MaskUVChannel != 1)
		{
			Out += FString::Printf(TEXT("disp_map[%d].uv_channel      = %d\n"), i, Map.UVChannel);
			Out += FString::Printf(TEXT("disp_map[%d].mask_uv_channel = %d\n"), i, Map.MaskUVChannel);
		}
		if (Map.UVScale != FVector2f(1.0f, 1.0f) || Map.UVBias != FVector2f(0.0f, 0.0f))
		{
			Out += FString::Printf(TEXT("disp_map[%d].uv_scale        = %.9g,%.9g\n"), i, Map.UVScale.X, Map.UVScale.Y);
			Out += FString::Printf(TEXT("disp_map[%d].uv_bias         = %.9g,%.9g\n"), i, Map.UVBias.X, Map.UVBias.Y);
		}
	}

#if PLATFORM_CPU_ARM_FAMILY
	Out += TEXT("arm_suffix                  = _arm64\n");
#endif

	return Out;
}

FNaniteData* UNaniteDisplacedMesh::GetNaniteDataForPlatform(const ITargetPlatform* TargetPlatform)
{
	if (!TargetPlatform)
	{
		return nullptr;
	}

	// "Built" means the resource holds actual streamed page data — NOT merely that ResourcesPtr is
	// allocated. The constructor calls ClearNaniteResources -> InitNaniteResources, which allocates
	// an empty FResources up front, and the async cache path inserts/initializes a map entry before
	// its build completes. Mirror HasValidNaniteData and test for built page content instead, so an
	// unbuilt (or failed-to-build) asset returns nullptr as the contract documents.
	auto IsBuilt = [](const FNaniteData& InData)
	{
		return InData.ResourcesPtr.IsValid() && InData.ResourcesPtr->PageStreamingStates.Num() > 0;
	};

	if (TargetPlatform->IsRunningPlatform())
	{
		// The running platform's data lives in the main Data field, which always exists; return it
		// only once it has actually been built, else nullptr like the non-running path.
		return IsBuilt(Data) ? &Data : nullptr;
	}
	const FIoHash KeyHash = CreateDerivedDataKeyHash(TargetPlatform);
	if (KeyHash.IsZero())
	{
		return nullptr;
	}
	if (TUniquePtr<FNaniteData>* Found = DataByPlatformKeyHash.Find(KeyHash))
	{
		FNaniteData* PlatformData = Found->Get();
		return (PlatformData && IsBuilt(*PlatformData)) ? PlatformData : nullptr;
	}
	return nullptr;
}

FNaniteData& UNaniteDisplacedMesh::CacheDerivedData(const ITargetPlatform* TargetPlatform)
{
	const FIoHash KeyHash = BeginCacheDerivedData(TargetPlatform);
	EndCacheDerivedData(KeyHash);
	FNaniteData& NaniteData = (DataKeyHash == KeyHash) ? Data : *DataByPlatformKeyHash[KeyHash];
	InitNaniteResources(NaniteData.ResourcesPtr);
	return NaniteData;
}

#endif // WITH_EDITOR

