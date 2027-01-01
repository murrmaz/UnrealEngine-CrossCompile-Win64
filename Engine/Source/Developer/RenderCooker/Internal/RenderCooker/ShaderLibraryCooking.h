// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/StringView.h"
#include "Cooker/CookArtifact.h"
#include "Cooker/CookDirector.h"
#include "Cooker/CookInternalsAccess.h"
#include "Cooker/MPCollector.h"
#include "CoreTypes.h"
#include "HAL/CriticalSection.h"
#include "Templates/RefCounting.h"
#include "Templates/UniquePtr.h"
#include "UObject/NameTypes.h"

class ITargetPlatform;
class ITargetPlatformManagerModule;
namespace UE::Cook { class ICookHost; }
namespace UE::Cook { struct FTickStackData; }
namespace UE::Cook { struct FIncrementalCookAttachments; }
namespace UE::Cook { struct FZenShaderCookState; }
struct FBeginCookContext;

#define UE_API RENDERCOOKER_API


extern bool bDisableShaderCompilationDuringCookOnTheFly;
extern bool bAllowIncompleteShaderMapsDuringCookOnTheFly;

namespace UE::Cook
{

inline constexpr FUtf8StringView ShaderLibraryDescriptionAttachmentKey = UTF8TEXTVIEW("meta.shaderlibrary.description");


/** CookMultiprocess collector for ShaderLibrary data. */
class FShaderLibraryCollector : public IMPCollector
{
public:
	explicit FShaderLibraryCollector(FCookDirector& InCooker) : Cooker(InCooker) {}
	virtual FGuid GetMessageType() const override;
	virtual const TCHAR* GetDebugName() const override;

	virtual void ClientTick(FMPCollectorClientTickContext& Context) override;
	virtual void ClientTickPackage(FMPCollectorClientTickPackageContext& Context) override;
	virtual void ServerReceiveMessage(FMPCollectorServerMessageContext& Context, FCbObjectView Message) override;

private:
	FCookDirector& Cooker;
public:
	static FGuid MessageType;
	static constexpr ANSICHAR RootObjectID[2]{ "S" };
};

/** CookArtifact to manage the shaderlibraries in the cook's OutputFolder. */
class FShaderLibraryCookArtifact : public ICookArtifact
{
public:
	FShaderLibraryCookArtifact(FCookDirector& InCooker);
	virtual ~FShaderLibraryCookArtifact() override;
	virtual FString GetArtifactName() const override;
	/** CookWorkers record the shader descriptions of the packages they save in the Zen shader state. */
	virtual bool RegisterOnCookWorker() const override { return true; }
	virtual FConfigFile CalculateCurrentSettings(ICookInfo& CookInfo, const ITargetPlatform* TargetPlatform) override;
	virtual void CompareSettings(Artifact::FCompareSettingsContext& Context) override;
	virtual void OnInvalidate(const ITargetPlatform* TargetPlatform) override;
	virtual void OnFullRecook(const ITargetPlatform* TargetPlatform) override;
	virtual void UpdateOplogPackages(Artifact::FUpdateOplogPackagesContext& Context) override;

	void CleanIntermediateFiles(const ITargetPlatform* TargetPlatform);

	/** The cooker's per-session Zen shader state. Null unless the current cook session selected Zen shader output. */
	static FZenShaderCookState* GetZenShaderCookState(const FCookDirector& Cooker);
	/**
	 * The artifact persists across in-process cook sessions but this state does not. Discards the previous
	 * session's state, and creates empty state if the new session uses Zen shader output.
	 */
	void ResetZenShaderCookState(bool bZenShaderOutput);

private:
	FCookDirector& Cooker;
	TUniquePtr<FZenShaderCookState> ZenShaderCookState;
};

/**
 * The shader cooking of one cook server: its shader code libraries, pipeline caches and shader recompile requests.
 * It also captures the shader maps each package save produces and commits their description with the package.
 */
class FShaderCooker final : public ICookArtifact
{
public:
	explicit FShaderCooker(FCookDirector& InCooker) : Cooker(InCooker) {}
	UE_API static FShaderCooker& Get(const FCookDirector& Cooker);

	virtual FString GetArtifactName() const override;
	virtual bool RegisterOnCookWorker() const override { return true; }

	/** The async work is the shader compile jobs of the process. */
	UE_API virtual bool HasAsyncWork() const override;
	UE_API virtual int32 GetNumRemainingAsyncJobs() const override;
	virtual void ProcessAsyncResults(float TimeSlice) override;
	virtual void OnMachineResourcesChanged(int32 NumCores, int32 NumCoresIncludingHyperthreads) override;
	virtual void GetCookStats(FJsonObject& Stats) const override;

	// Where shader cooking takes part in a cook.
	virtual void OnSessionPlatformsSelected(FBeginCookContext& BeginContext) override;
	virtual void OnBeginCookSettingsLoaded(FBeginCookContext& BeginContext) override;
	virtual void OnBeginCookStartAsyncWork(FBeginCookContext& BeginContext) override;
	virtual void OnBeginCookSandboxReady(FBeginCookContext& BeginContext) override;
	virtual void OnBeginCookPackageWritersReady(FBeginCookContext& BeginContext) override;
	virtual void OnEndCookRegisterChunkDataGenerators() override;
	virtual void OnEndCookBeforeCollect() override;
	virtual void OnEndCookAfterCollect() override;
	virtual void OnEndCookSavePlatform(const ITargetPlatform* TargetPlatform) override;
	virtual void OnEndCookShutdown() override;
	virtual void OnShutdownCookByTheBook() override;
	virtual void OnFinishCookWorker() override;
	virtual void OnShutdownCookWorker() override;
	virtual void AddPollables() override;
	virtual void OnStartCookOnTheFly() override;
	virtual void OnCookOnTheFlyNetworkServerCreated() override;
	virtual void OnBeginCookOnTheFly(FBeginCookContext& BeginContext) override;
	virtual void OnStopCookOnTheFlyRequests() override;
	virtual void OnShutdownCookOnTheFly() override;
	virtual void RegisterPlatformCVarMappings(const ITargetPlatform* TargetPlatform) override;
	virtual void PrintDetailedCookStats() override;
	virtual void BeginPackageSave(FCookPackageSave& Save) override;
	virtual void EndPackageSave(FCookPackageSave& Save) override;
	virtual bool ValidatePackageSave(const FCookPackageSave& Save) override;
	virtual void CommitPackageSave(FCookPackageSave& Save, bool bSuccessful) override;
	virtual void GetIncrementalAttachmentKeys(TArray<FUtf8StringView>& OutKeys) const override;
	virtual bool CanReuseCommittedPackage(const ITargetPlatform* TargetPlatform, FName PackageName,
		const FIncrementalCookAttachments& Attachments) const override;
	bool SavesShaderLibraries() const;

	/** Does the cook store shaders in shader code libraries rather than in the packages that use them? */
	UE_API bool IsUsingShaderCodeLibrary() const;
	/**
	 * Was this cook by the book started with ECookByTheBookOptions::NoMaterialShaderCompile?
	 * Material shader maps are then cooked empty and not fetched from the DDC, apart from the default materials.
	 */
	UE_API bool IsMaterialShaderCompilationDisabled() const;
	/** Does any target of this cook publish its shader libraries to the Zen cook store? */
	bool IsUsingZenShaderOutput() const { return bZenChunksShaderOutput; }
	/**
	 * Does this target publish its shader libraries to the Zen cook store? Never true for a target without shader
	 * formats: it is cooked as it is without Zen shader output.
	 */
	UE_API bool IsZenShaderTarget(const ITargetPlatform* TargetPlatform) const;

	/** The name of the project's global shader library. */
	UE_API FString GetProjectShaderLibraryName() const;
	/**
	 * Builds, once per cook, the state of a Zen shader target's project library from the shader descriptions that its
	 * packages committed. The cook must have reported its packages. Returns false when the state could not be built,
	 * which the cook reported; true also for a target without Zen shader output, which has no such state.
	 */
	[[nodiscard]] bool PrepareZenShaderLibraryState(const ITargetPlatform* TargetPlatform);
	/** Calculates the code and metadata directories of the shader libraries. */
	UE_API void GetShaderLibraryPaths(const ITargetPlatform* TargetPlatform, FString& OutShaderCodeDir,
		FString& OutMetaDataPath, bool bUseProjectDirForDLC = false);

	/** Recompiles changed global shaders. Returns whether any were recompiled. */
	bool RecompileChangedShaders(const TArray<const ITargetPlatform*>& TargetPlatforms);
	void SaveGlobalShaderMapFiles(const TArrayView<const ITargetPlatform* const>& Platforms, bool bChangedOnly);

	void TickRecompileShaderRequestsPrivate(FTickStackData& StackData);
	/**
	 * Completes every queued recompile request as cancelled so the connection threads blocked on them wake up.
	 * With bInStopAcceptingNewRequests, later requests are refused immediately instead of being queued.
	 */
	void CancelPendingRecompileRequests(bool bInStopAcceptingNewRequests);

	void RegisterShaderLibraryIncrementalCookArtifact(FBeginCookContext& BeginContext);
	void ResolveShaderLibraryOutputMode(FBeginCookContext& BeginContext);
	void PrimeZenShaderIncrementalState(FBeginCookContext& BeginContext);
	bool IsZenShaderDescriptionReusable(const ITargetPlatform* TargetPlatform,
		FName PackageName, const FIncrementalCookAttachments& Attachments) const;

	/** Invokes the necessary FShaderCodeLibrary functions to start cooking the shader code library. */
	void BeginCookStartShaderCodeLibrary(FBeginCookContext& BeginContext);
	/**
	 * Finishes async operations from ShaderCodeLibraryBeginCookStart, saves initial data to disk,
	 * and opens the library for the rest of the cook
	 */
	void BeginCookFinishShaderCodeLibrary(FBeginCookContext& BeginContext);

	/** The global shader library is a special case: no chunks and not connected to assets. */
	void OpenGlobalShaderLibrary();
	void SaveAndCloseGlobalShaderLibrary();

	void OpenShaderLibrary(FString const& Name);
	/** Finishes collection of the data of the named library, e.g. loads the data of the previous incremental cook. */
	void FinishPopulateShaderLibrary(const ITargetPlatform* TargetPlatform, FString const& Name, bool bInitializeReferenceTracking);
	/** Prunes the named library of data no longer referenced by assets in the current cook or the incremental cook oplog. */
	void PruneShaderLibrary(const ITargetPlatform* TargetPlatform, const FString& Name);
	/** Saves and closes the named library. */
	void SaveShaderLibrary(const ITargetPlatform* TargetPlatform, FString const& Name);
	/** Closes the project's library and ends the shader library collection of the cook. */
	void ShutdownShaderLibraryCooker(const FString& ProjectShaderLibraryName);
	void ShutdownShaderLibraryCookerAndCompilers(const FString& ProjectShaderLibraryName);
	void DumpShaderTypeStats(const ITargetPlatform* TargetPlatform, const FString& PlatformNameString);

	/** Builds a upipelinecache file from the stable pipeline cache file, if any. */
	void CreatePipelineCache(const ITargetPlatform* TargetPlatform, const FString& LibraryName);
	void RegisterShaderChunkDataGenerator();

	FCookDirector& Cooker;
	FShaderLibraryCookArtifact* ShaderLibraryArtifact = nullptr;
	/** Resolved once per cook after writer selection and before shader library initialization. */
	bool bZenChunksShaderOutput = false;
	/** Map of platform name to scl.csv files we saved out. */
	TMap<FName, TArray<FString>> OutSCLCSVPaths;
	TRefCountPtr<FCookInternalsAccess::FPollable> RecompileRequestsPollable;
	/** Orders connection-thread enqueues against CancelPendingRecompileRequests, so a request can never be queued after the drain and wait forever. */
	FCriticalSection RecompileRequestsAcceptLock;
	bool bAcceptingRecompileRequests = true;
};

} // namespace UE::Cook

#undef UE_API


///////////////////////////////////////////////////////
// Inline implementations
///////////////////////////////////////////////////////

namespace UE::Cook
{

inline FGuid FShaderLibraryCollector::GetMessageType() const
{
	return MessageType;
}

inline const TCHAR* FShaderLibraryCollector::GetDebugName() const
{
	return TEXT("FShaderLibraryCollector");
}

} // namespace UE::Cook