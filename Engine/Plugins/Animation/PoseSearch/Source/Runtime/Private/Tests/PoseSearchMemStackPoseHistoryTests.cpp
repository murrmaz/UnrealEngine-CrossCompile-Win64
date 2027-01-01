// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Animation/Skeleton.h"
#include "Animation/TrajectoryTypes.h"
#include "BoneIndices.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/UnrealString.h"
#include "Engine/SkeletalMesh.h"
#include "Math/Quat.h"
#include "Math/Transform.h"
#include "Math/Vector.h"
#include "Misc/MemStack.h"
#include "PoseSearch/PoseSearchDefines.h"
#include "PoseSearch/PoseSearchHistory.h"
#include "SkeletalMeshEngineData.h"
#include "Templates/Tuple.h"
#include "UObject/UObjectGlobals.h"

namespace UE::PoseSearch::MemStackPoseHistoryTests
{
	// The SkeletalCube skeleton has a root and one child
	static constexpr FBoneIndexType ChildBoneIndexType = 1;

	static constexpr float SampleTimes[] = { -0.5f, 0.f, 0.5f };

	// Collected rotations are stored in single precision
	static constexpr float TransformTolerance = 1e-3f;

	// The root is not at the component origin, so a world space result that leaves it out, or applies a trajectory twice, does not match
	static FTransform GetRootBoneTransform()
	{
		return FTransform(FQuat(FVector(0.0, 0.0, 1.0), UE_HALF_PI), FVector(0.0, 0.0, 10.0));
	}

	static FTransform GetChildBoneTransform()
	{
		return FTransform(FVector(5.0, 0.0, 10.0));
	}

	class FFixedPoseProvider final : public IComponentSpacePoseProvider
	{
	public:
		explicit FFixedPoseProvider(const USkeleton* InSkeleton)
			: Skeleton(InSkeleton)
		{
		}

		virtual FTransform CalculateComponentSpaceTransform(const FSkeletonPoseBoneIndex SkeletonBoneIdx) override
		{
			return SkeletonBoneIdx.GetInt() == RootBoneIndexType ? GetRootBoneTransform() : GetChildBoneTransform();
		}

		virtual const USkeleton* GetSkeletonAsset() const override
		{
			return Skeleton;
		}

	private:
		const USkeleton* Skeleton = nullptr;
	};

	static const USkeleton* LoadCubeSkeleton()
	{
		const USkeletalMesh* CubeMesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
		return CubeMesh ? CubeMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton() : nullptr;
	}

	// A straight line through the origin at InVelocity, facing along it, from one second in the past to one second in the future
	static FTransformTrajectory MakeTrajectory(const FVector& InVelocity)
	{
		FTransformTrajectory Trajectory;
		for (float Time : { -1.f, 0.f, 1.f })
		{
			FTransformTrajectorySample& Sample = Trajectory.Samples.AddDefaulted_GetRef();
			Sample.TimeInSeconds = Time;
			Sample.Position = InVelocity * Time;
			Sample.Facing = InVelocity.ToOrientationQuat();
		}
		return Trajectory;
	}

	// Collects one pose of the SkeletalCube bones into OutPoseHistory, which then reports InTrajectory
	static void CollectPose(const USkeleton* Skeleton, const FTransformTrajectory& InTrajectory, FPoseHistory& OutPoseHistory)
	{
		OutPoseHistory.Initialize_AnyThread(2, 0.f);
		OutPoseHistory.SetTrajectory(InTrajectory);

		FFixedPoseProvider PoseProvider(Skeleton);
		const TArray<FBoneIndexType> RequiredBones = { RootBoneIndexType, ChildBoneIndexType };
		OutPoseHistory.EvaluateComponentSpace_AnyThread(0.f, PoseProvider, /*bStoreScales=*/false, 0.f, 0.f, 0.f, /*bNeedsReset=*/false, /*bCacheBones=*/true, RequiredBones);
	}

	// Each query is a (bone, reference bone) pair. Checks that Actual answers every query the way Expected does at every sample time.
	static void TestSameTransforms(FAutomationTestBase& Test, const TCHAR* What, const IPoseHistory& Expected, const IPoseHistory& Actual, const USkeleton* Skeleton, TConstArrayView<TPair<FBoneIndexType, FBoneIndexType>> Queries)
	{
		for (float Time : SampleTimes)
		{
			for (const TPair<FBoneIndexType, FBoneIndexType>& Query : Queries)
			{
				FTransform ExpectedTransform;
				FTransform ActualTransform;
				const bool bExpectedSuccess = Expected.GetTransformAtTime(Time, ExpectedTransform, Skeleton, Query.Key, Query.Value);
				const bool bActualSuccess = Actual.GetTransformAtTime(Time, ActualTransform, Skeleton, Query.Key, Query.Value);

				const FString Description = FString::Printf(TEXT("%s: bone %d relative to %d at %.1fs"), What, Query.Key, Query.Value, Time);
				Test.TestTrue(Description + TEXT(" succeeds the same way"), bActualSuccess == bExpectedSuccess);
				Test.TestEqual(Description, ActualTransform, ExpectedTransform, TransformTolerance);
			}
		}
	}
} // namespace UE::PoseSearch::MemStackPoseHistoryTests

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPoseSearchMemStackPoseHistoryOverrideWorldSpaceTest, "Animation.PoseSearch.MemStackPoseHistory.TrajectoryOverride.WorldSpaceUsesTheOverrideAtAnyTime", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FPoseSearchMemStackPoseHistoryOverrideWorldSpaceTest::RunTest(const FString& Parameters)
{
	using namespace UE::PoseSearch;
	using namespace UE::PoseSearch::MemStackPoseHistoryTests;

	const USkeleton* Skeleton = LoadCubeSkeleton();
	if (!TestNotNull(TEXT("SkeletalCube skeleton"), Skeleton))
	{
		return false;
	}

	const FTransformTrajectory PreviousTrajectory = MakeTrajectory(FVector(100.0, 0.0, 0.0));
	const FTransformTrajectory CurrentTrajectory = MakeTrajectory(FVector(0.0, 200.0, 0.0));

	FPoseHistory PoseHistory;
	CollectPose(Skeleton, PreviousTrajectory, PoseHistory);

	FMemMark MemMark(FMemStack::Get());
	FMemStackPoseHistory OverridePoseHistory;
	OverridePoseHistory.Init(&PoseHistory);
	OverridePoseHistory.SetTrajectoryOverride(&CurrentTrajectory);

	TestTrue(TEXT("GetTrajectory returns the override"), &OverridePoseHistory.GetTrajectory() == &CurrentTrajectory);

	for (float Time : SampleTimes)
	{
		const FTransform ComponentToWorld = CurrentTrajectory.GetSampleAtTime(Time).GetTransform();
		FTransform Result;

		TestTrue(FString::Printf(TEXT("Component space in world space at %.1fs succeeds"), Time), OverridePoseHistory.GetTransformAtTime(Time, Result, Skeleton, ComponentSpaceIndexType, WorldSpaceIndexType));
		TestEqual(FString::Printf(TEXT("Component space in world space at %.1fs"), Time), Result, ComponentToWorld, TransformTolerance);

		TestTrue(FString::Printf(TEXT("World space in component space at %.1fs succeeds"), Time), OverridePoseHistory.GetTransformAtTime(Time, Result, Skeleton, WorldSpaceIndexType, ComponentSpaceIndexType));
		TestEqual(FString::Printf(TEXT("World space in component space at %.1fs"), Time), Result, ComponentToWorld.Inverse(), TransformTolerance);

		TestTrue(FString::Printf(TEXT("Root bone in world space at %.1fs succeeds"), Time), OverridePoseHistory.GetTransformAtTime(Time, Result, Skeleton, RootBoneIndexType, WorldSpaceIndexType));
		TestEqual(FString::Printf(TEXT("Root bone in world space at %.1fs"), Time), Result, GetRootBoneTransform() * ComponentToWorld, TransformTolerance);
	}

	// With a future entry, the root bone comes from the entry and its placement in the world from the override
	const float FutureTime = 0.5f;
	const FTransform FutureRootBoneTransform(FVector(20.0, 0.0, 10.0));
	OverridePoseHistory.AddFutureRootBone(FutureTime, FutureRootBoneTransform, /*bStoreScales=*/false);

	FTransform FutureResult;
	TestTrue(TEXT("Future root bone in world space succeeds"), OverridePoseHistory.GetTransformAtTime(FutureTime, FutureResult, Skeleton, RootBoneIndexType, WorldSpaceIndexType));
	TestEqual(TEXT("Future root bone in world space"), FutureResult, FutureRootBoneTransform * CurrentTrajectory.GetSampleAtTime(FutureTime).GetTransform(), TransformTolerance);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPoseSearchMemStackPoseHistoryOverrideOtherSpacesTest, "Animation.PoseSearch.MemStackPoseHistory.TrajectoryOverride.OtherSpacesMatchTheWrappedPoseHistory", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FPoseSearchMemStackPoseHistoryOverrideOtherSpacesTest::RunTest(const FString& Parameters)
{
	using namespace UE::PoseSearch;
	using namespace UE::PoseSearch::MemStackPoseHistoryTests;

	const USkeleton* Skeleton = LoadCubeSkeleton();
	if (!TestNotNull(TEXT("SkeletalCube skeleton"), Skeleton))
	{
		return false;
	}

	const FTransformTrajectory PreviousTrajectory = MakeTrajectory(FVector(100.0, 0.0, 0.0));
	const FTransformTrajectory CurrentTrajectory = MakeTrajectory(FVector(0.0, 200.0, 0.0));

	FPoseHistory PoseHistory;
	CollectPose(Skeleton, PreviousTrajectory, PoseHistory);

	FMemMark MemMark(FMemStack::Get());
	FMemStackPoseHistory OverridePoseHistory;
	OverridePoseHistory.Init(&PoseHistory);
	OverridePoseHistory.SetTrajectoryOverride(&CurrentTrajectory);

	const TPair<FBoneIndexType, FBoneIndexType> Queries[] =
	{
		{ ChildBoneIndexType, RootBoneIndexType },
		{ ChildBoneIndexType, ComponentSpaceIndexType },
		{ ComponentSpaceIndexType, ChildBoneIndexType },
		{ RootBoneIndexType, RootBoneIndexType },
	};
	TestSameTransforms(*this, TEXT("With an override"), PoseHistory, OverridePoseHistory, Skeleton, Queries);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPoseSearchMemStackPoseHistoryNoOverrideTest, "Animation.PoseSearch.MemStackPoseHistory.TrajectoryOverride.WithoutOverrideMatchesTheWrappedPoseHistory", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FPoseSearchMemStackPoseHistoryNoOverrideTest::RunTest(const FString& Parameters)
{
	using namespace UE::PoseSearch;
	using namespace UE::PoseSearch::MemStackPoseHistoryTests;

	const USkeleton* Skeleton = LoadCubeSkeleton();
	if (!TestNotNull(TEXT("SkeletalCube skeleton"), Skeleton))
	{
		return false;
	}

	const FTransformTrajectory PreviousTrajectory = MakeTrajectory(FVector(100.0, 0.0, 0.0));
	const FTransformTrajectory CurrentTrajectory = MakeTrajectory(FVector(0.0, 200.0, 0.0));

	FPoseHistory PoseHistory;
	CollectPose(Skeleton, PreviousTrajectory, PoseHistory);

	FMemMark MemMark(FMemStack::Get());
	FMemStackPoseHistory WrappingPoseHistory;
	WrappingPoseHistory.Init(&PoseHistory);

	const TPair<FBoneIndexType, FBoneIndexType> Queries[] =
	{
		{ ComponentSpaceIndexType, WorldSpaceIndexType },
		{ WorldSpaceIndexType, ComponentSpaceIndexType },
		{ RootBoneIndexType, WorldSpaceIndexType },
		{ ChildBoneIndexType, WorldSpaceIndexType },
		{ ChildBoneIndexType, RootBoneIndexType },
		{ ChildBoneIndexType, ComponentSpaceIndexType },
	};

	TestTrue(TEXT("Never set: GetTrajectory returns the wrapped trajectory"), &WrappingPoseHistory.GetTrajectory() == &PoseHistory.GetTrajectory());
	TestSameTransforms(*this, TEXT("Never set"), PoseHistory, WrappingPoseHistory, Skeleton, Queries);

	WrappingPoseHistory.SetTrajectoryOverride(&CurrentTrajectory);
	WrappingPoseHistory.SetTrajectoryOverride(nullptr);

	TestTrue(TEXT("Cleared: GetTrajectory returns the wrapped trajectory"), &WrappingPoseHistory.GetTrajectory() == &PoseHistory.GetTrajectory());
	TestSameTransforms(*this, TEXT("Cleared"), PoseHistory, WrappingPoseHistory, Skeleton, Queries);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPoseSearchMemStackPoseHistoryEmptyOverrideTest, "Animation.PoseSearch.MemStackPoseHistory.TrajectoryOverride.EmptyTrajectoryIsIgnoredWithAWarning", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FPoseSearchMemStackPoseHistoryEmptyOverrideTest::RunTest(const FString& Parameters)
{
	using namespace UE::PoseSearch;
	using namespace UE::PoseSearch::MemStackPoseHistoryTests;

	const USkeleton* Skeleton = LoadCubeSkeleton();
	if (!TestNotNull(TEXT("SkeletalCube skeleton"), Skeleton))
	{
		return false;
	}

	const FTransformTrajectory PreviousTrajectory = MakeTrajectory(FVector(100.0, 0.0, 0.0));
	const FTransformTrajectory CurrentTrajectory = MakeTrajectory(FVector(0.0, 200.0, 0.0));
	const FTransformTrajectory EmptyTrajectory;

	FPoseHistory PoseHistory;
	CollectPose(Skeleton, PreviousTrajectory, PoseHistory);

	FMemMark MemMark(FMemStack::Get());
	FMemStackPoseHistory WrappingPoseHistory;
	WrappingPoseHistory.Init(&PoseHistory);

	// One warning for each empty trajectory below
	AddExpectedMessagePlain(TEXT("ignoring a trajectory with no samples"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 2);

	WrappingPoseHistory.SetTrajectoryOverride(&EmptyTrajectory);

	const TPair<FBoneIndexType, FBoneIndexType> WorldSpaceQueries[] =
	{
		{ ComponentSpaceIndexType, WorldSpaceIndexType },
		{ WorldSpaceIndexType, ComponentSpaceIndexType },
		{ RootBoneIndexType, WorldSpaceIndexType },
	};
	TestTrue(TEXT("Empty first override: GetTrajectory returns the wrapped trajectory"), &WrappingPoseHistory.GetTrajectory() == &PoseHistory.GetTrajectory());
	TestSameTransforms(*this, TEXT("Empty first override"), PoseHistory, WrappingPoseHistory, Skeleton, WorldSpaceQueries);

	WrappingPoseHistory.SetTrajectoryOverride(&CurrentTrajectory);
	WrappingPoseHistory.SetTrajectoryOverride(&EmptyTrajectory);

	TestTrue(TEXT("Empty override after a valid one: GetTrajectory keeps the valid override"), &WrappingPoseHistory.GetTrajectory() == &CurrentTrajectory);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
