// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "DirectMeshControlRigModule.h"

#include "Components/SkeletalMeshComponent.h"
#include "ControlRigGizmoLibrary.h"
#include "DirectMeshControlComponent.h"
#include "DirectMeshControlProxyWrapper.h"
#include "DirectMeshControlUtilities.h"
#include "Engine/Engine.h"
#include "Engine/SkeletalMesh.h"
#include "GameFramework/Actor.h"
#include "GhostMeshProvider.h"
#include "UObject/UObjectGlobals.h"

#define LOCTEXT_NAMESPACE "FDirectMeshControlRigModule"

namespace UE::DMC
{
	/** The bound component, or a skeletal mesh component of its actor or attached to it, that uses InSkeletalMesh. */
	static USkeletalMeshComponent* FindComponentUsingMesh(USkeletalMeshComponent* InBoundComponent, const USkeletalMesh* InSkeletalMesh)
	{
		if (!InBoundComponent || !InSkeletalMesh)
		{
			return nullptr;
		}
		if (InBoundComponent->GetSkeletalMeshAsset() == InSkeletalMesh)
		{
			return InBoundComponent;
		}

		if (const AActor* Owner = InBoundComponent->GetOwner())
		{
			const TInlineComponentArray<USkeletalMeshComponent*> OwnedComponents(Owner);
			for (USkeletalMeshComponent* OwnedComponent : OwnedComponents)
			{
				if (OwnedComponent->GetSkeletalMeshAsset() == InSkeletalMesh)
				{
					return OwnedComponent;
				}
			}
		}

		TArray<USceneComponent*> AttachedComponents;
		InBoundComponent->GetChildrenComponents(/*bIncludeAllDescendants*/ true, AttachedComponents);
		for (USceneComponent* AttachedComponent : AttachedComponents)
		{
			USkeletalMeshComponent* AttachedSkeletalMeshComponent = Cast<USkeletalMeshComponent>(AttachedComponent);
			if (AttachedSkeletalMeshComponent && AttachedSkeletalMeshComponent->GetSkeletalMeshAsset() == InSkeletalMesh)
			{
				return AttachedSkeletalMeshComponent;
			}
		}
		return nullptr;
	}
}

void FDirectMeshControlRigModule::StartupModule()
{
	if (GEngine && GEngine->IsInitialized())
	{
		OnPostEngineInit();
	}
	else
	{
		FCoreDelegates::GetOnPostEngineInit().AddRaw(this, &FDirectMeshControlRigModule::OnPostEngineInit);
	}
}

void FDirectMeshControlRigModule::ShutdownModule()
{
	FCoreDelegates::GetOnPostEngineInit().RemoveAll(this);

	if (UObjectInitialized())
	{
		UE::AnimationGhosting::FGhostMeshProviderRegistry::Get().UnregisterProvider(UDirectMeshControlProxy::StaticClass());
	}
}

void FDirectMeshControlRigModule::OnPostEngineInit() const
{
	FShapeProxyComponentProviderRegistry& Registry = FShapeProxyComponentProviderRegistry::Get();
	Registry.RegisterProvider<UDirectMeshControlProxy, UDirectMeshControlComponent>(
		[](UObject* Proxy, UObject* Outer) -> UPrimitiveComponent*
		{
			UDirectMeshControlProxy* DMCProxy = Cast<UDirectMeshControlProxy>(Proxy);
			if (USkeletalMesh* SkeletalMesh = DMCProxy ? DMCProxy->GetTypedOuter<USkeletalMesh>() : nullptr)
			{	
				const FName UniqueName = MakeUniqueObjectName(Outer, UDirectMeshControlComponent::StaticClass(), TEXT("DirectMeshControlComponent_CtrlProxy"));
				UDirectMeshControlComponent* DMCComponent = NewObject<UDirectMeshControlComponent>(Outer, UniqueName);
				DMCComponent->SetSkeletalMesh(SkeletalMesh);
				return DMCComponent;
			}
			return nullptr; 
		},
		[](UObject* Proxy, UObject* Component)
		{
			UDirectMeshControlProxy* DMCProxy = Cast<UDirectMeshControlProxy>(Proxy);
			USkeletalMesh* SkeletalMesh = DMCProxy ? DMCProxy->GetTypedOuter<USkeletalMesh>() : nullptr;
			UDirectMeshControlComponent* DMCComponent = Cast<UDirectMeshControlComponent>(Component);
			if (SkeletalMesh && DMCComponent && DMCComponent->GetSkeletalMeshAsset() != SkeletalMesh)
			{
				DMCComponent->SetSkeletalMesh(SkeletalMesh);
				return true;
			}
			return false;
		});

	// ghosts draw a DMC control as its skinned polygroup sub-mesh, posed by the component the group was split from
	UE::AnimationGhosting::FGhostMeshProviderRegistry::Get().RegisterProvider(UDirectMeshControlProxy::StaticClass(),
		[](UObject* InProxy, USkeletalMeshComponent* InBoundComponent, UE::AnimationGhosting::FGhostMeshSource& OutSource)
		{
			const USkeletalMesh* SubMesh = InProxy ? InProxy->GetTypedOuter<USkeletalMesh>() : nullptr;
			USkeletalMesh* SourceMesh = nullptr;
			USkeletalMesh* SkinnedSubMesh = SubMesh ? UE::DMC::GetSkinnedSubMesh(SubMesh, SourceMesh) : nullptr;
			USkeletalMeshComponent* SourceComponent = UE::DMC::FindComponentUsingMesh(InBoundComponent, SourceMesh);
			if (!SkinnedSubMesh || !SourceComponent)
			{
				return false;
			}
			OutSource.SkeletalMesh = SkinnedSubMesh;
			OutSource.SourceComponent = SourceComponent;
			return true;
		});
}

#undef LOCTEXT_NAMESPACE
	
IMPLEMENT_MODULE(FDirectMeshControlRigModule, DirectMeshControlRig)