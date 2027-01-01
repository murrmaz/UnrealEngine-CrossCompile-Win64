// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "StaticMeshBuild/StaticMeshBuildEvents.h"

#if WITH_EDITOR

#include "Cooker/CookDependency.h"
#include "Cooker/CookDependencyContext.h"
#include "Cooker/CookEvents.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshBuildEditorEvents.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Serialization/CompactBinary.h"
#include "Serialization/CompactBinaryWriter.h"
#include "StaticMeshRenderData.h"

namespace UE::StaticMesh::Private
{

void HashStaticMeshCardRepresentationForCook(FCbFieldViewIterator Args, UE::Cook::FCookDependencyContext& Context)
{
	FCbFieldViewIterator ArgField(Args);
	const int32 Version = (ArgField++).AsInt32();
	if (Version != StaticMeshCardRepresentationForCookVersion)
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
	const bool bKeepsCards = FStaticMeshRenderData::KeepsCardRepresentationData(TargetPlatform);
	Context.Update(&bKeepsCards, sizeof(bKeepsCards));
}

UE_COOK_DEPENDENCY_FUNCTION(HashStaticMeshCardRepresentationForCook, HashStaticMeshCardRepresentationForCook);

void RecordStaticMeshCardRepresentationForCook(UE::Cook::FCookEventContext& CookContext)
{
	// Whether cooked meshes keep their cards, so incremental cooks recook them when that changes.
	FCbWriter Writer;
	Writer << StaticMeshCardRepresentationForCookVersion;
	Writer << CookContext.GetTargetPlatform()->PlatformName();
	CookContext.AddLoadBuildDependency(UE::Cook::FCookDependency::Function(
		UE_COOK_DEPENDENCY_FUNCTION_CALL(HashStaticMeshCardRepresentationForCook), Writer.Save()));
}

} // namespace UE::StaticMesh::Private

void FStaticMeshBuildEvents::RecordPlatformCookDependencies(UE::Cook::FCookEventContext& CookContext)
{
	UE::StaticMesh::Private::RecordStaticMeshCardRepresentationForCook(CookContext);
}

#endif // WITH_EDITOR
