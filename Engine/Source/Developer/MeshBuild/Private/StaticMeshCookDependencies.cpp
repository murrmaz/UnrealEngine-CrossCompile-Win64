// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The settings that the cooked render data of a static mesh depends on, recorded for incremental cooks.

#include "StaticMeshDerivedData.h"

#if WITH_EDITOR

#include "Cooker/CookDependency.h"
#include "Cooker/CookDependencyContext.h"
#include "Cooker/CookEvents.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Serialization/CompactBinary.h"
#include "Serialization/CompactBinaryWriter.h"

namespace UE::StaticMesh::Private
{

constexpr int32 StaticMeshRayTracingSupportForCookVersion = 1;

void HashStaticMeshRayTracingSupportForCook(FCbFieldViewIterator Args, UE::Cook::FCookDependencyContext& Context)
{
	FCbFieldViewIterator ArgField(Args);
	const int32 Version = (ArgField++).AsInt32();
	if (Version != StaticMeshRayTracingSupportForCookVersion)
	{
		Context.LogError(FString::Printf(TEXT("Unsupported version %d."), Version));
		return;
	}
	const FString PlatformName((ArgField++).AsString());
	const ITargetPlatform* TargetPlatform = GetTargetPlatformManagerRef().FindTargetPlatform(PlatformName);
	if (!TargetPlatform)
	{
		Context.LogError(FString::Printf(TEXT("Target platform %s is not available."), *PlatformName));
		return;
	}
	const bool bUsesRayTracing = UStaticMesh::DoesTargetPlatformUseRayTracing(TargetPlatform);
	Context.Update(&bUsesRayTracing, sizeof(bUsesRayTracing));
}

UE_COOK_DEPENDENCY_FUNCTION(HashStaticMeshRayTracingSupportForCook, HashStaticMeshRayTracingSupportForCook);

void RecordStaticMeshRayTracingSupportForCook(UE::Cook::FCookEventContext& CookContext)
{
	// Cooked static mesh data keeps or strips its ray tracing data based on the target platform's ray tracing
	// settings, and the reads of those settings are excluded from automatic config-access tracking (see
	// UStaticMesh::DoesTargetPlatformUseRayTracing), so record the dependency explicitly for the platform being
	// cooked.
	FCbWriter Writer;
	Writer << StaticMeshRayTracingSupportForCookVersion;
	Writer << CookContext.GetTargetPlatform()->PlatformName();
	CookContext.AddLoadBuildDependency(UE::Cook::FCookDependency::Function(
		UE_COOK_DEPENDENCY_FUNCTION_CALL(HashStaticMeshRayTracingSupportForCook), Writer.Save()));
}

} // namespace UE::StaticMesh::Private

void FStaticMeshDerivedData::OnCookEvent(UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& CookContext)
{
	if (CookEvent == UE::Cook::ECookEvent::PlatformCookDependencies && CookContext.IsCooking())
	{
		UE::StaticMesh::Private::RecordStaticMeshRayTracingSupportForCook(CookContext);
	}
}

#endif // WITH_EDITOR
