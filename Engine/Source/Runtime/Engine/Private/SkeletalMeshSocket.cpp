// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Engine/SkeletalMeshSocket.h"

#include "Animation/Skeleton.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "GameFramework/Actor.h"
#include "Math/RotationTranslationMatrix.h"
#include "Math/ScaleRotationTranslationMatrix.h"
#include "Misc/RuntimeErrors.h"
#include "ReferenceSkeleton.h"
#include "RenderAssetsLogs.h"
#include "SkeletalMeshEngineData.h"
#include "UObject/FrameworkObjectVersion.h"
#include "UObject/UnrealType.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(SkeletalMeshSocket)

void USkeletalMeshSocket::InitializeSocketFromLocation(const class USkeletalMeshComponent* SkelComp, FVector WorldLocation, FVector WorldNormal)
{
	if (ensureAsRuntimeWarning(SkelComp))
	{
		BoneName = SkelComp->FindClosestBone(WorldLocation);
		if (BoneName != NAME_None)
		{
			SkelComp->TransformToBoneSpace(BoneName, WorldLocation, WorldNormal.Rotation(), RelativeLocation, RelativeRotation);
		}
	}
}


#if WITH_EDITOR
void USkeletalMeshSocket::SetSocketParent(USkeletalMesh* InSkeletalMesh, FName InBoneName)
{
	if (!InSkeletalMesh)
	{
		UE_LOGF(LogSkeletalMesh, Error, "SetSocketParent: No skeletal mesh asset given.");
		return;
	}

	if (InBoneName == BoneName)
	{
		// Nothing more to do.
		return;
	}

	// The socket can be owned by either the skeletal mesh or its associated skeleton. We need to ensure that the bone in
	// question exists on the correct owner so we don't end up with a situation where a skeleton socket refers to a bone that
	// only exists on the skeletal mesh.
	if (GetOuter() == InSkeletalMesh)
	{
		if (InSkeletalMesh->GetRefSkeleton().FindBoneIndex(InBoneName) == INDEX_NONE)
		{
			UE_LOGF(LogSkeletalMesh, Error, "SetSocketParent: The owning skeletal asset (%ls) does not contain any bone named '%ls'.",
				*InSkeletalMesh->GetName(), *BoneName.ToString());
			return;
		}
	}
	else if (const USkeleton* Skeleton = InSkeletalMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(); GetOuter() == Skeleton)
	{
		if (Skeleton->GetReferenceSkeleton().FindBoneIndex(InBoneName) == INDEX_NONE)
		{
			UE_LOGF(LogSkeletalMesh, Error, "SetSocketParent: The owning skeleton (%ls) does not contain any bone named '%ls'.",
				*InSkeletalMesh->GetName(), *BoneName.ToString());
			return;
		}
	}
	else
	{
		UE_LOGF(LogSkeletalMesh, Error, "SetSocketParent: Neither the skeletal asset (%ls) nor its skeleton are the owners of this socket (%ls).",
			*InSkeletalMesh->GetName(), *SocketName.ToString());
	}

	// Make sure we can undo this change.
	SetFlags(RF_Transactional);
	Modify();

	BoneName = InBoneName;

	// Let the world know.
	ChangedEvent.Broadcast(this, GetClass()->FindPropertyByName(GET_MEMBER_NAME_CHECKED(USkeletalMeshSocket, BoneName)));
}
#endif


FVector USkeletalMeshSocket::GetSocketLocation(const class USkeletalMeshComponent* SkelComp) const
{
	if (ensureAsRuntimeWarning(SkelComp))
	{
		FMatrix SocketMatrix;
		if (GetSocketMatrix(SocketMatrix, SkelComp))
		{
			return SocketMatrix.GetOrigin();
		}

		// Fall back to MeshComp origin, so it's visible in case of failure.
		return SkelComp->GetComponentLocation();
	}
	return FVector(0.f);
}

bool USkeletalMeshSocket::GetSocketMatrix(FMatrix& OutMatrix, const class USkeletalMeshComponent* SkelComp) const
{
	const int32 BoneIndex = SkelComp ? SkelComp->GetBoneIndex(BoneName) : INDEX_NONE;
	if(BoneIndex != INDEX_NONE)
	{
		FMatrix BoneMatrix = SkelComp->GetBoneMatrix(BoneIndex);
		FScaleRotationTranslationMatrix RelSocketMatrix( RelativeScale, RelativeRotation, RelativeLocation );
		OutMatrix = RelSocketMatrix * BoneMatrix;
		return true;
	}

	return false;
}

FTransform USkeletalMeshSocket::GetSocketLocalTransform() const
{
	return FTransform(RelativeRotation, RelativeLocation, RelativeScale);
}

#if WITH_EDITOR
void USkeletalMeshSocket::SetSocketLocalTransform(FTransform InTransform)
{
	// Make sure we can undo this change.
	SetFlags(RF_Transactional);
	Modify();

	RelativeLocation = InTransform.GetLocation();
	RelativeRotation = InTransform.GetRotation().Rotator();
	RelativeScale = InTransform.GetScale3D();
}
#endif


FTransform USkeletalMeshSocket::GetSocketTransform(const class USkeletalMeshComponent* SkelComp) const
{
	FTransform OutTM;

	const int32 BoneIndex = SkelComp ? SkelComp->GetBoneIndex(BoneName) : INDEX_NONE;
	if(BoneIndex != INDEX_NONE)
	{
		FTransform BoneTM = SkelComp->GetBoneTransform(BoneIndex);
		FTransform RelSocketTM( RelativeRotation, RelativeLocation, RelativeScale );
		OutTM = RelSocketTM * BoneTM;
	}

	return OutTM;
}

bool USkeletalMeshSocket::GetSocketMatrixWithOffset(FMatrix& OutMatrix, class USkeletalMeshComponent* SkelComp, const FVector& InOffset, const FRotator& InRotation) const
{
	const int32 BoneIndex = SkelComp ? SkelComp->GetBoneIndex(BoneName) : INDEX_NONE;
	if(BoneIndex != INDEX_NONE)
	{
		FMatrix BoneMatrix = SkelComp->GetBoneMatrix(BoneIndex);
		FScaleRotationTranslationMatrix RelSocketMatrix(RelativeScale, RelativeRotation, RelativeLocation);
		FRotationTranslationMatrix RelOffsetMatrix(InRotation, InOffset);
		OutMatrix = RelOffsetMatrix * RelSocketMatrix * BoneMatrix;
		return true;
	}

	return false;
}

bool USkeletalMeshSocket::AttachActor(AActor* Actor, class USkeletalMeshComponent* SkelComp) const
{
	bool bAttached = false;
	if (ensureAlways(SkelComp))
	{
		// Don't support attaching to own socket
		if ((Actor != SkelComp->GetOwner()) && Actor->GetRootComponent())
		{
			FMatrix SocketTM;
			if (GetSocketMatrix(SocketTM, SkelComp))
			{
				Actor->Modify();

				Actor->SetActorLocation(SocketTM.GetOrigin(), false);
				Actor->SetActorRotation(SocketTM.Rotator());
				Actor->GetRootComponent()->AttachToComponent(SkelComp, FAttachmentTransformRules::SnapToTargetNotIncludingScale, SocketName);

	#if WITH_EDITOR
				if (GIsEditor)
				{
					Actor->PreEditChange(nullptr);
					Actor->PostEditChange();
				}
	#endif // WITH_EDITOR

				bAttached = true;
			}
		}
	}
	return bAttached;
}

#if WITH_EDITOR
void USkeletalMeshSocket::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);

	if (PropertyChangedEvent.Property)
	{
		ChangedEvent.Broadcast(this, PropertyChangedEvent.MemberProperty);
	}
}

void USkeletalMeshSocket::CopyFrom(const class USkeletalMeshSocket* OtherSocket)
{
	if (OtherSocket)
	{
		SocketName = OtherSocket->SocketName;
		BoneName = OtherSocket->BoneName;
		RelativeLocation = OtherSocket->RelativeLocation;
		RelativeRotation = OtherSocket->RelativeRotation;
		RelativeScale = OtherSocket->RelativeScale;
		bForceAlwaysAnimated = OtherSocket->bForceAlwaysAnimated;
	}
}

#endif

void USkeletalMeshSocket::Serialize(FArchive& Ar)
{
	Super::Serialize(Ar);

	Ar.UsingCustomVersion(FFrameworkObjectVersion::GUID);

	if(Ar.CustomVer(FFrameworkObjectVersion::GUID) < FFrameworkObjectVersion::MeshSocketScaleUtilization)
	{
		// Set the relative scale to 1.0. As it was not used before this should allow existing data
		// to work as expected.
		RelativeScale = FVector(1.0f, 1.0f, 1.0f);
	}
}
