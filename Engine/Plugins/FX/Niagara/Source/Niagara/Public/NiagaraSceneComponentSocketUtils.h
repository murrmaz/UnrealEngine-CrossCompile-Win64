// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Math/MathFwd.h"
#include "UObject/Object.h"
#include "Engine/World.h"

#include "NiagaraComponent.h"
#include "NiagaraSystemInstance.h"

#include "Components/SceneComponent.h"
#include "Engine/Canvas.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkeletalMeshSocket.h"
#include "Engine/SkinnedAsset.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshSocket.h"
#include "SkeletalMeshEngineData.h"
#include "SkinnedAssetEngineFunctions.h"

// A socket or bone resolved once by name so it can be evaluated every frame without another lookup
// (implementations that can only read a live pose by name, such as entity meshes, still look the name up per evaluation)
// Handles index into the socket list they were resolved against, so re-resolve them whenever ResolveObject() returns true
// DO NOT USE THIS IN EXTERNAL CODE as it is subject to change
struct FNiagaraSocketHandle
{
	FTransform3f	LocalTransform = FTransform3f::Identity;

	// INDEX_NONE when the name was not found (evaluates to identity). Any other value means found, but is only an index into GetSocketNames()
	// when it is in range: it can be past the end when the name came from a live lookup the cached list lacks (socket overrides, a mesh change
	// not yet recached), or when the asset caches no list (skinned assets other than skeletal meshes). Always check GetSocketNames().IsValidIndex().
	int32			SocketIndex = INDEX_NONE;
	// Reference skeleton bone LocalTransform is relative to, INDEX_NONE when the transform is already in component space
	int32			BoneIndex = INDEX_NONE;
	// Scene components without a skeleton have no stable per-socket data, so they are re-queried by name each evaluation
	bool			bEvaluateByName = false;
};

// Utilities to help reading sockets
// DO NOT USE THIS IN EXTERNAL CODE as it is subject to change
class FNiagaraSceneComponentSocketUtils
{
public:
	FNiagaraSceneComponentSocketUtils(TWeakObjectPtr<UObject> InWeakOwnerComponent)
		: WeakOwnerComponent(InWeakOwnerComponent)
	{
	}
	virtual ~FNiagaraSceneComponentSocketUtils() = default;

	// Enable resolving via a parameter binding
	void SetAllowParameterBinding(FNiagaraSystemInstance* SystemInstance, const FNiagaraVariable& BoundParameter)
	{
		ParameterBinding.Init(SystemInstance->GetInstanceParameters(), BoundParameter);
		bTryResolveBinding = ParameterBinding.IsBound();
	}

	// Enable resolving via attach parent
	void SetAllowAttachParent(UClass* ComponentClass, FName ComponentTag)
	{
		bTryResolveAttachParent = true;
		WeakAttachComponentClass = ComponentClass;
		AttachComponentTag = ComponentTag;
	}

	// Enable resolving via a source object
	void SetAllowSource(UObject* InSourceActor, UObject* InSourceAsset)
	{
		SourceActor = InSourceActor;
		SourceAsset = InSourceAsset;
		bTryResolveSource = true;
	}

	// Bind directly to an object the caller has already resolved
	// This is permanent: the binding / attach parent / source resolve paths are ignored afterwards, even if re-enabled with the SetAllow* calls
	void SetResolvedObject(UObject* InResolvedObject)
	{
		bTryResolveBinding = false;
		bTryResolveAttachParent = false;
		bTryResolveSource = false;
		bExplicitResolvedObject = true;

		WeakResolvedObject = InResolvedObject;
		WeakResolvedAsset = GetAssetForResolvedObject();
		CacheSocketNames(InResolvedObject);
	}

#if WITH_EDITOR
	// Enable resolving via an editor only asset
	void SetEditorPreviewAsset(TSoftObjectPtr<UObject>	InEditorPreviewAsset)
	{
		EditorPreviewAsset = InEditorPreviewAsset;
	}
#endif

	// Are we bound to something valid?
	bool IsValid() const
	{
		return WeakResolvedObject.Get() != nullptr;
	}

	// Resolve the object we are bound to
	// Returns true if the object changed, otherwise false
	bool ResolveObject()
	{
		UObject* ResolvedObject = nullptr;

		if (bExplicitResolvedObject)
		{
			ResolvedObject = WeakResolvedObject.Get();
		}
		else
		{
			// Resolve using the parameter binding?
			if (bTryResolveBinding)
			{
				ResolvedObject = ParameterBinding.GetValue();
				if (ResolvedObject)
				{
					if (AActor* AsActor = Cast<AActor>(ResolvedObject))
					{
						ResolvedObject = AsActor->GetRootComponent();
					}
				}
			}

			// Resolve using attach parent?
			if (bTryResolveAttachParent && !ResolvedObject)
			{
				ResolvedObject = ResolveAttachParentInternal();
			}

			// Resolve Source?
			if (bTryResolveSource && !ResolvedObject)
			{
				ResolvedObject = ResolveSourceInternal();
			}

#if WITH_EDITOR
			// In editor fallback to the editor preview asset
			if (!ResolvedObject)
			{
				USceneComponent* OwnerComponent = Cast<USceneComponent>(WeakOwnerComponent.Get());
				UWorld* World = OwnerComponent ? OwnerComponent->GetWorld() : nullptr;
				if (World && !World->IsGameWorld())
				{
					ResolvedObject = EditorPreviewAsset.LoadSynchronous();
				}
			}
#endif
		}

		if (WeakResolvedObject.Get() == ResolvedObject)
		{
			// A component or entity can swap the mesh behind it while keeping its identity, which changes the sockets as much as a new object would
			UObject* ResolvedAsset = GetAssetForResolvedObject();
			// Even if garbage, as the owner can keep returning an asset flagged for deletion until GC, which would otherwise recache every call
			if (WeakResolvedAsset.Get(/*bEvenIfGarbage*/ true) != ResolvedAsset)
			{
				WeakResolvedAsset = ResolvedAsset;
				CacheSocketNames(ResolvedObject);
				return true;
			}

#if WITH_EDITOR
			// When in the editor the socket counts can change so we might need to recache the socket list
			TArray<FName> PrevSocketNames;
			Swap(PrevSocketNames, SocketNames);
			CacheSocketNames(ResolvedObject);

			if (PrevSocketNames != SocketNames)
			{
				return true;
			}
#endif

			return false;
		}

		WeakResolvedObject = ResolvedObject;
		WeakResolvedAsset = GetAssetForResolvedObject();
		CacheSocketNames(ResolvedObject);

		return true;
	}

	// Get the number of sockets available
	int32 GetNumSockets() const
	{
		return SocketNames.Num();
	}

	// Get all of the available socket names
	virtual TConstArrayView<FName> GetSocketNames() const
	{
		return MakeArrayView(SocketNames);
	}

	// Get socket transforms
	// Optionally reading from only SocketIndices
	// Returns true if we read any data, otherwise false
	bool GetSocketTransforms(TArray<FTransform3f>& OutSocketTransforms, TOptional<TConstArrayView<int32>> SocketIndices = {}) const
	{
		UObject* ResolvedObject = WeakResolvedObject.Get();

		if (GetSocketTransformsInternal(ResolvedObject, OutSocketTransforms, SocketIndices))
		{
			return true;
		}

		if (UStaticMesh* StaticMesh = Cast<UStaticMesh>(ResolvedObject))
		{
			GetSocketTransformsStaticMesh(StaticMesh, OutSocketTransforms, SocketIndices);
			return true;
		}

		if (USkeletalMesh* SkeletalMesh = Cast<USkeletalMesh>(ResolvedObject))
		{
			GetSocketTransformsSkeletalMesh(SkeletalMesh, OutSocketTransforms, SocketIndices);
			return true;
		}

		return false;
	}

	// Resolve a list of socket / bone names into handles for GetSocketHandleTransforms, unknown names produce a handle that evaluates to identity
	void ResolveSocketHandles(TConstArrayView<FName> SocketNamesToResolve, TArray<FNiagaraSocketHandle>& OutHandles) const
	{
		UObject* ResolvedObject = WeakResolvedObject.Get();
		const USkinnedAsset* SkinnedAsset = GetSkinnedAssetForResolvedObject();
		const UStaticMesh* StaticMesh = Cast<UStaticMesh>(ResolvedObject);

		OutHandles.Reset(SocketNamesToResolve.Num());
		for (FName SocketName : SocketNamesToResolve)
		{
			FNiagaraSocketHandle& Handle = OutHandles.AddDefaulted_GetRef();
			if (ResolveSocketHandleInternal(ResolvedObject, SocketName, Handle))
			{
				continue;
			}

			if (SkinnedAsset)
			{
				ResolveSocketHandleSkinnedAsset(SkinnedAsset, SocketName, Handle);
			}
			else if (StaticMesh)
			{
				ResolveSocketHandleStaticMesh(StaticMesh, SocketName, Handle);
			}
		}
	}

protected:
	// Sockets take precedence over bones with the same name, matching USkinnedMeshComponent::GetSocketTransform
	// Returns true if the name was found
	static bool ResolveSocketHandleSkinnedAsset(const USkinnedAsset* SkinnedAsset, FName SocketName, FNiagaraSocketHandle& OutHandle)
	{
		const FReferenceSkeleton& RefSkeleton = SkinnedAsset->GetRefSkeleton();

		FTransform SocketLocalTransform;
		int32 BoneIndex = INDEX_NONE;
		int32 SocketIndex = INDEX_NONE;
		if (SkinnedAsset->GetPartial<FSkinnedAssetEngineFunctions>().FindSocketInfo(SocketName, SocketLocalTransform, BoneIndex, SocketIndex) != nullptr)
		{
			// A skeleton socket can name a bone this mesh lacks; its local transform is bone-relative, so like the engine skip it rather than
			// pass it off as component space
			OutHandle.SocketIndex = RefSkeleton.GetNum() + SocketIndex;
			OutHandle.BoneIndex = BoneIndex;
			OutHandle.LocalTransform = BoneIndex != INDEX_NONE ? FTransform3f(SocketLocalTransform) : FTransform3f::Identity;
			return true;
		}

		BoneIndex = RefSkeleton.FindBoneIndex(SocketName);
		if (BoneIndex != INDEX_NONE)
		{
			OutHandle.SocketIndex = BoneIndex;
			OutHandle.BoneIndex = BoneIndex;
			OutHandle.LocalTransform = FTransform3f::Identity;
			return true;
		}

		return false;
	}

	// Returns true if the name was found
	static bool ResolveSocketHandleStaticMesh(const UStaticMesh* StaticMesh, FName SocketName, FNiagaraSocketHandle& OutHandle)
	{
		for (int32 iSocket = 0; iSocket < StaticMesh->Sockets.Num(); ++iSocket)
		{
			const UStaticMeshSocket* Socket = StaticMesh->Sockets[iSocket];
			if (Socket && Socket->SocketName == SocketName)
			{
				OutHandle.SocketIndex = iSocket;
				OutHandle.BoneIndex = INDEX_NONE;
				OutHandle.LocalTransform = FTransform3f(FTransform(Socket->RelativeRotation, Socket->RelativeLocation, Socket->RelativeScale));
				return true;
			}
		}
		return false;
	}

public:
	// Evaluate previously resolved handles, OutSocketTransforms must be the same size as SocketHandles
	// Falls back to the reference pose when the resolved object can not provide live transforms
	// Returns true if we wrote any data, otherwise false
	bool GetSocketHandleTransforms(TConstArrayView<FNiagaraSocketHandle> SocketHandles, TArrayView<FTransform3f> OutSocketTransforms) const
	{
		check(SocketHandles.Num() == OutSocketTransforms.Num());
		if (SocketHandles.Num() == 0)
		{
			return false;
		}

		UObject* ResolvedObject = WeakResolvedObject.Get();
		if (GetSocketHandleTransformsInternal(ResolvedObject, SocketHandles, OutSocketTransforms))
		{
			return true;
		}

		const USkinnedAsset* SkinnedAsset = GetSkinnedAssetForResolvedObject();
		for (int32 iHandle = 0; iHandle < SocketHandles.Num(); ++iHandle)
		{
			const FNiagaraSocketHandle& Handle = SocketHandles[iHandle];
			if (Handle.SocketIndex == INDEX_NONE)
			{
				OutSocketTransforms[iHandle] = FTransform3f::Identity;
				continue;
			}

			OutSocketTransforms[iHandle] = GetRefPoseHandleTransform(SkinnedAsset, Handle);
		}
		return true;
	}

	// Do the socket transforms never change for the resolved object, i.e. can they be evaluated once and cached
	virtual bool AreSocketTransformsStatic() const
	{
		UObject* ResolvedObject = WeakResolvedObject.Get();
		return ResolvedObject == nullptr || ResolvedObject->IsA<UStaticMesh>() || ResolvedObject->IsA<USkinnedAsset>();
	}

	// True once after a read whose transforms came from a different source than the previous read (e.g. reference pose then live pose),
	// so callers keeping previous frame transforms can sync them instead of reporting the jump as motion. Clears the flag.
	virtual bool ConsumePoseSourceChanged()
	{
		return false;
	}

	// Get the current local to world for the socket owner
	virtual FTransform GetLocalToWorldTransform() const = 0;

	// Get the resolve object
	// Note: Do not make any assumptions about where this comes from
	UObject* GetResolvedObject() const
	{
		return WeakResolvedObject.Get();
	}

protected:
	void CacheSocketNames(UObject* ResolvedObject)
	{
		SocketNames.Reset();
		if (CacheSocketNamesInternal(ResolvedObject))
		{
			return;
		}

		if (UStaticMesh* StaticMesh = Cast<UStaticMesh>(ResolvedObject))
		{
			CacheSocketNamesStaticMesh(StaticMesh);
			return;
		}

		if (USkeletalMesh* SkeletalMesh = Cast<USkeletalMesh>(ResolvedObject))
		{
			CacheSocketNamesSkeletalMesh(SkeletalMesh);
			return;
		}
		SocketNames.Empty();
	}

	// Null entries keep their slot so indices stay aligned with the mesh's socket list
	void CacheSocketNamesStaticMesh(UStaticMesh* StaticMesh)
	{
		SocketNames.Reserve(StaticMesh->Sockets.Num());
		for (UStaticMeshSocket* Socket : StaticMesh->Sockets)
		{
			SocketNames.Add(Socket ? Socket->SocketName : NAME_None);
		}
	}

	// Bones first then sockets, the same layout USkeletalMesh::GetSocketByIndex expects after subtracting the bone count
	void CacheSocketNamesSkeletalMesh(USkeletalMesh* SkeletalMesh)
	{
		const FReferenceSkeleton& RefSkeleton = SkeletalMesh->GetRefSkeleton();
		const TArray<FMeshBoneInfo>& RefBoneInfo = RefSkeleton.GetRefBoneInfo();
		const int32 NumBones = RefBoneInfo.Num();
		const FSkeletalMeshEngineData& MeshEngineData = SkeletalMesh->GetPartial<FSkeletalMeshEngineData>();
		const int32 NumSockets = MeshEngineData.NumSockets();

		SocketNames.Reserve(NumBones + NumSockets);
		for (int i = 0; i < NumBones; ++i)
		{
			SocketNames.Add(RefBoneInfo[i].Name);
		}

		for (int i = 0; i < NumSockets; ++i)
		{
			const USkeletalMeshSocket* Socket = MeshEngineData.GetSocketByIndex(i);
			SocketNames.Add(Socket ? Socket->SocketName : NAME_None);
		}
	}

	void GetSocketTransformsStaticMesh(UStaticMesh* StaticMesh, TArray<FTransform3f>& OutSocketTransforms, TOptional<TConstArrayView<int32>> SocketIndices) const
	{
		const bool bIndirect = SocketIndices.IsSet();
		const int32 NumIndices = bIndirect ? SocketIndices.GetValue().Num() : SocketNames.Num();
		for (int iIndex = 0; iIndex < NumIndices; ++iIndex)
		{
			const int32 iSocketIndex = bIndirect ? SocketIndices.GetValue()[iIndex] : iIndex;
			if (!OutSocketTransforms.IsValidIndex(iSocketIndex))
			{
				continue;
			}

			// Callers reuse the buffer across frames, so a null socket (or a requested index past the socket list) is reset rather than left holding a stale value
			UStaticMeshSocket* Socket = SocketNames.IsValidIndex(iSocketIndex) && StaticMesh->Sockets.IsValidIndex(iSocketIndex) ? StaticMesh->Sockets[iSocketIndex].Get() : nullptr;
			if (Socket == nullptr)
			{
				OutSocketTransforms[iSocketIndex] = FTransform3f::Identity;
				continue;
			}

			OutSocketTransforms[iSocketIndex].SetTranslation(FVector3f(Socket->RelativeLocation));
			OutSocketTransforms[iSocketIndex].SetRotation(FQuat4f(Socket->RelativeRotation.Quaternion()));
			OutSocketTransforms[iSocketIndex].SetScale3D(FVector3f(Socket->RelativeScale));
		}
	}

	// Component space reference pose of a bone (final skeleton index, virtual bones included), false if the index is not in the skeleton.
	static bool GetRefPoseBoneTransform(const USkinnedAsset* SkinnedAsset, int32 BoneIndex, FTransform3f& OutTransform)
	{
		const FReferenceSkeleton& RefSkeleton = SkinnedAsset->GetRefSkeleton();
		if (!RefSkeleton.IsValidIndex(BoneIndex))
		{
			return false;
		}

		const TArray<FTransform>& RefBonePose = RefSkeleton.GetRefBonePose();
		FTransform ComponentSpaceTransform = RefBonePose[BoneIndex];
		for (int32 ParentIndex = RefSkeleton.GetParentIndex(BoneIndex); ParentIndex != INDEX_NONE; ParentIndex = RefSkeleton.GetParentIndex(ParentIndex))
		{
			ComponentSpaceTransform = ComponentSpaceTransform * RefBonePose[ParentIndex];
		}
		OutTransform = FTransform3f(ComponentSpaceTransform);
		return true;
	}

	// Component space reference pose of a resolved handle
	// A bone-relative handle whose skinned asset or bone is gone evaluates to identity rather than leaking its bone-relative LocalTransform
	static FTransform3f GetRefPoseHandleTransform(const USkinnedAsset* SkinnedAsset, const FNiagaraSocketHandle& Handle)
	{
		// Static mesh sockets have no bone, their transform was baked into LocalTransform at resolve
		if (Handle.BoneIndex == INDEX_NONE)
		{
			return Handle.LocalTransform;
		}

		FTransform3f BoneTransform;
		if (SkinnedAsset == nullptr || !GetRefPoseBoneTransform(SkinnedAsset, Handle.BoneIndex, BoneTransform))
		{
			return FTransform3f::Identity;
		}
		return Handle.LocalTransform * BoneTransform;
	}

	// Component space reference pose for an index into the skeletal mesh socket list (bones then sockets)
	bool GetRefPoseSocketTransform(const USkeletalMesh* SkeletalMesh, int32 BoneSocketIndex, FTransform3f& OutTransform) const
	{
		if (!SocketNames.IsValidIndex(BoneSocketIndex))
		{
			return false;
		}

		const FReferenceSkeleton& RefSkeleton = SkeletalMesh->GetRefSkeleton();
		const int32 NumBones = RefSkeleton.GetNum();
		if (BoneSocketIndex < NumBones)
		{
			return GetRefPoseBoneTransform(SkeletalMesh, BoneSocketIndex, OutTransform);
		}

		const USkeletalMeshSocket* Socket = SkeletalMesh->GetPartial<FSkeletalMeshEngineData>().GetSocketByIndex(BoneSocketIndex - NumBones);
		if (Socket == nullptr)
		{
			return false;
		}

		// A socket on a bone this mesh lacks only has a bone-relative transform, so it evaluates to identity like the handle path
		FTransform3f ParentTransform;
		OutTransform = GetRefPoseBoneTransform(SkeletalMesh, RefSkeleton.FindBoneIndex(Socket->BoneName), ParentTransform)
			? FTransform3f(Socket->GetSocketLocalTransform()) * ParentTransform
			: FTransform3f::Identity;
		return true;
	}

	// SocketIndices is ignored and every entry is written: one pass over the bones (bones then sockets, the GetSocketNames() layout)
	// reuses each parent's result, which is cheaper than walking each requested entry's chain to the root for any useful number of
	// entries (an unfiltered-only read requests nearly all of them). Parents always precede their children in the reference skeleton.
	void GetSocketTransformsSkeletalMesh(const USkeletalMesh* SkeletalMesh, TArray<FTransform3f>& OutSocketTransforms, TOptional<TConstArrayView<int32>> SocketIndices) const
	{
		const FReferenceSkeleton& RefSkeleton = SkeletalMesh->GetRefSkeleton();
		const TArray<FTransform>& RefBonePose = RefSkeleton.GetRefBonePose();
		const int32 NumBones = RefSkeleton.GetNum();
		const int32 NumEntries = FMath::Min(SocketNames.Num(), OutSocketTransforms.Num());

		for (int32 iSocketIndex = 0; iSocketIndex < NumEntries; ++iSocketIndex)
		{
			// Callers reuse the buffer across frames, so a null socket is reset rather than left holding a stale value
			FTransform3f SocketTransform = FTransform3f::Identity;
			int32 ParentIndex = INDEX_NONE;
			if (iSocketIndex < NumBones)
			{
				SocketTransform = FTransform3f(RefBonePose[iSocketIndex]);
				ParentIndex = RefSkeleton.GetParentIndex(iSocketIndex);
			}
			else if (const USkeletalMeshSocket* Socket = SkeletalMesh->GetPartial<FSkeletalMeshEngineData>().GetSocketByIndex(iSocketIndex - NumBones))
			{
				// A socket on a bone this mesh lacks only has a bone-relative transform, so it stays at identity
				ParentIndex = RefSkeleton.FindBoneIndex(Socket->BoneName);
				SocketTransform = ParentIndex != INDEX_NONE ? FTransform3f(Socket->GetSocketLocalTransform()) : FTransform3f::Identity;
			}

			if (ParentIndex >= 0 && ParentIndex < FMath::Min(iSocketIndex, NumBones))
			{
				SocketTransform = SocketTransform * OutSocketTransforms[ParentIndex];
			}
			OutSocketTransforms[iSocketIndex] = SocketTransform;
		}

		// Entries past the socket list, such as the one-past-the-end sentinel for names that failed to resolve
		for (int32 iSocketIndex = NumEntries; iSocketIndex < OutSocketTransforms.Num(); ++iSocketIndex)
		{
			OutSocketTransforms[iSocketIndex] = FTransform3f::Identity;
		}
	}

	// Resolve from attach parent Actor / Component / Entity
	virtual UObject* ResolveAttachParentInternal() const = 0;
	// Resolve from source Actor / Component / Entity
	virtual UObject* ResolveSourceInternal() const = 0;

	// Cache socket names from Actor / Component / Entity if valid
	virtual bool CacheSocketNamesInternal(UObject* ResolvedObject) = 0;
	// Read socket transforms from Actor / Component / Entity if valid
	virtual bool GetSocketTransformsInternal(UObject* ResolvedObject, TArray<FTransform3f>& OutSocketTransforms, TOptional<TConstArrayView<int32>> SocketIndices) const = 0;

	// Resolve a socket handle from Actor / Component / Entity, return true if the resolved object owns the answer (even when the name is missing)
	virtual bool ResolveSocketHandleInternal(UObject* ResolvedObject, FName SocketName, FNiagaraSocketHandle& OutHandle) const = 0;
	// Evaluate socket handles from Actor / Component / Entity, return false to fall back to the reference pose for the whole batch
	virtual bool GetSocketHandleTransformsInternal(UObject* ResolvedObject, TConstArrayView<FNiagaraSocketHandle> SocketHandles, TArrayView<FTransform3f> OutSocketTransforms) const = 0;
	// Skinned asset behind the resolved object, used for reference pose fallbacks
	virtual const USkinnedAsset* GetSkinnedAssetForResolvedObject() const
	{
		return Cast<USkinnedAsset>(WeakResolvedObject.Get());
	}
	// Asset the sockets come from null if there is none.
	// ResolveObject() compares it every call, so a mesh swapped behind the same resolved object recaches the socket list.
	virtual UObject* GetAssetForResolvedObject() const
	{
		UObject* ResolvedObject = WeakResolvedObject.Get();
		return ResolvedObject && (ResolvedObject->IsA<UStaticMesh>() || ResolvedObject->IsA<USkinnedAsset>()) ? ResolvedObject : nullptr;
	}

protected:
	bool										bTryResolveBinding = false;
	bool										bTryResolveAttachParent = false;
	bool										bTryResolveSource = false;
	bool										bExplicitResolvedObject = false;

	TWeakObjectPtr<UObject>						WeakOwnerComponent;
	TWeakObjectPtr<UObject>						WeakResolvedObject;
	TWeakObjectPtr<UObject>						WeakResolvedAsset;

	FNiagaraParameterDirectBinding<UObject*>	ParameterBinding;

	TWeakObjectPtr<UClass>						WeakAttachComponentClass;
	FName										AttachComponentTag;

	TWeakObjectPtr<UObject>						SourceActor;
	TWeakObjectPtr<UObject>						SourceAsset;

#if WITH_EDITOR
	TSoftObjectPtr<UObject>						EditorPreviewAsset;
#endif

	TArray<FName>								SocketNames;
};
