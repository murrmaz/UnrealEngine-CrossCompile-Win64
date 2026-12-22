// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "RL5MeshMapping.h"
#include "RL5MeshNames.h"

#include "DNA3Asset.h"
#include "DNA3Image.h"
#include "RL5AnimNodeFixture.h"
#include "RL5AuthoredRig.h"
#include "RL5Configuration.h"
#include "RL5Residency.h"
#include "RL5RigInstance.h"
#include "RL5RigLogic.h"
#include "RL5SharedRig.h"
#include "RL5StreamedImage.h"

#include "CoreMinimal.h"
#include "Algo/StableSort.h"
#include "Animation/AnimCurveTypes.h"
#include "AssetCompilingManager.h"
#include "Async/Async.h"
#include "Engine/Engine.h"
#include "Engine/EngineBaseTypes.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "HAL/PlatformTime.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/CoreDelegates.h"
#include "Misc/MemStack.h"
#include "Misc/Optional.h"
#include "Misc/ScopeExit.h"
#include "UObject/UObjectGlobals.h"

#include <dna3/DNA.h>
#include <dna3/Filters.h>
#include <dna3/Fragment.h>
#include <n2io/PersistentId.h>
#include <pma/ScopedPtr.h>
#include <riglogic5/modules/AnimatedMaps.h>
#include <riglogic5/modules/BlendShapeChannels.h>
#include <riglogic5/modules/Constraints.h>
#include <riglogic5/modules/GUIToRaw.h>
#include <riglogic5/modules/Joints.h>
#include <riglogic5/modules/ML.h>
#include <riglogic5/modules/PSD.h>
#include <riglogic5/modules/RBF.h>
#include <riglogic5/modules/Swing.h>
#include <riglogic5/modules/Twist.h>
#include <riglogic5/riglogic/Modules.h>
#include <riglogic5/riglogic/RigLogic.h>
#include <riglogic5/types/AddressSpace.h>
#include <riglogic5/types/Status.h>

namespace UE::RL5Module::Tests
{
	// One joint over the first ten Transform slots, four lanes wide, so an element is not at its slot's number.
	struct FComposedJoint
	{
		static constexpr uint32 LaneStride = 4;
		static constexpr float Sentinel = -77.0f;

		FComposedJoint(uint16 Written, uint16 Read)
		{
			Joint.Written = Written;
			Joint.Read = Read;
			Joint.Base = 0;
			for (float& Element : Delta)
			{
				Element = Sentinel;
			}
		}

		float& DeltaOf(int32 Attribute)
		{
			return Delta[rl5::address(static_cast<rl5::Slot>(Joint.Base + Attribute), 0, LaneStride)];
		}

		void SetDelta(const float (&Values)[FRL5JointMapping::NumAttributes])
		{
			for (int32 Attribute = 0; Attribute < FRL5JointMapping::NumAttributes; ++Attribute)
			{
				DeltaOf(Attribute) = Values[Attribute];
			}
		}

		// The elements of the other lanes, which a single-lane host never touches.
		bool OtherLanesHoldTheSentinel() const
		{
			for (int32 Attribute = 0; Attribute < FRL5JointMapping::NumAttributes; ++Attribute)
			{
				for (uint32 Lane = 1; Lane < LaneStride; ++Lane)
				{
					if (Delta[rl5::address(static_cast<rl5::Slot>(Joint.Base + Attribute), Lane, LaneStride)] != Sentinel)
					{
						return false;
					}
				}
			}
			return true;
		}

		FRL5JointMapping Joint;
		// Translation (1, 0, 0), a quarter turn about Z, scale (1, 1, 1).
		float Neutral[FRL5JointMapping::NumAttributes] = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.70710678f, 0.70710678f, 1.0f, 1.0f, 1.0f};
		float Delta[FRL5JointMapping::NumAttributes * LaneStride];
	};

	// Translation (0, 2, 0), a quarter turn about X, scale (0.5, 0, 0).
	static constexpr float QuarterTurnAboutXDelta[FRL5JointMapping::NumAttributes] = {0.0f, 2.0f, 0.0f, 0.70710678f, 0.0f, 0.0f, 0.70710678f, 0.5f, 0.0f, 0.0f};

	// The bone-space transform that delta composes to over the fixture's neutral, as literals.
	static FTransform ComposedPose()
	{
		return FTransform(FQuat(0.5, 0.5, 0.5, 0.5), FVector(1.0, 2.0, 0.0), FVector(1.5, 1.0, 1.0));
	}

	// A transform no attribute of which is a neutral's, a delta's or a composed one's.
	static FTransform IncomingPose()
	{
		return FTransform(FQuat(0.0, 1.0, 0.0, 0.0), FVector(7.0, 8.0, 9.0), FVector(3.0, 4.0, 5.0));
	}

	static constexpr uint16 TranslationX = 0x001;
	static constexpr uint16 ScaleZ = 0x200;

	// A joint of the pose's write or read as the node lists it, on a bone of a pose held as an array.
	struct FListedJoint
	{
		int32 Bone;
		rl5::Slot Base;
		uint16 Attributes;
	};

	// The pose's write one joint at a time, each component decided at each joint: the oracle the write by runs of one mask
	// is held to, the same arithmetic in the same order.
	static void ComposePerJoint(rl5::Slot Base, uint16 Written, const float* Neutral, const float* Delta, uint32 LaneStride, FTransform& InOutTransform)
	{
		const float* const DeltaAtBase = Delta + rl5::address(Base, 0, LaneStride);
		const auto N = [Neutral, Base](int32 Attribute) { return Neutral[Base + Attribute]; };
		const auto D = [DeltaAtBase, LaneStride](int32 Attribute) { return DeltaAtBase[static_cast<uint32>(Attribute) * LaneStride]; };
		const auto Element = [Written](int32 Attribute) { return uint64{0} - static_cast<uint64>((Written >> Attribute) & 1u); };
		const uint16 Translated = static_cast<uint16>(Written & FRL5JointMapping::Translation);
		const uint16 Scaled = static_cast<uint16>(Written & FRL5JointMapping::Scale);
		if ((Written & FRL5JointMapping::Rotation) != 0)
		{
			const FQuat Rotation = FQuat(N(3), N(4), N(5), N(6)) * FQuat(D(3), D(4), D(5), D(6));
			InOutTransform.SetRotationRegister(VectorLoadAligned(&Rotation));
		}
		if (Translated == FRL5JointMapping::Translation)
		{
			InOutTransform.SetTranslationRegister(MakeVectorRegisterDouble(static_cast<double>(N(0) + D(0)), static_cast<double>(N(1) + D(1)), static_cast<double>(N(2) + D(2)), 0.0));
		}
		else if (Translated != 0)
		{
			InOutTransform.SetTranslationRegister(VectorSelect(MakeVectorRegisterDoubleMask(Element(0), Element(1), Element(2), ~uint64{0}),
				MakeVectorRegisterDouble(static_cast<double>(N(0) + D(0)), static_cast<double>(N(1) + D(1)), static_cast<double>(N(2) + D(2)), 0.0), InOutTransform.GetTranslationRegister()));
		}
		if (Scaled == FRL5JointMapping::Scale)
		{
			InOutTransform.SetScale3DRegister(MakeVectorRegisterDouble(static_cast<double>(N(7) + D(7)), static_cast<double>(N(8) + D(8)), static_cast<double>(N(9) + D(9)), 0.0));
		}
		else if (Scaled != 0)
		{
			InOutTransform.SetScale3DRegister(VectorSelect(MakeVectorRegisterDoubleMask(Element(7), Element(8), Element(9), ~uint64{0}),
				MakeVectorRegisterDouble(static_cast<double>(N(7) + D(7)), static_cast<double>(N(8) + D(8)), static_cast<double>(N(9) + D(9)), 0.0), InOutTransform.GetScale3DRegister()));
		}
		InOutTransform.DiagnosticCheckNaN_All();
	}

	// The pose's read one joint at a time, each attribute's test made at each joint: the oracle the read by runs of one
	// mask is held to, the same arithmetic in the same order.
	static void DecomposePerJoint(rl5::Slot Base, uint16 Read, const FTransform& Transform, const float* Neutral, float* Delta, uint32 LaneStride)
	{
		const auto N = [Neutral, Base](int32 Attribute) { return Neutral[Base + Attribute]; };
		const auto D = [Delta, Base, LaneStride](int32 Attribute) -> float& { return Delta[rl5::address(static_cast<rl5::Slot>(Base + Attribute), 0, LaneStride)]; };
		const FVector Translation = Transform.GetTranslation();
		const FVector Scale = Transform.GetScale3D();
		for (int32 Axis = 0; Axis < 3; ++Axis)
		{
			if ((Read & (1 << Axis)) != 0)
			{
				D(Axis) = static_cast<float>(Translation[Axis] - N(Axis));
			}
			const int32 ScaleAttribute = FRL5JointMapping::FirstScaleAttribute + Axis;
			if ((Read & (1 << ScaleAttribute)) != 0)
			{
				D(ScaleAttribute) = static_cast<float>(Scale[Axis] - N(ScaleAttribute));
			}
		}
		if ((Read & FRL5JointMapping::Rotation) != 0)
		{
			const FQuat Rotation = FQuat(N(3), N(4), N(5), N(6)).Inverse() * Transform.GetRotation();
			D(3) = static_cast<float>(Rotation.X);
			D(4) = static_cast<float>(Rotation.Y);
			D(5) = static_cast<float>(Rotation.Z);
			D(6) = static_cast<float>(Rotation.W);
		}
	}

	static TArray<FName> NamesOf(const FRL5MeshMapping::FIndexedCurve& Curve)
	{
		TArray<FName> Names;
		for (const TPair<FName, int32>& Element : ElementsOf(Curve))
		{
			Names.Add(Element.Key);
		}
		return Names;
	}

	static TArray<FName> NamesOf(const FRL5LODMapping::FWrittenCurves& Curves, UE::Anim::ECurveElementFlags Kind)
	{
		TArray<FName> Names;
		for (const TPair<FName, int32>& Element : ElementsOf(Curves, Kind))
		{
			Names.Add(Element.Key);
		}
		return Names;
	}
}

// The two quarter turns do not commute and the delta translation is not along the neutral's axis, so each of
// the other readings gives another literal: the delta turned first in the parent's frame gives the rotation
// (0.5, -0.5, 0.5, 0.5), and a delta translation turned by the neutral gives the translation (-1, 0, 0).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5MeshMappingComposeTurnsInTheJointsFrameAndAddsTranslationAndScale,
	"RigLogic5.RL5.MeshMapping.ComposeTurnsInTheJointsFrameAndAddsTranslationAndScale",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5MeshMappingComposeTurnsInTheJointsFrameAndAddsTranslationAndScale::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	FComposedJoint Fixture(FRL5JointMapping::AllAttributes, 0);
	Fixture.SetDelta(QuarterTurnAboutXDelta);
	FTransform Composed = IncomingPose();
	FRL5MeshMapping::Compose(Fixture.Joint.Base, Fixture.Joint.Written, Fixture.Neutral, Fixture.Delta, FComposedJoint::LaneStride, Composed);

	TestTrue(TEXT("the translation is the neutral's plus the delta's, unturned"), Composed.GetTranslation().Equals(FVector(1.0, 2.0, 0.0), 1.0e-6));
	TestTrue(TEXT("the scale is the neutral's plus the delta's"), Composed.GetScale3D().Equals(FVector(1.5, 1.0, 1.0), 1.0e-6));
	TestTrue(TEXT("the rotation is the neutral's after the delta's"), Composed.GetRotation().Equals(FQuat(0.5, 0.5, 0.5, 0.5), 1.0e-6));
	// The same fact without a quaternion's two signs: the delta turns Y onto Z, which the neutral's turn about Z keeps.
	TestTrue(TEXT("the joint's Y axis points along the parent's Z"), Composed.GetRotation().RotateVector(FVector::YAxisVector).Equals(FVector::ZAxisVector, 1.0e-6));
	TestTrue(TEXT("the joint's X axis points along the parent's Y"), Composed.GetRotation().RotateVector(FVector::XAxisVector).Equals(FVector::YAxisVector, 1.0e-6));

	// A joint the rig writes in part: the written attributes are composed, the others keep the incoming pose's.
	FComposedJoint Partial(TranslationX | FRL5JointMapping::Rotation | ScaleZ, 0);
	Partial.SetDelta(QuarterTurnAboutXDelta);
	FTransform PartlyComposed = IncomingPose();
	FRL5MeshMapping::Compose(Partial.Joint.Base, Partial.Joint.Written, Partial.Neutral, Partial.Delta, FComposedJoint::LaneStride, PartlyComposed);
	TestTrue(TEXT("written X is composed, unwritten Y and Z are the incoming pose's"), PartlyComposed.GetTranslation().Equals(FVector(1.0, 8.0, 9.0), 1.0e-6));
	TestTrue(TEXT("the written rotation is composed"), PartlyComposed.GetRotation().Equals(FQuat(0.5, 0.5, 0.5, 0.5), 1.0e-6));
	TestTrue(TEXT("written Z scale is composed, unwritten X and Y are the incoming pose's"), PartlyComposed.GetScale3D().Equals(FVector(3.0, 4.0, 1.0), 1.0e-6));

	FComposedJoint Unwritten(0, FRL5JointMapping::AllAttributes);
	Unwritten.SetDelta(QuarterTurnAboutXDelta);
	FTransform Kept = IncomingPose();
	FRL5MeshMapping::Compose(Unwritten.Joint.Base, Unwritten.Joint.Written, Unwritten.Neutral, Unwritten.Delta, FComposedJoint::LaneStride, Kept);
	TestTrue(TEXT("a joint the rig only reads keeps the incoming pose"), Kept.Equals(IncomingPose(), 0.0));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5MeshMappingDecomposeIsTheInverseOfComposeAndWritesItsLaneAlone,
	"RigLogic5.RL5.MeshMapping.DecomposeIsTheInverseOfComposeAndWritesItsLaneAlone",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5MeshMappingDecomposeIsTheInverseOfComposeAndWritesItsLaneAlone::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	const FTransform Pose = ComposedPose();

	FComposedJoint Fixture(FRL5JointMapping::AllAttributes, FRL5JointMapping::AllAttributes);
	FRL5MeshMapping::Decompose(Fixture.Joint.Base, Fixture.Joint.Read, Pose, Fixture.Neutral, Fixture.Delta, FComposedJoint::LaneStride);
	for (int32 Attribute = 0; Attribute < FRL5JointMapping::NumAttributes; ++Attribute)
	{
		TestTrue(FString::Printf(TEXT("attribute %d of the delta is the one that composes to the pose"), Attribute),
			FMath::IsNearlyEqual(Fixture.DeltaOf(Attribute), QuarterTurnAboutXDelta[Attribute], 1.0e-6f));
	}
	TestTrue(TEXT("the other lanes' elements are untouched"), Fixture.OtherLanesHoldTheSentinel());

	FTransform Composed = IncomingPose();
	FRL5MeshMapping::Compose(Fixture.Joint.Base, Fixture.Joint.Written, Fixture.Neutral, Fixture.Delta, FComposedJoint::LaneStride, Composed);
	TestTrue(TEXT("composed again it is the pose"), Composed.Equals(Pose, 1.0e-6));

	// A joint the rig reads in part: the read attributes' deltas are set, every other element is left alone.
	FComposedJoint Partial(0, TranslationX | FRL5JointMapping::Rotation | ScaleZ);
	FRL5MeshMapping::Decompose(Partial.Joint.Base, Partial.Joint.Read, Pose, Partial.Neutral, Partial.Delta, FComposedJoint::LaneStride);
	for (int32 Attribute = 0; Attribute < FRL5JointMapping::NumAttributes; ++Attribute)
	{
		const bool bRead = (Partial.Joint.Read & (1 << Attribute)) != 0;
		TestTrue(FString::Printf(TEXT("attribute %d of a joint read in part is %s"), Attribute, bRead ? TEXT("set") : TEXT("left alone")),
			FMath::IsNearlyEqual(Partial.DeltaOf(Attribute), bRead ? QuarterTurnAboutXDelta[Attribute] : FComposedJoint::Sentinel, 1.0e-6f));
	}
	TestTrue(TEXT("the other lanes' elements are untouched"), Partial.OtherLanesHoldTheSentinel());
	return true;
}

// The names of the authored rig at the first of two LODs are what its author wrote, object by object; the
// mapping made from them once the image is destroyed holds what the one made while it stood holds, LOD by
// LOD, and that is the authored rig's: its outputs at the first LOD, none at the second.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5MeshMappingAMappingIsMadeWithNoReadOfTheImage,
	"RigLogic5.RL5.MeshMapping.AMappingIsMadeWithNoReadOfTheImage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5MeshMappingAMappingIsMadeWithNoReadOfTheImage::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	FAnimNodeFixture Fixture;
	FAuthoredRig Authored = AuthorRig(*this, 2u);
	if (!Fixture.BuildMesh(*this, false) || !Authored.Image.IsValid())
	{
		return false;
	}
	const TSharedPtr<FRL5RigLogic> Rig = ValueOrNull(FRL5RigLogic::Create(Authored.Image->TryLock(), FRL5Configuration()));
	if (!TestTrue(TEXT("the authored rig compiles with its two LODs"), Rig.IsValid() && Rig->GetLibraryRig().lods().length() == 2u))
	{
		return false;
	}

	const FRL5RigNames Names = FRL5RigNames::Read(Authored.Image->TryLock(), static_cast<uint32>(Rig->GetLibraryRig().lods().length()), n2io::PersistentId());
	{
		TArray<FName> JointNames;
		TBitArray<> RootJoints(false, FAuthoredRig::NumJoints);
		for (int32 Joint = 0; Joint < FAuthoredRig::NumJoints; ++Joint)
		{
			JointNames.Add(FName(FAuthoredRig::Joints()[Joint].Name));
			RootJoints[Joint] = FAuthoredRig::Joints()[Joint].Parent == Joint;
		}
		TestTrue(TEXT("the joints, by id and bone name, and the one that is its own parent"),
			Names.Joints.Ids == TArray<n2io::PersistentId>(Authored.JointIds, FAuthoredRig::NumJoints) && Names.Joints.Names == JointNames && Names.RootJoints == RootJoints);
		if (!TestTrue(TEXT("the raw controls, by id and curve: <object>_<attribute>"),
			Names.RawControls.Ids == TArray<n2io::PersistentId>(Authored.ControlIds, FAuthoredRig::NumControls) && Names.RawControls.Names == TArray<FName>(FAuthoredRig::ControlCurves())))
		{
			return false;
		}
		TestTrue(TEXT("the animated map, by id and curve"), Names.AnimatedMaps.Ids == TArray<n2io::PersistentId>({Authored.AnimatedMapId}) && Names.AnimatedMaps.Names == TArray<FName>({FName(TEXT("head_wm_jawOpen"))}));
		TestTrue(TEXT("no mesh region"), Names.MeshRegions.Ids.IsEmpty() && Names.MeshRegions.Names.IsEmpty());
		{
			const n2io::PersistentId Mesh = Authored.MeshId;
			const FName MorphTargets[] = {FName(TEXT("head_lod0_mesh__jawOpen")), FName(TEXT("head_lod0_mesh__browUp"))};
			bool bPairs = Names.MeshChannels.Num() == FAuthoredRig::NumControls;
			for (int32 Pair = 0; bPairs && Pair < FAuthoredRig::NumControls; ++Pair)
			{
				bPairs = Names.MeshChannels[Pair].Mesh == Mesh && Names.MeshChannels[Pair].Channel == Authored.ChannelIds[Pair] && Names.MeshChannels[Pair].MorphTarget == MorphTargets[Pair];
			}
			TestTrue(TEXT("the mesh's pair with each channel by id, its morph target named <mesh>__<channel> from the mesh's and the channel's own names"), bPairs);
			TestTrue(TEXT("the mesh is active at the first LOD and not at the second"),
				Names.ActiveMeshes.Num() == 2 && Names.ActiveMeshes[0] == TArray<n2io::PersistentId>({Mesh}) && Names.ActiveMeshes[1].IsEmpty());
		}
	}

	const TSharedRef<const FRL5MeshCapture> Capture = FRL5MeshCapture::Read(*Fixture.Mesh);
	const TSharedRef<const FRL5MeshMapping> WhileTheImageStood = FRL5MeshMapping::Create(*Rig, *Rig->GetLibraryRig().plan(), FRL5MeshNames::Resolve(Names, *Capture), *Capture, FRL5RigLOD());
	const TWeakPtr<FDNA3Image> Image = Authored.Image;
	Authored.Image.Reset();
	if (!TestFalse(TEXT("the image is destroyed: the rig and the names keep none"), Image.IsValid()))
	{
		return false;
	}
	const TSharedRef<const FRL5MeshMapping> Mapping = FRL5MeshMapping::Create(*Rig, *Rig->GetLibraryRig().plan(), FRL5MeshNames::Resolve(Names, *Capture), *Capture, FRL5RigLOD());
	TestTrue(TEXT("made without the image, the mapping holds what the one made while it stood holds"), SameTables(*WhileTheImageStood, *Mapping));

	const FRL5MeshMappingSummary& Summary = FRL5SharedRigsTestSeam::GetSummary(*Mapping);
	TestTrue(TEXT("every object of the authored rig is mapped"),
		Summary.Joints == FAuthoredRig::NumJoints && Summary.MappedJoints == FAuthoredRig::NumJoints && Summary.MorphTargets == FAuthoredRig::NumControls && Summary.MappedMorphTargets == FAuthoredRig::NumControls
		&& Summary.AnimatedMaps == 1 && Summary.MappedAnimatedMaps == 1 && Summary.Controls == FAuthoredRig::NumControls && Summary.MappedControls == FAuthoredRig::NumControls
		&& Summary.MeshRegions == 0 && Summary.MappedMeshRegions == 0);
	TestTrue(TEXT("the control curves are the authored controls'"), NamesOf(FRL5SharedRigsTestSeam::GetControlCurves(*Mapping)).Num() == FAuthoredRig::NumControls
		&& NamesOf(FRL5SharedRigsTestSeam::GetControlCurves(*Mapping)).Contains(FAuthoredRig::ControlCurves()[0]) && NamesOf(FRL5SharedRigsTestSeam::GetControlCurves(*Mapping)).Contains(FAuthoredRig::ControlCurves()[1]));
	// The units the pairs are read from, by the stated sets of two LODs: an image of the authored rig at its chunk 1, which
	// states LODs 0 and 1, holding the first pair again in chunk 2, which states no LOD, and in chunk 3, which states LOD 1
	// alone, where the pair's mesh and channel are active.
	{
		FAuthoredRig WithPairsPast;
		auto PairsPast = AuthorRigFragment(WithPairsPast, 1u, 0u, 2u, 1u, TEXT(""));
		const dna3::MeshBlendShapeChannelMapping First = PairsPast->meshBlendShapeChannelMappings(1u).mappings()[0];
		for (const uint32 Unit : {2u, 3u})
		{
			PairsPast->meshBlendShapeChannelMappings(Unit).mappings().resize(1u);
			PairsPast->meshBlendShapeChannelMappings(Unit).mappings()[0] = First;
		}
		WithPairsPast.Image = ToImage(*this, MoveTemp(PairsPast));
		if (WithPairsPast.Image.IsValid())
		{
			const FRL5RigNames Past = FRL5RigNames::Read(WithPairsPast.Image->TryLock(), 2u, n2io::PersistentId());
			TestTrue(TEXT("read under two LODs: the pair in the chunk stating no LOD and the one in the chunk stating LOD 1 are read"),
				Past.MeshChannels.Num() == FAuthoredRig::NumControls + 2);
			const FRL5RigNames UnderOne = FRL5RigNames::Read(WithPairsPast.Image->TryLock(), 1u, n2io::PersistentId());
			TestTrue(TEXT("read under one LOD: the pair in the chunk stating no LOD is read, the one in the chunk stating LOD 1 alone is not"),
				UnderOne.MeshChannels.Num() == FAuthoredRig::NumControls + 1);
		}
	}
	// A name the image does not hold, added to those read: the second control under the first's name.
	{
		FRL5RigNames Added = Names;
		Added.RawControls.Ids.Add(Names.RawControls.Ids[1]);
		Added.RawControls.Names.Add(Names.RawControls.Names[0]);
		const TSharedRef<const FRL5MeshMapping> OfAdded = FRL5MeshMapping::Create(*Rig, *Rig->GetLibraryRig().plan(), FRL5MeshNames::Resolve(Added, *Capture), *Capture, FRL5RigLOD());
		TSet<int32> Slots;
		for (const TPair<FName, int32>& Element : ElementsOf(FRL5SharedRigsTestSeam::GetControlCurves(*OfAdded)))
		{
			Slots.Add(Element.Value);
		}
		TestTrue(TEXT("two controls of one curve name: the first holds the curve, and each curve its own control's slot"),
			FRL5SharedRigsTestSeam::GetSummary(*OfAdded).Controls == FAuthoredRig::NumControls + 1 && FRL5SharedRigsTestSeam::GetSummary(*OfAdded).MappedControls == FAuthoredRig::NumControls && Slots.Num() == FAuthoredRig::NumControls);
	}
	if (TestEqual(TEXT("the mapping's LODs"), static_cast<int32>(Mapping->GetNumLODs()), 2))
	{
		const FRL5LODMapping& First = Mapping->GetLOD(FRL5RigLOD());
		uint16 Written[FAuthoredRig::NumJoints] = {};
		uint16 Read[FAuthoredRig::NumJoints] = {};
		bool bBones = true;
		for (const FRL5JointMapping& Joint : First.Joints)
		{
			const int32 Bone = Joint.Bone.GetInt();
			bBones = bBones && Bone >= 0 && Bone < FAuthoredRig::NumJoints;
			if (bBones)
			{
				Written[Bone] = Joint.Written;
				Read[Bone] = Joint.Read;
			}
		}
		TestTrue(TEXT("the first LOD: every joint is on the bone of its name"), bBones);
		for (int32 Joint = 0; Joint < FAuthoredRig::NumJoints; ++Joint)
		{
			TestEqual(*FString::Printf(TEXT("the first LOD: the attributes written of joint %d"), Joint), static_cast<int32>(Written[Joint]), static_cast<int32>(FAuthoredRig::Joints()[Joint].Written));
		}
		TestTrue(TEXT("the first LOD: the driver joint's rotation is read"), (Read[FAuthoredRig::DriverJoint] & FRL5JointMapping::Rotation) == FRL5JointMapping::Rotation);
		const TArray<FName> MorphTargets = NamesOf(First.Curves, UE::Anim::ECurveElementFlags::MorphTarget);
		TestTrue(TEXT("the first LOD: the morph target curves"), MorphTargets.Num() == FAuthoredRig::NumControls
			&& MorphTargets.Contains(FAuthoredRig::MorphTargetCurves()[0]) && MorphTargets.Contains(FAuthoredRig::MorphTargetCurves()[1]));
		TestTrue(TEXT("the first LOD: the animated map curve"), NamesOf(First.Curves, UE::Anim::ECurveElementFlags::Material) == TArray<FName>({FAuthoredRig::AnimatedMapCurve()}));
		TestTrue(TEXT("the first LOD: one written curve a morph target and the animated map, counted by kind"), First.Curves.Num() == FAuthoredRig::NumControls + 1
			&& First.NumMorphTargetCurves == FAuthoredRig::NumControls && First.NumAnimatedMapCurves == 1);

		const FRL5LODMapping& Second = Mapping->GetLOD(FRL5RigLOD{1u});
		TestTrue(TEXT("the second LOD writes and reads nothing"), Second.Joints.IsEmpty() && Second.Curves.Num() == 0 && Second.NumMorphTargetCurves == 0 && Second.NumAnimatedMapCurves == 0);
	}
	return true;
}

// The mesh regions of the authored rig with two regions of its mesh added are what their author wrote,
// by id and name, and each is on the curve CTRL_ML_ and its name: its mask weight reads that curve.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5MeshMappingTheMeshRegionsAreReadByIdAndName,
	"RigLogic5.RL5.MeshMapping.TheMeshRegionsOfARigAreReadByIdAndName",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5MeshMappingTheMeshRegionsAreReadByIdAndName::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	FAnimNodeFixture Fixture;
	n2io::PersistentId RegionIds[2];
	const FAuthoredRig Authored = AuthorRig(*this, 1u, [&RegionIds](dna3::Fragment& Fragment)
	{
		auto Regions = Fragment.meshRegions(0u);
		Regions.ids().resize(2u);
		for (n2io::LengthType Region = 0; Region < 2u; ++Region)
		{
			RegionIds[Region] = Regions.ids()[Region];
			Regions.meshIds()[Region] = Fragment.meshes(0u).ids()[0];
		}
		SetText(Regions.names()[0], TEXT("brow"));
		SetText(Regions.names()[1], TEXT("jaw"));
	});
	if (!Fixture.BuildMesh(*this, false) || !Authored.Image.IsValid())
	{
		return false;
	}
	const TSharedPtr<FRL5RigLogic> Rig = ValueOrNull(FRL5RigLogic::Create(Authored.Image->TryLock(), FRL5Configuration()));
	if (!TestTrue(TEXT("the authored rig with its mesh regions compiles"), Rig.IsValid()))
	{
		return false;
	}
	const FRL5RigNames Names = FRL5RigNames::Read(Authored.Image->TryLock(), static_cast<uint32>(Rig->GetLibraryRig().lods().length()), n2io::PersistentId());
	if (!TestTrue(TEXT("the mesh regions, by id and name"),
		Names.MeshRegions.Ids == TArray<n2io::PersistentId>(RegionIds, 2) && Names.MeshRegions.Names == TArray<FName>({FName(TEXT("CTRL_ML_brow")), FName(TEXT("CTRL_ML_jaw"))})))
	{
		return false;
	}
	const TSharedRef<const FRL5MeshCapture> Capture = FRL5MeshCapture::Read(*Fixture.Mesh);
	const TSharedRef<const FRL5MeshMapping> Mapping = FRL5MeshMapping::Create(*Rig, *Rig->GetLibraryRig().plan(), FRL5MeshNames::Resolve(Names, *Capture), *Capture, FRL5RigLOD());
	TestTrue(TEXT("both regions are on curves"), FRL5SharedRigsTestSeam::GetSummary(*Mapping).MeshRegions == 2 && FRL5SharedRigsTestSeam::GetSummary(*Mapping).MappedMeshRegions == 2);
	FRL5RigNames Renamed = Names;
	Renamed.MeshRegions.Names[0] = FName(TEXT("CTRL_ML_other"));
	TestFalse(TEXT("a mapping whose mesh region is on another curve does not hold the same tables"),
		SameTables(*Mapping, *FRL5MeshMapping::Create(*Rig, *Rig->GetLibraryRig().plan(), FRL5MeshNames::Resolve(Renamed, *Capture), *Capture, FRL5RigLOD())));

	// Where the library holds each region's mask weight, by the region's id.
	const TUniquePtr<FRL5RigInstance> Instance = FRL5RigInstance::Create(*Rig, 1);
	const pma::ScopedPtr<rl5::Binding> Binding = pma::makeScoped<rl5::Binding>(FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
	int32 MaskOf[2] = {INDEX_NONE, INDEX_NONE};
	for (int32 Region = 0; Region < 2; ++Region)
	{
		if (Rig->GetLibraryRig().bind(Binding.get(), rl5::AddressSpace::Mask, rl5::ConstArrayView<n2io::PersistentId>(&RegionIds[Region], 1)) && Binding->slots().size() == 1)
		{
			MaskOf[Region] = static_cast<int32>(rl5::address(Binding->slots()[0], 0, Instance->GetLibraryInstance().laneStride()));
		}
	}
	const TArrayView<float> Masks = Instance->GetValues(rl5::AddressSpace::Mask);
	if (!TestTrue(TEXT("the library holds a mask weight of each region, the two apart"),
		Masks.IsValidIndex(MaskOf[0]) && Masks.IsValidIndex(MaskOf[1]) && MaskOf[0] != MaskOf[1]))
	{
		return false;
	}
	// Whether the masks read from the one curve Name at Value hold Brow and Jaw at the two regions.
	const auto Reads = [&Mapping, &Instance, &Masks, &MaskOf](const TCHAR* Name, float Value, float Brow, float Jaw)
	{
		FMemMark MemMark(FMemStack::Get());
		FBlendedCurve Curve;
		Curve.Set(FName(Name), Value);
		Mapping->ReadMasks(Curve, Masks, Instance->GetLibraryInstance().laneStride());
		return Masks[MaskOf[0]] == Brow && Masks[MaskOf[1]] == Jaw;
	};
	TestTrue(TEXT("a region's curve is not of its name alone"), Reads(TEXT("brow"), 0.25f, 0.0f, 0.0f) && Reads(TEXT("jaw"), 0.75f, 0.0f, 0.0f));
	TestTrue(TEXT("it is CTRL_ML_ and the name: the first region's mask weight moves with the first region's curve alone"), Reads(TEXT("CTRL_ML_brow"), 0.25f, 0.25f, 0.0f));
	TestTrue(TEXT("and the second region's with the second region's alone"), Reads(TEXT("CTRL_ML_jaw"), 0.75f, 0.0f, 0.75f));
	return true;
}

namespace UE::RL5Module::FrameEndTests
{
	using namespace UE::RL5Module::Tests;

	// A mesh carrying the authored rig of NumLODs, the rig taken, and the asset's residency.
	struct FRigOnAMesh
	{
		bool Build(FAutomationTestBase& Test, uint32 NumLODs)
		{
			Fixture.Rig = AuthorRig(Test, NumLODs);
			if (!Fixture.Rig.Image.IsValid())
			{
				return false;
			}
			const TCHAR* const Unprefixed[] = {TEXT("")};
			Fixture.BuildSkeletalMesh(Unprefixed);
			if (!Fixture.BuildAsset(Test, Fixture.Rig.Image, n2io::PersistentId(), true))
			{
				return false;
			}
			Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
			if (!Test.TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
			{
				return false;
			}
			Residency = Rigs->GetResidency(*Fixture.Asset);
			Shared = Residency.IsValid() ? Residency->GetRig().Rig : nullptr;
			return Test.TestTrue(TEXT("the authored rig stands"), Shared.IsValid() && Shared->GetRigLogic().GetLibraryRig().lods().length() == NumLODs);
		}

		// The pass that maps every live holder whole from FirstLOD, launched and ended on its worker - the game
		// thread only polls - and taken by a frame end outside every world's tick.
		bool Republish(FAutomationTestBase& Test, uint32 FirstLOD)
		{
			const TSharedPtr<FRL5Residency> Polled = Residency;
			if (!Test.TestTrue(TEXT("the map pass is launched and ends on its worker"),
				FRL5SharedRigsTestSeam::LaunchMapPass(*Residency, FirstLOD) && WaitUntil([&Polled]() { return Polled->IsTaskComplete(); })))
			{
				return false;
			}
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, FPlatformTime::Seconds());
			return Test.TestFalse(TEXT("the frame end publishes it"), Residency->HasTaskInFlight());
		}

		FAnimNodeFixture Fixture;
		URL5SharedRigs* Rigs = nullptr;
		TSharedPtr<FRL5Residency> Residency;
		TSharedPtr<FRL5SharedRig> Shared;
	};
}

// Every type a module of the library's built-ins is registered under is one DNA3's runtime preset admits, so a reserve
// loop over the preset reaches every module with no list of the plugin's. One direction only: the preset is a
// dependency closure and admits id tables no module is registered under, and a rig holds a module only where its
// configuration creates one (GUIToRaw only with a GUI mapping).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5FrameEndThePresetAdmitsEveryRegisteredType,
	"RigLogic5.RL5.FrameEnd.ThePresetAdmitsEveryTypeAModuleIsRegisteredUnder",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5FrameEndThePresetAdmitsEveryRegisteredType::RunTest(const FString& Parameters)
{
	const rl5::UnitType Registered[] = {rl5::modules::GUIToRaw::unitType(), rl5::modules::PSD::unitType(), rl5::modules::ML::unitType(),
		rl5::modules::RBF::unitType(), rl5::modules::Joints::unitType(), rl5::modules::Twist::unitType(), rl5::modules::Swing::unitType(),
		rl5::modules::Constraints::unitType(), rl5::modules::BlendShapeChannels::unitType(), rl5::modules::AnimatedMaps::unitType()};
	pma::ScopedPtr<rl5::Modules> Builtins{rl5::Modules::builtins(FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch))};
	if (Builtins.get() == nullptr)
	{
		AddError(TEXT("the library's built-in module table"));
		return false;
	}
	// Each listed type takes one registration out of the table and none is left: the list is the registered set.
	for (const rl5::UnitType Type : Registered)
	{
		const uint32 Before = Builtins->length();
		Builtins->remove(Type, rl5::kCPUBackend);
		TestEqual(*FString::Printf(TEXT("unit type %u is a built-in module's"), static_cast<uint32>(Type)), Builtins->length(), Before - 1u);
	}
	TestEqual(TEXT("no built-in module's type is left unlisted"), Builtins->length(), 0u);
	const n2io::UnitTypeFilter Runtime = dna3::filters::presets::runtime();
	for (const rl5::UnitType Type : Registered)
	{
		bool bAdmitted = false;
		for (std::size_t Index = 0; Index < Runtime.length; ++Index)
		{
			bAdmitted = bAdmitted || Runtime.types[Index] == Type;
		}
		TestTrue(*FString::Printf(TEXT("the runtime preset admits unit type %u, a built-in module's"), static_cast<uint32>(Type)), bAdmitted);
	}
	return true;
}

// A mapping published whole from LOD 1 evaluates a mesh LOD finer than that at LOD 1, by its own first LOD, and the
// rig's FirstLOD moves with the publish. While a pass is out the rig's non-const face is refused, and a holder replaced
// behind its launch - here by a mesh rebuilt in place - is published nothing by it: the mapping the pass made from the
// capture it listed ends in the publish's release, counted, and the next pass, which the frame end that publishes
// launches, maps the holder at that first LOD.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5FrameEndAMeshLODFinerThanTheFirstEvaluatesAtTheFirst,
	"RigLogic5.RL5.FrameEnd.AMeshLODFinerThanTheMappingsFirstEvaluatesAtTheFirst",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5FrameEndAMeshLODFinerThanTheFirstEvaluatesAtTheFirst::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::FrameEndTests;

	FRigOnAMesh On;
	if (!On.Build(*this, 2u))
	{
		return false;
	}
	USkeletalMesh& Mesh = *On.Fixture.Mesh;
	TestEqual(TEXT("made whole: mesh LOD 0 evaluates at rig LOD 0"), HeldMappingOf(*On.Shared, Mesh)->GetRigLOD(FRL5MeshLOD()).Value, 0u);
	const TSharedPtr<FRL5Residency> Polled = On.Residency;
	if (!TestTrue(TEXT("the map pass is launched and ends on its worker"),
		FRL5SharedRigsTestSeam::LaunchMapPass(*On.Residency, 1u) && WaitUntil([&Polled]() { return Polled->IsTaskComplete(); })))
	{
		return false;
	}
	const TOptional<FRL5FrameEnd> FrameEnd = FRL5SharedRigsTestSeam::MakeFrameEnd(*On.Rigs);
	TestTrue(TEXT("while the pass is out the rig's non-const face is refused"), FrameEnd.IsSet() && FRL5SharedRigsTestSeam::GetRigLogic(*On.Residency, FrameEnd.GetValue()) == nullptr);
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*On.Rigs, FPlatformTime::Seconds());
	const TSharedPtr<const FRL5MeshMapping> FromLOD1 = HeldMappingOf(*On.Shared, Mesh);
	if (!TestTrue(TEXT("the frame end publishes the pass, and launches nothing"), !On.Residency->HasTaskInFlight() && FromLOD1.IsValid()))
	{
		return false;
	}
	TestEqual(TEXT("the mapping's first LOD"), FromLOD1->GetFirstLOD().Value, 1u);
	TestEqual(TEXT("mesh LOD 0 evaluates at rig LOD 1"), FromLOD1->GetRigLOD(FRL5MeshLOD()).Value, 1u);
	TestEqual(TEXT("a mesh LOD past the rig's evaluates at its last"), FromLOD1->GetRigLOD(FRL5MeshLOD{5}).Value, 1u);
	TestTrue(TEXT("LOD 0, finer than the first, maps nothing"), FromLOD1->GetLOD(FRL5RigLOD()).Joints.Num() == 0 && FromLOD1->GetLOD(FRL5RigLOD()).Curves.Num() == 0);
	TestEqual(TEXT("the rig's FirstLOD moved with the publish"), On.Shared->GetFirstLOD().Value, 1u);

	if (!TestTrue(TEXT("the next map pass is launched and ends on its worker"),
		FRL5SharedRigsTestSeam::LaunchMapPass(*On.Residency, 1u) && WaitUntil([&Polled]() { return Polled->IsTaskComplete(); })))
	{
		return false;
	}
	TArray<FName> MorphTargetNames(Mesh.GetMorphTargetNames());
	MorphTargetNames.Add(FName(TEXT("added")));
	Mesh.SetMorphTargetNames(MoveTemp(MorphTargetNames));
	const FRL5PublishedMapping Behind = On.Shared->GetMapping(Mesh, ERL5NameCheck::Skip);
	TestTrue(TEXT("behind the launch, the mesh rebuilt in place gets its holder replaced over a capture the pass did not list, with no mapping"), !Behind.Mapping.IsValid());
	FRL5Residency::WaitForReleases();
	const FRL5ReleaseCounts Ahead = *FRL5SharedRigsTestSeam::GetTestRecord(*On.Shared);
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*On.Rigs, FPlatformTime::Seconds());
	if (!TestTrue(TEXT("the frame end that publishes the pass launches the next, of the replaced holder"), On.Residency->HasTaskInFlight()))
	{
		return false;
	}
	FRL5Residency::WaitForReleases();
	TestFalse(TEXT("the holder replaced behind the launch is published nothing"), HeldMappingOf(*On.Shared, Mesh).IsValid());
	TestEqual(TEXT("the mapping the pass made from the capture it listed ends in the publish's release, counted"),
		FRL5SharedRigsTestSeam::GetTestRecord(*On.Shared)->NumMappingsDestroyed, Ahead.NumMappingsDestroyed + 1u);
	if (!TestTrue(TEXT("the next pass ends on its worker"), WaitUntil([&Polled]() { return Polled->IsTaskComplete(); })))
	{
		return false;
	}
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*On.Rigs, FPlatformTime::Seconds());
	TestFalse(TEXT("the frame end behind it publishes the next pass, and launches nothing"), On.Residency->HasTaskInFlight());
	const TSharedPtr<const FRL5MeshMapping> Mapped = HeldMappingOf(*On.Shared, Mesh);
	TestTrue(TEXT("the next pass maps it, at the rig's first LOD"), Mapped.IsValid() && Mapped->GetFirstLOD().Value == 1u);
	return true;
}

// Between a world's tick start and end no frame end is made: the end of a frame there, the public Advance and the
// compiling manager's pump leave a completed map pass untaken, its holder's mapping as it was, one line logged; the
// first end of a frame behind the tick publishes it. The subsystem's counters are called as UWorld::Tick's broadcasts
// reach them, which their registration is checked for: broadcasting the engine's delegates would tick every
// listener's world.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5FrameEndNoFrameEndInsideAWorldsTick,
	"RigLogic5.RL5.FrameEnd.NoFrameEndIsMadeWhileAWorldIsInsideItsTick",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5FrameEndNoFrameEndInsideAWorldsTick::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::FrameEndTests;

	FRigOnAMesh On;
	if (!On.Build(*this, 1u))
	{
		return false;
	}
	URL5SharedRigs& Rigs = *On.Rigs;
	if (!TestTrue(TEXT("the world tick counters and the end of a frame reach the subsystem"), FWorldDelegates::OnWorldTickStart.IsBoundToObject(&Rigs)
			&& FWorldDelegates::OnWorldTickEnd.IsBoundToObject(&Rigs) && FCoreDelegates::OnEndFrame.IsBoundToObject(&Rigs))
		|| !TestTrue(TEXT("outside every world's tick a frame end is made"), FRL5SharedRigsTestSeam::MakeFrameEnd(Rigs).IsSet()))
	{
		return false;
	}
	const FRL5MeshMapping* Before = HeldMappingOf(*On.Shared, *On.Fixture.Mesh).Get();
	FLoggedLines Waits(TEXT("waits for a frame's end"));

	bool bInTick = true;
	FRL5SharedRigsTestSeam::OnWorldTickStart(Rigs);
	ON_SCOPE_EXIT
	{
		if (bInTick)
		{
			FRL5SharedRigsTestSeam::OnWorldTickEnd(Rigs);
		}
	};
	TestFalse(TEXT("inside a world's tick no frame end is made"), FRL5SharedRigsTestSeam::MakeFrameEnd(Rigs).IsSet());
	const TSharedPtr<FRL5Residency> Polled = On.Residency;
	if (!TestTrue(TEXT("the map pass is launched and ends on its worker"),
		FRL5SharedRigsTestSeam::LaunchMapPass(*On.Residency, 0u) && WaitUntil([&Polled]() { return Polled->IsTaskComplete(); })))
	{
		return false;
	}
	FRL5SharedRigsTestSeam::OnEndFrame(Rigs);
	TestTrue(TEXT("the end of a frame inside the tick leaves the pass untaken and the holder's mapping as it was"), On.Residency->IsTaskComplete() && HeldMappingOf(*On.Shared, *On.Fixture.Mesh).Get() == Before);

	bInTick = false;
	FRL5SharedRigsTestSeam::OnWorldTickEnd(Rigs);
	FRL5SharedRigsTestSeam::Advance(Rigs, FPlatformTime::Seconds());
	TestTrue(TEXT("outside it the public Advance leaves it as well"), On.Residency->IsTaskComplete() && HeldMappingOf(*On.Shared, *On.Fixture.Mesh).Get() == Before);
	FAssetCompilingManager::Get().ProcessAsyncTasks(false);
	TestTrue(TEXT("and so does the compiling manager's pump"), On.Residency->IsTaskComplete() && HeldMappingOf(*On.Shared, *On.Fixture.Mesh).Get() == Before);
	TestEqual(TEXT("one line says it waits, however often"), Waits.Lines.Num(), 1);

	FRL5SharedRigsTestSeam::OnEndFrame(Rigs);
	TestTrue(TEXT("the end of a frame behind the tick publishes it"), !On.Residency->HasTaskInFlight() && HeldMappingOf(*On.Shared, *On.Fixture.Mesh).Get() != Before);
	return true;
}

// What a mapping costs, printed in microseconds (lower is better): the mesh's capture on the game thread at its first
// bind, and the map pass of one holder from its launch to its end, on a worker the game thread only polls.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5FrameEndTheMappingOfAMeshIsTimed,
	"RigLogic5.RL5.FrameEnd.TheMappingOfAMeshIsTimed",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5FrameEndTheMappingOfAMeshIsTimed::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::FrameEndTests;

	FRigOnAMesh On;
	if (!On.Build(*this, 1u))
	{
		return false;
	}
	const double CaptureStart = FPlatformTime::Seconds();
	const TSharedRef<const FRL5MeshCapture> Capture = FRL5MeshCapture::Read(*On.Fixture.Mesh);
	const double CaptureSeconds = FPlatformTime::Seconds() - CaptureStart;
	On.Shared->GetMapping(*On.Fixture.Mesh, ERL5NameCheck::Skip);
	const double PassStart = FPlatformTime::Seconds();
	if (!On.Republish(*this, 0u))
	{
		return false;
	}
	const double PassSeconds = FPlatformTime::Seconds() - PassStart;
	// FRL5MeshNames::Resolve and FRL5MeshMapping::Create alone, the median of repeated calls: what a pass costs its worker for each holder.
	const FRL5RigNames Names = FRL5RigNames::Read(On.Fixture.Rig.Image->TryLock(), static_cast<uint32>(On.Shared->GetRigLogic().GetLibraryRig().lods().length()), n2io::PersistentId());
	TArray<double> CreateSeconds;
	for (int32 Repetition = 0; Repetition < 21; ++Repetition)
	{
		const double CreateStart = FPlatformTime::Seconds();
		FRL5MeshMapping::Create(On.Shared->GetRigLogic(), *On.Shared->GetRigLogic().GetLibraryRig().plan(), FRL5MeshNames::Resolve(Names, *Capture), *Capture, FRL5RigLOD());
		CreateSeconds.Add(FPlatformTime::Seconds() - CreateStart);
	}
	CreateSeconds.Sort();
	AddInfo(FString::Printf(TEXT("mesh capture on the game thread: %.1f us (%d bones); FRL5MeshNames::Resolve and FRL5MeshMapping::Create: %.1f us median of %d; map pass launch to publish: %.1f us"),
		CaptureSeconds * 1.0e6, Capture->BoneNames.Num(), CreateSeconds[CreateSeconds.Num() / 2] * 1.0e6, CreateSeconds.Num(), PassSeconds * 1.0e6));
	TestTrue(TEXT("the pass mapped the mesh's joints"), FRL5SharedRigsTestSeam::GetSummary(*HeldMappingOf(*On.Shared, *On.Fixture.Mesh)).MappedJoints > 0);
	return true;
}

// A mesh reported with its LOD ahead of the rig is mapped on the task that makes the rig: the mesh's holder stands at the
// take, and the mesh's first mapping is made nowhere else.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5FrameEndAMeshClaimedAheadOfItsRigIsMappedOnTheRigsTask,
	"RigLogic5.RL5.FrameEnd.AMeshClaimedAheadOfItsRigIsMappedOnTheRigsTask",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5FrameEndAMeshClaimedAheadOfItsRigIsMappedOnTheRigsTask::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	FAnimNodeFixture Fixture;
	Fixture.Rig = AuthorRig(*this, 1u);
	if (!Fixture.Rig.Image.IsValid())
	{
		return false;
	}
	const TCHAR* const Unprefixed[] = {TEXT("")};
	Fixture.BuildSkeletalMesh(Unprefixed);
	const TSharedRef<FRL5Residency> Residency = FRL5Residency::Create(Fixture.Rig.Image.ToSharedRef(), FRL5Configuration(n2io::PersistentId(), nullptr), EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never, rl5::UnitRepresentation::Compiled, TEXT("claimed mesh"));
	FLoggedLines Mapped(TEXT("mesh mapping:"));
	Residency->KeepAlive(FRL5MeshLOD{0}, nullptr, Fixture.Mesh.Get());
	const TSharedRef<FRL5Residency> Polled = Residency;
	if (!TestTrue(TEXT("the LOD reported launches the rig's task, which ends on its worker"), WaitUntil([&Polled]() { return Polled->IsTaskComplete(); })))
	{
		return false;
	}
	const int32 NumMappedOnTheTask = Mapped.Lines.Num();
	const bool bTaken = Residency->Advance(FPlatformTime::Seconds(), FPlatformTime::Seconds());
	const TSharedPtr<FRL5SharedRig> Shared = Residency->GetRig().Rig;
	if (!TestTrue(TEXT("the rig is taken"), bTaken && Shared.IsValid()))
	{
		return false;
	}
	const TSharedPtr<const FRL5MeshMapping> Mapping = HeldMappingOf(*Shared, *Fixture.Mesh);
	TestEqual(TEXT("the mesh was mapped once, on the task, ahead of the take"), NumMappedOnTheTask, 1);
	TestEqual(TEXT("its bind's mapping is the task's: none is made on the game thread"), Mapped.Lines.Num(), 1);
	TestTrue(TEXT("the mapping maps the mesh's joints"), FRL5SharedRigsTestSeam::GetSummary(*Mapping).MappedJoints > 0);
	return true;
}

namespace UE::RL5Module::FrameEndTests
{
	// Whether the residency's task, where one is in flight, ends within half a minute; an error names the wait where not.
	static bool WaitForTheTask(FAutomationTestBase& Test, const TSharedPtr<FRL5Residency>& Residency)
	{
		const bool bEnded = WaitUntil([&Residency]() { return !Residency->HasTaskInFlight() || Residency->IsTaskComplete(); });
		if (!bEnded)
		{
			Test.AddError(TEXT("the residency's task did not end within half a minute"));
		}
		return bEnded;
	}
}

// A mesh bound to a rig that stands - no claim named it ahead of the rig - is mapped on the residency's task: from its
// first bind its node passes the source pose through for two frames, the frame end of the first launching the pass and
// the second's publishing it, and evaluates the rig from the third; no mapping is made on the game thread, and the
// pass's is FRL5MeshMapping::Create's, table for table.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5FrameEndAMeshBoundToAStandingRigIsMappedOnTheTask,
	"RigLogic5.RL5.FrameEnd.AMeshBoundToAStandingRigPassesTheSourcePoseThroughForTwoFramesAndIsMappedOnTheTask",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5FrameEndAMeshBoundToAStandingRigIsMappedOnTheTask::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::FrameEndTests;

	FAnimNodeFixture Fixture;
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Fixture.BuildMesh(*this, false) || !TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	const TSharedPtr<FRL5SharedRig> Shared = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Fixture.Asset).Rig;
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Fixture.Asset);
	if (!TestTrue(TEXT("the rig stands ahead of any node"), Shared.IsValid() && Residency.IsValid()))
	{
		return false;
	}
	UDNA3AssetUserData* UserData = NewObject<UDNA3AssetUserData>(Fixture.Mesh.Get(), NAME_None, RF_Transient);
	UserData->DNA3Asset = Fixture.Asset.Get();
	Fixture.Mesh->AddAssetUserData(UserData);
	const uint32 CreatedBefore = FRL5SharedRigsTestSeam::GetNumMappingsCreatedOnTheGameThread(Shared->GetRigLogic());
	Fixture.BuildComponent(URL5AnimInstance::StaticClass());
	TArray<bool> Bound;
	for (int32 Frame = 0; Frame < 4; ++Frame)
	{
		Fixture.Tick();
		Bound.Add(Fixture.Native()->GetRigInstance() != nullptr);
		if (!WaitForTheTask(*this, Residency))
		{
			return false;
		}
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, FPlatformTime::Seconds());
	}
	TestTrue(TEXT("the node passes the source pose through for two frames and evaluates the rig from the third"), Bound == TArray<bool>({false, false, true, true}));
	TestNoneOnTheGameThread(*this, TEXT("no mapping is made on the game thread"), FRL5SharedRigsTestSeam::GetNumMappingsCreatedOnTheGameThread(Shared->GetRigLogic()), CreatedBefore);
	const uint32 AheadOfTheTwin = FRL5SharedRigsTestSeam::GetNumMappingsCreatedOnTheGameThread(Shared->GetRigLogic());
	TestTrue(TEXT("the pass's mapping is FRL5MeshMapping::Create's over what it read, table for table"), IsTheTwinOfCreate(*Shared, Shared->GetMapping(*Fixture.Mesh, ERL5NameCheck::Skip)));
	TestEqual(TEXT("the twin, made on the game thread, is counted"), FRL5SharedRigsTestSeam::GetNumMappingsCreatedOnTheGameThread(Shared->GetRigLogic()), AheadOfTheTwin + 1u);
	return true;
}

// A LOD reported with a mesh while a task that unloads alone is in flight and no rig stands reads no mesh, so the first use
// behind it maps none: the mesh gets its mapping at its bind, from the pass the next frame end launches, and that mapping is
// FRL5MeshMapping::Create's, table for table.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5FrameEndAClaimMadeDuringAnUnloadWithNoRigGetsItsMappingAtBind,
	"RigLogic5.RL5.FrameEnd.AClaimMadeDuringAnUnloadOnlyTaskWithNoRigGetsItsMappingAtBind",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5FrameEndAClaimMadeDuringAnUnloadWithNoRigGetsItsMappingAtBind::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::FrameEndTests;

	FAnimNodeFixture Fixture;
	Fixture.Rig = AuthorRig(*this, 1u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Fixture.Rig.Image.IsValid() || !TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	const TCHAR* const Unprefixed[] = {TEXT("")};
	Fixture.BuildSkeletalMesh(Unprefixed);
	FHeldByteSource* Held = nullptr;
	const TArray<uint8> Bytes(Fixture.Rig.Image->GetBytes());
	UDNA3Asset* Asset = MakeHeldAsset(Fixture.Rig.Image.ToSharedRef(), Bytes, Held);
	const TSharedPtr<FRL5Residency> Residency = Asset != nullptr ? Rigs->GetResidency(*Asset) : nullptr;
	const TOptional<FRL5FrameEnd> FrameEnd = FRL5SharedRigsTestSeam::MakeFrameEnd(*Rigs);
	if (!TestTrue(TEXT("a streamed asset of the authored rig, its residency, a frame end"), Residency.IsValid() && FrameEnd.IsSet()))
	{
		return false;
	}
	AddExpectedErrorPlain(TEXT("the DNA3 asset's image did not arrive: the fetch of its units failed"), EAutomationExpectedErrorFlags::Contains, 1);
	const double Now = 100.0;
	const double Later = Now + 1000.0;
	Residency->KeepAlive(FRL5MeshLOD{0});
	Residency->Advance(Now, Now, FrameEnd.GetPtrOrNull());
	// The first use's task, launched with the fetch, commits the failed reads and ends; its take is the miss, and the
	// frame's end behind it leaves LOD 0 unreported, to lapse.
	Held->Release([](int32) { return n2io::ReadResult::Status::Failed; });
	Residency->WaitForTask();
	FRL5SharedRigsTestSeam::EndFrame(*Residency, Now, FrameEnd.GetPtrOrNull());
	const bool bUnloadLaunched = Residency->Advance(Later, Later, FrameEnd.GetPtrOrNull()) && Residency->HasTaskInFlight() && !Residency->GetRig().Rig.IsValid();
	Residency->KeepAlive(FRL5MeshLOD{0}, nullptr, Fixture.Mesh.Get());
	if (!TestTrue(TEXT("behind a miss whose LOD lapsed, the task that unloads alone is in flight with no rig when the mesh is reported"), bUnloadLaunched))
	{
		return false;
	}
	TSharedPtr<FRL5SharedRig> Shared;
	// Each frame lands the reads held ahead of its wait: the first use's task is launched with its fetch.
	for (int32 Frame = 0; Frame < 8 && !Shared.IsValid(); ++Frame)
	{
		Held->Release([](int32) { return n2io::ReadResult::Status::Done; });
		if (!WaitForTheTask(*this, Residency))
		{
			return false;
		}
		Residency->Advance(Later, Later, FrameEnd.GetPtrOrNull());
		Shared = Residency->GetRig().Rig;
	}
	if (!TestTrue(TEXT("the report's fetch and first use make the rig within eight frame ends"), Shared.IsValid()))
	{
		return false;
	}
	TestFalse(TEXT("the first use mapped no mesh: the report read none"), HeldMappingOf(*Shared, *Fixture.Mesh).IsValid());
	for (int32 Frame = 0; Frame < 8 && !HeldMappingOf(*Shared, *Fixture.Mesh).IsValid(); ++Frame)
	{
		if (!WaitForTheTask(*this, Residency))
		{
			return false;
		}
		Residency->Advance(Later, Later, FrameEnd.GetPtrOrNull());
	}
	TestTrue(TEXT("the pass the frame ends behind the bind launch maps it, as FRL5MeshMapping::Create maps it, table for table"), IsTheTwinOfCreate(*Shared, Shared->GetMapping(*Fixture.Mesh, ERL5NameCheck::Skip)));
	if (WaitForTheTask(*this, Residency))
	{
		Held->Release([](int32) { return n2io::ReadResult::Status::Done; });
	}
	return true;
}

namespace UE::RL5Module::FrameEndTests
{
	// On's mesh on a component of the native host, ticked behind frames' ends until its node evaluates the rig at
	// rig LOD 0: that instance, or null with an error.
	static const FRL5RigInstance* BindAComponent(FAutomationTestBase& Test, FRigOnAMesh& On)
	{
		On.Fixture.BuildComponent(URL5AnimInstance::StaticClass());
		for (int32 Frame = 0; Frame < 4 && On.Fixture.Native()->GetRigInstance() == nullptr; ++Frame)
		{
			On.Fixture.Tick();
			if (!WaitForTheTask(Test, On.Residency))
			{
				return nullptr;
			}
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(*On.Rigs, FPlatformTime::Seconds());
		}
		const FRL5RigInstance* Made = On.Fixture.Native()->GetRigInstance();
		return Test.TestTrue(TEXT("the component's node evaluates the rig at rig LOD 0"), Made != nullptr && Made->GetLibraryInstance().lod(0u) == 0u) ? Made : nullptr;
	}
}

// A publish while a node is bound - a mapping whole from LOD 1, where the authored rig evaluates nothing - reaches the
// node through the bind of the frame end that publishes it, on the game thread, never in its evaluation: the node's next
// evaluation, no update behind the publish, takes that bind's mapping once and evaluates it at rig LOD 1 on the same
// instance; the update behind takes nothing more.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5FrameEndAPublishReachesANodeAtItsBind,
	"RigLogic5.RL5.FrameEnd.APublishWhileANodeIsBoundReachesItsNextEvaluationThroughTheBindOfTheFrameEndThatPublishesItOnTheSameInstance",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5FrameEndAPublishReachesANodeAtItsBind::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::FrameEndTests;

	FRigOnAMesh On;
	const FRL5RigInstance* Made = On.Build(*this, 2u) ? BindAComponent(*this, On) : nullptr;
	if (Made == nullptr)
	{
		return false;
	}
	const FAnimNode_RL5& Node = FNativeHost::NodeOf(*On.Fixture.Native());
	const uint32 Binds = FRL5SharedRigsTestSeam::GetNumFrameEndBinds(*On.Rigs);
	const auto Ahead = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node);
	if (!On.Republish(*this, 1u))
	{
		return false;
	}
	TestEqual(TEXT("the frame end that publishes binds the node once"), FRL5SharedRigsTestSeam::GetNumFrameEndBinds(*On.Rigs), Binds + 1u);
	TestEqual(TEXT("and nothing is applied ahead of the node's evaluation"), FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumApplies, Ahead.NumApplies);
	On.Fixture.Evaluate();
	TestTrue(TEXT("behind the publish, with no update, the evaluation takes the published mapping once, a swap, and reads it at rig LOD 1 on the same instance"),
		FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumApplies == Ahead.NumApplies + 1u && FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumSwaps == Ahead.NumSwaps + 1u
		&& On.Fixture.Native()->GetRigInstance() == Made && Made->GetLibraryInstance().lod(0u) == 1u);
	On.Fixture.Tick();
	TestTrue(TEXT("the update behind applies nothing more, on the same instance at rig LOD 1"),
		FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumApplies == Ahead.NumApplies + 1u && On.Fixture.Native()->GetRigInstance() == Made && Made->GetLibraryInstance().lod(0u) == 1u);
	return true;
}

// The same publish, the component evaluated on another thread, as the engine's parallel evaluation runs it, behind the
// frame end that publishes and binds, the game thread waiting: until the node's evaluation takes the bind, the mapping
// its node held stands, held by the node's copy; that evaluation, on the other thread, takes the published mapping,
// reads it at rig LOD 1 on the same instance and hands the one it held, its last reference, to the release, which ends
// it. That thread is none the task graph spawned, so it has no inherited application time: the node's update the
// evaluation runs stamps the game thread's frame time and raises no ensure, which the test framework reports as an error.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5FrameEndAWorkerReadsTheMappingItsNodeHolds,
	"RigLogic5.RL5.FrameEnd.AnEvaluationOnAWorkerBehindAPublishTakesThePublishedMappingAndHandsTheOneItsNodeHeldToTheRelease",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5FrameEndAWorkerReadsTheMappingItsNodeHolds::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::FrameEndTests;

	FRigOnAMesh On;
	const FRL5RigInstance* Made = On.Build(*this, 2u) ? BindAComponent(*this, On) : nullptr;
	if (Made == nullptr)
	{
		return false;
	}
	const TWeakPtr<const FRL5MeshMapping> Held = On.Shared->GetMapping(*On.Fixture.Mesh, ERL5NameCheck::Skip).Mapping;
	if (!On.Republish(*this, 1u))
	{
		return false;
	}
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("behind the publish, its bind not yet taken, the mapping the node held stands"), Held.IsValid());
	Async(EAsyncExecution::Thread, [&On]() { On.Fixture.Evaluate(); }).Wait();
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("the evaluation on another thread takes the published mapping and reads it at rig LOD 1, on the same instance"),
		On.Fixture.Native()->GetRigInstance() == Made && Made->GetLibraryInstance().lod(0u) == 1u);
	TestFalse(TEXT("and hands the mapping the node held, its last reference, to the release, which ends it"), Held.IsValid());
	// A frame's time no stamp holds yet, set on the game thread; the one ahead taken back behind.
	const double FrameTimeAhead = FApp::GetCurrentTime();
	const double FrameTime = FrameTimeAhead + 1.0;
	FApp::SetCurrentTime(FrameTime);
	ON_SCOPE_EXIT
	{
		FApp::SetCurrentTime(FrameTimeAhead);
	};
	Async(EAsyncExecution::Thread, [&On]() { On.Fixture.Evaluate(); }).Wait();
	TestTrue(TEXT("the next evaluation on another thread reads the published mapping, on the same instance"),
		On.Fixture.Native()->GetRigInstance() == Made && Made->GetLibraryInstance().lod(0u) == 1u);
	const TOptional<double> Stamped = FRL5SharedRigsTestSeam::GetLastUpdatedSeconds(FNativeHost::NodeOf(*On.Fixture.Native()));
	TestTrue(TEXT("the node's update on that thread stamped the game thread's frame time"), Stamped.IsSet() && Stamped.GetValue() == FrameTime);
	return true;
}

// A node evaluated on another thread with no update between, while the game thread changes the rig's table: a second
// mesh's holder added (the table grows), the node's own holder replaced - its mesh rebuilt in place ahead of the
// evaluations - and the second mesh's holder dropped by a purge. Every evaluation reads the mapping the node holds, at
// rig LOD 0, on the same instance, and that mapping stands behind the release's wait. The frame end that publishes the
// replaced holder's mapping runs behind the evaluations' join, as the engine joins a component's evaluation ahead of
// a frame end, whose bind writes what the node's next evaluation reads: that evaluation takes the replaced holder and
// hands the node's former mapping to the release. The meshes change only while no evaluation runs: what is pinned is
// the plugin's table, not the engine's mesh.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5FrameEndAWorkerReadsItsNodesMappingWhileTheTableChanges,
	"RigLogic5.RL5.FrameEnd.AnEvaluationOnAWorkerReadsTheMappingItsNodeHoldsWhileTheRigsTableGrowsIsReplacedAndIsPurged",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5FrameEndAWorkerReadsItsNodesMappingWhileTheTableChanges::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::FrameEndTests;

	FRigOnAMesh On;
	const FRL5RigInstance* Made = On.Build(*this, 2u) ? BindAComponent(*this, On) : nullptr;
	if (Made == nullptr)
	{
		return false;
	}
	USkeletalMesh& Mesh = *On.Fixture.Mesh;
	const TWeakPtr<const FRL5MeshMapping> Held = HeldMappingOf(*On.Shared, Mesh);
	const TCHAR* const Unprefixed[] = {TEXT("")};
	FAnimNodeFixture Second;
	Second.BuildSkeletalMesh(Unprefixed);
	TArray<FName> MorphTargetNames(Mesh.GetMorphTargetNames());
	MorphTargetNames.Add(FName(TEXT("added")));
	Mesh.SetMorphTargetNames(MoveTemp(MorphTargetNames));

	// Written by the evaluating thread alone, read behind its wait.
	TArray<uint32> EvaluatedLODs;
	bool bSameInstance = true;
	// Taken here: the anim instance hands its proxy out on the game thread alone. The proxy, and the node in it, live as
	// long as the fixture's anim instance, which outlives the wait; the evaluating thread reads the node it evaluates.
	const FAnimNode_RL5* const Node = &FNativeHost::NodeOf(*On.Fixture.Native());
	TFuture<void> Evaluating = Async(EAsyncExecution::Thread, [&On, &EvaluatedLODs, &bSameInstance, Made, Node]()
	{
		for (int32 Index = 0; Index < 256; ++Index)
		{
			On.Fixture.Evaluate();
			EvaluatedLODs.Add(Made->GetLibraryInstance().lod(0u));
			bSameInstance = bSameInstance && FRL5SharedRigsTestSeam::GetRigInstance(*Node) == Made;
		}
	});
	On.Shared->GetMapping(*Second.Mesh, ERL5NameCheck::Skip);
	const bool bGrown = FRL5SharedRigsTestSeam::GetNumLiveHolders(*On.Shared) == 2;
	const FRL5PublishedMapping Replaced = On.Shared->GetMapping(Mesh, ERL5NameCheck::Skip);
	Second.Mesh->MarkAsGarbage();
	On.Residency->Purge();
	const bool bPurged = FRL5SharedRigsTestSeam::GetNumLiveHolders(*On.Shared) == 1;
	Evaluating.Wait();
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("the table grew, the node's holder was replaced, unmapped, and the purge dropped the second mesh's holder"),
		bGrown && !Replaced.Mapping.IsValid() && bPurged);
	TestTrue(TEXT("every evaluation on the other thread read the mapping its node holds, at rig LOD 0, on the same instance, and that mapping stands"),
		EvaluatedLODs.Num() == 256 && !EvaluatedLODs.ContainsByPredicate([](uint32 LOD) { return LOD != 0u; }) && bSameInstance && Held.IsValid());
	if (!On.Republish(*this, 1u))
	{
		return false;
	}
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("behind the evaluations' join the frame end publishes the replaced holder's mapping, and the mapping the node holds stands until its evaluation"),
		HeldMappingOf(*On.Shared, Mesh).IsValid() && Held.IsValid());
	Async(EAsyncExecution::Thread, [&On]() { On.Fixture.Evaluate(); }).Wait();
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("the next evaluation on the other thread takes the replaced holder at rig LOD 1 and hands the node's former mapping to the release, which ends it"),
		On.Fixture.Native()->GetRigInstance() != nullptr && On.Fixture.Native()->GetRigInstance()->GetLibraryInstance().lod(0u) == 1u && !Held.IsValid());
	return true;
}

// What a holder held when the rig's table replaces or drops it ends in the release, never on the game thread: a mapping
// published and taken by no node, then its mesh rebuilt in place and looked up, ends with its capture in one release,
// which counts it; so does the mapping of a collected mesh's holder, dropped by the purge.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5FrameEndWhatAReplacedOrDroppedHolderHeldEndsInTheRelease,
	"RigLogic5.RL5.FrameEnd.TheMappingAReplacedOrDroppedHolderHeldEndsInTheRelease",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5FrameEndWhatAReplacedOrDroppedHolderHeldEndsInTheRelease::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::FrameEndTests;

	FRigOnAMesh On;
	if (!On.Build(*this, 1u))
	{
		return false;
	}
	USkeletalMesh& Mesh = *On.Fixture.Mesh;
	const TCHAR* const Unprefixed[] = {TEXT("")};
	FAnimNodeFixture Collected;
	Collected.BuildSkeletalMesh(Unprefixed);
	On.Shared->GetMapping(Mesh, ERL5NameCheck::Skip);
	On.Shared->GetMapping(*Collected.Mesh, ERL5NameCheck::Skip);
	if (!On.Republish(*this, 0u))
	{
		return false;
	}
	FRL5Residency::WaitForReleases();
	const TWeakPtr<const FRL5MeshMapping> Replaced = HeldMappingOf(*On.Shared, Mesh);
	const TWeakPtr<const FRL5MeshMapping> Dropped = HeldMappingOf(*On.Shared, *Collected.Mesh);
	const FRL5ReleaseCounts Ahead = *FRL5SharedRigsTestSeam::GetTestRecord(*On.Shared);
	if (!TestTrue(TEXT("both meshes' mappings published, taken by no node"), Replaced.IsValid() && Dropped.IsValid()))
	{
		return false;
	}

	TArray<FName> MorphTargetNames(Mesh.GetMorphTargetNames());
	MorphTargetNames.Add(FName(TEXT("added")));
	Mesh.SetMorphTargetNames(MoveTemp(MorphTargetNames));
	const bool bUnmapped = !On.Shared->GetMapping(Mesh, ERL5NameCheck::Skip).Mapping.IsValid();
	FRL5Residency::WaitForReleases();
	const FRL5ReleaseCounts BehindTheReplace = *FRL5SharedRigsTestSeam::GetTestRecord(*On.Shared);
	TestTrue(TEXT("the mesh rebuilt in place replaces its holder, unmapped; the mapping it held ends in one release, counted"),
		bUnmapped && !Replaced.IsValid() && BehindTheReplace.NumMappingsDestroyed == Ahead.NumMappingsDestroyed + 1u && BehindTheReplace.NumNodeReleases == Ahead.NumNodeReleases + 1u);

	Collected.Mesh.Reset();
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	On.Residency->Purge();
	FRL5Residency::WaitForReleases();
	const FRL5ReleaseCounts BehindThePurge = *FRL5SharedRigsTestSeam::GetTestRecord(*On.Shared);
	TestTrue(TEXT("the collected mesh's holder is dropped; the mapping it held ends in one release, counted"),
		FRL5SharedRigsTestSeam::GetNumLiveHolders(*On.Shared) == 1 && !Dropped.IsValid()
		&& BehindThePurge.NumMappingsDestroyed == BehindTheReplace.NumMappingsDestroyed + 1u && BehindThePurge.NumNodeReleases == BehindTheReplace.NumNodeReleases + 1u);
	return true;
}

// Compose bit for bit at every mask a joint's written attributes can take - each translation element, the rotation as
// one, each scale element: 128 masks - against the transform spelled out here from the same floats in the same order
// (single-precision adds, the neutral's quaternion times the delta's); Decompose of it at the same mask read gives the
// deltas back.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5MeshMappingComposeIsBitForBitAtEveryMask,
	"RigLogic5.RL5.MeshMapping.ComposeWritesEachOfTheJointsMasksBitForBitAndDecomposeGivesItsDeltasBack",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5MeshMappingComposeIsBitForBitAtEveryMask::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	const auto SameBytes = [](const FTransform& A, const FTransform& B)
	{
		const FVector AT = A.GetTranslation();
		const FVector BT = B.GetTranslation();
		const FQuat AR = A.GetRotation();
		const FQuat BR = B.GetRotation();
		const FVector AS = A.GetScale3D();
		const FVector BS = B.GetScale3D();
		return FMemory::Memcmp(&AT, &BT, sizeof(FVector)) == 0 && FMemory::Memcmp(&AR, &BR, sizeof(FQuat)) == 0 && FMemory::Memcmp(&AS, &BS, sizeof(FVector)) == 0;
	};
	int32 NumComposed = 0;
	int32 NumDecomposed = 0;
	for (uint32 Mask = 0; Mask < 128u; ++Mask)
	{
		const bool bRotation = (Mask & 0x08u) != 0;
		const uint16 Written = static_cast<uint16>((Mask & 0x07u) | (bRotation ? FRL5JointMapping::Rotation : 0u) | ((Mask & 0x70u) << 3));
		FComposedJoint Fixture(Written, 0);
		Fixture.SetDelta(QuarterTurnAboutXDelta);
		const float* N = Fixture.Neutral;
		const auto D = [&Fixture](int32 Attribute) { return Fixture.DeltaOf(Attribute); };
		FTransform Expected = IncomingPose();
		if (Written == FRL5JointMapping::AllAttributes)
		{
			Expected = FTransform(FQuat(N[3], N[4], N[5], N[6]) * FQuat(D(3), D(4), D(5), D(6)), FVector(N[0] + D(0), N[1] + D(1), N[2] + D(2)), FVector(N[7] + D(7), N[8] + D(8), N[9] + D(9)));
		}
		else
		{
			FVector Translation = Expected.GetTranslation();
			FVector Scale = Expected.GetScale3D();
			for (int32 Axis = 0; Axis < 3; ++Axis)
			{
				Translation[Axis] = (Written & (1 << Axis)) != 0 ? N[Axis] + D(Axis) : Translation[Axis];
				Scale[Axis] = (Written & (1 << (FRL5JointMapping::FirstScaleAttribute + Axis))) != 0 ? N[FRL5JointMapping::FirstScaleAttribute + Axis] + D(FRL5JointMapping::FirstScaleAttribute + Axis) : Scale[Axis];
			}
			Expected.SetTranslation(Translation);
			if (bRotation)
			{
				Expected.SetRotation(FQuat(N[3], N[4], N[5], N[6]) * FQuat(D(3), D(4), D(5), D(6)));
			}
			Expected.SetScale3D(Scale);
		}
		FTransform Composed = IncomingPose();
		FRL5MeshMapping::Compose(Fixture.Joint.Base, Fixture.Joint.Written, Fixture.Neutral, Fixture.Delta, FComposedJoint::LaneStride, Composed);
		NumComposed += SameBytes(Composed, Expected) ? 1 : 0;

		FComposedJoint Read(0, Written);
		FRL5MeshMapping::Decompose(Read.Joint.Base, Read.Joint.Read, Composed, Read.Neutral, Read.Delta, FComposedJoint::LaneStride);
		bool bBack = Read.OtherLanesHoldTheSentinel();
		for (int32 Attribute = 0; Attribute < FRL5JointMapping::NumAttributes; ++Attribute)
		{
			const bool bRead = (Written & (1 << Attribute)) != 0;
			bBack = bBack && FMath::IsNearlyEqual(Read.DeltaOf(Attribute), bRead ? QuarterTurnAboutXDelta[Attribute] : FComposedJoint::Sentinel, 1.0e-6f);
		}
		NumDecomposed += bBack ? 1 : 0;
	}
	TestEqual(TEXT("at every one of the 128 masks Compose writes the spelled-out transform byte for byte"), NumComposed, 128);
	TestEqual(TEXT("at every one of the 128 masks Decompose of it gives the read deltas back and leaves every other element"), NumDecomposed, 128);
	return true;
}

// Compose at a joint of each class of mask the node's log counts - every attribute, translation and rotation, rotation
// alone (the authored rig's twist), other parts (the authored rig's jaw and brow, rotation and scale, scale alone, one
// translation element, two), none - against the per-attribute rule spelled out here: a written attribute is the neutral
// composed with the delta, any other the incoming pose's, and a component with no attribute written keeps its register
// whole. The incoming registers hold a fourth element no setter writes, so the whole transform's bytes distinguish a component
// stored anew from one kept, which the 128 masks' pin, comparing elements, does not.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5MeshMappingComposeOfEachMaskClassIsThePerAttributeRule,
	"RigLogic5.RL5.MeshMapping.ComposeOfEachMaskClassIsThePerAttributeRuleOverTheWholeTransformsBytes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5MeshMappingComposeOfEachMaskClassIsThePerAttributeRule::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	FTransform Incoming = IncomingPose();
	Incoming.SetTranslationRegister(MakeVectorRegisterDouble(7.0, 8.0, 9.0, 11.0));
	Incoming.SetScale3DRegister(MakeVectorRegisterDouble(3.0, 4.0, 5.0, 13.0));
	const uint16 Masks[] = {
		FRL5JointMapping::AllAttributes,
		FRL5JointMapping::Translation | FRL5JointMapping::Rotation,
		FAuthoredRig::Joints()[FAuthoredRig::TwistJoint].Written,
		FAuthoredRig::Joints()[1].Written,
		FAuthoredRig::Joints()[2].Written,
		FRL5JointMapping::Rotation | FRL5JointMapping::Scale,
		FRL5JointMapping::Scale,
		TranslationX,
		static_cast<uint16>(FRL5JointMapping::Translation & ~TranslationX),
		0};
	for (const uint16 Written : Masks)
	{
		FComposedJoint Fixture(Written, 0);
		Fixture.SetDelta(QuarterTurnAboutXDelta);
		const float* N = Fixture.Neutral;
		const auto D = [&Fixture](int32 Attribute) { return Fixture.DeltaOf(Attribute); };
		FTransform Expected = Incoming;
		if ((Written & FRL5JointMapping::Translation) != 0)
		{
			FVector Translation = Expected.GetTranslation();
			for (int32 Axis = 0; Axis < 3; ++Axis)
			{
				Translation[Axis] = (Written & (1 << Axis)) != 0 ? N[Axis] + D(Axis) : Translation[Axis];
			}
			Expected.SetTranslation(Translation);
		}
		if ((Written & FRL5JointMapping::Rotation) != 0)
		{
			Expected.SetRotation(FQuat(N[3], N[4], N[5], N[6]) * FQuat(D(3), D(4), D(5), D(6)));
		}
		if ((Written & FRL5JointMapping::Scale) != 0)
		{
			FVector Scale = Expected.GetScale3D();
			for (int32 Axis = 0; Axis < 3; ++Axis)
			{
				const int32 Attribute = FRL5JointMapping::FirstScaleAttribute + Axis;
				Scale[Axis] = (Written & (1 << Attribute)) != 0 ? N[Attribute] + D(Attribute) : Scale[Axis];
			}
			Expected.SetScale3D(Scale);
		}
		FTransform Composed = Incoming;
		FRL5MeshMapping::Compose(Fixture.Joint.Base, Fixture.Joint.Written, Fixture.Neutral, Fixture.Delta, FComposedJoint::LaneStride, Composed);
		TestTrue(FString::Printf(TEXT("mask 0x%03X: the composed transform is the rule's, byte for byte"), static_cast<uint32>(Written)), FMemory::Memcmp(&Composed, &Expected, sizeof(FTransform)) == 0);
	}
	return true;
}

// Compose at every value of the ten bits, a rotation written in part included, which it takes as the whole rotation:
// the incoming transform with the composed register of each component Written names an attribute of is the composed
// transform, byte for byte over the whole transform, so a component with none keeps every byte of the incoming one's,
// its fourth element, which no setter writes, included.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5MeshMappingComposeKeepsTheBytesOfAComponentWithNoAttributeWritten,
	"RigLogic5.RL5.MeshMapping.ComposeKeepsEveryIncomingByteOfAComponentWithNoAttributeWrittenAtEachOfThe1024Masks",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5MeshMappingComposeKeepsTheBytesOfAComponentWithNoAttributeWritten::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	FTransform Incoming = IncomingPose();
	Incoming.SetTranslationRegister(MakeVectorRegisterDouble(7.0, 8.0, 9.0, 11.0));
	Incoming.SetScale3DRegister(MakeVectorRegisterDouble(3.0, 4.0, 5.0, 13.0));
	int32 NumKept = 0;
	for (uint32 Mask = 0; Mask < 1024u; ++Mask)
	{
		const uint16 Written = static_cast<uint16>(Mask);
		FComposedJoint Fixture(Written, 0);
		Fixture.SetDelta(QuarterTurnAboutXDelta);
		FTransform Composed = Incoming;
		FRL5MeshMapping::Compose(Fixture.Joint.Base, Fixture.Joint.Written, Fixture.Neutral, Fixture.Delta, FComposedJoint::LaneStride, Composed);
		FTransform Expected = Incoming;
		if ((Written & FRL5JointMapping::Translation) != 0)
		{
			Expected.SetTranslationRegister(Composed.GetTranslationRegister());
		}
		if ((Written & FRL5JointMapping::Rotation) != 0)
		{
			Expected.SetRotationRegister(Composed.GetRotationRegister());
		}
		if ((Written & FRL5JointMapping::Scale) != 0)
		{
			Expected.SetScale3DRegister(Composed.GetScale3DRegister());
		}
		NumKept += FMemory::Memcmp(&Composed, &Expected, sizeof(FTransform)) == 0 ? 1 : 0;
	}
	TestEqual(TEXT("at every one of the 1024 masks every byte outside the written components is the incoming transform's"), NumKept, 1024);
	return true;
}

// A rig LOD's written joints in the node's order - by mask, one joint a bone - in runs of every attribute, translation and
// rotation, rotation alone (whole, and one quaternion element), translation and rotation with a scale element, rotation
// with a translation element, and scale alone, three joints each, their bones interleaved with a bone no joint writes:
// written run by run they are the per-joint write's transforms, every byte of every bone, and a component with no
// attribute written, and every undriven bone, keeps every incoming byte, its fourth element included.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5MeshMappingThePoseWrittenByRunsIsThePerJointWrite,
	"RigLogic5.RL5.MeshMapping.ThePoseWrittenByRunsOfOneMaskIsThePerJointWriteByteForByteAndKeepsEveryIncomingByteOfWhatNoAttributeDrives",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5MeshMappingThePoseWrittenByRunsIsThePerJointWrite::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	const uint16 Masks[] = {
		FRL5JointMapping::AllAttributes,
		FRL5JointMapping::Translation | FRL5JointMapping::Rotation,
		FRL5JointMapping::Rotation,
		0x008,
		static_cast<uint16>(FRL5JointMapping::Translation | FRL5JointMapping::Rotation | ScaleZ),
		static_cast<uint16>(TranslationX | FRL5JointMapping::Rotation),
		FRL5JointMapping::Scale};
	constexpr int32 NumMasks = UE_ARRAY_COUNT(Masks);
	constexpr int32 JointsAMask = 3;
	constexpr int32 NumJoints = NumMasks * JointsAMask;
	// Joint j on bone 2j + 1: every even bone is undriven.
	constexpr int32 NumBones = 2 * NumJoints + 1;
	const FComposedJoint OneJoint(FRL5JointMapping::AllAttributes, 0);
	TArray<float> Neutral;
	TArray<float> Delta;
	Neutral.SetNumUninitialized(NumJoints * FRL5JointMapping::NumAttributes);
	Delta.SetNumUninitialized(NumJoints * FRL5JointMapping::NumAttributes);
	for (int32 Slot = 0; Slot < Neutral.Num(); ++Slot)
	{
		// Each joint's values its own, so a joint written from another's slots shows.
		const float Joint = static_cast<float>(Slot / FRL5JointMapping::NumAttributes);
		Neutral[Slot] = OneJoint.Neutral[Slot % FRL5JointMapping::NumAttributes] + 0.25f * Joint;
		Delta[Slot] = QuarterTurnAboutXDelta[Slot % FRL5JointMapping::NumAttributes] + 0.03125f * Joint;
	}
	// In bone order the masks cycle; the node's order sorts them by mask, stable.
	TArray<FListedJoint> Joints;
	for (int32 Joint = 0; Joint < NumJoints; ++Joint)
	{
		Joints.Add(FListedJoint{2 * Joint + 1, static_cast<rl5::Slot>(Joint * FRL5JointMapping::NumAttributes), Masks[Joint % NumMasks]});
	}
	Algo::StableSortBy(Joints, [](const FListedJoint& Joint) { return Joint.Attributes; });
	TArray<int32> RunEnds;
	FRL5MeshMapping::CacheRunEnds(MakeConstArrayView(Joints), RunEnds);
	bool bRunsOfOneMask = RunEnds.Num() == NumMasks && RunEnds.Last() == NumJoints;
	for (int32 Run = 0; Run < RunEnds.Num() && bRunsOfOneMask; ++Run)
	{
		bRunsOfOneMask = RunEnds[Run] == (Run + 1) * JointsAMask;
	}
	TestTrue(TEXT("the joints fall into one run a mask, in the node's order"), bRunsOfOneMask);

	TArray<FTransform> Incoming;
	for (int32 Bone = 0; Bone < NumBones; ++Bone)
	{
		FTransform Transform = IncomingPose();
		Transform.SetTranslationRegister(MakeVectorRegisterDouble(7.0 + Bone, 8.0, 9.0, 11.0));
		Transform.SetScale3DRegister(MakeVectorRegisterDouble(3.0, 4.0 + Bone, 5.0, 13.0));
		Incoming.Add(Transform);
	}
	TArray<FTransform> ByRuns = Incoming;
	TArrayView<FTransform> ByRunsPose(ByRuns);
	FRL5MeshMapping::ComposeRuns(MakeConstArrayView(Joints), RunEnds, Neutral.GetData(), Delta.GetData(), 1u, ByRunsPose);
	TArray<FTransform> PerJoint = Incoming;
	for (const FListedJoint& Joint : Joints)
	{
		ComposePerJoint(Joint.Base, Joint.Attributes, Neutral.GetData(), Delta.GetData(), 1u, PerJoint[Joint.Bone]);
	}
	TestTrue(TEXT("written run by run, every byte of every bone is the per-joint write's"), FMemory::Memcmp(ByRuns.GetData(), PerJoint.GetData(), sizeof(FTransform) * NumBones) == 0);

	int32 NumKept = 0;
	for (int32 Bone = 0; Bone < NumBones; Bone += 2)
	{
		NumKept += FMemory::Memcmp(&ByRuns[Bone], &Incoming[Bone], sizeof(FTransform)) == 0 ? 1 : 0;
	}
	for (const FListedJoint& Joint : Joints)
	{
		FTransform Expected = Incoming[Joint.Bone];
		if ((Joint.Attributes & FRL5JointMapping::Translation) != 0)
		{
			Expected.SetTranslationRegister(ByRuns[Joint.Bone].GetTranslationRegister());
		}
		if ((Joint.Attributes & FRL5JointMapping::Rotation) != 0)
		{
			Expected.SetRotationRegister(ByRuns[Joint.Bone].GetRotationRegister());
		}
		if ((Joint.Attributes & FRL5JointMapping::Scale) != 0)
		{
			Expected.SetScale3DRegister(ByRuns[Joint.Bone].GetScale3DRegister());
		}
		NumKept += FMemory::Memcmp(&ByRuns[Joint.Bone], &Expected, sizeof(FTransform)) == 0 ? 1 : 0;
	}
	TestEqual(TEXT("every undriven bone, and every component of a written bone with no attribute written, keeps every incoming byte"), NumKept, NumJoints + NumJoints + 1);
	return true;
}

// A rig LOD's read joints in the node's order - by mask, stable - in runs of every attribute, rotation alone, translation
// and rotation, scale alone and a run of one joint reading a translation and a scale element, their bones interleaved with
// a bone no joint reads, beside a joint of the rig the LOD does not read: read run by run at the node's stride every
// delta is the per-joint read's, byte for byte, and every slot of the joint not read keeps its byte.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5MeshMappingThePoseReadByRunsIsThePerJointRead,
	"RigLogic5.RL5.MeshMapping.ThePoseReadByRunsOfOneMaskIsThePerJointReadByteForByteAndLeavesAJointNotReadAtTheLOD",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5MeshMappingThePoseReadByRunsIsThePerJointRead::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	const uint16 Masks[] = {
		FRL5JointMapping::AllAttributes,
		FRL5JointMapping::Rotation,
		FRL5JointMapping::Translation | FRL5JointMapping::Rotation,
		FRL5JointMapping::Rotation,
		FRL5JointMapping::Scale,
		static_cast<uint16>(TranslationX | ScaleZ),
		FRL5JointMapping::Rotation,
		FRL5JointMapping::Translation | FRL5JointMapping::Rotation,
		FRL5JointMapping::Scale};
	constexpr int32 NumJoints = UE_ARRAY_COUNT(Masks);
	constexpr int32 NumRuns = 5;
	// Joint j on bone 2j + 1: every even bone is read by none. The joint past the listed ones is the rig's, not read.
	constexpr int32 NumBones = 2 * NumJoints + 1;
	constexpr int32 NumSlots = (NumJoints + 1) * FRL5JointMapping::NumAttributes;
	constexpr float Sentinel = -77.0f;
	const FComposedJoint OneJoint(0, FRL5JointMapping::AllAttributes);
	TArray<float> Neutral;
	Neutral.SetNumUninitialized(NumSlots);
	for (int32 Slot = 0; Slot < NumSlots; ++Slot)
	{
		// Each joint's values its own, so a joint read into another's slots shows.
		Neutral[Slot] = OneJoint.Neutral[Slot % FRL5JointMapping::NumAttributes] + 0.25f * static_cast<float>(Slot / FRL5JointMapping::NumAttributes);
	}
	TArray<FListedJoint> Joints;
	for (int32 Joint = 0; Joint < NumJoints; ++Joint)
	{
		Joints.Add(FListedJoint{2 * Joint + 1, static_cast<rl5::Slot>(Joint * FRL5JointMapping::NumAttributes), Masks[Joint]});
	}
	Algo::StableSortBy(Joints, [](const FListedJoint& Joint) { return Joint.Attributes; });
	TArray<int32> RunEnds;
	FRL5MeshMapping::CacheRunEnds(MakeConstArrayView(Joints), RunEnds);
	bool bARunOfOne = false;
	for (int32 Run = 0; Run < RunEnds.Num(); ++Run)
	{
		bARunOfOne = bARunOfOne || RunEnds[Run] - (Run == 0 ? 0 : RunEnds[Run - 1]) == 1;
	}
	if (!TestTrue(TEXT("premise: the joints fall into one run a mask, a run of one among them"), RunEnds.Num() == NumRuns && RunEnds.Last() == NumJoints && bARunOfOne))
	{
		return false;
	}

	TArray<FTransform> Pose;
	for (int32 Bone = 0; Bone < NumBones; ++Bone)
	{
		Pose.Add(FTransform(FQuat(FVector(1.0, 0.5, 0.25).GetSafeNormal(), 0.125 * static_cast<double>(Bone)), FVector(7.0 + Bone, 8.0, 9.0 - Bone), FVector(3.0, 4.0 + Bone, 5.0)));
	}
	TArray<float> ByRuns;
	ByRuns.Init(Sentinel, NumSlots);
	FRL5MeshMapping::DecomposeRuns(MakeConstArrayView(Joints), RunEnds, Pose, Neutral.GetData(), ByRuns.GetData(), 1u);
	TArray<float> PerJoint;
	PerJoint.Init(Sentinel, NumSlots);
	for (const FListedJoint& Joint : Joints)
	{
		DecomposePerJoint(Joint.Base, Joint.Attributes, Pose[Joint.Bone], Neutral.GetData(), PerJoint.GetData(), 1u);
	}
	TestTrue(TEXT("read run by run, every delta is the per-joint read's, byte for byte"), FMemory::Memcmp(ByRuns.GetData(), PerJoint.GetData(), sizeof(float) * NumSlots) == 0);
	int32 NumKept = 0;
	for (int32 Slot = NumJoints * FRL5JointMapping::NumAttributes; Slot < NumSlots; ++Slot)
	{
		NumKept += FMemory::Memcmp(&ByRuns[Slot], &Sentinel, sizeof(float)) == 0 ? 1 : 0;
	}
	TestEqual(TEXT("every slot of the joint the LOD does not read keeps its byte"), NumKept, FRL5JointMapping::NumAttributes);
	return true;
}

struct FTimedFigure
{
	double Min;
	double Median;
};

// Nanoseconds a unit of Loop's work, NumUnits units a loop: the min and median of 201 hot samples, each 16 loops back to
// back, or of 501 cold samples, each one loop behind a walk that pushes the loop's data out of L1 and L2. BeforeSample and
// AfterSample run unclocked around each sample, given its number; Sink takes the walks' sums.
template <typename FLoop, typename FBeforeSample, typename FAfterSample>
static FTimedFigure MeasureNanoseconds(const FLoop& Loop, const FBeforeSample& BeforeSample, const FAfterSample& AfterSample, int32 NumUnits, bool bCold, double& Sink)
{
	// Four times the 1 MiB L2 a core of the AMD Threadripper PRO 7985WX, read one word a 64-byte line; it fits the 32 MiB
	// L3, so a cold loop reads its lines from L3.
	constexpr int32 WalkedBytes = 4 * 1024 * 1024;
	constexpr int32 WordsALine = 64 / static_cast<int32>(sizeof(uint64));
	const int32 NumSamples = bCold ? 501 : 201;
	const int32 NumLoops = bCold ? 1 : 16;
	TArray<uint64> Walked;
	Walked.SetNumZeroed(bCold ? WalkedBytes / static_cast<int32>(sizeof(uint64)) : 0);
	TArray<double> Nanoseconds;
	Nanoseconds.Reserve(NumSamples);
	Loop();
	for (int32 Sample = 0; Sample < NumSamples; ++Sample)
	{
		BeforeSample(Sample);
		uint64 Sum = 0;
		for (int32 Word = 0; Word < Walked.Num(); Word += WordsALine)
		{
			Sum += Walked[Word];
		}
		Sink += static_cast<double>(Sum);
		const uint64 StartCycles = FPlatformTime::Cycles64();
		for (int32 Repeat = 0; Repeat < NumLoops; ++Repeat)
		{
			Loop();
		}
		const double Seconds = FPlatformTime::ToSeconds64(FPlatformTime::Cycles64() - StartCycles);
		AfterSample(Sample);
		Nanoseconds.Add(Seconds * 1.0e9 / static_cast<double>(NumLoops * NumUnits));
	}
	Nanoseconds.Sort();
	return FTimedFigure{Nanoseconds[0], Nanoseconds[Nanoseconds.Num() / 2]};
}

// The node's pose write alone, printed in nanoseconds a joint (lower is better), over the large head's LOD 0 shape: 840
// written joints, one a bone, in a pose of 900 bones, ten Transform slots a joint at one lane, the node's lane count. Four
// loops: the node's (its walk lives inside Evaluate_AnyThread, so the test calls what it calls in its order: ComposeRuns
// over the joints sorted by the node's key and their runs, reading and writing the incoming pose), the same joints
// written per joint, each component decided at each joint, the legacy node's UpdateJoints shape (neutral plus delta
// composed and set through the three setters in the mapping's order, the pose not read), and a plain copy of 840 composed
// transforms, the floor. Each hot and cold. Then, hot alone, variants bracketing the per-joint loop's excess over the legacy shape: the
// incoming pose's read taken out of the per-joint loop and put into the legacy shape, the select taken out, the store
// taken out. Each line names its mix. Time is the node's own record's: Cycles64 and ToSeconds64. Nothing is asserted of a
// time.
static void TimeThePoseWriteAtAMix(FAutomationTestBase& Test, const TCHAR* Mix, int32 NumWholeJoints)
{
	using namespace UE::RL5Module::Tests;

	constexpr int32 NumJoints = 840;
	constexpr int32 NumRigJoints = 870;
	constexpr int32 NumBones = 900;
	constexpr uint32 LaneStride = 1;

	struct FMaskClass
	{
		uint16 Written;
		int32 Count;
	};
	// NumWholeJoints every attribute, the rest translation and rotation: two runs. The mix sets which components are
	// composed, selected or left.
	const FMaskClass MaskClasses[] = {
		{FRL5JointMapping::AllAttributes, NumWholeJoints},
		{FRL5JointMapping::Translation | FRL5JointMapping::Rotation, NumJoints - NumWholeJoints},
		{FRL5JointMapping::Rotation, 0},
		{FRL5JointMapping::Rotation | FRL5JointMapping::Scale, 0},
		{0, 0}};

	const FComposedJoint OneJoint(FRL5JointMapping::AllAttributes, 0);
	TArray<float> Neutral;
	TArray<float> Delta;
	Neutral.SetNumUninitialized(NumRigJoints * FRL5JointMapping::NumAttributes);
	Delta.SetNumUninitialized(NumRigJoints * FRL5JointMapping::NumAttributes);
	for (int32 Slot = 0; Slot < Neutral.Num(); ++Slot)
	{
		Neutral[Slot] = OneJoint.Neutral[Slot % FRL5JointMapping::NumAttributes];
		Delta[Slot] = QuarterTurnAboutXDelta[Slot % FRL5JointMapping::NumAttributes];
	}
	// In the mapping's order, Base ascending; the bones ascend with a gap every fifteenth, a bone the rig does not write.
	// The classes are spread over the joints by a stride coprime to 840.
	TArray<FRL5JointMapping> Mapping;
	Mapping.SetNum(NumJoints);
	for (int32 Joint = 0; Joint < NumJoints; ++Joint)
	{
		Mapping[Joint].Bone = FMeshPoseBoneIndex(Joint + Joint / 14);
		Mapping[Joint].Base = static_cast<rl5::Slot>(Joint * FRL5JointMapping::NumAttributes);
		int32 Place = (Joint * 11) % NumJoints;
		for (const FMaskClass& Class : MaskClasses)
		{
			if (Place >= 0 && Place < Class.Count)
			{
				Mapping[Joint].Written = Class.Written;
			}
			Place -= Class.Count;
		}
	}
	// One joint a bone: the node's key, its pass above its mask, is the mask alone.
	TArray<FRL5JointMapping> Outputs = Mapping;
	Algo::StableSortBy(Outputs, [](const FRL5JointMapping& Joint) { return Joint.Written; });

	TArray<FTransform> Source;
	Source.Init(IncomingPose(), NumBones);
	const float* const N = Neutral.GetData();
	const float* const D = Delta.GetData();
	TArray<FTransform> Reference = Source;
	for (const FRL5JointMapping& Joint : Outputs)
	{
		ComposePerJoint(Joint.Base, Joint.Written, N, D, LaneStride, Reference[Joint.Bone.GetInt()]);
	}
	TArray<FTransform> Cached;
	for (const FRL5JointMapping& Joint : Outputs)
	{
		Cached.Add(Reference[Joint.Bone.GetInt()]);
	}

	TArray<FTransform> NodePose = Source;
	// The node's write: its joint list and runs as CacheBoneIndices makes them, walked as Evaluate_AnyThread walks them.
	TArray<FListedJoint> WrittenJoints;
	for (const FRL5JointMapping& Joint : Outputs)
	{
		WrittenJoints.Add(FListedJoint{Joint.Bone.GetInt(), Joint.Base, Joint.Written});
	}
	TArray<int32> RunEnds;
	FRL5MeshMapping::CacheRunEnds(MakeConstArrayView(WrittenJoints), RunEnds);
	TArrayView<FTransform> NodeView(NodePose);
	const auto NodeWrite = [&WrittenJoints, &RunEnds, &NodeView, N, D]()
	{
		FRL5MeshMapping::ComposeRuns(MakeConstArrayView(WrittenJoints), RunEnds, N, D, 1u, NodeView);
	};
	TArray<FTransform> PerJointPose = Source;
	const auto PerJointWrite = [&Outputs, &PerJointPose, N, D]()
	{
		for (const FRL5JointMapping& Joint : Outputs)
		{
			ComposePerJoint(Joint.Base, Joint.Written, N, D, 1u, PerJointPose[Joint.Bone.GetInt()]);
		}
	};
	// The legacy node's body: all ten attributes through the three setters, the pose not read.
	const auto LegacyJoint = [N, D](const FRL5JointMapping& Joint, FTransform& Pose)
	{
		const float* const JointN = N + Joint.Base;
		const float* const JointD = D + Joint.Base;
		Pose.SetTranslation(FVector(JointN[0] + JointD[0], JointN[1] + JointD[1], JointN[2] + JointD[2]));
		Pose.SetRotation(FQuat(JointN[3], JointN[4], JointN[5], JointN[6]) * FQuat(JointD[3], JointD[4], JointD[5], JointD[6]));
		Pose.SetScale3D(FVector(JointN[7] + JointD[7], JointN[8] + JointD[8], JointN[9] + JointD[9]));
	};
	TArray<FTransform> LegacyPose = Source;
	const auto LegacyShape = [&Mapping, &LegacyPose, &LegacyJoint]()
	{
		for (const FRL5JointMapping& Joint : Mapping)
		{
			LegacyJoint(Joint, LegacyPose[Joint.Bone.GetInt()]);
		}
	};
	TArray<FTransform> CopyPose = Source;
	const auto PlainCopy = [&Outputs, &Cached, &CopyPose]()
	{
		for (int32 Index = 0; Index < Outputs.Num(); ++Index)
		{
			CopyPose[Outputs[Index].Bone.GetInt()] = Cached[Index];
		}
	};

	// A read of each timed loop's output goes into Sink, which the test reads, so no loop is optimised away.
	double Sink = 0.0;
	const auto Measure = [&Outputs, &Sink](const auto& Loop, const TArray<FTransform>& Pose, bool bCold)
	{
		return MeasureNanoseconds(Loop, [](int32) {}, [&Outputs, &Sink, &Pose](int32 Sample) { Sink += Pose[Outputs[Sample % Outputs.Num()].Bone.GetInt()].GetTranslation().X; }, Outputs.Num(), bCold, Sink);
	};
	// The microseconds are the median's, over the 840 joints.
	const auto Print = [&Test, &Outputs, Mix](const TCHAR* Loop, const TCHAR* Cache, const FTimedFigure& Figure)
	{
		Test.AddInfo(FString::Printf(TEXT("RL5 pose write measure: %s %s min %.1f median %.1f ns/joint, x %d = %.2f us, mix %s"), Loop, Cache, Figure.Min, Figure.Median, Outputs.Num(), Figure.Median * Outputs.Num() / 1000.0, Mix));
	};
	Print(TEXT("node"), TEXT("hot"), Measure(NodeWrite, NodePose, false));
	Print(TEXT("node"), TEXT("cold"), Measure(NodeWrite, NodePose, true));
	Print(TEXT("node, per joint"), TEXT("hot"), Measure(PerJointWrite, PerJointPose, false));
	Print(TEXT("node, per joint"), TEXT("cold"), Measure(PerJointWrite, PerJointPose, true));
	Print(TEXT("legacy shape"), TEXT("hot"), Measure(LegacyShape, LegacyPose, false));
	Print(TEXT("legacy shape"), TEXT("cold"), Measure(LegacyShape, LegacyPose, true));
	Print(TEXT("plain copy"), TEXT("hot"), Measure(PlainCopy, CopyPose, false));
	Print(TEXT("plain copy"), TEXT("cold"), Measure(PlainCopy, CopyPose, true));

	// The per-joint loop with each joint's neutral transform, held ahead in the joints' order, standing for the incoming pose:
	// an attribute the rig does not drive takes the neutral, and the pose is written and not read.
	TArray<FTransform> HeldNeutral;
	for (const FRL5JointMapping& Joint : Outputs)
	{
		const float* const JointN = N + Joint.Base;
		HeldNeutral.Add(FTransform(FQuat(JointN[3], JointN[4], JointN[5], JointN[6]), FVector(JointN[0], JointN[1], JointN[2]), FVector(JointN[7], JointN[8], JointN[9])));
	}
	TArray<FTransform> FromNeutralPose = Source;
	const auto FromNeutral = [&Outputs, &HeldNeutral, &FromNeutralPose, N, D, Stride = LaneStride]()
	{
		for (int32 Index = 0; Index < Outputs.Num(); ++Index)
		{
			const FRL5JointMapping& Joint = Outputs[Index];
			FTransform Composed = HeldNeutral[Index];
			ComposePerJoint(Joint.Base, Joint.Written, N, D, Stride, Composed);
			FromNeutralPose[Joint.Bone.GetInt()] = Composed;
		}
	};
	// Every joint as if fully driven: the whole composition stored by the constructor, with no read and no select.
	TArray<FTransform> NoSelectPose = Source;
	const auto NoSelect = [&Outputs, &NoSelectPose, N, D]()
	{
		for (const FRL5JointMapping& Joint : Outputs)
		{
			const float* const JointN = N + Joint.Base;
			const float* const JointD = D + Joint.Base;
			NoSelectPose[Joint.Bone.GetInt()] = FTransform(FQuat(JointN[3], JointN[4], JointN[5], JointN[6]) * FQuat(JointD[3], JointD[4], JointD[5], JointD[6]),
				FVector(JointN[0] + JointD[0], JointN[1] + JointD[1], JointN[2] + JointD[2]), FVector(JointN[7] + JointD[7], JointN[8] + JointD[8], JointN[9] + JointD[9]));
		}
	};
	// The same composition with nothing stored: its ten elements are added into CompositionSum, ten adds a joint more.
	double CompositionSum = 0.0;
	int32 NumSummed = 0;
	const auto CompositionOnly = [&Outputs, &CompositionSum, &NumSummed, N, D]()
	{
		NumSummed = 0;
		for (const FRL5JointMapping& Joint : Outputs)
		{
			const float* const JointN = N + Joint.Base;
			const float* const JointD = D + Joint.Base;
			const FQuat Rotation = FQuat(JointN[3], JointN[4], JointN[5], JointN[6]) * FQuat(JointD[3], JointD[4], JointD[5], JointD[6]);
			const FVector Translation(JointN[0] + JointD[0], JointN[1] + JointD[1], JointN[2] + JointD[2]);
			const FVector Scale(JointN[7] + JointD[7], JointN[8] + JointD[8], JointN[9] + JointD[9]);
			CompositionSum += ((Rotation.X + Rotation.Y) + (Rotation.Z + Rotation.W)) + ((Translation.X + Translation.Y) + (Translation.Z + Scale.X)) + (Scale.Y + Scale.Z);
			++NumSummed;
		}
	};
	// The legacy shape behind a read of the incoming transform: a word of each of its three components, folded into
	// IncomingBits, so every cache line of the transform is loaded ahead of its write.
	uint64 IncomingBits = 0;
	TArray<FTransform> ReadingLegacyPose = Source;
	const auto ReadingLegacyShape = [&Mapping, &ReadingLegacyPose, &IncomingBits, &LegacyJoint]()
	{
		for (const FRL5JointMapping& Joint : Mapping)
		{
			FTransform& Pose = ReadingLegacyPose[Joint.Bone.GetInt()];
			for (int32 Component = 0; Component < 3; ++Component)
			{
				uint64 Word = 0;
				FMemory::Memcpy(&Word, reinterpret_cast<const uint8*>(&Pose) + Component * (sizeof(FTransform) / 3), sizeof(Word));
				IncomingBits ^= Word;
			}
			LegacyJoint(Joint, Pose);
		}
	};
	Print(TEXT("node, per joint, undriven from the neutral"), TEXT("hot"), Measure(FromNeutral, FromNeutralPose, false));
	Print(TEXT("node, no select"), TEXT("hot"), Measure(NoSelect, NoSelectPose, false));
	Print(TEXT("node, composition only"), TEXT("hot"), Measure(CompositionOnly, Source, false));
	Print(TEXT("legacy shape, reading the incoming pose"), TEXT("hot"), Measure(ReadingLegacyShape, ReadingLegacyPose, false));
	Sink += CompositionSum + static_cast<double>(IncomingBits & 1u);

	const auto NumWritten = [&Source](const TArray<FTransform>& Pose)
	{
		int32 Num = 0;
		for (int32 Bone = 0; Bone < Pose.Num(); ++Bone)
		{
			Num += FMemory::Memcmp(&Pose[Bone], &Source[Bone], sizeof(FTransform)) != 0 ? 1 : 0;
		}
		return Num;
	};
	Test.TestTrue(TEXT("the timed node walk over two runs writes the per-joint write's pose on the same input, byte for byte"), RunEnds.Num() == 2 && FMemory::Memcmp(NodePose.GetData(), Reference.GetData(), sizeof(FTransform) * NumBones) == 0);
	Test.TestTrue(TEXT("the timed per-joint loop's pose is the per-joint write's, byte for byte"), FMemory::Memcmp(PerJointPose.GetData(), Reference.GetData(), sizeof(FTransform) * NumBones) == 0);
	Test.TestEqual(TEXT("the legacy shape wrote 840 transforms"), NumWritten(LegacyPose), NumJoints);
	Test.TestEqual(TEXT("the plain copy wrote 840 transforms"), NumWritten(CopyPose), NumJoints);
	Test.TestEqual(TEXT("the per-joint loop undriven from the neutral wrote 840 transforms"), NumWritten(FromNeutralPose), NumJoints);
	Test.TestEqual(TEXT("the node loop with no select wrote 840 transforms"), NumWritten(NoSelectPose), NumJoints);
	Test.TestEqual(TEXT("the composition alone summed 840 joints"), NumSummed, NumJoints);
	Test.TestEqual(TEXT("the legacy shape reading the incoming pose wrote 840 transforms"), NumWritten(ReadingLegacyPose), NumJoints);
	Test.TestFalse(TEXT("the sink is a number"), FMath::IsNaN(Sink));
}

// The second mix is the written-joint mix of the colleague's heads: 8 of 85 written joints at every attribute, 79 of 840.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5MeshMappingThePoseWriteIsTimed,
	"RigLogic5.RL5.MeshMapping.ThePoseWriteOf840JointsIsTimedHotAndColdAgainstTheLegacyShapeAndAPlainCopy",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5MeshMappingThePoseWriteIsTimed::RunTest(const FString& Parameters)
{
	TimeThePoseWriteAtAMix(*this, TEXT("half every attribute"), 420);
	TimeThePoseWriteAtAMix(*this, TEXT("8 in 85 every attribute"), 79);
	return true;
}

// The curve write as two unions at one lane, the morph targets' and then the animated maps', each over a list of one
// kind: the oracle FRL5MeshMapping::WriteCurves' one merge is held to, curve for curve.
static void WriteCurvesByTwoUnions(const FRL5MeshMapping::FIndexedCurve& MorphTargets, const FRL5MeshMapping::FIndexedCurve& AnimatedMaps, TConstArrayView<float> BlendShapeWeights, TConstArrayView<float> AnimatedMapValues, FBlendedCurve& Curve)
{
	const auto Union = [&Curve](const FRL5MeshMapping::FIndexedCurve& Mapped, TConstArrayView<float> Values, UE::Anim::ECurveElementFlags Flags)
	{
		if (Mapped.Num() == 0)
		{
			return;
		}
		UE::Anim::FNamedValueArrayUtils::Union(Curve, Mapped, [Values, Flags](UE::Anim::FCurveElement& Result, const UE::Anim::FCurveElementIndexed& Source, UE::Anim::ENamedValueUnionFlags)
		{
			if (Source.Index != INDEX_NONE)
			{
				Result.Value = Values[Source.Index];
				Result.Flags |= Flags;
			}
		});
	};
	Union(MorphTargets, BlendShapeWeights, UE::Anim::ECurveElementFlags::MorphTarget);
	Union(AnimatedMaps, AnimatedMapValues, UE::Anim::ECurveElementFlags::Material);
}

// A curve's elements, name, value and flags, in the container's order.
static TArray<UE::Anim::FCurveElement> ElementsOfCurve(const FBlendedCurve& Curve)
{
	TArray<UE::Anim::FCurveElement> Elements;
	Curve.ForEachElement([&Elements](const UE::Anim::FCurveElement& Element) { Elements.Add(Element); });
	return Elements;
}

// Whether two curves' elements are the same names, value bits and flags, in the same order.
static bool SameCurveBytes(const TArray<UE::Anim::FCurveElement>& A, const TArray<UE::Anim::FCurveElement>& B)
{
	if (A.Num() != B.Num())
	{
		return false;
	}
	for (int32 Index = 0; Index < A.Num(); ++Index)
	{
		if (A[Index].Name != B[Index].Name || FMemory::Memcmp(&A[Index].Value, &B[Index].Value, sizeof(float)) != 0 || A[Index].Flags != B[Index].Flags)
		{
			return false;
		}
	}
	return true;
}

// The node's curve write alone, printed in nanoseconds a written curve (lower is better), at one lane, over an incoming
// curve of the clip's 167 raw control curves, none of the written curves among them and every written name made after
// theirs (FastLess orders names by when they were made): the write appends every written curve behind them. Each loop
// copies the incoming curve, sorted as the node's control read leaves it, into a fresh curve on the anim stack and
// writes into it. Rows: the node's (FRL5MeshMapping::WriteCurves, one union over one list of both kinds, as
// Evaluate_AnyThread calls it, less its two views' calls); "node, two unions" (WriteCurvesByTwoUnions over a list of
// each kind); the legacy node's UpdateBlendShapeCurves and UpdateAnimMapCurves as written (the same two unions over
// cached lists, its IsValidIndex predicate over contiguous outputs); the incoming curve's copy alone, the floor every
// row stands on. Each hot and cold, every value rewritten ahead of each sample (fast input) or every value constant.
// Nothing is asserted of a time.
static void TimeTheCurveWriteAtACount(FAutomationTestBase& Test, const TCHAR* Head, int32 NumMorphTargets, int32 NumAnimatedMaps)
{
	constexpr int32 NumIncoming = 167;
	const int32 NumWritten = NumMorphTargets + NumAnimatedMaps;

	const FString Prefix = FString::Printf(TEXT("RL5CurveWriteTiming_%d_%d_"), NumMorphTargets, NumAnimatedMaps);
	FBlendedHeapCurve Incoming;
	for (int32 Index = 0; Index < NumIncoming; ++Index)
	{
		Incoming.Add(FName(*FString::Printf(TEXT("%sctrl_%d"), *Prefix, Index)), 0.25f + 0.5f * static_cast<float>(Index) / static_cast<float>(NumIncoming));
	}
	FRL5MeshMapping::FIndexedCurve MorphTargets;
	FRL5MeshMapping::FIndexedCurve AnimatedMaps;
	FRL5LODMapping::FWrittenCurves Written;
	for (int32 Slot = 0; Slot < NumMorphTargets; ++Slot)
	{
		const FName Name(*FString::Printf(TEXT("%shead_lod0_mesh__bs_%d"), *Prefix, Slot));
		MorphTargets.Add(Name, Slot);
		Written.Add(Name, Slot, UE::Anim::ECurveElementFlags::MorphTarget);
	}
	for (int32 Slot = 0; Slot < NumAnimatedMaps; ++Slot)
	{
		const FName Name(*FString::Printf(TEXT("%shead_wm_%d"), *Prefix, Slot));
		AnimatedMaps.Add(Name, Slot);
		Written.Add(Name, Slot, UE::Anim::ECurveElementFlags::Material);
	}
	// A const union sorts both sides and adds nothing, as the node's ReadControls leaves the incoming curve and a bind
	// leaves its lists.
	const FBlendedHeapCurve& ReadIncoming = Incoming;
	const auto Sort = [&ReadIncoming](const auto& Mapped)
	{
		UE::Anim::FNamedValueArrayUtils::Union(ReadIncoming, Mapped, [](const UE::Anim::FCurveElement&, const auto&, UE::Anim::ENamedValueUnionFlags) {});
	};
	Sort(MorphTargets);
	Sort(AnimatedMaps);
	Sort(Written);

	TArray<float> MorphValues;
	TArray<float> MapValues;
	MorphValues.SetNumZeroed(NumMorphTargets);
	MapValues.SetNumZeroed(NumAnimatedMaps);
	const auto Change = [&MorphValues, &MapValues](int32 Sample)
	{
		for (int32 Slot = 0; Slot < MorphValues.Num(); ++Slot)
		{
			MorphValues[Slot] = static_cast<float>((Sample * 7 + Slot * 13) % 101) / 100.0f;
		}
		for (int32 Slot = 0; Slot < MapValues.Num(); ++Slot)
		{
			MapValues[Slot] = static_cast<float>((Sample * 5 + Slot * 3) % 101) / 100.0f;
		}
	};
	Change(0);

	const auto NodeWrite = [&Written, &MorphValues, &MapValues](FBlendedCurve& Curve)
	{
		FRL5MeshMapping::WriteCurves(Written, MorphValues, MapValues, 1u, Curve);
	};
	const auto TwoUnions = [&MorphTargets, &AnimatedMaps, &MorphValues, &MapValues](FBlendedCurve& Curve)
	{
		WriteCurvesByTwoUnions(MorphTargets, AnimatedMaps, MorphValues, MapValues, Curve);
	};
	const auto LegacyShape = [&MorphTargets, &AnimatedMaps, &MorphValues, &MapValues](FBlendedCurve& Curve)
	{
		const TArrayView<const float> BlendShapeValues = MorphValues;
		UE::Anim::FNamedValueArrayUtils::Union(Curve, MorphTargets, [&BlendShapeValues](UE::Anim::FCurveElement& InOutResult, const UE::Anim::FCurveElementIndexed& InSource, UE::Anim::ENamedValueUnionFlags)
		{
			if (BlendShapeValues.IsValidIndex(InSource.Index))
			{
				InOutResult.Value = BlendShapeValues[InSource.Index];
				InOutResult.Flags |= UE::Anim::ECurveElementFlags::MorphTarget;
			}
		});
		const TArrayView<const float> AnimMapOutputs = MapValues;
		UE::Anim::FNamedValueArrayUtils::Union(Curve, AnimatedMaps, [&AnimMapOutputs](UE::Anim::FCurveElement& InOutResult, const UE::Anim::FCurveElementIndexed& InSource, UE::Anim::ENamedValueUnionFlags)
		{
			if (AnimMapOutputs.IsValidIndex(InSource.Index))
			{
				InOutResult.Value = AnimMapOutputs[InSource.Index];
				InOutResult.Flags |= UE::Anim::ECurveElementFlags::Material;
			}
		});
	};
	const auto CopyOnly = [](FBlendedCurve&)
	{
	};

	// A read of each written curve's size goes into Sink, which the test reads, so no loop is optimised away.
	double Sink = 0.0;
	const auto Measure = [&Incoming, &Sink, &Change, NumWritten](const auto& Write, bool bCold, bool bChanging)
	{
		const auto Loop = [&Incoming, &Write, &Sink]()
		{
			FMemMark Mark(FMemStack::Get());
			FBlendedCurve Curve;
			Curve.CopyFrom(Incoming);
			Write(Curve);
			Sink += static_cast<double>(Curve.Num());
		};
		const auto BeforeSample = [&Change, bChanging](int32 Sample)
		{
			if (bChanging)
			{
				Change(Sample + 1);
			}
		};
		return MeasureNanoseconds(Loop, BeforeSample, [](int32) {}, NumWritten, bCold, Sink);
	};
	// The microseconds are the median's, over the written curves.
	const auto Print = [&Test, Head, NumWritten](const TCHAR* Row, const TCHAR* Cache, const TCHAR* Values, const FTimedFigure& Figure)
	{
		Test.AddInfo(FString::Printf(TEXT("RL5 curve write measure: %s %s, values %s, min %.2f median %.2f ns/curve, x %d = %.3f us, head %s"), Row, Cache, Values, Figure.Min, Figure.Median, NumWritten, Figure.Median * NumWritten / 1000.0, Head));
	};
	for (const bool bChanging : {true, false})
	{
		const TCHAR* const Values = bChanging ? TEXT("changing") : TEXT("constant");
		for (const bool bCold : {false, true})
		{
			const TCHAR* const Cache = bCold ? TEXT("cold") : TEXT("hot");
			Print(TEXT("node"), Cache, Values, Measure(NodeWrite, bCold, bChanging));
			Print(TEXT("node, two unions"), Cache, Values, Measure(TwoUnions, bCold, bChanging));
			Print(TEXT("legacy shape"), Cache, Values, Measure(LegacyShape, bCold, bChanging));
			Print(TEXT("incoming copy"), Cache, Values, Measure(CopyOnly, bCold, bChanging));
		}
	}

	// Each form's curve, element by element in the container's order, at the last values.
	const auto ElementsWritten = [&Incoming](const auto& Write)
	{
		FMemMark Mark(FMemStack::Get());
		FBlendedCurve Curve;
		Curve.CopyFrom(Incoming);
		Write(Curve);
		return ElementsOfCurve(Curve);
	};
	const TArray<UE::Anim::FCurveElement> ByNode = ElementsWritten(NodeWrite);
	// Past the last incoming curve, which alone carries no flag.
	int32 IncomingEnd = 0;
	for (int32 Index = 0; Index < ByNode.Num(); ++Index)
	{
		IncomingEnd = ByNode[Index].Flags == UE::Anim::ECurveElementFlags::None ? Index + 1 : IncomingEnd;
	}
	Test.AddInfo(FString::Printf(TEXT("RL5 curve write measure: %d incoming curves, %d written curves ahead of the last incoming one, head %s"), NumIncoming, IncomingEnd - NumIncoming, Head));
	Test.TestEqual(TEXT("the node's write holds every incoming and every written curve"), ByNode.Num(), NumIncoming + NumWritten);
	Test.TestTrue(TEXT("the two unions' curve is the node's, name, value and flags, in the container's order"), SameCurveBytes(ElementsWritten(TwoUnions), ByNode));
	Test.TestTrue(TEXT("the legacy shape's curve is the node's, name, value and flags, in the container's order"), SameCurveBytes(ElementsWritten(LegacyShape), ByNode));
	Test.TestFalse(TEXT("the sink is a number"), FMath::IsNaN(Sink));
}

// The two heads' counts: the large head's 858 morph targets (mesh and channel pairs) and 82 animated maps at LOD 0, a
// small head's 130 and 14.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5MeshMappingTheCurveWriteIsTimed,
	"RigLogic5.RL5.MeshMapping.TheCurveWriteIsTimedHotAndColdAtChangingAndConstantValuesAgainstTheLegacyShape",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5MeshMappingTheCurveWriteIsTimed::RunTest(const FString& Parameters)
{
	TimeTheCurveWriteAtACount(*this, TEXT("small"), 130, 14);
	TimeTheCurveWriteAtACount(*this, TEXT("large"), 858, 82);
	return true;
}

// The node's one merge writes, at every LOD of the authored rig and at two sets of values, the curve the two unions write
// over the list's morph targets and its animated maps, byte for byte, over an incoming curve holding one written name.
// The animated map renamed to a morph target's curve is one curve: the map's slot, both kinds' flags, each
// kind's count holding it; written, it is the two unions' curve, the map's union running second over the morph targets'.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5MeshMappingTheCurveWriteIsOneMergeOfOneList,
	"RigLogic5.RL5.MeshMapping.TheCurveWriteIsOneMergeOfOneListByteForByteTheTwoUnionsAndANameOfBothKindsIsOneCurve",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5MeshMappingTheCurveWriteIsOneMergeOfOneList::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	FAnimNodeFixture Fixture;
	FAuthoredRig Authored = AuthorRig(*this, 2u);
	if (!Fixture.BuildMesh(*this, false) || !Authored.Image.IsValid())
	{
		return false;
	}
	const TSharedPtr<FRL5RigLogic> Rig = ValueOrNull(FRL5RigLogic::Create(Authored.Image->TryLock(), FRL5Configuration()));
	if (!TestTrue(TEXT("the authored rig compiles with its two LODs"), Rig.IsValid() && Rig->GetLibraryRig().lods().length() == 2u))
	{
		return false;
	}
	const TSharedRef<const FRL5MeshCapture> Capture = FRL5MeshCapture::Read(*Fixture.Mesh);
	const FRL5MeshNames Names = FRL5MeshNames::Resolve(FRL5RigNames::Read(Authored.Image->TryLock(), 2u, n2io::PersistentId()), *Capture);
	const TSharedRef<const FRL5MeshMapping> Mapping = FRL5MeshMapping::Create(*Rig, *Rig->GetLibraryRig().plan(), Names, *Capture, FRL5RigLOD());
	if (!TestTrue(TEXT("one animated map and the morph targets are named"), Names.AnimatedMaps.Num() == 1 && Mapping->GetNumLODs() == 2u))
	{
		return false;
	}

	// A list with no name of both kinds, its two kinds apart by flag, and its slots' values: the per-LOD compare holds the
	// merge to the two unions; what the bind lists is the mapping tests' and the renamed map's below.
	struct FByKind
	{
		FRL5MeshMapping::FIndexedCurve MorphTargets;
		FRL5MeshMapping::FIndexedCurve AnimatedMaps;
		TArray<float> BlendShapeWeights;
		TArray<float> AnimatedMapValues;
	};
	const auto Apart = [](const FRL5LODMapping::FWrittenCurves& Curves, int32 Seed)
	{
		FByKind Result;
		Curves.ForEachElement([&Result](const FRL5WrittenCurve& Curve)
		{
			const bool bMap = EnumHasAnyFlags(Curve.Flags, UE::Anim::ECurveElementFlags::Material);
			(bMap ? Result.AnimatedMaps : Result.MorphTargets).Add(Curve.Name, Curve.Slot);
			TArray<float>& Values = bMap ? Result.AnimatedMapValues : Result.BlendShapeWeights;
			Values.SetNumZeroed(FMath::Max(Values.Num(), Curve.Slot + 1));
		});
		for (int32 Slot = 0; Slot < Result.BlendShapeWeights.Num(); ++Slot)
		{
			Result.BlendShapeWeights[Slot] = 0.125f + 0.01f * static_cast<float>((Seed * 7 + Slot * 13) % 61);
		}
		for (int32 Slot = 0; Slot < Result.AnimatedMapValues.Num(); ++Slot)
		{
			Result.AnimatedMapValues[Slot] = 0.5f + 0.01f * static_cast<float>((Seed * 5 + Slot * 3) % 41);
		}
		return Result;
	};
	// The incoming curve holds a control's curve and the first morph target's, each at a value no slot holds, the morph
	// target's with the Material flag its kind does not set: a write adds its flags to those it finds.
	FBlendedHeapCurve Incoming;
	Incoming.Add(FAuthoredRig::ControlCurves()[0], 0.0625f);
	Incoming.Add(FAuthoredRig::MorphTargetCurves()[0], 0.03125f, UE::Anim::ECurveElementFlags::Material);
	const auto Written = [&Incoming](const auto& Write)
	{
		FMemMark Mark(FMemStack::Get());
		FBlendedCurve Curve;
		Curve.CopyFrom(Incoming);
		Write(Curve);
		return ElementsOfCurve(Curve);
	};

	for (uint32 LOD = 0; LOD < Mapping->GetNumLODs(); ++LOD)
	{
		const FRL5LODMapping::FWrittenCurves& Curves = Mapping->GetLOD(FRL5RigLOD{LOD}).Curves;
		for (const int32 Seed : {1, 2})
		{
			const FByKind Kinds = Apart(Curves, Seed);
			const TArray<UE::Anim::FCurveElement> ByOneMerge = Written([&Curves, &Kinds](FBlendedCurve& Curve) { FRL5MeshMapping::WriteCurves(Curves, Kinds.BlendShapeWeights, Kinds.AnimatedMapValues, 1u, Curve); });
			const TArray<UE::Anim::FCurveElement> ByTwoUnions = Written([&Kinds](FBlendedCurve& Curve) { WriteCurvesByTwoUnions(Kinds.MorphTargets, Kinds.AnimatedMaps, Kinds.BlendShapeWeights, Kinds.AnimatedMapValues, Curve); });
			TestTrue(*FString::Printf(TEXT("LOD %u, values %d: the one merge's curve is the two unions', name, value bits and flags, in the container's order"), LOD, Seed), SameCurveBytes(ByOneMerge, ByTwoUnions));
		}
	}
	const FByKind Each = Apart(Mapping->GetLOD(FRL5RigLOD()).Curves, 3);
	if (!TestTrue(TEXT("LOD 0 writes the morph targets and the animated map"), Each.MorphTargets.Num() == FAuthoredRig::NumControls && Each.AnimatedMaps.Num() == 1))
	{
		return false;
	}

	const FName Shared = FAuthoredRig::MorphTargetCurves()[0];
	FRL5MeshNames Renamed = Names;
	Renamed.AnimatedMaps[0].Curve = Shared;
	const TSharedRef<const FRL5MeshMapping> OfRenamed = FRL5MeshMapping::Create(*Rig, *Rig->GetLibraryRig().plan(), Renamed, *Capture, FRL5RigLOD());
	const FRL5LODMapping& First = OfRenamed->GetLOD(FRL5RigLOD());
	int32 MapSlot = INDEX_NONE;
	int32 MorphSlot = INDEX_NONE;
	Each.AnimatedMaps.ForEachElement([&MapSlot](const UE::Anim::FCurveElementIndexed& Element) { MapSlot = Element.Index; });
	Each.MorphTargets.ForEachElement([&MorphSlot, Shared](const UE::Anim::FCurveElementIndexed& Element) { MorphSlot = Element.Name == Shared ? Element.Index : MorphSlot; });
	TArray<FRL5WrittenCurve> OfShared;
	First.Curves.ForEachElement([&OfShared, Shared](const FRL5WrittenCurve& Curve)
	{
		if (Curve.Name == Shared)
		{
			OfShared.Add(Curve);
		}
	});
	TestTrue(TEXT("a name of both kinds: one curve less, each kind's count holding it"), First.Curves.Num() == FAuthoredRig::NumControls && First.NumMorphTargetCurves == FAuthoredRig::NumControls && First.NumAnimatedMapCurves == 1);
	if (!TestTrue(TEXT("a name of both kinds: one curve, the animated map's slot, both flags"), OfShared.Num() == 1 && MapSlot != INDEX_NONE && MorphSlot != INDEX_NONE
		&& OfShared[0].Slot == MapSlot && OfShared[0].Flags == (UE::Anim::ECurveElementFlags::MorphTarget | UE::Anim::ECurveElementFlags::Material)))
	{
		return false;
	}
	// The two unions over the lists of each kind with the map's curve renamed: the morph target's union writes the
	// curve, the map's then writes it again.
	FRL5MeshMapping::FIndexedCurve RenamedMap;
	RenamedMap.Add(Shared, MapSlot);
	const TArray<UE::Anim::FCurveElement> ByOneMerge = Written([&First, &Each](FBlendedCurve& Curve) { FRL5MeshMapping::WriteCurves(First.Curves, Each.BlendShapeWeights, Each.AnimatedMapValues, 1u, Curve); });
	const TArray<UE::Anim::FCurveElement> ByTwoUnions = Written([&Each, &RenamedMap](FBlendedCurve& Curve) { WriteCurvesByTwoUnions(Each.MorphTargets, RenamedMap, Each.BlendShapeWeights, Each.AnimatedMapValues, Curve); });
	TestTrue(TEXT("a name of both kinds: the one merge's curve is the two unions', name, value bits and flags, in the container's order"), SameCurveBytes(ByOneMerge, ByTwoUnions));
	const UE::Anim::FCurveElement* const OfName = ByOneMerge.FindByPredicate([Shared](const UE::Anim::FCurveElement& Element) { return Element.Name == Shared; });
	if (TestNotNull(TEXT("a name of both kinds: written"), OfName))
	{
		TestTrue(TEXT("a name of both kinds: the map's value, both flags"), FMemory::Memcmp(&OfName->Value, &Each.AnimatedMapValues[MapSlot], sizeof(float)) == 0
			&& OfName->Flags == (UE::Anim::ECurveElementFlags::MorphTarget | UE::Anim::ECurveElementFlags::Material));
	}
	return true;
}

// The names' read asks a name column once a (fragment, unit) whose table defines an object, not once an object, and
// forms a name for each joint, animated map, raw control, mesh region and pair alone: a mesh's and a channel's own
// names are read into their pairs' morph targets. The rig at two LODs at chunk 1, which states both, with a second joint
// at chunk 0, which states LOD 0, where the root is active: joints at chunks 0 and 1, the mesh, the channels, the
// animated map and the raw controls at chunk 1, no mesh region. A second read adds to the record.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5MeshMappingTheNamesReadAsksAColumnOnceATable,
	"RigLogic5.RL5.MeshMapping.TheNamesReadAsksANameColumnOnceATableAndFormsANameAJointMapControlRegionAndPair",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5MeshMappingTheNamesReadAsksAColumnOnceATable::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	FAuthoredRig Authored;
	auto Fragment = AuthorRigFragment(Authored, 1u, 0u, 2u, 1u, TEXT(""));
	AuthorJointUnderTheRoot(*Fragment, Authored, 0u, TEXT("fine_joint"));
	Authored.Image = ToImage(*this, std::move(Fragment));
	if (!Authored.Image.IsValid())
	{
		return false;
	}
	FRL5RigNames::FReadCounts Counts;
	const FRL5RigNames Names = FRL5RigNames::Read(Authored.Image->TryLock(), 2u, n2io::PersistentId(), &Counts);
	if (!TestTrue(TEXT("every joint, animated map, raw control and pair is read"), Names.Joints.Ids.Num() == FAuthoredRig::NumJoints + 1 && Names.AnimatedMaps.Ids.Num() == 1
		&& Names.RawControls.Ids.Num() == FAuthoredRig::NumControls && Names.MeshRegions.Ids.IsEmpty() && Names.MeshChannels.Num() == FAuthoredRig::NumControls))
	{
		return false;
	}
	const uint32 NumTables = 6u;
	const uint32 NumNames = static_cast<uint32>(FAuthoredRig::NumJoints + 1 + 1 + FAuthoredRig::NumControls + FAuthoredRig::NumControls);
	TestEqual(TEXT("one name column a table holding an object: two of the joints, one each of the meshes, the channels, the animated maps and the raw controls"), Counts.NumNameColumns, NumTables);
	TestEqual(TEXT("one name formed a joint, animated map, raw control and pair"), Counts.NumNamesFormed, NumNames);
	const FRL5RigNames Again = FRL5RigNames::Read(Authored.Image->TryLock(), 2u, n2io::PersistentId(), &Counts);
	TestTrue(TEXT("a second read adds as many, its names the first's"), Counts.NumNameColumns == 2u * NumTables && Counts.NumNamesFormed == 2u * NumNames
		&& Again.Joints.Names == Names.Joints.Names && Again.RawControls.Names == Names.RawControls.Names && Again.MeshChannels.Num() == Names.MeshChannels.Num());
	return true;
}

// A mapping binds each object it addresses once, however many pairs name a channel, and walks each LOD's plan once:
// the authored rig's names with every pair named three times bind what the names bind and map what they map, and a
// joint with no bone is not bound.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5MeshMappingEachObjectIsBoundOnceAndEachLODsPlanIsWalkedOnce,
	"RigLogic5.RL5.MeshMapping.EachObjectIsBoundOnceAndEachLODsPlanIsWalkedOnce",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5MeshMappingEachObjectIsBoundOnceAndEachLODsPlanIsWalkedOnce::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	FAnimNodeFixture Fixture;
	FAuthoredRig Authored = AuthorRig(*this, 2u);
	if (!Fixture.BuildMesh(*this, false) || !Authored.Image.IsValid())
	{
		return false;
	}
	const TSharedPtr<FRL5RigLogic> Rig = ValueOrNull(FRL5RigLogic::Create(Authored.Image->TryLock(), FRL5Configuration()));
	if (!TestTrue(TEXT("the authored rig compiles with its two LODs"), Rig.IsValid() && Rig->GetLibraryRig().lods().length() == 2u))
	{
		return false;
	}
	const FRL5RigNames Names = FRL5RigNames::Read(Authored.Image->TryLock(), 2u, n2io::PersistentId());
	const TSharedRef<const FRL5MeshCapture> Capture = FRL5MeshCapture::Read(*Fixture.Mesh);
	// The objects the authored rig's names address: every joint on a bone, two channels, one animated map, two raw
	// controls, no mesh region.
	const int32 NumObjects = FAuthoredRig::NumJoints + 2 + 1 + FAuthoredRig::NumControls;

	FRL5MeshMapping::FCreateCounts Counts;
	const TSharedRef<const FRL5MeshMapping> Mapping = FRL5MeshMapping::Create(*Rig, *Rig->GetLibraryRig().plan(), FRL5MeshNames::Resolve(Names, *Capture), *Capture, FRL5RigLOD(), &Counts);
	TestEqual(TEXT("one bind an object"), static_cast<int32>(Counts.NumBinds), NumObjects);
	TestEqual(TEXT("one plan walk a LOD"), static_cast<int32>(Counts.NumPlanWalks), 2);

	FRL5RigNames Repeated = Names;
	for (int32 Repeat = 0; Repeat < 2; ++Repeat)
	{
		Repeated.MeshChannels.Append(Names.MeshChannels);
	}
	FRL5MeshMapping::FCreateCounts OfRepeated;
	const TSharedRef<const FRL5MeshMapping> RepeatedMapping = FRL5MeshMapping::Create(*Rig, *Rig->GetLibraryRig().plan(), FRL5MeshNames::Resolve(Repeated, *Capture), *Capture, FRL5RigLOD(), &OfRepeated);
	TestEqual(TEXT("each pair named three times: each channel is bound once still"), static_cast<int32>(OfRepeated.NumBinds), NumObjects);
	TestEqual(TEXT("each pair named three times: one plan walk a LOD"), static_cast<int32>(OfRepeated.NumPlanWalks), 2);
	// The repeat triples the pairs read, which SameTables compares: the written curves and the morph targets' mapped number are compared.
	TestTrue(TEXT("each pair named three times: each LOD's written curves and the number of morph targets mapped are the names' own"),
		SameCurves(Mapping->GetLOD(FRL5RigLOD()).Curves, RepeatedMapping->GetLOD(FRL5RigLOD()).Curves)
		&& SameCurves(Mapping->GetLOD(FRL5RigLOD{1u}).Curves, RepeatedMapping->GetLOD(FRL5RigLOD{1u}).Curves)
		&& FRL5SharedRigsTestSeam::GetSummary(*Mapping).MappedMorphTargets == FRL5SharedRigsTestSeam::GetSummary(*RepeatedMapping).MappedMorphTargets);
	TestEqual(TEXT("each pair named three times: every pair is counted, the first of a curve mapped"), FRL5SharedRigsTestSeam::GetSummary(*RepeatedMapping).MorphTargets, 3 * FAuthoredRig::NumControls);

	// From the second LOD: the first is walked still, for the slots a step of any LOD writes. A record adds to itself.
	FRL5MeshMapping::FCreateCounts FromTheSecond = Counts;
	FRL5MeshMapping::Create(*Rig, *Rig->GetLibraryRig().plan(), FRL5MeshNames::Resolve(Names, *Capture), *Capture, FRL5RigLOD{1u}, &FromTheSecond);
	TestEqual(TEXT("from the second LOD: the binds add to the record's"), static_cast<int32>(FromTheSecond.NumBinds), 2 * NumObjects);
	TestEqual(TEXT("from the second LOD: every LOD is walked once"), static_cast<int32>(FromTheSecond.NumPlanWalks), 4);

	FRL5RigNames WithoutABone = Names;
	WithoutABone.Joints.Names[FAuthoredRig::DriverJoint] = FName(TEXT("no_bone_of_this_name"));
	FRL5MeshMapping::FCreateCounts OfWithoutABone;
	const TSharedRef<const FRL5MeshMapping> WithoutABoneMapping = FRL5MeshMapping::Create(*Rig, *Rig->GetLibraryRig().plan(), FRL5MeshNames::Resolve(WithoutABone, *Capture), *Capture, FRL5RigLOD(), &OfWithoutABone);
	TestEqual(TEXT("a joint on no bone is not bound"), static_cast<int32>(OfWithoutABone.NumBinds), NumObjects - 1);
	TestEqual(TEXT("a joint on no bone is not mapped"), FRL5SharedRigsTestSeam::GetSummary(*WithoutABoneMapping).MappedJoints, FAuthoredRig::NumJoints - 1);
	return true;
}

// The authored rig's names resolved on its mesh, by value: a joint is on the bone of its name and the joint that is its
// own parent alone holds the root bit, a pair is on the morph target "<mesh>__<channel>", a raw control on its curve.
// A joint no bone names, a pair whose morph target the mesh lacks and a raw control of no curve are left out of the
// matches, the rest in the names' order, and counted among the objects the names define; the pairs' mesh stays.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5MeshMappingResolveMatchesEachNameToTheMesh,
	"RigLogic5.RL5.MeshMapping.ResolveMatchesEachNameToTheMeshAndCountsThoseItLeavesOut",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5MeshMappingResolveMatchesEachNameToTheMesh::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	FAnimNodeFixture Fixture;
	FAuthoredRig Authored = AuthorRig(*this, 2u);
	if (!Fixture.BuildMesh(*this, false) || !Authored.Image.IsValid())
	{
		return false;
	}
	const FRL5RigNames Names = FRL5RigNames::Read(Authored.Image->TryLock(), 2u, n2io::PersistentId());
	const TSharedRef<const FRL5MeshCapture> Capture = FRL5MeshCapture::Read(*Fixture.Mesh);
	const FRL5MeshNames Resolved = FRL5MeshNames::Resolve(Names, *Capture);
	if (!TestTrue(TEXT("every joint on a bone, every pair on a morph target, every raw control and the animated map on a curve"),
		Resolved.Joints.Num() == FAuthoredRig::NumJoints && Resolved.MorphTargets.Num() == FAuthoredRig::NumControls
		&& Resolved.RawControls.Num() == FAuthoredRig::NumControls && Resolved.AnimatedMaps.Num() == 1 && Resolved.MeshRegions.IsEmpty()))
	{
		return false;
	}
	const FRL5MeshNames::FJoint& Driver = Resolved.Joints[FAuthoredRig::DriverJoint];
	TestTrue(TEXT("the driver joint, by id, is on the bone named driver and holds no root bit"),
		Driver.Id == Authored.JointIds[FAuthoredRig::DriverJoint] && Capture->BoneNames.IsValidIndex(Driver.Bone) && Capture->BoneNames[Driver.Bone] == FName(TEXT("driver")) && !Driver.bRoot);
	TestTrue(TEXT("the joint that is its own parent holds the root bit"), Resolved.Joints[0].Id == Authored.JointIds[0] && Resolved.Joints[0].bRoot);
	const FRL5MeshNames::FMorphTarget& BrowUp = Resolved.MorphTargets[1];
	TestTrue(TEXT("the second pair's channel is on the morph target head_lod0_mesh__browUp of the pairs' one mesh"),
		BrowUp.Channel == Authored.ChannelIds[1] && BrowUp.Mesh == 0 && Capture->MorphTargets.IsValidIndex(BrowUp.MorphTarget) && Capture->MorphTargets[BrowUp.MorphTarget] == FAuthoredRig::MorphTargetCurves()[1]);
	TestTrue(TEXT("the first raw control is on its curve"), Resolved.RawControls[0].Id == Authored.ControlIds[0] && Resolved.RawControls[0].Curve == FAuthoredRig::ControlCurves()[0]);
	TestTrue(TEXT("the pairs' one mesh is active at the first LOD and not at the second"),
		Resolved.PairMeshes == TArray<n2io::PersistentId>({Authored.MeshId}) && Resolved.ActiveMeshes.Num() == 2
		&& Resolved.ActiveMeshes[0].Num() == 1 && Resolved.ActiveMeshes[0][0] && Resolved.ActiveMeshes[1].Num() == 1 && !Resolved.ActiveMeshes[1][0]);

	FRL5RigNames Unmatched = Names;
	Unmatched.Joints.Names[FAuthoredRig::DriverJoint] = FName(TEXT("no_bone_of_this_name"));
	Unmatched.MeshChannels[0].MorphTarget = FName(TEXT("no_morph_target_of_this_name"));
	Unmatched.RawControls.Names[0] = FName();
	const FRL5MeshNames Left = FRL5MeshNames::Resolve(Unmatched, *Capture);
	TestTrue(TEXT("every object the names define is counted, those left out included"),
		Left.Defined.Joints == FAuthoredRig::NumJoints && Left.Defined.Pairs == FAuthoredRig::NumControls && Left.Defined.AnimatedMaps == 1
		&& Left.Defined.RawControls == FAuthoredRig::NumControls && Left.Defined.MeshRegions == 0);
	if (!TestTrue(TEXT("the joint, the pair and the raw control are left out, the rest in the names' order"),
		Left.Joints.Num() == FAuthoredRig::NumJoints - 1 && Left.Joints[FAuthoredRig::DriverJoint].Id == Authored.JointIds[FAuthoredRig::TwistJoint]
		&& Left.MorphTargets.Num() == 1 && Left.MorphTargets[0].Channel == Authored.ChannelIds[1]
		&& Left.RawControls.Num() == 1 && Left.RawControls[0].Id == Authored.ControlIds[1]))
	{
		return false;
	}
	TestTrue(TEXT("a pair left out keeps its mesh among the pairs' meshes"), Left.PairMeshes == Resolved.PairMeshes && Left.MorphTargets[0].Mesh == 0);
	return true;
}

// One channel on three meshes and a mesh whose pair names no morph target: the channel is bound once and its slot is
// each mesh's morph target's, the pair with no morph target is left out, and the joints are on the bones of their names.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5MeshMappingAChannelOnThreeMeshesIsBoundOnceForEachMeshsMorphTarget,
	"RigLogic5.RL5.MeshMapping.AChannelOnThreeMeshesIsBoundOnceForEachMeshsMorphTarget",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5MeshMappingAChannelOnThreeMeshesIsBoundOnceForEachMeshsMorphTarget::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	n2io::PersistentId MeshIds[3];
	FAuthoredRig Authored = AuthorRig(*this, 2u, [&MeshIds](dna3::Fragment& Fragment)
	{
		auto Meshes = Fragment.meshes(0u);
		Meshes.ids().resize(3u);
		SetText(Meshes.names()[1], TEXT("teeth_lod0_mesh"));
		SetText(Meshes.names()[2], TEXT("eye_lod0_mesh"));
		for (n2io::LengthType Mesh = 0; Mesh < 3u; ++Mesh)
		{
			MeshIds[Mesh] = Meshes.ids()[Mesh];
		}
		auto Channels = Fragment.blendShapeChannels(0u);
		const n2io::PersistentId JawOpen = Channels.ids()[0];
		const n2io::PersistentId BrowUp = Channels.ids()[1];
		auto Pairs = Fragment.meshBlendShapeChannelMappings(0u).mappings();
		Pairs.resize(5u);
		Pairs[2] = dna3::MeshBlendShapeChannelMapping{MeshIds[1], JawOpen};
		Pairs[3] = dna3::MeshBlendShapeChannelMapping{MeshIds[2], JawOpen};
		Pairs[4] = dna3::MeshBlendShapeChannelMapping{MeshIds[2], BrowUp};
	});
	if (!Authored.Image.IsValid())
	{
		return false;
	}
	FAnimNodeFixture Fixture;
	const TCHAR* const Unprefixed[] = {TEXT("")};
	const FName MoreMorphTargets[] = {FName(TEXT("teeth_lod0_mesh__jawOpen")), FName(TEXT("eye_lod0_mesh__jawOpen"))};
	Fixture.BuildSkeletalMesh(Unprefixed, MoreMorphTargets);
	const TSharedPtr<FRL5RigLogic> Rig = ValueOrNull(FRL5RigLogic::Create(Authored.Image->TryLock(), FRL5Configuration()));
	if (!TestTrue(TEXT("the authored rig with three meshes compiles with its two LODs"), Rig.IsValid() && Rig->GetLibraryRig().lods().length() == 2u))
	{
		return false;
	}
	const FRL5RigNames Names = FRL5RigNames::Read(Authored.Image->TryLock(), 2u, n2io::PersistentId());
	if (!TestTrue(TEXT("the five pairs are read and the three meshes are active at the first LOD alone"),
		Names.MeshChannels.Num() == 5 && Names.ActiveMeshes.Num() == 2 && Names.ActiveMeshes[0].Num() == 3 && Names.ActiveMeshes[1].IsEmpty()
		&& Names.MeshChannels[4].MorphTarget == FName(TEXT("eye_lod0_mesh__browUp"))))
	{
		return false;
	}

	FRL5MeshMapping::FCreateCounts Counts;
	const TSharedRef<const FRL5MeshCapture> Capture = FRL5MeshCapture::Read(*Fixture.Mesh);
	const TSharedRef<const FRL5MeshMapping> Mapping = FRL5MeshMapping::Create(*Rig, *Rig->GetLibraryRig().plan(), FRL5MeshNames::Resolve(Names, *Capture), *Capture, FRL5RigLOD(), &Counts);
	TestEqual(TEXT("each channel is bound once, the one on three meshes included"), static_cast<int32>(Counts.NumBinds), FAuthoredRig::NumJoints + 2 + 1 + FAuthoredRig::NumControls);
	TestEqual(TEXT("one plan walk a LOD"), static_cast<int32>(Counts.NumPlanWalks), 2);
	const FRL5MeshMappingSummary& Summary = FRL5SharedRigsTestSeam::GetSummary(*Mapping);
	TestTrue(TEXT("five pairs, four on morph targets"), Summary.MorphTargets == 5 && Summary.MappedMorphTargets == 4);

	// Where the library holds the two channels' weights and the jaw's translation, bound here one by one.
	const rl5::RigLogic& Library = Rig->GetLibraryRig();
	const pma::ScopedPtr<rl5::Binding> Binding = pma::makeScoped<rl5::Binding>(FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
	int32 ChannelSlots[FAuthoredRig::NumControls] = {INDEX_NONE, INDEX_NONE};
	for (int32 Channel = 0; Channel < FAuthoredRig::NumControls; ++Channel)
	{
		if (Library.bind(Binding.get(), rl5::AddressSpace::BlendShapeWeight, rl5::ConstArrayView<n2io::PersistentId>(&Authored.ChannelIds[Channel], 1)) && Binding->slots().size() == 1)
		{
			ChannelSlots[Channel] = static_cast<int32>(Binding->slots()[0]);
		}
	}
	const rl5::JointAttribute TranslationXOnly[] = {rl5::JointAttribute::TranslationX};
	const n2io::PersistentId Jaw = Authored.JointIds[1];
	int32 JawSlot = INDEX_NONE;
	if (Library.bind(Binding.get(), rl5::AddressSpace::Transform, rl5::ConstArrayView<n2io::PersistentId>(&Jaw, 1), rl5::ConstArrayView<rl5::JointAttribute>(TranslationXOnly, 1)) && Binding->slots().size() == 1)
	{
		JawSlot = static_cast<int32>(Binding->slots()[0]);
	}
	if (!TestTrue(TEXT("the library holds the two channels apart and the jaw"), ChannelSlots[0] != INDEX_NONE && ChannelSlots[1] != INDEX_NONE && ChannelSlots[0] != ChannelSlots[1] && JawSlot != INDEX_NONE))
	{
		return false;
	}

	const FRL5LODMapping& First = Mapping->GetLOD(FRL5RigLOD());
	TMap<FName, int32> MorphTargets;
	for (const TPair<FName, int32>& Element : ElementsOf(First.Curves, UE::Anim::ECurveElementFlags::MorphTarget))
	{
		MorphTargets.Add(Element.Key, Element.Value);
	}
	TestEqual(TEXT("the first LOD: four morph targets"), MorphTargets.Num(), 4);
	const auto SlotOfCurve = [&MorphTargets](const TCHAR* Curve)
	{
		const int32* Slot = MorphTargets.Find(FName(Curve));
		return Slot != nullptr ? *Slot : INDEX_NONE;
	};
	TestTrue(TEXT("the first LOD: the channel on three meshes is each mesh's morph target's slot"),
		SlotOfCurve(TEXT("head_lod0_mesh__jawOpen")) == ChannelSlots[0] && SlotOfCurve(TEXT("teeth_lod0_mesh__jawOpen")) == ChannelSlots[0]
		&& SlotOfCurve(TEXT("eye_lod0_mesh__jawOpen")) == ChannelSlots[0]);
	TestTrue(TEXT("the first LOD: the other channel is its one mesh's morph target's slot"), SlotOfCurve(TEXT("head_lod0_mesh__browUp")) == ChannelSlots[1]);
	TestFalse(TEXT("the first LOD: the pair that names no morph target maps none"), MorphTargets.Contains(FName(TEXT("eye_lod0_mesh__browUp"))));
	const FRL5JointMapping* OnTheJaw = First.Joints.FindByPredicate([](const FRL5JointMapping& Joint) { return Joint.Bone.GetInt() == 1; });
	TestTrue(TEXT("the first LOD: the jaw joint is on bone 1, at its own slots, writing what its author wrote"),
		OnTheJaw != nullptr && static_cast<int32>(OnTheJaw->Base) == JawSlot && OnTheJaw->Written == FAuthoredRig::Joints()[1].Written);
	const FRL5LODMapping& Second = Mapping->GetLOD(FRL5RigLOD{1u});
	TestTrue(TEXT("the second LOD: no mesh is active, no morph target is mapped"), ElementsOf(Second.Curves, UE::Anim::ECurveElementFlags::MorphTarget).IsEmpty() && Second.NumMorphTargetCurves == 0);
	return true;
}

// One curve on two meshes of equal names, the first active at LOD 0 alone and listed first, the second at LOD 1 alone:
// mapped from the record, each LOD holds the morph targets the names of its own mesh's pair alone map.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5MeshMappingACurveOnTheMeshesOfTwoLODsIsMappedAtEachFromThePairOfItsActiveMesh,
	"RigLogic5.RL5.MeshMapping.ACurveOnTheMeshesOfTwoLODsIsMappedAtEachFromThePairOfItsActiveMesh",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5MeshMappingACurveOnTheMeshesOfTwoLODsIsMappedAtEachFromThePairOfItsActiveMesh::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	// The rig's objects at unit 1, which states LODs 0 and 1: both LODs write the channels' slots.
	FAnimNodeFixture Fixture;
	if (!Fixture.BuildMesh(*this, false, 2u, 1u))
	{
		return false;
	}
	const TSharedPtr<FRL5RigLogic> Rig = ValueOrNull(FRL5RigLogic::Create(Fixture.Rig.Image->TryLock(), FRL5Configuration()));
	if (!TestTrue(TEXT("the authored rig compiles with its two LODs"), Rig.IsValid() && Rig->GetLibraryRig().lods().length() == 2u))
	{
		return false;
	}
	const rl5::EvaluationPlan& Plan = *Rig->GetLibraryRig().plan();
	const TSharedRef<const FRL5MeshCapture> Capture = FRL5MeshCapture::Read(*Fixture.Mesh);
	const FRL5MeshNames Whole = FRL5MeshNames::Resolve(FRL5RigNames::Read(Fixture.Rig.Image->TryLock(), 2u, n2io::PersistentId()), *Capture);
	if (!TestTrue(TEXT("one pair mesh, the two pairs on it"), Whole.PairMeshes.Num() == 1 && Whole.MorphTargets.Num() == FAuthoredRig::NumControls && Whole.ActiveMeshes.Num() == 2))
	{
		return false;
	}

	FRL5MeshNames TwoLODs = Whole;
	const n2io::PersistentId First = Whole.PairMeshes[0];
	TwoLODs.PairMeshes.Add(n2io::PersistentId(First.hi, First.lo + 1u));
	TwoLODs.ActiveMeshes[0] = TBitArray<>(false, 2);
	TwoLODs.ActiveMeshes[0][0] = true;
	TwoLODs.ActiveMeshes[1] = TBitArray<>(false, 2);
	TwoLODs.ActiveMeshes[1][1] = true;
	FRL5MeshNames::FMorphTarget OnTheOther = Whole.MorphTargets[0];
	OnTheOther.Mesh = 1;
	TwoLODs.MorphTargets.Add(OnTheOther);
	++TwoLODs.Defined.Pairs;
	FRL5MeshNames FineOnly = TwoLODs;
	FineOnly.MorphTargets.RemoveAt(FineOnly.MorphTargets.Num() - 1);
	FRL5MeshNames CoarseOnly = TwoLODs;
	CoarseOnly.MorphTargets.RemoveAt(0);

	constexpr uint64 RigDigest = 0x5EEDull;
	const FRL5RecordVerdict Parsed = FRL5MeshNames::FromCooked(TwoLODs.ToCooked(RigDigest, *Capture), RigDigest, *Capture, 2u);
	if (!TestTrue(TEXT("the record of the names of two meshes parses"), Parsed.HasValue()))
	{
		return false;
	}
	const TSharedRef<const FRL5MeshMapping> ByRecord = FRL5MeshMapping::Create(*Rig, Plan, *Parsed.GetValue(), *Capture, FRL5RigLOD{0u});
	const TSharedRef<const FRL5MeshMapping> OfFine = FRL5MeshMapping::Create(*Rig, Plan, FineOnly, *Capture, FRL5RigLOD{0u});
	const TSharedRef<const FRL5MeshMapping> OfCoarse = FRL5MeshMapping::Create(*Rig, Plan, CoarseOnly, *Capture, FRL5RigLOD{0u});
	const FName Curve = Capture->MorphTargets[Whole.MorphTargets[0].MorphTarget];
	if (!TestTrue(TEXT("the coarse pair alone maps the curve at LOD 1"), ElementsOf(OfCoarse->GetLOD(FRL5RigLOD{1u}).Curves, UE::Anim::ECurveElementFlags::MorphTarget).ContainsByPredicate([Curve](const TPair<FName, int32>& Element) { return Element.Key == Curve; })))
	{
		return false;
	}
	TestTrue(TEXT("LOD 0 holds the morph targets of the fine pairs alone"), ElementsOf(ByRecord->GetLOD(FRL5RigLOD{0u}).Curves, UE::Anim::ECurveElementFlags::MorphTarget) == ElementsOf(OfFine->GetLOD(FRL5RigLOD{0u}).Curves, UE::Anim::ECurveElementFlags::MorphTarget));
	TestTrue(TEXT("LOD 1 holds the morph targets of the coarse pair alone"), ElementsOf(ByRecord->GetLOD(FRL5RigLOD{1u}).Curves, UE::Anim::ECurveElementFlags::MorphTarget) == ElementsOf(OfCoarse->GetLOD(FRL5RigLOD{1u}).Curves, UE::Anim::ECurveElementFlags::MorphTarget));
	TestEqual(TEXT("the curves mapped are counted once each"), FRL5SharedRigsTestSeam::GetSummary(*ByRecord).MappedMorphTargets, FAuthoredRig::NumControls);
	return true;
}

// Every rig the plugin makes asks the library for quaternion rotations, the layout Compose reads a joint's rotation slots
// in: under the default configuration and under the settings' one for the running platform.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5MeshMappingEveryRigAsksTheLibraryForQuaternions,
	"RigLogic5.RL5.MeshMapping.EveryRigThePluginMakesAsksTheLibraryForQuaternionRotations",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5MeshMappingEveryRigAsksTheLibraryForQuaternions::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	const FAuthoredRig Authored = AuthorRig(*this, 2u);
	if (!Authored.Image.IsValid())
	{
		return false;
	}
	const auto AsksForQuaternions = [&Authored](const FRL5Configuration& Configuration)
	{
		const TSharedPtr<FRL5RigLogic> Rig = ValueOrNull(FRL5RigLogic::Create(Authored.Image->TryLock(), Configuration));
		return Rig.IsValid() && Rig->GetLibraryRig().configuration().rotationType == rl5::RotationType::Quaternions;
	};
	TestTrue(TEXT("a rig of the default configuration asks for quaternions"), AsksForQuaternions(FRL5Configuration()));
	TestTrue(TEXT("a rig of the settings' configuration for the running platform asks for quaternions"), AsksForQuaternions(FRL5Configuration(n2io::PersistentId(), nullptr)));
	return true;
}

#endif
