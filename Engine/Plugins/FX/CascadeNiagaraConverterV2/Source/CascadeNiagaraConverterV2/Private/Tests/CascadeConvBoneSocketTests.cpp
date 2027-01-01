// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS

#include "CascadeToNiagaraConverterV2.h"
#include "Tests/CascadeConvMaterialTestUtils.h"
#include "Tools/CascadeConvConversionReport.h"

#include "Components/SkeletalMeshComponent.h"
#include "Distributions/DistributionFloatConstant.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkeletalMeshSocket.h"
#include "Misc/AutomationTest.h"
#include "NiagaraComponent.h"
#include "NiagaraSimCache.h"
#include "NiagaraSimCacheFunctionLibrary.h"
#include "NiagaraSystem.h"
#include "Particles/Lifetime/ParticleModuleLifetime.h"
#include "Particles/Location/ParticleModuleLocationBoneSocket.h"
#include "Particles/Location/ParticleModuleLocationSkelVertSurface.h"
#include "Particles/ParticleLODLevel.h"
#include "Particles/ParticleModuleRequired.h"
#include "Particles/ParticleSpriteEmitter.h"
#include "Particles/ParticleSystem.h"
#include "Particles/Spawn/ParticleModuleSpawn.h"
#include "PreviewScene.h"
#include "SkeletalMeshEngineData.h"
#include "UObject/Package.h"

namespace CascadeConvBoneSocketTestsPrivate
{
	UDistributionFloatConstant* MakeConstant(UObject* Outer, float Value)
	{
		UDistributionFloatConstant* Distribution = NewObject<UDistributionFloatConstant>(Outer);
		Distribution->Constant = Value;
		return Distribution;
	}

	enum class EMeshBinding
	{
		UserParameter,
		AttachParent,
		// Attached to the mesh while the user parameter names a second mesh elsewhere; Cascade picks the attach parent.
		AttachParentOverDecoyParameter,
	};

	// Runs the system for a second with an optional skeletal mesh bound as Binding says, returning the last frame's
	// positions in simulation space. bOutCaptured reports whether that last frame was captured at all.
	TArray<FVector> SimulatePositions(UNiagaraSystem* System, FName EmitterName, const FTransform& SystemTransform, USkeletalMesh* Mesh, const FTransform& MeshTransform, int32 BoneIndex, FTransform& OutBoneTransform, bool& bOutCaptured, FName MeshParameter = TEXT("BoneSocketActor"), EMeshBinding Binding = EMeshBinding::UserParameter)
	{
		FPreviewScene PreviewScene(FPreviewScene::ConstructionValues().ForceUseMovementComponentInNonGameWorld(true));
		USkeletalMeshComponent* MeshComponent = nullptr;
		USkeletalMeshComponent* DecoyComponent = nullptr;
		if (Mesh != nullptr)
		{
			MeshComponent = NewObject<USkeletalMeshComponent>();
			MeshComponent->SetSkeletalMeshAsset(Mesh);
			PreviewScene.AddComponent(MeshComponent, MeshTransform);
			OutBoneTransform = MeshComponent->GetBoneTransform(BoneIndex);
			if (Binding == EMeshBinding::AttachParentOverDecoyParameter)
			{
				DecoyComponent = NewObject<USkeletalMeshComponent>();
				DecoyComponent->SetSkeletalMeshAsset(Mesh);
				PreviewScene.AddComponent(DecoyComponent, FTransform(FRotator(0.0, -60.0, 0.0), FVector(-400.0, 300.0, 50.0)));
			}
		}

		UNiagaraComponent* Component = NewObject<UNiagaraComponent>();
		Component->SetAllowScalability(false);
		Component->SetAsset(System);
		Component->SetForceSolo(true);
		if (MeshComponent != nullptr && Binding == EMeshBinding::UserParameter)
		{
			Component->SetVariableObject(MeshParameter, MeshComponent);
		}
		else if (DecoyComponent != nullptr)
		{
			Component->SetVariableObject(MeshParameter, DecoyComponent);
		}
		PreviewScene.AddComponent(Component, SystemTransform);
		if (MeshComponent != nullptr && Binding != EMeshBinding::UserParameter)
		{
			Component->AttachToComponent(MeshComponent, FAttachmentTransformRules::KeepWorldTransform);
		}
		Component->Activate(true);
		Component->SetComponentTickEnabled(false);

		TArray<FVector> Positions;
		for (int32 Frame = 0; Frame < 30; ++Frame)
		{
			// Reads append, so keep only the last frame.
			Positions.Reset();
			UNiagaraSimCache* CapturedCache = nullptr;
			UNiagaraSimCache* SimCache = NewObject<UNiagaraSimCache>(GetTransientPackage());
			bOutCaptured = UNiagaraSimCacheFunctionLibrary::CaptureNiagaraSimCacheImmediate(SimCache, FNiagaraSimCacheCreateParameters(), Component, CapturedCache, true, 1.0f / 30.0f) && CapturedCache != nullptr;
			if (bOutCaptured)
			{
				CapturedCache->ReadPositionAttribute(Positions, TEXT("Position"), EmitterName, false);
			}
		}

		PreviewScene.RemoveComponent(Component);
		if (DecoyComponent != nullptr)
		{
			PreviewScene.RemoveComponent(DecoyComponent);
		}
		if (MeshComponent != nullptr)
		{
			PreviewScene.RemoveComponent(MeshComponent);
		}
		return Positions;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCascadeConvBoneSocketMeshTest, "CascadeConvV2.Location.BoneSocketWithAndWithoutMesh",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCascadeConvBoneSocketMeshTest::RunTest(const FString& Parameters)
{
	using namespace CascadeConvBoneSocketTestsPrivate;

	USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/EditorMeshes/SkeletalMesh/DefaultSkeletalMesh.DefaultSkeletalMesh"));
	if (!TestNotNull(TEXT("DefaultSkeletalMesh loads"), Mesh))
	{
		return false;
	}
	const FReferenceSkeleton& RefSkeleton = Mesh->GetRefSkeleton();
	const int32 BoneIndex = RefSkeleton.GetNum() - 1;
	if (!TestTrue(TEXT("DefaultSkeletalMesh has bones"), BoneIndex >= 0))
	{
		return false;
	}

	const FTransform MeshTransform(FRotator(0.0, 90.0, 0.0), FVector(100.0, 50.0, 20.0));
	for (const bool bLocalSpace : { false, true })
	{
		const TCHAR* SpaceName = bLocalSpace ? TEXT("Local") : TEXT("World");
		const FString Folder = TEXT("/Game/__CascadeConvMaterialTests/") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
		UParticleSystem* Source = NewObject<UParticleSystem>(CreatePackage(*(Folder / TEXT("Source"))), TEXT("Source"), RF_Public | RF_Standalone);

		UParticleSpriteEmitter* Sparks = NewObject<UParticleSpriteEmitter>(Source);
		Sparks->SetEmitterName(TEXT("Sparks"));
		Sparks->CreateLODLevel(0);
		UParticleLODLevel* Lod = Sparks->GetLODLevel(0);
		Lod->SpawnModule->Rate.Distribution = MakeConstant(Lod->SpawnModule, 30.0f);
		Lod->RequiredModule->bUseLocalSpace = bLocalSpace;

		UParticleModuleLifetime* Lifetime = NewObject<UParticleModuleLifetime>(Source);
		Lifetime->Lifetime.Distribution = MakeConstant(Lifetime, 2.0f);
		UParticleModuleLocationBoneSocket* BoneSocket = NewObject<UParticleModuleLocationBoneSocket>(Source);
		BoneSocket->SourceType = BONESOCKETSOURCE_Bones;
		BoneSocket->SelectionMethod = BONESOCKETSEL_Sequential;
		BoneSocket->UniversalOffset = FVector(0.0, 0.0, 5.0);
		FLocationBoneSocketInfo& Entry = BoneSocket->SourceLocations.AddDefaulted_GetRef();
		Entry.BoneSocketName = RefSkeleton.GetBoneName(BoneIndex);
		Entry.Offset = FVector(10.0, 0.0, 0.0);
		Lod->Modules.Append({ Lifetime, BoneSocket });
		Source->Emitters.Add(Sparks);

		FCascadeConvConversionReport Report;
		UNiagaraSystem* Converted = FCascadeToNiagaraConverterV2::ConvertSystem(Source, TEXT("_BoneSocket"), &Report, FCascadeConvOptions());
		if (!TestNotNull(FString::Printf(TEXT("%s: system created"), SpaceName), Converted))
		{
			CascadeConvMaterialTests::CleanupAssets(Folder);
			return false;
		}
		Converted->RequestCompile(false);
		Converted->WaitForCompilationComplete(true);

		// Cascade: Location = (Offset + UniversalOffset) through the bone's world matrix, then into component space for
		// a local-space emitter (GetParticleLocation).
		const FTransform SystemTransform = bLocalSpace ? FTransform(FRotator(0.0, 45.0, 0.0), FVector(-30.0, 10.0, 0.0), FVector(2.0)) : FTransform::Identity;
		bool bCaptured = false;
		for (const EMeshBinding Binding : { EMeshBinding::UserParameter, EMeshBinding::AttachParent, EMeshBinding::AttachParentOverDecoyParameter })
		{
			const FString CaseName = FString::Printf(TEXT("%s with mesh (binding %d)"), SpaceName, static_cast<int32>(Binding));
			FTransform BoneTransform;
			const TArray<FVector> WithMesh = SimulatePositions(Converted, TEXT("Sparks"), SystemTransform, Mesh, MeshTransform, BoneIndex, BoneTransform, bCaptured, TEXT("BoneSocketActor"), Binding);
			TestTrue(FString::Printf(TEXT("%s: captured"), *CaseName), bCaptured);
			const FVector ExpectedWorld = BoneTransform.TransformPosition(Entry.Offset + BoneSocket->UniversalOffset);
			const FVector Expected = bLocalSpace ? SystemTransform.InverseTransformPosition(ExpectedWorld) : ExpectedWorld;
			TestTrue(FString::Printf(TEXT("%s: Sparks has live particles (%d)"), *CaseName, WithMesh.Num()), WithMesh.Num() > 0);
			for (int32 Index = 0; Index < WithMesh.Num(); ++Index)
			{
				TestTrue(FString::Printf(TEXT("%s: particle %d at %s, expected %s"), *CaseName, Index, *WithMesh[Index].ToString(), *Expected.ToString()), WithMesh[Index].Equals(Expected, 0.1));
			}
		}

		// Cascade leaves the particle where earlier modules put it (here the emitter origin) when there is no mesh.
		FTransform UnusedBoneTransform;
		const TArray<FVector> WithoutMesh = SimulatePositions(Converted, TEXT("Sparks"), SystemTransform, nullptr, FTransform::Identity, BoneIndex, UnusedBoneTransform, bCaptured);
		TestTrue(FString::Printf(TEXT("%s without mesh: captured"), SpaceName), bCaptured);
		const FVector ExpectedOrigin = bLocalSpace ? FVector::ZeroVector : SystemTransform.GetLocation();
		TestTrue(FString::Printf(TEXT("%s without mesh: Sparks has live particles (%d)"), SpaceName, WithoutMesh.Num()), WithoutMesh.Num() > 0);
		for (int32 Index = 0; Index < WithoutMesh.Num(); ++Index)
		{
			TestTrue(FString::Printf(TEXT("%s without mesh: particle %d at %s, expected %s"), SpaceName, Index, *WithoutMesh[Index].ToString(), *ExpectedOrigin.ToString()), WithoutMesh[Index].Equals(ExpectedOrigin, 0.1));
		}

		CascadeConvMaterialTests::CleanupAssets(Folder);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCascadeConvSocketMeshTest, "CascadeConvV2.Location.SocketWithAndWithoutMatch",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCascadeConvSocketMeshTest::RunTest(const FString& Parameters)
{
	using namespace CascadeConvBoneSocketTestsPrivate;

	USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/EditorMeshes/SkeletalMesh/DefaultSkeletalMesh.DefaultSkeletalMesh"));
	if (!TestNotNull(TEXT("DefaultSkeletalMesh loads"), Mesh) || !TestTrue(TEXT("DefaultSkeletalMesh has bones"), Mesh->GetRefSkeleton().GetNum() > 0))
	{
		return false;
	}

	// A socket added to the socket list directly, so the engine asset is neither transacted nor dirtied, and removed before returning.
	USkeletalMeshSocket* Socket = NewObject<USkeletalMeshSocket>(GetTransientPackage());
	Socket->SocketName = TEXT("CascadeConvTestSocket");
	Socket->BoneName = Mesh->GetRefSkeleton().GetBoneName(0);
	Socket->RelativeLocation = FVector(0.0, 0.0, 10.0);
	Socket->RelativeRotation = FRotator(0.0, 90.0, 0.0);
	FSkeletalMeshEngineData& MeshEngineData = Mesh->GetPartial<FSkeletalMeshEngineData>();
	MeshEngineData.GetMeshOnlySocketList().Add(Socket);

	const FTransform MeshTransform(FRotator(0.0, 30.0, 0.0), FVector(100.0, 50.0, 20.0));
	for (const bool bKnownSocket : { true, false })
	{
		const TCHAR* CaseName = bKnownSocket ? TEXT("Known socket") : TEXT("Unknown socket");
		const FString Folder = TEXT("/Game/__CascadeConvMaterialTests/") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
		UParticleSystem* Source = NewObject<UParticleSystem>(CreatePackage(*(Folder / TEXT("Source"))), TEXT("Source"), RF_Public | RF_Standalone);

		UParticleSpriteEmitter* Sparks = NewObject<UParticleSpriteEmitter>(Source);
		Sparks->SetEmitterName(TEXT("Sparks"));
		Sparks->CreateLODLevel(0);
		UParticleLODLevel* Lod = Sparks->GetLODLevel(0);
		Lod->SpawnModule->Rate.Distribution = MakeConstant(Lod->SpawnModule, 30.0f);

		UParticleModuleLifetime* Lifetime = NewObject<UParticleModuleLifetime>(Source);
		Lifetime->Lifetime.Distribution = MakeConstant(Lifetime, 2.0f);
		UParticleModuleLocationBoneSocket* BoneSocket = NewObject<UParticleModuleLocationBoneSocket>(Source);
		BoneSocket->SourceType = BONESOCKETSOURCE_Sockets;
		BoneSocket->SelectionMethod = BONESOCKETSEL_Sequential;
		FLocationBoneSocketInfo& Entry = BoneSocket->SourceLocations.AddDefaulted_GetRef();
		Entry.BoneSocketName = bKnownSocket ? Socket->SocketName : FName(TEXT("NoSuchSocket"));
		Entry.Offset = FVector(10.0, 0.0, 0.0);
		Lod->Modules.Append({ Lifetime, BoneSocket });
		Source->Emitters.Add(Sparks);

		FCascadeConvConversionReport Report;
		UNiagaraSystem* Converted = FCascadeToNiagaraConverterV2::ConvertSystem(Source, TEXT("_Socket"), &Report, FCascadeConvOptions());
		if (!TestNotNull(FString::Printf(TEXT("%s: system created"), CaseName), Converted))
		{
			CascadeConvMaterialTests::CleanupAssets(Folder);
			continue;
		}
		Converted->RequestCompile(false);
		Converted->WaitForCompilationComplete(true);

		// Cascade: GetSocketMatrixWithOffset puts the offset in socket space; an unknown socket leaves the particle at the origin.
		FTransform UnusedBoneTransform;
		bool bCaptured = false;
		const TArray<FVector> Positions = SimulatePositions(Converted, TEXT("Sparks"), FTransform::Identity, Mesh, MeshTransform, 0, UnusedBoneTransform, bCaptured);
		TestTrue(FString::Printf(TEXT("%s: captured"), CaseName), bCaptured);
		FTransform SocketTransform = MeshTransform;
		{
			FPreviewScene PreviewScene;
			USkeletalMeshComponent* MeshComponent = NewObject<USkeletalMeshComponent>();
			MeshComponent->SetSkeletalMeshAsset(Mesh);
			PreviewScene.AddComponent(MeshComponent, MeshTransform);
			SocketTransform = Socket->GetSocketTransform(MeshComponent);
			PreviewScene.RemoveComponent(MeshComponent);
		}
		const FVector Expected = bKnownSocket ? SocketTransform.TransformPosition(Entry.Offset) : FVector::ZeroVector;
		TestTrue(FString::Printf(TEXT("%s: Sparks has live particles (%d)"), CaseName, Positions.Num()), Positions.Num() > 0);
		for (int32 Index = 0; Index < Positions.Num(); ++Index)
		{
			TestTrue(FString::Printf(TEXT("%s: particle %d at %s, expected %s"), CaseName, Index, *Positions[Index].ToString(), *Expected.ToString()), Positions[Index].Equals(Expected, 0.1));
		}

		CascadeConvMaterialTests::CleanupAssets(Folder);
	}

	MeshEngineData.GetMeshOnlySocketList().Remove(Socket);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCascadeConvSkelVertSurfaceMeshTest, "CascadeConvV2.Location.SkelVertSurfaceWithAndWithoutMesh",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCascadeConvSkelVertSurfaceMeshTest::RunTest(const FString& Parameters)
{
	using namespace CascadeConvBoneSocketTestsPrivate;

	USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/EditorMeshes/SkeletalMesh/DefaultSkeletalMesh.DefaultSkeletalMesh"));
	if (!TestNotNull(TEXT("DefaultSkeletalMesh loads"), Mesh))
	{
		return false;
	}

	struct FCase
	{
		const TCHAR* Name;
		bool bLifetimeModule;
		bool bSecondUnboundModule;
	};
	const FCase Cases[] = {
		{ TEXT("Lifetime"), true, false },
		{ TEXT("Infinite lifetime"), false, false },
		{ TEXT("Second module without a mesh"), true, true },
	};

	for (const FCase& Case : Cases)
	{
		const FString Folder = TEXT("/Game/__CascadeConvMaterialTests/") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
		UParticleSystem* Source = NewObject<UParticleSystem>(CreatePackage(*(Folder / TEXT("Source"))), TEXT("Source"), RF_Public | RF_Standalone);

		UParticleSpriteEmitter* Skin = NewObject<UParticleSpriteEmitter>(Source);
		Skin->SetEmitterName(TEXT("Skin"));
		Skin->CreateLODLevel(0);
		UParticleLODLevel* Lod = Skin->GetLODLevel(0);
		Lod->SpawnModule->Rate.Distribution = MakeConstant(Lod->SpawnModule, 30.0f);

		if (Case.bLifetimeModule)
		{
			UParticleModuleLifetime* Lifetime = NewObject<UParticleModuleLifetime>(Source);
			Lifetime->Lifetime.Distribution = MakeConstant(Lifetime, 2.0f);
			Lod->Modules.Add(Lifetime);
		}
		UParticleModuleLocationSkelVertSurface* VertSurface = NewObject<UParticleModuleLocationSkelVertSurface>(Source);
		VertSurface->SourceType = VERTSURFACESOURCE_Vert;
		Lod->Modules.Add(VertSurface);
		if (Case.bSecondUnboundModule)
		{
			UParticleModuleLocationSkelVertSurface* OtherSurface = NewObject<UParticleModuleLocationSkelVertSurface>(Source);
			OtherSurface->SourceType = VERTSURFACESOURCE_Vert;
			OtherSurface->SkelMeshActorParamName = TEXT("OtherSurfaceActor");
			Lod->Modules.Add(OtherSurface);
		}
		Source->Emitters.Add(Skin);

		FCascadeConvConversionReport Report;
		UNiagaraSystem* Converted = FCascadeToNiagaraConverterV2::ConvertSystem(Source, TEXT("_VertSurface"), &Report, FCascadeConvOptions());
		if (!TestNotNull(FString::Printf(TEXT("%s: system created"), Case.Name), Converted))
		{
			CascadeConvMaterialTests::CleanupAssets(Folder);
			continue;
		}
		Converted->RequestCompile(false);
		Converted->WaitForCompilationComplete(true);

		// Cascade kills a particle at spawn when any of its vert/surface modules has no mesh (UParticleModuleLocationSkelVertSurface::Spawn).
		FTransform UnusedBoneTransform;
		bool bCaptured = false;
		const TArray<FVector> WithoutMesh = SimulatePositions(Converted, TEXT("Skin"), FTransform::Identity, nullptr, FTransform::Identity, 0, UnusedBoneTransform, bCaptured, TEXT("VertSurfaceActor"));
		TestTrue(FString::Printf(TEXT("%s without mesh: captured"), Case.Name), bCaptured);
		TestEqual(FString::Printf(TEXT("%s without mesh: no live particles"), Case.Name), WithoutMesh.Num(), 0);

		const TArray<FVector> WithMesh = SimulatePositions(Converted, TEXT("Skin"), FTransform::Identity, Mesh, FTransform::Identity, 0, UnusedBoneTransform, bCaptured, TEXT("VertSurfaceActor"));
		TestTrue(FString::Printf(TEXT("%s with mesh: captured"), Case.Name), bCaptured);
		if (Case.bSecondUnboundModule)
		{
			TestEqual(FString::Printf(TEXT("%s with mesh: no live particles"), Case.Name), WithMesh.Num(), 0);
		}
		else
		{
			TestTrue(FString::Printf(TEXT("%s with mesh: live particles (%d)"), Case.Name, WithMesh.Num()), WithMesh.Num() > 0);
		}

		// The attach parent supplies every module's mesh, whatever their actor parameters name.
		const TArray<FVector> Attached = SimulatePositions(Converted, TEXT("Skin"), FTransform::Identity, Mesh, FTransform::Identity, 0, UnusedBoneTransform, bCaptured, TEXT("VertSurfaceActor"), EMeshBinding::AttachParent);
		TestTrue(FString::Printf(TEXT("%s attached to mesh: captured"), Case.Name), bCaptured);
		TestTrue(FString::Printf(TEXT("%s attached to mesh: live particles (%d)"), Case.Name, Attached.Num()), Attached.Num() > 0);

		CascadeConvMaterialTests::CleanupAssets(Folder);
	}
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
