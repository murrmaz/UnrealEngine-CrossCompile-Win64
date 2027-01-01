// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SkeletalMeshEngineData.h"

#include "Animation/AnimInstance.h"
#include "Animation/MeshDeformer.h"
#include "Animation/MeshDeformerCollection.h"
#include "Animation/MorphTarget.h"
#include "Animation/NodeMappingContainer.h"
#include "Animation/Skeleton.h"
#include "AnimationRuntime.h"
#include "ClothingAssetBase.h"
#include "Engine/Blueprint.h"
#include "Engine/SkeletalMeshSocket.h"
#include "Engine/SkinnedAssetAsyncCompileUtils.h"
#include "Engine/SkinnedAssetCommon.h"
#include "PhysicsEngine/BodySetup.h"
#include "PhysicsEngine/PhysicsAsset.h"
#include "Rendering/SkeletalMeshRenderData.h"

#if WITH_EDITOR
#include "ScopedTransaction.h"
#endif

#if WITH_EDITORONLY_DATA
#include "EditorFramework/AssetImportData.h"
#include "EditorFramework/ThumbnailInfo.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(SkeletalMeshEngineData)

#define LOCTEXT_NAMESPACE "SkeletalMesh"

FSkeletalMeshEngineData::~FSkeletalMeshEngineData() = default;

USkeleton* FSkeletalMeshEngineData::GetSkeleton()
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::Skeleton);
	return Skeleton;
}

const USkeleton* FSkeletalMeshEngineData::GetSkeleton() const
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::Skeleton, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
	return Skeleton;
}

void FSkeletalMeshEngineData::SetSkeleton(USkeleton* InSkeleton)
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::Skeleton);
	Skeleton = InSkeleton;
}

FName FSkeletalMeshEngineData::GetSkeletonMemberName()
{
	return GET_MEMBER_NAME_CHECKED(FSkeletalMeshEngineData, Skeleton);
}

UPhysicsAsset* FSkeletalMeshEngineData::GetPhysicsAsset() const
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::PhysicsAsset);
	return PhysicsAsset;
}

void FSkeletalMeshEngineData::SetPhysicsAsset(UPhysicsAsset* InPhysicsAsset)
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::PhysicsAsset);
	PhysicsAsset = InPhysicsAsset;
}

FName FSkeletalMeshEngineData::GetPhysicsAssetMemberName()
{
	return GET_MEMBER_NAME_CHECKED(FSkeletalMeshEngineData, PhysicsAsset);
}

UPhysicsAsset* FSkeletalMeshEngineData::GetShadowPhysicsAsset() const
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::ShadowPhysicsAsset);
	return ShadowPhysicsAsset;
}

void FSkeletalMeshEngineData::SetShadowPhysicsAsset(UPhysicsAsset* InShadowPhysicsAsset)
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::ShadowPhysicsAsset);
	ShadowPhysicsAsset = InShadowPhysicsAsset;
}

FName FSkeletalMeshEngineData::GetShadowPhysicsAssetMemberName()
{
	return GET_MEMBER_NAME_CHECKED(FSkeletalMeshEngineData, ShadowPhysicsAsset);
}

bool FSkeletalMeshEngineData::GetEnablePerPolyCollision() const
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::EnablePerPolyCollision, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
	return bEnablePerPolyCollision;
}

void FSkeletalMeshEngineData::SetEnablePerPolyCollision(bool bInEnablePerPolyCollision)
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::EnablePerPolyCollision);
	bEnablePerPolyCollision = bInEnablePerPolyCollision;
}

FName FSkeletalMeshEngineData::GetEnablePerPolyCollisionMemberName()
{
	return GET_MEMBER_NAME_CHECKED(FSkeletalMeshEngineData, bEnablePerPolyCollision);
}

UBodySetup* FSkeletalMeshEngineData::GetBodySetup() const
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::BodySetup);
	return BodySetup;
}

void FSkeletalMeshEngineData::SetBodySetup(UBodySetup* InBodySetup)
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::BodySetup);
	BodySetup = InBodySetup;
}

FName FSkeletalMeshEngineData::GetBodySetupMemberName()
{
	return GET_MEMBER_NAME_CHECKED(FSkeletalMeshEngineData, BodySetup);
}

void FSkeletalMeshEngineData::CreateBodySetup()
{
	if (GetBodySetup() == nullptr)
	{
		UBodySetup* NewBodySetup = NewObject<UBodySetup>(&GetOwner());
		NewBodySetup->bSharedCookedData = true;
		NewBodySetup->AddToCluster(&GetOwner());
		SetBodySetup(NewBodySetup);
	}
}

#if WITH_EDITOR
void FSkeletalMeshEngineData::BuildPhysicsData()
{
	CreateBodySetup();
	UBodySetup* LocalBodySetup = GetBodySetup();
	LocalBodySetup->CookedFormatData.FlushData();	//we need to force a re-cook because we're essentially re-creating the bodysetup so that it swaps whether or not it has a trimesh
	LocalBodySetup->InvalidatePhysicsData();
	LocalBodySetup->CreatePhysicsMeshes();
}
#endif

bool FSkeletalMeshEngineData::GetAlwaysAnimateHiddenBones() const
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::AlwaysAnimateHiddenBones, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
	return bAlwaysAnimateHiddenBones;
}

void FSkeletalMeshEngineData::SetAlwaysAnimateHiddenBones(bool bInAlwaysAnimateHiddenBones)
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::AlwaysAnimateHiddenBones);
	bAlwaysAnimateHiddenBones = bInAlwaysAnimateHiddenBones;
}

TArray<TObjectPtr<UNodeMappingContainer>>& FSkeletalMeshEngineData::GetNodeMappingData()
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::NodeMappingData);
	return NodeMappingData;
}

const TArray<UNodeMappingContainer*>& FSkeletalMeshEngineData::GetNodeMappingData() const
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::NodeMappingData, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
	return NodeMappingData;
}

void FSkeletalMeshEngineData::SetNodeMappingData(const TArray<UNodeMappingContainer*>& InNodeMappingData)
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::NodeMappingData);
	NodeMappingData = InNodeMappingData;
}

FName FSkeletalMeshEngineData::GetNodeMappingDataMemberName()
{
	return GET_MEMBER_NAME_CHECKED(FSkeletalMeshEngineData, NodeMappingData);
}

UNodeMappingContainer* FSkeletalMeshEngineData::GetNodeMappingContainer(UBlueprint* SourceAsset) const
{
	const TArray<UNodeMappingContainer*>& LocalNodeMappingData = GetNodeMappingData();
	for (int32 Index = 0; Index < LocalNodeMappingData.Num(); ++Index)
	{
		UNodeMappingContainer* Iter = LocalNodeMappingData[Index];
		if (Iter && Iter->GetSourceAssetSoftObjectPtr() == TSoftObjectPtr<UObject>(SourceAsset))
		{
			return Iter;
		}
	}

	return nullptr;
}

TSubclassOf<UAnimInstance> FSkeletalMeshEngineData::GetPostProcessAnimBlueprint() const
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::PostProcessAnimBlueprint, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
	return PostProcessAnimBlueprint;
}

void FSkeletalMeshEngineData::SetPostProcessAnimBlueprint(TSubclassOf<UAnimInstance> InPostProcessAnimBlueprint)
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::PostProcessAnimBlueprint);
	PostProcessAnimBlueprint = InPostProcessAnimBlueprint;
}

FName FSkeletalMeshEngineData::GetPostProcessAnimBlueprintMemberName()
{
	return GET_MEMBER_NAME_CHECKED(FSkeletalMeshEngineData, PostProcessAnimBlueprint);
}

int32 FSkeletalMeshEngineData::GetPostProcessAnimGraphLODThreshold() const
{
	return PostProcessAnimBPLODThreshold;
}

void FSkeletalMeshEngineData::SetPostProcessAnimGraphLODThreshold(int32 LODThreshold)
{
	PostProcessAnimBPLODThreshold = LODThreshold;
}

bool FSkeletalMeshEngineData::ShouldEvaluatePostProcessAnimGraph(int32 LODLevel) const
{
	return ((PostProcessAnimBPLODThreshold == INDEX_NONE) || (LODLevel <= PostProcessAnimBPLODThreshold));
}

UMeshDeformer* FSkeletalMeshEngineData::GetDefaultMeshDeformer() const
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::DefaultMeshDeformer, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
	return DefaultMeshDeformer;
}

void FSkeletalMeshEngineData::SetDefaultMeshDeformer(UMeshDeformer* InMeshDeformer)
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::DefaultMeshDeformer, ESkinnedAssetAsyncPropertyLockType::WriteOnly);
	DefaultMeshDeformer = InMeshDeformer;
}

UMeshDeformerCollection* FSkeletalMeshEngineData::GetTargetMeshDeformers() const
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::TargetMeshDeformers, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
	return TargetMeshDeformers;
}

void FSkeletalMeshEngineData::SetTargetMeshDeformers(UMeshDeformerCollection* InMeshDeformerCollection)
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::TargetMeshDeformers, ESkinnedAssetAsyncPropertyLockType::WriteOnly);
	TargetMeshDeformers = InMeshDeformerCollection;
}

#if WITH_EDITOR
void FSkeletalMeshEngineData::AddSocket(USkeletalMeshSocket* InSocket, bool bAddToSkeleton /*= false*/)
{
	if (!InSocket)
	{
		return;
	}

	// The socket needs to be owned already by this skeletal mesh.
	USkeletalMesh& Mesh = GetOwner();
	if (InSocket->GetOuter() != &Mesh)
	{
		UE_LOGF(LogSkeletalMesh, Error, "Failed to add socket as the socket its outer should be %ls but is %ls.", *Mesh.GetFullName(), *InSocket->GetOuter()->GetFullName());
		return;
	}

	// If the socket was freshly created, which by default doesn't have a name, assign a default name to it now.
	FName WantedSocketName;
	if (InSocket->SocketName.IsNone())
	{
		static const FName BaseSocketName("Socket");

		int32 TestNumber = 0;
		do
		{
			WantedSocketName = FName(BaseSocketName, TestNumber++);
		} while (FindSocket(WantedSocketName) != nullptr);
	}
	else
	{
		// Make sure it's unique across all known sockets.
		const FString SocketNameString = InSocket->SocketName.ToString();
		const FString TrimmedNameString = SocketNameString.TrimStartAndEnd();
		WantedSocketName = FName(*TrimmedNameString);
		if (Sockets.ContainsByPredicate([WantedSocketName](const TObjectPtr<USkeletalMeshSocket>& Socket)
		{
			return Socket->SocketName == WantedSocketName;
		}))
		{
			// Socket already exists
			UE_LOGF(LogSkeletalMesh, Error, "Failed to add socket as a socket with name %ls already exist.", *InSocket->BoneName.ToString());
			return;
		}
	}

	// Check if the bone exists. If set to None, as would happen with a default created socket, then assign the socket to the root bone.
	// If wanting to add to the skeleton, then the additional restriction of the bone name needing to exist on the skeleton is also required.
	const FReferenceSkeleton& ReferenceSkeleton = bAddToSkeleton ? GetSkeleton()->GetReferenceSkeleton() : Mesh.GetRefSkeleton();
	FName WantedBoneName = InSocket->BoneName;
	if (InSocket->BoneName.IsNone())
	{
		WantedBoneName = ReferenceSkeleton.GetBoneName(0);
	}
	else if (ReferenceSkeleton.FindBoneIndex(InSocket->BoneName) == INDEX_NONE)
	{
		UE_LOGF(LogSkeletalMesh, Error, "Failed to add socket as the provided bone name %ls does not exist.", *InSocket->BoneName.ToString());
		return;
	}

	const FScopedTransaction Transaction(LOCTEXT("AddSocket", "Add Socket"));

	Mesh.Modify();
	InSocket->Modify();

	InSocket->SocketName = WantedSocketName;
	InSocket->BoneName = WantedBoneName;

	Sockets.Add(InSocket);

	if (bAddToSkeleton)
	{
		USkeleton* CurrentSkeleton = GetSkeleton();
		if (!CurrentSkeleton->Sockets.ContainsByPredicate([Name=InSocket->SocketName](const TObjectPtr<USkeletalMeshSocket>& Socket)
		{
			return Socket->SocketName == Name;
		}))
		{
			CurrentSkeleton->Modify();

			USkeletalMeshSocket* NewSocket = DuplicateObject<USkeletalMeshSocket>(InSocket, CurrentSkeleton);
			check(NewSocket);
			CurrentSkeleton->Sockets.Add(NewSocket);
		}
	}
}
#endif

#if !WITH_EDITOR

FSkeletalMeshEngineData::FSocketInfo::FSocketInfo(const USkeletalMesh& InSkeletalMesh, USkeletalMeshSocket* InSocket, int32 InSocketIndex)
	: SocketLocalTransform(InSocket->GetSocketLocalTransform())
	, Socket(InSocket)
	, SocketIndex(InSocketIndex)
	, SocketBoneIndex(InSkeletalMesh.GetRefSkeleton().FindBoneIndex(InSocket->BoneName))
{}

#endif

USkeletalMeshSocket* FSkeletalMeshEngineData::FindSocket(FName InSocketName) const
{
	int32 DummyIdx;
	return FindSocketAndIndex(InSocketName, DummyIdx);
}

USkeletalMeshSocket* FSkeletalMeshEngineData::FindSocketAndIndex(FName InSocketName, int32& OutIndex) const
{
	OutIndex = INDEX_NONE;
	if (InSocketName == NAME_None)
	{
		return nullptr;
	}

#if WITH_EDITOR
	for (int32 i = 0; i < Sockets.Num(); i++)
	{
		USkeletalMeshSocket* Socket = Sockets[i];
		if (Socket && Socket->SocketName == InSocketName)
		{
			OutIndex = i;
			return Socket;
		}
	}

	// If the socket isn't on the mesh, try to find it on the skeleton
	if (GetSkeleton())
	{
		USkeletalMeshSocket* SkeletonSocket = GetSkeleton()->FindSocketAndIndex(InSocketName, OutIndex);
		if (SkeletonSocket != nullptr)
		{
			OutIndex += Sockets.Num();
		}
		return SkeletonSocket;
	}
#else
	check(!GetOwner().HasAnyFlags(RF_NeedPostLoad));

	const FSocketInfo* FoundSocketInfo = SocketMap.Find(InSocketName);
	if (FoundSocketInfo)
	{
		OutIndex = FoundSocketInfo->SocketIndex;
		return FoundSocketInfo->Socket;
	}
#endif

	return nullptr;
}

USkeletalMeshSocket* FSkeletalMeshEngineData::FindSocketInfo(FName InSocketName, FTransform& OutTransform, int32& OutBoneIndex, int32& OutIndex) const
{
	OutIndex = INDEX_NONE;
	OutTransform = FTransform::Identity;
	OutBoneIndex = INDEX_NONE;

	if (InSocketName == NAME_None)
	{
		return nullptr;
	}

#if WITH_EDITOR
	for (int32 i = 0; i < Sockets.Num(); i++)
	{
		USkeletalMeshSocket* Socket = Sockets[i];
		if (Socket && Socket->SocketName == InSocketName)
		{
			OutIndex = i;
			OutTransform = Socket->GetSocketLocalTransform();
			OutBoneIndex = GetOwner().GetRefSkeleton().FindBoneIndex(Socket->BoneName);
			return Socket;
		}
	}

	// If the socket isn't on the mesh, try to find it on the skeleton
	if (GetSkeleton())
	{
		USkeletalMeshSocket* SkeletonSocket = GetSkeleton()->FindSocketAndIndex(InSocketName, OutIndex);
		if (SkeletonSocket != nullptr)
		{
			OutIndex += Sockets.Num();
			OutTransform = SkeletonSocket->GetSocketLocalTransform();
			OutBoneIndex = GetOwner().GetRefSkeleton().FindBoneIndex(SkeletonSocket->BoneName);
		}
		return SkeletonSocket;
	}
#else
	check(!GetOwner().HasAnyFlags(RF_NeedPostLoad));

	const FSocketInfo* FoundSocketInfo = SocketMap.Find(InSocketName);
	if (FoundSocketInfo)
	{
		OutTransform = FoundSocketInfo->SocketLocalTransform;
		OutIndex = FoundSocketInfo->SocketIndex;
		OutBoneIndex = FoundSocketInfo->SocketBoneIndex;
		return FoundSocketInfo->Socket;
	}
#endif

	return nullptr;
}

int32 FSkeletalMeshEngineData::NumSockets() const
{
	return Sockets.Num() + (GetSkeleton() ? GetSkeleton()->Sockets.Num() : 0);
}

USkeletalMeshSocket* FSkeletalMeshEngineData::GetSocketByIndex(int32 Index) const
{
	const int32 NumMeshSockets = Sockets.Num();
	if (Index < NumMeshSockets)
	{
		return Sockets[Index];
	}

	if (GetSkeleton() && (Index - NumMeshSockets) < GetSkeleton()->Sockets.Num())
	{
		return GetSkeleton()->Sockets[Index - NumMeshSockets];
	}

	return nullptr;
}

TArray<TObjectPtr<USkeletalMeshSocket>>& FSkeletalMeshEngineData::GetMeshOnlySocketList()
{
	return Sockets;
}

const TArray<USkeletalMeshSocket*>& FSkeletalMeshEngineData::GetMeshOnlySocketList() const
{
	return Sockets;
}

TArray<USkeletalMeshSocket*> FSkeletalMeshEngineData::GetActiveSocketList() const
{
	TArray<USkeletalMeshSocket*> ActiveSockets = Sockets;

	// Then the skeleton sockets that aren't in the mesh
	if (GetSkeleton())
	{
		for (auto SkeletonSocketIt = GetSkeleton()->Sockets.CreateConstIterator(); SkeletonSocketIt; ++SkeletonSocketIt)
		{
			USkeletalMeshSocket* Socket = *(SkeletonSocketIt);

			if (!IsSocketOnMesh(Socket->SocketName))
			{
				ActiveSockets.Add(Socket);
			}
		}
	}
	return ActiveSockets;
}

bool FSkeletalMeshEngineData::IsSocketOnMesh(const FName& InSocketName) const
{
	for(int32 SocketIdx=0; SocketIdx < Sockets.Num(); SocketIdx++)
	{
		USkeletalMeshSocket* Socket = Sockets[SocketIdx];

		if(Socket != nullptr && Socket->SocketName == InSocketName)
		{
			return true;
		}
	}

	return false;
}

void FSkeletalMeshEngineData::RebuildSocketMap()
{
#if !WITH_EDITOR

	check(IsInGameThread());

	SocketMap.Reset();
	SocketMap.Reserve(Sockets.Num() + (GetSkeleton() ? GetSkeleton()->Sockets.Num() : 0));

	int32 SocketIndex;
	for (SocketIndex = 0; SocketIndex < Sockets.Num(); ++SocketIndex)
	{
		USkeletalMeshSocket* Socket = Sockets[SocketIndex];
		SocketMap.Add(Socket->SocketName, FSocketInfo(GetOwner(), Socket, SocketIndex));
	}

	// If the socket isn't on the mesh, try to find it on the skeleton
	if (GetSkeleton())
	{
		for (SocketIndex = 0; SocketIndex < GetSkeleton()->Sockets.Num(); ++SocketIndex)
		{
			USkeletalMeshSocket* Socket = GetSkeleton()->Sockets[SocketIndex];
			if (!SocketMap.Contains(Socket->SocketName))
			{
				SocketMap.Add(Socket->SocketName, FSocketInfo(GetOwner(), Socket, Sockets.Num() + SocketIndex));
			}
		}
	}

#endif // !WITH_EDITOR
}

TArray<TObjectPtr<UClothingAssetBase>>& FSkeletalMeshEngineData::GetMeshClothingAssets()
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::MeshClothingAssets);
	return MeshClothingAssets;
}

const TArray<UClothingAssetBase*>& FSkeletalMeshEngineData::GetMeshClothingAssets() const
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::MeshClothingAssets, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
	return MeshClothingAssets;
}

void FSkeletalMeshEngineData::SetMeshClothingAssets(const TArray<UClothingAssetBase*>& InMeshClothingAssets)
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::MeshClothingAssets);
	MeshClothingAssets = InMeshClothingAssets;
}

FName FSkeletalMeshEngineData::GetMeshClothingAssetsMemberName()
{
	return GET_MEMBER_NAME_CHECKED(FSkeletalMeshEngineData, MeshClothingAssets);
}

UClothingAssetBase* FSkeletalMeshEngineData::GetSectionClothingAsset(int32 InLodIndex, int32 InSectionIndex)
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::MeshClothingAssets);
	return const_cast<UClothingAssetBase*>(const_cast<const FSkeletalMeshEngineData*>(this)->GetSectionClothingAsset(InLodIndex, InSectionIndex));
}

const UClothingAssetBase* FSkeletalMeshEngineData::GetSectionClothingAsset(int32 InLodIndex, int32 InSectionIndex) const
{
	if (FSkeletalMeshRenderData* SkelResource = GetOwner().GetResourceForRendering())
	{
		if (SkelResource->LODRenderData.IsValidIndex(InLodIndex))
		{
			const FSkeletalMeshLODRenderData& LodData = SkelResource->LODRenderData[InLodIndex];
			if (LodData.RenderSections.IsValidIndex(InSectionIndex))
			{
				// Null for the invalid GUID of a section without clothing
				return GetClothingAsset(LodData.RenderSections[InSectionIndex].ClothingData.AssetGuid);
			}
		}
	}

	return nullptr;
}

UClothingAssetBase* FSkeletalMeshEngineData::GetClothingAsset(const FGuid& InAssetGuid) const
{
	if (!InAssetGuid.IsValid())
	{
		return nullptr;
	}

	UClothingAssetBase* const* FoundAsset = GetMeshClothingAssets().FindByPredicate([&](UClothingAssetBase* CurrAsset)
	{
		return CurrAsset && CurrAsset->GetAssetGuid() == InAssetGuid;
	});

	return FoundAsset ? *FoundAsset : nullptr;
}

int32 FSkeletalMeshEngineData::GetClothingAssetIndex(UClothingAssetBase* InAsset) const
{
	return InAsset ? GetClothingAssetIndex(InAsset->GetAssetGuid()) : INDEX_NONE;
}

int32 FSkeletalMeshEngineData::GetClothingAssetIndex(const FGuid& InAssetGuid) const
{
	const TArray<UClothingAssetBase*>& CachedMeshClothingAssets = GetMeshClothingAssets();
	const int32 NumAssets = CachedMeshClothingAssets.Num();
	for(int32 SearchIndex = 0; SearchIndex < NumAssets; ++SearchIndex)
	{
		if(CachedMeshClothingAssets[SearchIndex] &&
		   CachedMeshClothingAssets[SearchIndex]->GetAssetGuid() == InAssetGuid)
		{
			return SearchIndex;
		}
	}
	return INDEX_NONE;
}

void FSkeletalMeshEngineData::GetClothingAssetsInUse(TArray<UClothingAssetBase*>& OutClothingAssets) const
{
	OutClothingAssets.Reset();

	if (FSkeletalMeshRenderData* Resource = GetOwner().GetResourceForRendering())
	{
		for (FSkeletalMeshLODRenderData& LodData : Resource->LODRenderData)
		{
			const int32 NumSections = LodData.RenderSections.Num();
			for (int32 SectionIdx = 0; SectionIdx < NumSections; ++SectionIdx)
			{
				FSkelMeshRenderSection& Section = LodData.RenderSections[SectionIdx];
				if (Section.ClothingData.AssetGuid.IsValid())
				{
					if (UClothingAssetBase* Asset = GetClothingAsset(Section.ClothingData.AssetGuid))
					{
						OutClothingAssets.AddUnique(Asset);
					}
				}
			}
		}
	}
}

void FSkeletalMeshEngineData::AddClothingAsset(UClothingAssetBase* InNewAsset)
{
	check(IsInGameThread());

	// Check the outer is the mesh
	if (InNewAsset && InNewAsset->GetOuter() == &GetOwner())
	{
		// Ok this should be a correctly created asset, we can add it
		GetMeshClothingAssets().AddUnique(InNewAsset);

		// Consolidate the shared cloth configs
		InNewAsset->PostUpdateAllAssets();

#if WITH_EDITOR
		OnClothingChange.Broadcast();
#endif
	}
}

#if WITH_EDITOR
void FSkeletalMeshEngineData::RemoveClothingAsset(int32 InLodIndex, int32 InSectionIndex)
{
	check(IsInGameThread());
	if (UClothingAssetBase* const Asset = GetSectionClothingAsset(InLodIndex, InSectionIndex))
	{
		Asset->UnbindFromSkeletalMesh(&GetOwner(), InLodIndex, InSectionIndex);
		TArray<UClothingAssetBase*> ClothingAssetsInUse;
		GetClothingAssetsInUse(ClothingAssetsInUse);
		if (!ClothingAssetsInUse.Contains(Asset))
		{
			GetMeshClothingAssets().Remove(Asset);
		}
		OnClothingChange.Broadcast();
	}
}

FDelegateHandle FSkeletalMeshEngineData::RegisterOnClothingChange(const FSimpleMulticastDelegate::FDelegate& InDelegate)
{
	return OnClothingChange.Add(InDelegate);
}

void FSkeletalMeshEngineData::UnregisterOnClothingChange(const FDelegateHandle& InHandle)
{
	OnClothingChange.Remove(InHandle);
}
#endif

TSoftObjectPtr<UObject> FSkeletalMeshEngineData::GetDefaultAnimatingRig() const
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::DefaultAnimationRig);
#if WITH_EDITORONLY_DATA
	return DefaultAnimatingRig;
#else // WITH_EDITORONLY_DATA
	return nullptr;
#endif // WITH_EDITORONLY_DATA
}

void FSkeletalMeshEngineData::SetDefaultAnimatingRig(TSoftObjectPtr<UObject> InAnimatingRig)
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::DefaultAnimationRig);
#if WITH_EDITORONLY_DATA
	DefaultAnimatingRig = InAnimatingRig;
#endif // WITH_EDITORONLY_DATA
}

#if WITH_EDITORONLY_DATA
FName FSkeletalMeshEngineData::GetDefaultAnimatingRigMemberName()
{
	return GET_MEMBER_NAME_CHECKED(FSkeletalMeshEngineData, DefaultAnimatingRig);
}

UAssetImportData* FSkeletalMeshEngineData::GetAssetImportData() const
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::AssetImportData);
	return AssetImportData;
}

void FSkeletalMeshEngineData::SetAssetImportData(UAssetImportData* InAssetImportData)
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::AssetImportData);
	AssetImportData = InAssetImportData;
}

FName FSkeletalMeshEngineData::GetAssetImportDataMemberName()
{
	return GET_MEMBER_NAME_CHECKED(FSkeletalMeshEngineData, AssetImportData);
}

UThumbnailInfo* FSkeletalMeshEngineData::GetThumbnailInfo() const
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::ThumbnailInfo);
	return ThumbnailInfo;
}

void FSkeletalMeshEngineData::SetThumbnailInfo(UThumbnailInfo* InThumbnailInfo)
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::ThumbnailInfo);
	ThumbnailInfo = InThumbnailInfo;
}

FName FSkeletalMeshEngineData::GetThumbnailInfoMemberName()
{
	return GET_MEMBER_NAME_CHECKED(FSkeletalMeshEngineData, ThumbnailInfo);
}

FPreviewAssetAttachContainer& FSkeletalMeshEngineData::GetPreviewAttachedAssetContainer()
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::PreviewAttachedAssetContainer);
	return PreviewAttachedAssetContainer;
}

const FPreviewAssetAttachContainer& FSkeletalMeshEngineData::GetPreviewAttachedAssetContainer() const
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::PreviewAttachedAssetContainer, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
	return PreviewAttachedAssetContainer;
}

void FSkeletalMeshEngineData::SetPreviewAttachedAssetContainer(const FPreviewAssetAttachContainer& InPreviewAttachedAssetContainer)
{
	GetOwner().WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::PreviewAttachedAssetContainer);
	PreviewAttachedAssetContainer = InPreviewAttachedAssetContainer;
}

TArray<FClothingAssetData_Legacy>& FSkeletalMeshEngineData::GetClothingAssets_DEPRECATED()
{
	return ClothingAssets_DEPRECATED;
}
#endif // WITH_EDITORONLY_DATA

bool FSkeletalMeshEngineData::ContainsPhysicsTriMeshData(bool InUseAllTriData) const
{
	return GetEnablePerPolyCollision();
}

bool FSkeletalMeshEngineData::GetTriMeshSizeEstimates(FTriMeshCollisionDataEstimates& OutTriMeshEstimates, bool bInUseAllTriData) const
{
#if WITH_EDITORONLY_DATA
	const FSkeletalMeshRenderData* RenderData = GetOwner().GetResourceForRendering();
	if (RenderData && GetEnablePerPolyCollision())
	{
		OutTriMeshEstimates.VerticeCount = RenderData->LODRenderData[0].GetNumVertices();
	}
#endif // #if WITH_EDITORONLY_DATA

	return true;
}

bool FSkeletalMeshEngineData::GetPhysicsTriMeshData(FTriMeshCollisionData* CollisionData, bool bInUseAllTriData)
{
#if WITH_EDITORONLY_DATA

	USkeletalMesh& Mesh = GetOwner();

	// Fail if no mesh or not per poly collision
	if (!Mesh.GetResourceForRendering() || !GetEnablePerPolyCollision())
	{
		return false;
	}

	FSkeletalMeshRenderData* SkelMeshRenderData = Mesh.GetResourceForRendering();
	const FSkeletalMeshLODRenderData& LODData = SkelMeshRenderData->LODRenderData[0];

	const TArray<int32>* MaterialMapPtr = nullptr;
	if (const FSkeletalMeshLODInfo* LODZeroInfo = Mesh.GetLODInfo(0))
	{
		MaterialMapPtr = &LODZeroInfo->LODMaterialMap;
	}
	// Copy all verts into collision vertex buffer.
	CollisionData->Vertices.Empty();
	CollisionData->Vertices.AddUninitialized(LODData.GetNumVertices());

	for (uint32 VertIdx = 0; VertIdx < LODData.GetNumVertices(); ++VertIdx)
	{
		CollisionData->Vertices[VertIdx] = LODData.StaticVertexBuffers.PositionVertexBuffer.VertexPosition(VertIdx);
	}

	{
		// Copy indices into collision index buffer
		const FMultiSizeIndexContainer& IndexBufferContainer = LODData.MultiSizeIndexContainer;

		TArray<uint32> Indices;
		IndexBufferContainer.GetIndexBuffer(Indices);

		const uint32 NumTris = Indices.Num() / 3;
		CollisionData->Indices.Empty();
		CollisionData->Indices.Reserve(NumTris);

		FTriIndices TriIndex;
		for (int32 SectionIndex = 0; SectionIndex < LODData.RenderSections.Num(); ++SectionIndex)
		{
			const FSkelMeshRenderSection& Section = LODData.RenderSections[SectionIndex];
			const uint32 OnePastLastIndex = Section.BaseIndex + Section.NumTriangles * 3;
			uint16 MaterialIndex = Section.MaterialIndex;
			if (MaterialMapPtr)
			{
				if (MaterialMapPtr->IsValidIndex(SectionIndex))
				{
					const uint16 RemapMaterialIndex = static_cast<uint16>((*MaterialMapPtr)[SectionIndex]);
					if (Mesh.GetMaterials().IsValidIndex(RemapMaterialIndex))
					{
						MaterialIndex = RemapMaterialIndex;
					}
				}
			}

			for (uint32 i = Section.BaseIndex; i < OnePastLastIndex; i += 3)
			{
				TriIndex.v0 = Indices[i];
				TriIndex.v1 = Indices[i + 1];
				TriIndex.v2 = Indices[i + 2];

				CollisionData->Indices.Add(TriIndex);
				CollisionData->MaterialIndices.Add(MaterialIndex);
			}
		}
	}

	CollisionData->bFlipNormals = true;
	CollisionData->bDeformableMesh = true;

	// We only have a valid TriMesh if the CollisionData has vertices AND indices. For meshes with disabled section collision, it
	// can happen that the indices will be empty, in which case we do not want to consider that as valid trimesh data
	return CollisionData->Vertices.Num() > 0 && CollisionData->Indices.Num() > 0;
#else // #if WITH_EDITORONLY_DATA
	return false;
#endif // #if WITH_EDITORONLY_DATA
}

void FSkeletalMeshEngineData::GetMappableNodeData(TArray<FName>& OutNames, TArray<FNodeItem>& OutNodeItems) const
{
	const FReferenceSkeleton& RefSkeleton = GetOwner().GetRefSkeleton();
	const int32 NumJoint = RefSkeleton.GetNum();
	// allocate buffer
	OutNames.Reset(NumJoint);
	OutNodeItems.Reset(NumJoint);

	TArray<FTransform> ComponentSpaceRefPose;
	FAnimationRuntime::FillUpComponentSpaceTransforms(RefSkeleton, RefSkeleton.GetRefBonePose(), ComponentSpaceRefPose);

	if (NumJoint > 0)
	{
		OutNames.AddDefaulted(NumJoint);
		OutNodeItems.AddDefaulted(NumJoint);

		const TArray<FMeshBoneInfo>& MeshBoneInfo = RefSkeleton.GetRefBoneInfo();
		for (int32 NodeIndex = 0; NodeIndex < NumJoint; ++NodeIndex)
		{
			OutNames[NodeIndex] = MeshBoneInfo[NodeIndex].Name;
			if (MeshBoneInfo[NodeIndex].ParentIndex != INDEX_NONE)
			{
				OutNodeItems[NodeIndex] = FNodeItem(MeshBoneInfo[MeshBoneInfo[NodeIndex].ParentIndex].Name, ComponentSpaceRefPose[NodeIndex]);
			}
			else
			{
				OutNodeItems[NodeIndex] = FNodeItem(NAME_None, ComponentSpaceRefPose[NodeIndex]);
			}
		}
	}
}

TArray<FName> FSkeletalMeshEngineData::GetMappableNodeNames() const
{
	TArray<FName> OutNames;

	const FReferenceSkeleton& RefSkeleton = GetOwner().GetRefSkeleton();
	if (const int32 NumJoint = RefSkeleton.GetNum())
	{
		OutNames.AddDefaulted(NumJoint);

		const TArray<FMeshBoneInfo>& MeshBoneInfo = RefSkeleton.GetRefBoneInfo();
		for (int32 NodeIndex = 0; NodeIndex < NumJoint; ++NodeIndex)
		{
			OutNames[NodeIndex] = MeshBoneInfo[NodeIndex].Name;
		}
	}

	return OutNames;
}

#undef LOCTEXT_NAMESPACE
