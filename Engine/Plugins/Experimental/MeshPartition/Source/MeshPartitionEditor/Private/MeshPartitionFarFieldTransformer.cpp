// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MeshPartitionFarFieldTransformer.h"

#include "Engine/StaticMesh.h"
#include "Materials/MaterialInstanceConstant.h"
#include "MeshPartitionDependencyInterface.h"
#include "MeshPartitionEditorComponent.h"
#include "MeshPartitionEditorModule.h"
#include "MeshPartitionEditorUtils.h"
#include "MeshPartitionCompiledSection.h"
#include "MeshPartitionPreviewSection.h"
#include "StaticMeshEditorData.h"

namespace UE::MeshPartition
{

namespace MeshPartitionFarFieldTransformerLocals
{
	
	
} // namespace MeshPartitionFarFieldTransformerLocals

UE::Tasks::FTask FFarFieldTransformer::Launch(MeshPartition::FTransformerContext& InTransformerContext) const
{
	UE::Tasks::TTask<TArray<UStaticMesh*>> CreateStaticMeshesTask = UE::Tasks::Launch(TEXT("FFarFieldTransformer::CreateStaticMeshes"), [this,
		&InTransformerContext
		]() mutable
		{
			return CreateStaticMeshes(InTransformerContext);
		},
		UE::Tasks::ETaskPriority::Normal,
		UE::Tasks::EExtendedTaskPriority::GameThreadNormalPri
	);

	const int32 UnitCount = InTransformerContext.TransformerUnits.Num();

	TArray<UE::Tasks::FTask> FinalizePrerequisites;
	FinalizePrerequisites.Reserve(UnitCount + 1);
	FinalizePrerequisites.Add(CreateStaticMeshesTask);

	for (int32 Index = 0; Index < UnitCount; ++Index)
	{
		FinalizePrerequisites.Add(UE::Tasks::Launch(TEXT("FFarFieldTransformer::BuildFarFieldMesh"), [this,
			&InTransformerContext,
			CreateStaticMeshesTask,
			Index]() mutable
			{
				BuildStaticMesh(InTransformerContext, CreateStaticMeshesTask, Index);
			}, UE::Tasks::Prerequisites(CreateStaticMeshesTask)));
	}

	return UE::Tasks::Launch(TEXT("FFarFieldTransformer::FinalizeStaticMeshes"), [this,
		CreateStaticMeshesTask,
		&InTransformerContext]() mutable
		{
			FinalizeStaticMeshes(InTransformerContext, CreateStaticMeshesTask);
		},
		UE::Tasks::Prerequisites(FinalizePrerequisites),
		UE::Tasks::ETaskPriority::Normal,
		UE::Tasks::EExtendedTaskPriority::GameThreadNormalPri
	);
}

void FFarFieldTransformer::GatherDependencies(MeshPartition::IDependencyInterface& InDependencies) const
{
	InDependencies += FarFieldMeshEdgeLength;
}

TArray<UStaticMesh*> FFarFieldTransformer::CreateStaticMeshes(MeshPartition::FTransformerContext& InTransformerContext) const
{
	check(IsInGameThread());
		   	
	TArray<UStaticMesh*> Results;
		   	
	if (InTransformerContext.bWasCancelled)
	{
		return Results;
	}
		   	
	for (const MeshPartition::FTransformerUnit& TransformerUnit : InTransformerContext.TransformerUnits)
	{
		AActor* Section = MeshPartition::ResolveSection(TransformerUnit);

		if (!ensure(TransformerUnit.MeshData.IsValid()) || (TransformerUnit.MeshData->TriangleCount() == 0) || (Section == nullptr))
		{
			// Still add nullptr to preserve 1-1 num between TransformerUnits and StaticMeshes
			Results.Add(nullptr);
			continue;
		}

		if (UStaticMesh* StaticMesh = MeshPartition::EditorUtils::CreateStaticMesh(Section, TEXT("FarFieldStaticMesh")))
		{
			StaticMesh->SetInternalFlags(EInternalObjectFlags::Async);
			Results.Add(StaticMesh);
		}
	}
		   	
	return Results;
}

void FFarFieldTransformer::BuildStaticMesh(MeshPartition::FTransformerContext& InTransformerContext, UE::Tasks::TTask<TArray<UStaticMesh*>>& InCreateStaticMeshesTask, const int32 InTransformerUnitIndex) const
{
	if (InTransformerContext.bWasCancelled)
	{
		return;
	}
			
	UStaticMesh* StaticMesh = nullptr;
	{
		TArray<UStaticMesh*>& StaticMeshes = InCreateStaticMeshesTask.GetResult();
					
		if (InTransformerUnitIndex >= StaticMeshes.Num())
		{
			return;
		}
					
		StaticMesh = StaticMeshes[InTransformerUnitIndex];
	}
			
	// static mesh can be null if the built section had no data, we would not have created the static mesh for it.
	if (StaticMesh == nullptr)
	{
		return;
	}
		 	
	const MeshPartition::FTransformerUnit& TransformerUnit = InTransformerContext.TransformerUnits[InTransformerUnitIndex];

	if (!ensure(TransformerUnit.MeshData != nullptr))
	{
		UE_LOGF(LogMegaMeshEditor, Error, "Cannot get PreviewMesh.");
		return;
	}
			
	constexpr bool bTransferAttributes = true;
	const bool bTransferNormals = !TransformerUnit.NormalTangentSettings.ShouldRecomputeNormalsInStaticMeshBuild();
	const MeshPartition::FMeshData SimplifiedMesh = MeshPartition::BuildHelpers::SimplifyMesh(*TransformerUnit.MeshData, FarFieldMeshEdgeLength, bTransferAttributes, bTransferNormals);

	if (!ensure(IsValid(StaticMesh)))
	{
		UE_LOGF(LogMegaMeshEditor, Error, "Cannot get StaticMesh.");
		return;
	}
		 	
	StaticMesh->GetPartial<FStaticMeshEditorData>().SetNumSourceModels(1);
	StaticMesh->GetPartial<FStaticMeshEditorData>().CreateMeshDescription(0);
	FStaticMeshSourceModel& SourceModel = StaticMesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0);
		 	
	MeshPartition::EditorUtils::BuildSourceModel(SourceModel, SimplifiedMesh, TransformerUnit.NormalTangentSettings);
}

void FFarFieldTransformer::FinalizeStaticMeshes(MeshPartition::FTransformerContext& InTransformerContext, UE::Tasks::TTask<TArray<UStaticMesh*>>& InCreateStaticMeshesTask) const
{
	check(IsInGameThread());
		   
	TArray<UStaticMesh*>& FarFieldMeshes = InCreateStaticMeshesTask.GetResult();

	for (int32 Index = 0; Index < InTransformerContext.TransformerUnits.Num(); ++Index)
	{
		const MeshPartition::FTransformerUnit& TransformerUnit = InTransformerContext.TransformerUnits[Index];
		AActor* Section = MeshPartition::ResolveSection(TransformerUnit);

		if ((Section == nullptr) || !ensure(Index < FarFieldMeshes.Num()))
		{
			continue;
		}

		UStaticMesh* FarFieldMesh = FarFieldMeshes[Index];

		if (FarFieldMesh != nullptr)
		{
			FarFieldMesh->ClearInternalFlags(EInternalObjectFlags::Async);
			ForEachObjectWithOuter(FarFieldMesh, [](UObject* Object)
								   {
									   Object->ClearInternalFlags(EInternalObjectFlags::Async);
								   });
		}

		FMeshDescription* MeshDescription = (FarFieldMesh != nullptr) ? FarFieldMesh->GetPartial<FStaticMeshEditorData>().GetMeshDescription(0) : nullptr;

		if (!InTransformerContext.bWasCancelled && (MeshDescription != nullptr) && (MeshDescription->Vertices().Num() != 0))
		{
			MeshPartition::EditorUtils::FFinalizeStaticMeshParams Params;

			Params.StaticMesh = FarFieldMesh;
			Params.CollisionProfile = UCollisionProfile::NoCollision_ProfileName;
			Params.NumLODs = 0;
			Params.bCanEverAffectNavigation = false;
			Params.bUseNanite = false;
			Params.bSetupSections = false;

			if (MeshPartition::APreviewSection* PreviewSection = Cast<MeshPartition::APreviewSection>(Section))
			{
				Params.Material = PreviewSection->GetMaterialInstance();
				MeshPartition::EditorUtils::FinalizeStaticMesh(Params);

				PreviewSection->SetFarFieldMesh(FarFieldMesh);
			}
			else if (MeshPartition::ACompiledSection* CompiledSection = Cast<MeshPartition::ACompiledSection>(Section))
			{
				Params.Material = CompiledSection->GetMaterialInstance();
				MeshPartition::EditorUtils::FinalizeStaticMesh(Params);
				
				CompiledSection->SetFarFieldMesh(FarFieldMesh);
			}
			else
			{
				checkf(false, TEXT("This should never happen. Transformers should only be applied on Preview or Compiled sections at the moment."));
			}
		}
	}
}

} // namespace UE::MeshPartition
