// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Animation/BoneReference.h"
#include "Misc/AutomationTest.h"
#include "Serialization/BufferArchive.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/ObjectAndNameAsStringProxyArchive.h"
#include "UObject/Class.h"
#include "UObject/UObjectGlobals.h"

#if WITH_DEV_AUTOMATION_TESTS

// Assets save the path of the struct in the type of each property that has one
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FBoneReferenceScriptPathTest, "System.AnimationCore.BoneReference.ScriptPath", EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::SmokeFilter)
bool FBoneReferenceScriptPathTest::RunTest(const FString& Parameters)
{
	TestEqual(TEXT("Path of the struct"), FBoneReference::StaticStruct()->GetPathName(), FString(TEXT("/Script/Engine.BoneReference")));
	TestTrue(TEXT("The path finds the struct"), FindObject<UScriptStruct>(nullptr, TEXT("/Script/Engine.BoneReference")) == FBoneReference::StaticStruct());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FBoneReferenceSerializeTest, "System.AnimationCore.BoneReference.Serialize", EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::SmokeFilter)
bool FBoneReferenceSerializeTest::RunTest(const FString& Parameters)
{
	FBoneReference Saved(TEXT("spine_01"));
	Saved.BoneIndex = 7;
	Saved.CachedCompactPoseIndex = FCompactPoseBoneIndex(3);

	// Properties, as assets save it. Only the name is saved.
	{
		FBufferArchive Buffer;
		FObjectAndNameAsStringProxyArchive Writer(Buffer, false);
		FBoneReference::StaticStruct()->SerializeItem(Writer, &Saved, nullptr);

		FBoneReference Loaded;
		FMemoryReader Memory(Buffer);
		FObjectAndNameAsStringProxyArchive Reader(Memory, false);
		FBoneReference::StaticStruct()->SerializeItem(Reader, &Loaded, nullptr);
		TestEqual(TEXT("Name from properties"), Loaded.BoneName, Saved.BoneName);
		TestFalse(TEXT("The index isn't saved with the properties"), Loaded.HasValidSetup());
		TestEqual(TEXT("The properties are read to the end"), Memory.Tell(), Memory.TotalSize());
	}

	// The archive operator writes the name alone
	{
		FBufferArchive Buffer;
		FObjectAndNameAsStringProxyArchive Writer(Buffer, false);
		Writer << Saved;

		FBufferArchive NameBuffer;
		FObjectAndNameAsStringProxyArchive NameWriter(NameBuffer, false);
		static_cast<FArchive&>(NameWriter) << Saved.BoneName;
		TestTrue(TEXT("The operator writes the same bytes as the name"), static_cast<const TArray<uint8>&>(Buffer) == static_cast<const TArray<uint8>&>(NameBuffer));

		FBoneReference Loaded;
		FMemoryReader Memory(Buffer);
		FObjectAndNameAsStringProxyArchive Reader(Memory, false);
		Reader << Loaded;
		TestEqual(TEXT("Name from the operator"), Loaded.BoneName, Saved.BoneName);
		TestEqual(TEXT("The operator reads to the end"), Memory.Tell(), Memory.TotalSize());
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
