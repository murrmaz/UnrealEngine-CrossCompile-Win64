// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Animation/Skeleton.h"
#include "BoneWeights.h"
#include "DynamicMesh/DynamicBoneAttribute.h"
#include "DynamicMesh/DynamicMesh3.h"
#include "DynamicMesh/DynamicMeshAttributeSet.h"
#include "DynamicMesh/DynamicVertexSkinWeightsAttribute.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAssetCommon.h"
#include "GeometryScript/GeometryScriptTypes.h"
#include "GeometryScript/MeshAssetFunctions.h"
#include "GeometryScript/MeshPrimitiveFunctions.h"
#include "Misc/AutomationTest.h"
#include "ReferenceSkeleton.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "SkeletalMeshAttributes.h"
#include "SkeletalMeshEngineData.h"
#include "SkeletalMeshLODRenderDataToDynamicMesh.h"
#include "UDynamicMesh.h"
#include "UObject/Package.h"

namespace UE::GeometryScriptTests::SkeletalMeshLODReadLocals
{

using namespace UE::Geometry;
using UE::AnimationCore::FBoneWeights;

const FName MorphTargetName("Bulge");
const FName ProfileName("Alt");
const FName SameAsBaseProfileName("Same");
// No vertex is weighted to Unused, so it is missing from section bone maps and Spine's section bone index differs from its skeleton index
constexpr int32 RootBone = 0;
constexpr int32 SpineBone = 2;
const FName BoneNames[] = { FName("Root"), FName("Unused"), FName("Spine") };
constexpr int32 BoneParents[] = { INDEX_NONE, RootBone, RootBone };
constexpr float ProfileRootWeight = 0.75f;

static FVector3f MorphDeltaAt(const FVector3d& Position)
{
	return FVector3f(0.0f, 0.0f, 10.0f + 0.1f * static_cast<float>(Position.X));
}

static FBoneWeights SingleBoneWeights(int32 BoneIndex)
{
	FBoneWeights Weights;
	Weights.SetBoneWeight(UE::AnimationCore::FBoneWeight(static_cast<FBoneIndexType>(BoneIndex), 1.0f), UE::AnimationCore::FBoneWeightsSettings());
	return Weights;
}

static FBoneWeights ProfileOverrideWeights()
{
	const UE::AnimationCore::FBoneWeight Weights[] = {
		UE::AnimationCore::FBoneWeight(static_cast<FBoneIndexType>(RootBone), ProfileRootWeight),
		UE::AnimationCore::FBoneWeight(static_cast<FBoneIndexType>(SpineBone), 1.0f - ProfileRootWeight)
	};
	return FBoneWeights::Create(Weights);
}

// Makes a sphere bound to Spine, with a "Bulge" morph target that varies with X.
// The "Alt" profile overrides the +X half with ProfileOverrideWeights. The "Same" profile equals the base weights.
static UDynamicMesh* MakeSourceMesh()
{
	UDynamicMesh* const Mesh = NewObject<UDynamicMesh>();
	UGeometryScriptLibrary_MeshPrimitiveFunctions::AppendSphereLatLong(
		Mesh, FGeometryScriptPrimitiveOptions(), FTransform::Identity, 50.0f, 16, 16, EGeometryScriptPrimitiveOriginMode::Center);

	Mesh->EditMesh([](FDynamicMesh3& EditMesh)
	{
		FDynamicMeshAttributeSet* const Attributes = EditMesh.Attributes();
		Attributes->EnableBones(UE_ARRAY_COUNT(BoneNames));
		for (int32 BoneIndex = 0; BoneIndex < UE_ARRAY_COUNT(BoneNames); ++BoneIndex)
		{
			Attributes->GetBoneNames()->SetValue(BoneIndex, BoneNames[BoneIndex]);
			Attributes->GetBoneParentIndices()->SetValue(BoneIndex, BoneParents[BoneIndex]);
		}

		FDynamicMeshVertexSkinWeightsAttribute* const DefaultWeights = new FDynamicMeshVertexSkinWeightsAttribute(&EditMesh);
		FDynamicMeshVertexSkinWeightsAttribute* const ProfileWeights = new FDynamicMeshVertexSkinWeightsAttribute(&EditMesh);
		FDynamicMeshVertexSkinWeightsAttribute* const SameAsBaseWeights = new FDynamicMeshVertexSkinWeightsAttribute(&EditMesh);
		FDynamicMeshMorphTargetAttribute* const MorphTarget = new FDynamicMeshMorphTargetAttribute(&EditMesh);
		for (const int32 VertexID : EditMesh.VertexIndicesItr())
		{
			const FVector3d Position = EditMesh.GetVertex(VertexID);
			DefaultWeights->SetValue(VertexID, SingleBoneWeights(SpineBone));
			ProfileWeights->SetValue(VertexID, Position.X > 0.0 ? ProfileOverrideWeights() : SingleBoneWeights(SpineBone));
			SameAsBaseWeights->SetValue(VertexID, SingleBoneWeights(SpineBone));
			MorphTarget->SetValue(VertexID, MorphDeltaAt(Position));
		}
		Attributes->AttachSkinWeightsAttribute(FSkeletalMeshAttributes::DefaultSkinWeightProfileName, DefaultWeights);
		Attributes->AttachSkinWeightsAttribute(ProfileName, ProfileWeights);
		Attributes->AttachSkinWeightsAttribute(SameAsBaseProfileName, SameAsBaseWeights);
		Attributes->AttachMorphTargetAttribute(MorphTargetName, MorphTarget);
	});

	return Mesh;
}

// Makes a skeletal mesh with SourceMesh as LOD0 and a generated LOD1 reduced from it
static USkeletalMesh* MakeSkeletalMeshWithGeneratedLOD(FAutomationTestBase& Test, UDynamicMesh* SourceMesh)
{
	// CopyMeshToSkeletalMesh rejects assets under /Engine/, including the transient package
	UPackage* const Package = CreatePackage(TEXT("/Temp/GeometryScriptTests/SkeletalMeshLODRead"));
	Package->SetFlags(RF_Transient);

	USkeleton* const Skeleton = NewObject<USkeleton>(Package, NAME_None, RF_Transient);
	USkeletalMesh* const SkeletalMesh = NewObject<USkeletalMesh>(Package, NAME_None, RF_Transient);
	SkeletalMesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Skeleton);
	{
		FReferenceSkeletonModifier SkeletonModifier(Skeleton);
		FReferenceSkeletonModifier MeshModifier(SkeletalMesh->GetRefSkeleton(), Skeleton);
		for (int32 BoneIndex = 0; BoneIndex < UE_ARRAY_COUNT(BoneNames); ++BoneIndex)
		{
			const FMeshBoneInfo BoneInfo(BoneNames[BoneIndex], BoneNames[BoneIndex].ToString(), BoneParents[BoneIndex]);
			SkeletonModifier.Add(BoneInfo, FTransform::Identity);
			MeshModifier.Add(BoneInfo, FTransform::Identity);
		}
	}
	SkeletalMesh->SetMaterials({ FSkeletalMaterial(nullptr, FName("Slot0"), FName("Slot0")) });

	FGeometryScriptCopyMeshToAssetOptionsV2 CopyOptions;
	CopyOptions.bEmitTransaction = false;
	CopyOptions.bDeferMeshPostEditChange = true;
	EGeometryScriptOutcomePins Outcome = EGeometryScriptOutcomePins::Failure;
	UGeometryScriptLibrary_StaticMeshFunctions::CopyMeshToSkeletalMeshV2(SourceMesh, SkeletalMesh, CopyOptions, FGeometryScriptMeshWriteLOD(), Outcome);
	if (!Test.TestTrue(TEXT("LOD0 was written"), Outcome == EGeometryScriptOutcomePins::Success))
	{
		return nullptr;
	}

	FSkeletalMeshLODInfo& GeneratedLODInfo = SkeletalMesh->AddLODInfo();
	SkeletalMesh->GetImportedModel()->LODModels.Add(new FSkeletalMeshLODModel);
	GeneratedLODInfo.ReductionSettings.BaseLOD = 0;
	GeneratedLODInfo.ReductionSettings.NumOfTrianglesPercentage = 0.5f;
	// Reduced LODs only get morph targets with remapping on
	GeneratedLODInfo.ReductionSettings.bRemapMorphTargets = true;
	GeneratedLODInfo.bHasBeenSimplified = true;

	// Building LOD0 regenerates LOD1 from it
	SkeletalMesh->PostEditChange();

	const bool bHasGeneratedLOD = SkeletalMesh->GetLODNum() == 2
		&& !SkeletalMesh->HasMeshDescription(1)
		&& SkeletalMesh->GetImportedModel()->LODModels[1].NumVertices > 0
		&& SkeletalMesh->GetImportedModel()->LODModels[1].IndexBuffer.Num() < SkeletalMesh->GetImportedModel()->LODModels[0].IndexBuffer.Num();
	if (!Test.TestTrue(TEXT("LOD1 was generated by reduction. Requires the SkeletalReduction plugin."), bHasGeneratedLOD))
	{
		return nullptr;
	}

	const FSkeletalMeshRenderData* const RenderData = SkeletalMesh->GetResourceForRendering();
	for (int32 LODIndex = 0; LODIndex < 2; ++LODIndex)
	{
		bool bBoneMapRemaps = false;
		for (const FSkelMeshRenderSection& Section : RenderData->LODRenderData[LODIndex].RenderSections)
		{
			for (int32 SectionBoneIndex = 0; SectionBoneIndex < Section.BoneMap.Num(); ++SectionBoneIndex)
			{
				bBoneMapRemaps |= Section.BoneMap[SectionBoneIndex] != SectionBoneIndex;
			}
		}
		if (!Test.TestTrue(FString::Printf(TEXT("LOD%d section bone maps remap bone indices"), LODIndex), bBoneMapRemaps))
		{
			return nullptr;
		}
	}
	return SkeletalMesh;
}

static UDynamicMesh* ReadLOD(FAutomationTestBase& Test, USkeletalMesh* SkeletalMesh, EGeometryScriptLODType LODType, int32 LODIndex)
{
	FGeometryScriptCopyMeshFromAssetOptions ReadOptions;
	FGeometryScriptMeshReadLOD RequestedLOD;
	RequestedLOD.LODType = LODType;
	RequestedLOD.LODIndex = LODIndex;

	UDynamicMesh* const Mesh = NewObject<UDynamicMesh>();
	EGeometryScriptOutcomePins Outcome = EGeometryScriptOutcomePins::Failure;
	UGeometryScriptLibrary_StaticMeshFunctions::CopyMeshFromSkeletalMesh(SkeletalMesh, Mesh, ReadOptions, RequestedLOD, Outcome);
	Test.TestTrue(TEXT("Read succeeded"), Outcome == EGeometryScriptOutcomePins::Success);
	return Mesh;
}

static float GetBoneWeight(const FBoneWeights& Weights, int32 BoneIndex)
{
	const int32 EntryIndex = Weights.FindWeightIndexByBone(static_cast<FBoneIndexType>(BoneIndex));
	return EntryIndex == INDEX_NONE ? 0.0f : Weights[EntryIndex].GetWeight();
}

static bool HasRootWeight(const FBoneWeights& Weights, float RootWeight)
{
	constexpr float WeightTolerance = 0.01f;
	return FMath::IsNearlyEqual(GetBoneWeight(Weights, RootBone), RootWeight, WeightTolerance)
		&& FMath::IsNearlyEqual(GetBoneWeight(Weights, SpineBone), 1.0f - RootWeight, WeightTolerance);
}

// Checks every vertex's default weights, both profiles' weights and morph delta against the source mesh.
// Skips the "Alt" profile check for vertices within ProfileBoundaryMargin of X = 0, where that profile changes.
static void TestSkinningAndMorphTarget(FAutomationTestBase& Test, const TCHAR* What, const FDynamicMesh3& Mesh, double ProfileBoundaryMargin, float MorphTolerance)
{
	if (!Test.TestTrue(FString::Printf(TEXT("%s: has attributes"), What), Mesh.HasAttributes() && Mesh.VertexCount() > 0))
	{
		return;
	}

	const FDynamicMeshAttributeSet* const Attributes = Mesh.Attributes();
	const FDynamicMeshVertexSkinWeightsAttribute* const DefaultWeights = Attributes->GetSkinWeightsAttribute(FSkeletalMeshAttributes::DefaultSkinWeightProfileName);
	const FDynamicMeshVertexSkinWeightsAttribute* const ProfileWeights = Attributes->GetSkinWeightsAttribute(ProfileName);
	const FDynamicMeshVertexSkinWeightsAttribute* const SameAsBaseWeights = Attributes->GetSkinWeightsAttribute(SameAsBaseProfileName);
	const FDynamicMeshMorphTargetAttribute* const MorphTarget = Attributes->GetMorphTargetAttribute(MorphTargetName);
	Test.TestNotNull(FString::Printf(TEXT("%s: has default skin weights"), What), DefaultWeights);
	Test.TestNotNull(FString::Printf(TEXT("%s: has skin weight profile"), What), ProfileWeights);
	Test.TestNotNull(FString::Printf(TEXT("%s: has skin weight profile equal to the base weights"), What), SameAsBaseWeights);
	Test.TestNotNull(FString::Printf(TEXT("%s: has morph target"), What), MorphTarget);
	if (!DefaultWeights || !ProfileWeights || !SameAsBaseWeights || !MorphTarget)
	{
		return;
	}

	int32 NumWrongDefaultWeights = 0;
	int32 NumWrongSameAsBaseWeights = 0;
	int32 NumWrongOverrideWeights = 0;
	int32 NumWrongFallbackWeights = 0;
	int32 NumOverrideVertices = 0;
	int32 NumFallbackVertices = 0;
	int32 NumWrongMorphDeltas = 0;
	for (const int32 VertexID : Mesh.VertexIndicesItr())
	{
		const FVector3d Position = Mesh.GetVertex(VertexID);

		FBoneWeights Weights;
		DefaultWeights->GetValue(VertexID, Weights);
		NumWrongDefaultWeights += HasRootWeight(Weights, 0.0f) ? 0 : 1;
		SameAsBaseWeights->GetValue(VertexID, Weights);
		NumWrongSameAsBaseWeights += HasRootWeight(Weights, 0.0f) ? 0 : 1;

		ProfileWeights->GetValue(VertexID, Weights);
		if (Position.X > ProfileBoundaryMargin)
		{
			++NumOverrideVertices;
			NumWrongOverrideWeights += HasRootWeight(Weights, ProfileRootWeight) ? 0 : 1;
		}
		else if (Position.X < -ProfileBoundaryMargin)
		{
			++NumFallbackVertices;
			NumWrongFallbackWeights += HasRootWeight(Weights, 0.0f) ? 0 : 1;
		}

		FVector3f Delta;
		MorphTarget->GetValue(VertexID, Delta);
		NumWrongMorphDeltas += Delta.Equals(MorphDeltaAt(Position), MorphTolerance) ? 0 : 1;
	}
	Test.TestEqual(FString::Printf(TEXT("%s: vertices with wrong default weights"), What), NumWrongDefaultWeights, 0);
	Test.TestEqual(FString::Printf(TEXT("%s: vertices with wrong weights in the profile equal to the base weights"), What), NumWrongSameAsBaseWeights, 0);
	Test.TestTrue(FString::Printf(TEXT("%s: profile has overridden and base-weight vertices to check"), What), NumOverrideVertices > 0 && NumFallbackVertices > 0);
	Test.TestEqual(FString::Printf(TEXT("%s: overridden vertices with wrong profile weights"), What), NumWrongOverrideWeights, 0);
	Test.TestEqual(FString::Printf(TEXT("%s: base-weight vertices with wrong profile weights"), What), NumWrongFallbackWeights, 0);
	Test.TestEqual(FString::Printf(TEXT("%s: vertices with a wrong morph delta"), What), NumWrongMorphDeltas, 0);
}

} // namespace UE::GeometryScriptTests::SkeletalMeshLODReadLocals


IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGeometryScriptCopyMeshFromSkeletalMeshLODsTest,
	"GeometryScript.MeshAssets.CopyMeshFromSkeletalMesh.MorphTargetsAndSkinWeightProfiles",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FGeometryScriptCopyMeshFromSkeletalMeshLODsTest::RunTest(const FString& Parameters)
{
	using namespace UE::GeometryScriptTests::SkeletalMeshLODReadLocals;

	USkeletalMesh* const SkeletalMesh = MakeSkeletalMeshWithGeneratedLOD(*this, MakeSourceMesh());
	if (!SkeletalMesh)
	{
		return false;
	}

	// LOD0 keeps the source vertices, so its values match the source exactly
	constexpr double LOD0BoundaryMargin = 0.001;
	constexpr float LOD0MorphTolerance = 0.01f;
	// Reduction moves vertices and blends their values, so reduced LODs only match coarsely
	constexpr double ReducedLODBoundaryMargin = 25.0;
	constexpr float ReducedLODMorphTolerance = 3.0f;

	UDynamicMesh* const SourceLOD0 = ReadLOD(*this, SkeletalMesh, EGeometryScriptLODType::SourceModel, 0);
	TestSkinningAndMorphTarget(*this, TEXT("LOD0 source mesh"), SourceLOD0->GetMeshRef(), LOD0BoundaryMargin, LOD0MorphTolerance);

	UDynamicMesh* const RenderDataLOD0 = ReadLOD(*this, SkeletalMesh, EGeometryScriptLODType::RenderData, 0);
	TestSkinningAndMorphTarget(*this, TEXT("LOD0 RenderData"), RenderDataLOD0->GetMeshRef(), LOD0BoundaryMargin, LOD0MorphTolerance);

	// SourceModel reads of a generated LOD fall back to its RenderData
	UDynamicMesh* const RenderDataLOD1 = ReadLOD(*this, SkeletalMesh, EGeometryScriptLODType::SourceModel, 1);
	TestSkinningAndMorphTarget(*this, TEXT("Generated LOD1 RenderData"), RenderDataLOD1->GetMeshRef(), ReducedLODBoundaryMargin, ReducedLODMorphTolerance);

	const FSkeletalMeshLODRenderDataToDynamicMesh::ConversionOptions ConversionOptions;
	FDynamicMesh3 UnusedMesh;
	TestFalse(TEXT("Converting a null mesh fails"), FSkeletalMeshLODRenderDataToDynamicMesh::Convert(nullptr, 0, ConversionOptions, UnusedMesh));
	TestFalse(TEXT("Converting a negative LOD index fails"), FSkeletalMeshLODRenderDataToDynamicMesh::Convert(SkeletalMesh, -1, ConversionOptions, UnusedMesh));
	TestFalse(TEXT("Converting a missing LOD fails"), FSkeletalMeshLODRenderDataToDynamicMesh::Convert(SkeletalMesh, 2, ConversionOptions, UnusedMesh));

	FGeometryScriptMeshReadLOD MissingLOD;
	MissingLOD.LODType = EGeometryScriptLODType::RenderData;
	MissingLOD.LODIndex = 2;
	EGeometryScriptOutcomePins Outcome = EGeometryScriptOutcomePins::Success;
	AddExpectedError(TEXT("Renderdata for specified LOD is not available"), EAutomationExpectedErrorFlags::Contains, 1);
	UGeometryScriptLibrary_StaticMeshFunctions::CopyMeshFromSkeletalMesh(SkeletalMesh, NewObject<UDynamicMesh>(), FGeometryScriptCopyMeshFromAssetOptions(), MissingLOD, Outcome);
	TestTrue(TEXT("Reading a missing RenderData LOD reports failure"), Outcome == EGeometryScriptOutcomePins::Failure);

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
