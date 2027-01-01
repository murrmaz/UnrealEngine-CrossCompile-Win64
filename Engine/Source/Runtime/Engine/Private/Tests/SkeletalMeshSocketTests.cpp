// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Engine/SkeletalMeshSocket.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Animation/SkeletalMeshActor.h"
#include "Animation/Skeleton.h"
#include "AnimationRuntime.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "ReferenceSkeleton.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "Serialization/ObjectAndNameAsStringProxyArchive.h"
#include "SkeletalMeshEngineData.h"
#include "Tests/AutomationCommon.h"
#include "UObject/FrameworkObjectVersion.h"
#include "UObject/Package.h"
#include "UObject/UnrealType.h"

namespace UE::SkeletalMeshSocket::Tests
{
namespace
{
	constexpr double Tolerance = 0.01;

	/** A skeletal mesh actor in its reference pose, moved, turned and scaled, with a socket on a bone away from the origin. */
	struct FSocketTestScene
	{
		FTestWorldWrapper WorldWrapper;
		USkeletalMesh* Mesh = nullptr;
		ASkeletalMeshActor* Actor = nullptr;
		USkeletalMeshComponent* Component = nullptr;
		USkeletalMeshSocket* Socket = nullptr;
		TArray<FTransform> ReferencePose;
		int32 SocketBoneIndex = INDEX_NONE;

		bool Create(FAutomationTestBase& Test)
		{
			Mesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/TutorialTPP.TutorialTPP"));
			if (!Test.TestNotNull(TEXT("The mesh loads"), Mesh)
				|| !Test.TestTrue(TEXT("The test world is created"), WorldWrapper.CreateTestWorld(EWorldType::EditorPreview)))
			{
				return false;
			}

			const FReferenceSkeleton& Bones = Mesh->GetRefSkeleton();
			FAnimationRuntime::FillUpComponentSpaceTransforms(Bones, Bones.GetRefBonePose(), ReferencePose);
			for (int32 BoneIndex = 1; BoneIndex < ReferencePose.Num() && SocketBoneIndex == INDEX_NONE; ++BoneIndex)
			{
				if (!ReferencePose[BoneIndex].GetLocation().IsNearlyZero(1.0))
				{
					SocketBoneIndex = BoneIndex;
				}
			}
			if (!Test.TestTrue(TEXT("The mesh has a bone away from the origin"), SocketBoneIndex != INDEX_NONE))
			{
				return false;
			}

			Actor = SpawnActor(FVector(100.0, 20.0, 5.0));
			if (!Test.TestNotNull(TEXT("The actor spawns"), Actor))
			{
				return false;
			}
			Component = Actor->GetSkeletalMeshComponent();
			Component->SetSkeletalMeshAsset(Mesh);
			Component->SetWorldTransform(FTransform(FRotator(0.0, 90.0, 0.0), FVector(100.0, 20.0, 5.0), FVector(2.0)));
			Component->RefreshBoneTransforms();

			Socket = NewObject<USkeletalMeshSocket>(GetTransientPackage(), NAME_None, RF_Transient);
			Socket->SocketName = TEXT("SkeletalMeshSocketTest");
			Socket->BoneName = Bones.GetBoneName(SocketBoneIndex);
			Socket->RelativeLocation = FVector(1.0, 2.0, 3.0);
			Socket->RelativeRotation = FRotator(10.0, 20.0, 30.0);
			Socket->RelativeScale = FVector(1.5, 2.0, 0.5);
			return true;
		}

		ASkeletalMeshActor* SpawnActor(const FVector& Location) const
		{
			return WorldWrapper.GetTestWorld()->SpawnActor<ASkeletalMeshActor>(Location, FRotator::ZeroRotator);
		}

		FTransform GetBoneToWorld(int32 BoneIndex) const
		{
			return ReferencePose[BoneIndex] * Component->GetComponentTransform();
		}
	};

	/** A mesh and a skeleton that each have a root and one bone of their own. */
	struct FSocketOwners
	{
		USkeletalMesh* Mesh = NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient);
		USkeleton* Skeleton = NewObject<USkeleton>(GetTransientPackage(), NAME_None, RF_Transient);

		FSocketOwners()
		{
			{
				FReferenceSkeletonModifier Modifier(Mesh->GetRefSkeleton(), nullptr);
				Modifier.Add(FMeshBoneInfo(TEXT("Root"), TEXT("Root"), INDEX_NONE), FTransform::Identity);
				Modifier.Add(FMeshBoneInfo(TEXT("MeshBone"), TEXT("MeshBone"), 0), FTransform::Identity);
			}
			{
				FReferenceSkeletonModifier Modifier(Skeleton);
				Modifier.Add(FMeshBoneInfo(TEXT("Root"), TEXT("Root"), INDEX_NONE), FTransform::Identity);
				Modifier.Add(FMeshBoneInfo(TEXT("SkeletonBone"), TEXT("SkeletonBone"), 0), FTransform::Identity);
			}
			Mesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Skeleton);
		}
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshSocketTransformsTest,
	"System.Engine.SkeletalMesh.Socket.Transforms",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletalMeshSocketTransformsTest::RunTest(const FString& Parameters)
{
	FSocketTestScene Scene;
	if (!Scene.Create(*this))
	{
		return false;
	}

	USkeletalMeshSocket* Socket = Scene.Socket;
	const FTransform SocketToBone(Socket->RelativeRotation, Socket->RelativeLocation, Socket->RelativeScale);
	const FTransform Expected = SocketToBone * Scene.GetBoneToWorld(Scene.SocketBoneIndex);
	TestTrue(TEXT("The local transform has the socket's values"), Socket->GetSocketLocalTransform().Equals(SocketToBone, Tolerance));

	FMatrix Matrix = FMatrix::Identity;
	TestTrue(TEXT("The bone is found for the matrix"), Socket->GetSocketMatrix(Matrix, Scene.Component));
	TestTrue(TEXT("The matrix is the socket in the world"), Matrix.Equals(Expected.ToMatrixWithScale(), Tolerance));
	TestTrue(TEXT("The transform is the socket in the world"), Socket->GetSocketTransform(Scene.Component).Equals(Expected, Tolerance));
	TestTrue(TEXT("The location is the socket in the world"), Socket->GetSocketLocation(Scene.Component).Equals(Expected.GetLocation(), Tolerance));

	const FVector Offset(4.0, 5.0, 6.0);
	const FRotator OffsetRotation(0.0, 45.0, 0.0);
	TestTrue(TEXT("The bone is found for the matrix with an offset"), Socket->GetSocketMatrixWithOffset(Matrix, Scene.Component, Offset, OffsetRotation));
	TestTrue(TEXT("The offset is applied in the space of the socket"), Matrix.Equals(FTransform(OffsetRotation, Offset).ToMatrixWithScale() * Expected.ToMatrixWithScale(), Tolerance));

	Socket->BoneName = TEXT("NoSuchBone");
	const FMatrix Unwritten = FTransform(FVector(7.0, 8.0, 9.0)).ToMatrixWithScale();
	Matrix = Unwritten;
	TestFalse(TEXT("Unknown bone: no matrix"), Socket->GetSocketMatrix(Matrix, Scene.Component));
	TestFalse(TEXT("Unknown bone: no matrix with an offset"), Socket->GetSocketMatrixWithOffset(Matrix, Scene.Component, Offset, OffsetRotation));
	TestTrue(TEXT("Unknown bone: the matrix isn't written"), Matrix.Equals(Unwritten));
	TestTrue(TEXT("Unknown bone: the transform is the identity"), Socket->GetSocketTransform(Scene.Component).Equals(FTransform::Identity));
	TestTrue(TEXT("Unknown bone: the location is the component's"), Socket->GetSocketLocation(Scene.Component).Equals(Scene.Component->GetComponentLocation()));
	TestFalse(TEXT("No component: no matrix"), Socket->GetSocketMatrix(Matrix, nullptr));
	TestTrue(TEXT("No component: the matrix isn't written"), Matrix.Equals(Unwritten));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshSocketInitializeFromLocationTest,
	"System.Engine.SkeletalMesh.Socket.InitializeFromLocation",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletalMeshSocketInitializeFromLocationTest::RunTest(const FString& Parameters)
{
	FSocketTestScene Scene;
	if (!Scene.Create(*this))
	{
		return false;
	}

	const FVector Location = Scene.GetBoneToWorld(Scene.SocketBoneIndex).GetLocation() + FVector(0.5, 0.25, 0.0);
	const FVector Normal = FVector(1.0, 1.0, 0.0).GetSafeNormal();
	USkeletalMeshSocket* Socket = NewObject<USkeletalMeshSocket>(GetTransientPackage(), NAME_None, RF_Transient);
	Socket->InitializeSocketFromLocation(Scene.Component, Location, Normal);

	const int32 ChosenBone = Scene.Mesh->GetRefSkeleton().FindBoneIndex(Socket->BoneName);
	if (!TestTrue(TEXT("A bone of the mesh is chosen"), ChosenBone != INDEX_NONE))
	{
		return false;
	}
	double ClosestDistance = UE_BIG_NUMBER;
	for (int32 BoneIndex = 0; BoneIndex < Scene.ReferencePose.Num(); ++BoneIndex)
	{
		ClosestDistance = FMath::Min(ClosestDistance, FVector::Distance(Location, Scene.GetBoneToWorld(BoneIndex).GetLocation()));
	}
	TestEqual(TEXT("No other bone is closer"), FVector::Distance(Location, Scene.GetBoneToWorld(ChosenBone).GetLocation()), ClosestDistance, Tolerance);

	const FTransform SocketToWorld = Socket->GetSocketTransform(Scene.Component);
	TestTrue(TEXT("The socket is at the location"), SocketToWorld.GetLocation().Equals(Location, Tolerance));
	TestTrue(TEXT("The socket points along the normal"), SocketToWorld.GetUnitAxis(EAxis::X).Equals(Normal, Tolerance));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshSocketAttachActorTest,
	"System.Engine.SkeletalMesh.Socket.AttachActor",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletalMeshSocketAttachActorTest::RunTest(const FString& Parameters)
{
	FSocketTestScene Scene;
	if (!Scene.Create(*this))
	{
		return false;
	}

	// The component looks the socket up by name when it moves the attached actor, so the mesh must have it.
	TArray<TObjectPtr<USkeletalMeshSocket>>& MeshSockets = Scene.Mesh->GetPartial<FSkeletalMeshEngineData>().GetMeshOnlySocketList();
	MeshSockets.Add(Scene.Socket);
	ON_SCOPE_EXIT
	{
		MeshSockets.Remove(Scene.Socket);
	};

	ASkeletalMeshActor* Attached = Scene.SpawnActor(FVector(-500.0, 0.0, 0.0));
	if (!TestNotNull(TEXT("The actor to attach spawns"), Attached))
	{
		return false;
	}

	const FVector AttachedScale(3.0, 4.0, 5.0);
	Attached->SetActorScale3D(AttachedScale);
	TestTrue(TEXT("Another actor is attached"), Scene.Socket->AttachActor(Attached, Scene.Component));
	const USceneComponent* AttachedRoot = Attached->GetRootComponent();
	if (!TestNotNull(TEXT("The attached actor keeps its root component"), AttachedRoot))
	{
		return false;
	}
	TestTrue(TEXT("The parent is the component"), AttachedRoot->GetAttachParent() == Scene.Component);
	TestEqual(TEXT("The parent socket is the socket"), AttachedRoot->GetAttachSocketName(), Scene.Socket->SocketName);
	TestTrue(TEXT("The actor is at the socket"), Attached->GetActorLocation().Equals(Scene.Socket->GetSocketLocation(Scene.Component), Tolerance));
	TestTrue(TEXT("The actor is turned like the socket"), Attached->GetActorQuat().Equals(Scene.Socket->GetSocketTransform(Scene.Component).GetRotation(), Tolerance));
	TestTrue(TEXT("The actor keeps its own scale"), Attached->GetActorScale3D().Equals(AttachedScale, Tolerance));

	TestFalse(TEXT("The owner of the component isn't attached to itself"), Scene.Socket->AttachActor(Scene.Actor, Scene.Component));

	ASkeletalMeshActor* NotAttached = Scene.SpawnActor(FVector(-500.0, 0.0, 0.0));
	if (!TestNotNull(TEXT("The actor that isn't attached spawns"), NotAttached))
	{
		return false;
	}
	Scene.Socket->BoneName = TEXT("NoSuchBone");
	TestFalse(TEXT("Unknown bone: nothing is attached"), Scene.Socket->AttachActor(NotAttached, Scene.Component));
	TestTrue(TEXT("Unknown bone: the actor has no parent"), NotAttached->GetAttachParentActor() == nullptr);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshSocketSetParentTest,
	"System.Engine.SkeletalMesh.Socket.SetSocketParent",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletalMeshSocketSetParentTest::RunTest(const FString& Parameters)
{
	const FSocketOwners Owners;

	struct FCase
	{
		const TCHAR* Name;
		UObject* Owner;
		FName OwnBone;
		FName OtherBone;
	};
	const FCase Cases[] =
	{
		{ TEXT("Mesh"), Owners.Mesh, TEXT("MeshBone"), TEXT("SkeletonBone") },
		{ TEXT("Skeleton"), Owners.Skeleton, TEXT("SkeletonBone"), TEXT("MeshBone") },
	};

	AddExpectedErrorPlain(TEXT("does not contain any bone named"), EAutomationExpectedErrorFlags::Contains, UE_ARRAY_COUNT(Cases));
	AddExpectedErrorPlain(TEXT("No skeletal mesh asset given"), EAutomationExpectedErrorFlags::Contains, UE_ARRAY_COUNT(Cases));

	for (const FCase& Case : Cases)
	{
		USkeletalMeshSocket* Socket = NewObject<USkeletalMeshSocket>(Case.Owner, NAME_None, RF_Transient);
		Socket->BoneName = TEXT("Root");

		int32 NumChanges = 0;
		Socket->OnPropertyChanged().AddLambda([&NumChanges](const USkeletalMeshSocket*, const FProperty* Property)
		{
			if (Property && Property->GetFName() == GET_MEMBER_NAME_CHECKED(USkeletalMeshSocket, BoneName))
			{
				++NumChanges;
			}
		});

		Socket->SetSocketParent(Owners.Mesh, TEXT("Root"));
		TestEqual(FString::Printf(TEXT("%s: the same bone isn't a change"), Case.Name), NumChanges, 0);

		Socket->SetSocketParent(Owners.Mesh, Case.OtherBone);
		TestEqual(FString::Printf(TEXT("%s: a bone that the owner doesn't have is refused"), Case.Name), Socket->BoneName, FName(TEXT("Root")));
		Socket->SetSocketParent(nullptr, Case.OwnBone);
		TestEqual(FString::Printf(TEXT("%s: nothing changes without a mesh"), Case.Name), Socket->BoneName, FName(TEXT("Root")));
		TestEqual(FString::Printf(TEXT("%s: refused changes aren't announced"), Case.Name), NumChanges, 0);

		Socket->SetSocketParent(Owners.Mesh, Case.OwnBone);
		TestEqual(FString::Printf(TEXT("%s: a bone of the owner is set"), Case.Name), Socket->BoneName, Case.OwnBone);
		TestEqual(FString::Printf(TEXT("%s: the change is announced once"), Case.Name), NumChanges, 1);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshSocketEditTest,
	"System.Engine.SkeletalMesh.Socket.Edit",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletalMeshSocketEditTest::RunTest(const FString& Parameters)
{
	USkeletalMeshSocket* Source = NewObject<USkeletalMeshSocket>(GetTransientPackage(), NAME_None, RF_Transient);
	Source->SocketName = TEXT("Source");
	Source->BoneName = TEXT("Bone");
	Source->bForceAlwaysAnimated = false;
	const FTransform LocalTransform(FRotator(10.0, 20.0, 30.0), FVector(1.0, 2.0, 3.0), FVector(2.0, 3.0, 4.0));
	Source->SetSocketLocalTransform(LocalTransform);
	TestTrue(TEXT("The location is set"), Source->RelativeLocation.Equals(LocalTransform.GetLocation(), Tolerance));
	TestTrue(TEXT("The rotation is set"), Source->RelativeRotation.Equals(FRotator(10.0, 20.0, 30.0), Tolerance));
	TestTrue(TEXT("The scale is set"), Source->RelativeScale.Equals(LocalTransform.GetScale3D(), Tolerance));

	USkeletalMeshSocket* Copy = NewObject<USkeletalMeshSocket>(GetTransientPackage(), NAME_None, RF_Transient);
	Copy->CopyFrom(Source);
	Copy->CopyFrom(nullptr);
	TestEqual(TEXT("The socket name is copied"), Copy->SocketName, Source->SocketName);
	TestEqual(TEXT("The bone name is copied"), Copy->BoneName, Source->BoneName);
	TestEqual(TEXT("The location is copied"), Copy->RelativeLocation, Source->RelativeLocation);
	TestEqual(TEXT("The rotation is copied"), Copy->RelativeRotation, Source->RelativeRotation);
	TestEqual(TEXT("The scale is copied"), Copy->RelativeScale, Source->RelativeScale);
	TestFalse(TEXT("The animation flag is copied"), Copy->bForceAlwaysAnimated);

	const FProperty* Announced = nullptr;
	int32 NumChanges = 0;
	Copy->OnPropertyChanged().AddLambda([&Announced, &NumChanges](const USkeletalMeshSocket*, const FProperty* Property)
	{
		Announced = Property;
		++NumChanges;
	});
	FPropertyChangedEvent NoProperty(nullptr);
	Copy->PostEditChangeProperty(NoProperty);
	TestEqual(TEXT("An edit without a property isn't announced"), NumChanges, 0);

	FProperty* Property = USkeletalMeshSocket::StaticClass()->FindPropertyByName(GET_MEMBER_NAME_CHECKED(USkeletalMeshSocket, RelativeLocation));
	FPropertyChangedEvent LocationEdit(Property);
	Copy->PostEditChangeProperty(LocationEdit);
	TestEqual(TEXT("An edit of a property is announced once"), NumChanges, 1);
	TestTrue(TEXT("The edited property is announced"), Property != nullptr && Announced == Property);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshSocketSerializeTest,
	"System.Engine.SkeletalMesh.Socket.Serialize",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletalMeshSocketSerializeTest::RunTest(const FString& Parameters)
{
	USkeletalMeshSocket* Source = NewObject<USkeletalMeshSocket>(GetTransientPackage(), NAME_None, RF_Transient);
	Source->BoneName = TEXT("Bone");
	Source->RelativeLocation = FVector(1.0, 2.0, 3.0);
	Source->RelativeScale = FVector(2.0, 3.0, 4.0);

	TArray<uint8> Bytes;
	{
		FMemoryWriter Writer(Bytes, /*bIsPersistent=*/ true);
		FObjectAndNameAsStringProxyArchive Archive(Writer, /*bInLoadIfFindFails=*/ false);
		Source->Serialize(Archive);
	}

	auto Load = [&Bytes](int32 FrameworkVersion)
	{
		USkeletalMeshSocket* Loaded = NewObject<USkeletalMeshSocket>(GetTransientPackage(), NAME_None, RF_Transient);
		FMemoryReader Reader(Bytes, /*bIsPersistent=*/ true);
		FObjectAndNameAsStringProxyArchive Archive(Reader, /*bInLoadIfFindFails=*/ false);
		Archive.SetCustomVersion(FFrameworkObjectVersion::GUID, FrameworkVersion, TEXT("FrameworkVer"));
		Loaded->Serialize(Archive);
		return Loaded;
	};

	const USkeletalMeshSocket* Current = Load(FFrameworkObjectVersion::LatestVersion);
	TestEqual(TEXT("Current data: the bone name is loaded"), Current->BoneName, Source->BoneName);
	TestEqual(TEXT("Current data: the scale is loaded"), Current->RelativeScale, Source->RelativeScale);

	const USkeletalMeshSocket* Old = Load(FFrameworkObjectVersion::MeshSocketScaleUtilization - 1);
	TestEqual(TEXT("Data from before the scale was used: the location is loaded"), Old->RelativeLocation, Source->RelativeLocation);
	TestEqual(TEXT("Data from before the scale was used: the scale is one"), Old->RelativeScale, FVector::OneVector);
	return true;
}
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
