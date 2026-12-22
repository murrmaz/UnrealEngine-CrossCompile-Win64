// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Containers/ArrayView.h"
#include "DNA3ByteSource.h"
#include "DNA3Image.h"
#include "DNA3ImageTestSeam.h"
#include "DNA3ImportReport.h"
#include "DNA3Module.h"
#include "Misc/AutomationTest.h"
#include "Modules/ModuleManager.h"
#include "RL5MeshMapping.h"
#include "RL5RigInstance.h"
#include "RL5RigLogic.h"

#include <dna3/DNA.h>
#include <dna3/Fragment.h>
#include <dna3/Views.h>
#include <dna3/types/Aliases.h>
#include <dna3/types/Objects.h>
#include <dna3algo/LODs.h>
#include <dna3algo/Objects.h>
#include <dna3algo/Validation.h>
#include <n2io/PersistentId.h>
#include <pma/ScopedPtr.h>
#include <riglogic5/riglogic/Configuration.h>
#include <riglogic5/riglogic/EvaluationPlan.h>
#include <riglogic5/riglogic/Modules.h>
#include <riglogic5/riglogic/RigInstance.h>
#include <riglogic5/riglogic/RigLogic.h>
#include <riglogic5/riglogic/Stats.h>
#include <riglogic5/types/AddressSpace.h>

namespace UE::RL5Module::Tests
{
	// What a Create made, null for its refusal.
	template <typename T>
	TSharedPtr<T> ValueOrNull(TValueOrError<TSharedRef<T>, rl5::Result>&& Made)
	{
		return Made.HasValue() ? TSharedPtr<T>(Made.StealValue()) : TSharedPtr<T>();
	}

	// Made's refusal, Ok for a value.
	template <typename T>
	rl5::Result RefusalOf(const TValueOrError<TSharedRef<T>, rl5::Result>& Made)
	{
		return Made.HasError() ? Made.GetError() : rl5::Result();
	}

	// The lines a command prints.
	class FPrintedLines final : public FOutputDevice
	{
	public:
		virtual void Serialize(const TCHAR* Text, ELogVerbosity::Type Verbosity, const FName& Category) override
		{
			Lines.Add(Text);
		}

		TArray<FString> Lines;
	};

	// The plugin's test rig, authored here so no data fixture is needed: five joints, two raw controls
	// driving joint deltas, blend shape channels and an animated map, a twist from the driver joint, which
	// nothing writes, onto the twist joint, one mesh, one LOD. A mesh built from Joints() has the rig's
	// neutral as its reference pose except where MeshTranslation and MeshRotation differ, on attributes the
	// rig does not write: a node keeps those from its source pose and feeds the ones a step reads.
	struct FAuthoredRig
	{
		static constexpr int32 NumJoints = 5;
		static constexpr int32 DriverJoint = 3;
		static constexpr int32 TwistJoint = 4;
		static constexpr int32 NumControls = 2;

		struct FJoint
		{
			const TCHAR* Name;
			int32 Parent;
			FVector3f Translation;
			FQuat4f Rotation;
			FVector3f Scale;
			FVector3f MeshTranslation;
			FQuat4f MeshRotation;
			// The attributes the rig writes: bit a for translation XYZ, quaternion XYZW, scale XYZ.
			uint16 Written;
		};

		static TConstArrayView<FJoint> Joints()
		{
			static const FJoint Table[NumJoints] = {
				{TEXT("root"), 0, FVector3f(0.0f, 0.0f, 0.0f), FQuat4f(0.0f, 0.0f, 0.0f, 1.0f), FVector3f(1.0f, 1.0f, 1.0f), FVector3f(0.0f, 0.0f, 0.0f), FQuat4f(0.0f, 0.0f, 0.0f, 1.0f), 0x000},
				{TEXT("jaw"), 0, FVector3f(0.0f, 1.0f, 2.0f), FQuat4f(0.0f, 0.0f, 0.6f, 0.8f), FVector3f(1.0f, 1.0f, 1.0f), FVector3f(0.0f, 1.0f, 2.0f), FQuat4f(0.0f, 0.0f, 0.6f, 0.8f), 0x07A},
				{TEXT("brow"), 0, FVector3f(0.5f, 3.0f, 4.0f), FQuat4f(0.0f, 0.0f, 0.0f, 1.0f), FVector3f(1.0f, 2.0f, 1.0f), FVector3f(0.75f, 3.0f, 4.0f), FQuat4f(0.0f, 0.6f, 0.0f, 0.8f), 0x084},
				{TEXT("driver"), 0, FVector3f(0.0f, 5.0f, 0.0f), FQuat4f(0.0f, 0.0f, 0.0f, 1.0f), FVector3f(1.0f, 1.0f, 1.0f), FVector3f(0.0f, 5.0f, 0.0f), FQuat4f(0.70710678f, 0.0f, 0.0f, 0.70710678f), 0x000},
				{TEXT("twist"), 3, FVector3f(0.0f, 1.0f, 0.0f), FQuat4f(0.0f, 0.0f, 0.0f, 1.0f), FVector3f(1.0f, 1.0f, 1.0f), FVector3f(0.0f, 1.0f, 0.0f), FQuat4f(0.0f, 0.0f, 0.0f, 1.0f), 0x078},
			};
			return Table;
		}

		// The rig's control names and the curves the node reads them from.
		static TConstArrayView<const TCHAR*> ControlNames()
		{
			static const TCHAR* Table[NumControls] = {TEXT("CTRL_expressions.jawOpen"), TEXT("CTRL_expressions.browUp")};
			return Table;
		}

		static TConstArrayView<FName> ControlCurves()
		{
			static const FName Table[NumControls] = {TEXT("CTRL_expressions_jawOpen"), TEXT("CTRL_expressions_browUp")};
			return Table;
		}

		static TConstArrayView<FName> MorphTargetCurves()
		{
			static const FName Table[NumControls] = {TEXT("head_lod0_mesh__jawOpen"), TEXT("head_lod0_mesh__browUp")};
			return Table;
		}

		static FName AnimatedMapCurve()
		{
			return TEXT("head_wm_jawOpen");
		}

		// The curves of the rig AuthorRigFragment names behind Prefix.
		static FName ControlCurve(const FString& Prefix, int32 Control)
		{
			return FName(*(Prefix + ControlCurves()[Control].ToString()));
		}

		static FName MorphTargetCurve(const FString& Prefix, int32 Channel)
		{
			FString Mesh;
			FString ChannelName;
			MorphTargetCurves()[Channel].ToString().Split(TEXT("__"), &Mesh, &ChannelName);
			return FName(*(Prefix + Mesh + TEXT("__") + Prefix + ChannelName));
		}

		static FName AnimatedMapCurve(const FString& Prefix)
		{
			return FName(*(Prefix + AnimatedMapCurve().ToString()));
		}

		TSharedPtr<FDNA3Image> Image;
		n2io::PersistentId JointIds[NumJoints];
		n2io::PersistentId ControlIds[NumControls];
		n2io::PersistentId ChannelIds[NumControls];
		n2io::PersistentId AnimatedMapId;
		n2io::PersistentId TwistId;
		n2io::PersistentId MeshId;
	};

	template <typename BufferType>
	inline void SetText(BufferType Text, const TCHAR* Value)
	{
		const FTCHARToUTF8 Converted(Value);
		Text.resize(static_cast<n2io::LengthType>(Converted.Length()));
		for (int32 Index = 0; Index < Converted.Length(); ++Index)
		{
			Text[static_cast<n2io::LengthType>(Index)] = Converted.Get()[Index];
		}
	}

	template <typename BufferType, typename ValueType>
	inline void SetList(BufferType List, TConstArrayView<ValueType> Values)
	{
		List.resize(static_cast<n2io::LengthType>(Values.Num()));
		for (int32 Index = 0; Index < Values.Num(); ++Index)
		{
			List[static_cast<n2io::LengthType>(Index)] = Values[Index];
		}
	}

	template <typename BufferType, typename ValueType, int32 NumValues>
	inline void SetList(BufferType List, const ValueType (&Values)[NumValues])
	{
		SetList(List, TConstArrayView<ValueType>(Values, NumValues));
	}

	// The Error finding of the semantic gate a rig is authored to carry: its code and the field it names.
	struct FKnownIssue
	{
		dna3algo::IssueCode Code;
		const ANSICHAR* Field;
	};

	class FLoggingIssueSink final : public dna3algo::IssueSink
	{
	public:
		// Known, where given, is counted and not logged.
		explicit FLoggingIssueSink(FAutomationTestBase& InTest, const FKnownIssue* InKnown = nullptr)
			: Test(InTest)
			, Known(InKnown)
		{
		}

		bool report(const dna3algo::Issue& Issue) override
		{
			if (Issue.severity != dna3algo::Severity::Error)
			{
				return true;
			}
			if (Known != nullptr && Issue.code == Known->Code && Issue.field != nullptr && FCStringAnsi::Strcmp(Issue.field, Known->Field) == 0)
			{
				++NumKnown;
				return true;
			}
			++NumOther;
			Test.AddError(FString::Printf(TEXT("the authored rig fails the semantic gate: %hs (unit %hs, field %hs, index %u)"),
				dna3algo::issueCodeName(Issue.code), Issue.unit != nullptr ? Issue.unit : "-", Issue.field != nullptr ? Issue.field : "-", static_cast<uint32>(Issue.index)));
			return true;
		}

		int32 NumKnown = 0;
		int32 NumOther = 0;

	private:
		FAutomationTestBase& Test;
		const FKnownIssue* Known;
	};

	// Bytes as FDNA3Image::Import makes them under an import's gates, the one image an asset takes; null, with the refusal
	// added, where a gate refuses.
	inline TSharedPtr<FDNA3Image> ImportImage(FAutomationTestBase& Test, TArray<uint8>&& Bytes)
	{
		FDNA3ImportedImage Imported = FDNA3Image::Import(MoveTemp(Bytes));
		if (!Imported.Image.IsValid())
		{
			Test.AddError(FString::Printf(TEXT("the image fails the import's gates: %s%s%s"), *Imported.Report.Verdict,
				Imported.Report.FirstError.IsEmpty() ? TEXT("") : TEXT("; the first error: "), *Imported.Report.FirstError));
		}
		return Imported.Image;
	}

	// The authored fragments of DNA as one image. With no Known, ImportImage's: the node trusts the gates, so a test on a
	// rig that fails them proves nothing. With Known, an image of the load gates alone, which no asset takes, null, with
	// the errors added, where it fails the structural gates or where the semantic gate does not refuse it for that
	// finding, reported once, and no other Error.
	inline TSharedPtr<FDNA3Image> ToImage(FAutomationTestBase& Test, dna3::DNA& DNA, const FKnownIssue* Known = nullptr)
	{
		pma::MemoryResource* MemRes = FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);
		auto Stream = pma::makeScoped<dna3::MemoryStream>(MemRes);
		if (!DNA.save(Stream.get()))
		{
			Test.AddError(TEXT("the authored rig does not save"));
			return nullptr;
		}
		TArray<uint8> Bytes;
		Bytes.SetNumUninitialized(static_cast<int32>(Stream->size()));
		Stream->seek(0u);
		Stream->read(reinterpret_cast<char*>(Bytes.GetData()), static_cast<std::size_t>(Bytes.Num()));

		if (Known == nullptr)
		{
			return ImportImage(Test, MoveTemp(Bytes));
		}
		dna3::Result Result;
		const FDNA3ImageTestSeam::FImageResult ImageLoaded = FDNA3ImageTestSeam::Load(MoveTemp(Bytes));
		Result = ImageLoaded.Result;
		const TSharedPtr<FDNA3Image> Image = ImageLoaded.Image;
		if (!Image.IsValid())
		{
			Test.AddError(FString::Printf(TEXT("the authored rig does not load: %hs"), dna3::statusName(Result.status)));
			return nullptr;
		}
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedImage = Image->TryLock();
		Result = LockedImage->GetDNA().validate(dna3::ValidationTier::All);
		if (!Result)
		{
			Test.AddError(FString::Printf(TEXT("the authored rig fails the structural gates: %hs"), dna3::statusName(Result.status)));
			return nullptr;
		}
		FLoggingIssueSink Sink(Test, Known);
		const dna3algo::Result Semantic = dna3algo::validate(LockedImage->GetDNA(), nullptr, nullptr, &Sink, MemRes);
		if (Semantic.status != dna3algo::Status::ValidationFailed || Sink.NumKnown != 1 || Sink.NumOther != 0)
		{
			Test.AddError(TEXT("the semantic gate does not report of the authored rig its one known finding and no other"));
			return nullptr;
		}
		return Image;
	}

	// An authored fragment as the image of its one asset.
	template <typename FragmentPtrType>
	inline TSharedPtr<FDNA3Image> ToImage(FAutomationTestBase& Test, FragmentPtrType Fragment)
	{
		auto DNA = pma::makeScoped<dna3::DNA>(FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
		if (!DNA->attach(std::move(Fragment)))
		{
			Test.AddError(TEXT("the authored fragment does not attach"));
			return nullptr;
		}
		return ToImage(Test, *DNA);
	}

	// More raw controls than the Control space has slots: a rig the library refuses before it compiles
	// anything, whatever the configuration.
	inline void AuthorMoreControlsThanSlots(dna3::Fragment& Fragment)
	{
		const uint32 NumControls = static_cast<uint32>(rl5::kInvalidSlot) + 1u;
		auto Controls = Fragment.rawControls(0u);
		Controls.ids().resize(static_cast<n2io::LengthType>(NumControls));
		for (uint32 Control = 0; Control < NumControls; ++Control)
		{
			SetText(Controls.names()[static_cast<n2io::LengthType>(Control)], *FString::Printf(TEXT("CTRL_many.control%u"), Control));
		}
	}

	// The rig as fragment FragmentId of the DNA3 asset AssetId, declaring NumLODs LODs in the standard sets
	// (dna3algo::setLODRanges): its objects are stored at the unit LOD and named behind Prefix, and their ids go into Rig.
	inline auto AuthorRigFragment(FAuthoredRig& Rig, uint32 AssetId, uint32 FragmentId, uint32 NumLODs, uint32 LOD, const TCHAR* Prefix)
	{
		pma::MemoryResource* MemRes = FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);
		auto Fragment = pma::makeScoped<dna3::Fragment>(n2io::DatabaseId{0u}, static_cast<n2io::AssetId>(AssetId), static_cast<n2io::FragmentId>(FragmentId), MemRes);
		const auto Named = [Prefix](const TCHAR* Name) { return FString(Prefix) + Name; };

		{
			auto Descriptor = Fragment->descriptor();
			SetText(Descriptor.assetName(), *Named(TEXT("node test rig")));
			Descriptor.setTranslationMeasure(dna3::TranslationMeasure::CM);
			Descriptor.setRotationMeasure(dna3::RotationMeasure::Degree);
			Descriptor.setCoordinateSystem(tdm::coord_sys{tdm::axis_dir::right, tdm::axis_dir::up, tdm::axis_dir::front});
			Descriptor.setRotationSequence(tdm::rot_seq::xyz);
			Descriptor.setRotationSigns(tdm::rot_sign{tdm::rot_dir::positive, tdm::rot_dir::positive, tdm::rot_dir::positive});
			Descriptor.setFaceWindingOrder(dna3::FaceWinding::CCW);
		}
		verify(dna3algo::setLODRanges(Fragment.get(), NumLODs).status == dna3algo::Status::Ok);

		{
			auto Joints = Fragment->joints(LOD);
			Joints.ids().resize(FAuthoredRig::NumJoints);
			for (int32 Index = 0; Index < FAuthoredRig::NumJoints; ++Index)
			{
				Rig.JointIds[Index] = Joints.ids()[static_cast<n2io::LengthType>(Index)];
			}
			for (int32 Index = 0; Index < FAuthoredRig::NumJoints; ++Index)
			{
				const FAuthoredRig::FJoint& Joint = FAuthoredRig::Joints()[Index];
				const n2io::LengthType Slot = static_cast<n2io::LengthType>(Index);
				SetText(Joints.names()[Slot], *Named(Joint.Name));
				Joints.parentIds()[Slot] = Rig.JointIds[Joint.Parent];
				Joints.neutralTranslations()[Slot] = tdm::fvec3{Joint.Translation.X, Joint.Translation.Y, Joint.Translation.Z};
				Joints.neutralTranslationAttributes()[Slot] = dna3::JointAttribute3{dna3::JointAttribute::TranslationX, dna3::JointAttribute::TranslationY, dna3::JointAttribute::TranslationZ};
				Joints.neutralRotations()[Slot] = tdm::fvec4{Joint.Rotation.X, Joint.Rotation.Y, Joint.Rotation.Z, Joint.Rotation.W};
				Joints.neutralRotationAttributes()[Slot] = dna3::JointAttribute4{dna3::JointAttribute::QuaternionX, dna3::JointAttribute::QuaternionY, dna3::JointAttribute::QuaternionZ, dna3::JointAttribute::QuaternionW};
				Joints.neutralScales()[Slot] = tdm::fvec3{Joint.Scale.X, Joint.Scale.Y, Joint.Scale.Z};
				Joints.neutralScaleAttributes()[Slot] = dna3::JointAttribute3{dna3::JointAttribute::ScaleX, dna3::JointAttribute::ScaleY, dna3::JointAttribute::ScaleZ};
			}
		}

		{
			auto Controls = Fragment->rawControls(LOD);
			Controls.ids().resize(FAuthoredRig::NumControls);
			for (int32 Index = 0; Index < FAuthoredRig::NumControls; ++Index)
			{
				const n2io::LengthType Slot = static_cast<n2io::LengthType>(Index);
				Rig.ControlIds[Index] = Controls.ids()[Slot];
				SetText(Controls.names()[Slot], *Named(FAuthoredRig::ControlNames()[Index]));
			}
		}

		{
			// Rows are joint attributes, columns the two controls: the first control moves and rotates the jaw
			// (30 degrees about X), the second moves and scales the brow.
			auto Groups = Fragment->deltaGroups();
			Groups.ids().resize(1u);
			const n2io::PersistentId Group = Groups.ids()[0];
			const n2io::PersistentId Jaw = Rig.JointIds[1];
			const n2io::PersistentId Brow = Rig.JointIds[2];
			const n2io::PersistentId RowJoints[] = {Jaw, Jaw, Jaw, Jaw, Jaw, Brow, Brow};
			const dna3::JointAttribute RowAttributes[] = {
				dna3::JointAttribute::TranslationY,
				dna3::JointAttribute::QuaternionX, dna3::JointAttribute::QuaternionY, dna3::JointAttribute::QuaternionZ, dna3::JointAttribute::QuaternionW,
				dna3::JointAttribute::TranslationZ, dna3::JointAttribute::ScaleX};
			const float Deltas[] = {
				0.5f, 0.0f,
				0.25881905f, 0.0f,
				0.0f, 0.0f,
				0.0f, 0.0f,
				0.96592583f, 0.0f,
				0.0f, 0.25f,
				0.0f, 0.125f};
			auto Blocks = Fragment->deltaBlocks(LOD).blocks();
			Blocks.resize(1u);
			Blocks[0].deltaGroupId() = Group;
			SetList(Blocks[0].jointIds(), RowJoints);
			SetList(Blocks[0].attributes(), RowAttributes);
			SetList(Blocks[0].controlIds(), Rig.ControlIds);
			SetList(Blocks[0].deltas(), Deltas);
		}

		{
			// Half of the driver joint's turn about X, onto the twist joint.
			auto Twists = Fragment->twists(LOD);
			Twists.ids().resize(1u);
			Rig.TwistId = Twists.ids()[0];
			SetText(Twists.names()[0], *Named(TEXT("twist")));
			Twists.axes()[0] = dna3::TwistAxis::X;
			Twists.forms()[0] = dna3::BlendType::Direct;
			const n2io::PersistentId Inputs[] = {Rig.JointIds[FAuthoredRig::DriverJoint]};
			const n2io::PersistentId Outputs[] = {Rig.JointIds[FAuthoredRig::TwistJoint]};
			const dna3::TwistWeight Weights[] = {dna3::TwistWeight{0.5f, 0.5f}};
			SetList(Twists.inputJointIds()[0], Inputs);
			SetList(Twists.outputJointIds()[0], Outputs);
			SetList(Twists.blendWeights()[0], Weights);
		}

		{
			auto Channels = Fragment->blendShapeChannels(LOD);
			Channels.ids().resize(FAuthoredRig::NumControls);
			SetText(Channels.names()[0], *Named(TEXT("jawOpen")));
			SetText(Channels.names()[1], *Named(TEXT("browUp")));
			for (int32 Index = 0; Index < FAuthoredRig::NumControls; ++Index)
			{
				const n2io::LengthType Slot = static_cast<n2io::LengthType>(Index);
				Rig.ChannelIds[Index] = Channels.ids()[Slot];
				Channels.controlIds()[Slot] = Rig.ControlIds[Index];
			}
		}

		{
			auto AnimatedMaps = Fragment->animatedMaps(LOD);
			AnimatedMaps.ids().resize(1u);
			Rig.AnimatedMapId = AnimatedMaps.ids()[0];
			SetText(AnimatedMaps.names()[0], *Named(TEXT("head_wm.jawOpen")));
			auto Mappings = Fragment->animatedMapMappings(LOD).mappings();
			Mappings.resize(1u);
			Mappings[0] = dna3::AnimatedMapMapping{Rig.ControlIds[0], Rig.AnimatedMapId, 0.0f, 1.0f, 1.0f, 0.0f};
		}

		{
			auto Meshes = Fragment->meshes(LOD);
			Meshes.ids().resize(1u);
			const n2io::PersistentId Mesh = Meshes.ids()[0];
			Rig.MeshId = Mesh;
			SetText(Meshes.names()[0], *Named(TEXT("head_lod0_mesh")));
			auto Pairs = Fragment->meshBlendShapeChannelMappings(LOD).mappings();
			Pairs.resize(FAuthoredRig::NumControls);
			for (int32 Index = 0; Index < FAuthoredRig::NumControls; ++Index)
			{
				Pairs[static_cast<n2io::LengthType>(Index)] = dna3::MeshBlendShapeChannelMapping{Mesh, Rig.ChannelIds[Index]};
			}
		}

		return Fragment;
	}

	// One joint Name, a child of Rig's root at rest, the only entry of Fragment's joint table at Chunk; its id.
	inline n2io::PersistentId AuthorJointUnderTheRoot(dna3::Fragment& Fragment, const FAuthoredRig& Rig, uint32 Chunk, const TCHAR* Name)
	{
		auto Joints = Fragment.joints(Chunk);
		Joints.ids().resize(1u);
		SetText(Joints.names()[0], Name);
		Joints.parentIds()[0] = Rig.JointIds[0];
		Joints.neutralTranslations()[0] = tdm::fvec3{0.0f, 0.5f, 0.0f};
		Joints.neutralTranslationAttributes()[0] = dna3::JointAttribute3{dna3::JointAttribute::TranslationX, dna3::JointAttribute::TranslationY, dna3::JointAttribute::TranslationZ};
		Joints.neutralRotations()[0] = tdm::fvec4{0.0f, 0.0f, 0.0f, 1.0f};
		Joints.neutralRotationAttributes()[0] = dna3::JointAttribute4{dna3::JointAttribute::QuaternionX, dna3::JointAttribute::QuaternionY, dna3::JointAttribute::QuaternionZ, dna3::JointAttribute::QuaternionW};
		Joints.neutralScales()[0] = tdm::fvec3{1.0f, 1.0f, 1.0f};
		Joints.neutralScaleAttributes()[0] = dna3::JointAttribute3{dna3::JointAttribute::ScaleX, dna3::JointAttribute::ScaleY, dna3::JointAttribute::ScaleZ};
		return Joints.ids()[0];
	}

	// A Linear row AuthorTallLinearGroup adds: the joint, by its index in FAuthoredRig::Joints(), the attribute it moves,
	// its deltas by control.
	struct FTallLinearRow
	{
		int32 Joint;
		dna3::JointAttribute Attribute;
		float Deltas[FAuthoredRig::NumControls];
	};

	// The jaw's X and Z translations moved by the first control, the brow's X and Y by the second: attributes the block of
	// AuthorRigFragment moves none of.
	inline constexpr FTallLinearRow TallLinearRows[] = {
		{1, dna3::JointAttribute::TranslationX, {0.75f, 0.0f}},
		{1, dna3::JointAttribute::TranslationZ, {-0.5f, 0.0f}},
		{2, dna3::JointAttribute::TranslationX, {0.0f, 0.375f}},
		{2, dna3::JointAttribute::TranslationY, {0.0f, -0.625f}}};

	// TallLinearRows behind the rows of AuthorRigFragment's one delta block at Chunk. Its Linear group holds seven rows,
	// which AVX lays at 16 rows; the block's own three it lays at 8.
	inline void AuthorTallLinearGroup(dna3::Fragment& Fragment, uint32 Chunk)
	{
		constexpr n2io::LengthType NumMore = static_cast<n2io::LengthType>(UE_ARRAY_COUNT(TallLinearRows));
		constexpr n2io::LengthType NumColumns = FAuthoredRig::NumControls;
		n2io::PersistentId MoreJoints[NumMore];
		for (n2io::LengthType Row = 0; Row < NumMore; ++Row)
		{
			MoreJoints[Row] = Fragment.joints(Chunk).ids()[static_cast<n2io::LengthType>(TallLinearRows[Row].Joint)];
		}
		auto Blocks = Fragment.deltaBlocks(Chunk).blocks();
		const n2io::LengthType Rows = Blocks[0].jointIds().length();
		Blocks[0].jointIds().resize(Rows + NumMore);
		Blocks[0].attributes().resize(Rows + NumMore);
		Blocks[0].deltas().resize((Rows + NumMore) * NumColumns);
		for (n2io::LengthType Row = 0; Row < NumMore; ++Row)
		{
			Blocks[0].jointIds()[Rows + Row] = MoreJoints[Row];
			Blocks[0].attributes()[Rows + Row] = TallLinearRows[Row].Attribute;
			for (n2io::LengthType Column = 0; Column < NumColumns; ++Column)
			{
				Blocks[0].deltas()[(Rows + Row) * NumColumns + Column] = TallLinearRows[Row].Deltas[Column];
			}
		}
	}

	// The driver joint's attribute AuthorMLNetwork writes, by its index in UE::RL5Module::JointAttributes: TranslationX,
	// which no other writer of AuthorRigFragment's rig writes and the driver's neutral holds at 0.
	inline constexpr int32 MLNetworkAttribute = 0;

	// One graph of three ML operations at Chunk: a Gather of the first control, a Network of one Linear layer over it,
	// 0.75 x + 0.125, each value exact in a half float, and a TransformScatter of its one output onto the driver joint's
	// MLNetworkAttribute in the descriptor's convention. Lists are reached anew behind each resize, which may move the image.
	inline void AuthorMLNetwork(dna3::Fragment& Fragment, uint32 Chunk)
	{
		constexpr n2io::LengthType NumOperations = 3u;
		Fragment.mlGraphs().ids().resize(1u);
		Fragment.mlOperations(Chunk).ids().resize(NumOperations);
		const n2io::PersistentId Graph = Fragment.mlGraphs().ids()[0];
		const n2io::PersistentId Gather = Fragment.mlOperations(Chunk).ids()[0];
		const n2io::PersistentId Network = Fragment.mlOperations(Chunk).ids()[1];
		const n2io::PersistentId Scatter = Fragment.mlOperations(Chunk).ids()[2];
		const dna3::MLOperationType Types[NumOperations] = {dna3::MLOperationType::Gather, dna3::MLOperationType::Network, dna3::MLOperationType::TransformScatter};
		for (n2io::LengthType Slot = 0; Slot < NumOperations; ++Slot)
		{
			Fragment.mlOperations(Chunk).types()[Slot] = Types[Slot];
			Fragment.mlOperations(Chunk).mlGraphIds()[Slot] = Graph;
		}
		const n2io::PersistentId OnTheGather[] = {Gather};
		const n2io::PersistentId OnTheNetwork[] = {Network};
		SetList(Fragment.mlOperations(Chunk).dependencyOperationIds()[1], OnTheGather);
		SetList(Fragment.mlOperations(Chunk).dependencyOperationIds()[2], OnTheNetwork);

		const n2io::PersistentId Inputs[] = {Fragment.rawControls(Chunk).ids()[0]};
		Fragment.mlGathers(Chunk).gathers().resize(1u);
		Fragment.mlGathers(Chunk).gathers()[0].mlOperationId() = Gather;
		SetList(Fragment.mlGathers(Chunk).gathers()[0].inputControlIds(), Inputs);

		const float Weights[] = {0.75f};
		const float Biases[] = {0.125f};
		Fragment.mlNetworks(Chunk).networks().resize(1u);
		Fragment.mlNetworks(Chunk).networks()[0].mlOperationId() = Network;
		Fragment.mlNetworks(Chunk).networks()[0].layers().resize(1u);
		{
			const auto Layer = Fragment.mlNetworks(Chunk).networks()[0].layers()[0];
			Layer.numInputs() = 1u;
			Layer.numOutputs() = 1u;
			Layer.activationFunction() = dna3::MLActivationFunctionType::Linear;
		}
		SetList(Fragment.mlNetworks(Chunk).networks()[0].layers()[0].weights(), Weights);
		SetList(Fragment.mlNetworks(Chunk).networks()[0].layers()[0].biases(), Biases);

		const dna3::Fragment& Authored = Fragment;
		const n2io::PersistentId Outputs[] = {Authored.joints(Chunk).ids()[static_cast<n2io::LengthType>(FAuthoredRig::DriverJoint)]};
		const dna3::JointAttribute Attributes[] = {UE::RL5Module::JointAttributes[MLNetworkAttribute]};
		const uint32 Sources[] = {0u};
		Fragment.mlTransformScatters(Chunk).transformScatters().resize(1u);
		{
			const auto Written = Fragment.mlTransformScatters(Chunk).transformScatters()[0];
			Written.mlOperationId() = Scatter;
			Written.coordinateSystem() = Authored.descriptor().coordinateSystem();
			Written.rotationSequence() = Authored.descriptor().rotationSequence();
			Written.rotationSigns() = Authored.descriptor().rotationSigns();
			Written.translationMeasure() = Authored.descriptor().translationMeasure();
			Written.rotationMeasure() = Authored.descriptor().rotationMeasure();
		}
		SetList(Fragment.mlTransformScatters(Chunk).transformScatters()[0].outputJointIds(), Outputs);
		SetList(Fragment.mlTransformScatters(Chunk).transformScatters()[0].outputAttributes(), Attributes);
		SetList(Fragment.mlTransformScatters(Chunk).transformScatters()[0].sourceIndices(), Sources);
	}

	// One GUI mapping at unit 0: a GUI control over [0, 1] whose value it adds to the first raw control. Its id, the
	// GUIMapping a configuration names. Lists are reached anew behind each resize, which may move the image.
	inline n2io::PersistentId AuthorGUIMapping(dna3::Fragment& Fragment)
	{
		Fragment.guis().ids().resize(1u);
		SetText(Fragment.guis().names()[0], TEXT("gui"));
		Fragment.guiControls(0u).ids().resize(1u);
		SetText(Fragment.guiControls(0u).names()[0], TEXT("CTRL_gui.jawOpen"));
		Fragment.guiControls(0u).minValues()[0] = 0.0f;
		Fragment.guiControls(0u).maxValues()[0] = 1.0f;
		Fragment.guiToRawMappings(0u).mappings().resize(1u);
		const dna3::Fragment& Authored = Fragment;
		const n2io::PersistentId GUI = Authored.guis().ids()[0];
		const n2io::PersistentId GUIControl = Authored.guiControls(0u).ids()[0];
		const n2io::PersistentId RawControl = Authored.rawControls(0u).ids()[0];
		Fragment.guiToRawMappings(0u).mappings()[0] = dna3::GUIToRawMapping{GUI, GUIControl, RawControl, 0.0f, 1.0f, 1.0f, 0.0f};
		return GUI;
	}

	// The rig of NumLODs, its objects stored at the unit LOD: at 0, a LOD past the first holds nothing. AuthorMore
	// (optional) adds to the rig's fragment ahead of its image.
	inline FAuthoredRig AuthorRig(FAutomationTestBase& Test, uint32 NumLODs, TFunction<void(dna3::Fragment&)> AuthorMore = nullptr, uint32 LOD = 0u)
	{
		FAuthoredRig Rig;
		auto Fragment = AuthorRigFragment(Rig, 1u, 0u, NumLODs, LOD, TEXT(""));
		if (AuthorMore)
		{
			AuthorMore(*Fragment);
		}
		Rig.Image = ToImage(Test, std::move(Fragment));
		return Rig;
	}

	// A rig of NumLODs LODs holding units no rig reads, of DNA3's geometry preset and outside it: its first mesh holds a
	// geometry, and its root joint a symmetry. AuthorMore (optional) adds to the rig's fragment behind them.
	inline FAuthoredRig AuthorRigBeyondWhatItReads(FAutomationTestBase& Test, uint32 NumLODs, TFunction<void(dna3::Fragment&)> AuthorMore = nullptr)
	{
		return AuthorRig(Test, NumLODs, [&AuthorMore](dna3::Fragment& Fragment)
		{
			const n2io::PersistentId Mesh = Fragment.meshes(0u).ids()[0];
			auto Geometries = Fragment.meshGeometries(0u).geometries();
			Geometries.resize(1u);
			Geometries[0].meshId() = Mesh;
			const n2io::PersistentId Root[] = {Fragment.joints(0u).ids()[0]};
			const dna3::SymmetrySide Center[] = {dna3::SymmetrySide::Center};
			auto Symmetries = Fragment.jointSymmetries(0u);
			SetList(Symmetries.jointIds(), Root);
			SetList(Symmetries.mirrorJointIds(), Root);
			SetList(Symmetries.sides(), Center);
			if (AuthorMore)
			{
				AuthorMore(Fragment);
			}
		});
	}

	inline constexpr rl5::AddressSpace OutputSpaces[] = {rl5::AddressSpace::Transform, rl5::AddressSpace::BlendShapeWeight, rl5::AddressSpace::AnimatedMap};

	// The value EvaluatedAt sets Control to, by its id alone so that two rigs of the same controls are set alike: 1 at an
	// even ordinal, 0.25 at an odd one. A rig's controls assigned in turn alternate, so a swap of two of its control
	// columns moves the values.
	inline float RawControlValueOf(n2io::PersistentId Control)
	{
		return Control.ordinal() % 2u == 0u ? 1.0f : 0.25f;
	}

	// The values of the three output spaces, in OutputSpaces' order, of one lane of Rig at LOD with every raw control at
	// RawControlValueOf; empty where the instance or the LOD is refused.
	inline TArray<float> EvaluatedAt(const FRL5RigLogic& Rig, uint32 LOD)
	{
		TArray<float> Values;
		const TUniquePtr<FRL5RigInstance> Instance = FRL5RigInstance::Create(Rig, 1);
		if (!Instance.IsValid() || !Instance->GetLibraryInstance().setLOD(0u, LOD))
		{
			return Values;
		}
		for (const n2io::PersistentId Control : Rig.GetLibraryRig().controls(rl5::ControlType::Raw))
		{
			Instance->GetLibraryInstance().setControl(0u, Control, RawControlValueOf(Control));
		}
		Rig.Evaluate(*Instance);
		for (const rl5::AddressSpace Space : OutputSpaces)
		{
			Values.Append(static_cast<const FRL5RigInstance&>(*Instance).GetValues(Space));
		}
		return Values;
	}

	// The same of a rig of the library itself.
	inline TArray<float> EvaluatedAt(const rl5::RigLogic& Rig, const rl5::ControlList& RawControls, uint32 LOD)
	{
		TArray<float> Values;
		const pma::ScopedPtr<rl5::RigInstance> Instance{rl5::RigInstance::create(Rig, 1u)};
		if (!Instance || !Instance->setLOD(0u, LOD))
		{
			return Values;
		}
		for (const n2io::PersistentId Control : RawControls)
		{
			Instance->setControl(0u, Control, RawControlValueOf(Control));
		}
		Rig.evaluate(Instance.get());
		for (const rl5::AddressSpace Space : OutputSpaces)
		{
			const rl5::ConstArrayView<float> Of = static_cast<const rl5::RigInstance&>(*Instance).values(Space);
			Values.Append(Of.data(), static_cast<int32>(Of.size()));
		}
		return Values;
	}

	// A rig of the library itself over Image, under Composition or none, on the kernels Like resolved: the
	// library's own rig that Like's values are compared with bit for bit.
	inline pma::ScopedPtr<rl5::RigLogic> CreateLibraryRig(const FDNA3LockedImage& LockedImage, n2io::PersistentId Composition, const FRL5RigLogic& Like)
	{
		const rl5::ActiveFeatures Active = Like.GetLibraryRig().configuration().active();
		rl5::Configuration Configuration;
		Configuration.composition = Composition;
		Configuration.cpu.instructionSet = Active.instructionSet;
		Configuration.cpu.floatingPointType = Active.floatingPointType;
		Configuration.cpu.floatingPointModel = Active.floatingPointModel;
		const pma::ScopedPtr<rl5::Modules> Modules{rl5::Modules::builtins()};
		return pma::ScopedPtr<rl5::RigLogic>{rl5::RigLogic::create(LockedImage.GetDNA(), *Modules, &Configuration)};
	}

	// Bit for bit, and not empty.
	inline bool AreTheSameValues(const TArray<float>& A, const TArray<float>& B)
	{
		return A.Num() > 0 && A.Num() == B.Num() && FMemory::Memcmp(A.GetData(), B.GetData(), A.Num() * sizeof(float)) == 0;
	}

	// EvaluatedAt's values of Rig at each of its LODs.
	inline TArray<TArray<float>> EvaluatedAtEachLOD(const FRL5RigLogic& Rig)
	{
		TArray<TArray<float>> Values;
		for (uint32 LOD = 0; LOD <= Rig.GetLibraryRig().lods().last; ++LOD)
		{
			Values.Add(EvaluatedAt(Rig, LOD));
		}
		return Values;
	}

	// The same of a rig of the library itself.
	inline TArray<TArray<float>> EvaluatedAtEachLOD(const rl5::RigLogic& Rig, const rl5::ControlList& RawControls)
	{
		TArray<TArray<float>> Values;
		for (uint32 LOD = 0; LOD <= Rig.lods().last; ++LOD)
		{
			Values.Add(EvaluatedAt(Rig, RawControls, LOD));
		}
		return Values;
	}

	// LOD for LOD and bit for bit, no LOD's values empty and one LOD at least.
	inline bool AreTheSameAtEachLOD(const TArray<TArray<float>>& A, const TArray<TArray<float>>& B)
	{
		bool bSame = A.Num() > 0 && A.Num() == B.Num();
		for (int32 LOD = 0; bSame && LOD < A.Num(); ++LOD)
		{
			bSame = AreTheSameValues(A[LOD], B[LOD]);
		}
		return bSame;
	}

	// The outputs of Rig at LOD with each raw control at 1, by object id: each joint's ten attributes, each channel's
	// weight, the animated map's. Empty where an object holds no slot or the evaluation is refused.
	inline TArray<float> OutputsByIdAt(const FRL5RigLogic& Rig, const FAuthoredRig& Authored, uint32 LOD)
	{
		TArray<float> Outputs;
		const TUniquePtr<FRL5RigInstance> Instance = FRL5RigInstance::Create(Rig, 1);
		if (!Instance.IsValid() || !Instance->GetLibraryInstance().setLOD(0u, LOD))
		{
			return Outputs;
		}
		for (const n2io::PersistentId Control : Authored.ControlIds)
		{
			Instance->GetLibraryInstance().setControl(0u, Control, 1.0f);
		}
		if (!Rig.Evaluate(*Instance))
		{
			return Outputs;
		}
		const FRL5RigInstance& Values = *Instance;
		const rl5::RigLogic& Library = Rig.GetLibraryRig();
		const pma::ScopedPtr<rl5::Binding> Binding = pma::makeScoped<rl5::Binding>(FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
		bool bBound = true;
		const auto Append = [&Outputs, &Binding, &Values, &bBound](rl5::AddressSpace Space, int32 NumExpected)
		{
			const TConstArrayView<float> Of = Values.GetValues(Space);
			bBound &= static_cast<int32>(Binding->slots().size()) == NumExpected;
			for (const rl5::Slot Slot : Binding->slots())
			{
				const int32 At = static_cast<int32>(rl5::address(Slot, 0, Values.GetLibraryInstance().laneStride()));
				bBound &= Of.IsValidIndex(At);
				Outputs.Add(Of.IsValidIndex(At) ? Of[At] : 0.0f);
			}
		};
		for (const n2io::PersistentId Joint : Authored.JointIds)
		{
			const n2io::PersistentId Ids[FRL5JointMapping::NumAttributes] = {Joint, Joint, Joint, Joint, Joint, Joint, Joint, Joint, Joint, Joint};
			bBound &= static_cast<bool>(Library.bind(Binding.get(), rl5::AddressSpace::Transform, rl5::ConstArrayView<n2io::PersistentId>(Ids, FRL5JointMapping::NumAttributes),
				rl5::ConstArrayView<rl5::JointAttribute>(UE::RL5Module::JointAttributes, FRL5JointMapping::NumAttributes)));
			Append(rl5::AddressSpace::Transform, FRL5JointMapping::NumAttributes);
		}
		bBound &= static_cast<bool>(Library.bind(Binding.get(), rl5::AddressSpace::BlendShapeWeight, rl5::ConstArrayView<n2io::PersistentId>(Authored.ChannelIds, FAuthoredRig::NumControls)));
		Append(rl5::AddressSpace::BlendShapeWeight, FAuthoredRig::NumControls);
		bBound &= static_cast<bool>(Library.bind(Binding.get(), rl5::AddressSpace::AnimatedMap, rl5::ConstArrayView<n2io::PersistentId>(&Authored.AnimatedMapId, 1)));
		Append(rl5::AddressSpace::AnimatedMap, 1);
		return bBound ? Outputs : TArray<float>();
	}

	// Whether Rig's outputs at LOD by the ids of each of Of's rigs are, bit for bit, Whole's: none vacuous.
	inline bool AreTheSameOutputsByIdAt(const FRL5RigLogic& Rig, const FRL5RigLogic& Whole, TConstArrayView<FAuthoredRig> Of, uint32 LOD)
	{
		bool bSame = Of.Num() > 0;
		for (const FAuthoredRig& Authored : Of)
		{
			const TArray<float> Outputs = OutputsByIdAt(Rig, Authored, LOD);
			bSame &= Outputs.Num() > 0 && AreTheSameValues(Outputs, OutputsByIdAt(Whole, Authored, LOD));
		}
		return bSame;
	}

	// Whether Rig's outputs at LOD by the ids of each of Of's rigs hold TallLinearRows: each attribute a row moves holds a
	// delta other than 0, none vacuous. The block of AuthorRigFragment alone leaves each of them at 0.
	inline bool HoldsTheTallLinearRowsAt(const FRL5RigLogic& Rig, TConstArrayView<FAuthoredRig> Of, uint32 LOD)
	{
		bool bHolds = Of.Num() > 0;
		for (const FAuthoredRig& Authored : Of)
		{
			const TArray<float> Outputs = OutputsByIdAt(Rig, Authored, LOD);
			for (const FTallLinearRow& Row : TallLinearRows)
			{
				const int32 Attribute = MakeArrayView(UE::RL5Module::JointAttributes).Find(Row.Attribute);
				const int32 At = Row.Joint * FRL5JointMapping::NumAttributes + Attribute;
				bHolds &= Attribute != INDEX_NONE && Outputs.IsValidIndex(At) && Outputs[At] != 0.0f;
			}
		}
		return bHolds;
	}

	// Whether Rig's output at LOD of Authored's driver joint at MLNetworkAttribute holds AuthorMLNetwork's row: a value
	// other than the neutral's 0.
	inline bool HoldsTheMLNetworkRowAt(const FRL5RigLogic& Rig, const FAuthoredRig& Authored, uint32 LOD)
	{
		const TArray<float> Outputs = OutputsByIdAt(Rig, Authored, LOD);
		const int32 At = FAuthoredRig::DriverJoint * FRL5JointMapping::NumAttributes + MLNetworkAttribute;
		return Outputs.IsValidIndex(At) && Outputs[At] != 0.0f;
	}

	class FObjectIds final : public dna3algo::ObjectEnumerator
	{
	public:
		bool visit(n2io::PersistentId Id, const dna3algo::ObjectSlot& At) override
		{
			Ids.Add(Id);
			return true;
		}

		TArray<n2io::PersistentId> Ids;
	};

	// The finest of Fragment's own LODs a Compute step of Plan names at the rig's LOD; MAX_uint32 where no
	// step names the fragment there.
	inline uint32 FinestEvaluatedLOD(const rl5::EvaluationPlan& Plan, uint32 LOD, const dna3::Fragment& Fragment)
	{
		uint32 Finest = MAX_uint32;
		const rl5::StepList Steps = Plan.steps(LOD);
		for (std::size_t Index = 0; Index < Steps.length(); ++Index)
		{
			const rl5::Step Step = Steps[Index];
			if (Step.type == rl5::StepType::Compute && Step.compilation.assetId == Fragment.assetId() && Step.compilation.fragmentId == Fragment.fragmentId())
			{
				Finest = FMath::Min(Finest, Step.compilation.unitId);
			}
		}
		return Finest;
	}

	// By LOD of Rig, a rig of the library itself over DNA: the meshes active where its plan evaluates each
	// fragment - at the finest of the fragment's own LODs a Compute step of the rig's LOD names, none of a
	// fragment no step names. That is the fragment's own LOD there for a fragment a module compiles a unit
	// of at each of its LODs the rig evaluates it at and it holds a mesh at. Empty for a rig without a plan.
	inline TArray<TArray<n2io::PersistentId>> EvaluatedMeshes(const rl5::RigLogic& Rig, const dna3::DNA& DNA)
	{
		TArray<TArray<n2io::PersistentId>> Meshes;
		const rl5::EvaluationPlan* Plan = Rig.plan();
		if (Plan == nullptr)
		{
			return Meshes;
		}
		Meshes.SetNum(static_cast<int32>(Rig.lods().length()));
		for (int32 LOD = 0; LOD < Meshes.Num(); ++LOD)
		{
			FObjectIds Active;
			for (const dna3::Fragment* Fragment : DNA.fragments())
			{
				const uint32 Finest = FinestEvaluatedLOD(*Plan, static_cast<uint32>(LOD), *Fragment);
				if (Finest != MAX_uint32)
				{
					dna3algo::activeObjects(*Fragment, dna3::objects::Mesh, Finest, &Active);
				}
			}
			Meshes[LOD] = MoveTemp(Active.Ids);
		}
		return Meshes;
	}

	// One entry of Fragment's part members: Part lists Members, objects of ObjectType.
	inline void ListMembers(dna3::Fragment& Fragment, n2io::PersistentId Part, n2io::ObjectType ObjectType, TConstArrayView<n2io::PersistentId> Members)
	{
		const n2io::LengthType Entry = Fragment.partMembers().partIds().length();
		Fragment.partMembers().partIds().resize(Entry + 1u);
		Fragment.partMembers().partIds()[Entry] = Part;
		Fragment.partMembers().objectTypes()[Entry] = ObjectType;
		Fragment.partMembers().memberIds()[Entry].resize(static_cast<n2io::LengthType>(Members.Num()));
		for (int32 Index = 0; Index < Members.Num(); ++Index)
		{
			Fragment.partMembers().memberIds()[Entry][static_cast<n2io::LengthType>(Index)] = Members[Index];
		}
	}

	// A part of Fragment under Parent listing Joint alone: an attachment under it names that one joint as the endpoint
	// its child hangs under, where a parent listing more joints with none given a ChainEnd role names none.
	inline n2io::PersistentId AuthorEndpointPart(dna3::Fragment& Fragment, n2io::PersistentId Parent, n2io::PersistentId Joint)
	{
		const n2io::LengthType Slot = Fragment.parts().ids().length();
		Fragment.parts().ids().resize(Slot + 1u);
		Fragment.parts().parentIds()[Slot] = Parent;
		const n2io::PersistentId Part = Fragment.parts().ids()[Slot];
		const n2io::PersistentId Joints[] = {Joint};
		ListMembers(Fragment, Part, dna3::objects::Joint, Joints);
		return Part;
	}

	// A root part of Fragment listing every object AuthorRigFragment gave Rig: what a composition attaches.
	inline n2io::PersistentId AuthorRootPart(dna3::Fragment& Fragment, const FAuthoredRig& Rig)
	{
		Fragment.parts().ids().resize(1u);
		const n2io::PersistentId Part = Fragment.parts().ids()[0];
		const n2io::PersistentId AnimatedMaps[] = {Rig.AnimatedMapId};
		const n2io::PersistentId Twists[] = {Rig.TwistId};
		const n2io::PersistentId Meshes[] = {Rig.MeshId};
		ListMembers(Fragment, Part, dna3::objects::Joint, Rig.JointIds);
		ListMembers(Fragment, Part, dna3::objects::RawControl, Rig.ControlIds);
		ListMembers(Fragment, Part, dna3::objects::BlendShapeChannel, Rig.ChannelIds);
		ListMembers(Fragment, Part, dna3::objects::AnimatedMap, AnimatedMaps);
		ListMembers(Fragment, Part, dna3::objects::Twist, Twists);
		ListMembers(Fragment, Part, dna3::objects::Mesh, Meshes);
		return Part;
	}

	// A character of two DNA3 assets under one composition, and a third asset the composition does not
	// name. The composing asset, 1, is AuthorRig's rig declaring two LODs and holds the composition; the
	// member, 2, is the same rig named behind "body_", declaring five LODs, its objects stored at unit 3
	// - its joints active at its LODs 0 to 3, its mesh at its LOD 3 alone, nothing at its LOD 4 - and
	// attached under the composing asset's root joint, which a part under its root part lists alone; the
	// composition pairs the character's LODs 0 and 1 with the member's 3 and 4. The third, 3, is the rig
	// named behind "other_", its objects at its unit 0.
	struct FComposedRig
	{
		enum EAssets : uint32
		{
			Composing = 1u << 0,
			Member = 1u << 1,
			Unnamed = 1u << 2,
		};

		static constexpr uint32 NumLODs = 2;
		static constexpr uint32 NumMemberLODs = 5;
		static constexpr uint32 MemberUnit = 3;
		static constexpr n2io::UnitId MemberLODs[NumLODs] = {3u, 4u};

		// Of the assets asked for, in the order composing, member, unnamed.
		TSharedPtr<FDNA3Image> Image;
		// The same id whichever assets the image holds.
		n2io::PersistentId Composition;
		// A second composition of the same two assets where one is asked for: null otherwise.
		n2io::PersistentId SecondComposition;
		// The composing asset's, the member's, the unnamed asset's.
		FAuthoredRig Rigs[3];
	};

	// MemberUnit and MemberLODs (optional): the member's objects stored at another of its units, the
	// character's LODs paired with other LODs of the member. Known is ToImage's. SecondMemberLODs (optional):
	// a second composition, "second", of the same attachments, pairing the character's LODs with those. AuthorMore
	// (optional) adds to the composing asset's fragment and to the member's, each handed the unit its objects are stored at.
	// NumLODs, NumMemberLODs and ComposingUnit (optional): the composing asset's and the member's LOD counts in place of
	// FComposedRig's, MemberLODs and SecondMemberLODs one LOD of the member for each of the character's NumLODs, and the
	// composing asset's objects stored at its unit ComposingUnit. NumUnnamedLODs (optional): the unnamed asset's LOD count, one
	// where none is given.
	inline FComposedRig AuthorComposedRig(FAutomationTestBase& Test, uint32 Assets, uint32 MemberUnit = FComposedRig::MemberUnit,
		TConstArrayView<n2io::UnitId> MemberLODs = FComposedRig::MemberLODs, const FKnownIssue* Known = nullptr,
		TConstArrayView<n2io::UnitId> SecondMemberLODs = TConstArrayView<n2io::UnitId>(), TFunction<void(dna3::Fragment&, uint32)> AuthorMore = nullptr,
		uint32 NumLODs = FComposedRig::NumLODs, uint32 NumMemberLODs = FComposedRig::NumMemberLODs, uint32 ComposingUnit = 0u, uint32 NumUnnamedLODs = 1u)
	{
		FComposedRig Rig;
		auto Composing = AuthorRigFragment(Rig.Rigs[0], 1u, 0u, NumLODs, ComposingUnit, TEXT(""));
		auto Member = AuthorRigFragment(Rig.Rigs[1], 2u, 0u, NumMemberLODs, MemberUnit, TEXT("body_"));
		auto Unnamed = AuthorRigFragment(Rig.Rigs[2], 3u, 0u, NumUnnamedLODs, 0u, TEXT("other_"));
		if (AuthorMore)
		{
			AuthorMore(*Composing, ComposingUnit);
			AuthorMore(*Member, MemberUnit);
		}
		const n2io::PersistentId ComposingPart = AuthorRootPart(*Composing, Rig.Rigs[0]);
		const n2io::PersistentId MemberPart = AuthorRootPart(*Member, Rig.Rigs[1]);
		AuthorRootPart(*Unnamed, Rig.Rigs[2]);
		const n2io::PersistentId Endpoint = AuthorEndpointPart(*Composing, ComposingPart, Rig.Rigs[0].JointIds[0]);
		{
			const uint32 NumCompositions = SecondMemberLODs.Num() > 0 ? 2u : 1u;
			Composing->compositions().ids().resize(NumCompositions);
			Rig.Composition = Composing->compositions().ids()[0];
			// The children are parallel to the parents, the member LODs to the member assets.
			const n2io::PersistentId Parents[] = {n2io::PersistentId(), Endpoint};
			const n2io::AssetId MemberAssets[] = {static_cast<n2io::AssetId>(2u)};
			for (uint32 Index = 0; Index < NumCompositions; ++Index)
			{
				SetText(Composing->compositions().names()[Index], Index == 0 ? TEXT("whole") : TEXT("second"));
				SetList(Composing->compositions().attachmentParentPartIds()[Index], Parents);
				Composing->compositions().attachmentChildPartIds()[Index][0] = ComposingPart;
				Composing->compositions().attachmentChildPartIds()[Index][1] = MemberPart;
				SetList(Composing->compositions().memberAssetIds()[Index], MemberAssets);
				SetList(Composing->compositions().memberLods()[Index][0], Index == 0 ? MemberLODs : SecondMemberLODs);
			}
			if (NumCompositions == 2u)
			{
				Rig.SecondComposition = Composing->compositions().ids()[1];
			}
		}
		auto DNA = pma::makeScoped<dna3::DNA>(FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
		bool bAttached = true;
		if ((Assets & FComposedRig::Composing) != 0)
		{
			bAttached = static_cast<bool>(DNA->attach(std::move(Composing))) && bAttached;
		}
		if ((Assets & FComposedRig::Member) != 0)
		{
			bAttached = static_cast<bool>(DNA->attach(std::move(Member))) && bAttached;
		}
		if ((Assets & FComposedRig::Unnamed) != 0)
		{
			bAttached = static_cast<bool>(DNA->attach(std::move(Unnamed))) && bAttached;
		}
		if (!bAttached)
		{
			Test.AddError(TEXT("an authored fragment does not attach"));
			return Rig;
		}
		Rig.Image = ToImage(Test, *DNA, Known);
		return Rig;
	}
}
