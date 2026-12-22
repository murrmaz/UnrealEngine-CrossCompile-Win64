// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Animation/AnimCurveElementFlags.h"
#include "Animation/AnimCurveTypes.h"
#include "Animation/NamedValueArray.h"
#include "BoneIndices.h"
#include "Containers/ArrayView.h"
#include "Containers/BitArray.h"
#include "Containers/UnrealString.h"
#include "Misc/Guid.h"
#include "Templates/SharedPointer.h"
#include "DNA3ImageBulkData.h"
#include "RL5KeptAlive.h"

#include <dna3/DNA.h>
#include <n2io/PersistentId.h>
#include <riglogic5/riglogic/EvaluationPlan.h>
#include <riglogic5/types/AddressSpace.h>
#include <riglogic5/types/Aliases.h>

class FDNA3LockedImage;
class FRL5RigLogic;
class UDNA3AssetUserData;
class USkeletalMesh;
struct FReferenceSkeleton;
struct FRL5MeshNames;

// Whether a capture's currency also compares the mesh's bone and morph target names and its reference rotations.
enum class ERL5NameCheck : uint8
{
	Skip,
	Compare,
};

// How a raw control is read from its curve: as the curve holds it, or clamped to [0, 1], the range an anim graph's curves
// drive raw controls over.
enum class ERL5ControlRange : uint8
{
	AsRead,
	Clamped,
};

// The joints, animated maps, raw controls and mesh regions and the (mesh, blend shape channel) pairs with their morph
// targets that FRL5MeshNames::Resolve matches to a mesh, by object id and in the order the image's tables hold them, each
// name formed as Resolve looks it up, where Read runs: a resolve forms none. It holds ids and FNames alone, nothing of the
// image. A name of no form its type takes, or one an FName cannot hold, is None.
struct FRL5RigNames
{
	// The defined objects of one type.
	struct FObjects
	{
		TArray<n2io::PersistentId> Ids;
		// By Ids' index: a joint's own name; a raw control's and an animated map's curve; a mesh region's mask curve.
		TArray<FName> Names;
	};

	// A test's record of reads: each Read handed it adds to it.
	struct FReadCounts
	{
		// One per (fragment, unit) whose table defines an object of a type Read reads the names of.
		uint32 NumNameColumns = 0;
		// One per joint, animated map, raw control, mesh region and pair read, None included.
		uint32 NumNamesFormed = 0;
	};

	struct FMeshChannel
	{
		n2io::PersistentId Mesh;
		n2io::PersistentId Channel;
		// The morph target "<mesh>__<channel>".
		FName MorphTarget;
	};

	// NumLODs is the number of LODs of the image's rig and Composition the one it was created under, or none. Any thread
	// that holds Locked. Counts (optional) is a test's record.
	RL5MODULE_API static FRL5RigNames Read(const FDNA3LockedImage& Locked, uint32 NumLODs, n2io::PersistentId Composition, FReadCounts* Counts = nullptr);

	FObjects Joints;
	// By Joints' index: a joint that is its own parent, or that holds no parent.
	TBitArray<> RootJoints;
	FObjects AnimatedMaps;
	FObjects RawControls;
	FObjects MeshRegions;
	// In the fragments' and their units' order.
	TArray<FMeshChannel> MeshChannels;
	// By LOD: the meshes active at it.
	TArray<TArray<n2io::PersistentId>> ActiveMeshes;
};

namespace UE::RL5Module::Private
{
	// The unit types FRL5RigNames::Read reads: the id tables of the objects whose names it reads and the MeshChannels pairs. Every LOD's
	// names come from these, so a fetch the names are read behind brings them over the whole window.
	inline constexpr n2io::UnitType RigNamesUnitTypes[] = {
		dna3::units::jointIdTable,
		dna3::units::meshIdTable,
		dna3::units::blendShapeChannelIdTable,
		dna3::units::animatedMapIdTable,
		dna3::units::rawControlIdTable,
		dna3::units::meshRegionIdTable,
		UE::DNA3Module::MeshChannelsUnitType,
	};
}

// One joint of the rig on one bone of the mesh at one LOD: an attribute a step writes is the rig's output, any other
// the host's, an input where a step reads it. Attributes are in the order translation XYZ, quaternion XYZW, scale XYZ;
// the four of the quaternion go together.
struct FRL5JointMapping
{
	static constexpr int32 NumAttributes = 10;
	static constexpr int32 FirstScaleAttribute = 7;
	// Masks over the attributes, bit a for attribute a.
	static constexpr uint16 Translation = 0x007;
	static constexpr uint16 Rotation = 0x078;
	static constexpr uint16 Scale = 0x380;
	static constexpr uint16 AllAttributes = 0x3FF;

	FMeshPoseBoneIndex Bone = FMeshPoseBoneIndex(INDEX_NONE);
	// The joint's first Transform slot: attribute a is at Base + a, the library's quaternion layout of a joint's span.
	rl5::Slot Base = 0;
	// Bit a: a step of the LOD writes attribute a.
	uint16 Written = 0;
	// Bit a: a step of the LOD reads attribute a and no step of any LOD writes it.
	uint16 Read = 0;
};

namespace UE::RL5Module
{
	inline constexpr rl5::JointAttribute JointAttributes[FRL5JointMapping::NumAttributes] = {
		rl5::JointAttribute::TranslationX, rl5::JointAttribute::TranslationY, rl5::JointAttribute::TranslationZ,
		rl5::JointAttribute::QuaternionX, rl5::JointAttribute::QuaternionY, rl5::JointAttribute::QuaternionZ, rl5::JointAttribute::QuaternionW,
		rl5::JointAttribute::ScaleX, rl5::JointAttribute::ScaleY, rl5::JointAttribute::ScaleZ};
}

// A curve the rig writes at a LOD, with its kind's Flags: MorphTarget, its value Slot's BlendShapeWeight, or Material,
// Slot's AnimatedMap. A name a morph target and an animated map both map is one curve: both flags, the map's slot, the
// legacy node's curve, whose animated maps' write runs second.
struct FRL5WrittenCurve
{
	FRL5WrittenCurve() = default;
	FRL5WrittenCurve(FName InName, int32 InSlot, UE::Anim::ECurveElementFlags InFlags)
		: Name(InName)
		, Slot(InSlot)
		, Flags(InFlags)
	{
	}

	FName Name;
	// INDEX_NONE alone in the default element a union hands its predicate for a curve of the other side.
	int32 Slot = INDEX_NONE;
	UE::Anim::ECurveElementFlags Flags = UE::Anim::ECurveElementFlags::None;
};

// What the rig writes and reads at one of its LODs, as the plan's steps of that LOD declare it.
struct FRL5LODMapping
{
	using FWrittenCurves = UE::Anim::TNamedValueArray<FDefaultAllocator, FRL5WrittenCurve>;

	// Whether an evaluation at the LOD writes a curve: at a LOD mapping no morph target and no animated map, a joints-only
	// rig's every LOD among them, the evaluation enters no curve write.
	bool WritesCurves() const
	{
		return Curves.Num() != 0;
	}

	// The joints with a written or a read attribute.
	TArray<FRL5JointMapping> Joints;
	// One per morph target of a (mesh active at the LOD, written channel) and per written animated map, each name once,
	// sorted at bind.
	FWrittenCurves Curves;
	// Of Curves, those with the MorphTarget flag and those with the Material flag, counted at bind so an evaluation's stats
	// walk no curve; a name both kinds map is in each.
	int32 NumMorphTargetCurves = 0;
	int32 NumAnimatedMapCurves = 0;
};

// How many objects of each type the rig holds and how many of them the mapping addresses.
struct FRL5MeshMappingSummary
{
	int32 Joints = 0;
	int32 MappedJoints = 0;
	int32 MorphTargets = 0;
	int32 MappedMorphTargets = 0;
	int32 AnimatedMaps = 0;
	int32 MappedAnimatedMaps = 0;
	int32 Controls = 0;
	int32 MappedControls = 0;
	int32 MeshRegions = 0;
	int32 MappedMeshRegions = 0;
};

// What a mapping reads of a skeletal mesh, copied on the game thread, so a mapping is made on any
// thread; immutable once read.
struct FRL5MeshCapture
{
	RL5MODULE_API static TSharedRef<const FRL5MeshCapture> Read(const USkeletalMesh& Mesh);

	// Whether the mesh still has the skeleton and the bone and morph target counts read here; with Compare, the same bone
	// and morph target names in the same order and the same reference rotations as well.
	RL5MODULE_API bool IsCurrent(const USkeletalMesh& Mesh, ERL5NameCheck NameCheck) const;
	// Whether RefSkeleton names the bones read here, bone index for bone index: a mapping made from this capture indexes
	// RefSkeleton's bones. Any thread: it reads RefSkeleton alone, the one a bone container points at, and no UObject.
	bool IsBoneLayoutCurrent(const FReferenceSkeleton& RefSkeleton) const;
	// Whether UserData, the mesh's as UserDataOf finds it, still carries the names record read here.
	RL5MODULE_API bool IsRecordCurrent(const UDNA3AssetUserData* UserData) const;
	// The mesh's first DNA3 user data, as GetAssetUserData finds it, through the array's const face; null where none.
	RL5MODULE_API static const UDNA3AssetUserData* UserDataOf(const USkeletalMesh& Mesh);

	FGuid SkeletonGuid;
	// The mesh's DNA3 user data's cooked names record (UDNA3AssetUserData::GetCookedMeshData); null where none was
	// loaded. Its bytes are hostile: FRL5MeshNames::FromCooked alone reads them.
	TSharedPtr<const TArray<uint8>> CookedNames;
	// By bone index.
	TArray<FName> BoneNames;
	TArray<int32> BoneParents;
	TArray<FQuat> ReferenceRotations;
	TMap<FName, int32> BoneIndices;
	// The mesh's morph target name list, by morph target index: the list the engine builds its index map from.
	TArray<FName> MorphTargets;
	TMap<FName, int32> MorphTargetIndices;
	uint32 NameHash = 0;
	uint32 ReferenceRotationHash = 0;

private:
	static uint32 NameHashOf(const USkeletalMesh& Mesh);
	static uint32 ReferenceRotationHashOf(const USkeletalMesh& Mesh);
};

// A skeleton's reference pose against its rig's neutral rotations, as one mapping compared them: the joints of the LODs
// that mapping is whole from.
struct FRL5SkeletonFrame
{
	// The largest ReferenceAngle of a skeleton in the rig's joint frame, in degrees.
	static constexpr double MaxReferenceAngle = 2.0;

	// Whether the skeleton's joint frame is the rig data's, by rotations alone (a rig drives other proportions): data in another
	// frame is off on most joints, a posing reference pose on a few, so half off is in the frame. A rig whose neutral rotations
	// a change of frame keeps is in every such frame, as is a skeleton with no joint compared.
	bool IsSkeletonInRigFrame() const
	{
		return ReferenceAngle <= MaxReferenceAngle;
	}

	// The joints compared: the mapped ones less a joint that is its own parent and the joint on the skeleton's root bone,
	// whose frame older skeletons hold apart from the rig's by design.
	int32 NumComparedJoints = 0;
	// Degrees: the angle between a bone's reference rotation and its joint's neutral rotation, both bone-space
	// quaternions, that more than half of the compared joints reach - their lower median. 0 with no joint compared.
	double ReferenceAngle = 0.0;
};

// The addresses of one rig on one skeletal mesh, resolved once by name and shared read-only by every instance evaluating
// that rig on that mesh; no host type appears in it.
class FRL5MeshMapping
{
public:
	using FIndexedCurve = TBaseBlendedCurve<FDefaultAllocator, UE::Anim::FCurveElementIndexed>;

	// A test's record of mappings made: each Create handed it adds to it.
	struct FCreateCounts
	{
		// One per library bind: a joint with a bone, a distinct channel of the pairs with a morph target, an animated map, a
		// raw control and a mesh region with a curve.
		uint32 NumBinds = 0;
		// One per LOD whose plan's steps are walked.
		uint32 NumPlanWalks = 0;
	};

	// The one bind of a rig's names on a mesh. Names are made for Mesh, from the names of the image Rig was created from,
	// read with Rig's number of LODs and composition; Create reads Mesh by their indices unchecked. Plan is the rig's own,
	// or one Rig linked that its next schedule swaps in. Whole from FirstLOD on. Any thread: it reads no USkeletalMesh.
	// Names read with fewer LODs than the rig's map nothing, a defect said once. Counts (optional) is a test's record.
	RL5MODULE_API static TSharedRef<const FRL5MeshMapping> Create(const FRL5RigLogic& Rig, const rl5::EvaluationPlan& Plan, const FRL5MeshNames& Names, const FRL5MeshCapture& Mesh, FRL5RigLOD FirstLOD, FCreateCounts* Counts = nullptr);

	RL5MODULE_API uint32 GetNumLODs() const;
	RL5MODULE_API FRL5RigLOD GetFirstLOD() const;
	// The rig LOD a mesh LOD evaluates at: ToRigLOD's under LODLimit, a limit held to the rig (null: every LOD of it), no
	// finer than GetFirstLOD.
	RL5MODULE_API FRL5RigLOD GetRigLOD(FRL5MeshLOD MeshLOD, const FDNA3LODLimit* LODLimit = nullptr) const;
	RL5MODULE_API const FRL5LODMapping& GetLOD(FRL5RigLOD RigLOD) const;

	// What this mapping compared; the gate's verdict is FRL5PublishedMapping's.
	RL5MODULE_API const FRL5SkeletonFrame& GetSkeletonFrame() const;

	// Neutral is the rig's Transform values and Delta the instance's, read unchecked: every slot of the joint at Base lies
	// inside Neutral and its lane 0 address at LaneStride inside Delta, a bound the caller holds - an evaluation's, by its
	// binding's cached pose.
	// Sets the Written attributes of a bone-space transform to the neutral composed with the instance's delta: translation
	// and scale added in single precision, the rotation delta applied first in the joint's own frame. Per component, by
	// Written: one with every attribute written (the rotation with any) is stored composed, with no read of InOutTransform;
	// one with none is neither composed, read nor stored, its register kept whole; one written in part is composed and a
	// bitwise select keeps each element from the composition where Written names its attribute and from InOutTransform
	// where it does not. A stored component's fourth element is 0, as its setter stores it.
	static FORCEINLINE void Compose(rl5::Slot Base, uint16 Written, const float* Neutral, const float* Delta, uint32 LaneStride, FTransform& InOutTransform);
	// Each run's end in Joints: a run is a longest stretch of joints with equal Attributes.
	template <typename FJoint>
	static void CacheRunEnds(TConstArrayView<FJoint> Joints, TArray<int32>& RunEnds);
	// Compose of each of Joints - the pose's write's joints, each with Base, Bone and Attributes - at its Attributes into
	// Pose[Joint.Bone], in Joints' order, one pass. RunEnds is CacheRunEnds' of these Joints: a run takes Compose's
	// per-component decisions once, ahead of its joints.
	template <typename FJoint, typename FPose>
	static FORCEINLINE void ComposeRuns(TConstArrayView<FJoint> Joints, TConstArrayView<int32> RunEnds, const float* Neutral, const float* Delta, uint32 LaneStride, FPose& Pose);
	// Sets the Read attributes' deltas from a bone-space transform, Compose's inverse.
	static void Decompose(rl5::Slot Base, uint16 Read, const FTransform& Transform, const float* Neutral, float* Delta, uint32 LaneStride);
	// Decompose of each of Joints - the pose's read's joints, each with Base, Bone and Attributes - at its Attributes from
	// Pose[Joint.Bone], in Joints' order, one pass. RunEnds is CacheRunEnds' of these Joints: a run takes Decompose's
	// per-component decisions once, ahead of its joints.
	template <typename FJoint, typename FPose>
	static FORCEINLINE void DecomposeRuns(TConstArrayView<FJoint> Joints, TConstArrayView<int32> RunEnds, const FPose& Pose, const float* Neutral, float* Delta, uint32 LaneStride);

	// Sets every mapped raw control from the curve of its name, 0 for a control without a curve.
	template <typename CurveType>
	void ReadControls(const CurveType& Curve, TArrayView<float> Controls, uint32 LaneStride, ERL5ControlRange Range) const
	{
		ReadCurves(Curve, ControlCurves, Controls, LaneStride, Range);
	}

	// Sets every mapped mesh region's mask weight from the curve of its name, 0 for a region without
	// a curve: an anim graph feeds the masks it wants applied.
	template <typename CurveType>
	void ReadMasks(const CurveType& Curve, TArrayView<float> Masks, uint32 LaneStride) const
	{
		if (MaskCurves.Num() != 0)
		{
			ReadCurves(Curve, MaskCurves, Masks, LaneStride, ERL5ControlRange::AsRead);
		}
	}

	// Sets each of Written's curves to its slot's value in its kind's view, BlendShapeWeights' or AnimatedMaps', and adds
	// its Flags to the curve's, in one merge, adding the curves Curve lacks. With none written Curve is left as it stands,
	// unmerged.
	template <typename CurveType>
	static void WriteCurves(const FRL5LODMapping::FWrittenCurves& Written, TConstArrayView<float> BlendShapeWeights, TConstArrayView<float> AnimatedMaps, uint32 LaneStride, CurveType& Curve)
	{
		if (Written.Num() == 0)
		{
			return;
		}
		UE::Anim::FNamedValueArrayUtils::Union(Curve, Written,
			[BlendShapeWeights, AnimatedMaps, LaneStride](UE::Anim::FCurveElement& Result, const FRL5WrittenCurve& Source, UE::Anim::ENamedValueUnionFlags)
			{
				if (Source.Slot != INDEX_NONE)
				{
					Result.Value = (EnumHasAnyFlags(Source.Flags, UE::Anim::ECurveElementFlags::Material) ? AnimatedMaps : BlendShapeWeights)[Address(Source.Slot, LaneStride)];
					Result.Flags |= Source.Flags;
				}
			});
	}

private:
	friend struct FRL5SharedRigsTestSeam;

	FRL5MeshMapping() = default;

	// How Compose writes, or Decompose reads, a component of a run's joints: not at all, whole or in part; AsWritten decides
	// it from the run's mask in the body. A mode a run's switch fixes is a constant: its tests fold away, and a joint's
	// body holds its component's work alone.
	enum class EComposed : uint8
	{
		None,
		Whole,
		InPart,
		AsWritten,
	};

	// The translation's or the scale's, by how many of Component's attributes Written names: none, all, some.
	static constexpr EComposed ModeOf(uint16 Written, uint16 Component)
	{
		return (Written & Component) == Component ? EComposed::Whole : ((Written & Component) != 0 ? EComposed::InPart : EComposed::None);
	}

	// Any rotation attribute written stores the whole rotation.
	static constexpr EComposed RotationModeOf(uint16 Written)
	{
		return (Written & FRL5JointMapping::Rotation) != 0 ? EComposed::Whole : EComposed::None;
	}

	static constexpr uint32 ModesKey(EComposed Translated, EComposed Rotated, EComposed Scaled)
	{
		return (static_cast<uint32>(Translated) << 4) | (static_cast<uint32>(Rotated) << 2) | static_cast<uint32>(Scaled);
	}

	// Compose's one joint as a run; its pose is its one transform, at Bone 0.
	struct FOneJoint
	{
		rl5::Slot Base;
		int32 Bone;
	};

	// Joints, every one written Written.
	template <typename FJoint, typename FPose>
	static FORCEINLINE void ComposeRun(TConstArrayView<FJoint> Joints, uint16 Written, const float* Neutral, const float* Delta, uint32 LaneStride, FPose& Pose);
	// Compose's arithmetic, the one copy of it, at modes fixed for the run.
	template <EComposed Translated, EComposed Rotated, EComposed Scaled, typename FJoint, typename FPose>
	static FORCEINLINE void ComposeAs(TConstArrayView<FJoint> Joints, uint16 Written, const float* Neutral, const float* Delta, uint32 LaneStride, FPose& Pose);
	// Joints, every one read Read.
	template <typename FJoint, typename FPose>
	static FORCEINLINE void DecomposeRun(TConstArrayView<FJoint> Joints, uint16 Read, const FPose& Pose, const float* Neutral, float* Delta, uint32 LaneStride);
	// Decompose's arithmetic, the one copy of it, at modes fixed for the run.
	template <EComposed Translated, EComposed Rotated, EComposed Scaled, typename FJoint, typename FPose>
	static FORCEINLINE void DecomposeAs(TConstArrayView<FJoint> Joints, uint16 Read, const FPose& Pose, const float* Neutral, float* Delta, uint32 LaneStride);

	// A slot's element of lane 0 in a scalar space's view.
	static int32 Address(int32 Slot, uint32 LaneStride)
	{
		return static_cast<int32>(rl5::address(static_cast<rl5::Slot>(Slot), 0, LaneStride));
	}

	template <typename CurveType>
	static void ReadCurves(const CurveType& Curve, const FIndexedCurve& Mapped, TArrayView<float> Values, uint32 LaneStride, ERL5ControlRange Range)
	{
		UE::Anim::FNamedValueArrayUtils::Union(Curve, Mapped,
			[Values, LaneStride, Range](const UE::Anim::FCurveElement& Element, const UE::Anim::FCurveElementIndexed& Input, UE::Anim::ENamedValueUnionFlags Flags)
			{
				if (Input.Index != INDEX_NONE)
				{
					Values[Address(Input.Index, LaneStride)] = Range == ERL5ControlRange::Clamped ? FMath::Clamp(Element.Value, 0.0f, 1.0f) : Element.Value;
				}
			});
	}

	// Curve to Control slot, one per raw control no step writes: the curves ReadControls reads.
	FIndexedCurve ControlCurves;
	// Curve to Mask slot, one per mesh region.
	FIndexedCurve MaskCurves;
	TArray<FRL5LODMapping> LODs;
	uint32 FirstLOD = 0;
	FRL5MeshMappingSummary Summary;
	FRL5SkeletonFrame SkeletonFrame;
};

template <FRL5MeshMapping::EComposed Translated, FRL5MeshMapping::EComposed Rotated, FRL5MeshMapping::EComposed Scaled, typename FJoint, typename FPose>
FORCEINLINE void FRL5MeshMapping::ComposeAs(TConstArrayView<FJoint> Joints, uint16 Written, const float* Neutral, const float* Delta, uint32 LaneStride, FPose& Pose)
{
	const EComposed TranslationMode = Translated == EComposed::AsWritten ? ModeOf(Written, FRL5JointMapping::Translation) : Translated;
	const EComposed RotationMode = Rotated == EComposed::AsWritten ? RotationModeOf(Written) : Rotated;
	const EComposed ScaleMode = Scaled == EComposed::AsWritten ? ModeOf(Written, FRL5JointMapping::Scale) : Scaled;
	// All ones where Written names the attribute.
	const auto Element = [Written](int32 Attribute) { return uint64{0} - static_cast<uint64>((Written >> Attribute) & 1u); };
	for (const FJoint& Joint : Joints)
	{
		const rl5::Slot Base = Joint.Base;
		FTransform& InOutTransform = Pose[Joint.Bone];
		// Base + 9 is a slot, so no attribute's slot wraps: attribute a's element of lane 0 is LaneStride * a past Base's.
		const float* const DeltaAtBase = Delta + Address(Base, LaneStride);
		const auto N = [Neutral, Base](int32 Attribute) { return Neutral[Base + Attribute]; };
		const auto D = [DeltaAtBase, LaneStride](int32 Attribute) { return DeltaAtBase[static_cast<uint32>(Attribute) * LaneStride]; };

		if (RotationMode == EComposed::Whole)
		{
			const FQuat Composed = FQuat(N(3), N(4), N(5), N(6)) * FQuat(D(3), D(4), D(5), D(6));
			InOutTransform.SetRotationRegister(VectorLoadAligned(&Composed));
		}
		// A component written whole is stored straight from its composition: a register the select also reads is kept in
		// memory by some compilers, written element by element and loaded back whole, a stall at every store.
		if (TranslationMode == EComposed::Whole)
		{
			InOutTransform.SetTranslationRegister(MakeVectorRegisterDouble(static_cast<double>(N(0) + D(0)), static_cast<double>(N(1) + D(1)), static_cast<double>(N(2) + D(2)), 0.0));
		}
		else if (TranslationMode == EComposed::InPart)
		{
			InOutTransform.SetTranslationRegister(VectorSelect(MakeVectorRegisterDoubleMask(Element(0), Element(1), Element(2), ~uint64{0}),
				MakeVectorRegisterDouble(static_cast<double>(N(0) + D(0)), static_cast<double>(N(1) + D(1)), static_cast<double>(N(2) + D(2)), 0.0), InOutTransform.GetTranslationRegister()));
		}
		if (ScaleMode == EComposed::Whole)
		{
			InOutTransform.SetScale3DRegister(MakeVectorRegisterDouble(static_cast<double>(N(7) + D(7)), static_cast<double>(N(8) + D(8)), static_cast<double>(N(9) + D(9)), 0.0));
		}
		else if (ScaleMode == EComposed::InPart)
		{
			InOutTransform.SetScale3DRegister(VectorSelect(MakeVectorRegisterDoubleMask(Element(7), Element(8), Element(9), ~uint64{0}),
				MakeVectorRegisterDouble(static_cast<double>(N(7) + D(7)), static_cast<double>(N(8) + D(8)), static_cast<double>(N(9) + D(9)), 0.0), InOutTransform.GetScale3DRegister()));
		}
		InOutTransform.DiagnosticCheckNaN_All();
	}
}

template <typename FJoint, typename FPose>
FORCEINLINE void FRL5MeshMapping::ComposeRun(TConstArrayView<FJoint> Joints, uint16 Written, const float* Neutral, const float* Delta, uint32 LaneStride, FPose& Pose)
{
	// The classes the node's log counts apart - every attribute, translation and rotation, rotation alone - have their own
	// body; any other run, one with a component written in part among them, decides its components in the general one.
	switch (ModesKey(ModeOf(Written, FRL5JointMapping::Translation), RotationModeOf(Written), ModeOf(Written, FRL5JointMapping::Scale)))
	{
	case ModesKey(EComposed::Whole, EComposed::Whole, EComposed::Whole):
		ComposeAs<EComposed::Whole, EComposed::Whole, EComposed::Whole>(Joints, Written, Neutral, Delta, LaneStride, Pose);
		break;
	case ModesKey(EComposed::Whole, EComposed::Whole, EComposed::None):
		ComposeAs<EComposed::Whole, EComposed::Whole, EComposed::None>(Joints, Written, Neutral, Delta, LaneStride, Pose);
		break;
	case ModesKey(EComposed::None, EComposed::Whole, EComposed::None):
		ComposeAs<EComposed::None, EComposed::Whole, EComposed::None>(Joints, Written, Neutral, Delta, LaneStride, Pose);
		break;
	default:
		ComposeAs<EComposed::AsWritten, EComposed::AsWritten, EComposed::AsWritten>(Joints, Written, Neutral, Delta, LaneStride, Pose);
		break;
	}
}

template <typename FJoint, typename FPose>
FORCEINLINE void FRL5MeshMapping::ComposeRuns(TConstArrayView<FJoint> Joints, TConstArrayView<int32> RunEnds, const float* Neutral, const float* Delta, uint32 LaneStride, FPose& Pose)
{
	int32 Begin = 0;
	for (const int32 End : RunEnds)
	{
		const TConstArrayView<FJoint> Run = Joints.Slice(Begin, End - Begin);
		ComposeRun(Run, Run[0].Attributes, Neutral, Delta, LaneStride, Pose);
		Begin = End;
	}
}

template <typename FJoint>
void FRL5MeshMapping::CacheRunEnds(TConstArrayView<FJoint> Joints, TArray<int32>& RunEnds)
{
	RunEnds.Reset();
	for (int32 Index = 1; Index <= Joints.Num(); ++Index)
	{
		if (Index == Joints.Num() || Joints[Index].Attributes != Joints[Index - 1].Attributes)
		{
			RunEnds.Add(Index);
		}
	}
}

FORCEINLINE void FRL5MeshMapping::Compose(rl5::Slot Base, uint16 Written, const float* Neutral, const float* Delta, uint32 LaneStride, FTransform& InOutTransform)
{
	const FOneJoint Joint{Base, 0};
	TArrayView<FTransform> Pose(&InOutTransform, 1);
	ComposeRun(MakeConstArrayView(&Joint, 1), Written, Neutral, Delta, LaneStride, Pose);
}

template <FRL5MeshMapping::EComposed Translated, FRL5MeshMapping::EComposed Rotated, FRL5MeshMapping::EComposed Scaled, typename FJoint, typename FPose>
FORCEINLINE void FRL5MeshMapping::DecomposeAs(TConstArrayView<FJoint> Joints, uint16 Read, const FPose& Pose, const float* Neutral, float* Delta, uint32 LaneStride)
{
	const EComposed TranslationMode = Translated == EComposed::AsWritten ? ModeOf(Read, FRL5JointMapping::Translation) : Translated;
	const EComposed RotationMode = Rotated == EComposed::AsWritten ? RotationModeOf(Read) : Rotated;
	const EComposed ScaleMode = Scaled == EComposed::AsWritten ? ModeOf(Read, FRL5JointMapping::Scale) : Scaled;
	for (const FJoint& Joint : Joints)
	{
		const rl5::Slot Base = Joint.Base;
		const FTransform& Transform = Pose[Joint.Bone];
		const auto N = [Neutral, Base](int32 Attribute) { return Neutral[Base + Attribute]; };
		const auto D = [Delta, Base, LaneStride](int32 Attribute) -> float& { return Delta[Address(Base + Attribute, LaneStride)]; };
		const FVector Translation = Transform.GetTranslation();
		const FVector Scale = Transform.GetScale3D();
		for (int32 Axis = 0; Axis < 3; ++Axis)
		{
			if (TranslationMode == EComposed::Whole || (TranslationMode == EComposed::InPart && (Read & (1 << Axis)) != 0))
			{
				D(Axis) = static_cast<float>(Translation[Axis] - N(Axis));
			}
			const int32 ScaleAttribute = FRL5JointMapping::FirstScaleAttribute + Axis;
			if (ScaleMode == EComposed::Whole || (ScaleMode == EComposed::InPart && (Read & (1 << ScaleAttribute)) != 0))
			{
				D(ScaleAttribute) = static_cast<float>(Scale[Axis] - N(ScaleAttribute));
			}
		}
		if (RotationMode == EComposed::Whole)
		{
			const FQuat Rotation = FQuat(N(3), N(4), N(5), N(6)).Inverse() * Transform.GetRotation();
			D(3) = static_cast<float>(Rotation.X);
			D(4) = static_cast<float>(Rotation.Y);
			D(5) = static_cast<float>(Rotation.Z);
			D(6) = static_cast<float>(Rotation.W);
		}
	}
}

template <typename FJoint, typename FPose>
FORCEINLINE void FRL5MeshMapping::DecomposeRun(TConstArrayView<FJoint> Joints, uint16 Read, const FPose& Pose, const float* Neutral, float* Delta, uint32 LaneStride)
{
	switch (ModesKey(ModeOf(Read, FRL5JointMapping::Translation), RotationModeOf(Read), ModeOf(Read, FRL5JointMapping::Scale)))
	{
	case ModesKey(EComposed::Whole, EComposed::Whole, EComposed::Whole):
		DecomposeAs<EComposed::Whole, EComposed::Whole, EComposed::Whole>(Joints, Read, Pose, Neutral, Delta, LaneStride);
		break;
	case ModesKey(EComposed::Whole, EComposed::Whole, EComposed::None):
		DecomposeAs<EComposed::Whole, EComposed::Whole, EComposed::None>(Joints, Read, Pose, Neutral, Delta, LaneStride);
		break;
	case ModesKey(EComposed::None, EComposed::Whole, EComposed::None):
		DecomposeAs<EComposed::None, EComposed::Whole, EComposed::None>(Joints, Read, Pose, Neutral, Delta, LaneStride);
		break;
	default:
		DecomposeAs<EComposed::AsWritten, EComposed::AsWritten, EComposed::AsWritten>(Joints, Read, Pose, Neutral, Delta, LaneStride);
		break;
	}
}

template <typename FJoint, typename FPose>
FORCEINLINE void FRL5MeshMapping::DecomposeRuns(TConstArrayView<FJoint> Joints, TConstArrayView<int32> RunEnds, const FPose& Pose, const float* Neutral, float* Delta, uint32 LaneStride)
{
	int32 Begin = 0;
	for (const int32 End : RunEnds)
	{
		const TConstArrayView<FJoint> Run = Joints.Slice(Begin, End - Begin);
		DecomposeRun(Run, Run[0].Attributes, Pose, Neutral, Delta, LaneStride);
		Begin = End;
	}
}

inline void FRL5MeshMapping::Decompose(rl5::Slot Base, uint16 Read, const FTransform& Transform, const float* Neutral, float* Delta, uint32 LaneStride)
{
	const FOneJoint Joint{Base, 0};
	const TConstArrayView<FTransform> Pose(&Transform, 1);
	DecomposeRun(MakeConstArrayView(&Joint, 1), Read, Pose, Neutral, Delta, LaneStride);
}
