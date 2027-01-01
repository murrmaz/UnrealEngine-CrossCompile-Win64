// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RL5MeshMapping.h"

#include "Animation/Skeleton.h"
#include "Containers/BitArray.h"
#include "Containers/StringConv.h"
#include "DNA3AssetUserData.h"
#include "DNA3Image.h"
#include "DNA3Module.h"
#include "Engine/SkeletalMesh.h"
#include "Misc/AssertionMacros.h"
#include "Misc/StringBuilder.h"
#include "ReferenceSkeleton.h"
#include "RL5MeshNames.h"
#include "RL5Module.h"
#include "RL5RigLogic.h"
#include "SkeletalMeshEngineData.h"

#include <dna3/DNA.h>
#include <dna3/Fragment.h>
#include <dna3/LODSets.h>
#include <dna3/Views.h>
#include <dna3/types/Objects.h>
#include <dna3/views/Descriptor.h>
#include <dna3algo/Characterization.h>
#include <dna3algo/Objects.h>
#include <riglogic5/riglogic/EvaluationPlan.h>
#include <riglogic5/riglogic/RigLogic.h>

#include <type_traits>

namespace UE::RL5Module::Private
{
	class FObjectCollector final : public dna3algo::ObjectEnumerator
	{
	public:
		bool visit(n2io::PersistentId Id, const dna3algo::ObjectSlot&) override
		{
			Ids.Add(Id);
			return true;
		}

		TArray<n2io::PersistentId> Ids;
	};

	// A name as one unit's name column holds it, UTF-8. Empty for a slot past its column and for a name of NAME_SIZE bytes
	// or more, which no FName holds. It points into the image: it is a local of FRL5RigNames::Read alone, whose caller
	// holds the locked image the whole read, and FRL5RigNames keeps ids and FNames, never a text.
	struct FNameText
	{
		const char* Data = nullptr;
		int32 Length = 0;
	};

	// Reads every defined object of one type into Ids, its name text at the table position the walk reports into Texts, and
	// keeps that position. The walk hands a unit's objects together: the name column is asked once a (fragment, unit)
	// whose table defines an object.
	template <typename NamesOfType>
	class TNamedObjects final : public dna3algo::ObjectEnumerator
	{
	public:
		// NamesOf answers the name column of the type's table in one unit of a fragment.
		TNamedObjects(const dna3::DNA& DNA, n2io::ObjectType Type, NamesOfType InNamesOf, TArray<n2io::PersistentId>& OutIds, FRL5RigNames::FReadCounts& InCounts)
			: Ids(OutIds)
			, NamesOf(InNamesOf)
			, Counts(InCounts)
		{
			for (const dna3::Fragment* Each : DNA.fragments())
			{
				Fragment = Each;
				Column.Reset();
				dna3algo::definedObjects(*Each, Type, this);
			}
		}

		bool visit(n2io::PersistentId Id, const dna3algo::ObjectSlot& At) override
		{
			const uint32 Unit = static_cast<uint32>(At.unit);
			if (!Column.IsSet() || Unit != ColumnUnit)
			{
				Column.Emplace(NamesOf(*Fragment, Unit));
				ColumnUnit = Unit;
				++Counts.NumNameColumns;
			}
			FNameText Name;
			if (At.slot < Column->length())
			{
				const auto Text = (*Column)[At.slot];
				if (Text.length() < static_cast<n2io::LengthType>(NAME_SIZE))
				{
					Name = FNameText{Text.data(), static_cast<int32>(Text.length())};
				}
			}
			Ids.Add(Id);
			Texts.Add(Name);
			Fragments.Add(Fragment);
			Slots.Add(At);
			return true;
		}

		TArray<FNameText> Texts;
		TArray<const dna3::Fragment*> Fragments;
		TArray<dna3algo::ObjectSlot> Slots;

	private:
		TArray<n2io::PersistentId>& Ids;
		NamesOfType NamesOf;
		FRL5RigNames::FReadCounts& Counts;
		const dna3::Fragment* Fragment = nullptr;
		TOptional<std::invoke_result_t<NamesOfType&, const dna3::Fragment&, uint32>> Column;
		uint32 ColumnUnit = 0;
	};

	// The name texts of one type's objects by id, sorted once: an id defined twice answers its first definition in the
	// tables' order.
	class FTextsById
	{
	public:
		FTextsById(TConstArrayView<n2io::PersistentId> InIds, TConstArrayView<FNameText> InTexts)
			: Ids(InIds)
			, Texts(InTexts)
		{
			Order.Reserve(Ids.Num());
			for (int32 Index = 0; Index < Ids.Num(); ++Index)
			{
				Order.Add(Index);
			}
			Order.Sort([this](int32 A, int32 B) { return Precedes(Ids[A], Ids[B]) || (Ids[A] == Ids[B] && A < B); });
		}

		// Empty for an id the type does not define.
		FNameText TextOf(n2io::PersistentId Id) const
		{
			int32 First = 0;
			int32 End = Order.Num();
			while (First < End)
			{
				const int32 Middle = First + (End - First) / 2;
				if (Precedes(Ids[Order[Middle]], Id))
				{
					First = Middle + 1;
				}
				else
				{
					End = Middle;
				}
			}
			return First < Order.Num() && Ids[Order[First]] == Id ? Texts[Order[First]] : FNameText();
		}

	private:
		TConstArrayView<n2io::PersistentId> Ids;
		TConstArrayView<FNameText> Texts;
		TArray<int32> Order;
	};

	// Text's characters appended to Builder, decoded by the conversion a name's FString was made with.
	void AppendNameText(FStringBuilderBase& Builder, FNameText Text)
	{
		if (Text.Length > 0)
		{
			const FUTF8ToTCHAR Converted(Text.Data, Text.Length);
			Builder << FStringView(Converted.Get(), Converted.Length());
		}
	}

	// None for an empty text and for one an FName cannot hold; the FName reads the text to its first NUL.
	static FName ToName(FStringBuilderBase& Text)
	{
		return (Text.Len() == 0 || Text.Len() >= NAME_SIZE) ? FName() : FName(Text.ToString());
	}

	// The curve of a rig name "<object>.<attribute>", "<object>_<attribute>" split at the first '.'; None for a name of
	// another form.
	static FName CurveName(FNameText RigName)
	{
		TStringBuilder<NAME_SIZE> Text;
		AppendNameText(Text, RigName);
		int32 Dot = INDEX_NONE;
		// The '.' is looked for over the whole text, past a NUL inside it.
		if (!FStringView(Text.GetData(), Text.Len()).FindChar(TEXT('.'), Dot))
		{
			return NAME_None;
		}
		Text.GetData()[Dot] = TEXT('_');
		return ToName(Text);
	}

	// The slots one LOD's Compute steps write, by space, and the Transform slots they read.
	struct FLODSlots
	{
		TBitArray<> WrittenTransforms;
		TBitArray<> ReadTransforms;
		TBitArray<> WrittenBlendShapes;
		TBitArray<> WrittenAnimatedMaps;
	};

	// Every LOD's plan walked once: the Control and Transform slots a step of any LOD writes, and FLODSlots of each LOD
	// from FirstLOD on (by LOD; empty below it). Each array is as long as its space's number of slots: a slot past it is left out.
	class FPlanSlots
	{
	public:
		FPlanSlots(const rl5::EvaluationPlan& Plan, uint32 NumLODs, uint32 FirstLOD, int32 NumControlSlots, int32 NumTransformSlots, int32 NumBlendShapeSlots, int32 NumAnimatedMapSlots)
			: OwnedControls(false, NumControlSlots)
			, OwnedTransforms(false, NumTransformSlots)
		{
			LODs.SetNum(static_cast<int32>(NumLODs));
			for (uint32 LOD = 0; LOD < NumLODs; ++LOD)
			{
				FLODSlots* Kept = nullptr;
				if (LOD >= FirstLOD)
				{
					Kept = &LODs[static_cast<int32>(LOD)];
					Kept->WrittenTransforms.Init(false, NumTransformSlots);
					Kept->ReadTransforms.Init(false, NumTransformSlots);
					Kept->WrittenBlendShapes.Init(false, NumBlendShapeSlots);
					Kept->WrittenAnimatedMaps.Init(false, NumAnimatedMapSlots);
				}
				Walk(Plan, LOD, Kept);
			}
		}

		TBitArray<> OwnedControls;
		TBitArray<> OwnedTransforms;
		TArray<FLODSlots> LODs;
		uint32 NumWalks = 0;

	private:
		// Kept null: a LOD below FirstLOD, whose writes are owned and nothing else.
		void Walk(const rl5::EvaluationPlan& Plan, uint32 LOD, FLODSlots* Kept)
		{
			++NumWalks;
			const auto Mark = [](TBitArray<>& Bits, const rl5::PortView& Port)
			{
				const int32 NumSlots = Bits.Num();
				for (const rl5::Slot Slot : Port.slots)
				{
					if (Slot < NumSlots)
					{
						Bits[Slot] = true;
					}
				}
			};
			const rl5::StepList Steps = Plan.steps(LOD);
			for (std::size_t StepIndex = 0; StepIndex < Steps.length(); ++StepIndex)
			{
				const rl5::Step Step = Steps[StepIndex];
				if (Step.type != rl5::StepType::Compute)
				{
					continue;
				}
				for (std::size_t PortIndex = 0; PortIndex < Step.writes.length(); ++PortIndex)
				{
					const rl5::PortView Port = Step.writes[PortIndex];
					switch (Port.addressSpace)
					{
					case rl5::AddressSpace::Control:
						Mark(OwnedControls, Port);
						break;
					case rl5::AddressSpace::Transform:
						Mark(OwnedTransforms, Port);
						if (Kept != nullptr)
						{
							Mark(Kept->WrittenTransforms, Port);
						}
						break;
					case rl5::AddressSpace::BlendShapeWeight:
						if (Kept != nullptr)
						{
							Mark(Kept->WrittenBlendShapes, Port);
						}
						break;
					case rl5::AddressSpace::AnimatedMap:
						if (Kept != nullptr)
						{
							Mark(Kept->WrittenAnimatedMaps, Port);
						}
						break;
					default:
						break;
					}
				}
				if (Kept == nullptr)
				{
					continue;
				}
				for (std::size_t PortIndex = 0; PortIndex < Step.reads.length(); ++PortIndex)
				{
					const rl5::PortView Port = Step.reads[PortIndex];
					if (Port.addressSpace == rl5::AddressSpace::Transform)
					{
						Mark(Kept->ReadTransforms, Port);
					}
				}
			}
		}
	};

	// An object's slot in a space where an object holds one; kInvalidSlot for an object the rig does not hold.
	static rl5::Slot SlotOf(const rl5::RigLogic& Rig, rl5::Binding* Binding, rl5::AddressSpace AddressSpace, n2io::PersistentId Object, int32 NumSlots)
	{
		if (!Rig.bind(Binding, AddressSpace, rl5::ConstArrayView<n2io::PersistentId>(&Object, 1)) || Binding->slots().size() != 1 || Binding->slots()[0] >= NumSlots)
		{
			return rl5::kInvalidSlot;
		}
		return Binding->slots()[0];
	}

	struct FMorphTargetSlot
	{
		// The mesh's place among the pairs' meshes.
		int32 Mesh;
		FName Curve;
		rl5::Slot Slot;
	};

	struct FCurveSlot
	{
		FName Curve;
		rl5::Slot Slot;
	};

	// A first sort inside a worker's Union would mutate the shared array under its other readers. The array's own sort is
	// protected; RemoveByPredicate, its public call that sorts first, removes nothing here.
	template <typename FNamedValues>
	static void SortElements(FNamedValues& Values)
	{
		UE::Anim::FNamedValueArrayUtils::RemoveByPredicate(Values, FNamedValues(),
			[](const typename FNamedValues::ElementType&, const typename FNamedValues::ElementType&) { return true; });
	}
}

// The pairs are read from the chunks the fragment's stated LOD sets give a LOD of its axis or no LOD; a chunk stating
// only LODs past the axis, or for which no set is stated, is not read. A fragment on the rig's axis has its pairs read
// under the rig's number of LODs, a member of a composition under the number it declares; the active meshes of each are read at
// FRL5RigLogic::PairedLODOf of the rig's LOD, none where it pairs none.
FRL5RigNames FRL5RigNames::Read(const FDNA3LockedImage& Locked, uint32 NumLODs, n2io::PersistentId Composition, FReadCounts* Counts)
{
	using namespace UE::RL5Module::Private;

	FRL5RigNames Result;
	FReadCounts ThisRead;
	const dna3::DNA& DNA = Locked.GetDNA();
	const auto FormNames = [&ThisRead](const auto& Defined, FObjects& Objects, auto FormName)
	{
		Objects.Names.Reserve(Defined.Texts.Num());
		for (const FNameText Text : Defined.Texts)
		{
			Objects.Names.Add(FormName(Text));
		}
		ThisRead.NumNamesFormed += static_cast<uint32>(Defined.Texts.Num());
	};
	const auto OwnName = [](FNameText Text)
	{
		TStringBuilder<NAME_SIZE> Name;
		AppendNameText(Name, Text);
		return ToName(Name);
	};
	{
		const TNamedObjects Defined(DNA, dna3::objects::Joint, [](const dna3::Fragment& Fragment, uint32 Unit) { return Fragment.joints(Unit).names(); }, Result.Joints.Ids, ThisRead);
		FormNames(Defined, Result.Joints, OwnName);
		Result.RootJoints.Init(false, Result.Joints.Ids.Num());
		for (int32 Index = 0; Index < Result.Joints.Ids.Num(); ++Index)
		{
			const auto Parents = Defined.Fragments[Index]->joints(static_cast<uint32>(Defined.Slots[Index].unit)).parentIds();
			const n2io::LengthType Entry = Defined.Slots[Index].slot;
			// A parent column shorter than its key is a layout the unit layout gate refuses.
			Result.RootJoints[Index] = Entry >= Parents.length() || Parents[Entry] == Result.Joints.Ids[Index];
		}
	}
	TArray<n2io::PersistentId> MeshIds;
	TArray<n2io::PersistentId> ChannelIds;
	const TNamedObjects Meshes(DNA, dna3::objects::Mesh, [](const dna3::Fragment& Fragment, uint32 Unit) { return Fragment.meshes(Unit).names(); }, MeshIds, ThisRead);
	const TNamedObjects Channels(DNA, dna3::objects::BlendShapeChannel, [](const dna3::Fragment& Fragment, uint32 Unit) { return Fragment.blendShapeChannels(Unit).names(); }, ChannelIds, ThisRead);
	{
		const TNamedObjects AnimatedMaps(DNA, dna3::objects::AnimatedMap, [](const dna3::Fragment& Fragment, uint32 Unit) { return Fragment.animatedMaps(Unit).names(); }, Result.AnimatedMaps.Ids, ThisRead);
		FormNames(AnimatedMaps, Result.AnimatedMaps, CurveName);
	}
	{
		const TNamedObjects RawControls(DNA, dna3::objects::RawControl, [](const dna3::Fragment& Fragment, uint32 Unit) { return Fragment.rawControls(Unit).names(); }, Result.RawControls.Ids, ThisRead);
		FormNames(RawControls, Result.RawControls, CurveName);
	}
	{
		const TNamedObjects MeshRegions(DNA, dna3::objects::MeshRegion, [](const dna3::Fragment& Fragment, uint32 Unit) { return Fragment.meshRegions(Unit).names(); }, Result.MeshRegions.Ids, ThisRead);
		FormNames(MeshRegions, Result.MeshRegions, [](FNameText Text)
		{
			TStringBuilder<NAME_SIZE> Name;
			Name << TEXT("CTRL_ML_");
			const int32 PrefixLength = Name.Len();
			AppendNameText(Name, Text);
			return Name.Len() == PrefixLength ? FName() : ToName(Name);
		});
	}

	const auto ForEachPairsUnit = [&DNA, NumLODs, Composition](auto&& Visit)
	{
		for (const dna3::Fragment* Fragment : DNA.fragments())
		{
			const uint32 NumOwnLODs = UE::DNA3Module::IsOnTheRigsAxis(Composition, *Fragment) ? NumLODs : static_cast<uint32>(Fragment->descriptor().numLODs());
			const dna3::LODSets Sets(Fragment->descriptor());
			const uint32 NumUnits = FMath::Min(Fragment->unitIdSpan(), static_cast<uint32>(Sets.numChunks()));
			for (uint32 Unit = 0; Unit < NumUnits; ++Unit)
			{
				// A span's first LOD is never a gap's. A chunk whose set cannot be read states no LOD: passed by.
				dna3::LODSet Set{};
				if (!Sets.setOf(Unit, &Set) || (Set.span.first <= Set.span.last && Set.span.first >= NumOwnLODs))
				{
					continue;
				}
				Visit(Fragment->meshBlendShapeChannelMappings(Unit).mappings());
			}
		}
	};
	int32 NumPairs = 0;
	ForEachPairsUnit([&NumPairs](const auto& Pairs) { NumPairs += static_cast<int32>(Pairs.length()); });
	Result.MeshChannels.Reserve(NumPairs);
	const FTextsById MeshTexts(MeshIds, Meshes.Texts);
	const FTextsById ChannelTexts(ChannelIds, Channels.Texts);
	TStringBuilder<NAME_SIZE> MorphTarget;
	ForEachPairsUnit([&Result, &ThisRead, &MeshTexts, &ChannelTexts, &MorphTarget](const auto& Pairs)
	{
		for (n2io::LengthType Index = 0; Index < Pairs.length(); ++Index)
		{
			const dna3::MeshBlendShapeChannelMapping Pair = Pairs[Index];
			MorphTarget.Reset();
			AppendNameText(MorphTarget, MeshTexts.TextOf(Pair.meshId));
			MorphTarget << TEXT("__");
			AppendNameText(MorphTarget, ChannelTexts.TextOf(Pair.blendShapeChannelId));
			Result.MeshChannels.Add({Pair.meshId, Pair.blendShapeChannelId, ToName(MorphTarget)});
		}
		ThisRead.NumNamesFormed += static_cast<uint32>(Pairs.length());
	});
	if (Counts != nullptr)
	{
		Counts->NumNameColumns += ThisRead.NumNameColumns;
		Counts->NumNamesFormed += ThisRead.NumNamesFormed;
	}

	const TArray<uint32> MemberAssetIds = UE::DNA3Module::GetCompositionAssetIds(Locked, Composition);
	Result.ActiveMeshes.SetNum(static_cast<int32>(NumLODs));
	for (uint32 LOD = 0; LOD < NumLODs; ++LOD)
	{
		FObjectCollector Active;
		for (const dna3::Fragment* Fragment : DNA.fragments())
		{
			const uint32 PairedLOD = FRL5RigLogic::PairedLODOf(DNA, Composition, MemberAssetIds, *Fragment, LOD);
			if (PairedLOD == MAX_uint32)
			{
				continue;
			}
			dna3algo::activeObjects(*Fragment, dna3::objects::Mesh, PairedLOD, &Active);
		}
		Result.ActiveMeshes[static_cast<int32>(LOD)] = MoveTemp(Active.Ids);
	}
	return Result;
}

const UDNA3AssetUserData* FRL5MeshCapture::UserDataOf(const USkeletalMesh& Mesh)
{
	if (const TArray<UAssetUserData*>* UserData = Mesh.GetAssetUserDataArray())
	{
		for (const UAssetUserData* Each : *UserData)
		{
			if (const UDNA3AssetUserData* DNA3 = Cast<const UDNA3AssetUserData>(Each))
			{
				return DNA3;
			}
		}
	}
	return nullptr;
}

TSharedRef<const FRL5MeshCapture> FRL5MeshCapture::Read(const USkeletalMesh& Mesh)
{
	TSharedRef<FRL5MeshCapture> Result = MakeShared<FRL5MeshCapture>();
	const USkeleton* Skeleton = Mesh.GetPartial<FSkeletalMeshEngineData>().GetSkeleton();
	Result->SkeletonGuid = Skeleton != nullptr ? Skeleton->GetGuid() : FGuid();
	const FReferenceSkeleton& RefSkeleton = Mesh.GetRefSkeleton();
	const TArray<FTransform>& ReferencePose = RefSkeleton.GetRefBonePose();
	const int32 NumBones = RefSkeleton.GetNum();
	Result->BoneNames.Reserve(NumBones);
	Result->BoneParents.Reserve(NumBones);
	Result->ReferenceRotations.Reserve(NumBones);
	Result->BoneIndices.Reserve(NumBones);
	for (int32 Bone = 0; Bone < NumBones; ++Bone)
	{
		const FName Name = RefSkeleton.GetBoneName(Bone);
		const FQuat Rotation = ReferencePose.IsValidIndex(Bone) ? ReferencePose[Bone].GetRotation() : FQuat::Identity;
		Result->BoneNames.Add(Name);
		Result->BoneParents.Add(RefSkeleton.GetParentIndex(Bone));
		Result->ReferenceRotations.Add(Rotation);
		// As FReferenceSkeleton::FindBoneIndex answers: no bone for None, the last bone of a name.
		if (!Name.IsNone())
		{
			Result->BoneIndices.Add(Name, Bone);
		}
	}
	Result->MorphTargets = Mesh.GetMorphTargetNames();
	Result->MorphTargetIndices = Mesh.GetMorphTargetIndexMap();
	if (const UDNA3AssetUserData* UserData = UserDataOf(Mesh))
	{
		Result->CookedNames = UserData->GetCookedMeshData();
	}
	Result->NameHash = NameHashOf(Mesh);
	Result->ReferenceRotationHash = ReferenceRotationHashOf(Mesh);
	return Result;
}

bool FRL5MeshCapture::IsCurrent(const USkeletalMesh& Mesh, ERL5NameCheck NameCheck) const
{
	const USkeleton* Skeleton = Mesh.GetPartial<FSkeletalMeshEngineData>().GetSkeleton();
	return SkeletonGuid == (Skeleton != nullptr ? Skeleton->GetGuid() : FGuid())
		&& BoneNames.Num() == Mesh.GetRefSkeleton().GetNum()
		&& MorphTargets.Num() == Mesh.GetMorphTargetNames().Num()
		&& (NameCheck == ERL5NameCheck::Skip || (NameHash == NameHashOf(Mesh) && ReferenceRotationHash == ReferenceRotationHashOf(Mesh)));
}

bool FRL5MeshCapture::IsBoneLayoutCurrent(const FReferenceSkeleton& RefSkeleton) const
{
	const int32 NumBones = RefSkeleton.GetNum();
	if (BoneNames.Num() != NumBones)
	{
		return false;
	}
	for (int32 Bone = 0; Bone < NumBones; ++Bone)
	{
		if (BoneNames[Bone] != RefSkeleton.GetBoneName(Bone))
		{
			return false;
		}
	}
	return true;
}

bool FRL5MeshCapture::IsRecordCurrent(const UDNA3AssetUserData* UserData) const
{
	// By address, copying no pointer: the record CookedNames holds lives as long as this capture, so no other record is
	// made at its address while it is compared.
	return UserData != nullptr ? CookedNames == UserData->GetCookedMeshData() : !CookedNames.IsValid();
}

// Every slot held is below the rig's slot count of its space. Each LOD's steps are read from Plan, the slots and neutral
// values from Rig, which a reserve assigns ahead of the link; a LOD finer than FirstLOD maps nothing. It reads the rig's
// const face alone, beside the rig's number of the calls made on the game thread. An object is bound once however many
// pairs name it: one bind of many ids refuses them all for one the rig does not hold, naming none.
TSharedRef<const FRL5MeshMapping> FRL5MeshMapping::Create(const FRL5RigLogic& Rig, const rl5::EvaluationPlan& Plan, const FRL5MeshNames& Names, const FRL5MeshCapture& Mesh, FRL5RigLOD FirstLOD, FCreateCounts* Counts)
{
	using namespace UE::RL5Module::Private;

	if (IsInGameThread())
	{
		Rig.ForTestRecord([](auto& Record) { ++Record.NumMappingsCreatedOnTheGameThread; });
	}
	TSharedRef<FRL5MeshMapping> Result = MakeShareable(new FRL5MeshMapping());
	const uint32 NumLODs = static_cast<uint32>(Rig.GetLibraryRig().lods().length());
	// Names are read under the rig's number of LODs: fewer is a caller's defect, behind which the mapping maps nothing.
	if (!ensureMsgf(static_cast<uint32>(Names.ActiveMeshes.Num()) >= NumLODs, TEXT("a RigLogic 5 mesh mapping was handed the names of %d LODs for a rig of %u"), Names.ActiveMeshes.Num(), NumLODs))
	{
		Result->LODs.SetNum(static_cast<int32>(NumLODs));
		return Result;
	}

	const rl5::RigLogic& LibraryRig = Rig.GetLibraryRig();
	const rl5::Stats Stats = Rig.GetStats();
	const int32 NumControlSlots = static_cast<int32>(Stats.numControlSlots);
	const int32 NumTransformSlots = FMath::Min(static_cast<int32>(Stats.numTransformSlots), Rig.GetValues(rl5::AddressSpace::Transform).Num());
	const int32 NumBlendShapeSlots = static_cast<int32>(Stats.numBlendShapeWeightSlots);
	const int32 NumAnimatedMapSlots = static_cast<int32>(Stats.numAnimatedMapSlots);
	const int32 NumMaskSlots = static_cast<int32>(Stats.numMaskSlots);
	const pma::ScopedPtr<rl5::Binding> Binding = pma::makeScoped<rl5::Binding>(Rig.MemoryResources->Get(EDNA3MemoryCategory::Scratch));
	FRL5MeshMappingSummary& Summary = Result->Summary;
	uint32 NumBinds = 0;

	TArray<FRL5JointMapping> Joints;
	{
		const TConstArrayView<float> Neutral = Rig.GetValues(rl5::AddressSpace::Transform);
		Summary.Joints = Names.Defined.Joints;
		TArray<double> Angles;
		int32 NumUnheldJoints = 0;
		for (const FRL5MeshNames::FJoint& Each : Names.Joints)
		{
			const n2io::PersistentId Id = Each.Id;
			const n2io::PersistentId Ids[FRL5JointMapping::NumAttributes] = {Id, Id, Id, Id, Id, Id, Id, Id, Id, Id};
			const int32 Bone = Each.Bone;
			++NumBinds;
			if (!LibraryRig.bind(Binding.get(), rl5::AddressSpace::Transform, rl5::ConstArrayView<n2io::PersistentId>(Ids, FRL5JointMapping::NumAttributes), rl5::ConstArrayView<rl5::JointAttribute>(UE::RL5Module::JointAttributes, FRL5JointMapping::NumAttributes))
				|| Binding->slots().size() != FRL5JointMapping::NumAttributes)
			{
				continue;
			}
			FRL5JointMapping Joint;
			Joint.Bone = FMeshPoseBoneIndex(Bone);
			Joint.Base = Binding->slots()[0];
			// A joint whose span is not the attributes from Base on, or runs past the values, is no joint Compose may read.
			bool bHeld = static_cast<int32>(Joint.Base) + FRL5JointMapping::NumAttributes <= NumTransformSlots;
			for (int32 Attribute = 1; Attribute < FRL5JointMapping::NumAttributes; ++Attribute)
			{
				bHeld = bHeld && static_cast<int32>(Binding->slots()[Attribute]) == static_cast<int32>(Joint.Base) + Attribute;
			}
			if (!bHeld)
			{
				++NumUnheldJoints;
				continue;
			}
			Joints.Add(Joint);
			if (!Each.bRoot && Mesh.BoneParents[Bone] != INDEX_NONE)
			{
				// The neutral as Compose and Decompose read it.
				const float* const N = Neutral.GetData() + Joint.Base;
				const FQuat NeutralRotation = FQuat(N[3], N[4], N[5], N[6]).GetNormalized();
				const FQuat ReferenceRotation = Mesh.ReferenceRotations[Bone].GetNormalized();
				Angles.Add(FMath::RadiansToDegrees(2.0 * FMath::Acos(FMath::Abs(NeutralRotation | ReferenceRotation))));
			}
		}
		Summary.MappedJoints = Joints.Num();
		// The library lays a bound joint's attributes out from its first slot; a rig that does not is a defect, said once a
		// mapping (Create runs on any thread: a log, no ensure).
		if (NumUnheldJoints != 0)
		{
			UE_LOGF(LogRL5, Warning, "mesh mapping: %d joint(s) bound with their attributes not laid out from their first Transform slot on, or past the rig's Transform values, drive no bone",
				NumUnheldJoints);
		}
		Angles.Sort();
		Result->SkeletonFrame.NumComparedJoints = Angles.Num();
		Result->SkeletonFrame.ReferenceAngle = Angles.Num() != 0 ? Angles[(Angles.Num() - 1) / 2] : 0.0;
	}

	TArray<FMorphTargetSlot> MorphTargets;
	{
		const TArray<FRL5MeshNames::FMorphTarget>& Pairs = Names.MorphTargets;
		// By Pairs' index: the slot of the pair's channel, bound once a channel, the pairs taken by channel.
		TArray<rl5::Slot> ChannelSlots;
		{
			TArray<int32> ByChannel;
			ByChannel.Reserve(Pairs.Num());
			for (int32 Index = 0; Index < Pairs.Num(); ++Index)
			{
				ByChannel.Add(Index);
			}
			ByChannel.Sort([&Pairs](int32 A, int32 B) { return Precedes(Pairs[A].Channel, Pairs[B].Channel); });
			ChannelSlots.SetNumUninitialized(Pairs.Num());
			for (int32 At = 0; At < ByChannel.Num(); ++At)
			{
				const int32 Index = ByChannel[At];
				if (At != 0 && Pairs[ByChannel[At - 1]].Channel == Pairs[Index].Channel)
				{
					ChannelSlots[Index] = ChannelSlots[ByChannel[At - 1]];
					continue;
				}
				++NumBinds;
				ChannelSlots[Index] = SlotOf(LibraryRig, Binding.get(), rl5::AddressSpace::BlendShapeWeight, Pairs[Index].Channel, NumBlendShapeSlots);
			}
		}
		Summary.MorphTargets = Names.Defined.Pairs;
		TSet<FName> Curves;
		for (int32 Index = 0; Index < Pairs.Num(); ++Index)
		{
			const rl5::Slot Slot = ChannelSlots[Index];
			if (Slot == rl5::kInvalidSlot)
			{
				continue;
			}
			const FName Curve = Mesh.MorphTargets[Pairs[Index].MorphTarget];
			Curves.Add(Curve);
			// Every pair of a curve is kept: which one maps it is each LOD's, by its mesh's activity there.
			MorphTargets.Add({Pairs[Index].Mesh, Curve, Slot});
		}
		Summary.MappedMorphTargets = Curves.Num();
	}

	TArray<FCurveSlot> AnimatedMaps;
	{
		Summary.AnimatedMaps = Names.Defined.AnimatedMaps;
		TSet<FName> Curves;
		for (const FRL5MeshNames::FCurve& Each : Names.AnimatedMaps)
		{
			++NumBinds;
			const rl5::Slot Slot = SlotOf(LibraryRig, Binding.get(), rl5::AddressSpace::AnimatedMap, Each.Id, NumAnimatedMapSlots);
			if (Slot != rl5::kInvalidSlot && !Curves.Contains(Each.Curve))
			{
				Curves.Add(Each.Curve);
				AnimatedMaps.Add({Each.Curve, Slot});
			}
		}
		Summary.MappedAnimatedMaps = AnimatedMaps.Num();
	}

	Result->LODs.SetNum(static_cast<int32>(NumLODs));
	Result->FirstLOD = FMath::Min(FirstLOD.Value, NumLODs - 1);
	// A slot a step of any LOD writes is the rig's at every LOD: never an input.
	const FPlanSlots PlanSlots(Plan, NumLODs, Result->FirstLOD, NumControlSlots, NumTransformSlots, NumBlendShapeSlots, NumAnimatedMapSlots);
	const TBitArray<>& OwnedControls = PlanSlots.OwnedControls;
	const TBitArray<>& OwnedTransforms = PlanSlots.OwnedTransforms;
	// A LOD's written curves, each name once (a sorted named-value array holds no name twice), and each one's place in
	// LODCurves by name.
	TArray<FRL5WrittenCurve> LODCurves;
	TMap<FName, int32> LODCurveAt;
	for (uint32 LOD = Result->FirstLOD; LOD < NumLODs; ++LOD)
	{
		FRL5LODMapping& Mapping = Result->LODs[static_cast<int32>(LOD)];
		const FLODSlots& Slots = PlanSlots.LODs[static_cast<int32>(LOD)];

		const TBitArray<>& WrittenTransforms = Slots.WrittenTransforms;
		const TBitArray<>& ReadTransforms = Slots.ReadTransforms;
		for (FRL5JointMapping Joint : Joints)
		{
			uint32 Written = 0;
			uint32 Read = 0;
			uint32 Owned = 0;
			for (int32 Attribute = 0; Attribute < FRL5JointMapping::NumAttributes; ++Attribute)
			{
				const int32 Slot = Joint.Base + Attribute;
				const uint32 Bit = 1u << Attribute;
				Written |= WrittenTransforms[Slot] ? Bit : 0u;
				Read |= ReadTransforms[Slot] ? Bit : 0u;
				Owned |= OwnedTransforms[Slot] ? Bit : 0u;
			}
			// The quaternion's four attributes are one rotation: written, owned and read together.
			const uint32 Rotation = FRL5JointMapping::Rotation;
			Written |= (Written & Rotation) != 0 ? Rotation : 0u;
			Read |= (Read & Rotation) != 0 ? Rotation : 0u;
			Owned |= (Owned & Rotation) != 0 ? Rotation : 0u;
			Joint.Written = static_cast<uint16>(Written);
			Joint.Read = static_cast<uint16>(Read & ~Owned);
			if (Joint.Written != 0 || Joint.Read != 0)
			{
				Mapping.Joints.Add(Joint);
			}
		}

		const TBitArray<>& ActiveMeshes = Names.ActiveMeshes[static_cast<int32>(LOD)];
		const TBitArray<>& WrittenBlendShapes = Slots.WrittenBlendShapes;
		LODCurves.Reset();
		LODCurveAt.Reset();
		for (const FMorphTargetSlot& MorphTarget : MorphTargets)
		{
			if (WrittenBlendShapes[MorphTarget.Slot] && ActiveMeshes[MorphTarget.Mesh] && !LODCurveAt.Contains(MorphTarget.Curve))
			{
				LODCurveAt.Add(MorphTarget.Curve, LODCurves.Num());
				LODCurves.Emplace(MorphTarget.Curve, static_cast<int32>(MorphTarget.Slot), UE::Anim::ECurveElementFlags::MorphTarget);
				++Mapping.NumMorphTargetCurves;
			}
		}

		// AnimatedMaps holds each curve once.
		const TBitArray<>& WrittenAnimatedMaps = Slots.WrittenAnimatedMaps;
		for (const FCurveSlot& AnimatedMap : AnimatedMaps)
		{
			if (!WrittenAnimatedMaps[AnimatedMap.Slot])
			{
				continue;
			}
			++Mapping.NumAnimatedMapCurves;
			if (const int32* const At = LODCurveAt.Find(AnimatedMap.Curve))
			{
				FRL5WrittenCurve& Shared = LODCurves[*At];
				Shared.Slot = static_cast<int32>(AnimatedMap.Slot);
				Shared.Flags |= UE::Anim::ECurveElementFlags::Material;
				continue;
			}
			LODCurveAt.Add(AnimatedMap.Curve, LODCurves.Num());
			LODCurves.Emplace(AnimatedMap.Curve, static_cast<int32>(AnimatedMap.Slot), UE::Anim::ECurveElementFlags::Material);
		}
		Mapping.Curves.Reserve(LODCurves.Num());
		for (const FRL5WrittenCurve& Curve : LODCurves)
		{
			Mapping.Curves.Add(Curve);
		}
		SortElements(Mapping.Curves);
	}

	{
		Summary.Controls = Names.Defined.RawControls;
		TSet<FName> Curves;
		for (const FRL5MeshNames::FCurve& Each : Names.RawControls)
		{
			++NumBinds;
			const rl5::Slot Slot = SlotOf(LibraryRig, Binding.get(), rl5::AddressSpace::Control, Each.Id, NumControlSlots);
			if (Slot != rl5::kInvalidSlot && !OwnedControls[Slot] && !Curves.Contains(Each.Curve))
			{
				Curves.Add(Each.Curve);
				Result->ControlCurves.Add(Each.Curve, static_cast<int32>(Slot));
			}
		}
		SortElements(Result->ControlCurves);
		Summary.MappedControls = Result->ControlCurves.Num();
	}

	{
		Summary.MeshRegions = Names.Defined.MeshRegions;
		TSet<FName> Curves;
		for (const FRL5MeshNames::FCurve& Each : Names.MeshRegions)
		{
			++NumBinds;
			const rl5::Slot Slot = SlotOf(LibraryRig, Binding.get(), rl5::AddressSpace::Mask, Each.Id, NumMaskSlots);
			if (Slot != rl5::kInvalidSlot && !Curves.Contains(Each.Curve))
			{
				Curves.Add(Each.Curve);
				Result->MaskCurves.Add(Each.Curve, static_cast<int32>(Slot));
			}
		}
		SortElements(Result->MaskCurves);
		Summary.MappedMeshRegions = Result->MaskCurves.Num();
	}

	if (Counts != nullptr)
	{
		Counts->NumBinds += NumBinds;
		Counts->NumPlanWalks += PlanSlots.NumWalks;
	}
	UE_LOGF(LogRL5, Verbose, "mesh mapping: %d of %d joints on bones, %d of %d mesh blend shape channels on morph targets, %d of %d animated maps, %d of %d raw controls and %d of %d mesh regions on curves, %u LOD(s)",
		Summary.MappedJoints, Summary.Joints, Summary.MappedMorphTargets, Summary.MorphTargets, Summary.MappedAnimatedMaps, Summary.AnimatedMaps, Summary.MappedControls, Summary.Controls, Summary.MappedMeshRegions, Summary.MeshRegions, NumLODs);
	return Result;
}

uint32 FRL5MeshMapping::GetNumLODs() const
{
	return static_cast<uint32>(LODs.Num());
}

FRL5RigLOD FRL5MeshMapping::GetFirstLOD() const
{
	return FRL5RigLOD{FirstLOD};
}

FRL5RigLOD FRL5MeshMapping::GetRigLOD(FRL5MeshLOD MeshLOD, const FDNA3LODLimit* LODLimit) const
{
	const FDNA3LODLimit Limit = LODLimit != nullptr ? *LODLimit : FDNA3LODLimit().HeldTo(static_cast<uint32>(LODs.Num()));
	return FRL5RigLOD{FMath::Max(ToRigLOD(MeshLOD, Limit).Value, FirstLOD)};
}

const FRL5LODMapping& FRL5MeshMapping::GetLOD(FRL5RigLOD RigLOD) const
{
	return LODs[static_cast<int32>(RigLOD.Value)];
}

const FRL5SkeletonFrame& FRL5MeshMapping::GetSkeletonFrame() const
{
	return SkeletonFrame;
}

uint32 FRL5MeshCapture::NameHashOf(const USkeletalMesh& Mesh)
{
	uint32 Hash = 0;
	const FReferenceSkeleton& RefSkeleton = Mesh.GetRefSkeleton();
	for (int32 Bone = 0; Bone < RefSkeleton.GetNum(); ++Bone)
	{
		Hash = HashCombine(Hash, GetTypeHash(RefSkeleton.GetBoneName(Bone)));
	}
	for (const FName MorphTarget : Mesh.GetMorphTargetNames())
	{
		Hash = HashCombine(Hash, GetTypeHash(MorphTarget));
	}
	return Hash;
}

uint32 FRL5MeshCapture::ReferenceRotationHashOf(const USkeletalMesh& Mesh)
{
	uint32 Hash = 0;
	for (const FTransform& Bone : Mesh.GetRefSkeleton().GetRefBonePose())
	{
		const FQuat Rotation = Bone.GetRotation();
		Hash = HashCombine(Hash, HashCombine(HashCombine(GetTypeHash(Rotation.X), GetTypeHash(Rotation.Y)), HashCombine(GetTypeHash(Rotation.Z), GetTypeHash(Rotation.W))));
	}
	return Hash;
}
