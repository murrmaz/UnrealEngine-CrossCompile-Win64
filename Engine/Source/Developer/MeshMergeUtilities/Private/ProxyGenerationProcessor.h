// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Ticker.h"
#include "IMeshReductionModule.h"
#include "MaterialUtilities.h"
#include "MeshDescription.h"
#include "MeshMerge/MeshProxySettings.h"

struct FProxyGenerationData;
class FMeshMergeUtilities;
class UMaterialInterface;
class UPackage;
class UStaticMeshComponent;

DECLARE_LOG_CATEGORY_EXTERN(LogMeshMerging, Verbose, All);

/** Data used for passing back the data resulting from a completed mesh merging operation*/
struct FMergeCompleteData
{
	/** Outer object to store/save UObjects */
	UPackage* InOuter;
	/** Base package name for the proxy mesh UObjects */
	FString ProxyBasePackageName;
	/** Merge/Proxy settings structure */
	FMeshProxySettings InProxySettings;
	/** Callback delegate object used as a callback when the job finishes */
	FCreateProxyDelegate CallbackDelegate;
	/** List of Components containing imposter LODs */
	TArray<const UStaticMeshComponent*> ImposterComponents;
	/** List of Components incorporated into the Proxy Mesh */
	TArray<UStaticMeshComponent*> StaticMeshComponents;
	/** Base material to instance for the proxy material */
	UMaterialInterface* BaseMaterial;
};

class FProxyGenerationProcessor : FTSTickerObjectBase
{
public:
	FProxyGenerationProcessor(const FMeshMergeUtilities* InOwner);
	~FProxyGenerationProcessor();

	void AddProxyJob(FGuid InJobGuid, FMergeCompleteData* InCompleteData);
	virtual bool Tick(float DeltaTime) override;
	void ProxyGenerationComplete(FMeshDescription& OutProxyMesh, struct FFlattenMaterial& OutMaterial, const FGuid OutJobGUID);

	//@third party BEGIN SIMPLYGON
	void ProxyGenerationFailed(const FGuid OutJobGUID, const FString& ErrorMessage);
	//@third party END SIMPLYGON

protected:
	/** Called when the map has changed*/
	void OnMapChange(uint32 MapFlags);

	/** Called when the current level has changed */
	void OnNewCurrentLevel();

	/** Clears the processing data array/map */
	void ClearProcessingData();

protected:
	/** Structure storing the data required during processing */
	struct FProxyGenerationData
	{
		FMeshDescription RawMesh;
		FFlattenMaterial Material;
		FMergeCompleteData* MergeData;
	};

	void ProcessJob(const FGuid& JobGuid, FProxyGenerationData* Data);
	void OnModuleConfigurationCompleted();

protected:
	/** Holds Proxy mesh job data together with the job Guid */
	TMap<FGuid, FMergeCompleteData*> ProxyMeshJobs;
	/** Holds Proxy generation data together with the job Guid */
	TMap<FGuid, FProxyGenerationData*> ToProcessJobDataMap;
	/** Critical section to keep ProxyMeshJobs/ToProcessJobDataMap access thread-safe */
	FCriticalSection StateLock;

	const FMeshMergeUtilities* Owner;
};

