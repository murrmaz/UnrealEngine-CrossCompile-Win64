// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Dataflow/MeshToSkeletalMeshTerminalNode.h"

#include "BoneWeights.h"
#include "DynamicMeshToMeshDescription.h"
#include "DynamicMesh/DynamicBoneAttribute.h"
#include "DynamicMesh/DynamicMeshAttributeSet.h"
#include "UDynamicMesh.h"
#include "SkeletalMeshAttributes.h"
#include "SkeletalMeshEngineData.h"

#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Misc/PackageName.h"

#include "Engine/SkeletalMesh.h"
#include "Animation/Skeleton.h"
#include "Engine/SkinnedAssetCommon.h"
#include "SkinnedMeshComponentScopes.h"

#include "Dataflow/DataflowMesh.h"

#if WITH_EDITOR
#include "LODUtilities.h"
#include "StaticToSkeletalMeshConverter.h"
#endif

#include "DynamicMeshToSkeleton.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(MeshToSkeletalMeshTerminalNode)

#define LOCTEXT_NAMESPACE "MeshToSkeletalMeshTerminalNode"

namespace UE::Dataflow
{

	void RegisterMeshToSkeletalMeshTerminalNode()
	{
		DATAFLOW_NODE_REGISTER_CREATION_FACTORY(FMeshToSkeletalMeshTerminalNode_v2);
		DATAFLOW_NODE_REGISTER_CREATION_FACTORY(FSkeletalMeshTerminalNode);

		// Deprecated
		DATAFLOW_NODE_REGISTER_CREATION_FACTORY(FMeshToSkeletalMeshTerminalNode);
	}

}

namespace MeshToSkeletalMeshAssetLocals
{
#if WITH_EDITOR
	// Helper to convert a mesh description to a skeletal mesh.
	// editor-only due to FStaticToSkeletalMeshConverter usage
	void MeshDescriptionToSkeletalMesh(
		FMeshDescription&& MeshDescription,
		FSkeletalMeshAttributes& Attributes,
		const TArray<TObjectPtr<UMaterialInterface>>& InMaterials,
		USkeletalMesh* OutSkeletalMesh,
		USkeleton* OutSkeleton)
	{
		// Copy bones to skeleton
		if (Attributes.GetNumBones() &&
			// Note FReferenceSkeletonModifier does not allow us to remove a root bone, so we can't clear an existing skeleton here; need to be passed a fresh/empty skeleton
			ensureMsgf(OutSkeleton->GetReferenceSkeleton().GetRefBoneInfo().IsEmpty(), TEXT("Expected an empty skeleton to fill, but skeleton already had bones")))
		{
			FReferenceSkeletonModifier Modifier(OutSkeleton);
			// For now, we assume the bone hierarchy is consistent and can construct a well-formed ref skeleton.
			FSkeletalMeshAttributesShared::FBoneNameAttributesConstRef BoneNames(Attributes.GetBoneNames());
			FSkeletalMeshAttributesShared::FBoneParentIndexAttributesConstRef BoneParents(Attributes.GetBoneParentIndices());
			FSkeletalMeshAttributesShared::FBonePoseAttributesConstRef BonePoses(Attributes.GetBonePoses());

			for (int32 BoneIndex = 0; BoneIndex < Attributes.GetNumBones(); BoneIndex++)
			{
				Modifier.Add(FMeshBoneInfo(BoneNames.Get(BoneIndex), BoneNames.Get(BoneIndex).ToString(), BoneParents.Get(BoneIndex)),
					BonePoses.Get(BoneIndex));
			}
		}

		// Set skeletal materials from InMaterials
		TArray<FSkeletalMaterial> SkeletalMaterials;
		for (int32 MatIndex = 0; MatIndex < InMaterials.Num(); ++MatIndex)
		{
			const FName SlotName = FName("Material", MatIndex);

			FSkeletalMaterial NewMaterial;
			NewMaterial.MaterialInterface = InMaterials.IsValidIndex(MatIndex) ? InMaterials[MatIndex] : nullptr;
			NewMaterial.MaterialSlotName = SlotName;
			NewMaterial.ImportedMaterialSlotName = SlotName;
			SkeletalMaterials.Add(NewMaterial);
		}

		TArray<FMeshDescription> MeshDescriptions;
		MeshDescriptions.Add(MoveTemp(MeshDescription));

		// Update the skeletal mesh from the description
		FStaticToSkeletalMeshConverter::FInitializationParams Parameters;
		Parameters.Materials = SkeletalMaterials;
		Parameters.bRecomputeNormals = false;
		Parameters.bRecomputeTangents = false;

		FStaticToSkeletalMeshConverter::InitializeSkeletalMeshFromMeshDescriptions(
			OutSkeletalMesh,
			MoveTemp(MeshDescriptions),
			OutSkeleton->GetReferenceSkeleton(),
			Parameters);

		OutSkeletalMesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(OutSkeleton);
		OutSkeleton->SetPreviewMesh(OutSkeletalMesh);
		OutSkeleton->RecreateBoneTree(OutSkeletalMesh);
	}

	bool CanReplaceSkeletonAsset(const USkeleton* SkeletonAsset, const USkeletalMesh* AllowedToReference)
	{
		IAssetRegistry& AssetRegistry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();

		TArray<FAssetIdentifier> Referencers;
		AssetRegistry.GetReferencers(SkeletonAsset->GetPackage()->GetFName(), Referencers);

		FName AllowedPackage = AllowedToReference ? AllowedToReference->GetPackage()->GetFName() : FName();

		for (const FAssetIdentifier& Referencer : Referencers)
		{
			TArray<FAssetData> Assets;
			AssetRegistry.GetAssetsByPackageName(Referencer.PackageName, Assets, false);

			// handle the no-assets-allowed case
			if (!AllowedToReference && !Assets.IsEmpty())
			{
				return false;
			}

			for (const FAssetData& Asset : Assets)
			{
				// if allowed to reference a specific skeletal mesh, return false if it's not that mesh
				if (!Asset.IsInstanceOf(USkeletalMesh::StaticClass()) || Asset.PackageName != AllowedPackage)
				{
					return false;
				}
			}
		}
		return true;
	}

	template<typename AssetType>
	AssetType* MakeAssetFromPath(TFunctionRef<void(const FString&)> LogErr, const FString& InAssetPath, bool& bUsingExisting, bool bMustOverwriteExisting = false, TFunctionRef<bool(UObject* Existing)> CanOverwiteExisting = [](UObject*) {return true;})
	{
		if (!FPackageName::IsValidObjectPath(InAssetPath))
		{
			LogErr(FString::Format(TEXT("Asset Path input is not a valid path : {0}"), { InAssetPath }));
			return nullptr;
		}
		const FString PackageName = FPackageName::ObjectPathToPackageName(InAssetPath);

		UPackage* Package = Cast<UPackage>(FindPackage(nullptr, *PackageName));
		if (Package == nullptr)
		{
			Package = CreatePackage(*PackageName);
		}
		if (Package == nullptr)
		{
			LogErr(FString::Format(TEXT("Failed to find or create package {0}"), { PackageName }));
			return nullptr;
		}

		const FName AssetName = FName(FPackageName::GetLongPackageAssetName(PackageName));
		UObject* ExistingObject = StaticFindObjectFastInternal( /*Class=*/ NULL, Package, AssetName, EFindObjectFlags::ExactClass);
		if (ExistingObject && !ExistingObject->GetClass()->IsChildOf<AssetType>())
		{
			LogErr(FString::Format(TEXT("Asset {0} already exists but is not a compatible type"), { InAssetPath }));
			return nullptr;
		}
		// It is an error if we are trying to replace an object of a different class
		TObjectPtr<AssetType> OutAsset = Cast<AssetType>(ExistingObject);
		if (ExistingObject && bMustOverwriteExisting)
		{
			if (!CanOverwiteExisting(ExistingObject))
			{
				LogErr(FString::Format(TEXT("Asset {0} already exists, and could not overwrite it"), { InAssetPath }));
				return nullptr;
			}
			// Overwrite is ok, create a fresh package for it
			Package = CreatePackage(*PackageName);
		}
		if (!OutAsset || bMustOverwriteExisting)
		{
			bUsingExisting = false;
			OutAsset = NewObject<AssetType>(Package, AssetType::StaticClass(), AssetName, RF_Public | RF_Standalone | RF_Transactional);
			if (!OutAsset)
			{
				LogErr(FString::Format(TEXT("Failed to create asset {0}"), { InAssetPath }));
				return nullptr;
			}
		}
		else
		{
			bUsingExisting = true;
		}

		// make sure the asset is set properly
		OutAsset->MarkPackageDirty();
		FAssetRegistryModule::AssetCreated(OutAsset.Get());
		return OutAsset;
	}

	// Converts a dataflow mesh to a mesh description whose bones and skin weights match RefSkeleton
	struct FSkeletalMeshDescriptionBuilder
	{
		/** Ref skeleton to build against, the mesh bones it is missing get appended to it */
		FReferenceSkeleton RefSkeleton;
		FMeshDescription MeshDescription;
		TArray<FSkeletalMaterial> Materials;

		/** True if an input material moved to another base slot index (reordered or removed materials) */
		bool bMaterialSlotsMoved = false;

		/** InBaseMaterials are the slots to keep, the input materials update them by index */
		FSkeletalMeshDescriptionBuilder(const FReferenceSkeleton& InRefSkeleton, const TArray<FSkeletalMaterial>& InBaseMaterials)
			: RefSkeleton(InRefSkeleton)
			, Materials(InBaseMaterials)
		{
		}

		/** Returns false if some skin weights reference bones that could not be mapped to the ref skeleton */
		[[nodiscard]] bool Build(const UE::Geometry::FDynamicMesh3& InMesh, const TArray<TObjectPtr<UMaterialInterface>>& InMaterials)
		{
			const bool bNeedsBoneRemap = BuildRefSkeleton(*InMesh.Attributes());

			FSkeletalMeshAttributes Attributes(MeshDescription);
			Attributes.Register();

			FConversionToMeshDescriptionOptions ConversionOptions;
			FDynamicMeshToMeshDescription Converter(ConversionOptions);
			Converter.Convert(&InMesh, MeshDescription);

			if (bNeedsBoneRemap)
			{
				if (!RemapSkinWeights())
				{
					return false;
				}
				RebuildMeshDescriptionBones();
			}

			BuildMaterials(InMaterials);
			return true;
		}

	private:
		TArray<int32> MeshToSkeletonBoneMapping;

		// Skin weights index into the mesh bones, while the skeletal mesh build reads them as ref skeleton indices
		bool BuildRefSkeleton(const UE::Geometry::FDynamicMeshAttributeSet& DynAttributes)
		{
			const int32 NumMeshBones = DynAttributes.GetNumBones();
			MeshToSkeletonBoneMapping.Init(INDEX_NONE, NumMeshBones);

			bool bNeedsBoneRemap = false;
			FReferenceSkeletonModifier Modifier(RefSkeleton, /* Skeleton */ nullptr);
			const UE::Geometry::FDynamicMeshBoneNameAttribute* BoneNames = DynAttributes.GetBoneNames();
			const UE::Geometry::FDynamicMeshBoneParentIndexAttribute* BoneParents = DynAttributes.GetBoneParentIndices();
			const UE::Geometry::FDynamicMeshBonePoseAttribute* BonePoses = DynAttributes.GetBonePoses();

			// Assuming that the bones are in order (from parent to children)
			for (int32 MeshBoneIndex = 0; MeshBoneIndex < NumMeshBones; MeshBoneIndex++)
			{
				const FName BoneName = BoneNames->GetValue(MeshBoneIndex);
				int32 SkeletonBoneIndex = Modifier.FindBoneIndex(BoneName);
				if (SkeletonBoneIndex == INDEX_NONE)
				{
					const int32 MeshBoneParent = BoneParents->GetValue(MeshBoneIndex);
					const int32 SkeletonBoneParent = MeshToSkeletonBoneMapping.IsValidIndex(MeshBoneParent) ?
						MeshToSkeletonBoneMapping[MeshBoneParent] : INDEX_NONE;
					if (SkeletonBoneParent != INDEX_NONE)
					{
						const FTransform BonePose = BonePoses->GetValue(MeshBoneIndex);
						Modifier.Add(FMeshBoneInfo(BoneName, BoneName.ToString(), SkeletonBoneParent), BonePose);
						SkeletonBoneIndex = Modifier.FindBoneIndex(BoneName);
					}
				}
				MeshToSkeletonBoneMapping[MeshBoneIndex] = SkeletonBoneIndex;
				bNeedsBoneRemap |= (SkeletonBoneIndex != MeshBoneIndex);
			}
			bNeedsBoneRemap |= (NumMeshBones != Modifier.GetReferenceSkeleton().GetRawBoneNum());
			return bNeedsBoneRemap;
		}

		bool RemapSkinWeights()
		{
			FSkeletalMeshAttributes Attributes(MeshDescription);
			UE::AnimationCore::FBoneWeightsSettings RemapSettings;
			RemapSettings.SetNormalizeType(UE::AnimationCore::EBoneWeightNormalizeType::None);
			TArray<UE::AnimationCore::FBoneWeight, TInlineAllocator<UE::AnimationCore::MaxInlineBoneWeightCount>> RemappedWeights;

			for (const FName ProfileName : Attributes.GetSkinWeightProfileNames())
			{
				FSkinWeightsVertexAttributesRef VertexSkinWeights = Attributes.GetVertexSkinWeights(ProfileName);
				for (const FVertexID VertexID : MeshDescription.Vertices().GetElementIDs())
				{
					RemappedWeights.Reset();
					for (const UE::AnimationCore::FBoneWeight BoneWeight : VertexSkinWeights.Get(VertexID))
					{
						const int32 SkeletonBoneIndex = MeshToSkeletonBoneMapping.IsValidIndex(BoneWeight.GetBoneIndex()) ?
							MeshToSkeletonBoneMapping[BoneWeight.GetBoneIndex()] : INDEX_NONE;
						if (SkeletonBoneIndex == INDEX_NONE)
						{
							return false;
						}
						RemappedWeights.Emplace(static_cast<FBoneIndexType>(SkeletonBoneIndex), BoneWeight.GetRawWeight());
					}
					VertexSkinWeights.Set(VertexID, RemappedWeights, RemapSettings);
				}
			}
			return true;
		}

		// Keep the stored mesh description bones consistent with the remapped weights
		void RebuildMeshDescriptionBones()
		{
			FSkeletalMeshAttributes Attributes(MeshDescription);
			Attributes.Bones().Reset(RefSkeleton.GetRawBoneNum());
			FSkeletalMeshAttributes::FBoneNameAttributesRef MeshDescBoneNames = Attributes.GetBoneNames();
			FSkeletalMeshAttributes::FBoneParentIndexAttributesRef MeshDescBoneParentIndices = Attributes.GetBoneParentIndices();
			FSkeletalMeshAttributes::FBonePoseAttributesRef MeshDescBonePoses = Attributes.GetBonePoses();
			for (int32 BoneIndex = 0; BoneIndex < RefSkeleton.GetRawBoneNum(); ++BoneIndex)
			{
				const FBoneID BoneID = Attributes.CreateBone();
				MeshDescBoneNames.Set(BoneID, RefSkeleton.GetRawRefBoneInfo()[BoneIndex].Name);
				MeshDescBoneParentIndices.Set(BoneID, RefSkeleton.GetRawRefBoneInfo()[BoneIndex].ParentIndex);
				MeshDescBonePoses.Set(BoneID, RefSkeleton.GetRawRefBonePose()[BoneIndex]);
			}
		}

		void BuildMaterials(const TArray<TObjectPtr<UMaterialInterface>>& InMaterials)
		{
			// Slots are matched by index, so a material found at another base index means the sections no longer line up
			const int32 NumMatchedSlots = FMath::Min(InMaterials.Num(), Materials.Num());
			for (int32 MatIndex = 0; MatIndex < NumMatchedSlots && !bMaterialSlotsMoved; ++MatIndex)
			{
				const UMaterialInterface* InMaterial = InMaterials[MatIndex];
				if (InMaterial && InMaterial != Materials[MatIndex].MaterialInterface)
				{
					bMaterialSlotsMoved = Materials.ContainsByPredicate([InMaterial](const FSkeletalMaterial& Material){ return Material.MaterialInterface == InMaterial; });
				}
			}

			for (int32 MatIndex = 0; MatIndex < InMaterials.Num(); ++MatIndex)
			{
				// Existing slots keep their names, which the other LODs and the material overrides rely on
				if (Materials.IsValidIndex(MatIndex))
				{
					if (InMaterials[MatIndex])
					{
						Materials[MatIndex].MaterialInterface = InMaterials[MatIndex];
					}
					continue;
				}

				FName SlotName = FName("Material", MatIndex);
				while (Materials.ContainsByPredicate([SlotName](const FSkeletalMaterial& Material){ return Material.MaterialSlotName == SlotName; }))
				{
					SlotName.SetNumber(SlotName.GetNumber() + 1);
				}

				FSkeletalMaterial NewMaterial;
				NewMaterial.MaterialInterface = InMaterials[MatIndex];
				NewMaterial.MaterialSlotName = SlotName;
				NewMaterial.ImportedMaterialSlotName = SlotName;
				Materials.Add(NewMaterial);
			}
			
			// Sections are resolved from the polygon group slot names (see InitializeSkeletalMeshFromMeshDescriptions)
			if (!Materials.IsEmpty())
			{
				FSkeletalMeshAttributes Attributes(MeshDescription);
				TPolygonGroupAttributesRef<FName> MaterialSlotNames = Attributes.GetPolygonGroupMaterialSlotNames();
				for (const FPolygonGroupID PolygonGroupID : MeshDescription.PolygonGroups().GetElementIDs())
				{
					const FName SlotName = MaterialSlotNames.Get(PolygonGroupID);
					const bool bHasValidSlotName = !SlotName.IsNone() && Materials.ContainsByPredicate([SlotName](const FSkeletalMaterial& Material)
					{
						return Material.MaterialSlotName == SlotName;
					});
					if (!bHasValidSlotName)
					{
						const int32 MaterialIndex = FMath::Clamp(PolygonGroupID.GetValue(), 0, Materials.Num() - 1);
						MaterialSlotNames.Set(PolygonGroupID, Materials[MaterialIndex].MaterialSlotName);
					}
				}
			}
		}
	};
#endif
}

void FMeshToSkeletalMeshTerminalNode::Evaluate(UE::Dataflow::FContext& Context) const
{
	// Asset is created and stored by the SetAssetValue
	// Evaluate only return an existing one or nullptr
	const FString& InAssetPath = GetValue(Context, &SkeletalMeshAssetPath);
	TObjectPtr<USkeletalMesh> OutSkeletalMesh = ::LoadObject<USkeletalMesh>(nullptr, InAssetPath);
	SetValue(Context, OutSkeletalMesh, &SkeletalMeshAsset);
	TObjectPtr<USkeleton> OutSkeleton = nullptr;
	if (OutSkeletalMesh)
	{
		OutSkeleton = OutSkeletalMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton();
	}
	SetValue(Context, OutSkeleton, &SkeletonAsset);
}

UClass* FMeshToSkeletalMeshTerminalNode::GetAssetClass() const
{
	return USkeletalMesh::StaticClass();
}

void FMeshToSkeletalMeshTerminalNode::SetAssetValue(TObjectPtr<UObject> Asset, UE::Dataflow::FContext& Context) const
{
	auto SetOutputsOnFailure = [this, &Context]()
	{
		TObjectPtr<USkeletalMesh> NullSkeletalMeshPtr = nullptr;
		TObjectPtr<USkeleton> NullSkeletonPtr = nullptr;
		SetValue(Context, NullSkeletalMeshPtr, &SkeletalMeshAsset);
		SetValue(Context, NullSkeletonPtr, &SkeletonAsset);
	};

#if WITH_EDITOR

	const FString& InAssetPath = GetValue(Context, &SkeletalMeshAssetPath);
	auto LogErr = [&Context, this](const FString& Msg) { Context.Error(Msg, this); };
	bool bUsingExistingSkeletalMesh = false;


	// validate that the mesh actually exists and has bones before trying to create/clear any assets
	TObjectPtr<const UDynamicMesh> InMesh = GetValue(Context, &Mesh);
	if (!InMesh)
	{
		Context.Error(LOCTEXT("MeshToSkeletalMeshNullMeshError", "MeshToSkeletalMeshTerminalNode: Null input mesh cannot be converted to a skeletal mesh."), this);
		SetOutputsOnFailure();
		return;
	}
	if (!InMesh->GetMeshRef().HasAttributes() || InMesh->GetMeshRef().Attributes()->GetNumBones() == 0)
	{
		Context.Error(LOCTEXT("MeshToSkeletalMeshBonelessMeshError", "MeshToSkeletalMeshTerminalNode: Cannot convert boneless mesh to a skeletal mesh."), this);
			SetOutputsOnFailure();
		return;
	}

	TObjectPtr<USkeletalMesh> OutSkeletalMesh = nullptr;
	if (!InAssetPath.IsEmpty())
	{
		// We try to re-use existing skeletal mesh assets when possible
		constexpr bool bMustReplaceExistingSkeletalMesh = false;
		OutSkeletalMesh = MeshToSkeletalMeshAssetLocals::MakeAssetFromPath<USkeletalMesh>(LogErr, InAssetPath, bUsingExistingSkeletalMesh, bMustReplaceExistingSkeletalMesh);
	}
	if (!OutSkeletalMesh)
	{
		// use the one passed as parameter
		OutSkeletalMesh = Asset ? Cast<USkeletalMesh>(Asset) : nullptr;
		if (OutSkeletalMesh)
		{
			bUsingExistingSkeletalMesh = true;
		}
	}
	if (!OutSkeletalMesh)
	{
		// check the outer ( case where Asset is a Dataflow Attachement )
		OutSkeletalMesh = Asset ? Cast<USkeletalMesh>(Asset->GetOuter()) : nullptr;
		if (OutSkeletalMesh)
		{
			bUsingExistingSkeletalMesh = true;
		}
	}
	if (!OutSkeletalMesh)
	{
		// Out of options
		Context.Error(LOCTEXT("MeshToSkeletalMeshInvalidSkeletalMesh", "Invalid destination Skeletal Mesh, check the asset path or if the asset bound to this dataflow is a skeletal mesh."), this);
		SetOutputsOnFailure();
		return;
	}

	// Note we try to create a fresh skeleton at the target asset path, rather than re-use an existing skeleton
	// because we have no guarantee about the skeleton topology being safe to re-use if it is referenced by other assets
	// and we don't want to solve a re-targeting problem here.
	// TODO: We could try to verify if the skeleton is compatible and re-use it in that case?
	TObjectPtr<USkeleton> OutSkeleton = nullptr;
	auto CanOverwriteSkeletonAsset = [OutSkeletalMesh](UObject* SkelObject) -> bool
	{
		if (USkeleton* TestSkeleton = Cast<USkeleton>(SkelObject))
		{
			return MeshToSkeletalMeshAssetLocals::CanReplaceSkeletonAsset(TestSkeleton, OutSkeletalMesh);
		}
		return false;
	};
	bool bUsingExistingSkeleton = false;

	const FString& InSkelAssetPath = GetValue(Context, &SkeletonAssetPath);
	if (!InSkelAssetPath.IsEmpty())
	{
		OutSkeleton = MeshToSkeletalMeshAssetLocals::MakeAssetFromPath<USkeleton>(LogErr, InSkelAssetPath, bUsingExistingSkeleton, true, CanOverwriteSkeletonAsset);
	}
	else if (!OutSkeleton)
	{
		const FString BaseName = InAssetPath.IsEmpty() ? OutSkeletalMesh->GetPathName() : InAssetPath;
		OutSkeleton = MeshToSkeletalMeshAssetLocals::MakeAssetFromPath<USkeleton>(LogErr, FString::Printf(TEXT("%s_Skeleton"), *BaseName), bUsingExistingSkeleton, true, CanOverwriteSkeletonAsset);
	}
	if (!OutSkeleton)
	{
		LogErr(TEXT("Failed to find or create a skeleton for the skeletal mesh"));
		// TODO: could we set a null skeleton here rather than failing?
		SetOutputsOnFailure();
		return;
	}

	const FDynamicMesh3& DynMesh = InMesh->GetMeshRef();
	const TArray<TObjectPtr<UMaterialInterface>>& InMaterials = GetValue(Context, &Materials);
	// convert the collection to a mesh description including skeletal mesh attributes
	FMeshDescription MeshDescription;

	FSkeletalMeshAttributes Attributes(MeshDescription);
	Attributes.Register();

	FConversionToMeshDescriptionOptions ConversionOptions;
	FDynamicMeshToMeshDescription Converter(ConversionOptions);
	Converter.Convert(&DynMesh, MeshDescription);

	TOptional<FScopedSkeletalMeshPostEditChange> ScopedPostEditChange;
	if (bUsingExistingSkeletalMesh)
	{
		ScopedPostEditChange.Emplace(OutSkeletalMesh);

		OutSkeletalMesh->Clear();
		// Make sure that we create non-transient assets
		OutSkeletalMesh->ClearFlags(RF_Transient);
	}

	MeshToSkeletalMeshAssetLocals::MeshDescriptionToSkeletalMesh(MoveTemp(MeshDescription), Attributes, InMaterials, OutSkeletalMesh, OutSkeleton);

	// finally set the skeletal mesh to the output
	SetValue(Context, OutSkeletalMesh, &SkeletalMeshAsset);
	SetValue(Context, OutSkeleton, &SkeletonAsset);

#else
	Context.Error(TEXT("Creation of skeletal mesh asset only supported in Editor"), this);
	SetOutputsOnFailure();
#endif
}

FMeshToSkeletalMeshTerminalNode::FMeshToSkeletalMeshTerminalNode(const UE::Dataflow::FNodeParameters& InParam, FGuid InGuid)
	: FDataflowTerminalNode(InParam, InGuid)
{
	RegisterInputConnection(&Mesh);
	RegisterInputConnection(&Materials);
	RegisterInputConnection(&SkeletalMeshAssetPath);
	RegisterInputConnection(&SkeletonAssetPath);
	RegisterOutputConnection(&SkeletalMeshAsset);
	RegisterOutputConnection(&SkeletonAsset);
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

FSkeletalMeshTerminalNode::FSkeletalMeshTerminalNode(const UE::Dataflow::FNodeParameters& InParam, FGuid InGuid)
	: FDataflowTerminalNode(InParam, InGuid)
{
	RegisterInputConnection(&Mesh);
	RegisterInputConnection(&AssetPath).SetCanHidePin(true).SetPinIsHidden(true);
	RegisterOutputConnection(&SkeletalMeshAsset);
}

void FSkeletalMeshTerminalNode::Evaluate(UE::Dataflow::FContext& Context) const
{
	// Asset is created and stored by the SetAssetValue
	// Evaluate returns this created asset
	const UE::Dataflow::FEngineContext* EngineContext = Context.AsType<UE::Dataflow::FEngineContext>();
	TObjectPtr<UObject> BoundAsset = EngineContext ? EngineContext->Owner : nullptr;

	const FString InAssetPath = GetAssetPath(GetValue(Context, &AssetPath), BoundAsset);
	TObjectPtr<USkeletalMesh> OutSkeletalMeshAsset = ::LoadObject<USkeletalMesh>(nullptr, InAssetPath);
	SetValue(Context, OutSkeletalMeshAsset, &SkeletalMeshAsset);
}

UClass* FSkeletalMeshTerminalNode::GetAssetClass() const
{
	return USkeletalMesh::StaticClass();
}

void FSkeletalMeshTerminalNode::SetAssetValue(TObjectPtr<UObject> Asset, UE::Dataflow::FContext& Context) const
{
	const TObjectPtr<USkeletalMesh> NullSkeletalMeshPtr = nullptr;

#if WITH_EDITOR
	const TObjectPtr<const UDataflowMesh> InMesh = GetValue(Context, &Mesh);
	if (!IsValid(InMesh) || !InMesh->GetDynamicMesh())
	{
		Context.Error(LOCTEXT("InvalidInputMesh", "Input dynamic mesh mesh is empty"), this);
		SetValue(Context, NullSkeletalMeshPtr, &SkeletalMeshAsset);
		return;
	}

	UObject* BoundAsset = UE::Dataflow::Private::FindBoundAsset(Asset);
	const FString InAssetPath = GetAssetPath(GetValue(Context, &AssetPath), BoundAsset);
	if (InAssetPath.IsEmpty())
	{
		Context.Error(FText::Format(
			LOCTEXT("InvalidPathAndBoundAsset", "Asset Path input is not a valid path and no SkeletalMesh asset is bound to this dataflow: path = {0}"),
			FText::FromString(InAssetPath)),
			this);
		SetValue(Context, NullSkeletalMeshPtr, &SkeletalMeshAsset);
		return;
	}

	UObject* OutAsset = GetOrCreateAsset(Context, InAssetPath, USkeletalMesh::StaticClass());
	TObjectPtr<USkeletalMesh> OutSkeletalMesh = Cast<USkeletalMesh>(OutAsset);
	if (!OutSkeletalMesh)
	{
		Context.Error(FText::Format(
			LOCTEXT("InvalidOutputAsset", "Failed to convert the new asset to a SkeletalMesh mesh: path = {0}"),
			FText::FromString(InAssetPath)),
			this);
		SetValue(Context, NullSkeletalMeshPtr, &SkeletalMeshAsset);
		return;
	}

	FSkeletalMeshEngineData& EngineData = OutSkeletalMesh->GetPartial<FSkeletalMeshEngineData>();
	USkeleton* Skeleton = EngineData.GetSkeleton();
	if (!Skeleton)
	{
		Context.Error(FText::Format(
			LOCTEXT("InvalidSkeleton", "The skeletal mesh asset does not have a valid skeleton : path = {0}"),
			FText::FromString(InAssetPath)),
			this);
		SetValue(Context, NullSkeletalMeshPtr, &SkeletalMeshAsset);
		return;
	}

	const bool bIsMeshCompatibleWithSkeleton = UE::Conversion::IsDynamicMeshCompatibleWithSkeleton(*InMesh->GetDynamicMesh(), *Skeleton, true);
	if (!bIsMeshCompatibleWithSkeleton)
	{
		Context.Error(FText::Format(
			LOCTEXT("IncompatibleMeshWithSkeleton", "The mesh is not compatible with the asset skeleton: path = {0}"),
			FText::FromString(InAssetPath)),
			this);
		SetValue(Context, NullSkeletalMeshPtr, &SkeletalMeshAsset);
		return;
	}

	constexpr int32 LODIndex = 0;
	const bool bCommitToLOD = bCommitToExistingLOD && OutSkeletalMesh->IsValidLODIndex(LODIndex) && OutSkeletalMesh->HasMeshDescription(LODIndex);

	// Build the mesh description before modifying the asset so that any failure leaves the asset untouched
	// When committing, start from the mesh ref skeleton so that the bone indices used by the other LODs and the clothing stay valid
	MeshToSkeletalMeshAssetLocals::FSkeletalMeshDescriptionBuilder Builder(
		bCommitToLOD ? OutSkeletalMesh->GetRefSkeleton() : Skeleton->GetReferenceSkeleton(),
		bCommitToLOD ? OutSkeletalMesh->GetMaterials() : TArray<FSkeletalMaterial>());
	if (!Builder.Build(*InMesh->GetDynamicMesh(), InMesh->GetMaterials()))
	{
		Context.Error(FText::Format(
			LOCTEXT("FailedToRemapSkinWeights", "Skin weights reference bones that could not be mapped to the skeleton: path = {0}"),
			FText::FromString(InAssetPath)),
			this);
		SetValue(Context, NullSkeletalMeshPtr, &SkeletalMeshAsset);
		return;
	}

	if (bCommitToLOD)
	{
		if (Builder.bMaterialSlotsMoved)
		{
			Context.Warning(FText::Format(
				LOCTEXT("MaterialSlotsMoved", "Input materials were reordered or removed relative to the existing material slots, sections and clothing may be mis-assigned: path = {0}"),
				FText::FromString(InAssetPath)),
				this);
		}

		FScopedSkeletalMeshPostEditChange ScopedPostEditChange(OutSkeletalMesh);

		OutSkeletalMesh->SetFlags(RF_Transactional);
		OutSkeletalMesh->Modify();
		OutSkeletalMesh->ModifyMeshDescription(LODIndex);

		OutSkeletalMesh->SetRefSkeleton(Builder.RefSkeleton);
		OutSkeletalMesh->CalculateInvRefMatrices();
		OutSkeletalMesh->SetMaterials(Builder.Materials);

		OutSkeletalMesh->CreateMeshDescription(LODIndex, MoveTemp(Builder.MeshDescription));
		OutSkeletalMesh->CommitMeshDescription(LODIndex);
		FLODUtilities::UpdateLODInfoVertexAttributes(OutSkeletalMesh, LODIndex, LODIndex, false);

		SetValue(Context, OutSkeletalMesh, &SkeletalMeshAsset);
		return;
	}

	FScopedSkeletalMeshPostEditChange ScopedPostEditChange(OutSkeletalMesh);
	OutSkeletalMesh->Clear();
	OutSkeletalMesh->ClearFlags(RF_Transient);

	// set back a few things since Clear is quite thorough :)
	EngineData.SetSkeleton(Skeleton);
	OutSkeletalMesh->SetRefSkeleton(Builder.RefSkeleton);

	TArray<FMeshDescription> MeshDescriptions;
	MeshDescriptions.Add(MoveTemp(Builder.MeshDescription));

	// Update the skeletal mesh from the description
	FStaticToSkeletalMeshConverter::FInitializationParams Parameters;
	Parameters.Materials = Builder.Materials;
	Parameters.bRecomputeNormals = false;
	Parameters.bRecomputeTangents = false;
	Parameters.bBuildImportedModel = false;

	FStaticToSkeletalMeshConverter::InitializeSkeletalMeshFromMeshDescriptions(
		OutSkeletalMesh,
		MoveTemp(MeshDescriptions),
		OutSkeletalMesh->GetRefSkeleton(),
		Parameters);

	SetValue(Context, OutSkeletalMesh, &SkeletalMeshAsset);
#else
	Context.Error(TEXT("Creation of skeletal mesh asset only supported in Editor"), this);
	SetValue(Context, NullSkeletalMeshPtr, &SkeletalMeshAsset);
#endif

}


/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// FMeshToSkeletalMeshTerminalNode_v2

FMeshToSkeletalMeshTerminalNode_v2::FMeshToSkeletalMeshTerminalNode_v2(const UE::Dataflow::FNodeParameters& InParam, FGuid InGuid)
	: FDataflowTerminalNode(InParam, InGuid)
{
	RegisterInputConnection(&Mesh);
	RegisterInputConnection(&SkeletalMeshAssetPath);
	RegisterInputConnection(&SkeletonAssetPath);
	RegisterOutputConnection(&SkeletalMeshAsset);
	RegisterOutputConnection(&SkeletonAsset);
}

void FMeshToSkeletalMeshTerminalNode_v2::Evaluate(UE::Dataflow::FContext& Context) const
{
	// Asset is created and stored by the SetAssetValue
	// Evaluate only return an existing one or nullptr
	const FString& InAssetPath = GetValue(Context, &SkeletalMeshAssetPath);
	TObjectPtr<USkeletalMesh> OutSkeletalMesh = ::LoadObject<USkeletalMesh>(nullptr, InAssetPath);
	SetValue(Context, OutSkeletalMesh, &SkeletalMeshAsset);
	TObjectPtr<USkeleton> OutSkeleton = nullptr;
	if (OutSkeletalMesh)
	{
		OutSkeleton = OutSkeletalMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton();
	}
	SetValue(Context, OutSkeleton, &SkeletonAsset);
}

UClass* FMeshToSkeletalMeshTerminalNode_v2::GetAssetClass() const
{
	return USkeletalMesh::StaticClass();
}

void FMeshToSkeletalMeshTerminalNode_v2::SetAssetValue(TObjectPtr<UObject> Asset, UE::Dataflow::FContext& Context) const
{
	auto SetOutputsOnFailure = [this, &Context]()
	{
		TObjectPtr<USkeletalMesh> NullSkeletalMeshPtr = nullptr;
		TObjectPtr<USkeleton> NullSkeletonPtr = nullptr;
		SetValue(Context, NullSkeletalMeshPtr, &SkeletalMeshAsset);
		SetValue(Context, NullSkeletonPtr, &SkeletonAsset);
	};

#if WITH_EDITOR

	const FString& InAssetPath = GetValue(Context, &SkeletalMeshAssetPath);
	auto LogErr = [&Context, this](const FString& Msg) { Context.Error(Msg, this); };
	bool bUsingExistingSkeletalMesh = false;

	// validate that the mesh actually exists and has bones before trying to create/clear any assets
	const TObjectPtr<const UDataflowMesh> InMesh = GetValue(Context, &Mesh);
	if (!IsValid(InMesh) || !InMesh->GetDynamicMesh())
	{
		Context.Error(LOCTEXT("MeshToSkeletalMeshV2NullMeshError", "MeshToSkeletalMeshTerminal: Null input mesh cannot be converted to a skeletal mesh."), this);
		SetOutputsOnFailure();
		return;
	}
	const FDynamicMesh3& DynMesh = InMesh->GetDynamicMeshRef();
	if (!DynMesh.HasAttributes() || DynMesh.Attributes()->GetNumBones() == 0)
	{
		Context.Error(LOCTEXT("MeshToSkeletalMeshV2BonelessMeshError", "MeshToSkeletalMeshTerminal: Cannot convert boneless mesh to a skeletal mesh."), this);
		SetOutputsOnFailure();
		return;
	}

	TObjectPtr<USkeletalMesh> OutSkeletalMesh = nullptr;
	if (!InAssetPath.IsEmpty())
	{
		// We try to re-use existing skeletal mesh assets when possible
		constexpr bool bMustReplaceExistingSkeletalMesh = false;
		OutSkeletalMesh = MeshToSkeletalMeshAssetLocals::MakeAssetFromPath<USkeletalMesh>(LogErr, InAssetPath, bUsingExistingSkeletalMesh, bMustReplaceExistingSkeletalMesh);
	}
	if (!OutSkeletalMesh)
	{
		// use the one passed as parameter
		OutSkeletalMesh = Asset ? Cast<USkeletalMesh>(Asset) : nullptr;
		if (OutSkeletalMesh)
		{
			bUsingExistingSkeletalMesh = true;
		}
	}
	if (!OutSkeletalMesh)
	{
		// check the outer ( case where Asset is a Dataflow Attachement )
		OutSkeletalMesh = Asset ? Cast<USkeletalMesh>(Asset->GetOuter()) : nullptr;
		if (OutSkeletalMesh)
		{
			bUsingExistingSkeletalMesh = true;
		}
	}
	if (!OutSkeletalMesh)
	{
		// Out of options
		Context.Error(LOCTEXT("MeshToSkeletalMeshV2InvalidSkeletalMesh", "Invalid destination Skeletal Mesh, check the asset path or if the asset bound to this dataflow is a skeletal mesh."), this);
		SetOutputsOnFailure();
		return;
	}

	// Note we try to create a fresh skeleton at the target asset path, rather than re-use an existing skeleton
	// because we have no guarantee about the skeleton topology being safe to re-use if it is referenced by other assets
	// and we don't want to solve a re-targeting problem here.
	TObjectPtr<USkeleton> OutSkeleton = nullptr;
	auto CanOverwriteSkeletonAsset = [OutSkeletalMesh](UObject* SkelObject) -> bool
	{
		if (USkeleton* TestSkeleton = Cast<USkeleton>(SkelObject))
		{
			return MeshToSkeletalMeshAssetLocals::CanReplaceSkeletonAsset(TestSkeleton, OutSkeletalMesh);
		}
		return false;
	};
	bool bUsingExistingSkeleton = false;

	const FString& InSkelAssetPath = GetValue(Context, &SkeletonAssetPath);
	if (!InSkelAssetPath.IsEmpty())
	{
		OutSkeleton = MeshToSkeletalMeshAssetLocals::MakeAssetFromPath<USkeleton>(LogErr, InSkelAssetPath, bUsingExistingSkeleton, true, CanOverwriteSkeletonAsset);
	}
	else
	{
		const FString BaseName = InAssetPath.IsEmpty() ? OutSkeletalMesh->GetPathName() : InAssetPath;
		OutSkeleton = MeshToSkeletalMeshAssetLocals::MakeAssetFromPath<USkeleton>(LogErr, FString::Printf(TEXT("%s_Skeleton"), *BaseName), bUsingExistingSkeleton, true, CanOverwriteSkeletonAsset);
	}
	if (!OutSkeleton)
	{
		LogErr(TEXT("Failed to find or create a skeleton for the skeletal mesh"));
		SetOutputsOnFailure();
		return;
	}

	// Materials travel with the DataflowMesh (no separate input pin).
	const TArray<TObjectPtr<UMaterialInterface>>& InMaterials = InMesh->GetMaterials();

	// convert the dynamic mesh to a mesh description including skeletal mesh attributes
	FMeshDescription MeshDescription;
	FSkeletalMeshAttributes Attributes(MeshDescription);
	Attributes.Register();

	FConversionToMeshDescriptionOptions ConversionOptions;
	FDynamicMeshToMeshDescription Converter(ConversionOptions);
	Converter.Convert(&DynMesh, MeshDescription);

	TOptional<FScopedSkeletalMeshPostEditChange> ScopedPostEditChange;
	if (bUsingExistingSkeletalMesh)
	{
		ScopedPostEditChange.Emplace(OutSkeletalMesh);

		OutSkeletalMesh->Clear();
		// Make sure that we create non-transient assets
		OutSkeletalMesh->ClearFlags(RF_Transient);
	}

	MeshToSkeletalMeshAssetLocals::MeshDescriptionToSkeletalMesh(MoveTemp(MeshDescription), Attributes, InMaterials, OutSkeletalMesh, OutSkeleton);

	// finally set the skeletal mesh to the output
	SetValue(Context, OutSkeletalMesh, &SkeletalMeshAsset);
	SetValue(Context, OutSkeleton, &SkeletonAsset);

#else
	Context.Error(TEXT("Creation of skeletal mesh asset only supported in Editor"), this);
	SetOutputsOnFailure();
#endif
}

#undef LOCTEXT_NAMESPACE

