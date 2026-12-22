// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "RL5MeshNames.h"

#include "DNA3Image.h"
#include "RL5AnimNodeFixture.h"
#include "RL5AuthoredRig.h"
#include "RL5Configuration.h"
#include "RL5MeshMapping.h"
#include "RL5RigLogic.h"
#include "RL5StreamedImage.h"

#include "CoreMinimal.h"
#include "Misc/AutomationTest.h"
#include "Misc/Guid.h"
#include "Templates/Function.h"

#include <dna3/Fragment.h>
#include <n2io/PersistentId.h>
#include <riglogic5/riglogic/RigLogic.h>

namespace UE::RL5Module::MeshNamesTests
{
	using namespace UE::RL5Module::Tests;

	// Where the record's payload begins: behind the form byte, the two keys, the number of LODs and the payload's digest.
	constexpr int32 PayloadAt = 1 + 8 + 8 + 4 + 8;

	// The record's fixed head: the payload's start and the five defined numbers.
	constexpr int32 HeadBytes = PayloadAt + 5 * 4;

	// Where each list of a record begins: the offset of its count.
	struct FRecordLayout
	{
		explicit FRecordLayout(const FRL5MeshNames& Names)
			: Joints(HeadBytes)
			, PairMeshes(Joints + 4 + 20 * Names.Joints.Num())
			, MorphTargets(PairMeshes + 4 + 16 * Names.PairMeshes.Num())
			, AnimatedMaps(MorphTargets + 4 + 24 * Names.MorphTargets.Num())
		{
		}

		int32 Joints;
		int32 PairMeshes;
		int32 MorphTargets;
		int32 AnimatedMaps;
	};

	// Whether Verdict is a refusal by Refusal.
	bool IsRefusedBy(const FRL5RecordVerdict& Verdict, ERL5RecordRefusal Refusal)
	{
		return Verdict.HasError() && Verdict.GetError() == Refusal;
	}

	void SetU32(TArray<uint8>& Bytes, int32 At, uint32 Value)
	{
		for (int32 Index = 0; Index < 4; ++Index)
		{
			Bytes[At + Index] = static_cast<uint8>(Value >> (8 * Index));
		}
	}

	// The payload's digest written again over the bytes as they are: a change behind it reaches the bounds it is made for.
	void Reseal(TArray<uint8>& Bytes)
	{
		const uint64 Digest = UE::RL5Module::Private::RecordPayloadDigestOf(TConstArrayView<uint8>(Bytes).RightChop(PayloadAt));
		for (int32 Index = 0; Index < 8; ++Index)
		{
			Bytes[PayloadAt - 8 + Index] = static_cast<uint8>(Digest >> (8 * Index));
		}
	}

	// A rig, a mesh's capture, the names Resolve made of them and their record under the image's and the mesh's keys.
	struct FRecordFixture
	{
		bool Build(FAutomationTestBase& Test, const FAuthoredRig& Authored, const USkeletalMesh& Mesh, uint32 NumLODs)
		{
			Rig = Authored.Image.IsValid() ? ValueOrNull(FRL5RigLogic::Create(Authored.Image->TryLock(), FRL5Configuration())) : nullptr;
			if (!Test.TestTrue(TEXT("the authored rig compiles with its LODs"), Rig.IsValid() && Rig->GetLibraryRig().lods().length() == NumLODs))
			{
				return false;
			}
			const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Locked = Authored.Image->TryLock();
			const TOptional<uint64> OfRig = UE::RL5Module::Private::RigNamesDigestOf(Locked, n2io::PersistentId(), NumLODs);
			if (!Test.TestTrue(TEXT("the image's names are keyed"), OfRig.IsSet()))
			{
				return false;
			}
			RigDigest = OfRig.GetValue();
			Capture = FRL5MeshCapture::Read(Mesh);
			Resolved = FRL5MeshNames::Resolve(FRL5RigNames::Read(Locked, NumLODs, n2io::PersistentId()), *Capture);
			Bytes = Resolved.ToCooked(RigDigest, *Capture);
			LODs = NumLODs;
			return Test.TestFalse(TEXT("the names are written"), Bytes.IsEmpty());
		}

		FRL5RecordVerdict Parse(TConstArrayView<uint8> Of) const
		{
			return FRL5MeshNames::FromCooked(Of, RigDigest, *Capture, LODs);
		}

		TSharedPtr<FRL5RigLogic> Rig;
		TSharedPtr<const FRL5MeshCapture> Capture;
		FRL5MeshNames Resolved;
		TArray<uint8> Bytes;
		uint64 RigDigest = 0;
		uint32 LODs = 0;
	};

	// The rig with three meshes and five pairs, one pair on no morph target of the mesh.
	FAuthoredRig AuthorThreeMeshes(FAutomationTestBase& Test)
	{
		return AuthorRig(Test, 2u, [](dna3::Fragment& Fragment)
		{
			auto Meshes = Fragment.meshes(0u);
			Meshes.ids().resize(3u);
			SetText(Meshes.names()[1], TEXT("teeth_lod0_mesh"));
			SetText(Meshes.names()[2], TEXT("eye_lod0_mesh"));
			const n2io::PersistentId Teeth = Meshes.ids()[1];
			const n2io::PersistentId Eye = Meshes.ids()[2];
			auto Channels = Fragment.blendShapeChannels(0u);
			const n2io::PersistentId JawOpen = Channels.ids()[0];
			const n2io::PersistentId BrowUp = Channels.ids()[1];
			auto Pairs = Fragment.meshBlendShapeChannelMappings(0u).mappings();
			Pairs.resize(5u);
			Pairs[2] = dna3::MeshBlendShapeChannelMapping{Teeth, JawOpen};
			Pairs[3] = dna3::MeshBlendShapeChannelMapping{Eye, JawOpen};
			Pairs[4] = dna3::MeshBlendShapeChannelMapping{Eye, BrowUp};
		});
	}

	void BuildThreeMeshesMesh(FAnimNodeFixture& Fixture)
	{
		const TCHAR* const Unprefixed[] = {TEXT("")};
		const FName MoreMorphTargets[] = {FName(TEXT("teeth_lod0_mesh__jawOpen")), FName(TEXT("eye_lod0_mesh__jawOpen"))};
		Fixture.BuildSkeletalMesh(Unprefixed, MoreMorphTargets);
	}
}

// A mesh's key, pinned by value over a capture of two bones, the second None, and one morph target: FNV-1a 64 of 02 00
// 00 00, 01 00 00 00, then 04 00 00 00 "root", 00 00 00 00, 03 00 00 00 "jaw". The case of a name keys nothing; two
// bones swapped, a morph target renamed and a bone added each key another.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5MeshNamesAMeshIsKeyedByItsNamesText,
	"RigLogic5.RL5.MeshNames.AMeshIsKeyedByTheTextOfItsBoneAndMorphTargetNames",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5MeshNamesAMeshIsKeyedByItsNamesText::RunTest(const FString& Parameters)
{
	using UE::RL5Module::Private::MeshNamesDigestOf;

	FRL5MeshCapture Mesh;
	Mesh.BoneNames = {FName(TEXT("Root")), FName()};
	Mesh.MorphTargets = {FName(TEXT("Jaw"))};
	const uint64 Key = MeshNamesDigestOf(Mesh);
	TestTrue(TEXT("the key of two bones, Root and None, and the morph target Jaw"), Key == 0x82BB78C56A4D3189ull);

	FRL5MeshCapture OtherCase = Mesh;
	OtherCase.BoneNames[0] = FName(TEXT("ROOT"));
	TestTrue(TEXT("a name in another case keys the same"), MeshNamesDigestOf(OtherCase) == Key);
	FRL5MeshCapture Swapped = Mesh;
	Swapped.BoneNames = {FName(), FName(TEXT("Root"))};
	TestTrue(TEXT("two bones swapped key another"), MeshNamesDigestOf(Swapped) != Key);
	FRL5MeshCapture Renamed = Mesh;
	Renamed.MorphTargets[0] = FName(TEXT("Jaw2"));
	TestTrue(TEXT("a morph target renamed keys another"), MeshNamesDigestOf(Renamed) != Key);
	FRL5MeshCapture Added = Mesh;
	Added.BoneNames.Add(FName());
	TestTrue(TEXT("a bone added keys another"), MeshNamesDigestOf(Added) != Key);
	return true;
}

// An image's names are keyed by what they are read from: the same image keys the same; another number of LODs, another
// composition, a joint renamed and another descriptor each key another.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5MeshNamesAnImagesNamesAreKeyedByTheirUnits,
	"RigLogic5.RL5.MeshNames.AnImagesNamesAreKeyedByTheUnitsTheyAreReadFrom",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5MeshNamesAnImagesNamesAreKeyedByTheirUnits::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;
	using UE::RL5Module::Private::RigNamesDigestOf;

	const FAuthoredRig Authored = AuthorRig(*this, 2u);
	const FAuthoredRig Again = AuthorRig(*this, 2u);
	const FAuthoredRig JointRenamed = AuthorRig(*this, 2u, [](dna3::Fragment& Fragment) { SetText(Fragment.joints(0u).names()[1], TEXT("jaw_renamed")); });
	const FAuthoredRig DescriptorChanged = AuthorRig(*this, 2u, [](dna3::Fragment& Fragment) { SetText(Fragment.descriptor().assetName(), TEXT("another rig")); });
	if (!Authored.Image.IsValid() || !Again.Image.IsValid() || !JointRenamed.Image.IsValid() || !DescriptorChanged.Image.IsValid())
	{
		return false;
	}
	const TOptional<uint64> Key = RigNamesDigestOf(Authored.Image->TryLock(), n2io::PersistentId(), 2u);
	if (!TestTrue(TEXT("the image's names are keyed"), Key.IsSet()))
	{
		return false;
	}
	TestTrue(TEXT("the same image keys the same"), RigNamesDigestOf(Authored.Image->TryLock(), n2io::PersistentId(), 2u) == Key);
	TestTrue(TEXT("an image authored alike keys the same"), RigNamesDigestOf(Again.Image->TryLock(), n2io::PersistentId(), 2u) == Key);
	TestTrue(TEXT("another number of LODs keys another"), RigNamesDigestOf(Authored.Image->TryLock(), n2io::PersistentId(), 1u) != Key);
	TestTrue(TEXT("another composition keys another"), RigNamesDigestOf(Authored.Image->TryLock(), n2io::PersistentId(1u, 1u), 2u) != Key);
	TestTrue(TEXT("a joint renamed keys another"), RigNamesDigestOf(JointRenamed.Image->TryLock(), n2io::PersistentId(), 2u) != Key);
	TestTrue(TEXT("another descriptor keys another"), RigNamesDigestOf(DescriptorChanged.Image->TryLock(), n2io::PersistentId(), 2u) != Key);
	return true;
}

// The record of a mesh's names parses to names a mapping binds as it binds Resolve's, table for table from every first
// LOD; written twice its bytes are equal, and parsed and written again they are byte-equal. Over the authored rig on
// its mesh, the rig with two mesh regions, and the rig with three meshes whose one pair is on no morph target. A joint's
// bone and a pair's morph target come out of the parse by value.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5MeshNamesARecordParsesToTheNamesResolveMade,
	"RigLogic5.RL5.MeshNames.ARecordParsesToNamesAMappingBindsAsItBindsResolves",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5MeshNamesARecordParsesToTheNamesResolveMade::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::MeshNamesTests;

	const auto RoundTrips = [this](const FRecordFixture& Record, const TCHAR* Of)
	{
		const FRL5RecordVerdict Verdict = Record.Parse(Record.Bytes);
		if (!TestTrue(*FString::Printf(TEXT("%s: the record parses"), Of), Verdict.HasValue()))
		{
			return;
		}
		const TSharedRef<const FRL5MeshNames>& Parsed = Verdict.GetValue();
		TestTrue(*FString::Printf(TEXT("%s: written twice, the bytes are equal"), Of), Record.Resolved.ToCooked(Record.RigDigest, *Record.Capture) == Record.Bytes);
		TestTrue(*FString::Printf(TEXT("%s: parsed and written again, the bytes are equal"), Of), Parsed->ToCooked(Record.RigDigest, *Record.Capture) == Record.Bytes);
		const rl5::EvaluationPlan& Plan = *Record.Rig->GetLibraryRig().plan();
		for (uint32 FirstLOD = 0; FirstLOD < Record.LODs; ++FirstLOD)
		{
			TestTrue(*FString::Printf(TEXT("%s: from LOD %u the mapping of the parsed names is the mapping of Resolve's, table for table"), Of, FirstLOD),
				SameTables(*FRL5MeshMapping::Create(*Record.Rig, Plan, *Parsed, *Record.Capture, FRL5RigLOD{FirstLOD}), *FRL5MeshMapping::Create(*Record.Rig, Plan, Record.Resolved, *Record.Capture, FRL5RigLOD{FirstLOD})));
		}
	};

	{
		FAnimNodeFixture Fixture;
		FRecordFixture Record;
		if (Fixture.BuildMesh(*this, false, 2u) && Record.Build(*this, Fixture.Rig, *Fixture.Mesh, 2u))
		{
			RoundTrips(Record, TEXT("the authored rig"));
			const FRL5RecordVerdict Verdict = Record.Parse(Record.Bytes);
			const TSharedPtr<const FRL5MeshNames> Parsed = Verdict.HasValue() ? Verdict.GetValue().ToSharedPtr() : nullptr;
			if (Parsed.IsValid() && TestEqual(TEXT("the authored rig: every joint is parsed"), Parsed->Joints.Num(), FAuthoredRig::NumJoints)
				&& TestEqual(TEXT("the authored rig: every pair is parsed"), Parsed->MorphTargets.Num(), FAuthoredRig::NumControls))
			{
				const FRL5MeshNames::FJoint& Driver = Parsed->Joints[FAuthoredRig::DriverJoint];
				TestTrue(TEXT("the authored rig: the driver joint is parsed by id on the bone named driver"),
					Driver.Id == Fixture.Rig.JointIds[FAuthoredRig::DriverJoint] && Record.Capture->BoneNames[Driver.Bone] == FName(TEXT("driver")) && !Driver.bRoot && Parsed->Joints[0].bRoot);
				const FRL5MeshNames::FMorphTarget& BrowUp = Parsed->MorphTargets[1];
				TestTrue(TEXT("the authored rig: the second pair is parsed on the morph target head_lod0_mesh__browUp"),
					BrowUp.Channel == Fixture.Rig.ChannelIds[1] && Record.Capture->MorphTargets[BrowUp.MorphTarget] == FAuthoredRig::MorphTargetCurves()[1]);
			}
		}
	}
	{
		FAnimNodeFixture Fixture;
		FRecordFixture Record;
		const FAuthoredRig Regions = AuthorRig(*this, 1u, [](dna3::Fragment& Fragment)
		{
			auto Each = Fragment.meshRegions(0u);
			Each.ids().resize(2u);
			for (n2io::LengthType Region = 0; Region < 2u; ++Region)
			{
				Each.meshIds()[Region] = Fragment.meshes(0u).ids()[0];
			}
			SetText(Each.names()[0], TEXT("brow"));
			SetText(Each.names()[1], TEXT("jaw"));
		});
		if (Fixture.BuildMesh(*this, false) && Record.Build(*this, Regions, *Fixture.Mesh, 1u)
			&& TestEqual(TEXT("the rig with mesh regions: both are on curves"), Record.Resolved.MeshRegions.Num(), 2))
		{
			RoundTrips(Record, TEXT("the rig with mesh regions"));
		}
	}
	{
		FAnimNodeFixture Fixture;
		FRecordFixture Record;
		const FAuthoredRig ThreeMeshes = AuthorThreeMeshes(*this);
		BuildThreeMeshesMesh(Fixture);
		if (Record.Build(*this, ThreeMeshes, *Fixture.Mesh, 2u)
			&& TestTrue(TEXT("the rig with three meshes: three pair meshes, four pairs on morph targets"), Record.Resolved.PairMeshes.Num() == 3 && Record.Resolved.MorphTargets.Num() == 4))
		{
			RoundTrips(Record, TEXT("the rig with three meshes"));
		}
	}
	return true;
}

// A record is refused, by the refusal that names why and with nothing else changed: Malformed at every prefix of its
// bytes, Form at every other form byte and as a record of the earlier form, which carries no payload digest, RigKey under
// another rig key or number of LODs, MeshKey under another mesh key; Malformed at the top bit of any byte from the
// payload's digest on, a joint's root bit among them, which parses turned once the digest is written again over it; the
// digest written again over each change below, Malformed with a byte left over, with a bone, a morph target and a pair
// mesh index each at its length, with a None morph target, pair meshes out of order, a count past the bytes, a curve of
// no text, with a NUL or of text that is no UTF-8, and a bit set past the last mesh. A record refused behind its curves
// adds no name to the pool; a curve of well-formed text past ASCII parses. The rig with three meshes on its mesh.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5MeshNamesARecordThatDoesNotFitIsRefused,
	"RigLogic5.RL5.MeshNames.ARecordThatDoesNotFitItsKeysOrItsMeshIsRefusedAndChangesNothing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5MeshNamesARecordThatDoesNotFitIsRefused::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::MeshNamesTests;

	FAnimNodeFixture Fixture;
	FRecordFixture Record;
	const FAuthoredRig ThreeMeshes = AuthorThreeMeshes(*this);
	BuildThreeMeshesMesh(Fixture);
	if (!Record.Build(*this, ThreeMeshes, *Fixture.Mesh, 2u))
	{
		return false;
	}
	const FRL5MeshNames& Names = Record.Resolved;
	if (!TestTrue(TEXT("the record names joints, three pair meshes, morph targets and the curves of an animated map"),
		Names.Joints.Num() > 0 && Names.PairMeshes.Num() == 3 && Names.MorphTargets.Num() > 0 && Names.AnimatedMaps.Num() > 0))
	{
		return false;
	}
	const TArray<uint8> Original = Record.Bytes;
	const TArray<FName> BoneNames = Record.Capture->BoneNames;
	const TArray<FName> MorphTargets = Record.Capture->MorphTargets;
	const FRecordLayout Layout(Names);

	int32 NumPrefixesMalformed = 0;
	for (int32 Length = 0; Length < Original.Num(); ++Length)
	{
		NumPrefixesMalformed += IsRefusedBy(Record.Parse(TConstArrayView<uint8>(Original.GetData(), Length)), ERL5RecordRefusal::Malformed) ? 1 : 0;
	}
	TestEqual(TEXT("every prefix of the bytes is refused as Malformed"), NumPrefixesMalformed, Original.Num());
	int32 NumOtherForms = 0;
	for (int32 Form = 0; Form < 256; ++Form)
	{
		TArray<uint8> Bytes = Original;
		Bytes[0] = static_cast<uint8>(Form);
		NumOtherForms += Form != FRL5MeshNames::CookedForm && IsRefusedBy(Record.Parse(Bytes), ERL5RecordRefusal::Form) ? 1 : 0;
	}
	TestEqual(TEXT("each of the 255 other form bytes is refused by its form"), NumOtherForms, 255);
	{
		TArray<uint8> Earlier = Original;
		Earlier.RemoveAt(PayloadAt - 8, 8);
		Earlier[0] = static_cast<uint8>(FRL5MeshNames::CookedForm - 1);
		TestTrue(TEXT("a record of the earlier form, no payload digest in it, is refused by its form"), IsRefusedBy(Record.Parse(Earlier), ERL5RecordRefusal::Form));
	}
	int32 NumTopBitsMalformed = 0;
	for (int32 At = PayloadAt - 8; At < Original.Num(); ++At)
	{
		TArray<uint8> Bytes = Original;
		Bytes[At] = static_cast<uint8>(Bytes[At] ^ 0x80u);
		NumTopBitsMalformed += IsRefusedBy(Record.Parse(Bytes), ERL5RecordRefusal::Malformed) ? 1 : 0;
	}
	TestEqual(TEXT("the top bit of each byte from the payload's digest on, turned, is refused as Malformed"), NumTopBitsMalformed, Original.Num() - (PayloadAt - 8));
	{
		// Bit 31 of the first joint's word: no bound reads it.
		const int32 RootByte = Layout.Joints + 4 + 16 + 3;
		TArray<uint8> Bytes = Original;
		Bytes[RootByte] = static_cast<uint8>(Bytes[RootByte] ^ 0x80u);
		TestTrue(TEXT("a joint's root bit turned is refused as Malformed"), IsRefusedBy(Record.Parse(Bytes), ERL5RecordRefusal::Malformed));
		Reseal(Bytes);
		const FRL5RecordVerdict Resealed = Record.Parse(Bytes);
		TestTrue(TEXT("a joint's root bit turned, the digest written again over it, parses with that joint's root bit turned"),
			Resealed.HasValue() && Resealed.GetValue()->Joints[0].bRoot != Names.Joints[0].bRoot);
	}
	TestTrue(TEXT("another rig key is refused by the rig key"), IsRefusedBy(FRL5MeshNames::FromCooked(Original, Record.RigDigest + 1u, *Record.Capture, Record.LODs), ERL5RecordRefusal::RigKey));
	TestTrue(TEXT("another number of LODs is refused by the rig key"), IsRefusedBy(FRL5MeshNames::FromCooked(Original, Record.RigDigest, *Record.Capture, Record.LODs + 1u), ERL5RecordRefusal::RigKey));
	{
		// The same numbers of bones and morph targets, every index in bounds: the key alone distinguishes the mesh.
		FRL5MeshCapture Renamed = *Record.Capture;
		Renamed.BoneNames[0] = FName(TEXT("a_bone_of_another_name"));
		TestTrue(TEXT("a mesh with a bone renamed is refused by the mesh key"), IsRefusedBy(FRL5MeshNames::FromCooked(Original, Record.RigDigest, Renamed, Record.LODs), ERL5RecordRefusal::MeshKey));
	}

	const auto Refused = [this, &Record, &Original](const TCHAR* What, TFunctionRef<void(TArray<uint8>&)> Mutate)
	{
		TArray<uint8> Bytes = Original;
		Mutate(Bytes);
		Reseal(Bytes);
		TestTrue(*FString::Printf(TEXT("%s: refused as Malformed"), What), IsRefusedBy(Record.Parse(Bytes), ERL5RecordRefusal::Malformed));
	};
	Refused(TEXT("a byte left over"), [](TArray<uint8>& Bytes) { Bytes.Add(0u); });
	Refused(TEXT("a bone at the mesh's number of bones"), [&Layout, &BoneNames](TArray<uint8>& Bytes) { SetU32(Bytes, Layout.Joints + 4 + 16, static_cast<uint32>(BoneNames.Num())); });
	Refused(TEXT("a pair mesh at the number of pair meshes"), [&Layout, &Names](TArray<uint8>& Bytes) { SetU32(Bytes, Layout.MorphTargets + 4 + 16, static_cast<uint32>(Names.PairMeshes.Num())); });
	Refused(TEXT("a morph target at the mesh's number of morph targets"), [&Layout, &MorphTargets](TArray<uint8>& Bytes) { SetU32(Bytes, Layout.MorphTargets + 4 + 20, static_cast<uint32>(MorphTargets.Num())); });
	Refused(TEXT("pair meshes out of order"), [&Layout](TArray<uint8>& Bytes)
	{
		for (int32 Byte = 0; Byte < 16; ++Byte)
		{
			Swap(Bytes[Layout.PairMeshes + 4 + Byte], Bytes[Layout.PairMeshes + 4 + 16 + Byte]);
		}
	});
	Refused(TEXT("a count of joints past the bytes"), [&Layout](TArray<uint8>& Bytes) { SetU32(Bytes, Layout.Joints, 0xFFFFFFFFu); });
	Refused(TEXT("more joints than the names define"), [&Names](TArray<uint8>& Bytes) { SetU32(Bytes, PayloadAt, static_cast<uint32>(Names.Joints.Num() - 1)); });
	Refused(TEXT("an animated map's curve of no text"), [&Layout](TArray<uint8>& Bytes)
	{
		Bytes[Layout.AnimatedMaps + 4 + 16] = 0u;
		Bytes[Layout.AnimatedMaps + 4 + 17] = 0u;
	});
	Refused(TEXT("an animated map's curve with a NUL"), [&Layout](TArray<uint8>& Bytes) { Bytes[Layout.AnimatedMaps + 4 + 18] = 0u; });
	// Three pair meshes: the last row's one byte holds them at bits 0 to 2.
	Refused(TEXT("a bit set past the last mesh"), [](TArray<uint8>& Bytes) { Bytes.Last() = static_cast<uint8>(Bytes.Last() | 0x80u); });
	Refused(TEXT("an animated map's curve of text that is no UTF-8"), [&Layout](TArray<uint8>& Bytes) { Bytes[Layout.AnimatedMaps + 4 + 18] = 0xFFu; });
	const int32 TextLength = Original[Layout.AnimatedMaps + 4 + 16] | (Original[Layout.AnimatedMaps + 4 + 17] << 8);
	{
		// The first animated map's text made fresh for the run, so the pool cannot hold it ahead of the parse.
		FString Fresh;
		while (Fresh.Len() < TextLength)
		{
			Fresh += FGuid::NewGuid().ToString(EGuidFormats::Digits);
		}
		Fresh.LeftInline(TextLength);
		TArray<uint8> Bytes = Original;
		for (int32 At = 0; At < TextLength; ++At)
		{
			Bytes[Layout.AnimatedMaps + 4 + 18 + At] = static_cast<uint8>(Fresh[At]);
		}
		Bytes.Add(0u);
		Reseal(Bytes);
		if (TestTrue(TEXT("the fresh text is in no name ahead of the parse"), FName(*Fresh, FNAME_Find).IsNone()))
		{
			TestTrue(TEXT("a record with a fresh curve and a byte left over is refused as Malformed"), IsRefusedBy(Record.Parse(Bytes), ERL5RecordRefusal::Malformed));
			TestTrue(TEXT("a record refused behind its curves leaves the name pool as it was"), FName(*Fresh, FNAME_Find).IsNone());
		}
	}
	if (TestTrue(TEXT("the first animated map's text is two bytes at least"), TextLength >= 2))
	{
		TArray<uint8> Bytes = Original;
		Bytes[Layout.AnimatedMaps + 4 + 18] = 0xC3u;
		Bytes[Layout.AnimatedMaps + 4 + 19] = 0xA9u;
		Reseal(Bytes);
		TestTrue(TEXT("a curve of well-formed text past ASCII parses"), Record.Parse(Bytes).HasValue());
	}

	// The morph target the first matched pair is on, None in a capture the record is keyed to: the key fits, the bound refuses.
	{
		FRL5MeshCapture WithANone = *Record.Capture;
		WithANone.MorphTargets[Names.MorphTargets[0].MorphTarget] = FName();
		TestTrue(TEXT("a morph target that is None is refused as Malformed"), IsRefusedBy(FRL5MeshNames::FromCooked(Names.ToCooked(Record.RigDigest, WithANone), Record.RigDigest, WithANone, Record.LODs), ERL5RecordRefusal::Malformed));
	}

	TestTrue(TEXT("the refusals change nothing: the record parses as it did, and the capture is as it was"),
		Record.Bytes == Original && Record.Parse(Original).HasValue() && Record.Capture->BoneNames == BoneNames && Record.Capture->MorphTargets == MorphTargets);
	return true;
}

// A mesh's record under a rig's key: NoRecord where the mesh carries none, key or not; NoKey where it carries one and the
// image's names are keyed by none; else FromCooked's verdict, the names parsed. The authored rig on its mesh.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5MeshNamesARecordOfAMeshNamesWhyNone,
	"RigLogic5.RL5.MeshNames.AMeshsRecordUnderARigsKeyIsRefusedAsNoRecordOrNoKeyElseParsed",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5MeshNamesARecordOfAMeshNamesWhyNone::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::MeshNamesTests;
	using UE::RL5Module::Private::RecordOf;

	FAnimNodeFixture Fixture;
	FRecordFixture Record;
	if (!Fixture.BuildMesh(*this, false, 2u) || !Record.Build(*this, Fixture.Rig, *Fixture.Mesh, 2u))
	{
		return false;
	}
	const TOptional<FRL5RecordKey> Key(FRL5RecordKey{Record.RigDigest, Record.LODs});
	FRL5MeshCapture Carrying = *Record.Capture;
	Carrying.CookedNames = MakeShared<TArray<uint8>>(Record.Bytes);
	TestTrue(TEXT("a mesh that carries no record, under the key: NoRecord"), IsRefusedBy(RecordOf(*Record.Capture, Key), ERL5RecordRefusal::NoRecord));
	TestTrue(TEXT("a mesh that carries no record, under no key: NoRecord"), IsRefusedBy(RecordOf(*Record.Capture, TOptional<FRL5RecordKey>()), ERL5RecordRefusal::NoRecord));
	TestTrue(TEXT("a mesh that carries its record, under no key: NoKey"), IsRefusedBy(RecordOf(Carrying, TOptional<FRL5RecordKey>()), ERL5RecordRefusal::NoKey));
	const FRL5RecordVerdict Parsed = RecordOf(Carrying, Key);
	TestTrue(TEXT("a mesh that carries its record, under the key: the names, written again byte for byte"),
		Parsed.HasValue() && Parsed.GetValue()->ToCooked(Record.RigDigest, Carrying) == Record.Bytes);
	return true;
}

#endif
