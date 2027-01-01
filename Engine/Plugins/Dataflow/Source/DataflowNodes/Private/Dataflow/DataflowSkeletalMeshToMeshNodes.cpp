// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Dataflow/DataflowSkeletalMeshToMeshNodes.h"
#include "Dataflow/DataflowCore.h"
#include "DynamicMesh/DynamicMesh3.h"
#include "Engine/SkeletalMesh.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "MeshDescriptionToDynamicMesh.h"
#include "SkeletalMeshLODModelToDynamicMesh.h"
#include "SkeletalMeshLODRenderDataToDynamicMesh.h"
#include "UDynamicMesh.h"
#include "Dataflow/DataflowAnyTypeRegistry.h"

#if WITH_EDITOR
#include "Rendering/SkeletalMeshModel.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(DataflowSkeletalMeshToMeshNodes)

namespace UE::Dataflow
{
	void RegisterSkeletalMeshToMeshNodes()
	{
		static const FLinearColor CDefaultNodeBodyTintColor = FLinearColor(0.f, 0.f, 0.f, 0.5f);

		DATAFLOW_NODE_REGISTER_CREATION_FACTORY(FSkeletalMeshToMeshDataflowNode_v2);

		// Deprecated
		DATAFLOW_NODE_REGISTER_CREATION_FACTORY(FSkeletalMeshToMeshDataflowNode);

		// Auto convert
		UE_DATAFLOW_REGISTER_AUTOCONVERT(TObjectPtr<USkeletalMesh>, TObjectPtr<UDataflowMesh>, FSkeletalMeshToMeshDataflowNode_v2);
	}
}

namespace SkeletalMeshToMeshDataflowNodes::Private
{
	// 5.8.3 : copied from Engine\Plugins\Experimental\MeshResizing\Source\MeshResizingCore\Private\MeshResizing\BaseBodyTools.cpp
	// because we cannot reall change public API 
	// todo(dataflow) : we should share this code eventually between engine and the mesh resizing plugin
	class FVertexMappingAttribute final :
		public UE::Geometry::TDynamicVertexAttribute<int32, 1, UE::Geometry::FDynamicMesh3>
	{
		typedef UE::Geometry::TDynamicVertexAttribute<int32, 1, UE::Geometry::FDynamicMesh3> Base;
	public:
		FVertexMappingAttribute() = default;

		FVertexMappingAttribute(UE::Geometry::FDynamicMesh3* InParent)
			: Base(InParent, false)
		{
		}

		virtual ~FVertexMappingAttribute() override = default;

		virtual int32 GetDefaultAttributeValue() override
		{
			return INDEX_NONE;
		}

		void InitializeFromArray(TConstArrayView<int32> VertexIDMap)
		{
			check(VertexIDMap.Num() == Parent->MaxVertexID());
			AttribValues.Resize(Parent->MaxVertexID());

			for (int32 VertexID : Parent->VertexIndicesItr())
			{
				SetMappedValue(VertexID, VertexIDMap[VertexID]);
			}
		}

		void SetMappedValue(int32 VertexID, int32 Value)
		{
			AttribValues[VertexID] = Value;
		}

		int32 GetMappedValue(int32 VertexID) const
		{
			return AttribValues[VertexID];
		}

	private:
		virtual void SetAttributeFromLerp(int SetAttribute, int AttributeA, int AttributeB, double Alpha) override
		{
			// Do not interpolate
			AttribValues[SetAttribute] = INDEX_NONE;
		}

		virtual void SetAttributeFromBary(int SetAttribute, int AttributeA, int AttributeB, int AttributeC, const FVector3d& BaryCoords) override
		{
			// Do not interpolate
			AttribValues[SetAttribute] = INDEX_NONE;
		}
	};

	static const FVertexMappingAttribute* GetVertexMappingAttribute(const UE::Geometry::FDynamicMesh3& Mesh, const FName& AttrName)
	{
		using namespace UE::Geometry;
		const FDynamicMeshAttributeSet* const Attributes = Mesh.Attributes();
		if (Attributes && Attributes->HasAttachedAttribute(AttrName))
		{
			return static_cast<const FVertexMappingAttribute*>(Attributes->GetAttachedAttribute(AttrName));
		}
		return nullptr;
	}

	static void TransferNormalOverlayValues(const UE::Geometry::FDynamicMeshNormalOverlay& TargetOverlay, UE::Geometry::FDynamicMeshNormalOverlay& ProxyOverlay, const FVertexMappingAttribute& SourceAttr, const TMap<int32, int32>& MappedTargetToMeshTarget)
	{
		const int32 NumElements = ProxyOverlay.MaxElementID();
		const int32 NumTasks = FMath::Max(FMath::Min(FTaskGraphInterface::Get().GetNumWorkerThreads(), NumElements), 1);
		constexpr int32 MinElementsByTask = 20;
		const int32 ElementsByTask = FMath::Max(FMath::DivideAndRoundUp(NumElements, NumTasks), MinElementsByTask);
		const int32 NumBatches = FMath::DivideAndRoundUp(NumElements, ElementsByTask);
		TArray<UE::Tasks::FTask> PendingTasks;
		PendingTasks.Reserve(NumBatches);
		for (int32 BatchIndex = 0; BatchIndex < NumBatches; BatchIndex++)
		{
			const int32 StartIndex = BatchIndex * ElementsByTask;
			int32 EndIndex = (BatchIndex + 1) * ElementsByTask;
			EndIndex = BatchIndex == NumBatches - 1 ? FMath::Min(NumElements, EndIndex) : EndIndex;
			UE::Tasks::FTask PendingTask = UE::Tasks::Launch(UE_SOURCE_LOCATION, [&ProxyOverlay, &SourceAttr, &TargetOverlay, &MappedTargetToMeshTarget, StartIndex, EndIndex]()
				{
					TArray<int32> TargetVertexElements; // Reused array
					for (int32 ProxyElementID = StartIndex; ProxyElementID < EndIndex; ProxyElementID++)
					{
						if (ProxyOverlay.IsElement(ProxyElementID))
						{
							const int32 ProxyVID = ProxyOverlay.GetParentVertex(ProxyElementID);
							const int32 MappedVID = SourceAttr.GetMappedValue(ProxyVID);
							if (const int32* const TargetVID = MappedTargetToMeshTarget.Find(MappedVID))
							{
								TargetOverlay.GetVertexElements(*TargetVID, TargetVertexElements);
								if (ensure(TargetVertexElements.Num() > 0))
								{
									ensure(TargetVertexElements.Num() == 1);
									ProxyOverlay.SetElement(ProxyElementID, TargetOverlay.GetElement(TargetVertexElements[0]));
								}
							}
						}
					}
				});
			PendingTasks.Add(PendingTask);
		}
		UE::Tasks::Wait(PendingTasks);
	}
	static void InterpolateNormalOverlayValues(const UE::Geometry::FDynamicMeshNormalOverlay& SourceOverlay, const UE::Geometry::FDynamicMeshNormalOverlay& TargetOverlay, float BlendAlpha, UE::Geometry::FDynamicMeshNormalOverlay& ProxyOverlay)
	{
		check(SourceOverlay.ElementCount() == TargetOverlay.ElementCount());
		check(SourceOverlay.ElementCount() == ProxyOverlay.ElementCount());
		const float OneMinusAlpha = 1.f - BlendAlpha;
		for (int32 ProxyElementID : ProxyOverlay.ElementIndicesItr())
		{
			ProxyOverlay.SetElement(ProxyElementID, OneMinusAlpha * SourceOverlay.GetElement(ProxyElementID) + BlendAlpha * TargetOverlay.GetElement(ProxyElementID));
		}
	}

	const FName ImportedVertexVIDsAttrName = FName(TEXT("ImportedVertexVIDsAttr"));
	const FName RawPointIndicesVIDsAttrName = FName(TEXT("RawPointIndicesVIDsAttr"));

	bool AttachVertexMappingData(const FName& AttrName, const TArray<int32>& Data, UE::Geometry::FDynamicMesh3& Mesh)
	{
		// Copied from FNonManifoldMappingSupport
		using namespace UE::Geometry;
		const int32 MaxVID = Mesh.MaxVertexID();
		FDynamicMeshAttributeSet* const  Attributes = Mesh.Attributes();
		if (Data.Num() < MaxVID || !Attributes)
		{
			return false;
		}

		// Replace existing buffer.
		if (Attributes->HasAttachedAttribute(AttrName))
		{
			Attributes->RemoveAttribute(AttrName);
		}
		Private::FVertexMappingAttribute* SrcMeshVIDAttr = new Private::FVertexMappingAttribute(&Mesh);
		SrcMeshVIDAttr->SetName(AttrName);
		Mesh.Attributes()->AttachAttribute(AttrName, SrcMeshVIDAttr);
		SrcMeshVIDAttr->InitializeFromArray(Data);
		return true;
	}
}

// -----------------------------------------------------------------------------------------------------------------------------------

void FSkeletalMeshToMeshDataflowNode::Evaluate(UE::Dataflow::FContext& Context, const FDataflowOutput* Out) const
{
	if (Out->IsA(&Mesh))
	{
		if (const USkeletalMesh* const InSkeletalMesh = GetValue(Context, &SkeletalMesh))
		{
#if WITH_EDITORONLY_DATA
			if (bRecordImportedVertices)
			{
				if (const FSkeletalMeshModel* const MeshModel = InSkeletalMesh->GetImportedModel())
				{
					if (MeshModel->LODModels.IsValidIndex(LODLevel))
					{
						const FSkeletalMeshLODModel* const SkeletalMeshLODModel = &MeshModel->LODModels[LODLevel];

						TObjectPtr<UDynamicMesh> NewMesh = NewObject<UDynamicMesh>();
						NewMesh->Reset();

						UE::Geometry::FDynamicMesh3& DynMesh = NewMesh->GetMeshRef();

						FSkeletalMeshLODModelToDynamicMesh Converter;
						constexpr bool bCopyTangentsTrue = true;
						Converter.Convert(SkeletalMeshLODModel, DynMesh, bCopyTangentsTrue); // Tangents are needed by RigidBinding

						// Set ImportedVertices
						TArray<int32> VertexToImportedVertexIDMap;
						VertexToImportedVertexIDMap.SetNumUninitialized(DynMesh.VertexCount());
						TArray<int32> VertexToRawPointIndicesMap;
						VertexToRawPointIndicesMap.SetNumUninitialized(DynMesh.VertexCount());
						check(DynMesh.VertexCount() == Converter.VertIDMap.Num());

						const TArray<int32>& LODModelToImportVertexMap = SkeletalMeshLODModel->MeshToImportVertexMap;
						const TArray<uint32>& RawPointIndices = SkeletalMeshLODModel->GetRawPointIndices();

						for (int32 DynMeshVertexIdx = 0; DynMeshVertexIdx < DynMesh.VertexCount(); ++DynMeshVertexIdx)
						{
							const int32 LODModelVertexIdx = Converter.VertIDMap[DynMeshVertexIdx];
							const int32 ImportVertexIdx = LODModelToImportVertexMap[LODModelVertexIdx];
							const int32 RawPointIdx = RawPointIndices[LODModelVertexIdx];
							VertexToImportedVertexIDMap[DynMeshVertexIdx] = ImportVertexIdx;
							VertexToRawPointIndicesMap[DynMeshVertexIdx] = RawPointIdx;
						}
						using namespace SkeletalMeshToMeshDataflowNodes::Private;
						AttachVertexMappingData(ImportedVertexVIDsAttrName, VertexToImportedVertexIDMap, DynMesh);
						AttachVertexMappingData(RawPointIndicesVIDsAttrName, VertexToRawPointIndicesMap, DynMesh);

						SetValue(Context, NewMesh, &Mesh);
						return;
					}
				}
			}
			else if (bUseMeshDescription)
			{
				if (const FMeshDescription* const MeshDescription = InSkeletalMesh->GetMeshDescription(LODLevel))
				{
					TObjectPtr<UDynamicMesh> NewMesh = NewObject<UDynamicMesh>();
					NewMesh->Reset();

					UE::Geometry::FDynamicMesh3& DynMesh = NewMesh->GetMeshRef();
					FMeshDescriptionToDynamicMesh Converter;
					Converter.bVIDsFromNonManifoldMeshDescriptionAttr = true;
					Converter.Convert(MeshDescription, DynMesh, true);

					SetValue(Context, NewMesh, &Mesh);
					return;
				}
			}
			else
#endif
			{
				if (const FSkeletalMeshRenderData* const RenderData = InSkeletalMesh->GetResourceForRendering())
				{
					if (RenderData->LODRenderData.IsValidIndex(LODLevel))
					{
						const FSkeletalMeshLODRenderData* const SkeletalMeshLODRenderData = &RenderData->LODRenderData[LODLevel];

						TObjectPtr<UDynamicMesh> NewMesh = NewObject<UDynamicMesh>();
						NewMesh->Reset();

						UE::Geometry::FDynamicMesh3& DynMesh = NewMesh->GetMeshRef();

						UE::Geometry::FSkeletalMeshLODRenderDataToDynamicMesh::ConversionOptions  ConversionOptions;
						UE::Geometry::FSkeletalMeshLODRenderDataToDynamicMesh::Convert(SkeletalMeshLODRenderData, InSkeletalMesh->GetRefSkeleton(), ConversionOptions, DynMesh);

						SetValue(Context, NewMesh, &Mesh);
						return;
					}
				}
			}
		}
		SetValue(Context, TObjectPtr<UDynamicMesh>(NewObject<UDynamicMesh>()), &Mesh);
	}
	else if (Out->IsA(&MaterialArray))
	{
		TArray<TObjectPtr<UMaterialInterface>> OutMaterials;
		if (const USkeletalMesh* const InSkeletalMesh = GetValue(Context, &SkeletalMesh))
		{
			const TArray<FSkeletalMaterial>& InMaterials = InSkeletalMesh->GetMaterials();
			OutMaterials.Reserve(InMaterials.Num());
			for (const FSkeletalMaterial& Material : InMaterials)
			{
				OutMaterials.Emplace(Material.MaterialInterface);
			}
		}
		SetValue(Context, OutMaterials, &MaterialArray);
	}
}

// -----------------------------------------------------------------------------------------------------------------------------------

FSkeletalMeshToMeshDataflowNode_v2::FSkeletalMeshToMeshDataflowNode_v2(const UE::Dataflow::FNodeParameters& InParam, FGuid InGuid)
	: FDataflowNode(InParam, InGuid)
{
	RegisterInputConnection(&SkeletalMesh);
	RegisterOutputConnection(&Mesh);
}

void FSkeletalMeshToMeshDataflowNode_v2::Evaluate(UE::Dataflow::FContext& Context, const FDataflowOutput* Out) const
{
	if (Out->IsA(&Mesh))
	{
		if (const USkeletalMesh* const InSkeletalMesh = GetValue(Context, &SkeletalMesh))
		{
			// Materials
			TArray<TObjectPtr<UMaterialInterface>> OutMaterials;

			const TArray<FSkeletalMaterial>& InMaterials = InSkeletalMesh->GetMaterials();
			OutMaterials.Reserve(InMaterials.Num());
			for (const FSkeletalMaterial& Material : InMaterials)
			{
				OutMaterials.Emplace(Material.MaterialInterface);
			}

#if WITH_EDITORONLY_DATA
			if (bRecordImportedVertices)
			{
				if (const FSkeletalMeshModel* const MeshModel = InSkeletalMesh->GetImportedModel())
				{
					if (MeshModel->LODModels.IsValidIndex(LODLevel))
					{
						const FSkeletalMeshLODModel* const SkeletalMeshLODModel = &MeshModel->LODModels[LODLevel];

						TObjectPtr<UDynamicMesh> NewMesh = NewObject<UDynamicMesh>();
						NewMesh->Reset();

						UE::Geometry::FDynamicMesh3& DynMesh = NewMesh->GetMeshRef();

						FSkeletalMeshLODModelToDynamicMesh Converter {.RefSkeleton = &InSkeletalMesh->GetRefSkeleton()};
						constexpr bool bCopyTangentsTrue = true;
						Converter.Convert(SkeletalMeshLODModel, DynMesh, bCopyTangentsTrue); // Tangents are needed by RigidBinding

						// Set ImportedVertices
						TArray<int32> VertexToImportedVertexIDMap;
						VertexToImportedVertexIDMap.SetNumUninitialized(DynMesh.VertexCount());
						TArray<int32> VertexToRawPointIndicesMap;
						VertexToRawPointIndicesMap.SetNumUninitialized(DynMesh.VertexCount());
						check(DynMesh.VertexCount() == Converter.VertIDMap.Num());

						const TArray<int32>& LODModelToImportVertexMap = SkeletalMeshLODModel->MeshToImportVertexMap;
						const TArray<uint32>& RawPointIndices = SkeletalMeshLODModel->GetRawPointIndices();

						for (int32 DynMeshVertexIdx = 0; DynMeshVertexIdx < DynMesh.VertexCount(); ++DynMeshVertexIdx)
						{
							const int32 LODModelVertexIdx = Converter.VertIDMap[DynMeshVertexIdx];
							const int32 ImportVertexIdx = LODModelToImportVertexMap[LODModelVertexIdx];
							const int32 RawPointIdx = RawPointIndices[LODModelVertexIdx];
							VertexToImportedVertexIDMap[DynMeshVertexIdx] = ImportVertexIdx;
							VertexToRawPointIndicesMap[DynMeshVertexIdx] = RawPointIdx;
						}
						using namespace SkeletalMeshToMeshDataflowNodes::Private;
						AttachVertexMappingData(ImportedVertexVIDsAttrName, VertexToImportedVertexIDMap, DynMesh);
						AttachVertexMappingData(RawPointIndicesVIDsAttrName, VertexToRawPointIndicesMap, DynMesh);

						TObjectPtr<UDataflowMesh> NewDataflowMesh = NewObject<UDataflowMesh>();
						NewDataflowMesh->SetDynamicMesh(DynMesh);
						NewDataflowMesh->SetMaterials(OutMaterials);

						SetValue(Context, NewDataflowMesh, &Mesh);
						return;
					}
				}
			}
			else if (bUseMeshDescription)
			{
				if (const FMeshDescription* const MeshDescription = InSkeletalMesh->GetMeshDescription(LODLevel))
				{
					TObjectPtr<UDynamicMesh> NewMesh = NewObject<UDynamicMesh>();
					NewMesh->Reset();

					UE::Geometry::FDynamicMesh3& DynMesh = NewMesh->GetMeshRef();
					FMeshDescriptionToDynamicMesh Converter;
					Converter.bVIDsFromNonManifoldMeshDescriptionAttr = true;
					Converter.Convert(MeshDescription, DynMesh, true);

					TObjectPtr<UDataflowMesh> NewDataflowMesh = NewObject<UDataflowMesh>();
					NewDataflowMesh->SetDynamicMesh(DynMesh);
					NewDataflowMesh->SetMaterials(OutMaterials);

					SetValue(Context, NewDataflowMesh, &Mesh);
					return;
				}
			}
			else
#endif
			{
				if (const FSkeletalMeshRenderData* const RenderData = InSkeletalMesh->GetResourceForRendering())
				{
					if (RenderData->LODRenderData.IsValidIndex(LODLevel))
					{
						const FSkeletalMeshLODRenderData* const SkeletalMeshLODRenderData = &RenderData->LODRenderData[LODLevel];

						TObjectPtr<UDynamicMesh> NewMesh = NewObject<UDynamicMesh>();
						NewMesh->Reset();

						UE::Geometry::FDynamicMesh3& DynMesh = NewMesh->GetMeshRef();

						UE::Geometry::FSkeletalMeshLODRenderDataToDynamicMesh::ConversionOptions  ConversionOptions;
						UE::Geometry::FSkeletalMeshLODRenderDataToDynamicMesh::Convert(SkeletalMeshLODRenderData, InSkeletalMesh->GetRefSkeleton(), ConversionOptions, DynMesh);

						TObjectPtr<UDataflowMesh> NewDataflowMesh = NewObject<UDataflowMesh>();
						NewDataflowMesh->SetDynamicMesh(DynMesh);
						NewDataflowMesh->SetMaterials(OutMaterials);

						SetValue(Context, NewDataflowMesh, &Mesh);
						return;
					}
				}
			}
		}

		SetValue(Context, TObjectPtr<UDataflowMesh>(NewObject<UDataflowMesh>()), &Mesh);
	}
}

// -----------------------------------------------------------------------------------------------------------------------------------
