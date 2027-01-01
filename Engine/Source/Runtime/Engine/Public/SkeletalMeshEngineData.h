// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Animation/NodeMappingProviderInterface.h"
#include "Animation/PreviewAssetAttachComponent.h"
#include "Engine/SkeletalMesh.h"
#include "Interfaces/Interface_CollisionDataProvider.h"
#include "Templates/SubclassOf.h"
#include "UObject/SoftObjectPtr.h"

#include "SkeletalMeshEngineData.generated.h"

#define UE_API ENGINE_API

class UAnimInstance;
class UAssetImportData;
class UBlueprint;
class UBodySetup;
class UClothingAssetBase;
class UMeshDeformer;
class UMeshDeformerCollection;
class UMorphTarget;
class UNodeMappingContainer;
class UPhysicsAsset;
class USkeletalMeshSocket;
class USkeleton;
class UThumbnailInfo;

/**
 * The Engine part of a skeletal mesh: its skeleton, sockets, physics assets and per poly collision, clothing assets, post process
 * animation blueprint, node mappings and mesh deformers. With editor-only data it also holds where the mesh was imported from, how its
 * thumbnail is drawn, the assets attached to its preview and the control rig it is animated with.
 *
 * It implements the mesh's IInterface_CollisionDataProvider, for the per poly collision, and INodeMappingProviderInterface.
 * Cast<IInterface_CollisionDataProvider>(Mesh) returns this partial.
 *
 * Use this partial's accessors to read and write its members. They wait for the async build of the mesh to release the member.
 *
 * Partial properties come after the class's own properties in its property list, so [CookedPropertyOrder] in FortniteGame's
 * DefaultEngine.ini puts them in their unversioned place. The unversioned header counts transient properties too, so BodySetup needs a
 * line although it isn't written.
 */
UPARTIAL(USkeletalMesh)
struct FSkeletalMeshEngineData : public IInterface_CollisionDataProvider, public INodeMappingProviderInterface
{
	GENERATED_BODY()

	// The interfaces' generated destructors are protected and not virtual. Partials are destroyed through their own type
	// (FPartialClass::Destructor), so this only keeps the destructor consistent with the virtual functions (C4265).
	virtual ~FSkeletalMeshEngineData();

	UE_API USkeleton* GetSkeleton();
	UFUNCTION(BlueprintGetter)
	UE_API const USkeleton* GetSkeleton() const;
	UFUNCTION(BlueprintSetter)
	UE_API void SetSkeleton(USkeleton* InSkeleton);
	UE_API static FName GetSkeletonMemberName();

	UFUNCTION(BlueprintGetter)
	UE_API UPhysicsAsset* GetPhysicsAsset() const;
	UE_API void SetPhysicsAsset(UPhysicsAsset* InPhysicsAsset);
	UE_API static FName GetPhysicsAssetMemberName();

	UFUNCTION(BlueprintGetter)
	UE_API UPhysicsAsset* GetShadowPhysicsAsset() const;
	UE_API void SetShadowPhysicsAsset(UPhysicsAsset* InShadowPhysicsAsset);
	UE_API static FName GetShadowPhysicsAssetMemberName();

	UE_API bool GetEnablePerPolyCollision() const;
	UE_API void SetEnablePerPolyCollision(bool bInEnablePerPolyCollision);
	UE_API static FName GetEnablePerPolyCollisionMemberName();

	UE_API UBodySetup* GetBodySetup() const;
	UE_API void SetBodySetup(UBodySetup* InBodySetup);
	UE_API static FName GetBodySetupMemberName();

	/** Creates the body setup of a mesh that has none. */
	UE_API void CreateBodySetup();

#if WITH_EDITOR
	/** Creates the body setup if there is none, and its physics meshes again. */
	UE_API void BuildPhysicsData();
#endif

	UE_API bool GetAlwaysAnimateHiddenBones() const;
	UE_API void SetAlwaysAnimateHiddenBones(bool bInAlwaysAnimateHiddenBones);

	UE_API TArray<TObjectPtr<UNodeMappingContainer>>& GetNodeMappingData();
	UFUNCTION(BlueprintGetter)
	UE_API const TArray<UNodeMappingContainer*>& GetNodeMappingData() const;
	UE_API void SetNodeMappingData(const TArray<UNodeMappingContainer*>& InNodeMappingData);
	UE_API static FName GetNodeMappingDataMemberName();

	/** The node mapping whose source is the asset. */
	UFUNCTION(BlueprintCallable, Category = "Animation")
	UE_API UNodeMappingContainer* GetNodeMappingContainer(UBlueprint* SourceAsset) const;

	UE_API TSubclassOf<UAnimInstance> GetPostProcessAnimBlueprint() const;
	UE_API void SetPostProcessAnimBlueprint(TSubclassOf<UAnimInstance> InPostProcessAnimBlueprint);
	UE_API static FName GetPostProcessAnimBlueprintMemberName();

	/** The highest LOD that the post process animation graph is evaluated for, or INDEX_NONE for all. */
	UE_API int32 GetPostProcessAnimGraphLODThreshold() const;
	UE_API void SetPostProcessAnimGraphLODThreshold(int32 LODThreshold);
	UE_API bool ShouldEvaluatePostProcessAnimGraph(int32 LODLevel) const;

	/** The deformer that components of the mesh use unless they have their own. */
	UFUNCTION(BlueprintCallable, Category = "Rendering|Deformer")
	UE_API UMeshDeformer* GetDefaultMeshDeformer() const;
	UE_API void SetDefaultMeshDeformer(UMeshDeformer* InMeshDeformer);

	/** More deformers that components of the mesh may use at runtime, so that the cook adds the data they need. */
	UFUNCTION(BlueprintCallable, Category = "Rendering|Deformer")
	UE_API UMeshDeformerCollection* GetTargetMeshDeformers() const;
	UE_API void SetTargetMeshDeformers(UMeshDeformerCollection* InMeshDeformerCollection);

	// Sockets. Those of the mesh come before those of its skeleton in the socket indices.

#if WITH_EDITOR
	/** Adds a socket to the mesh, and with bAddToSkeleton a copy of it to the skeleton if that has none with the name. */
	UFUNCTION(BlueprintCallable, Category = "Animation")
	UE_API void AddSocket(USkeletalMeshSocket* InSocket, bool bAddToSkeleton = false);
#endif

	/** The first socket with the name, of the mesh or else of its skeleton. Null for NAME_None. */
	UE_API USkeletalMeshSocket* FindSocket(FName InSocketName) const;

	/** FindSocket that also returns the index that GetSocketByIndex takes. */
	UFUNCTION(BlueprintCallable, Category = "Animation")
	UE_API USkeletalMeshSocket* FindSocketAndIndex(FName InSocketName, int32& OutIndex) const;

	/** FindSocketAndIndex that also returns the socket's local transform and the index of its bone. */
	UE_API USkeletalMeshSocket* FindSocketInfo(FName InSocketName, FTransform& OutTransform, int32& OutBoneIndex, int32& OutIndex) const;

	/** The number of sockets of the mesh and its skeleton together. */
	UFUNCTION(BlueprintCallable, Category = "Animation")
	UE_API int32 NumSockets() const;

	/** The socket with the index, or null. The sockets of the mesh come first, then those of its skeleton. */
	UFUNCTION(BlueprintCallable, Category = "Animation")
	UE_API USkeletalMeshSocket* GetSocketByIndex(int32 Index) const;

	/** The sockets of the mesh without those of its skeleton. */
	UE_API TArray<TObjectPtr<USkeletalMeshSocket>>& GetMeshOnlySocketList();
	UE_API const TArray<USkeletalMeshSocket*>& GetMeshOnlySocketList() const;

	/** The sockets of the mesh, and those of its skeleton that the mesh doesn't have a socket of the same name for. */
	UE_API TArray<USkeletalMeshSocket*> GetActiveSocketList() const;

	/** Fills the map that games find sockets with. Call it after a change of the sockets of the mesh or its skeleton. */
	UE_API void RebuildSocketMap();

	// Clothing

	UE_API TArray<TObjectPtr<UClothingAssetBase>>& GetMeshClothingAssets();
	UFUNCTION(BlueprintGetter)
	UE_API const TArray<UClothingAssetBase*>& GetMeshClothingAssets() const;
	UFUNCTION(BlueprintSetter)
	UE_API void SetMeshClothingAssets(const TArray<UClothingAssetBase*>& InMeshClothingAssets);
	UE_API static FName GetMeshClothingAssetsMemberName();

	/** The clothing asset bound to a section of a LOD, or null. The non-const one waits until the async build lets the assets change. */
	UE_API UClothingAssetBase* GetSectionClothingAsset(int32 InLodIndex, int32 InSectionIndex);
	UE_API const UClothingAssetBase* GetSectionClothingAsset(int32 InLodIndex, int32 InSectionIndex) const;

	/** The clothing asset with the GUID, or null. */
	UE_API UClothingAssetBase* GetClothingAsset(const FGuid& InAssetGuid) const;

	/** The index in GetMeshClothingAssets of a clothing asset, or INDEX_NONE. */
	UE_API int32 GetClothingAssetIndex(UClothingAssetBase* InAsset) const;
	UE_API int32 GetClothingAssetIndex(const FGuid& InAssetGuid) const;

	/** Sets OutClothingAssets to the clothing assets that are bound to sections of the mesh. */
	UE_API void GetClothingAssetsInUse(TArray<UClothingAssetBase*>& OutClothingAssets) const;

	/** Adds a clothing asset whose outer is the mesh. Does nothing with one of another outer. */
	UE_API void AddClothingAsset(UClothingAssetBase* InNewAsset);

#if WITH_EDITOR
	/** Unbinds the clothing asset of a section, and removes it from the mesh when no other section uses it. */
	UE_API void RemoveClothingAsset(int32 InLodIndex, int32 InSectionIndex);

	/** Called after a clothing asset is added or removed. */
	UE_API FDelegateHandle RegisterOnClothingChange(const FSimpleMulticastDelegate::FDelegate& InDelegate);
	UE_API void UnregisterOnClothingChange(const FDelegateHandle& InHandle);
#endif

	/** Null without editor-only data. */
	UFUNCTION(BlueprintGetter)
	UE_API TSoftObjectPtr<UObject> GetDefaultAnimatingRig() const;
	UFUNCTION(BlueprintSetter)
	UE_API void SetDefaultAnimatingRig(TSoftObjectPtr<UObject> InAnimatingRig);

#if WITH_EDITORONLY_DATA
	UE_API static FName GetDefaultAnimatingRigMemberName();

	UE_API UAssetImportData* GetAssetImportData() const;
	UE_API void SetAssetImportData(UAssetImportData* InAssetImportData);
	UE_API static FName GetAssetImportDataMemberName();

	UE_API UThumbnailInfo* GetThumbnailInfo() const;
	UE_API void SetThumbnailInfo(UThumbnailInfo* InThumbnailInfo);
	UE_API static FName GetThumbnailInfoMemberName();

	UE_API FPreviewAssetAttachContainer& GetPreviewAttachedAssetContainer();
	UE_API const FPreviewAssetAttachContainer& GetPreviewAttachedAssetContainer() const;
	UE_API void SetPreviewAttachedAssetContainer(const FPreviewAssetAttachContainer& InPreviewAttachedAssetContainer);

	/** Clothing of old assets, which the post load converts to clothing assets. */
	UE_API TArray<FClothingAssetData_Legacy>& GetClothingAssets_DEPRECATED();
#endif

	//~ Begin IInterface_CollisionDataProvider Interface
	virtual bool GetPhysicsTriMeshData(FTriMeshCollisionData* CollisionData, bool InUseAllTriData) override;
	virtual bool ContainsPhysicsTriMeshData(bool InUseAllTriData) const override;
	virtual bool GetTriMeshSizeEstimates(FTriMeshCollisionDataEstimates& OutTriMeshEstimates, bool bInUseAllTriData) const override;
	virtual bool WantsNegXTriMesh() override
	{
		return true;
	}
	virtual void GetMeshId(FString& OutMeshId) override
	{
		OutMeshId = TEXT("659304F7CF5D4F31BCC54A9FBB0B49E0");
	}
	//~ End IInterface_CollisionDataProvider Interface

	//~ Begin INodeMappingProviderInterface Interface
	virtual void GetMappableNodeData(TArray<FName>& OutNames, TArray<FNodeItem>& OutNodeItems) const override;
	virtual TArray<FName> GetMappableNodeNames() const override;
	//~ End INodeMappingProviderInterface Interface

	// These properties are public for reflection, which marks them as native public. Use the accessors above, which wait for the async build.

	/** Skeleton of this skeletal mesh **/
	UPROPERTY(Category=Mesh, AssetRegistrySearchable, VisibleAnywhere, BlueprintGetter = GetSkeleton, BlueprintSetter = SetSkeleton)
	TObjectPtr<USkeleton> Skeleton;

#if WITH_EDITORONLY_DATA
	/** The Default Control Rig To Animate with when used in Sequnecer. */
	UPROPERTY(EditAnywhere, Category = AnimationRig, BlueprintGetter = GetDefaultAnimatingRig, BlueprintSetter = SetDefaultAnimatingRig, meta = (AllowedClasses = "/Script/ControlRigDeveloper.ControlRigEditorAssetInterface,/Script/ControlRig.ControlRigRuntimeAssetInterface"))
	TSoftObjectPtr<UObject> DefaultAnimatingRig;
#endif

	/** Uses skinned data for collision data. Per poly collision cannot be used for simulation, in most cases you are better off using the physics asset */
	UPROPERTY(EditAnywhere, Category = Physics)
	bool bEnablePerPolyCollision = false;

	// Physics data for the per poly collision case. In 99% of cases you will not need this and are better off using simple ragdoll collision (physics asset)
	UPROPERTY(transient)
	TObjectPtr<UBodySetup> BodySetup;

	/**
	 *	Physics and collision information used for this USkeletalMesh, set up in Physics Asset Editor.
	 *	This is used for per-bone hit detection, accurate bounding box calculation and ragdoll physics for example.
	 */
	UPROPERTY(EditAnywhere, AssetRegistrySearchable, BlueprintGetter = GetPhysicsAsset, Category=Physics)
	TObjectPtr<UPhysicsAsset> PhysicsAsset;

	/**
	 * Physics asset whose shapes will be used for shadowing when components have bCastCharacterCapsuleDirectShadow or bCastCharacterCapsuleIndirectShadow enabled.
	 * Only spheres and sphyl shapes in the physics asset can be supported.  The more shapes used, the higher the cost of the capsule shadows will be.
	 */
	UPROPERTY(EditAnywhere, AssetRegistrySearchable, BlueprintGetter = GetShadowPhysicsAsset, Category=Lighting)
	TObjectPtr<UPhysicsAsset> ShadowPhysicsAsset;

	/** Mapping data that is saved */
	UPROPERTY(EditAnywhere, editfixedsize, BlueprintGetter = GetNodeMappingData, Category=Animation)
	TArray<TObjectPtr<UNodeMappingContainer>> NodeMappingData;

#if WITH_EDITORONLY_DATA
	/** Importing data and options used for this mesh */
	UPROPERTY(EditAnywhere, Instanced, Category=ImportSettings)
	TObjectPtr<UAssetImportData> AssetImportData;

	/** Information for thumbnail rendering */
	UPROPERTY(VisibleAnywhere, Instanced, AdvancedDisplay, Getter=GetThumbnailInfo, Setter=SetThumbnailInfo, Category = Thumbnail)
	TObjectPtr<UThumbnailInfo> ThumbnailInfo;

	/* Attached assets component for this mesh */
	UPROPERTY()
	FPreviewAssetAttachContainer PreviewAttachedAssetContainer;

	/** Legacy clothing asset data, will be converted to new assets after loading */
	UPROPERTY()
	TArray<FClothingAssetData_Legacy> ClothingAssets_DEPRECATED;
#endif

	/** Animation Blueprint class to run as a post process for this mesh.
	 *  This blueprint will be ran before physics, but after the main
	 *  anim instance for any skeletal mesh component using this mesh.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = Animation)
	TSubclassOf<UAnimInstance> PostProcessAnimBlueprint;

	/**
	 * Clothing assets imported to this mesh. May or may not be in use currently on the mesh.
	 * Ordering not guaranteed, use the provided getters to access elements in this array
	 * whenever possible
	 */
	UPROPERTY(VisibleAnywhere, BlueprintGetter = GetMeshClothingAssets, BlueprintSetter = SetMeshClothingAssets, Category = Clothing)
	TArray<TObjectPtr<UClothingAssetBase>> MeshClothingAssets;

protected:
	/** Default mesh deformer to use with this mesh. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Deformer", BlueprintGetter=GetDefaultMeshDeformer)
	TObjectPtr<UMeshDeformer> DefaultMeshDeformer;

	/** Additional deformers that will be applied to this mesh at runtime. Skeletal Mesh needs this collection of deformers to make sure it cooks any extra data required by these deformers */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Deformer", BlueprintGetter=GetTargetMeshDeformers)
	TObjectPtr<UMeshDeformerCollection> TargetMeshDeformers;

private:
	friend class USkeletalMesh;

	bool IsSocketOnMesh(const FName& InSocketName) const;

	/** When true, hidden bones are always animated (see USkinnedMeshComponent::HideBone). Does not unhide bones
	*  on the render time. Does not support live-edit during PIE. */
	UPROPERTY(EditAnywhere, Category = Animation)
	bool bAlwaysAnimateHiddenBones = false;

	/*
	 * Max LOD level that post-process anim graphs are evaluated.
	 * For example if you have the threshold set to 2, it will evaluate until including LOD 2 (based on 0 index). In case the LOD level gets set to 3, it will stop evaluating the post-process anim graph.
	 * Setting it to -1 will always evaluate it and disable LODing.
	 */
	UPROPERTY(EditAnywhere, Category = Animation, meta = (DisplayName = "Post-Process LOD Threshold"))
	int32 PostProcessAnimBPLODThreshold = INDEX_NONE;

	/**
	 *	Array of named socket locations, set up in editor and used as a shortcut instead of specifying
	 *	everything explicitly to AttachComponent in the SkeletalMeshComponent.
	 */
	UPROPERTY()
	TArray<TObjectPtr<USkeletalMeshSocket>> Sockets;

#if WITH_EDITORONLY_DATA
	UPROPERTY()
	TArray<TObjectPtr<UMorphTarget>> MorphTargets_DEPRECATED;
#endif

#if WITH_EDITOR
	/** Called to notify a change to the clothing object array */
	FSimpleMulticastDelegate OnClothingChange;
#else
	/** Acceleration struct used for faster socket lookups */
	struct FSocketInfo
	{
		FSocketInfo(const USkeletalMesh& InSkeletalMesh, USkeletalMeshSocket* InSocket, int32 InSocketIndex);

		FTransform SocketLocalTransform;
		USkeletalMeshSocket* Socket;
		int32 SocketIndex;
		int32 SocketBoneIndex;
	};

	/** Map used for faster lookups of sockets/indices */
	TMap<FName, FSocketInfo> SocketMap;
#endif
};

#undef UE_API
