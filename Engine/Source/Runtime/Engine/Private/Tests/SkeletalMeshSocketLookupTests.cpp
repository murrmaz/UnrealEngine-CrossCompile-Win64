// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreTypes.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Animation/Skeleton.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkeletalMeshSocket.h"
#include "Misc/AutomationTest.h"
#include "ReferenceSkeleton.h"
#include "SkeletalMeshEngineData.h"
#include "UObject/Package.h"

/**
 * Finds the sockets of a mesh and its skeleton. Games look them up in a map that RebuildSocketMap fills, the editor in the socket lists.
 * Both must give the same results, so run this test in a game too.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshSocketLookupTest, "System.Engine.SkeletalMesh.SocketLookup", EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)
bool FSkeletalMeshSocketLookupTest::RunTest(const FString& Parameters)
{
	USkeletalMesh* Mesh = NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	{
		FReferenceSkeletonModifier Modifier(Mesh->GetRefSkeleton(), nullptr);
		Modifier.Add(FMeshBoneInfo(TEXT("Root"), TEXT("Root"), INDEX_NONE), FTransform::Identity);
		Modifier.Add(FMeshBoneInfo(TEXT("Child"), TEXT("Child"), 0), FTransform::Identity);
	}
	USkeleton* Skeleton = NewObject<USkeleton>(GetTransientPackage(), NAME_None, RF_Transient);
	FSkeletalMeshEngineData& Data = Mesh->GetPartial<FSkeletalMeshEngineData>();
	Data.SetSkeleton(Skeleton);

	auto MakeSocket = [](UObject* Outer, FName Name, FName Bone, double X)
	{
		USkeletalMeshSocket* Socket = NewObject<USkeletalMeshSocket>(Outer);
		Socket->SocketName = Name;
		Socket->BoneName = Bone;
		Socket->RelativeLocation = FVector(X, 0.0, 0.0);
		return Socket;
	};
	USkeletalMeshSocket* MeshSocket = MakeSocket(Mesh, TEXT("OnMesh"), TEXT("Child"), 1.0);
	USkeletalMeshSocket* SharedSocket = MakeSocket(Mesh, TEXT("OnBoth"), TEXT("Root"), 2.0);
	USkeletalMeshSocket* HiddenSocket = MakeSocket(Skeleton, TEXT("OnBoth"), TEXT("Child"), 3.0);
	USkeletalMeshSocket* SkeletonSocket = MakeSocket(Skeleton, TEXT("OnSkeleton"), TEXT("Child"), 4.0);
	Data.GetMeshOnlySocketList().Append({ MeshSocket, SharedSocket });
	Skeleton->Sockets.Append({ HiddenSocket, SkeletonSocket });
	Data.RebuildSocketMap();

	struct FExpected
	{
		FName Name;
		USkeletalMeshSocket* Socket;
		int32 Index;
		int32 BoneIndex;
		double X;
	};
	const FExpected ExpectedSockets[] =
	{
		{ TEXT("OnMesh"), MeshSocket, 0, 1, 1.0 },
		{ TEXT("OnBoth"), SharedSocket, 1, 0, 2.0 },
		{ TEXT("OnSkeleton"), SkeletonSocket, 3, 1, 4.0 },
		{ TEXT("Missing"), nullptr, INDEX_NONE, INDEX_NONE, 0.0 },
		{ NAME_None, nullptr, INDEX_NONE, INDEX_NONE, 0.0 },
	};
	for (const FExpected& Expected : ExpectedSockets)
	{
		const FString Name = Expected.Name.ToString();
		TestTrue(FString::Printf(TEXT("FindSocket %s"), *Name), Data.FindSocket(Expected.Name) == Expected.Socket);

		int32 Index = 100;
		TestTrue(FString::Printf(TEXT("FindSocketAndIndex %s"), *Name), Data.FindSocketAndIndex(Expected.Name, Index) == Expected.Socket);
		TestEqual(FString::Printf(TEXT("Index of %s"), *Name), Index, Expected.Index);

		FTransform Transform(FVector(100.0));
		int32 BoneIndex = 100;
		Index = 100;
		TestTrue(FString::Printf(TEXT("FindSocketInfo %s"), *Name), Data.FindSocketInfo(Expected.Name, Transform, BoneIndex, Index) == Expected.Socket);
		TestEqual(FString::Printf(TEXT("Info index of %s"), *Name), Index, Expected.Index);
		TestEqual(FString::Printf(TEXT("Bone index of %s"), *Name), BoneIndex, Expected.BoneIndex);
		TestEqual(FString::Printf(TEXT("Transform of %s"), *Name), Transform.GetLocation(), FVector(Expected.X, 0.0, 0.0));
	}
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
