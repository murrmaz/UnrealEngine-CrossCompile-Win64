// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Animation/Skeleton.h"
#include "BoneWeights.h"
#include "Containers/Array.h"
#include "Containers/Map.h"
#include "DynamicMesh/DynamicBoneAttribute.h"
#include "DynamicMesh/DynamicMesh3.h"
#include "DynamicMesh/DynamicMeshAttributeSet.h"
#include "DynamicMesh/DynamicVertexSkinWeightsAttribute.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAssetCommon.h"
#include "GeometryScript/GeometryScriptTypes.h"
#include "GeometryScript/MeshAssetFunctions.h"
#include "GeometryScript/MeshPrimitiveFunctions.h"
#include "Math/IntVector.h"
#include "Math/Vector.h"
#include "MeshDescription.h"
#include "Misc/AutomationTest.h"
#include "ReferenceSkeleton.h"
#include "SkeletalMeshAttributes.h"
#include "SkeletalMeshEngineData.h"
#include "UDynamicMesh.h"
#include "UObject/Package.h"

namespace UE::GeometryScriptTests::SkeletalMeshWeightsLocals
{

using namespace UE::Geometry;
using UE::AnimationCore::FBoneWeight;
using UE::AnimationCore::FBoneWeights;

const FName BoneNames[] = { FName("Root"), FName("BoneA"), FName("BoneB"), FName("BoneC") };
constexpr int32 BoneParents[] = { INDEX_NONE, 0, 0, 0 };
constexpr int32 NumBones = UE_ARRAY_COUNT(BoneNames);

// Raw weights per bone. Each case sums to 65535. All but the first three have bones with equal weights.
constexpr uint16 WeightCases[][NumBones] = {
	{ 65535, 0, 0, 0 },
	{ 40000, 25535, 0, 0 },
	{ 40000, 20000, 5535, 0 },
	{ 64845, 345, 345, 0 },
	{ 21845, 21845, 21845, 0 },
	{ 16384, 16384, 16384, 16383 },
	{ 30000, 11845, 11845, 11845 },
	{ 40000, 24845, 345, 345 },
};

// Makes a sphere whose vertices cycle through WeightCases
static UDynamicMesh* MakeTiedWeightsMesh()
{
	UDynamicMesh* const Mesh = NewObject<UDynamicMesh>();
	UGeometryScriptLibrary_MeshPrimitiveFunctions::AppendSphereLatLong(
		Mesh, FGeometryScriptPrimitiveOptions(), FTransform::Identity, 50.0f, 16, 16, EGeometryScriptPrimitiveOriginMode::Center);

	Mesh->EditMesh([](FDynamicMesh3& EditMesh)
	{
		FDynamicMeshAttributeSet* const Attributes = EditMesh.Attributes();
		Attributes->EnableBones(NumBones);
		for (int32 BoneIndex = 0; BoneIndex < NumBones; ++BoneIndex)
		{
			Attributes->GetBoneNames()->SetValue(BoneIndex, BoneNames[BoneIndex]);
			Attributes->GetBoneParentIndices()->SetValue(BoneIndex, BoneParents[BoneIndex]);
		}

		FDynamicMeshVertexSkinWeightsAttribute* const Weights = new FDynamicMeshVertexSkinWeightsAttribute(&EditMesh);
		for (const int32 VertexID : EditMesh.VertexIndicesItr())
		{
			TArray<FBoneWeight, TInlineAllocator<NumBones>> VertexWeights;
			for (int32 BoneIndex = 0; BoneIndex < NumBones; ++BoneIndex)
			{
				const uint16 RawWeight = WeightCases[VertexID % UE_ARRAY_COUNT(WeightCases)][BoneIndex];
				if (RawWeight > 0)
				{
					VertexWeights.Emplace(static_cast<FBoneIndexType>(BoneIndex), RawWeight);
				}
			}
			Weights->SetValue(VertexID, FBoneWeights::Create(VertexWeights));
		}
		Attributes->AttachSkinWeightsAttribute(FSkeletalMeshAttributes::DefaultSkinWeightProfileName, Weights);
	});

	return Mesh;
}

static USkeletalMesh* MakeEmptySkeletalMesh()
{
	// CopyMeshToSkeletalMesh rejects assets under /Engine/, including the transient package
	UPackage* const Package = CreatePackage(TEXT("/Temp/GeometryScriptTests/SkeletalMeshWeights"));
	Package->SetFlags(RF_Transient);

	USkeleton* const Skeleton = NewObject<USkeleton>(Package, NAME_None, RF_Transient);
	USkeletalMesh* const SkeletalMesh = NewObject<USkeletalMesh>(Package, NAME_None, RF_Transient);
	SkeletalMesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Skeleton);
	{
		FReferenceSkeletonModifier SkeletonModifier(Skeleton);
		FReferenceSkeletonModifier MeshModifier(SkeletalMesh->GetRefSkeleton(), Skeleton);
		for (int32 BoneIndex = 0; BoneIndex < NumBones; ++BoneIndex)
		{
			const FMeshBoneInfo BoneInfo(BoneNames[BoneIndex], BoneNames[BoneIndex].ToString(), BoneParents[BoneIndex]);
			SkeletonModifier.Add(BoneInfo, FTransform::Identity);
			MeshModifier.Add(BoneInfo, FTransform::Identity);
		}
	}

	const FName SlotName("Slot0");
	SkeletalMesh->SetMaterials({ FSkeletalMaterial(nullptr, SlotName, SlotName) });
	return SkeletalMesh;
}

static UDynamicMesh* ReadLOD0(FAutomationTestBase& Test, USkeletalMesh* SkeletalMesh, EGeometryScriptLODType LODType)
{
	FGeometryScriptMeshReadLOD RequestedLOD;
	RequestedLOD.LODType = LODType;

	UDynamicMesh* const Mesh = NewObject<UDynamicMesh>();
	EGeometryScriptOutcomePins Outcome = EGeometryScriptOutcomePins::Failure;
	UGeometryScriptLibrary_StaticMeshFunctions::CopyMeshFromSkeletalMesh(SkeletalMesh, Mesh, FGeometryScriptCopyMeshFromAssetOptions(), RequestedLOD, Outcome);
	Test.TestTrue(TEXT("Read succeeded"), Outcome == EGeometryScriptOutcomePins::Success);
	return Mesh;
}

// Raw weight per bone of the vertices at each position
using FWeightsPerPosition = TMap<FVector3d, FIntVector4>;

static FWeightsPerPosition GetWeightsPerPosition(const UDynamicMesh* Mesh)
{
	FWeightsPerPosition WeightsPerPosition;
	Mesh->ProcessMesh([&WeightsPerPosition](const FDynamicMesh3& ReadMesh)
	{
		const FDynamicMeshVertexSkinWeightsAttribute* const Weights = ReadMesh.Attributes()->GetSkinWeightsAttribute(FSkeletalMeshAttributes::DefaultSkinWeightProfileName);
		for (const int32 VertexID : ReadMesh.VertexIndicesItr())
		{
			FBoneWeights VertexWeights;
			Weights->GetValue(VertexID, VertexWeights);
			FIntVector4 WeightPerBone(0, 0, 0, 0);
			for (const FBoneWeight Weight : VertexWeights)
			{
				WeightPerBone[Weight.GetBoneIndex()] = Weight.GetRawWeight();
			}
			WeightsPerPosition.Add(ReadMesh.GetVertex(VertexID), WeightPerBone);
		}
	});
	return WeightsPerPosition;
}

static int32 CountChangedWeights(const FWeightsPerPosition& Expected, const FWeightsPerPosition& Actual)
{
	int32 NumChanged = FMath::Abs(Expected.Num() - Actual.Num());
	for (const TPair<FVector3d, FIntVector4>& ExpectedWeights : Expected)
	{
		const FIntVector4* const ActualWeights = Actual.Find(ExpectedWeights.Key);
		NumChanged += (ActualWeights && *ActualWeights == ExpectedWeights.Value) ? 0 : 1;
	}
	return NumChanged;
}

} // namespace UE::GeometryScriptTests::SkeletalMeshWeightsLocals


IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGeometryScriptCopyMeshToSkeletalMeshEqualWeightsRoundTripTest,
	"GeometryScript.MeshAssets.CopyMeshToSkeletalMesh.EqualSkinWeightsRoundTrip",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FGeometryScriptCopyMeshToSkeletalMeshEqualWeightsRoundTripTest::RunTest(const FString& Parameters)
{
	using namespace UE::GeometryScriptTests::SkeletalMeshWeightsLocals;

	USkeletalMesh* const SkeletalMesh = MakeEmptySkeletalMesh();
	FGeometryScriptCopyMeshToAssetOptionsV2 CopyOptions;
	CopyOptions.bEmitTransaction = false;
	EGeometryScriptOutcomePins Outcome = EGeometryScriptOutcomePins::Failure;
	UGeometryScriptLibrary_StaticMeshFunctions::CopyMeshToSkeletalMeshV2(MakeTiedWeightsMesh(), SkeletalMesh, CopyOptions, FGeometryScriptMeshWriteLOD(), Outcome);
	UTEST_TRUE("LOD0 was written", Outcome == EGeometryScriptOutcomePins::Success);

	const FWeightsPerPosition SourceWeights = GetWeightsPerPosition(ReadLOD0(*this, SkeletalMesh, EGeometryScriptLODType::SourceModel));
	const FWeightsPerPosition RenderWeights = GetWeightsPerPosition(ReadLOD0(*this, SkeletalMesh, EGeometryScriptLODType::RenderData));
	UTEST_TRUE("LOD0 has source and render weights", SourceWeights.Num() > 0 && RenderWeights.Num() > 0);

	// Bones with equal weights cycle through as many orders as there are of them
	constexpr int32 NumRoundTrips = 4;
	for (int32 RoundTrip = 1; RoundTrip <= NumRoundTrips; ++RoundTrip)
	{
		UDynamicMesh* const SourceMesh = ReadLOD0(*this, SkeletalMesh, EGeometryScriptLODType::SourceModel);
		Outcome = EGeometryScriptOutcomePins::Failure;
		UGeometryScriptLibrary_StaticMeshFunctions::CopyMeshToSkeletalMeshV2(SourceMesh, SkeletalMesh, CopyOptions, FGeometryScriptMeshWriteLOD(), Outcome);
		UTEST_TRUE("LOD0 was written back", Outcome == EGeometryScriptOutcomePins::Success);

		const FWeightsPerPosition WrittenSourceWeights = GetWeightsPerPosition(ReadLOD0(*this, SkeletalMesh, EGeometryScriptLODType::SourceModel));
		const FWeightsPerPosition WrittenRenderWeights = GetWeightsPerPosition(ReadLOD0(*this, SkeletalMesh, EGeometryScriptLODType::RenderData));
		TestEqual(FString::Printf(TEXT("Round trip %d: positions with changed source weights"), RoundTrip), CountChangedWeights(SourceWeights, WrittenSourceWeights), 0);
		TestEqual(FString::Printf(TEXT("Round trip %d: positions with changed render weights"), RoundTrip), CountChangedWeights(RenderWeights, WrittenRenderWeights), 0);
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
