// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "MeshPartitionMeshBuilderCommon.h"

class UWorldPartitionLevelStreamingDynamic;

namespace UE::MeshPartition
{
class ACompiledSection;
class UMeshPartitionEditorComponent;
class UModifierComponent;

/**
 * Builds PIE placeholder compiled sections in a transient builder world. The modifiers of the queued sections are loaded
 * asynchronously, then their builds are launched and polled on later ticks.
 *
 * A request can hold the section's World Partition cell back from being finalized (marked visible) until its build completes.
 * #todo [roey]: Blocking level streaming doesn't currently wait for held cells, and the result will just pop in when it finishes building.
 */
struct FSeparateWorldBuilder
{
	FSeparateWorldBuilder() = default;
	UE_NONCOPYABLE(FSeparateWorldBuilder)

	// Add a compiled section build request to the queue, optionally holding InLevelStreamingToHold until the section is built
	void RequestCompiledSectionBuild(MeshPartition::ACompiledSection* InCompiledSection, UWorldPartitionLevelStreamingDynamic* InLevelStreamingToHold = nullptr);

	// Execute queued compiled section builds
	void Tick();

	// Clears all pending compiled section builds requests and cancels in-flight builds.
	void ClearRequests();

	// Returns true while compiled section builds are queued or in flight.
	bool HasPendingBuilds() const;

private:
	// RAII guard for the BuilderWorld lifecycle. Constructs the BuilderWorld + package
	// on entry and tears them down on exit.
	class FBuilderWorldScope
	{
	public:
		FBuilderWorldScope(const FString& InWorldPackageName);
		~FBuilderWorldScope();

		UE_NONCOPYABLE(FBuilderWorldScope)

		UPackage* GetBuilderPackage() const { return BuilderPackage.Get(); }
		UWorld* GetBuilderWorld() const { return BuilderWorld.Get(); }

	private:
		TStrongObjectPtr<UPackage> BuilderPackage;
		TStrongObjectPtr<UWorld> BuilderWorld;
	};

	struct FSeparateWorldBuildBatch;
	struct FPendingSectionBuild;

private:
	// Returns true if the section's build was prepared: it is launched by LaunchCompiledSectionBuild once the batch's modifiers are loaded.
	bool PrepareCompiledSectionBuild(MeshPartition::ACompiledSection* InCompiledSection, const TWeakObjectPtr<UWorldPartitionLevelStreamingDynamic>& InHeldLevelStreaming, FSeparateWorldBuildBatch& InOutBatch);

	// Returns true if a build was launched and appended to the batch.
	// InLevelInstanceModifiers are the batch's modifiers that came in from level instances, as output by its modifier initialization.
	bool LaunchCompiledSectionBuild(FPendingSectionBuild& InOutPendingSection, FSeparateWorldBuildBatch& InOutBatch, TConstArrayView<MeshPartition::UModifierComponent*> InLevelInstanceModifiers);

private:
	// Queued sections, with the level streaming each one holds (if any)
	TMap<TWeakObjectPtr<MeshPartition::ACompiledSection>, TWeakObjectPtr<UWorldPartitionLevelStreamingDynamic>> CompiledSectionsToBuild;

	// In-flight builds
	TArray<TSharedPtr<FSeparateWorldBuildBatch>> BuildBatches;
};
} // namespace UE::MeshPartition
