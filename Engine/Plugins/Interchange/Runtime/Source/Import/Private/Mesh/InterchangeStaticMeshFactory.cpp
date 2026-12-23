// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Mesh/InterchangeStaticMeshFactory.h"

#include "InterchangeAssetImportData.h"
#include "InterchangeCommonPipelineDataFactoryNode.h"
#include "InterchangeImportCommon.h"
#include "InterchangeImportLog.h"
#include "InterchangeManager.h"
#include "InterchangeMeshNode.h"
#include "InterchangeMeshUtilities.h"
#include "InterchangeSourceData.h"
#include "InterchangeStaticMeshFactoryNode.h"
#include "InterchangeStaticMeshLodDataNode.h"
#include "Mesh/InterchangeMeshHelper.h"
#include "Mesh/InterchangeMeshPayloadInterface.h"
#include "Nodes/InterchangeBaseNodeContainer.h"

#include "Components/ComponentInterfaces.h"
#include "Components/PrimitiveComponent.h"
#include "Engine/StaticMesh.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "MeshBudgetProjectSettings.h"
#include "ObjectCacheContext.h"
#include "PhysicsEngine/BodySetup.h"
#include "PhysicsEngine/BoxElem.h"
#include "PhysicsEngine/ConvexElem.h"
#include "PhysicsEngine/SphereElem.h"
#include "PhysicsEngine/SphylElem.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshEngineData.h"
#include "StaticMeshOperations.h"
#include "StaticMeshResources.h"
#if WITH_EDITOR
#include "Editor/UnrealEd/Private/GeomFitUtils.h"
#endif
#if WITH_EDITORONLY_DATA
#include "Engine/StaticMeshSourceData.h"
#include "StaticMeshEditorData.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(InterchangeStaticMeshFactory)

#if WITH_EDITORONLY_DATA
#include "EditorFramework/AssetImportData.h"
#endif //WITH_EDITORONLY_DATA

static bool GInterchangeUseHashAsGuid = true;
static FAutoConsoleVariableRef CCvarInterchangeUseHashAsGuid(
	TEXT("Interchange.FeatureFlags.Import.UseHashAsGuid"),
	GInterchangeUseHashAsGuid,
	TEXT("Whether to enable the bUseHashAsGuid option when importing Static Meshes. Useful to prevent recomputing content already in cache and improve import time."),
	ECVF_Default);

static bool GInterchangeMarkAsNotHavingNavigationData = false;
static FAutoConsoleVariableRef CCvarInterchangeMarkAsNotHavingNavigationData(
	TEXT("Interchange.FeatureFlags.Import.MarkAsNotHavingNavigationData"),
	GInterchangeMarkAsNotHavingNavigationData,
	TEXT("If true, newly imported Static Meshes will have \"Has Navigation Data\" option disabled and will be ignored during navmesh generation."),
	ECVF_Default);

static bool GInterchangeNeverNeedsCookedCollisionData = false;
static FAutoConsoleVariableRef CCvarInterchangeNeverNeedsCookedCollisionData(
	TEXT("Interchange.FeatureFlags.Import.NeverNeedsCookedCollisionData"),
	GInterchangeNeverNeedsCookedCollisionData,
	TEXT("If true, imported Static Meshes will have \"Never Needs Cooked Collision Data\" option enabled and will prevent them from having a Complex Collision. Only used if Import Collisions setting is disabled."),
	ECVF_Default);

UClass* UInterchangeStaticMeshFactory::GetFactoryClass() const
{
	return UStaticMesh::StaticClass();
}

void UInterchangeStaticMeshFactory::CreatePayloadTasks(const FImportAssetObjectParams& Arguments, bool bAsync, TArray<TSharedPtr<UE::Interchange::FInterchangeTaskBase>>& PayloadTasks)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UInterchangeStaticMeshFactory::CreatePayloadTasks);

	UInterchangeStaticMeshFactoryNode* StaticMeshFactoryNode = Cast<UInterchangeStaticMeshFactoryNode>(Arguments.AssetNode);
	if (StaticMeshFactoryNode == nullptr)
	{
		return;
	}

	TArray<FString> LodDataUniqueIds;
	StaticMeshFactoryNode->GetLodDataUniqueIds(LodDataUniqueIds);

	const int32 LodCount = FMath::Min(LodDataUniqueIds.Num(), MAX_STATIC_MESH_LODS);

	ensure(LodDataUniqueIds.Num() >= LodCount);

	const IInterchangeMeshPayloadInterface* MeshTranslatorPayloadInterface = Cast<IInterchangeMeshPayloadInterface>(Arguments.Translator);
	if (!MeshTranslatorPayloadInterface)
	{
		UE_LOGF(LogInterchangeImport, Error, "Cannot import static mesh. The translator does not implement IInterchangeMeshPayloadInterface.");
		return;
	}

	FTransform GlobalOffsetTransform = FTransform::Identity;
	bool bBakeMeshes = false;
	bool bBakePivotMeshes = false;
	if (UInterchangeCommonPipelineDataFactoryNode* CommonPipelineDataFactoryNode = UInterchangeCommonPipelineDataFactoryNode::GetUniqueInstance(Arguments.NodeContainer))
	{
		CommonPipelineDataFactoryNode->GetCustomGlobalOffsetTransform(GlobalOffsetTransform);
		CommonPipelineDataFactoryNode->GetBakeMeshes(bBakeMeshes);
		if (!bBakeMeshes)
		{
			CommonPipelineDataFactoryNode->GetBakePivotMeshes(bBakePivotMeshes);
		}
	}

	PayloadsPerLodIndex.Reserve(LodCount);
	int32 CurrentLodIndex = 0;

	UE::Interchange::FAttributeStorage PayloadAttributes;
	UInterchangeMeshFactoryNode::CopyPayloadKeyStorageAttributes(StaticMeshFactoryNode, PayloadAttributes);

	TMap<FString, FString> SlotNameRemaps;
	StaticMeshFactoryNode->GetMaterialSlotNameRemaps(SlotNameRemaps);

	for (int32 LodIndex = 0; LodIndex < LodCount; ++LodIndex)
	{
		FString LodUniqueId = LodDataUniqueIds[LodIndex];
		const UInterchangeStaticMeshLodDataNode* LodDataNode = Cast<UInterchangeStaticMeshLodDataNode>(Arguments.NodeContainer->GetNode(LodUniqueId));
		if (!LodDataNode)
		{
			UE_LOGF(LogInterchangeImport, Warning, "Invalid LOD when importing StaticMesh asset %ls.", *Arguments.AssetName);
			continue;
		}

		FLodPayloads& LodPayloads = PayloadsPerLodIndex.FindOrAdd(LodIndex);

		auto AddMeshPayloads = [&Arguments, MeshTranslatorPayloadInterface, bBakeMeshes, bBakePivotMeshes, &GlobalOffsetTransform, &PayloadTasks, bAsync, &PayloadAttributes, LodCount, &SlotNameRemaps, LodIndex]
			(const TArray<FInterchangeLODMeshData>& MeshNodeUidTransformsPairs, TMap<FInterchangeMeshPayLoadKey, UE::Interchange::FMeshPayload>& PayloadPerKey)
			{
				PayloadPerKey.Reserve(MeshNodeUidTransformsPairs.Num());

				for (const FInterchangeLODMeshData& MeshNodeUidTransformsPair : MeshNodeUidTransformsPairs)
				{
					const UInterchangeMeshNode* MeshNode = Cast<UInterchangeMeshNode>(Arguments.NodeContainer->GetNode(MeshNodeUidTransformsPair.MeshUid));
					
					if (!ensure(MeshNode))
					{
						UE_LOGF(LogInterchangeImport, Warning, "Invalid LOD mesh reference when importing StaticMesh asset %ls.", *Arguments.AssetName);
						continue;
					}

					TOptional<FInterchangeMeshPayLoadKey> OptionalPayLoadKey = MeshNode->GetPayLoadKey();
					if (!ensure(OptionalPayLoadKey.IsSet()))
					{
						UE_LOGF(LogInterchangeImport, Warning, "Empty LOD mesh reference payload when importing StaticMesh asset %ls.", *Arguments.AssetName);
						continue;
					}

					FInterchangeMeshPayLoadKey& PayLoadKey = OptionalPayLoadKey.GetValue();
					
					FInterchangeMeshPayLoadKey GlobalPayLoadKey = PayLoadKey;
					GlobalPayLoadKey.UniqueId += FInterchangeMeshPayLoadKey::GetTransformString(MeshNodeUidTransformsPair.Transform);

					//Two contributions of one mesh at one transform are the same geometry in the same place, so the key
					//folds them together and only the first is appended. A renamed contribution is the exception: the
					//pipeline renames only where one disagrees with an earlier one about a material, so folding it away
					//would drop a section it has already recorded a slot name and a material for.
					if (UInterchangeMeshFactoryNode::HasAnyMaterialSlotNameRemapForContribution(SlotNameRemaps, LodIndex, MeshNodeUidTransformsPair.ContributingNodeUid))
					{
						GlobalPayLoadKey.UniqueId += MeshNodeUidTransformsPair.ContributingNodeUid;
					}

					if (!PayloadPerKey.Contains(GlobalPayLoadKey))
					{
						UE::Interchange::FMeshPayload& Payload = PayloadPerKey.FindOrAdd(GlobalPayLoadKey);
						Payload.Transform = MeshNodeUidTransformsPair.Transform;
						Payload.MeshName = PayLoadKey.UniqueId;
						//Where the pipeline gave this contribution's material slots names of their own, it recorded them
						//on the factory node against this uid, the geometry still carrying the original names. The append
						//further down needs the uid to find them.
						Payload.ContributingNodeUid = MeshNodeUidTransformsPair.ContributingNodeUid;
						PayloadAttributes.RegisterAttribute(UE::Interchange::FAttributeKey{ UE::Interchange::MeshPayload::Attributes::MeshGlobalTransform }, MeshNodeUidTransformsPair.Transform);
						TSharedPtr<UE::Interchange::FInterchangeTaskLambda, ESPMode::ThreadSafe> TaskGetMeshPayload = MakeShared<UE::Interchange::FInterchangeTaskLambda, ESPMode::ThreadSafe>(bAsync ? UE::Interchange::EInterchangeTaskThread::AsyncThread : UE::Interchange::EInterchangeTaskThread::GameThread
							, [&Payload, MeshTranslatorPayloadInterface, PayLoadKey, PayloadAttributes]()
							{
								TRACE_CPUPROFILER_EVENT_SCOPE(UInterchangeStaticMeshFactory::GetMeshPayloadDataTask);
								if (ensure(!Payload.PayloadData.IsSet()))
								{
									Payload.PayloadData = MeshTranslatorPayloadInterface->GetMeshPayloadData(PayLoadKey, PayloadAttributes);
								}
							});
						PayloadTasks.Add(TaskGetMeshPayload);
					}
				}
			};

		TArray<FInterchangeLODMeshData> LODMeshDataArray;
		LodDataNode->GetLODMeshDataArray(LODMeshDataArray);
		AddMeshPayloads(LODMeshDataArray, LodPayloads.MeshPayloadPerKey);

		if (LodIndex == 0)
		{
			TArray<FInterchangeLODMeshData> BoxColliderMeshDataArray;
			LodDataNode->GetBoxCollisionsMeshDataArray(BoxColliderMeshDataArray);
			AddMeshPayloads(BoxColliderMeshDataArray, LodPayloads.CollisionBoxPayloadPerKey);

			TArray<FInterchangeLODMeshData> SphereColliderMeshDataArray;
			LodDataNode->GetSphereCollisionsMeshDataArray(SphereColliderMeshDataArray);
			AddMeshPayloads(SphereColliderMeshDataArray, LodPayloads.CollisionSpherePayloadPerKey);

			TArray<FInterchangeLODMeshData> CapsuleColliderMeshDataArray;
			LodDataNode->GetCapsuleCollisionsMeshDataArray(CapsuleColliderMeshDataArray);
			AddMeshPayloads(CapsuleColliderMeshDataArray, LodPayloads.CollisionCapsulePayloadPerKey);

			TArray<FInterchangeLODMeshData> ConvexColliderMeshDataArray;
			LodDataNode->GetConvexCollisionsMeshDataArray(ConvexColliderMeshDataArray);
			AddMeshPayloads(ConvexColliderMeshDataArray, LodPayloads.CollisionConvexPayloadPerKey);
		}
	}
}

namespace UE::Interchange::Private::InterchangeStaticMeshFactory
{
	void RecreatePhysicsState(TArray<TWeakObjectPtr<UPrimitiveComponent>>& Components)
	{
		for (const TWeakObjectPtr<UPrimitiveComponent>& WeakComponent : Components)
		{
			UPrimitiveComponent* Component = WeakComponent.Get();
			if (Component && Component->IsRegistered())
			{
				Component->RecreatePhysicsState();
			}
		}

		Components.Empty();
	}
}

UInterchangeFactoryBase::FImportAssetResult UInterchangeStaticMeshFactory::BeginImportAsset_GameThread(const FImportAssetObjectParams& Arguments)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UInterchangeStaticMeshFactory::BeginImportAsset_GameThread);

	//We must ensure we use the same settings until the import is finish, EditorUtilities->IsRuntimeOrPIE() can return a different
	//value during an asynchronous import
	ImportAssetObjectData.bIsAppGame = false;
	if (UInterchangeEditorUtilitiesBase* EditorUtilities = UInterchangeManager::GetInterchangeManager().GetEditorUtilities())
	{
		ImportAssetObjectData.bIsAppGame = EditorUtilities->IsRuntimeOrPIE();
	}

	FImportAssetResult ImportAssetResult;
	UStaticMesh* StaticMesh = nullptr;
	if (!Arguments.AssetNode || !Arguments.AssetNode->GetObjectClass()->IsChildOf(GetFactoryClass()))
	{
		return ImportAssetResult;
	}

	const UInterchangeStaticMeshFactoryNode* StaticMeshFactoryNode = Cast<UInterchangeStaticMeshFactoryNode>(Arguments.AssetNode);
	if (StaticMeshFactoryNode == nullptr)
	{
		return ImportAssetResult;
	}

	UObject* ExistingAsset = Arguments.ReimportObject;
	if (!ExistingAsset)
	{
		FSoftObjectPath ReferenceObject;
		if (StaticMeshFactoryNode->GetCustomReferenceObject(ReferenceObject))
		{
			ExistingAsset = ReferenceObject.TryLoad();
		}
	}

	// create a new static mesh or overwrite existing asset, if possible
	if (!ExistingAsset)
	{
		StaticMesh = NewObject<UStaticMesh>(Arguments.Parent, *Arguments.AssetName, RF_Public | RF_Standalone);

		if (GInterchangeMarkAsNotHavingNavigationData)
		{
			StaticMesh->GetPartial<FStaticMeshEngineData>().MarkAsNotHavingNavigationData();
		}
	}
	else
	{
		//This is a reimport, we are just re-updating the source data
		StaticMesh = Cast<UStaticMesh>(ExistingAsset);

		// Clear the render data on the existing static mesh from the game thread so that we're ready to update it
		if (StaticMesh && StaticMesh->AreRenderingResourcesInitialized())
		{
			const bool bInvalidateLighting = true;
			const bool bRefreshBounds = true;
			FStaticMeshComponentRecreateRenderStateContext RecreateRenderStateContext(StaticMesh, bInvalidateLighting, bRefreshBounds);
			StaticMesh->ReleaseResources();
			StaticMesh->ReleaseResourcesFence.Wait();
			
			StaticMesh->SetRenderData(nullptr);
		}

		// The physics state of the components that use this mesh holds pointers to the collision shapes of its body setup,
		// and ImportAsset_Async replaces those shapes from another thread. For example, a movable actor placed with this mesh
		// would read the freed shapes when its collision profile is next updated. Destroy that physics state here, and
		// EndImportAsset_GameThread will recreate it once the new collision is in place
		if (StaticMesh)
		{
			FObjectCacheContextScope ObjectCacheScope;
			for (IStaticMeshComponent* Component : ObjectCacheScope.GetContext().GetStaticMeshComponents(StaticMesh))
			{
				UPrimitiveComponent* PrimitiveComponent = Cast<UPrimitiveComponent>(Component->GetPrimitiveComponentInterface()->GetUObject());
				if (PrimitiveComponent && PrimitiveComponent->IsPhysicsStateCreated())
				{
					PrimitiveComponent->DestroyPhysicsState();
					ImportAssetObjectData.ComponentsWithoutPhysicsState.Add(PrimitiveComponent);
				}
			}
		}
	}
	
	if (!StaticMesh)
	{
		if (!Arguments.ReimportObject)
		{
			UE_LOGF(LogInterchangeImport, Warning, "Could not create StaticMesh asset %ls.", *Arguments.AssetName);
		}
		return ImportAssetResult;
	}

	// create the BodySetup on the game thread
	if (!ExistingAsset)
	{
		StaticMesh->GetPartial<FStaticMeshEngineData>().CreateBodySetup();
	}
	
#if WITH_EDITOR
	if (!ImportAssetObjectData.bIsAppGame)
	{
		StaticMesh->PreEditChange(nullptr);
	}
#endif // WITH_EDITOR

	ImportAssetResult.ImportedObject = StaticMesh;
	return ImportAssetResult;
}

UInterchangeFactoryBase::FImportAssetResult UInterchangeStaticMeshFactory::ImportAsset_Async(const FImportAssetObjectParams& Arguments)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UInterchangeStaticMeshFactory::ImportAsset_Async);

	FImportAssetResult ImportAssetResult;
	if (!Arguments.AssetNode || !Arguments.AssetNode->GetObjectClass()->IsChildOf(GetFactoryClass()))
	{
		return ImportAssetResult;
	}

	UInterchangeStaticMeshFactoryNode* StaticMeshFactoryNode = Cast<UInterchangeStaticMeshFactoryNode>(Arguments.AssetNode);
	if (StaticMeshFactoryNode == nullptr)
	{
		return ImportAssetResult;
	}

	UObject* StaticMeshObject = UE::Interchange::FFactoryCommon::AsyncFindObject(StaticMeshFactoryNode, GetFactoryClass(), Arguments.Parent, Arguments.AssetName);
	const bool bReimport = Arguments.ReimportObject && StaticMeshObject;

	if (!StaticMeshObject)
	{
		UE_LOGF(LogInterchangeImport, Error, "Could not import the StaticMesh asset %ls because the asset does not exist.", *Arguments.AssetName);
		return ImportAssetResult;
	}

	UStaticMesh* StaticMesh = Cast<UStaticMesh>(StaticMeshObject);
	if (!ensure(StaticMesh))
	{
		UE_LOGF(LogInterchangeImport, Error, "Could not cast to StaticMesh asset %ls.", *Arguments.AssetName);
		return ImportAssetResult;
	}

	ensure(!StaticMesh->AreRenderingResourcesInitialized());

	TArray<FString> LodDataUniqueIds;
	StaticMeshFactoryNode->GetLodDataUniqueIds(LodDataUniqueIds);

	const int32 LodCount = FMath::Min(LodDataUniqueIds.Num(), MAX_STATIC_MESH_LODS);
	if (LodCount != LodDataUniqueIds.Num())
	{
		const int32 LodCountDiff = LodDataUniqueIds.Num() - MAX_STATIC_MESH_LODS;
		UE_LOGF(LogInterchangeImport, Warning, "Reached the maximum number of LODs for a Static Mesh (%d) - discarding %d LOD meshes.", MAX_STATIC_MESH_LODS, LodCountDiff);
	}
	ensure(LodDataUniqueIds.Num() >= LodCount);

#if WITH_EDITOR
	const int32 PrevLodCount = StaticMesh->GetPartial<FStaticMeshEditorData>().GetNumSourceModels();
	const int32 FinalLodCount = FMath::Max(PrevLodCount, LodCount);
	StaticMesh->GetPartial<FStaticMeshEditorData>().SetNumSourceModels(FinalLodCount);
#endif // WITH_EDITOR

	// If we are reimporting, cache the existing vertex colors so they can be optionally reapplied after reimport
	TMap<FVector3f, FColor> ExisitingVertexColorData;
	if (bReimport)
	{
		StaticMesh->GetPartial<FStaticMeshEngineData>().GetVertexColorData(ExisitingVertexColorData);
	}

	TMap<FString, FString> SlotNameRemaps;
	StaticMeshFactoryNode->GetMaterialSlotNameRemaps(SlotNameRemaps);

	bool bRetainPolygons = false;
	StaticMeshFactoryNode->GetCustomRetainPolygons(bRetainPolygons);
	
	//Call the mesh helper to create the missing material and to use the unmatched existing slot with the unmatch import slot
	{
		using namespace UE::Interchange::Private::MeshHelper;
		TMap<FString, FString> SlotMaterialDependencies;
		StaticMeshFactoryNode->GetSlotMaterialDependencies(SlotMaterialDependencies);
		StaticMeshFactorySetupAssetMaterialArray(StaticMesh->GetStaticMaterials(), SlotMaterialDependencies, Arguments.NodeContainer, bReimport);
	}

	TArray<FMeshDescription>& LodMeshDescriptions = ImportAssetObjectData.LodMeshDescriptions;
	LodMeshDescriptions.SetNum(LodCount);

	bool bImportCollision = false;
	EInterchangeMeshCollision Collision = EInterchangeMeshCollision::None;
	bool bImportedCustomCollision = false;
	int32 CurrentLodIndex = 0;
	for (int32 LodIndex = 0; LodIndex < LodCount; ++LodIndex)
	{
		if (!PayloadsPerLodIndex.Contains(LodIndex))
		{
			UE_LOGF(LogInterchangeImport, Error, "LOD %d do not have any valid payload to create a mesh when importing StaticMesh asset %ls.", LodIndex, *Arguments.AssetName);
			continue;
		}

		FString LodUniqueId = LodDataUniqueIds[LodIndex];
		const UInterchangeStaticMeshLodDataNode* LodDataNode = Cast<UInterchangeStaticMeshLodDataNode>(Arguments.NodeContainer->GetNode(LodUniqueId));
		if (!LodDataNode)
		{
			UE_LOGF(LogInterchangeImport, Warning, "Invalid LOD when importing StaticMesh asset %ls.", *Arguments.AssetName);
			continue;
		}

		// Add the lod mesh data to the static mesh
		FMeshDescription& LodMeshDescription = LodMeshDescriptions[CurrentLodIndex];

		FStaticMeshOperations::FAppendSettings AppendSettings;
		for (int32 ChannelIdx = 0; ChannelIdx < FStaticMeshOperations::FAppendSettings::MAX_NUM_UV_CHANNELS; ++ChannelIdx)
		{
			AppendSettings.bMergeUVChannels[ChannelIdx] = true;
		}
		
		// Merge the SourceObjectName attribute, if it exists on both the target and source.
		AppendSettings.bMergeObjectName = true;

		// Translators can put extra data on the vertex instances of the mesh descriptions they hand out (e.g. the USD
		// translator stores the primvars a material wants baked into a texture that way), and post import pipelines
		// expect to find it on the combined mesh. Without this only the payload we move in first would keep it
		AppendSettings.bMergeCustomVertexInstanceAttributes = true;

		// Fill the lod mesh description using all combined mesh parts
		FLodPayloads* LodPayloads = &PayloadsPerLodIndex.FindChecked(LodIndex);

		// Move the mesh description from the first valid payload that has no rename of its own, and append every other
		// payload - which is all of them where that first one is renamed, the target then starting out registered but empty.
		bool bLodMeshInitialized = false;

		for (TPair<FInterchangeMeshPayLoadKey, UE::Interchange::FMeshPayload>& KeyAndPayload : LodPayloads->MeshPayloadPerKey)
		{
			const TOptional<UE::Interchange::FMeshPayloadData>& LodMeshPayload = KeyAndPayload.Value.PayloadData;
			if (!LodMeshPayload.IsSet())
			{
				UE_LOGF(LogInterchangeImport, Warning, "Invalid static mesh payload key for StaticMesh asset %ls.", *Arguments.AssetName);
				continue;
			}

			if (LodMeshPayload->MeshDescription.IsEmpty())
			{
				continue;
			}

			//Moving takes the payload's own slot names, so it is the same as appending only where nothing renamed this
			//contribution - the move has no polygon group remap to apply a rename with. Asked of the payload rather
			//than of the whole table so that one rename somewhere does not cost every LOD its move.
			const bool bMovePayload = !bLodMeshInitialized
				&& !UE::Interchange::Private::MeshHelper::HasMaterialSlotNameRemap(LodMeshPayload->MeshDescription, SlotNameRemaps, LodIndex, KeyAndPayload.Value.ContributingNodeUid);

			if (bMovePayload)
			{
				FMeshDescription& MeshDescription = const_cast<FMeshDescription&>(LodMeshPayload->MeshDescription);

				// If retaining polygons, try to polygonize the mesh before just copying the first mesh across.
				if (!bRetainPolygons || !UE::Interchange::Private::MeshHelper::PolygonizeMesh(MeshDescription, LodMeshDescription))
				{
					LodMeshDescription = MoveTemp(MeshDescription); // This is emptying the mesh description inside PayloadsPerLodIndex
				}

				bLodMeshInitialized = true;
			}
			else
			{
				if (!bLodMeshInitialized)
				{
					//Nothing was moved in, so the target has no attributes of its own to be appended into.
					FStaticMeshAttributes LodMeshAttributes(LodMeshDescription);
					LodMeshAttributes.Register();
					bLodMeshInitialized = true;
				}

				//A rename recorded by the pipeline is the only record that this instance was given a section of its own,
				//the geometry still carrying the original slot name. Re-bound every iteration because the delegate is
				//tied to the instance being appended, and left off entirely when nothing was renamed so that untouched
				//imports keep merging polygon groups by name.
				if (!SlotNameRemaps.IsEmpty())
				{
					AppendSettings.PolygonGroupsDelegate = FAppendPolygonGroupsDelegate::CreateLambda(
						[&SlotNameRemaps, LodIndex, ContributingNodeUid = KeyAndPayload.Value.ContributingNodeUid](const FMeshDescription& SourceMesh, FMeshDescription& TargetMesh, PolygonGroupMap& RemapPolygonGroup)
						{
							UE::Interchange::Private::MeshHelper::RemapPolygonGroups(SourceMesh, TargetMesh, RemapPolygonGroup, SlotNameRemaps, LodIndex, ContributingNodeUid);
						});
				}
				
				// Polygonize the payload mesh before appending.
				FMeshDescription PolygonizedMesh;
				const FMeshDescription* SourceMesh = &LodMeshPayload->MeshDescription;
					
				if (bRetainPolygons && UE::Interchange::Private::MeshHelper::PolygonizeMesh(*SourceMesh, PolygonizedMesh))
				{
					SourceMesh = &PolygonizedMesh;
				}

				FStaticMeshOperations::AppendMeshDescription(*SourceMesh, LodMeshDescription, AppendSettings);
			}
		}

		// Manage vertex color
		// Replace -> do nothing, we want to use the translated source data
		// Ignore -> remove vertex color from import data (when we re-import, ignore have to put back the current mesh vertex color)
		// Override -> replace the vertex color by the override color
		// @todo: new mesh description attribute for painted vertex colors?
		{
			FStaticMeshAttributes Attributes(LodMeshDescription);
			TVertexInstanceAttributesRef<FVector4f> VertexInstanceColors = Attributes.GetVertexInstanceColors();
			bool bReplaceVertexColor = false;
			StaticMeshFactoryNode->GetCustomVertexColorReplace(bReplaceVertexColor);
			if (!bReplaceVertexColor)
			{
				bool bIgnoreVertexColor = false;
				StaticMeshFactoryNode->GetCustomVertexColorIgnore(bIgnoreVertexColor);
				if (bIgnoreVertexColor)
				{
					for (const FVertexInstanceID& VertexInstanceID : LodMeshDescription.VertexInstances().GetElementIDs())
					{
						//If we have old vertex color (reimport), we want to keep it if the option is ignore
						if (ExisitingVertexColorData.Num() > 0)
						{
							const FVector3f& VertexPosition = LodMeshDescription.GetVertexPosition(LodMeshDescription.GetVertexInstanceVertex(VertexInstanceID));
							const FColor* PaintedColor = ExisitingVertexColorData.Find(VertexPosition);
							if (PaintedColor)
							{
								// A matching color for this vertex was found
								VertexInstanceColors[VertexInstanceID] = FVector4f(FLinearColor(*PaintedColor));
							}
							else
							{
								//Flush the vertex color
								VertexInstanceColors[VertexInstanceID] = FVector4f(FLinearColor(FColor::White));
							}
						}
						else
						{
							//Flush the vertex color
							VertexInstanceColors[VertexInstanceID] = FVector4f(FLinearColor(FColor::White));
						}
					}
				}
				else
				{
					FColor OverrideVertexColor;
					if (StaticMeshFactoryNode->GetCustomVertexColorOverride(OverrideVertexColor))
					{
						for (const FVertexInstanceID& VertexInstanceID : LodMeshDescription.VertexInstances().GetElementIDs())
						{
							VertexInstanceColors[VertexInstanceID] = FVector4f(FLinearColor(OverrideVertexColor));
						}
					}
				}
			}
		}

		// Import collision geometry
		if (CurrentLodIndex == 0)
		{
			LodDataNode->GetImportCollision(bImportCollision);
			LodDataNode->GetImportCollisionType(Collision);
			if(bImportCollision)
			{
				if (bReimport)
				{
					//Let's clean only the imported collisions first in order 
					// to store the previous editor-generated collisions to re-generate them later in the Game Thread with their properties
					ImportAssetObjectData.AggregateGeom = StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->AggGeom;
					StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->AggGeom.EmptyElements();
				}

				bool bForceGeneration = false;
				if (!LodDataNode->GetForceCollisionPrimitiveGeneration(bForceGeneration))
				{
					bForceGeneration = false;
				}

				using namespace UE::Interchange::Private::MeshHelper;
				bImportedCustomCollision |= ImportBoxCollision(Arguments, LodPayloads->CollisionBoxPayloadPerKey, StaticMesh, bForceGeneration);
				bImportedCustomCollision |= ImportCapsuleCollision(Arguments, LodPayloads->CollisionCapsulePayloadPerKey, StaticMesh);
				bImportedCustomCollision |= ImportSphereCollision(Arguments, LodPayloads->CollisionSpherePayloadPerKey, StaticMesh, bForceGeneration);
				bImportedCustomCollision |= ImportConvexCollision(Arguments, LodPayloads->CollisionConvexPayloadPerKey, StaticMesh, LodDataNode);
			}
		}

		CurrentLodIndex++;
	}

#if WITH_EDITOR
	{
		// Default to AutoComputeLODScreenSizes in case the attribute is not set.
		bool bAutoComputeLODScreenSize = true;
		StaticMeshFactoryNode->GetCustomAutoComputeLODScreenSizes(bAutoComputeLODScreenSize);

		TArray<float> LodScreenSizes;
		StaticMeshFactoryNode->GetLODScreenSizes(LodScreenSizes);

		const bool bIsAReimport = Arguments.ReimportObject != nullptr;
		SetupSourceModelsSettings(*StaticMesh, LodMeshDescriptions, bAutoComputeLODScreenSize, LodScreenSizes, PrevLodCount, FinalLodCount, bIsAReimport);

		// SetupSourceModelsSettings can change the destination lightmap UV index
		// Make sure the destination lightmap UV index on the factory node takes
		// in account the potential change
		int32 FactoryDstLightmapIndex;
		if (StaticMeshFactoryNode->GetCustomDstLightmapIndex(FactoryDstLightmapIndex) && StaticMesh->GetPartial<FStaticMeshEngineData>().GetLightMapCoordinateIndex() > FactoryDstLightmapIndex)
		{
			StaticMeshFactoryNode->SetCustomDstLightmapIndex(StaticMesh->GetPartial<FStaticMeshEngineData>().GetLightMapCoordinateIndex());
		}
	}
#endif // WITH_EDITOR

	ImportAssetObjectData.bImportCollision = bImportCollision;
	ImportAssetObjectData.Collision = Collision;
	ImportAssetObjectData.bImportedCustomCollision = bImportedCustomCollision;

	// Getting the file Hash will cache it into the source data
	Arguments.SourceData->GetFileContentHash();

	BuildFromMeshDescriptions(*StaticMesh);

	ImportAssetResult.ImportedObject = StaticMeshObject;
	return ImportAssetResult;
}

UInterchangeFactoryBase::FImportAssetResult UInterchangeStaticMeshFactory::EndImportAsset_GameThread(const FImportAssetObjectParams& Arguments)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UInterchangeStaticMeshFactory::EndImportAsset_GameThread);

	FImportAssetResult ImportAssetResult;
	if (!Arguments.AssetNode || !Arguments.AssetNode->GetObjectClass()->IsChildOf(GetFactoryClass()))
	{
		return ImportAssetResult;
	}

	UInterchangeStaticMeshFactoryNode* StaticMeshFactoryNode = Cast<UInterchangeStaticMeshFactoryNode>(Arguments.AssetNode);
	if (StaticMeshFactoryNode == nullptr)
	{
		return ImportAssetResult;
	}

	// create an asset if it doesn't exist
	UObject* ExistingAsset = StaticFindObject(nullptr, Arguments.Parent, *Arguments.AssetName);

	const bool bReimport = Arguments.ReimportObject && ExistingAsset;

	UStaticMesh* StaticMesh = Cast<UStaticMesh>(ExistingAsset);
	if (!ensure(StaticMesh))
	{
		UE_LOGF(LogInterchangeImport, Error, "Could not create StaticMesh asset %ls.", *Arguments.AssetName);
		return ImportAssetResult;
	}

	if (ImportAssetObjectData.bIsAppGame)
	{
		if (!Arguments.ReimportObject)
		{
			// Apply all StaticMeshFactoryNode custom attributes to the static mesh asset
			StaticMeshFactoryNode->ApplyAllCustomAttributeToObject(StaticMesh);
		}

		UE::Interchange::Private::InterchangeStaticMeshFactory::RecreatePhysicsState(ImportAssetObjectData.ComponentsWithoutPhysicsState);

		ImportAssetResult.ImportedObject = StaticMesh;
		return ImportAssetResult;
	}

	for (int32 LodIndex = 0; LodIndex < ImportAssetObjectData.LodMeshDescriptions.Num(); ++LodIndex)
	{
		// Add the lod mesh data to the static mesh
		FMeshDescription& LodMeshDescription = ImportAssetObjectData.LodMeshDescriptions[LodIndex];
		if (LodMeshDescription.IsEmpty())
		{
			//All the valid Mesh description are at the beginning of the array
			break;
		}

		// Build section info map from materials
		FStaticMeshConstAttributes StaticMeshAttributes(LodMeshDescription);
		TPolygonGroupAttributesRef<const FName> SlotNames = StaticMeshAttributes.GetPolygonGroupMaterialSlotNames();
#if WITH_EDITOR
		if (bReimport)
		{
			//Match the existing section info map data

			//First find the old mesh description polygon groups name that match with the imported mesh description polygon groups name.
			//Copy the data
			const int32 PreviousSectionCount = StaticMesh->GetSectionInfoMap().GetSectionNumber(LodIndex);
			TMap<FPolygonGroupID, FPolygonGroupID> ImportedToOldPolygonGroupMatch;
			ImportedToOldPolygonGroupMatch.Reserve(LodMeshDescription.PolygonGroups().Num());
			if (StaticMesh->GetPartial<FStaticMeshEditorData>().IsMeshDescriptionValid(LodIndex))
			{
				//Match incoming mesh description with the old mesh description
				FMeshDescription& OldMeshDescription = *StaticMesh->GetPartial<FStaticMeshEditorData>().GetMeshDescription(LodIndex);
				FStaticMeshConstAttributes OldStaticMeshAttributes(OldMeshDescription);
				TPolygonGroupAttributesRef<const FName> OldSlotNames = OldStaticMeshAttributes.GetPolygonGroupMaterialSlotNames();
				for (FPolygonGroupID PolygonGroupID : LodMeshDescription.PolygonGroups().GetElementIDs())
				{
					for (FPolygonGroupID OldPolygonGroupID : OldMeshDescription.PolygonGroups().GetElementIDs())
					{
						if (SlotNames[PolygonGroupID] == OldSlotNames[OldPolygonGroupID])
						{
							ImportedToOldPolygonGroupMatch.FindOrAdd(PolygonGroupID) = OldPolygonGroupID;
							break;
						}
					}
				}
			}
			//Create a new set of mesh section info for this lod
			TArray<FMeshSectionInfo> NewSectionInfoMapData;
			NewSectionInfoMapData.Reserve(LodMeshDescription.PolygonGroups().Num());
			for (FPolygonGroupID PolygonGroupID : LodMeshDescription.PolygonGroups().GetElementIDs())
			{
				if (FPolygonGroupID* OldPolygonGroupID = ImportedToOldPolygonGroupMatch.Find(PolygonGroupID))
				{
					if (StaticMesh->GetSectionInfoMap().IsValidSection(LodIndex, OldPolygonGroupID->GetValue()))
					{
						NewSectionInfoMapData.Add(StaticMesh->GetSectionInfoMap().Get(LodIndex, OldPolygonGroupID->GetValue()));
					}
				}
				else
				{
					//This is an unmatched section, its either added or we did not recover the name
					int32 MaterialSlotIndex = StaticMesh->GetMaterialIndexFromImportedMaterialSlotName(SlotNames[PolygonGroupID]);
					//Missing material slot should have been added before
					if (MaterialSlotIndex == INDEX_NONE)
					{
						MaterialSlotIndex = 0;
					}
					NewSectionInfoMapData.Add(FMeshSectionInfo(MaterialSlotIndex));
				}
			}

			//Clear all section for this LOD
			for (int32 PreviousSectionIndex = 0; PreviousSectionIndex < PreviousSectionCount; ++PreviousSectionIndex)
			{
				StaticMesh->GetSectionInfoMap().Remove(LodIndex, PreviousSectionIndex);
			}
			//Recreate the new section info map
			for (int32 NewSectionIndex = 0; NewSectionIndex < NewSectionInfoMapData.Num(); ++NewSectionIndex)
			{
				StaticMesh->GetSectionInfoMap().Set(LodIndex, NewSectionIndex, NewSectionInfoMapData[NewSectionIndex]);
			}
		}
		else
#endif // WITH_EDITOR
		{
			int32 SectionIndex = 0;
			for (FPolygonGroupID PolygonGroupID : LodMeshDescription.PolygonGroups().GetElementIDs())
			{
				int32 MaterialSlotIndex = StaticMesh->GetMaterialIndexFromImportedMaterialSlotName(SlotNames[PolygonGroupID]);

				// If no material was found with this slot name, fill out a blank slot instead.
				if (MaterialSlotIndex == INDEX_NONE)
				{
					MaterialSlotIndex = StaticMesh->GetStaticMaterials().Emplace(UMaterial::GetDefaultMaterial(MD_Surface), SlotNames[PolygonGroupID]);
#if !WITH_EDITOR
					StaticMesh->GetStaticMaterials()[MaterialSlotIndex].UVChannelData = FMeshUVChannelInfo(1.f);
#endif
				}

#if WITH_EDITOR
				FMeshSectionInfo Info = StaticMesh->GetSectionInfoMap().Get(LodIndex, SectionIndex);
				Info.MaterialIndex = MaterialSlotIndex;
				StaticMesh->GetSectionInfoMap().Remove(LodIndex, SectionIndex);
				StaticMesh->GetSectionInfoMap().Set(LodIndex, SectionIndex, Info);
#endif

				SectionIndex++;
			}
		}
	}

	CommitMeshDescriptions(*StaticMesh);

	UE::Interchange::Private::MeshHelper::ImportSockets(Arguments, StaticMesh, StaticMeshFactoryNode);

	if (!Arguments.ReimportObject)
	{
		// Apply all StaticMeshFactoryNode custom attributes to the static mesh asset
		StaticMeshFactoryNode->ApplyAllCustomAttributeToObject(StaticMesh);
	}
#if WITH_EDITOR
	else
	{
		//Apply the re import strategy 
		UInterchangeAssetImportData* InterchangeAssetImportData = Cast<UInterchangeAssetImportData>(StaticMesh->GetPartial<FStaticMeshEngineData>().GetAssetImportData());
		UInterchangeFactoryBaseNode* PreviousNode = nullptr;
		if (InterchangeAssetImportData)
		{
			PreviousNode = InterchangeAssetImportData->GetStoredFactoryNode(InterchangeAssetImportData->NodeUniqueID);
		}

		UInterchangeFactoryBaseNode* CurrentNode = UInterchangeFactoryBaseNode::DuplicateWithObject(StaticMeshFactoryNode, StaticMesh);
		UE::Interchange::FFactoryCommon::ApplyReimportStrategyToAsset(StaticMesh, PreviousNode, CurrentNode, StaticMeshFactoryNode);

		//Reorder the Hires mesh description in the same order has the lod 0 mesh description
		if (StaticMesh->GetPartial<FStaticMeshEditorData>().IsHiResMeshDescriptionValid())
		{
			FMeshDescription* HiresMeshDescription = StaticMesh->GetPartial<FStaticMeshEditorData>().GetHiResMeshDescription();
			FMeshDescription* Lod0MeshDescription = StaticMesh->GetPartial<FStaticMeshEditorData>().GetMeshDescription(0);
			if (HiresMeshDescription && Lod0MeshDescription)
			{
				StaticMesh->GetPartial<FStaticMeshEditorData>().ModifyHiResMeshDescription();
				FString MaterialNameConflictMsg = TEXT("[Asset ") + StaticMesh->GetPathName() + TEXT("] Nanite high-resolution import has material names that differ from the LOD 0 material name. Your Nanite high-resolution mesh should use the same material names the LOD 0 uses to ensure the sections can be remapped in the same order.");
				FString MaterialCountConflictMsg = TEXT("[Asset ") + StaticMesh->GetPathName() + TEXT("] Nanite high-resolution import doesn't have the same material count as LOD 0. Your Nanite high-resolution mesh should have the same number of materials as LOD 0.");
				FStaticMeshOperations::ReorderMeshDescriptionPolygonGroups(*Lod0MeshDescription, *HiresMeshDescription, MaterialNameConflictMsg, MaterialCountConflictMsg);
				StaticMesh->GetPartial<FStaticMeshEditorData>().CommitHiResMeshDescription();
			}
		}
	}

	// Build Settings from the import dialog (or the Used Group) takes precedence over the one above (we're still preserving the strategy).
	if (!Arguments.ReimportObject || StaticMeshFactoryNode->GetReimportStrategyFlags() != EReimportStrategyFlags::ApplyNoProperties)
	{
		UInterchangeMeshUtilities::ApplyStaticMeshBuildSettings(*StaticMesh, Arguments);
	}

	//Let's now re-generate the previous collisions with their properties, only the extents will be updated	
	if(bReimport)
	{
		if (!StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup())
		{
			StaticMesh->GetPartial<FStaticMeshEngineData>().CreateBodySetup();
		}
		//If we do not have any imported collision, we put back the original collision body setup
		if (StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->AggGeom.GetElementCount() == 0)
		{
			StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->AggGeom = ImportAssetObjectData.AggregateGeom;
		}
		else
		{
			//If there is some collision, we remove the original imported collision and add any editor generated collision
			ImportAssetObjectData.AggregateGeom.EmptyImportedElements();

			for (FKBoxElem& BoxElem : ImportAssetObjectData.AggregateGeom.BoxElems)
			{
				int32 Index = GenerateBoxAsSimpleCollision(StaticMesh, false);
				FKBoxElem& NewBoxElem = StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->AggGeom.BoxElems[Index];
				//Copy element
				NewBoxElem = BoxElem;
			}

			for (FKSphereElem& SphereElem : ImportAssetObjectData.AggregateGeom.SphereElems)
			{
				int32 Index = GenerateSphereAsSimpleCollision(StaticMesh, false);
				FKSphereElem& NewSphereElem = StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->AggGeom.SphereElems[Index];
				//Copy element
				NewSphereElem = SphereElem;
			}

			for (FKSphylElem& CapsuleElem : ImportAssetObjectData.AggregateGeom.SphylElems)
			{
				int32 Index = GenerateSphylAsSimpleCollision(StaticMesh, false);
				FKSphylElem& NewCapsuleElem = StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->AggGeom.SphylElems[Index];
				//Copy element
				NewCapsuleElem = CapsuleElem;
			}

			for (FKConvexElem& ConvexElem : ImportAssetObjectData.AggregateGeom.ConvexElems)
			{
				int32 Index = GenerateKDopAsSimpleCollision(StaticMesh, TArray<FVector>(KDopDir18, sizeof(KDopDir18) / sizeof(FVector)), false);
				FKConvexElem& NewConvexElem = StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->AggGeom.ConvexElems[Index];
				//Copy element
				NewConvexElem = ConvexElem;
			}
		}
	}

	if(ImportAssetObjectData.bImportCollision)
	{
		if(!ImportAssetObjectData.bImportedCustomCollision && ImportAssetObjectData.Collision != EInterchangeMeshCollision::None)
		{
			// Don't generate collisions if the mesh already has one of the requested type, otherwise it will continue to create collisions,
			// it can happen in the case of an import, and then importing the same file without deleting the asset in the content browser (different from a reimport)
			bool bHasBoxCollision = !StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->AggGeom.BoxElems.IsEmpty();
			bool bHasSphereCollision = !StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->AggGeom.SphereElems.IsEmpty();
			bool bHasCapsuleCollision = !StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->AggGeom.SphylElems.IsEmpty();
			bool bHasConvexCollision = !StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->AggGeom.ConvexElems.IsEmpty();

			constexpr bool bUpdateRendering = false;
			switch(ImportAssetObjectData.Collision)
			{
			case EInterchangeMeshCollision::Box:
				if(!bHasBoxCollision)
				{
					GenerateBoxAsSimpleCollision(StaticMesh, bUpdateRendering);
				}
				break;
			case EInterchangeMeshCollision::Sphere:
				if(!bHasSphereCollision)
				{
					GenerateSphereAsSimpleCollision(StaticMesh, bUpdateRendering);
				}
				break;
			case EInterchangeMeshCollision::Capsule:
				if(!bHasCapsuleCollision)
				{
					GenerateSphylAsSimpleCollision(StaticMesh, bUpdateRendering);
				}
				break;
			case EInterchangeMeshCollision::Convex10DOP_X:
				if(!bHasConvexCollision)
				{
					GenerateKDopAsSimpleCollision(StaticMesh, TArray<FVector>(KDopDir10X, sizeof(KDopDir10X) / sizeof(FVector)), bUpdateRendering);
				}
				break;
			case EInterchangeMeshCollision::Convex10DOP_Y:
				if(!bHasConvexCollision)
				{
					GenerateKDopAsSimpleCollision(StaticMesh, TArray<FVector>(KDopDir10Y, sizeof(KDopDir10Y) / sizeof(FVector)), bUpdateRendering);

				}
				break;
			case EInterchangeMeshCollision::Convex10DOP_Z:
				if(!bHasConvexCollision)
				{
					GenerateKDopAsSimpleCollision(StaticMesh, TArray<FVector>(KDopDir10Z, sizeof(KDopDir10Z) / sizeof(FVector)), bUpdateRendering);
				}
				break;
			case EInterchangeMeshCollision::Convex18DOP:
				if(!bHasConvexCollision)
				{
					GenerateKDopAsSimpleCollision(StaticMesh, TArray<FVector>(KDopDir18, sizeof(KDopDir18) / sizeof(FVector)), bUpdateRendering);
				}
				break;
			case EInterchangeMeshCollision::Convex26DOP:
				if(!bHasConvexCollision)
				{
					GenerateKDopAsSimpleCollision(StaticMesh, TArray<FVector>(KDopDir26, sizeof(KDopDir26) / sizeof(FVector)), bUpdateRendering);
				}
				break;
			default:
				break;
			}
		}
#if WITH_EDITORONLY_DATA
		else
		{
			StaticMesh->GetPartial<FStaticMeshEngineData>().SetCustomizedCollision(true);
		}
#endif // WITH_EDITORONLY_DATA
	}
	else
	{
		if (GInterchangeNeverNeedsCookedCollisionData)
		{
			// this will prevent the complex collision mesh from being generated
			StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->bNeverNeedsCookedCollisionData = true;
		}
	}

	// The collision is final now, so give the components back the physics state that BeginImportAsset_GameThread destroyed.
	// An async build of the mesh would recreate it as well, but not every build is async
	UE::Interchange::Private::InterchangeStaticMeshFactory::RecreatePhysicsState(ImportAssetObjectData.ComponentsWithoutPhysicsState);

	//Lod group need to use the static mesh API and cannot use the apply delegate
	if (!Arguments.ReimportObject)
	{
		FName LodGroup = NAME_None;
		if (StaticMeshFactoryNode->GetCustomLODGroup(LodGroup) && LodGroup != NAME_None)
		{
			constexpr bool bRebuildImmediately = false;
			constexpr bool bAllowModify = false;
			StaticMesh->GetPartial<FStaticMeshEditorData>().SetLODGroup(LodGroup, bRebuildImmediately, bAllowModify);
		}
	}
	FMeshBudgetProjectSettingsUtils::SetLodGroupForStaticMesh(StaticMesh);

	if (bReimport)
	{
		FStaticMeshEditorData::RemoveUnusedMaterialSlots(StaticMesh);
	}

#if WITH_EDITORONLY_DATA
	// Clear the mesh descriptions to free memory, we don't need them anymore since all the meshes have been committed at this point.
	StaticMesh->GetPartial<FStaticMeshEditorData>().ClearMeshDescriptions();
#endif // WITH_EDITORONLY_DATA
#endif // WITH_EDITOR

	ImportAssetResult.ImportedObject = StaticMesh;
	return ImportAssetResult;
}

void UInterchangeStaticMeshFactory::Cancel()
{
	// EndImportAsset_GameThread doesn't run when the import is canceled
	UE::Interchange::Private::InterchangeStaticMeshFactory::RecreatePhysicsState(ImportAssetObjectData.ComponentsWithoutPhysicsState);
}

void UInterchangeStaticMeshFactory::CommitMeshDescriptions(UStaticMesh& StaticMesh)
{
#if WITH_EDITOR
	if (ImportAssetObjectData.bIsAppGame)
	{
		return;
	}

	TArray<FMeshDescription> LodMeshDescriptions = MoveTemp(ImportAssetObjectData.LodMeshDescriptions);

	UStaticMesh::FCommitMeshDescriptionParams CommitMeshDescriptionParams;
	CommitMeshDescriptionParams.bMarkPackageDirty = false; // Marking packages dirty isn't thread-safe

	if (GInterchangeUseHashAsGuid)
	{
		CommitMeshDescriptionParams.bUseHashAsGuid = true;
	}

	for (int32 LodIndex = 0; LodIndex < LodMeshDescriptions.Num(); ++LodIndex)
	{
		FMeshDescription* StaticMeshDescription = StaticMesh.GetPartial<FStaticMeshEditorData>().CreateMeshDescription(LodIndex);
		check(StaticMeshDescription);
		*StaticMeshDescription = MoveTemp(LodMeshDescriptions[LodIndex]);

		StaticMesh.GetPartial<FStaticMeshEditorData>().CommitMeshDescription(LodIndex, CommitMeshDescriptionParams);
	}
#endif
}

void UInterchangeStaticMeshFactory::BuildFromMeshDescriptions(UStaticMesh& StaticMesh)
{
	if (!ImportAssetObjectData.bIsAppGame)
	{
		return;
	}

	TArray<FMeshDescription> LodMeshDescriptions = MoveTemp(ImportAssetObjectData.LodMeshDescriptions);
	TArray<const FMeshDescription*> MeshDescriptionPointers;
	MeshDescriptionPointers.Reserve(LodMeshDescriptions.Num());

	for (const FMeshDescription& MeshDescription : LodMeshDescriptions)
	{
		MeshDescriptionPointers.Add(&MeshDescription);
	}

	UStaticMesh::FBuildMeshDescriptionsParams BuildMeshDescriptionsParams;
	BuildMeshDescriptionsParams.bUseHashAsGuid = true;
	BuildMeshDescriptionsParams.bMarkPackageDirty = false;
	BuildMeshDescriptionsParams.bBuildSimpleCollision = false;
	// Do not commit since we only need the render data and commit is slow
	BuildMeshDescriptionsParams.bCommitMeshDescription = false;
	BuildMeshDescriptionsParams.bFastBuild = true;
	// For the time being at runtime collision is set to complex one
	// TODO: Revisit pipeline options for collision. bImportCollision is not enough.
	BuildMeshDescriptionsParams.bAllowCpuAccess = ImportAssetObjectData.Collision != EInterchangeMeshCollision::None;
	StaticMesh.bAllowCPUAccess = BuildMeshDescriptionsParams.bAllowCpuAccess;

	StaticMesh.BuildFromMeshDescriptions(MeshDescriptionPointers, BuildMeshDescriptionsParams);
	
	// TODO: Expand support for different collision types
	if (ensure(StaticMesh.GetRenderData()))
	{
		if (ImportAssetObjectData.Collision != EInterchangeMeshCollision::None && !ImportAssetObjectData.bImportedCustomCollision)
		{
			if (StaticMesh.GetPartial<FStaticMeshEngineData>().GetBodySetup() == nullptr)
			{
				StaticMesh.GetPartial<FStaticMeshEngineData>().CreateBodySetup();
			}

			StaticMesh.GetPartial<FStaticMeshEngineData>().GetBodySetup()->CollisionTraceFlag = ECollisionTraceFlag::CTF_UseComplexAsSimple;
		}
	}	
}

#if WITH_EDITORONLY_DATA
void UInterchangeStaticMeshFactory::SetupSourceModelsSettings(UStaticMesh& StaticMesh, const TArray<FMeshDescription>& LodMeshDescriptions, bool bAutoComputeLODScreenSizes, const TArray<float>& LodScreenSizes, int32 PreviousLodCount, int32 FinalLodCount, bool bIsAReimport)
{
	// Default LOD Screen Size
	constexpr int32 LODIndex = 0;
	float PreviousLODScreenSize = UStaticMesh::ComputeLODScreenSize(LODIndex);

	// No change during reimport
	if (!bIsAReimport)
	{
		// If no values are provided, then force AutoCompute
		if (LodScreenSizes.IsEmpty())
		{
			bAutoComputeLODScreenSizes = true;
		}
		StaticMesh.SetAutoComputeLODScreenSize(bAutoComputeLODScreenSizes);
	}
	
	for (int32 LodIndex = 0; LodIndex < FinalLodCount; ++LodIndex)
	{
		FStaticMeshSourceModel& SrcModel = StaticMesh.GetPartial<FStaticMeshEditorData>().GetSourceModel(LodIndex);

		if (!bIsAReimport && !bAutoComputeLODScreenSizes)
		{
			if (LodScreenSizes.IsValidIndex(LodIndex))
			{
				SrcModel.ScreenSize = LodScreenSizes[LodIndex]; 
			}
			else
			{
				SrcModel.ScreenSize = UStaticMesh::ComputeLODScreenSize(LodIndex, PreviousLODScreenSize);
			}
			PreviousLODScreenSize = SrcModel.ScreenSize.Default;
		}

		// Make sure that mesh descriptions for added LODs are kept as is when the mesh is built
		if (LodIndex >= PreviousLodCount)
		{
			SrcModel.ResetReductionSetting();
		}

		if (!bIsAReimport && LodMeshDescriptions.IsValidIndex(LodIndex))
		{
			FStaticMeshConstAttributes StaticMeshAttributes(LodMeshDescriptions[LodIndex]);
			const int32 NumUVChannels = StaticMeshAttributes.GetVertexInstanceUVs().IsValid() ? StaticMeshAttributes.GetVertexInstanceUVs().GetNumChannels() : 1;
			const int32 FirstOpenUVChannel = NumUVChannels >= MAX_MESH_TEXTURE_COORDS_MD ? 1 : NumUVChannels;

			SrcModel.BuildSettings.DstLightmapIndex = FirstOpenUVChannel;

			if (LodIndex == 0)
			{
				StaticMesh.GetPartial<FStaticMeshEngineData>().SetLightMapCoordinateIndex(FirstOpenUVChannel);
			}
		}
	}
}
#endif // WITH_EDITORONLY_DATA

/* This function is call in the completion task on the main thread, use it to call main thread post creation step for your assets */
void UInterchangeStaticMeshFactory::SetupObject_GameThread(const FSetupObjectParams& Arguments)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UInterchangeStaticMeshFactory::SetupObject_GameThread);

	check(IsInGameThread());
	Super::SetupObject_GameThread(Arguments);

	//We re-set the Materials so that the Cache is properly populated, this is needed for Verse mostly (as the verse reflection happens on the cache.)
	if (UStaticMesh* StaticMeshToRefresh = Cast<UStaticMesh>(Arguments.ImportedObject))
	{
		const TArray<FStaticMaterial> ImportedMaterialSlots = StaticMeshToRefresh->GetStaticMaterials();
		StaticMeshToRefresh->SetStaticMaterials(ImportedMaterialSlots);
	}

	// TODO: make sure this works at runtime
#if WITH_EDITORONLY_DATA
	if (ensure(Arguments.ImportedObject && Arguments.SourceData))
	{
		// We must call the Update of the asset source file in the main thread because UAssetImportData::Update execute some delegate we do not control
		UStaticMesh* StaticMesh = CastChecked<UStaticMesh>(Arguments.ImportedObject);

		UAssetImportData* ImportDataPtr = StaticMesh->GetPartial<FStaticMeshEngineData>().GetAssetImportData();
		UE::Interchange::FFactoryCommon::FUpdateImportAssetDataParameters UpdateImportAssetDataParameters(StaticMesh, ImportDataPtr, Arguments.SourceData, Arguments.NodeUniqueID, Arguments.NodeContainer, Arguments.OriginalPipelines, Arguments.Translator);
		ImportDataPtr = UE::Interchange::FFactoryCommon::UpdateImportAssetData(UpdateImportAssetDataParameters);
		StaticMesh->GetPartial<FStaticMeshEngineData>().SetAssetImportData(ImportDataPtr);

#if WITH_EDITOR
		// Create nanite assembly from all LOD0 payloads 
		if (const UInterchangeStaticMeshFactoryNode* StaticMeshFactoryNode = Cast<const UInterchangeStaticMeshFactoryNode>(Arguments.NodeContainer->GetFactoryNode(Arguments.NodeUniqueID)))
		{
			auto ForEachLOD0MeshPayload = [this](TFunctionRef<void(const UE::Interchange::FMeshPayloadData* MeshPayloadData)> IterationLambda)
				{
					constexpr int32 LOD0 = 0;
					if (const FLodPayloads* LodPayloads = PayloadsPerLodIndex.Find(LOD0))
					{
						for (const TPair<FInterchangeMeshPayLoadKey, UE::Interchange::FMeshPayload>& KeyAndPayload : LodPayloads->MeshPayloadPerKey)
						{
							const TOptional<UE::Interchange::FMeshPayloadData>& MeshPayload = KeyAndPayload.Value.PayloadData;
							if (const UE::Interchange::FMeshPayloadData* MeshPayloadData = MeshPayload.GetPtrOrNull())
							{
								IterationLambda(MeshPayloadData);
							}
						}
					}
				};

			// Two passes here to avoid Nanite assembly builder construction for the common case of zero nanite assemblies.

			int32 NumActiveNaniteAssemblyPayloads = 0;
			ForEachLOD0MeshPayload([&NumActiveNaniteAssemblyPayloads](const UE::Interchange::FMeshPayloadData* const MeshPayloadData)
				{
					if (MeshPayloadData->NaniteAssemblyDescription.IsSet())
					{
						NumActiveNaniteAssemblyPayloads++;
					}
				});

			if (NumActiveNaniteAssemblyPayloads > 0)
			{
				using namespace UE::Interchange::Private::MeshHelper;

				FInterchangeNaniteAssemblyBuilder Builder = FInterchangeNaniteAssemblyBuilder::Create(StaticMesh, StaticMeshFactoryNode, Arguments.NodeContainer);

				ForEachLOD0MeshPayload([&Builder](const UE::Interchange::FMeshPayloadData* const MeshPayloadData)
					{
						Builder.AddDescription(MeshPayloadData->NaniteAssemblyDescription);
					});
			}
		}
#endif //WITH_EDITOR

		// Payloads have been processed, so remove
		PayloadsPerLodIndex.Empty();
	}
#endif // WITH_EDITORONLY_DATA
}

void UInterchangeStaticMeshFactory::BuildObject_GameThread(const FSetupObjectParams& Arguments, bool& OutPostEditchangeCalled)
{
	check(IsInGameThread());
	OutPostEditchangeCalled = false;
#if WITH_EDITOR
	if (Arguments.ImportedObject)
	{
		if (UStaticMesh* StaticMesh = CastChecked<UStaticMesh>(Arguments.ImportedObject))
		{
			//Start an async build of the staticmesh
			UStaticMesh::FBuildParameters BuildParameters;
			BuildParameters.bInSilent = true;
			BuildParameters.bInRebuildUVChannelData = true;
			BuildParameters.bInEnforceLightmapRestrictions = true;
			StaticMesh->Build(BuildParameters);
		}
	}
#endif
}

bool UInterchangeStaticMeshFactory::GetSourceFilenames(const UObject* Object, TArray<FString>& OutSourceFilenames) const
{
#if WITH_EDITORONLY_DATA
	if (const UStaticMesh* StaticMesh = Cast<UStaticMesh>(Object))
	{
		return UE::Interchange::FFactoryCommon::GetSourceFilenames(StaticMesh->GetPartial<FStaticMeshEngineData>().GetAssetImportData(), OutSourceFilenames);
	}
#endif

	return false;
}

bool UInterchangeStaticMeshFactory::SetSourceFilename(const UObject* Object, const FString& SourceFilename, int32 SourceIndex) const
{
#if WITH_EDITORONLY_DATA
	if (const UStaticMesh* StaticMesh = Cast<UStaticMesh>(Object))
	{
		return UE::Interchange::FFactoryCommon::SetSourceFilename(StaticMesh->GetPartial<FStaticMeshEngineData>().GetAssetImportData(), SourceFilename, SourceIndex);
	}
#endif

	return false;
}

void UInterchangeStaticMeshFactory::BackupSourceData(const UObject* Object) const
{
#if WITH_EDITORONLY_DATA
	if (const UStaticMesh* StaticMesh = Cast<UStaticMesh>(Object))
	{
		UE::Interchange::FFactoryCommon::BackupSourceData(StaticMesh->GetPartial<FStaticMeshEngineData>().GetAssetImportData());
	}
#endif
}

void UInterchangeStaticMeshFactory::ReinstateSourceData(const UObject* Object) const
{
#if WITH_EDITORONLY_DATA
	if (const UStaticMesh* StaticMesh = Cast<UStaticMesh>(Object))
	{
		UE::Interchange::FFactoryCommon::ReinstateSourceData(StaticMesh->GetPartial<FStaticMeshEngineData>().GetAssetImportData());
	}
#endif
}

void UInterchangeStaticMeshFactory::ClearBackupSourceData(const UObject* Object) const
{
#if WITH_EDITORONLY_DATA
	if (const UStaticMesh* StaticMesh = Cast<UStaticMesh>(Object))
	{
		UE::Interchange::FFactoryCommon::ClearBackupSourceData(StaticMesh->GetPartial<FStaticMeshEngineData>().GetAssetImportData());
	}
#endif
}
