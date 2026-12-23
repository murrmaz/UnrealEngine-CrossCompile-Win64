// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "InterchangeUSDPipeline.h"

#include "InterchangeImportModule.h"
#include "InterchangeGeometryCacheFactoryNode.h"
#include "InterchangeHeterogeneousVolumeActorFactoryNode.h"
#include "InterchangeMaterialDefinitions.h"
#include "InterchangeMaterialFactoryNode.h"
#include "InterchangeMaterialInstanceNode.h"
#include "InterchangeMeshActorFactoryNode.h"
#include "InterchangeMeshLODContainerNode.h"
#include "InterchangeMeshFactoryNode.h"
#include "InterchangeMeshNode.h"
#include "InterchangeStaticMeshFactoryNode.h"
#include "Nodes/InterchangeUserDefinedAttribute.h"
#include "InterchangeSceneNode.h"
#include "InterchangeShaderGraphNode.h"
#include "InterchangeSparseVolumeTextureFactoryNode.h"
#include "InterchangeVolumeNode.h"
#include "Nodes/InterchangeBaseNodeContainer.h"

#include "DynamicMesh/DynamicMesh3.h"
#include "DynamicMeshToMeshDescription.h"
#include "Engine/StaticMesh.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstanceConstant.h"
#include "MeshDescriptionToDynamicMesh.h"
#include "Misc/PackageName.h"
#include "Parameterization/PatchBasedMeshUVGenerator.h"
#include "Sampling/MeshMapBaker.h"
#include "Sampling/MeshPropertyMapEvaluator.h"
#include "SparseVolumeTexture/SparseVolumeTexture.h"
#include "StaticMeshAttributes.h"

#include "SchemaHandlers/SchemaHandlerUtils.h"
#include "StaticMeshEngineData.h"
#include "UnrealUSDWrapper.h"
#include "Usd/InterchangeUsdDefinitions.h"
#include "USDConversionUtils.h"
#include "USDErrorUtils.h"
#include "UsdWrappers/SdfPath.h"
#include "USDMaterialUtils.h"

#if WITH_EDITOR
#include "AssetUtils/Texture2DBuilder.h"
#include "Engine/StaticMeshSourceData.h"
#include "Materials/MaterialExpressionSparseVolumeTextureSample.h"
#include "Materials/MaterialExpressionTextureBase.h"
#include "Materials/MaterialExpressionTextureSample.h"
#include "StaticMeshEditorData.h"
#endif	  // WITH_EDITOR

#include UE_INLINE_GENERATED_CPP_BY_NAME(InterchangeUSDPipeline)

#define LOCTEXT_NAMESPACE "USDPipeline"

DEFINE_LOG_CATEGORY_STATIC(LogInterchangeUSDPipeline, Log, All);

namespace UE::InterchangeUsdPipeline::Private
{
#if USE_USD_SDK
	const FString& GetPseudoRootTranslatedNodeUid()
	{
		const static FString Result = UE::Interchange::USD::MakeNodeUid(UE::FSdfPath::AbsoluteRootPath().GetString());
		return Result;
	}

	const FString& GetPseudoRootFactoryNodeUid()
	{
		const static FString Result = UInterchangeFactoryBaseNode::BuildFactoryNodeUid(GetPseudoRootTranslatedNodeUid());
		return Result;
	}

	// Moves our primvar-compatible custom attributes from our flagged material instance translated nodes to the
	// corresponding factory nodes.
	//
	// Must run before ProcessMeshNodes(), as it will use these attributes
	void MoveCustomAttributesToMaterialFactoryNodes(UInterchangeBaseNodeContainer& NodeContainer)
	{
		NodeContainer.IterateNodesOfType<UInterchangeMaterialInstanceFactoryNode>(
			[&NodeContainer](const FString& NodeUid, UInterchangeMaterialInstanceFactoryNode* FactoryNode)
			{
				TArray<FString> TargetNodeUids;
				FactoryNode->GetTargetNodeUids(TargetNodeUids);

				for (const FString& TargetNodeUid : TargetNodeUids)
				{
					const UInterchangeMaterialInstanceNode* TranslatedNode = Cast<UInterchangeMaterialInstanceNode>(
						NodeContainer.GetNode(TargetNodeUid)
					);

					if (!TranslatedNode)
					{
						continue;
					}

					// We explicitly flag the material nodes to parse with this attribute
					bool bParse;
					if (!TranslatedNode->GetBooleanAttribute(*UE::Interchange::USD::ParseMaterialIdentifier, bParse) || !bParse)
					{
						continue;
					}

					TArray<UE::Interchange::FAttributeKey> AllAttributeKeys;
					TranslatedNode->GetAttributeKeys(AllAttributeKeys);

					for (const UE::Interchange::FAttributeKey& AttributeKey : AllAttributeKeys)
					{
						const FString AttributeKeyString = AttributeKey.ToString();

						// It's another attribute related to primvar-compatible materials, just move it over to the factory node as-is
						if (AttributeKeyString.StartsWith(UE::Interchange::USD::ParameterToPrimvarAttributePrefix))
						{
							FString AttributeValue;
							if (TranslatedNode->GetStringAttribute(AttributeKey.Key, AttributeValue))
							{
								FactoryNode->AddStringAttribute(AttributeKeyString, AttributeValue);
							}
						}
						else if (AttributeKeyString.StartsWith(UE::Interchange::USD::PrimvarUVIndexAttributePrefix))
						{
							int32 AttributeValue;
							if (TranslatedNode->GetInt32Attribute(AttributeKey.Key, AttributeValue))
							{
								FactoryNode->AddInt32Attribute(AttributeKeyString, AttributeValue);
							}
						}
					}
				}
			}
		);
	}

	// Move custom attribute info from first volume nodes into corresponding factory nodes.
	// This info originally came from the USD codeless SparseVolumeTextureAPI schema.
	void MoveCustomAttributesToVolumeFactoryNode(const UInterchangeVolumeNode* VolumeNode, UInterchangeSparseVolumeTextureFactoryNode* FactoryNode)
	{
		using namespace UE::Interchange;
		using namespace UE::Interchange::USD;

		using StringSetterFunc = decltype(&UInterchangeSparseVolumeTextureFactoryNode::SetCustomAttributesAChannelX);
		using EnumSetterFunc = decltype(&UInterchangeSparseVolumeTextureFactoryNode::SetCustomAttributesAFormat);

		const static TMap<FAttributeKey, StringSetterFunc> StringSetters{
			{FAttributeKey{SparseVolumeTexture::AttributesAChannelR}, &UInterchangeSparseVolumeTextureFactoryNode::SetCustomAttributesAChannelX},
			{FAttributeKey{SparseVolumeTexture::AttributesAChannelG}, &UInterchangeSparseVolumeTextureFactoryNode::SetCustomAttributesAChannelY},
			{FAttributeKey{SparseVolumeTexture::AttributesAChannelB}, &UInterchangeSparseVolumeTextureFactoryNode::SetCustomAttributesAChannelZ},
			{FAttributeKey{SparseVolumeTexture::AttributesAChannelA}, &UInterchangeSparseVolumeTextureFactoryNode::SetCustomAttributesAChannelW},
			{FAttributeKey{SparseVolumeTexture::AttributesBChannelR}, &UInterchangeSparseVolumeTextureFactoryNode::SetCustomAttributesBChannelX},
			{FAttributeKey{SparseVolumeTexture::AttributesBChannelG}, &UInterchangeSparseVolumeTextureFactoryNode::SetCustomAttributesBChannelY},
			{FAttributeKey{SparseVolumeTexture::AttributesBChannelB}, &UInterchangeSparseVolumeTextureFactoryNode::SetCustomAttributesBChannelZ},
			{FAttributeKey{SparseVolumeTexture::AttributesBChannelA}, &UInterchangeSparseVolumeTextureFactoryNode::SetCustomAttributesBChannelW},
		};

		const static TMap<FAttributeKey, EnumSetterFunc> EnumSetters{
			{FAttributeKey{SparseVolumeTexture::AttributesAFormat}, &UInterchangeSparseVolumeTextureFactoryNode::SetCustomAttributesAFormat},
			{FAttributeKey{SparseVolumeTexture::AttributesBFormat}, &UInterchangeSparseVolumeTextureFactoryNode::SetCustomAttributesBFormat},
		};

		TArray<FAttributeKey> AttributeKeys;
		VolumeNode->GetAttributeKeys(AttributeKeys);

		for (const FAttributeKey& AttributeKey : AttributeKeys)
		{
			if (StringSetterFunc FoundStringSetter = StringSetters.FindRef(AttributeKey))
			{
				FString Value;
				if (VolumeNode->GetStringAttribute(AttributeKey.ToString(), Value))
				{
					(FactoryNode->*FoundStringSetter)(Value);
				}
			}
			else if (EnumSetterFunc FoundEnumSetter = EnumSetters.FindRef(AttributeKey))
			{
				int32 Value = 0;
				if (VolumeNode->GetInt32Attribute(AttributeKey.ToString(), Value))
				{
					(FactoryNode->*FoundEnumSetter)(static_cast<EInterchangeSparseVolumeTextureFormat>(Value));
				}
			}
		}

		int32 NumberPrimvar = 0;
		VolumeNode->GetInt32Attribute(Primvar::Number, NumberPrimvar);
		FactoryNode->AddInt32Attribute(Primvar::Number, NumberPrimvar);
		for (int32 Index = 0; Index < NumberPrimvar; ++Index)
		{
			FString PrimvarName;
			FString Attribute = Primvar::ShaderNodeSparseVolumeTextureSample + FString::FromInt(Index);
			VolumeNode->GetStringAttribute(Attribute, PrimvarName);
			FactoryNode->AddStringAttribute(Attribute, PrimvarName);
		}
	}

	void ProcessHeterogeneousVolumeSceneNode(const UInterchangeSceneNode* SceneNode, UInterchangeBaseNodeContainer& NodeContainer)
	{
		// Find the corresponding actor factory node
		UInterchangeHeterogeneousVolumeActorFactoryNode* ActorFactoryNode = nullptr;
		{
			TArray<FString> TargetNodeUids;
			SceneNode->GetTargetNodeUids(TargetNodeUids);

			for (const FString& TargetNodeUid : TargetNodeUids)
			{
				UInterchangeFactoryBaseNode* FactoryBaseNode = NodeContainer.GetFactoryNode(TargetNodeUid);
				ActorFactoryNode = Cast<UInterchangeHeterogeneousVolumeActorFactoryNode>(FactoryBaseNode);
				if (ActorFactoryNode)
				{
					break;
				}
			}
		}

		// Find the material it is using
		UInterchangeMaterialInstanceFactoryNode* MaterialFactoryNode = nullptr;
		{
			TMap<FString, FString> OutMaterialDependencies;
			SceneNode->GetSlotMaterialDependencies(OutMaterialDependencies);

			if (FString* MaterialInstanceUid = OutMaterialDependencies.Find(UE::Interchange::Volume::VolumetricMaterial))
			{
				const FString MaterialFactoryNodeUid = UInterchangeFactoryBaseNode::BuildFactoryNodeUid(*MaterialInstanceUid);
				MaterialFactoryNode = Cast<UInterchangeMaterialInstanceFactoryNode>(NodeContainer.GetFactoryNode(MaterialFactoryNodeUid));
			}
		}
		if (!MaterialFactoryNode)
		{
			return;
		}

		// Make sure we spawn our actor after the material has finished generating, as we need to assign the
		// material to the actor
		if (ActorFactoryNode && MaterialFactoryNode)
		{
			ActorFactoryNode->AddFactoryDependencyUid(MaterialFactoryNode->GetUniqueID());
		}

		// Fixup the SVT assignment on the material, if needed
		//
		// Reference: CollectMaterialParameterTextureAssignment from USDVolVolumeTranslator.cpp
		// We don't refactor/reuse the function as the logic/data is slightly different
		//
		// The USDTranslator has already translated into string attributes the best SVT to material parameter assignment
		// we could come up with so far, which includes the fallback of interpreting the field names as material parameter names.
		// In here, we check if it used that fallback, and if so we check if it will work or not, and if not we use another fallback.
		// The intent here is to make sure that we get *something* assigned to the SVT material, like the legacy schema translator does
		{
			TMap<FString, FString> CleanAttributeNamesToVolumes;
			bool bIsFallbackCase = false;

			TArray<UE::Interchange::FAttributeKey> AllAttributeKeys;
			MaterialFactoryNode->GetAttributeKeys(AllAttributeKeys);
			for (const UE::Interchange::FAttributeKey& AttributeKey : AllAttributeKeys)
			{
				const UE::Interchange::EAttributeTypes AttributeType = MaterialFactoryNode->GetAttributeType(AttributeKey);
				if (AttributeType != UE::Interchange::EAttributeTypes::String)
				{
					continue;
				}

				const FString AttributeKeyString = AttributeKey.ToString();
				if (!AttributeKeyString.Contains(UE::Interchange::USD::VolumeFieldNameMaterialParameterPrefix))
				{
					continue;
				}

				bIsFallbackCase = true;

				FString AttributeValue;
				if (!MaterialFactoryNode->GetStringAttribute(AttributeKeyString, AttributeValue))
				{
					continue;
				}

				// e.g. go from "Inputs:USD_FieldName_density:Value" to "USD_FieldName_density"
				FString CleanAttributeName = UInterchangeShaderPortsAPI::MakeInputName(AttributeKeyString);

				// e.g. go "USD_FieldName_density" to "density"
				CleanAttributeName.RemoveFromStart(UE::Interchange::USD::VolumeFieldNameMaterialParameterPrefix);

				CleanAttributeNamesToVolumes.Add(CleanAttributeName, AttributeValue);

				// We definitely don't want the fallback attrs to continue past this pipeline, as they have no meaning for Interchange itself
				ensure(MaterialFactoryNode->RemoveAttribute(AttributeKeyString));
			}
			if (!bIsFallbackCase)
			{
				// If the translator didn't emit any of these VolumeFieldNameMaterialParameterPrefix attributes then we're not
				// in a fallback material assignment case and can just stop now
				return;
			}

			// Get the actual SVT parameter names from the material we're using on this actor
			TArray<FString> SparseVolumeTextureParameterNames;
			{
				FString ParentMaterialContentPath;
				if (!MaterialFactoryNode->GetCustomParent(ParentMaterialContentPath))
				{
					return;
				}

				FSoftObjectPath ReferencedObject{ParentMaterialContentPath};

				// This is why this entire pipeline needs to be on the game thread
				UMaterial* ParentMaterial = nullptr;
				if (UMaterialInterface* MaterialInterface = Cast<UMaterialInterface>(ReferencedObject.TryLoad()))
				{
					ParentMaterial = MaterialInterface->GetMaterial();
				}
				if (!ParentMaterial)
				{
					return;
				}

				SparseVolumeTextureParameterNames = UsdUtils::GetSparseVolumeTextureParameterNames(ParentMaterial);
			}

			// Compensate for how parameter names are usually upper case in UE and field names are lower case in USD
			TMap<FString, FString> LowercaseParamNamesToOriginal;
			LowercaseParamNamesToOriginal.Reserve(SparseVolumeTextureParameterNames.Num());
			for (const FString& ParamName : SparseVolumeTextureParameterNames)
			{
				LowercaseParamNamesToOriginal.Add(ParamName.ToLower(), ParamName);
			}

			// Check if our volume prim field names actually match material parameters (if we disregard casing)
			bool bFoundFieldNameMatch = false;
			for (const TPair<FString, FString>& AttrPair : CleanAttributeNamesToVolumes)
			{
				const FString& CleanAttributeName = AttrPair.Key;
				const FString& VolumeUid = AttrPair.Value;

				if (FString* FoundParamName = LowercaseParamNamesToOriginal.Find(CleanAttributeName.ToLower()))
				{
					bFoundFieldNameMatch = true;

					const FString ParameterKey = UInterchangeShaderPortsAPI::MakeInputValueKey(*FoundParamName);
					MaterialFactoryNode->AddStringAttribute(ParameterKey, VolumeUid);
				}
			}
			if (bFoundFieldNameMatch)
			{
				// If we found any kind of match with the field names let's just take that
				return;
			}

			// As a final fallback case just assign SVTs to the material parameters in alphabetical order like the legacy
			// schema translator does

			TArray<FString> VolumeUids;
			{
				TSet<FString> UniqueVolumeIds;
				UniqueVolumeIds.Reserve(CleanAttributeNamesToVolumes.Num());
				for (const TPair<FString, FString>& ParamPair : CleanAttributeNamesToVolumes)
				{
					UniqueVolumeIds.Add(ParamPair.Value);
				}
				VolumeUids = UniqueVolumeIds.Array();
			}

			SparseVolumeTextureParameterNames.Sort();
			VolumeUids.Sort();

			for (int32 Index = 0; Index < VolumeUids.Num() && Index < SparseVolumeTextureParameterNames.Num(); ++Index)
			{
				const FString& VolumeUid = VolumeUids[Index];
				const FString& ParameterName = SparseVolumeTextureParameterNames[Index];
				const FString ParameterKey = UInterchangeShaderPortsAPI::MakeInputValueKey(ParameterName);

				MaterialFactoryNode->AddStringAttribute(ParameterKey, VolumeUid);
			}
		}
	}

	void ProcessVolumeNodes(UInterchangeBaseNodeContainer& NodeContainer)
	{
		using namespace UE::Interchange;
		using namespace UE::Interchange::USD;

		TSet<const UInterchangeSceneNode*> VolumeSceneNodes;
		TMap<const UInterchangeVolumeNode*, UInterchangeSparseVolumeTextureFactoryNode*> FirstVolumeToFactoryNode;

		NodeContainer.IterateNodes(
			[&NodeContainer, &FirstVolumeToFactoryNode, &VolumeSceneNodes](const FString& FactoryNodeUid, UInterchangeBaseNode* BaseNode)
			{
				if (UInterchangeSparseVolumeTextureFactoryNode* VolumeFactoryNode = Cast<UInterchangeSparseVolumeTextureFactoryNode>(BaseNode))
				{
					FString FirstVolumeUid = UInterchangeFactoryBaseNode::BuildTranslatedNodeUid(FactoryNodeUid);

					const UInterchangeVolumeNode* FirstVolume = Cast<const UInterchangeVolumeNode>(NodeContainer.GetNode(FirstVolumeUid));
					ensure(FirstVolume);

					FirstVolumeToFactoryNode.Add(FirstVolume, VolumeFactoryNode);
				}
				else if (UInterchangeSceneNode* SceneNode = Cast<UInterchangeSceneNode>(BaseNode))
				{
					TArray<FString> TargetAssetUids;
					SceneNode->GetTargetNodeUids(TargetAssetUids);

					for (const FString& TargetUid : TargetAssetUids)
					{
						if (const UInterchangeVolumeNode* Volume = Cast<const UInterchangeVolumeNode>(NodeContainer.GetNode(TargetUid)))
						{
							VolumeSceneNodes.Add(SceneNode);
							break;
						}
					}
				}
			}
		);

		for (TPair<const UInterchangeVolumeNode*, UInterchangeSparseVolumeTextureFactoryNode*> Pair : FirstVolumeToFactoryNode)
		{
			const UInterchangeVolumeNode* VolumeNode = Pair.Key;
			UInterchangeSparseVolumeTextureFactoryNode* FactoryNode = Pair.Value;
			MoveCustomAttributesToVolumeFactoryNode(VolumeNode, FactoryNode);
		}

		for (const UInterchangeSceneNode* SceneNode : VolumeSceneNodes)
		{
			ProcessHeterogeneousVolumeSceneNode(SceneNode, NodeContainer);
		}
	}

	void RemovePseudoRootFactoryNode(UInterchangeBaseNodeContainer& NodeContainer)
	{
		const FString& FactoryNodeUid = GetPseudoRootFactoryNodeUid();
		UInterchangeFactoryBaseNode* PseudoRootFactoryNode = NodeContainer.GetFactoryNode(FactoryNodeUid);
		if (PseudoRootFactoryNode)
		{
			// Move all root node children to top level
			for (const FString& ChildNodeUid : NodeContainer.GetNodeChildrenUids(FactoryNodeUid))
			{
				if (UInterchangeFactoryBaseNode* ChildNode = NodeContainer.GetFactoryNode(ChildNodeUid))
				{
					NodeContainer.ClearNodeParentUid(ChildNodeUid);
				}
			}

			// Disable the pseudoroot itself (we shouldn't have any asset node for it though)
			NodeContainer.RemoveFactoryNode(FactoryNodeUid);
		}
	}

	/**
	 * Collects all UInterchangeMeshNode instances that contribute to a given factory node.
	 * For non-collapsed meshes this is typically a single mesh node. For collapsed meshes (via MeshBundleNode),
	 * this returns all constituent mesh nodes in the bundle.
	 */
	void CollectContributingMeshNodes(
		const UInterchangeFactoryBaseNode* FactoryNode,
		const UInterchangeBaseNodeContainer* NodeContainer,
		TArray<const UInterchangeMeshNode*>& OutMeshNodes
	)
	{
		TArray<FString> TargetNodeUids;
		FactoryNode->GetTargetNodeUids(TargetNodeUids);

		for (const FString& TargetUid : TargetNodeUids)
		{
			const UInterchangeBaseNode* TargetNode = NodeContainer->GetNode(TargetUid);
			if (!TargetNode)
			{
				continue;
			}

			if (const UInterchangeMeshNode* MeshNode = Cast<const UInterchangeMeshNode>(TargetNode))
			{
				OutMeshNodes.Add(MeshNode);
			}
			else if (const UInterchangeMeshLODContainerNode* MeshLODContainerNode = Cast<const UInterchangeMeshLODContainerNode>(TargetNode))
			{
				TSet<FString> BundleMeshNodeUids;
				MeshLODContainerNode->GetAllReferencedMeshUids(BundleMeshNodeUids);
				for (const FString& MeshNodeUid : BundleMeshNodeUids)
				{
					if (const UInterchangeMeshNode* InnerMeshNode = Cast<const UInterchangeMeshNode>(NodeContainer->GetNode(MeshNodeUid)))
					{
						OutMeshNodes.Add(InnerMeshNode);
					}
				}
			}
		}
	}

	/**
	 * Helper: tries to read a user-defined attribute of type T from a mesh node.
	 * Returns true if the attribute was authored and its value is placed in OutValue.
	 */
	template<typename T>
	bool TryGetBuildSettingUserAttribute(const UInterchangeMeshNode* MeshNode, const FString& AttributeName, T& OutValue)
	{
		TOptional<FString> PayloadKey;
		return UInterchangeUserDefinedAttributesAPI::GetUserDefinedAttribute(MeshNode, AttributeName, OutValue, PayloadKey);
	}

	/**
	 * Finds the first mesh node in the array that has any user-defined attribute with the given schema prefix
	 * (e.g. "unreal:meshBuild:" or "unreal:nanite:"). Uses a single probe attribute to check.
	 * If multiple mesh nodes have the schema, emits a divergence warning and returns the first one found.
	 */
	const UInterchangeMeshNode* FindMeshNodeWithSchema(
		const TArray<const UInterchangeMeshNode*>& MeshNodes,
		const FString& ProbeAttributeName,
		const TCHAR* SchemaDisplayName
	)
	{
		const UInterchangeMeshNode* FoundNode = nullptr;

		for (const UInterchangeMeshNode* MeshNode : MeshNodes)
		{
			// Check if this mesh node has any attribute from this schema by probing one known attribute.
			// We use GetUserDefinedAttribute_FString to check for existence of any type without needing the exact type.
			TArray<FInterchangeUserDefinedAttributeInfo> AttributeInfos;
			UInterchangeUserDefinedAttributesAPI::GetUserDefinedAttributeInfos(MeshNode, AttributeInfos);

			bool bHasSchemaAttribute = false;
			for (const FInterchangeUserDefinedAttributeInfo& Info : AttributeInfos)
			{
				if (Info.Name.StartsWith(ProbeAttributeName))
				{
					bHasSchemaAttribute = true;
					break;
				}
			}

			if (bHasSchemaAttribute)
			{
				if (!FoundNode)
				{
					FoundNode = MeshNode;
				}
				else
				{
					UE_LOGF(
						LogInterchangeUSDPipeline,
						Warning,
						"Multiple mesh prims have %ls applied when collapsing into a single static mesh. Using settings from the first prim encountered.",
						SchemaDisplayName
					);
					return FoundNode;
				}
			}
		}

		return FoundNode;
	}

	/**
	 * Transfers StaticMeshBuildSettingsAPI and NaniteBuildSettingsAPI user attributes from mesh nodes
	 * to the corresponding factory node custom attributes.
	 *
	 * For each schema, finds the first contributing mesh node that has it applied and uses all
	 * values from that node. If multiple mesh nodes have the same schema, a warning is emitted
	 * and the first node's values are used.
	 */
	void TransferBuildSettingsToFactoryNodes(UInterchangeBaseNodeContainer& NodeContainer)
	{
		NodeContainer.IterateNodesOfType<UInterchangeStaticMeshFactoryNode>(
			[&NodeContainer](const FString& NodeUid, UInterchangeStaticMeshFactoryNode* FactoryNode)
			{
				TArray<const UInterchangeMeshNode*> MeshNodes;
				CollectContributingMeshNodes(FactoryNode, &NodeContainer, MeshNodes);

				if (MeshNodes.IsEmpty())
				{
					return;
				}

				// StaticMeshBuildSettingsAPI: find the first mesh node with this schema
				if (const UInterchangeMeshNode* BuildSettingsNode = FindMeshNodeWithSchema(MeshNodes, TEXT("unreal:meshBuild:"), *UnrealIdentifiers::StaticMeshBuildSettingsAPI))
				{
					bool BoolValue;
					if (TryGetBuildSettingUserAttribute(BuildSettingsNode, TEXT("unreal:meshBuild:useMikkTSpace"), BoolValue))
					{
						FactoryNode->SetCustomUseMikkTSpace(BoolValue);
					}
					if (TryGetBuildSettingUserAttribute(BuildSettingsNode, TEXT("unreal:meshBuild:recomputeNormals"), BoolValue))
					{
						FactoryNode->SetCustomRecomputeNormals(BoolValue);
					}
					if (TryGetBuildSettingUserAttribute(BuildSettingsNode, TEXT("unreal:meshBuild:recomputeTangents"), BoolValue))
					{
						FactoryNode->SetCustomRecomputeTangents(BoolValue);
					}
					if (TryGetBuildSettingUserAttribute(BuildSettingsNode, TEXT("unreal:meshBuild:computeWeightedNormals"), BoolValue))
					{
						FactoryNode->SetCustomComputeWeightedNormals(BoolValue);
					}
					if (TryGetBuildSettingUserAttribute(BuildSettingsNode, TEXT("unreal:meshBuild:removeDegenerates"), BoolValue))
					{
						FactoryNode->SetCustomRemoveDegenerates(BoolValue);
					}
					if (TryGetBuildSettingUserAttribute(BuildSettingsNode, TEXT("unreal:meshBuild:useHighPrecisionTangentBasis"), BoolValue))
					{
						FactoryNode->SetCustomUseHighPrecisionTangentBasis(BoolValue);
					}
					if (TryGetBuildSettingUserAttribute(BuildSettingsNode, TEXT("unreal:meshBuild:useFullPrecisionUVs"), BoolValue))
					{
						FactoryNode->SetCustomUseFullPrecisionUVs(BoolValue);
					}
					if (TryGetBuildSettingUserAttribute(BuildSettingsNode, TEXT("unreal:meshBuild:buildReversedIndexBuffer"), BoolValue))
					{
						FactoryNode->SetCustomBuildReversedIndexBuffer(BoolValue);
					}
					if (TryGetBuildSettingUserAttribute(BuildSettingsNode, TEXT("unreal:meshBuild:generateLightmapUVs"), BoolValue))
					{
						FactoryNode->SetCustomGenerateLightmapUVs(BoolValue);
					}
					if (TryGetBuildSettingUserAttribute(BuildSettingsNode, TEXT("unreal:meshBuild:generateDistanceFieldAsIfTwoSided"), BoolValue))
					{
						FactoryNode->SetCustomGenerateDistanceFieldAsIfTwoSided(BoolValue);
					}
					if (TryGetBuildSettingUserAttribute(BuildSettingsNode, TEXT("unreal:meshBuild:supportFaceRemap"), BoolValue))
					{
						FactoryNode->SetCustomSupportFaceRemap(BoolValue);
					}

					int32 Int32Value;
					if (TryGetBuildSettingUserAttribute(BuildSettingsNode, TEXT("unreal:meshBuild:minLightmapResolution"), Int32Value))
					{
						FactoryNode->SetCustomMinLightmapResolution(Int32Value);
					}
					if (TryGetBuildSettingUserAttribute(BuildSettingsNode, TEXT("unreal:meshBuild:srcLightmapIndex"), Int32Value))
					{
						FactoryNode->SetCustomSrcLightmapIndex(Int32Value);
					}
					if (TryGetBuildSettingUserAttribute(BuildSettingsNode, TEXT("unreal:meshBuild:dstLightmapIndex"), Int32Value))
					{
						FactoryNode->SetCustomDstLightmapIndex(Int32Value);
					}
					if (TryGetBuildSettingUserAttribute(BuildSettingsNode, TEXT("unreal:meshBuild:maxLumenMeshCards"), Int32Value))
					{
						FactoryNode->SetCustomMaxLumenMeshCards(Int32Value);
					}

					float FloatValue;
					if (TryGetBuildSettingUserAttribute(BuildSettingsNode, TEXT("unreal:meshBuild:distanceFieldResolutionScale"), FloatValue))
					{
						FactoryNode->SetCustomDistanceFieldResolutionScale(FloatValue);
					}

					// buildScale3D is a float3 in USD, stored as FVector3f user attribute
					FVector3f Vector3fValue;
					if (TryGetBuildSettingUserAttribute(BuildSettingsNode, TEXT("unreal:meshBuild:buildScale3D"), Vector3fValue))
					{
						FactoryNode->SetCustomBuildScale3D(FVector(Vector3fValue));
					}
				}

				// NaniteBuildSettingsAPI: find the first mesh node with this schema
				if (const UInterchangeMeshNode* NaniteSettingsNode = FindMeshNodeWithSchema(MeshNodes, TEXT("unreal:nanite:"), *UnrealIdentifiers::NaniteBuildSettingsAPI))
				{
					bool BoolValue;
					if (TryGetBuildSettingUserAttribute(NaniteSettingsNode, TEXT("unreal:nanite:enabled"), BoolValue))
					{
						FactoryNode->SetCustomBuildNanite(BoolValue);
					}
					if (TryGetBuildSettingUserAttribute(NaniteSettingsNode, TEXT("unreal:nanite:explicitTangents"), BoolValue))
					{
						FactoryNode->SetCustomNaniteExplicitTangents(BoolValue);
					}
					if (TryGetBuildSettingUserAttribute(NaniteSettingsNode, TEXT("unreal:nanite:lerpUVs"), BoolValue))
					{
						FactoryNode->SetCustomNaniteLerpUVs(BoolValue);
					}
					if (TryGetBuildSettingUserAttribute(NaniteSettingsNode, TEXT("unreal:nanite:separable"), BoolValue))
					{
						FactoryNode->SetCustomNaniteSeparable(BoolValue);
					}
					if (TryGetBuildSettingUserAttribute(NaniteSettingsNode, TEXT("unreal:nanite:voxelNDF"), BoolValue))
					{
						FactoryNode->SetCustomNaniteVoxelNDF(BoolValue);
					}
					if (TryGetBuildSettingUserAttribute(NaniteSettingsNode, TEXT("unreal:nanite:voxelOpacity"), BoolValue))
					{
						FactoryNode->SetCustomNaniteVoxelOpacity(BoolValue);
					}

					int32 Int32Value;
					if (TryGetBuildSettingUserAttribute(NaniteSettingsNode, TEXT("unreal:nanite:positionPrecision"), Int32Value))
					{
						FactoryNode->SetCustomNanitePositionPrecision(Int32Value);
					}
					if (TryGetBuildSettingUserAttribute(NaniteSettingsNode, TEXT("unreal:nanite:normalPrecision"), Int32Value))
					{
						FactoryNode->SetCustomNaniteNormalPrecision(Int32Value);
					}
					if (TryGetBuildSettingUserAttribute(NaniteSettingsNode, TEXT("unreal:nanite:tangentPrecision"), Int32Value))
					{
						FactoryNode->SetCustomNaniteTangentPrecision(Int32Value);
					}
					if (TryGetBuildSettingUserAttribute(NaniteSettingsNode, TEXT("unreal:nanite:boneWeightPrecision"), Int32Value))
					{
						FactoryNode->SetCustomNaniteBoneWeightPrecision(Int32Value);
					}
					if (TryGetBuildSettingUserAttribute(NaniteSettingsNode, TEXT("unreal:nanite:targetMinimumResidencyInKB"), Int32Value))
					{
						FactoryNode->SetCustomNaniteTargetMinimumResidencyInKB(Int32Value);
					}
					if (TryGetBuildSettingUserAttribute(NaniteSettingsNode, TEXT("unreal:nanite:numRays"), Int32Value))
					{
						FactoryNode->SetCustomNaniteNumRays(Int32Value);
					}
					if (TryGetBuildSettingUserAttribute(NaniteSettingsNode, TEXT("unreal:nanite:voxelLevel"), Int32Value))
					{
						FactoryNode->SetCustomNaniteVoxelLevel(Int32Value);
					}
					if (TryGetBuildSettingUserAttribute(NaniteSettingsNode, TEXT("unreal:nanite:displacementUVChannel"), Int32Value))
					{
						FactoryNode->SetCustomNaniteDisplacementUVChannel(Int32Value);
					}

					float FloatValue;
					if (TryGetBuildSettingUserAttribute(NaniteSettingsNode, TEXT("unreal:nanite:keepPercentTriangles"), FloatValue))
					{
						FactoryNode->SetCustomNaniteKeepPercentTriangles(FloatValue);
					}
					if (TryGetBuildSettingUserAttribute(NaniteSettingsNode, TEXT("unreal:nanite:trimRelativeError"), FloatValue))
					{
						FactoryNode->SetCustomNaniteTrimRelativeError(FloatValue);
					}
					if (TryGetBuildSettingUserAttribute(NaniteSettingsNode, TEXT("unreal:nanite:fallbackPercentTriangles"), FloatValue))
					{
						FactoryNode->SetCustomNaniteFallbackPercentTriangles(FloatValue);
					}
					if (TryGetBuildSettingUserAttribute(NaniteSettingsNode, TEXT("unreal:nanite:fallbackRelativeError"), FloatValue))
					{
						FactoryNode->SetCustomNaniteFallbackRelativeError(FloatValue);
					}
					if (TryGetBuildSettingUserAttribute(NaniteSettingsNode, TEXT("unreal:nanite:maxEdgeLengthFactor"), FloatValue))
					{
						FactoryNode->SetCustomNaniteMaxEdgeLengthFactor(FloatValue);
					}
					if (TryGetBuildSettingUserAttribute(NaniteSettingsNode, TEXT("unreal:nanite:rayBackUp"), FloatValue))
					{
						FactoryNode->SetCustomNaniteRayBackUp(FloatValue);
					}

					// Token/enum attributes: stored as FName by the USD type system, convert to int32 enum values
					FName TokenValue;
					if (TryGetBuildSettingUserAttribute(NaniteSettingsNode, TEXT("unreal:nanite:shapePreservation"), TokenValue))
					{
						if (TokenValue == TEXT("None"))
						{
							FactoryNode->SetCustomNaniteShapePreservation((int32)EInterchangeNaniteShapePreservation::None);
						}
						else if (TokenValue == TEXT("PreserveArea"))
						{
							FactoryNode->SetCustomNaniteShapePreservation((int32)EInterchangeNaniteShapePreservation::PreserveArea);
						}
						else if (TokenValue == TEXT("Voxelize"))
						{
							FactoryNode->SetCustomNaniteShapePreservation((int32)EInterchangeNaniteShapePreservation::Voxelize);
						}
					}
					if (TryGetBuildSettingUserAttribute(NaniteSettingsNode, TEXT("unreal:nanite:generateFallback"), TokenValue))
					{
						if (TokenValue == TEXT("PlatformDefault"))
						{
							FactoryNode->SetCustomNaniteGenerateFallback((int32)EInterchangeNaniteGenerateFallback::PlatformDefault);
						}
						else if (TokenValue == TEXT("Enabled"))
						{
							FactoryNode->SetCustomNaniteGenerateFallback((int32)EInterchangeNaniteGenerateFallback::Enabled);
						}
					}
					if (TryGetBuildSettingUserAttribute(NaniteSettingsNode, TEXT("unreal:nanite:fallbackTarget"), TokenValue))
					{
						if (TokenValue == TEXT("Auto"))
						{
							FactoryNode->SetCustomNaniteFallbackTarget((int32)EInterchangeNaniteFallbackTarget::Auto);
						}
						else if (TokenValue == TEXT("PercentTriangles"))
						{
							FactoryNode->SetCustomNaniteFallbackTarget((int32)EInterchangeNaniteFallbackTarget::PercentTriangles);
						}
						else if (TokenValue == TEXT("RelativeError"))
						{
							FactoryNode->SetCustomNaniteFallbackTarget((int32)EInterchangeNaniteFallbackTarget::RelativeError);
						}
					}
				}
			}
		);
	}

#if WITH_EDITORONLY_DATA
	/**
	 * Add the primvar attributes from the mesh nodes to factory nodes
	 * Also add the array names as payload key attributes to filter them in the Translator
	 */
	void AddPrimvarAttributesToFactoryNodes(
		const UInterchangeMeshNode* MeshNode,
		UInterchangeMeshFactoryNode* MeshFactoryNode,
		UInterchangeBaseNodeContainer* NodeContainer
	)
	{
		using namespace UE::Interchange;

		int32 NumMeshPrimvars = 0;
		if (!MeshNode->GetInt32Attribute(USD::Primvar::Number, NumMeshPrimvars))
		{
			return;
		}

		// A single mesh factory node can be built from any number of translated mesh nodes (collapsed meshes,
		// combined meshes, LOD containers, skinned meshes), and this gets called once for each of them. The
		// first call finds no primvars on the factory node, but later calls find the ones the previous mesh
		// nodes added, so append to those instead of overwriting them
		int32 NumFactoryPrimvars = 0;
		MeshFactoryNode->GetInt32Attribute(USD::Primvar::Number, NumFactoryPrimvars);

		TSet<TPair<FString, FString>> AddedPrimvarAndShaderUids;
		AddedPrimvarAndShaderUids.Reserve(NumFactoryPrimvars + NumMeshPrimvars);
		for (int32 Index = 0; Index < NumFactoryPrimvars; ++Index)
		{
			FString AddedPrimvarName;
			FString AddedShaderUid;
			MeshFactoryNode->GetStringAttribute(USD::Primvar::Name + FString::FromInt(Index), AddedPrimvarName);
			MeshFactoryNode->GetStringAttribute(USD::Primvar::ShaderNodeTextureSample + FString::FromInt(Index), AddedShaderUid);

			AddedPrimvarAndShaderUids.Add({MoveTemp(AddedPrimvarName), MoveTemp(AddedShaderUid)});
		}

		for (int32 Index = 0; Index < NumMeshPrimvars; ++Index)
		{
			FString PrimvarName;
			if (!MeshNode->GetStringAttribute(USD::Primvar::Name + FString::FromInt(Index), PrimvarName))
			{
				continue;
			}

			FString TextureSampleFactoryNodeUid;
			if (FString ShaderNodeTextureSampleUid;
				MeshNode->GetStringAttribute(USD::Primvar::ShaderNodeTextureSample + FString::FromInt(Index), ShaderNodeTextureSampleUid))
			{
				// At this stage the USD pipeline should be the latest one in the stack, we should retrieve the MaterialExpression
				// Factory Node associated to this ShaderNode
				const FString CandidateUid = UInterchangeFactoryBaseNode::BuildFactoryNodeUid(ShaderNodeTextureSampleUid);
				if (Cast<UInterchangeMaterialExpressionFactoryNode>(NodeContainer->GetFactoryNode(CandidateUid)))
				{
					TextureSampleFactoryNodeUid = CandidateUid;
				}
			}

			bool bAlreadyAdded = false;
			AddedPrimvarAndShaderUids.Add({PrimvarName, TextureSampleFactoryNodeUid}, &bAlreadyAdded);
			if (bAlreadyAdded)
			{
				continue;
			}

			const FString IndexString = FString::FromInt(NumFactoryPrimvars);

			MeshFactoryNode->AddStringAttribute(USD::Primvar::Name + IndexString, PrimvarName);
			MeshFactoryNode->AddPayloadKeyStringAttribute(USD::Primvar::Name + IndexString, PrimvarName);

			if (bool bTangentSpace; MeshNode->GetBooleanAttribute(USD::Primvar::TangentSpace + FString::FromInt(Index), bTangentSpace))
			{
				MeshFactoryNode->AddBooleanAttribute(USD::Primvar::TangentSpace + IndexString, bTangentSpace);
			}

			if (!TextureSampleFactoryNodeUid.IsEmpty())
			{
				MeshFactoryNode->AddStringAttribute(USD::Primvar::ShaderNodeTextureSample + IndexString, TextureSampleFactoryNodeUid);
			}

			++NumFactoryPrimvars;
		}

		// Only write this at the end, so that it always matches the number of indexed attributes we actually wrote
		MeshFactoryNode->AddInt32Attribute(USD::Primvar::Number, NumFactoryPrimvars);
		MeshFactoryNode->AddPayloadKeyInt32Attribute(USD::Primvar::Number, NumFactoryPrimvars);
	}
#endif	  // WITH_EDITORONLY_DATA

	struct FMaterialPrimvarInfo
	{
		TMap<FString, FString> ParameterToPrimvar;
		TMap<FString, int32> PrimvarToUVIndex;
	};

	// Gets or creates a filled out FMaterialPrimvarInfo struct for a particular factory node.
	// We use this because we may iterate over the same material many times during ProcessMeshNodes,
	// and we don't want to recompute this info every time
	FMaterialPrimvarInfo* GetOrCreateMaterialPrimvarInfo(
		UInterchangeMaterialInstanceFactoryNode* InstanceFactoryNode,
		TMap<FString, FMaterialPrimvarInfo>& InOutFactoryNodeUidToInfo
	)
	{
		using namespace UE::Interchange;

		if (!InstanceFactoryNode)
		{
			return nullptr;
		}

		const FString& MaterialUid = InstanceFactoryNode->GetUniqueID();

		FMaterialPrimvarInfo* FoundInfo = InOutFactoryNodeUidToInfo.Find(MaterialUid);
		if (!FoundInfo)
		{
			FMaterialPrimvarInfo& NewInfo = InOutFactoryNodeUidToInfo.Emplace(MaterialUid);

			TArray<UE::Interchange::FAttributeKey> MaterialAttributeKeys;
			InstanceFactoryNode->GetAttributeKeys(MaterialAttributeKeys);

			NewInfo.ParameterToPrimvar.Reserve(MaterialAttributeKeys.Num());
			NewInfo.PrimvarToUVIndex.Reserve(MaterialAttributeKeys.Num());
			for (const UE::Interchange::FAttributeKey& AttributeKey : MaterialAttributeKeys)
			{
				const FString& AttributeKeyString = AttributeKey.ToString();

				if (AttributeKeyString.StartsWith(USD::ParameterToPrimvarAttributePrefix))
				{
					FString ParameterName = AttributeKeyString;
					ensure(ParameterName.RemoveFromStart(USD::ParameterToPrimvarAttributePrefix));

					FString Primvar;
					if (InstanceFactoryNode->GetStringAttribute(AttributeKeyString, Primvar))
					{
						NewInfo.ParameterToPrimvar.Add(ParameterName, Primvar);
					}
				}
				else if (AttributeKeyString.StartsWith(USD::PrimvarUVIndexAttributePrefix))
				{
					FString ParameterName = AttributeKeyString;
					ensure(ParameterName.RemoveFromStart(USD::PrimvarUVIndexAttributePrefix));

					int32 UVIndex = -1;
					if (InstanceFactoryNode->GetInt32Attribute(AttributeKeyString, UVIndex))
					{
						NewInfo.PrimvarToUVIndex.Add(ParameterName, UVIndex);
					}
				}
			}

			FoundInfo = &NewInfo;
		}

		return FoundInfo;
	}

	// Returns a primvar-compatible version of OriginalFactoryNode.
	// i.e. creates (if needed) a new MaterialInstanceFactoryNode that has a primvar to UV index
	// mapping that is usable with the primvar to UV index layout in MeshPrimvarToUVIndex
	UInterchangeMaterialInstanceFactoryNode* GetOrCreateCompatibleMaterial(
		const UInterchangeMaterialInstanceFactoryNode* OriginalFactoryNode,
		const FMaterialPrimvarInfo* OriginalMaterialPrimvarInfo,
		const TMap<FString, int32>& MeshPrimvarToUVIndex,
		UInterchangeBaseNodeContainer* InNodeContainer
	)
	{
		using namespace UE::Interchange;

		if (!OriginalFactoryNode || !OriginalMaterialPrimvarInfo || !InNodeContainer)
		{
			return nullptr;
		}

		// First, let's create the target primvar UVIndex assignment that is compatible with this mesh.
		// We use an array of TPairs here so that we can sort these into a deterministic order for hashing later.
		TArray<TPair<FString, int32>> CompatiblePrimvarAndUVIndexPairs;
		CompatiblePrimvarAndUVIndexPairs.Reserve(OriginalMaterialPrimvarInfo->PrimvarToUVIndex.Num());
		for (const TPair<FString, int32>& Pair : OriginalMaterialPrimvarInfo->PrimvarToUVIndex)
		{
			const FString& MaterialPrimvar = Pair.Key;

			bool bFoundUVIndex = false;

			// Mesh has this primvar available at some UV index, point to it
			if (const int32* FoundMeshUVIndex = MeshPrimvarToUVIndex.Find(MaterialPrimvar))
			{
				int32 MeshUVIndex = *FoundMeshUVIndex;
				if (MeshUVIndex >= 0 && MeshUVIndex < USD_PREVIEW_SURFACE_MAX_UV_SETS)
				{
					CompatiblePrimvarAndUVIndexPairs.Add(TPair<FString, int32>{MaterialPrimvar, MeshUVIndex});
					bFoundUVIndex = true;
				}
			}

			if (!bFoundUVIndex)
			{
				// Point this primvar to read an unused UV index instead, since our mesh doesn't have this primvar
				CompatiblePrimvarAndUVIndexPairs.Add(TPair<FString, int32>{MaterialPrimvar, UNUSED_UV_INDEX});
			}
		}

		// Generate a deterministic hash based on the original material hash and this primvar UVIndex assignment
		CompatiblePrimvarAndUVIndexPairs.Sort(
			[](const TPair<FString, int32>& LHS, const TPair<FString, int32>& RHS)
			{
				if (LHS.Key == RHS.Key)
				{
					return LHS.Value < RHS.Value;
				}
				else
				{
					return LHS.Key < RHS.Key;
				}
			}
		);
		FSHAHash Hash;
		FSHA1 SHA1;
		const FString OriginalNodeUid = OriginalFactoryNode->GetUniqueID();
		SHA1.UpdateWithString(*OriginalNodeUid, OriginalNodeUid.Len());
		for (const TPair<FString, int32>& Pair : CompatiblePrimvarAndUVIndexPairs)
		{
			SHA1.UpdateWithString(*Pair.Key, Pair.Key.Len());
			SHA1.Update((const uint8*)&Pair.Value, sizeof(Pair.Value));
		}
		SHA1.Final();
		SHA1.GetHash(&Hash.Hash[0]);

		const FString CompatibleNodeUid = OriginalNodeUid + UE::Interchange::USD::CompatibleMaterialUidSuffix + Hash.ToString();

		// Check if we made this compatible material before
		UInterchangeMaterialInstanceFactoryNode* CompatibleFactoryNode = Cast<UInterchangeMaterialInstanceFactoryNode>(
			InNodeContainer->GetFactoryNode(CompatibleNodeUid)
		);
		if (CompatibleFactoryNode)
		{
			return CompatibleFactoryNode;
		}

		// We need to actually create a new compatible material
		CompatibleFactoryNode = NewObject<UInterchangeMaterialInstanceFactoryNode>(InNodeContainer);

		UObject* Object = nullptr;
		CompatibleFactoryNode->CopyWithObject(OriginalFactoryNode, Object);

		InNodeContainer->SetupNode(
			CompatibleFactoryNode,
			CompatibleNodeUid,
			OriginalFactoryNode->GetDisplayLabel() + TEXT("_Compatible"),
			OriginalFactoryNode->GetNodeContainerType());
		
		// Cleanup our old primvar to UV Index mapping in case we don't overlap perfectly
		for (const TPair<FString, int32>& OldPair : OriginalMaterialPrimvarInfo->PrimvarToUVIndex)
		{
			const FString& Primvar = OldPair.Key;
			const FString AttributeKeyString = USD::PrimvarUVIndexAttributePrefix + Primvar;

			CompatibleFactoryNode->RemoveAttribute(AttributeKeyString);
		}

		// We also need to move our pairs into an actual TMap now, as we'll need to query into it later
		TMap<FString, int32> CompatiblePrimvarToUVIndex;
		CompatiblePrimvarToUVIndex.Reserve(CompatiblePrimvarAndUVIndexPairs.Num());

		// Set our new primvar to UV index mapping on the factory node (only for the sake of information / debugging)
		for (const TPair<FString, int32>& NewPair : CompatiblePrimvarAndUVIndexPairs)
		{
			const FString& Primvar = NewPair.Key;
			const int32 UVIndex = NewPair.Value;
			const FString AttributeKeyString = USD::PrimvarUVIndexAttributePrefix + Primvar;

			CompatibleFactoryNode->AddInt32Attribute(AttributeKeyString, UVIndex);

			CompatiblePrimvarToUVIndex.Add(Primvar, UVIndex);
		}

		// Set our compatible UV indices into the actual material parameter attributes that will be set
		// on the material instance
		for (const TPair<FString, FString>& ParameterPair : OriginalMaterialPrimvarInfo->ParameterToPrimvar)
		{
			const FString& MaterialParameter = ParameterPair.Key;
			const FString& Primvar = ParameterPair.Value;

			int32 UVIndex = UNUSED_UV_INDEX;
			if (int32* FoundUVIndex = CompatiblePrimvarToUVIndex.Find(Primvar))
			{
				UVIndex = *FoundUVIndex;
			}

			const bool bEnableTexture = UVIndex >= 0 && UVIndex < UNUSED_UV_INDEX;
			const FString EnableKey = UInterchangeShaderPortsAPI::MakeInputValueKey(
				USD::UseTextureParameterPrefix + MaterialParameter + USD::UseTextureParameterSuffix
			);
			ensure(CompatibleFactoryNode->AddFloatAttribute(EnableKey, bEnableTexture));

			const FString UVIndexKey = UInterchangeShaderPortsAPI::MakeInputValueKey(MaterialParameter + USD::UVIndexParameterSuffix);
			if (bEnableTexture)
			{
				ensure(CompatibleFactoryNode->AddFloatAttribute(UVIndexKey, UVIndex));
			}
			else
			{
				ensure(CompatibleFactoryNode->RemoveAttribute(UVIndexKey));
			}
		}

		return CompatibleFactoryNode;
	}

	// Returns the translated mesh node that NodeUid refers to, which is either a mesh node directly or a scene node
	// that instances one
	const UInterchangeMeshNode* ResolveMeshNode(const UInterchangeBaseNodeContainer& InNodeContainer, const FString& InNodeUid)
	{
		const UInterchangeBaseNode* Node = InNodeContainer.GetNode(InNodeUid);

		if (const UInterchangeMeshNode* MeshNode = Cast<const UInterchangeMeshNode>(Node))
		{
			return MeshNode;
		}

		if (const UInterchangeSceneNode* SceneNode = Cast<const UInterchangeSceneNode>(Node))
		{
			FString AssetInstanceUid;
			if (SceneNode->GetCustomAssetInstanceUid(AssetInstanceUid))
			{
				return Cast<const UInterchangeMeshNode>(InNodeContainer.GetNode(AssetInstanceUid));
			}
		}

		return nullptr;
	}

	// Computes the single primvar to UV index assignment that all of InMeshNodes must use, given that their mesh data
	// is going to be combined into one mesh asset that can hold up to InMaxNumUVSets UV sets. InAssetName is only used
	// for the warning we emit when we have to drop primvars for lack of UV sets.
	TMap<FString, int32> CombinePrimvarUVIndices(const TArray<const UInterchangeMeshNode*>& InMeshNodes, int32 InMaxNumUVSets, const FString& InAssetName)
	{
		using namespace UE::Interchange;

		// The translator leaves the uncapped primvar list of each Mesh prim on its mesh node, precisely so that we can
		// redo the assignment over all of them at once
		TSet<FString> AllPrimvars;
		TSet<FString> TexCoord2fPrimvars;
		for (const UInterchangeMeshNode* MeshNode : InMeshNodes)
		{
			TArray<FAttributeKey> AttributeKeys;
			MeshNode->GetAttributeKeys(AttributeKeys);

			for (const FAttributeKey& AttributeKey : AttributeKeys)
			{
				FString PrimvarName = AttributeKey.ToString();
				if (!PrimvarName.RemoveFromStart(USD::PrimvarUVIndexAttributePrefix))
				{
					continue;
				}

				// The same primvar could be authored as a texCoord2f on one prim and as a plain float2 on another.
				// Preferring it in that case matches what a single mesh holding both would do
				bool bIsTexCoord2f = false;
				if (MeshNode->GetBooleanAttribute(USD::PrimvarIsTexCoord2fAttributePrefix + PrimvarName, bIsTexCoord2f) && bIsTexCoord2f)
				{
					TexCoord2fPrimvars.Add(PrimvarName);
				}

				AllPrimvars.Add(MoveTemp(PrimvarName));
			}
		}

		TMap<FString, int32> PrimvarToUVIndex = UsdUtils::CombinePrimvarsIntoUVSets(AllPrimvars, TexCoord2fPrimvars, InMaxNumUVSets);

		if (AllPrimvars.Num() > PrimvarToUVIndex.Num())
		{
			TArray<FString> DroppedPrimvars;
			for (const FString& Primvar : AllPrimvars)
			{
				if (!PrimvarToUVIndex.Contains(Primvar))
				{
					DroppedPrimvars.Add(Primvar);
				}
			}
			DroppedPrimvars.Sort();

			USD_LOG_WARNING(
				TEXT("The Mesh prims combined into '%s' provide %d primvars that could be used as UV sets, but that asset ")
				TEXT("can only hold %d of them. The primvars '%s' will not be imported, and any material that samples them ")
				TEXT("will have those textures disabled."),
				*InAssetName,
				AllPrimvars.Num(),
				PrimvarToUVIndex.Num(),
				*FString::Join(DroppedPrimvars, TEXT("', '"))
			);
		}

		return PrimvarToUVIndex;
	}

	// Makes sure that all materials in the mesh factory node's SlotDependencies array are primvar-compatible with
	// MeshPrimvarToUVIndex, creating new materials and reassigning them to the SlotDependencies custom attribute if
	// needed. MeshPrimvarToUVIndex must be the mapping used by every Mesh prim combined into the mesh asset, as
	// comparing a material against the mapping of a single one of them would be meaningless.
	template<typename NodeType>
	void GeneratePrimvarCompatibleMaterials(
		const TMap<FString, int32>& MeshPrimvarToUVIndex,
		NodeType* InMeshFactoryNode,
		UInterchangeBaseNodeContainer* InNodeContainer,
		TMap<FString, FMaterialPrimvarInfo>& InOutFactoryNodeUidToInfo
	)
	{
		using namespace UE::Interchange;

		if (!InMeshFactoryNode || !InNodeContainer)
		{
			return;
		}

		// Build the reverse map too. This because we can still consider a mesh and material "compatible"
		// if the material tries reading "st2" and the mesh doesn't have "st2" anywhere. We will just turn off
		// usage of that particular texture on the material instance.
		//
		// For that case to still count as "compatible" though, then whatever UV index the material is trying to
		// read "st2" from must not be used by any other primvar: Otherwise the mesh will still be providing
		// some primvar data to the material, but the material will treat it as if it were "st2" when it is not
		TArray<TSet<FString>> UVIndexToMeshPrimvars;
		UVIndexToMeshPrimvars.SetNum(USD_PREVIEW_SURFACE_MAX_UV_SETS);
		for (const TPair<FString, int32>& MeshPair : MeshPrimvarToUVIndex)
		{
			if (UVIndexToMeshPrimvars.IsValidIndex(MeshPair.Value))
			{
				UVIndexToMeshPrimvars[MeshPair.Value].Add(MeshPair.Key);
			}
		}

		// Use primvar to UV index information to construct primvar-compatible materials if needed
		TMap<FString, FString> SlotNameToMaterialFactoryNodeUid;
		InMeshFactoryNode->GetSlotMaterialDependencies(SlotNameToMaterialFactoryNodeUid);
		for (const TPair<FString, FString>& SlotPair : SlotNameToMaterialFactoryNodeUid)
		{
			const FString& SlotName = SlotPair.Key;
			const FString& MaterialFactoryNodeUid = SlotPair.Value;

			UInterchangeMaterialInstanceFactoryNode* OriginalMaterial = Cast<UInterchangeMaterialInstanceFactoryNode>(
				InNodeContainer->GetFactoryNode(MaterialFactoryNodeUid)
			);
			if (!OriginalMaterial)
			{
				continue;
			}

			FMaterialPrimvarInfo* OriginalMaterialInfo = GetOrCreateMaterialPrimvarInfo(OriginalMaterial, InOutFactoryNodeUidToInfo);
			if (!OriginalMaterialInfo)
			{
				continue;
			}

			// Check if the material's primvar-UVIndex mapping matches the mesh
			bool bCompatible = true;
			for (const TPair<FString, int32>& Pair : OriginalMaterialInfo->PrimvarToUVIndex)
			{
				const FString& MaterialPrimvar = Pair.Key;
				int32 MaterialUVIndex = Pair.Value;

				// If the mesh has the same primvar the material wants, it should be at the same UVIndex the material
				// will read from
				if (const int32* MeshUVIndex = MeshPrimvarToUVIndex.Find(MaterialPrimvar))
				{
					if (*MeshUVIndex != MaterialUVIndex)
					{
						bCompatible = false;
						break;
					}
				}

				// If the material is going to read from a given UVIndex that exists on the mesh, that UV set should
				// contain the primvar data that the material expects to read
				if (UVIndexToMeshPrimvars.IsValidIndex(MaterialUVIndex))
				{
					const TSet<FString>& CompatiblePrimvars = UVIndexToMeshPrimvars[MaterialUVIndex];
					if (!CompatiblePrimvars.Contains(MaterialPrimvar))
					{
						bCompatible = false;
						break;
					}
				}
			}

			if (!bCompatible)
			{
				// Generate a primvar-compatible material
				UInterchangeMaterialInstanceFactoryNode* CompatibleMaterial = GetOrCreateCompatibleMaterial(	//
					OriginalMaterial,
					OriginalMaterialInfo,
					MeshPrimvarToUVIndex,
					InNodeContainer
				);
				if (CompatibleMaterial)
				{
					InMeshFactoryNode->SetSlotMaterialDependencyUid(SlotName, CompatibleMaterial->GetUniqueID());
				}
			}
		}
	}

	bool IsTwoSided(const UInterchangeBaseMaterialFactoryNode& MaterialFactoryNode)
	{
		bool bIsTwoSided = false;
		if (const UInterchangeMaterialInstanceFactoryNode* InstanceFactoryNode = Cast<UInterchangeMaterialInstanceFactoryNode>(&MaterialFactoryNode))
		{
			InstanceFactoryNode->GetCustomTwoSided(bIsTwoSided);
		}
		else if (const UInterchangeMaterialFactoryNode* MaterialNode = Cast<UInterchangeMaterialFactoryNode>(&MaterialFactoryNode))
		{
			MaterialNode->GetCustomTwoSided(bIsTwoSided);
		}
		return bIsTwoSided;
	}

	void MakeTwoSided(UInterchangeBaseMaterialFactoryNode& MaterialFactoryNode)
	{
		using namespace UsdUnreal::MaterialUtils;

		if (UInterchangeMaterialInstanceFactoryNode* InstanceFactoryNode = Cast<UInterchangeMaterialInstanceFactoryNode>(&MaterialFactoryNode))
		{
			// Instances of the UsdPreviewSurface reference materials can switch to their two-sided versions instead, so that they
			// keep using the shaders of their parent (a TwoSided override would make them compile shaders of their own)
			FString ParentPath;
			if (InstanceFactoryNode->GetCustomParent(ParentPath) && IsReferencePreviewSurfaceMaterial(FSoftObjectPath{ParentPath}))
			{
				InstanceFactoryNode->SetCustomParent(GetTwoSidedVersionOfReferencePreviewSurfaceMaterial(FSoftObjectPath{ParentPath}).ToString());
			}
			else
			{
				InstanceFactoryNode->SetCustomTwoSided(true);
			}
		}
		else if (UInterchangeMaterialFactoryNode* MaterialNode = Cast<UInterchangeMaterialFactoryNode>(&MaterialFactoryNode))
		{
			MaterialNode->SetCustomTwoSided(true);
		}
	}

	// Creates a two-sided copy of MaterialFactoryNode, or a two-sided instance of it if it isn't a material instance
	UInterchangeMaterialInstanceFactoryNode* CreateTwoSidedMaterial(
		const UInterchangeBaseMaterialFactoryNode& MaterialFactoryNode,
		UInterchangeBaseNodeContainer& NodeContainer
	)
	{
		using namespace UE::Interchange;

		UInterchangeMaterialInstanceFactoryNode* TwoSidedNode = NewObject<UInterchangeMaterialInstanceFactoryNode>(&NodeContainer);
		if (const UInterchangeMaterialInstanceFactoryNode* InstanceFactoryNode = Cast<UInterchangeMaterialInstanceFactoryNode>(&MaterialFactoryNode))
		{
			UObject* Object = nullptr;
			TwoSidedNode->CopyWithObject(InstanceFactoryNode, Object);

			// This also copied the reference to the existing asset of the material, if it has one (e.g. when reimporting), which the
			// material factory would then update instead of creating our copy
			TwoSidedNode->SetCustomReferenceObject(FSoftObjectPath{});
		}
		else
		{
			TwoSidedNode->SetCustomParent(MaterialFactoryNode.GetUniqueID());
			TwoSidedNode->AddFactoryDependencyUid(MaterialFactoryNode.GetUniqueID());
			TwoSidedNode->SetCustomInstanceClassName(UMaterialInstanceConstant::StaticClass()->GetPathName());
			if (FString SubPath; MaterialFactoryNode.GetCustomSubPath(SubPath))
			{
				TwoSidedNode->SetCustomSubPath(SubPath);
			}

			// The copies of material instances get these too. They include the prim path, which USD Pregen uses to find which
			// of its assets the material belongs to
			UInterchangeUserDefinedAttributesAPI::DuplicateAllUserDefinedAttribute(&MaterialFactoryNode, TwoSidedNode, false);
		}

		const FString TwoSidedName = MaterialFactoryNode.GetAssetName() + USD::TwoSidedSuffix;
		NodeContainer.SetupNode(
			TwoSidedNode,
			MaterialFactoryNode.GetUniqueID() + USD::TwoSidedMaterialUidSuffix,
			TwoSidedName,
			EInterchangeNodeContainerType::FactoryData
		);
		TwoSidedNode->SetAssetName(TwoSidedName);

		MakeTwoSided(*TwoSidedNode);
		return TwoSidedNode;
	}

	// In USD double-sidedness is a property of the mesh instead of its material, so the translator gives the slots of double-sided
	// meshes material UIDs with TwoSidedMaterialUidSuffix, which no node has. Once ProcessMeshNodes has added all the material slots
	// to this, it makes the materials of those slots two-sided, or if something else also uses one of them it keeps it as it is and
	// gives those slots a two-sided copy of it instead
	struct FTwoSidedMaterialGenerator
	{
		// A slot of a double-sided mesh, which the translator gave the UID of its material with TwoSidedMaterialUidSuffix
		struct FDoubleSidedSlot
		{
			UInterchangeFactoryBaseNode* Node;
			FString SlotName;

			// The UID of the translated material, without the suffix
			FString MaterialUid;
		};
		TArray<FDoubleSidedSlot> DoubleSidedSlots;

		// The UIDs of the materials that the other slots use, and of the parents of the material instance factory nodes
		TSet<FString> UsedMaterialUids;

		void AddSlots(UInterchangeFactoryBaseNode* Node, const TMap<FString, FString>& SlotNameToMaterialUid, const UInterchangeBaseNodeContainer& NodeContainer)
		{
			using namespace UE::Interchange;

			for (const TPair<FString, FString>& SlotNameAndMaterialUid : SlotNameToMaterialUid)
			{
				// The generic pipelines keep these UIDs as they are, as no node has them. We check that because our two-sided
				// copies of materials have the suffix too
				const FString& MaterialUid = SlotNameAndMaterialUid.Value;
				if (MaterialUid.EndsWith(USD::TwoSidedMaterialUidSuffix) && !NodeContainer.GetNode(MaterialUid))
				{
					DoubleSidedSlots.Add({Node, SlotNameAndMaterialUid.Key, MaterialUid.LeftChop(USD::TwoSidedMaterialUidSuffix.Len())});
				}
				else
				{
					UsedMaterialUids.Add(MaterialUid);
				}
			}
		}

		void CreateTwoSidedMaterials(UInterchangeBaseNodeContainer& NodeContainer) const
		{
			using namespace UE::Interchange;

			// What the double-sided slots of each translated material use instead: The UID of a material factory node, or the path
			// to an existing material
			TMap<FString, FString> MaterialUidToTwoSidedUid;
			for (const FDoubleSidedSlot& Slot : DoubleSidedSlots)
			{
				if (MaterialUidToTwoSidedUid.Contains(Slot.MaterialUid))
				{
					continue;
				}

				// Unless we can make it two-sided, they get what the generic pipelines would have given them without the suffix
				if (!NodeContainer.GetNode(Slot.MaterialUid))
				{
					MaterialUidToTwoSidedUid.Add(Slot.MaterialUid, Slot.MaterialUid);
					continue;
				}
				const FString MaterialFactoryNodeUid = UInterchangeBaseMaterialFactoryNode::GetMaterialFactoryNodeUidFromMaterialNodeUid(Slot.MaterialUid);
				FString& TwoSidedUid = MaterialUidToTwoSidedUid.Add(Slot.MaterialUid, MaterialFactoryNodeUid);

				UInterchangeBaseMaterialFactoryNode* MaterialFactoryNode = Cast<UInterchangeBaseMaterialFactoryNode>(NodeContainer.GetFactoryNode(MaterialFactoryNodeUid));
				const bool bIsMaterialOrInstance = MaterialFactoryNode
												   && (MaterialFactoryNode->IsA<UInterchangeMaterialFactoryNode>()
													   || MaterialFactoryNode->IsA<UInterchangeMaterialInstanceFactoryNode>());

				// We leave alone the materials that are two-sided already, and the other types of material factory nodes (like the
				// references to existing materials that the user picked)
				if (!bIsMaterialOrInstance || IsTwoSided(*MaterialFactoryNode))
				{
					continue;
				}

				if (MaterialFactoryNode->IsEnabled())
				{
					if (UsedMaterialUids.Contains(MaterialFactoryNodeUid))
					{
						TwoSidedUid = CreateTwoSidedMaterial(*MaterialFactoryNode, NodeContainer)->GetUniqueID();
					}
					else
					{
						MakeTwoSided(*MaterialFactoryNode);
					}
				}
				// The material pipeline is reusing an existing asset for this material instead (e.g. when reimporting). If we made
				// a two-sided copy of it in a previous import it will be right next to it, so we reuse that one too
				else if (FSoftObjectPath ExistingMaterial; MaterialFactoryNode->GetCustomReferenceObject(ExistingMaterial) && ExistingMaterial.IsValid())
				{
					const FString TwoSidedName = ExistingMaterial.GetAssetName() + USD::TwoSidedSuffix;
					const FString TwoSidedPath = FPackageName::GetLongPackagePath(ExistingMaterial.GetLongPackageName()) / TwoSidedName + TEXT(".") + TwoSidedName;
					if (LoadObject<UMaterialInterface>(nullptr, *TwoSidedPath, nullptr, LOAD_NoWarn | LOAD_Quiet))
					{
						TwoSidedUid = TwoSidedPath;
					}
					// Otherwise we make a new two-sided copy, unless the existing asset is two-sided already. The copy also gets the
					// disabled state of the material factory node, so we have to enable it again
					else if (const UMaterialInterface* ExistingAsset = Cast<UMaterialInterface>(ExistingMaterial.TryLoad());
							 ExistingAsset && !ExistingAsset->IsTwoSided())
					{
						UInterchangeMaterialInstanceFactoryNode* TwoSidedNode = CreateTwoSidedMaterial(*MaterialFactoryNode, NodeContainer);
						TwoSidedNode->SetEnabled(true);
						TwoSidedNode->SetCustomIsMaterialImportEnabled(true);
						TwoSidedUid = TwoSidedNode->GetUniqueID();
					}
				}
			}

			for (const FDoubleSidedSlot& Slot : DoubleSidedSlots)
			{
				const FString& TwoSidedUid = MaterialUidToTwoSidedUid.FindChecked(Slot.MaterialUid);
				if (UInterchangeMeshFactoryNode* MeshFactoryNode = Cast<UInterchangeMeshFactoryNode>(Slot.Node))
				{
					MeshFactoryNode->SetSlotMaterialDependencyUid(Slot.SlotName, TwoSidedUid);
				}
				else if (UInterchangeMeshActorFactoryNode* MeshActorFactoryNode = Cast<UInterchangeMeshActorFactoryNode>(Slot.Node))
				{
					MeshActorFactoryNode->SetSlotMaterialDependencyUid(Slot.SlotName, TwoSidedUid);
				}

				// The generic pipelines add these for the other slots, so that materials are created before what uses them
				if (NodeContainer.GetFactoryNode(TwoSidedUid))
				{
					Slot.Node->AddFactoryDependencyUid(TwoSidedUid);
				}
			}
		}
	};

	void ProcessMeshNodes(
		UInterchangeBaseNodeContainer* NodeContainer,
		bool bGenerateCompatibleMaterials,
		EInterchangeUsdPrimvar ImportPrimvar,
		int32 SubdivisionLevel
	)
	{
		using namespace UE::Interchange;

		// Collect the nodes in a separate container because CreateTwoSidedMaterials and GeneratePrimvarCompatibleMaterials may
		// add additional nodes to the node container itself, which we can't do while we iterate over it
		TMap<UInterchangeMeshFactoryNode*, TArray<const UInterchangeMeshNode*>> MeshFactoryNodeToMeshNodes;
		TArray<UInterchangeMeshActorFactoryNode*> MeshActorFactoryNodes;
		FTwoSidedMaterialGenerator TwoSidedMaterialGenerator;

		NodeContainer->IterateNodes(
			[NodeContainer, &MeshFactoryNodeToMeshNodes, &MeshActorFactoryNodes, ImportPrimvar, SubdivisionLevel, &TwoSidedMaterialGenerator](
				const FString& NodeUid,
				UInterchangeBaseNode* BaseNode
			)
			{
				// Note: This also handles geometry caches since UInterchangeGeometryCacheFactoryNode derives UInterchangeMeshFactoryNode
				if (UInterchangeMeshFactoryNode* MeshFactoryNode = Cast<UInterchangeMeshFactoryNode>(BaseNode))
				{
					if (SubdivisionLevel != 0)
					{
						MeshFactoryNode->AddPayloadKeyInt32Attribute(UE::Interchange::USD::SubdivisionLevelAttributeKey, SubdivisionLevel);
					}

#if WITH_EDITORONLY_DATA
					MeshFactoryNode->AddPayloadKeyInt32Attribute(UE::Interchange::USD::Primvar::Import, int32(ImportPrimvar));
#endif	  // WITH_EDITORONLY_DATA

					// Only static meshes can have primvars baked into textures: The baker needs to add a UV set to the
					// asset's mesh description after the fact, which we can't do for skeletal meshes or geometry caches
					const bool bCanBakePrimvars = MeshFactoryNode->IsA<UInterchangeStaticMeshFactoryNode>();
					bool bWarnedAboutBakingPrimvars = false;

					// The target node uids give us every Mesh prim that ends up combined into this one mesh asset,
					// covering skinned meshes, collapsed meshes, MeshBundleNodes and MeshLODContainerNodes alike
					TArray<const UInterchangeMeshNode*>& MeshNodes = MeshFactoryNodeToMeshNodes.FindOrAdd(MeshFactoryNode);

					TArray<FString> TargetNodeUids;
					MeshFactoryNode->GetTargetNodeUids(TargetNodeUids);
					for (const FString& TargetNodeUid : TargetNodeUids)
					{
						// Geometry cache factory nodes target the scene nodes instead of the mesh nodes, as they bake
						// the scene node transforms into the mesh
						const UInterchangeMeshNode* MeshNode = ResolveMeshNode(*NodeContainer, TargetNodeUid);
						if (!MeshNode)
						{
							continue;
						}

						MeshNodes.Add(MeshNode);

#if WITH_EDITORONLY_DATA
						if (ImportPrimvar != EInterchangeUsdPrimvar::Standard)
						{
							if (bCanBakePrimvars)
							{
								AddPrimvarAttributesToFactoryNodes(MeshNode, MeshFactoryNode, NodeContainer);
							}
							// Don't bother having the translator read primvars nothing will ever bake, but do let the
							// user know why their materials will end up sampling placeholder textures
							else if (!bWarnedAboutBakingPrimvars)
							{
								if (int32 NumPrimvars;
									MeshNode->GetInt32Attribute(UE::Interchange::USD::Primvar::Number, NumPrimvars) && NumPrimvars > 0)
								{
									bWarnedAboutBakingPrimvars = true;

									USD_LOG_USERWARNING(FText::Format(
										LOCTEXT(
											"PrimvarBakingUnsupportedAssetType",
											"Failed to bake primvars for '{0}': Primvar baking is only supported for static meshes. The materials assigned to this asset will sample placeholder textures instead."
										),
										FText::FromString(MeshFactoryNode->GetDisplayLabel())
									));
								}
							}
						}
#endif	  // WITH_EDITORONLY_DATA
					}

					TMap<FString, FString> SlotNameToMaterialUid;
					MeshFactoryNode->GetSlotMaterialDependencies(SlotNameToMaterialUid);
					TwoSidedMaterialGenerator.AddSlots(MeshFactoryNode, SlotNameToMaterialUid, *NodeContainer);
				}
				else if (UInterchangeMeshActorFactoryNode* MeshActorFactoryNode = Cast<UInterchangeMeshActorFactoryNode>(BaseNode))
				{
					TMap<FString, FString> MaterialDependencies;
					MeshActorFactoryNode->GetSlotMaterialDependencies(MaterialDependencies);
					TwoSidedMaterialGenerator.AddSlots(MeshActorFactoryNode, MaterialDependencies, *NodeContainer);

					// Also collect our mesh actor factory nodes: We may have added component material overrides on them
					// that need to be made compatible as well
					MeshActorFactoryNodes.Add(MeshActorFactoryNode);
				}
				else if (const UInterchangeMaterialInstanceFactoryNode* InstanceFactoryNode = Cast<UInterchangeMaterialInstanceFactoryNode>(BaseNode))
				{
					if (FString ParentUid; InstanceFactoryNode->GetCustomParent(ParentUid))
					{
						TwoSidedMaterialGenerator.UsedMaterialUids.Add(MoveTemp(ParentUid));
					}
				}
			}
		);

		// Unify the primvar to UV index assignment across all the Mesh prims that get combined into each mesh asset, and
		// send it over to the translator as a payload attribute so that it lays out every one of those prims the same
		// way. This must happen regardless of bGenerateCompatibleMaterials: Without it a single UV index can hold
		// different primvars over different parts of a combined mesh, which no material assignment can compensate for
		TMap<UInterchangeMeshFactoryNode*, TMap<FString, int32>> MeshFactoryNodeToPrimvarToUVIndex;
		MeshFactoryNodeToPrimvarToUVIndex.Reserve(MeshFactoryNodeToMeshNodes.Num());
		for (const TPair<UInterchangeMeshFactoryNode*, TArray<const UInterchangeMeshNode*>>& Pair : MeshFactoryNodeToMeshNodes)
		{
			UInterchangeMeshFactoryNode* MeshFactoryNode = Pair.Key;

			// Geometry caches only ever hold a single UV set (see GeometryCacheHelpers.cpp), which their vertex factory then
			// feeds to every UV index a material samples. Any primvar we assigned past UV0 would just be lost, and the
			// primvar-compatible materials we generate would end up sampling the UV0 data, thinking it was that primvar
			const int32 MaxNumUVSets = MeshFactoryNode->IsA<UInterchangeGeometryCacheFactoryNode>() ? 1 : USD_PREVIEW_SURFACE_MAX_UV_SETS;

			TMap<FString, int32> PrimvarToUVIndex = CombinePrimvarUVIndices(Pair.Value, MaxNumUVSets, MeshFactoryNode->GetDisplayLabel());
			for (const TPair<FString, int32>& PrimvarPair : PrimvarToUVIndex)
			{
				MeshFactoryNode->AddPayloadKeyInt32Attribute(
					USD::CombinedPrimvarUVIndexAttributePrefix + PrimvarPair.Key,
					PrimvarPair.Value
				);
			}

			MeshFactoryNodeToPrimvarToUVIndex.Add(MeshFactoryNode, MoveTemp(PrimvarToUVIndex));
		}

		// Do this first, so that the primvar-compatible materials we generate are copies of the two-sided materials when needed
		TwoSidedMaterialGenerator.CreateTwoSidedMaterials(*NodeContainer);

		if (!bGenerateCompatibleMaterials)
		{
			return;
		}

		// Build this map to prevent us from reparsing the same material in case multiple meshes are using them
		TMap<FString, FMaterialPrimvarInfo> MaterialFactoryNodeUidToInfo;

		for (const TPair<UInterchangeMeshFactoryNode*, TMap<FString, int32>>& Pair : MeshFactoryNodeToPrimvarToUVIndex)
		{
			GeneratePrimvarCompatibleMaterials(Pair.Value, Pair.Key, NodeContainer, MaterialFactoryNodeUidToInfo);
		}

		// Component material overrides must be compatible with the UV layout of the mesh asset that the component
		// actually ends up with, so look that layout up from the assigned mesh factory node
		for (UInterchangeMeshActorFactoryNode* MeshActorFactoryNode : MeshActorFactoryNodes)
		{
			TMap<FString, FString> MaterialDependencies;
			MeshActorFactoryNode->GetSlotMaterialDependencies(MaterialDependencies);
			if (MaterialDependencies.Num() == 0)
			{
				continue;
			}

			FString MeshFactoryNodeUid;
			MeshActorFactoryNode->GetCustomInstancedAssetFactoryNodeUid(MeshFactoryNodeUid);

			UInterchangeMeshFactoryNode* AssignedMeshFactoryNode = Cast<UInterchangeMeshFactoryNode>(
				NodeContainer->GetFactoryNode(MeshFactoryNodeUid)
			);
			if (!AssignedMeshFactoryNode)
			{
				continue;
			}

			if (const TMap<FString, int32>* PrimvarToUVIndex = MeshFactoryNodeToPrimvarToUVIndex.Find(AssignedMeshFactoryNode))
			{
				GeneratePrimvarCompatibleMaterials(*PrimvarToUVIndex, MeshActorFactoryNode, NodeContainer, MaterialFactoryNodeUidToInfo);
			}
		}
	}

#if WITH_EDITOR
	// Reads and edits material expressions, whose classes exist only with the editor
	class FUsdPrimvarBaker
	{
	public:

		FUsdPrimvarBaker(
			UStaticMesh* StaticMeshAsset,
			const UInterchangeBaseNodeContainer* NodeContainer,
			const UInterchangeFactoryBaseNode* FactoryNode
		)
			: NodeContainer{NodeContainer}
			, FactoryNode{FactoryNode}
			, StaticMeshAsset{StaticMeshAsset}
		{
		}

		template<typename T>
		struct TVertexInstanceAttributesRefGuard
		{
			TVertexInstanceAttributesRefGuard(TVertexInstanceAttributesRef<T>& InAttributesRef)
				: AttributesRef(InAttributesRef)
			{
				// store the original values
				StoredAttributes.Reserve(InAttributesRef.GetNumElements());
				for (int32 Index = 0; Index < InAttributesRef.GetNumElements(); ++Index)
				{
					StoredAttributes.Emplace(Index, AttributesRef.Get(Index));
				}
			}

			~TVertexInstanceAttributesRefGuard()
			{
				Reset();
			}

			/** Reset a TVertexInstanceAttributesRef to its previous state with its previous values */
			void Reset()
			{
				for (const TPair<FVertexInstanceID, T> Pair : StoredAttributes)
				{
					AttributesRef[Pair.Key] = Pair.Value;
				}
			}

		private:
			TVertexInstanceAttributesRef<T>& AttributesRef;
			TMap<FVertexInstanceID, T> StoredAttributes;
		};

		using FVertexInstanceAttributesNormalsRefGuard = TVertexInstanceAttributesRefGuard<FVector3f>;
		using FVertexInstanceAttributesVertexColorsRefGuard = TVertexInstanceAttributesRefGuard<FVector4f>;

		void Bake()
		{
			using namespace UE::Interchange;
			using namespace UE::Interchange::Materials;
			using namespace UE::Geometry;

			if (int32 NumberOfPrimvar; FactoryNode->GetInt32Attribute(USD::Primvar::Number, NumberOfPrimvar) && NumberOfPrimvar)
			{
				FMeshDescription MeshDescriptionPrimvar = CreateMeshDescription();

				if (UVChannel >= MAX_MESH_TEXTURE_COORDS_MD)
				{
					USD_LOG_USERWARNING(FText::Format(
						LOCTEXT(
							"NoRoomForPrimvarBakeUVSet",
							"Failed to bake primvars for mesh '{0}': The mesh already uses all {1} of its UV sets, so there is no room for the UV set the bake needs."
						),
						FText::FromString(StaticMeshAsset->GetPathName()),
						MAX_MESH_TEXTURE_COORDS_MD
					));

					return;
				}

				// DynamicMesh will hold the new UV set, at the end of the process we have to convert back to the MeshDescription, so it also has the new UV set
				FDynamicMesh3 DynamicMesh;

				FStaticMeshAttributes MeshAttributes(MeshDescriptionPrimvar);
				TVertexInstanceAttributesRef<FVector4f> VertexColors = MeshAttributes.GetVertexInstanceColors();
				TVertexInstanceAttributesRef<FVector3f> Normals = MeshAttributes.GetVertexInstanceNormals();

				// we have to safe guard the vertex colors and the normals because we're directly working on them when baking them
				// so we can restore them at the end
				// Because the Conversion goes like this:
				// 1. MeshDescriptionPrimvar alters its VertexColor/Normal attribute with the stored primvar
				// 2. Conversion to DynamicMesh
				// 3. Bake
				// 4. Converting back DynamicMesh to Original MeshDescription with now the newly added UV set
				// Note: the different conversion from/to DynamicMesh/MeshDescription doesn't preserve the primvars though since they are custom vertex instance attributes
				FVertexInstanceAttributesVertexColorsRefGuard VertexColorsGuard{ VertexColors };
				FVertexInstanceAttributesNormalsRefGuard NormalsGuard{ Normals };

				bool bConverted = false;
				for (int32 Index = 0; Index < NumberOfPrimvar; ++Index)
				{
					UMaterialExpressionTextureSample* TextureSampleExpression = GetMaterialExpressionTextureSample(Index);

					if (!TextureSampleExpression)
					{
						continue;
					}

					FString PrimvarName;
					bool bTangentSpace = false;
					FactoryNode->GetStringAttribute(USD::Primvar::Name + FString::FromInt(Index), PrimvarName);
					FactoryNode->GetBooleanAttribute(USD::Primvar::TangentSpace + FString::FromInt(Index), bTangentSpace);

					MeshDescriptionPrimvar.VertexInstanceAttributes().ForEach(
					[this, &PrimvarName, &VertexColors, &Normals, TextureSampleExpression, &MeshDescriptionPrimvar, &DynamicMesh, bTangentSpace, &bConverted]
					(const FName AttributeName, auto AttributesConstRef)
					{
						if (AttributeName != PrimvarName)
						{
							return;
						}

						if (!(AttributesConstRef.IsValid() && AttributesConstRef.GetNumElements() == VertexColors.GetNumElements()
							&& AttributesConstRef.GetNumElements() == Normals.GetNumElements()))
						{
							return;
						}

						// We put the primvar in the Color/Normal channel, that way during the conversion to a DynamicMesh it will also handle the
						// non-manifold case
						for (const int32 VertexInstanceID : MeshDescriptionPrimvar.VertexInstances().GetElementIDs())
						{
							auto VertexInstanceValue = AttributesConstRef.Get(VertexInstanceID);

							// underlying type of the Value in the AttributesConstRef
							using T = std::decay_t<decltype(VertexInstanceValue)>;

							if constexpr (std::is_same_v<T, bool> || std::is_same_v<T, int32> || std::is_same_v<T, float>)
							{
								// store the value inside a float to avoid the compile error: conversion from 'AttributeType' to 'T' requires a narrowing conversion
								const float VertexInstanceValueFloat = VertexInstanceValue;
								VertexColors.Set(VertexInstanceID, FVector4f{ VertexInstanceValueFloat, VertexInstanceValueFloat, VertexInstanceValueFloat, VertexInstanceValueFloat });
							}
							else if constexpr (std::is_same_v<T, FVector2f>)
							{
								VertexColors.Set(VertexInstanceID, FVector4f{ VertexInstanceValue, VertexInstanceValue });
							}
							else if constexpr (std::is_same_v<T, FVector3f> || std::is_same_v<T, FVector4f>)
							{
								bTangentSpace
									? Normals.Set(VertexInstanceID, VertexInstanceValue)
									: VertexColors.Set(VertexInstanceID, VertexInstanceValue);
							}
						}

						FMeshDescriptionToDynamicMesh Convert;
						Convert.Convert(&MeshDescriptionPrimvar, DynamicMesh);
						DynamicMesh.Attributes()->SetNumUVLayers(UVChannel + 1);
						FDynamicMeshUVOverlay* UVOVerlay = DynamicMesh.Attributes()->GetUVLayer(UVChannel);

						FPatchBasedMeshUVGenerator Generator;
						Generator.AutoComputeUVs(DynamicMesh, *UVOVerlay);

						const FDynamicMeshAABBTree3 DetailSpatial(&DynamicMesh);
						FMeshBakerDynamicMeshSampler DetailSampler(&DynamicMesh, &DetailSpatial);
						TSharedPtr<FMeshPropertyMapEvaluator> PropertyEval = MakeShared<FMeshPropertyMapEvaluator>();
						PropertyEval->Property = bTangentSpace ? EMeshPropertyMapType::Normal : EMeshPropertyMapType::VertexColor;

						constexpr int32 TextureSize = 1024;
						const FImageDimensions ImageDimensions(TextureSize, TextureSize);
						FMeshMapBaker Baker;
						Baker.SetCorrespondenceStrategy(FMeshBaseBaker::ECorrespondenceStrategy::Identity);
						Baker.SetTargetMesh(&DynamicMesh);
						Baker.SetDetailSampler(&DetailSampler);
						Baker.AddEvaluator(PropertyEval);
						Baker.SetTargetMeshUVLayer(UVChannel);
						Baker.SetDimensions(ImageDimensions);
						Baker.SetProjectionDistance(3.0f);
						Baker.SetSamplesPerPixel(1);
						Baker.SetFilter(FMeshMapBaker::EBakeFilterType::BSpline);
						Baker.SetGutterEnabled(true);
						Baker.SetGutterSize(4);
						Baker.SetTileSize(TextureSize);
						Baker.Bake();

						FTexture2DBuilder TextureBuilder;
						const FTexture2DBuilder::ETextureType TextureType = GetTextureType(TextureSampleExpression);

						TextureBuilder
							.InitializeAndReplaceExistingTexture(Cast<UTexture2D>(TextureSampleExpression->Texture.Get()), TextureType, ImageDimensions);
						TextureBuilder.Copy(*Baker.GetBakeResults(0)[0]);
						TextureBuilder.Commit();

						TextureSampleExpression->ConstCoordinate = UVChannel;

						MaterialExpressionTextureSamples.Add(TextureSampleExpression);
						bConverted = true;
					});
				}

				VertexColorsGuard.Reset();
				NormalsGuard.Reset();

				if (bConverted)
				{
					FDynamicMeshToMeshDescription Converter;
					// convert back to the mesh description so it's also adding the new UV set
					// though this conversion unfortunately doesn't preserve the primvars, do we need them after all that?
					Converter.Convert(&DynamicMesh, *StaticMeshAsset->GetPartial<FStaticMeshEditorData>().GetMeshDescription(0));

					// GetMeshDescription() hands out the cached mesh description, so without this the new UV set
					// would never make it back into the bulk data that gets saved and hashed into the DDC key.
					// The asset would then lose the UV set the baked textures are sampled with as soon as its
					// render data had to be rebuilt
					StaticMeshAsset->GetPartial<FStaticMeshEditorData>().CommitMeshDescription(0);

					// The factory points the lightmap UVs that the build can generate at the first free UV set, which is
					// the one we just took for the bake. Move them over to the next one like UStaticMesh::InsertUVChannel
					// does, or the build would write them over the UVs the baked textures are sampled with
					const int32 NextUVChannel = UVChannel + 1;
					if (NextUVChannel < MAX_MESH_TEXTURE_COORDS_MD)
					{
						FMeshBuildSettings& BuildSettings = StaticMeshAsset->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings;
						if (BuildSettings.DstLightmapIndex == UVChannel)
						{
							BuildSettings.DstLightmapIndex = NextUVChannel;
						}

						if (StaticMeshAsset->GetPartial<FStaticMeshEngineData>().GetLightMapCoordinateIndex() == UVChannel)
						{
							StaticMeshAsset->GetPartial<FStaticMeshEngineData>().SetLightMapCoordinateIndex(NextUVChannel);
						}
					}
				}
				UpdateMaterials();
			}
		}

	private:

		UMaterialExpressionTextureSample* GetMaterialExpressionTextureSample(int32 IndexPrimvar) const
		{
			using namespace UE::Interchange;
			using namespace UE::Interchange::Materials;

			UMaterialExpressionTextureSample* MaterialExpressionTextureSample = nullptr;

			FString ShaderNodeTextureSampleUID;
			FactoryNode->GetStringAttribute(USD::Primvar::ShaderNodeTextureSample + FString::FromInt(IndexPrimvar), ShaderNodeTextureSampleUID);
			if (UInterchangeMaterialExpressionFactoryNode* TextureSampleExpressionFactoryNode = Cast<UInterchangeMaterialExpressionFactoryNode>(NodeContainer->GetFactoryNode(ShaderNodeTextureSampleUID)))
			{
				if (FString ExpressionPath;
					TextureSampleExpressionFactoryNode->GetStringAttribute(Factory::Expression::Path.ToString(), ExpressionPath))
				{
					MaterialExpressionTextureSample = Cast<UMaterialExpressionTextureSample>(FSoftObjectPath{ExpressionPath}.TryLoad());
				}
			}

			return MaterialExpressionTextureSample;
		}

		/** Create a mesh description based on the one from the StaticMesh, the StaticMesh will now hold a new UV set */
		FMeshDescription CreateMeshDescription()
		{
			FMeshDescription* MeshDescription = StaticMeshAsset->GetPartial<FStaticMeshEditorData>().GetMeshDescription(0);
			FStaticMeshAttributes StaticMeshAttributes(*MeshDescription);

			// The UVs we generate for the bake are unrelated to any of the UV sets that came from the file, so
			// they always go into a brand new UV set of their own
			UVChannel = StaticMeshAttributes.GetVertexInstanceUVs().GetNumChannels();

			FMeshDescription MeshDescriptionPrimvar(*MeshDescription);
			return MeshDescriptionPrimvar;
		}

		void UpdateMaterials() const
		{
			TSet<UMaterial*> Materials;
			for (UMaterialExpressionTextureSample* TextureSampleExpression : MaterialExpressionTextureSamples)
			{
				Materials.FindOrAdd(TextureSampleExpression->Material);
				TextureSampleExpression->PostEditChange();
				TextureSampleExpression->Modify();
			}

			for (UMaterial* Material : Materials)
			{
				Material->PostEditChange();
				Material->ForceRecompileForRendering();
				Material->MarkPackageDirty();
			}
		}

		UE::Geometry::FTexture2DBuilder::ETextureType GetTextureType(UMaterialExpressionTextureSample* TextureSampleExpression)
		{
			using namespace UE::Geometry;
			switch (TextureSampleExpression->SamplerType)
			{
				case EMaterialSamplerType::SAMPLERTYPE_Color:
					return FTexture2DBuilder::ETextureType::Color;

				case EMaterialSamplerType::SAMPLERTYPE_Normal:
					return FTexture2DBuilder::ETextureType::NormalMap;

				default:
					return FTexture2DBuilder::ETextureType::ColorLinear;
			}
		}

	private:

		const UInterchangeBaseNodeContainer* NodeContainer;
		const UInterchangeFactoryBaseNode* FactoryNode;
		UStaticMesh* StaticMeshAsset;
		TArray<UMaterialExpressionTextureSample*> MaterialExpressionTextureSamples;
		int32 UVChannel = 0;
	};
#endif	  // WITH_EDITOR
#endif	  // USE_USD_SDK
}	 // namespace UE::InterchangeUsdPipeline::Private

UInterchangeUsdPipeline::UInterchangeUsdPipeline()
	: SubdivisionLevel(0)
	, bImportPseudoRoot(true)
	, bGeneratePrimvarCompatibleMaterials(true)
{
}

void UInterchangeUsdPipeline::ExecutePostFactoryPipeline(
	const UInterchangeBaseNodeContainer* BaseNodeContainer,
	const FString& NodeKey,
	UObject* CreatedAsset,
	bool bIsAReimport
)
{
#if USE_USD_SDK && WITH_EDITOR
	if (!BaseNodeContainer || !CreatedAsset)
	{
		return;
	}

	const UInterchangeFactoryBaseNode* FactoryNode = BaseNodeContainer->GetFactoryNode(NodeKey);
	if (!FactoryNode)
	{
		return;
	}

	if (UStaticMesh* StaticMeshAsset = Cast<UStaticMesh>(CreatedAsset))
	{
		if (ImportPrimvars != EInterchangeUsdPrimvar::Standard)
		{
			using namespace UE::InterchangeUsdPipeline::Private;
			FUsdPrimvarBaker Baker(StaticMeshAsset, BaseNodeContainer, FactoryNode);
			Baker.Bake();
		}
	}

	// Assign the right SVT asset to the corresponding SVT material expression
	if (USparseVolumeTexture* SparseVolumeAsset = Cast<USparseVolumeTexture>(CreatedAsset))
	{
		using namespace UE::Interchange::USD;
		using namespace UE::Interchange::Materials;

		TArray<UMaterialExpression*> MaterialExpressions;
		TSet<UMaterial*> Materials;
		TSet<FString> VolumePrimvars; // if one of the names is the same as the attribute in the ShaderNode then we'll assign the SVT asset

		int32 Number = 0;
		FactoryNode->GetInt32Attribute(Primvar::Number, Number);
		VolumePrimvars.Reserve(Number);
		for (int32 Index = 0; Index < Number; ++Index)
		{
			FString SVTSampleName;
			FactoryNode->GetStringAttribute(Primvar::ShaderNodeSparseVolumeTextureSample + FString::FromInt(Index), SVTSampleName);
			VolumePrimvars.Emplace(SVTSampleName);
		}

		using UMaterialExpressionSVTSample = UMaterialExpressionSparseVolumeTextureSampleParameter;

		BaseNodeContainer->BreakableIterateNodesOfType<UInterchangeShaderNode>(
			[BaseNodeContainer, SparseVolumeAsset, &MaterialExpressions, &VolumePrimvars](const FString&, UInterchangeShaderNode* ShaderNode)
			{
				if (FString SparseVolumeName; ShaderNode->GetStringAttribute(Primvar::ShaderNodeSparseVolumeTextureSample, SparseVolumeName))
				{
					if (VolumePrimvars.Contains(SparseVolumeName))
					{
						if (UInterchangeMaterialExpressionFactoryNode* MaterialExpressionFactoryNode =
							Cast<UInterchangeMaterialExpressionFactoryNode>(BaseNodeContainer->GetFactoryNode(UInterchangeFactoryBaseNode::BuildFactoryNodeUid(ShaderNode->GetUniqueID()))))
						{
							FString ExpressionPath;
							MaterialExpressionFactoryNode->GetStringAttribute(Factory::Expression::Path.ToString(), ExpressionPath);

							if (UMaterialExpressionSVTSample* SparseVolumeSample =
								Cast<UMaterialExpressionSVTSample>(FSoftObjectPath{ ExpressionPath }.TryLoad()))
							{
								SparseVolumeSample->SparseVolumeTexture = SparseVolumeAsset;
								MaterialExpressions.Emplace(SparseVolumeSample);
								return true;
							}
						}
					}
				}
				return false;
			});

		// Update materials and material expressions rendering
		for (UMaterialExpression* Expression : MaterialExpressions)
		{
			Materials.FindOrAdd(Expression->Material);
			Expression->PostEditChange();
			Expression->Modify();
		}

		for (UMaterial* Material : Materials)
		{
			Material->PostEditChange();
			Material->ForceRecompileForRendering();
			Material->MarkPackageDirty();
		}
	}
#endif	  // USE_USD_SDK && WITH_EDITOR
}

void UInterchangeUsdPipeline::AdjustSettingsForContext(const FInterchangePipelineContextParams& ContextParams)
{
	Super::AdjustSettingsForContext(ContextParams);

#if WITH_EDITOR
	static IConsoleVariable* MaxSubdivCvar = IConsoleManager::Get().FindConsoleVariable(TEXT("USD.Subdiv.MaxSubdivLevel"));
	const int32 MaxSubdivLevel = FMath::Max(MaxSubdivCvar ? MaxSubdivCvar->GetInt() : 6, 1);
	const FString MaxSubdivLevelString = LexToString(MaxSubdivLevel);

	if (FProperty* Property = StaticClass()->FindPropertyByName(GET_MEMBER_NAME_CHECKED(UInterchangeUsdPipeline, SubdivisionLevel)))
	{
		Property->SetMetaData(TEXT("UIMax"), *MaxSubdivLevelString);
		Property->SetMetaData(TEXT("ClampMax"), *MaxSubdivLevelString);
	}
#endif	  // WITH_EDITOR
}

void UInterchangeUsdPipeline::ExecutePipeline(
	UInterchangeBaseNodeContainer* NodeContainer,
	const TArray<UInterchangeSourceData*>& InSourceDatas,
	const FString& ContentBasePath
)
{
	using namespace UE::InterchangeUsdPipeline::Private;

	TRACE_CPUPROFILER_EVENT_SCOPE(UInterchangeUsdPipeline::ExecutePipeline)

	Super::ExecutePipeline(NodeContainer, InSourceDatas, ContentBasePath);

	if (!NodeContainer)
	{
		UE_LOGF(LogInterchangeUSDPipeline, Warning, "UInterchangeUSDPipeline: Cannot execute pre-import pipeline because NodeContrainer is null");
		return;
	}

	const UUsdProjectSettings* UsdProjectSettings = GetDefault<UUsdProjectSettings>();
	if (IInterchangeImportModule::Get().IsSubstrateEnabled() && UsdProjectSettings)
	{
		// Let's keep Vertex Color parent material for the moment (maybe we could instead set UseVertexColor in the parent material for Substrate?)
		TMap<FString, FString> OldToNewMaterial = {
			{UsdProjectSettings->ReferencePreviewSurfaceMaterial.ToString(), 						UsdProjectSettings->ReferenceSubstratePreviewSurfaceMaterial.ToString()},
			{UsdProjectSettings->ReferencePreviewSurfaceTranslucentMaterial.ToString(), 			UsdProjectSettings->ReferenceSubstratePreviewSurfaceMaterial.ToString()},
			{UsdProjectSettings->ReferencePreviewSurfaceTwoSidedMaterial.ToString(), 				UsdProjectSettings->ReferenceSubstratePreviewSurfaceMaterial.ToString()},
			{UsdProjectSettings->ReferencePreviewSurfaceTranslucentTwoSidedMaterial.ToString(), 	UsdProjectSettings->ReferenceSubstratePreviewSurfaceMaterial.ToString()},
			{UsdProjectSettings->ReferencePreviewSurfaceVTMaterial.ToString(), 						UsdProjectSettings->ReferenceSubstratePreviewSurfaceVTMaterial.ToString()},
			{UsdProjectSettings->ReferencePreviewSurfaceTwoSidedVTMaterial.ToString(), 				UsdProjectSettings->ReferenceSubstratePreviewSurfaceVTMaterial.ToString()},
			{UsdProjectSettings->ReferencePreviewSurfaceTranslucentVTMaterial.ToString(), 			UsdProjectSettings->ReferenceSubstratePreviewSurfaceVTMaterial.ToString()},
			{UsdProjectSettings->ReferencePreviewSurfaceTranslucentTwoSidedVTMaterial.ToString(), 	UsdProjectSettings->ReferenceSubstratePreviewSurfaceVTMaterial.ToString()},
		};

		NodeContainer->IterateNodesOfType<UInterchangeMaterialInstanceNode>(
			[NodeContainer, &OldToNewMaterial](const FString& NodeUID, UInterchangeMaterialInstanceNode* MaterialInstanceNode)
			{
				// We can have a parent material that comes from a ShaderGraphNode (for example a TwoSided instance created based on the ShaderGraph),
				// in that case it's not a UsdPreviewSurface
				bool bShaderGaphParent = false;
				MaterialInstanceNode->GetBooleanAttribute(UE::Interchange::USD::UsdMaterialInstanceFromShaderGraph, bShaderGaphParent);
				if (bShaderGaphParent)
				{
					return;
				}

				FString ParentPath;
				if (!MaterialInstanceNode->GetCustomParent(ParentPath))
				{
					return;
				}

				FString* NewParentPath = OldToNewMaterial.Find(ParentPath);
				if (!NewParentPath)
				{
					return;
				}

				const FString FactoryNodeUID = UInterchangeFactoryBaseNode::BuildFactoryNodeUid(NodeUID);
				if (UInterchangeMaterialInstanceFactoryNode* MaterialInstanceFactoryNode = Cast<UInterchangeMaterialInstanceFactoryNode>(NodeContainer->GetFactoryNode(FactoryNodeUID)))
				{
					MaterialInstanceFactoryNode->SetCustomParent(*NewParentPath);

					if (int32 Value; MaterialInstanceNode->GetInt32Attribute(UE::Interchange::USD::UsdReferenceMaterialProperties, Value))
					{
						EUsdReferenceMaterialProperties Properties = static_cast<EUsdReferenceMaterialProperties>(Value);

						if (EnumHasAnyFlags(Properties, EUsdReferenceMaterialProperties::Translucent))
						{
							MaterialInstanceFactoryNode->SetCustomBlendMode(EBlendMode::BLEND_TranslucentGreyTransmittance);
						}

						if (EnumHasAnyFlags(Properties, EUsdReferenceMaterialProperties::TwoSided))
						{
							MaterialInstanceFactoryNode->SetCustomTwoSided(true);
						}

						FString DisplacementTexture;
						float Displacement;
						if (MaterialInstanceNode->GetFloatAttribute(TEXT("Displacement"), Displacement) ||
							MaterialInstanceNode->GetTextureParameterValue(TEXT("DisplacementTexture"), DisplacementTexture))
						{
							MaterialInstanceFactoryNode->SetCustomEnableTessellation(true);
						}
					}
				}
			});
	}

#if USE_USD_SDK
	if (!NodeContainer)
	{
		return;
	}
	MoveCustomAttributesToMaterialFactoryNodes(*NodeContainer);

	ProcessVolumeNodes(*NodeContainer);

	if (!bImportPseudoRoot)
	{
		RemovePseudoRootFactoryNode(*NodeContainer);
	}

	ProcessMeshNodes(NodeContainer, bGeneratePrimvarCompatibleMaterials, ImportPrimvars, SubdivisionLevel);

	TransferBuildSettingsToFactoryNodes(*NodeContainer);
#endif	  // USE_USD_SDK
}

bool UInterchangeUsdPipeline::CanExecuteOnAnyThread(EInterchangePipelineTask PipelineTask)
{
	// TODO: Only the volume node material handling needs to be on the game thread. Maybe that can be split into
	// a separate USDGameThreadPipeline?
	return false;
}

#undef LOCTEXT_NAMESPACE
