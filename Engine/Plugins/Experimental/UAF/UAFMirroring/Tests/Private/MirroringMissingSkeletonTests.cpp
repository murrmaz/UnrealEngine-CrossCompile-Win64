// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "TestHarness.h"

#include "EngineLogs.h"
#include "Logging/LogVerbosity.h"
#include "MirroringTestUtils.h"
#include "Misc/CString.h"
#include "SkeletalMeshEngineData.h"
#include "Tests/WarnFilterScope.h"
#include "UObject/StrongObjectPtr.h"

#include <catch2/catch_test_macros.hpp>

// A skeletal mesh loses its skeleton when the skeleton is force deleted or its package fails to load.
// A reference pose generated before that still points at the mesh, so the mirroring task must build its cache without a skeleton.
// Without a skeleton no bone can be matched to a mirror table row, so the task mirrors nothing.

TEST_CASE("UAFMirroring.MirroringTask.MeshWithoutSkeletonMapsNoBones", "[UAF][UAFMirroring][unit][MustPass]")
{
	using namespace UE::UAF::MirroringTests;

	const FName LeftCurveName("LeftCurve");
	const FName RightCurveName("RightCurve");
	const float LeftCurveValue = 1.0f;
	const float RightCurveValue = 2.0f;

	UE::UAF::FReferencePose ReferencePose;
	USkeletalMesh* SkeletalMesh = CreateSkeletalMeshAndReferencePose({ RootBoneName, LeftBoneName, RightBoneName }, { RootBoneName, LeftBoneName, RightBoneName }, ReferencePose);

	// Nothing else references the skeleton while the mesh is without it.
	FSkeletalMeshEngineData& EngineData = SkeletalMesh->GetPartial<FSkeletalMeshEngineData>();
	const TStrongObjectPtr<USkeleton> Skeleton(EngineData.GetSkeleton());
	EngineData.SetSkeleton(nullptr);

	UMirrorDataTable* MirrorDataTable = CreateMirrorDataTable(LeftBoneName, RightBoneName);
	MirrorDataTable->CurveToMirrorCurveMap.Add(LeftCurveName, RightCurveName);

	FAnimNextEvaluationMirroringTask Task;
	Task.Setup.MirrorDataTable = MirrorDataTable;

	// Runs the task on a reference keyframe with a curve pair, and returns the value the left curve ends up with.
	const auto RunTaskAndGetLeftCurve = [&Task, &ReferencePose, LeftCurveName, RightCurveName, LeftCurveValue, RightCurveValue]()
	{
		// Evaluation allocates from the memory stack, which an evaluation pass normally marks.
		FMemMark MemMark(FMemStack::Get());

		UE::UAF::FEvaluationVM VM(UE::UAF::EEvaluationFlags::All, ReferencePose, 0);
		TUniquePtr<UE::UAF::FKeyframeState> Keyframe = MakeUnique<UE::UAF::FKeyframeState>(VM.MakeReferenceKeyframe(false));
		Keyframe->Curves.Add(LeftCurveName, LeftCurveValue);
		Keyframe->Curves.Add(RightCurveName, RightCurveValue);
		VM.PushValue(UE::UAF::KEYFRAME_STACK_NAME, MoveTemp(Keyframe));

		Task.Execute(VM);

		REQUIRE(VM.PopValue(UE::UAF::KEYFRAME_STACK_NAME, Keyframe));
		return Keyframe->Curves.Get(LeftCurveName);
	};

	// The missing skeleton warning is expected, and would fail the Horde job if it reached the log.
	int32 NumMissingSkeletonWarnings = 0;
	const auto FilterMissingSkeletonWarning = [&NumMissingSkeletonWarnings](const TCHAR* Message, ELogVerbosity::Type Verbosity, const FName& Category)
	{
		const bool bIsExpected = Category == LogAnimation.GetCategoryName() && FCString::Strstr(Message, TEXT("has no skeleton")) != nullptr;
		NumMissingSkeletonWarnings += bIsExpected ? 1 : 0;
		return bIsExpected;
	};

	const FCompactPoseBoneIndex RootLODBoneIndex(ReferencePose.GetLODBoneIndexFromMeshBoneIndex(0));
	const FCompactPoseBoneIndex LeftLODBoneIndex(ReferencePose.GetLODBoneIndexFromMeshBoneIndex(1));
	const FCompactPoseBoneIndex RightLODBoneIndex(ReferencePose.GetLODBoneIndexFromMeshBoneIndex(2));

	// The mesh bone index is the index into the mirror map, and the LOD bone index is the index into the compact pose mirror map.
	const TArray<FBoneIndexType>& MirrorMap = Task.Cache.MeshBoneIndexToMirroredMeshBoneIndexMap;
	const TCustomBoneIndexArray<FCompactPoseBoneIndex, FCompactPoseBoneIndex>& CompactPoseMirrorMap = Task.Cache.CompactPoseBoneIndexToMirroredCompactPoseBoneIndexMap;

	const auto CheckNoBoneHasMirrorPartner = [&MirrorMap, &CompactPoseMirrorMap, RootLODBoneIndex, LeftLODBoneIndex, RightLODBoneIndex]()
	{
		REQUIRE(MirrorMap.Num() == 3);
		CHECK(MirrorMap[0] == INVALID_BONE_INDEX);
		CHECK(MirrorMap[1] == INVALID_BONE_INDEX);
		CHECK(MirrorMap[2] == INVALID_BONE_INDEX);

		REQUIRE(CompactPoseMirrorMap.Num() == 3);
		CHECK_FALSE(CompactPoseMirrorMap[RootLODBoneIndex].IsValid());
		CHECK_FALSE(CompactPoseMirrorMap[LeftLODBoneIndex].IsValid());
		CHECK_FALSE(CompactPoseMirrorMap[RightLODBoneIndex].IsValid());
	};

	{
		FWarnFilterScope WarnFilterScope(FilterMissingSkeletonWarning);

		// The task warns when it builds its cache without a skeleton, and leaves the curves alone.
		CHECK(RunTaskAndGetLeftCurve() == LeftCurveValue);
		CHECK(NumMissingSkeletonWarnings == 1);

		// The second evaluation reuses the cache, so it does not warn again.
		CHECK(RunTaskAndGetLeftCurve() == LeftCurveValue);
		CHECK(NumMissingSkeletonWarnings == 1);
	}

	CheckNoBoneHasMirrorPartner();

	// Restoring the skeleton of the same mesh invalidates the cache, so the next evaluation mirrors the bones and the curves again.
	EngineData.SetSkeleton(Skeleton.Get());
	CHECK_FALSE(Task.Cache.IsValid(ReferencePose, Task.Setup.MirrorDataTable, true, true));

	CHECK(RunTaskAndGetLeftCurve() == RightCurveValue);

	REQUIRE(MirrorMap.Num() == 3);
	CHECK(MirrorMap[0] == INVALID_BONE_INDEX);
	CHECK(MirrorMap[1] == 2);
	CHECK(MirrorMap[2] == 1);

	REQUIRE(CompactPoseMirrorMap.Num() == 3);
	CHECK_FALSE(CompactPoseMirrorMap[RootLODBoneIndex].IsValid());
	CHECK(CompactPoseMirrorMap[LeftLODBoneIndex] == RightLODBoneIndex);
	CHECK(CompactPoseMirrorMap[RightLODBoneIndex] == LeftLODBoneIndex);

	// Losing the skeleton after the maps were built with it invalidates the cache, so the next evaluation drops the mirror partners.
	EngineData.SetSkeleton(nullptr);
	CHECK_FALSE(Task.Cache.IsValid(ReferencePose, Task.Setup.MirrorDataTable, true, true));

	NumMissingSkeletonWarnings = 0;
	{
		FWarnFilterScope WarnFilterScope(FilterMissingSkeletonWarning);

		CHECK(RunTaskAndGetLeftCurve() == LeftCurveValue);
	}

	CHECK(NumMissingSkeletonWarnings == 1);

	CheckNoBoneHasMirrorPartner();

	// The reference pose holds bone indices of the skeleton it was generated with, so a replacement skeleton counts as missing and the cache stays valid.
	const TStrongObjectPtr<USkeleton> OtherSkeleton(NewObject<USkeleton>(GetTransientPackage()));
	EngineData.SetSkeleton(OtherSkeleton.Get());
	CHECK(Task.Cache.IsValid(ReferencePose, Task.Setup.MirrorDataTable, true, true));
}
