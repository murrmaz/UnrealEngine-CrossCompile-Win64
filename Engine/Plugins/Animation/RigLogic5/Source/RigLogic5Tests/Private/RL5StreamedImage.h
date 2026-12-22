// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "DNA3Asset.h"
#include "DNA3AssetCustomVersion.h"
#include "DNA3AssetImportData.h"
#include "DNA3AssetUserData.h"
#include "DNA3AssetTestSeam.h"
#include "DNA3ByteSource.h"
#include "DNA3Image.h"
#include "AnimNode_RL5.h"
#include "AnimNode_RL5Binding.h"
#include "DNA3ImageBulkData.h"
#include "DNA3Module.h"
#include "DNA3RigLODs.h"
#include "RL5AuthoredRig.h"
#include "RL5Configuration.h"
#include "RL5MeshMapping.h"
#include "RL5MeshNames.h"
#include "RL5Module.h"
#include "RL5Residency.h"
#include "RL5RigLogic.h"
#include "RL5Settings.h"
#include "RL5SharedRig.h"
#include "RL5SharedRigsTestSeam.h"
#include "RL5StoredAsset.h"
#include "RigLogic5TestsModule.h"

#include "CoreMinimal.h"
#include "Async/Fundamental/Scheduler.h"
#include "Async/TaskGraphInterfaces.h"
#include "Containers/ArrayView.h"
#include "Engine/Engine.h"
#include "Engine/EngineBaseTypes.h"
#include "Engine/SkeletalMesh.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformProperties.h"
#include "HAL/PlatformTime.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/Optional.h"
#include "Misc/PackageName.h"
#include "Modules/ModuleManager.h"
#include "Serialization/ArchiveSavePackageData.h"
#include "Serialization/MemoryWriter.h"
#include "Serialization/ObjectAndNameAsStringProxyArchive.h"
#include "Templates/Function.h"
#include "UObject/ArchiveCookContext.h"
#include "UObject/GarbageCollection.h"
#include "UObject/Linker.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/WeakObjectPtrTemplates.h"

#include <dna3/DNA.h>
#include <dna3/Filters.h>
#include <dna3/Fragment.h>
#include <dna3/Views.h>
#include <n2io/Filter.h>
#include <n2io/Manifest.h>
#include <n2io/PersistentId.h>
#include <n2io/Streaming.h>
#include <n2io/Unit.h>
#include <n2io/Utils.h>

namespace UE::RL5Module::Tests
{
	inline TArray<TPair<FName, int32>> ElementsOf(const FRL5MeshMapping::FIndexedCurve& Curve)
	{
		TArray<TPair<FName, int32>> Elements;
		Curve.ForEachElement([&Elements](const UE::Anim::FCurveElementIndexed& Element)
		{
			Elements.Add(TPair<FName, int32>(Element.Name, Element.Index));
		});
		return Elements;
	}

	// The written curves of a kind, by the flag it sets (MorphTarget or Material): name and the slot written, the animated
	// map's for a name of both kinds, in the list's order.
	inline TArray<TPair<FName, int32>> ElementsOf(const FRL5LODMapping::FWrittenCurves& Curves, UE::Anim::ECurveElementFlags Kind)
	{
		TArray<TPair<FName, int32>> Elements;
		Curves.ForEachElement([&Elements, Kind](const FRL5WrittenCurve& Curve)
		{
			if (EnumHasAnyFlags(Curve.Flags, Kind))
			{
				Elements.Add(TPair<FName, int32>(Curve.Name, Curve.Slot));
			}
		});
		return Elements;
	}

	// Whether two lists of written curves hold the same curves, name, slot and flags, in the same order.
	inline bool SameCurves(const FRL5LODMapping::FWrittenCurves& A, const FRL5LODMapping::FWrittenCurves& B)
	{
		TArray<FRL5WrittenCurve> OfA;
		TArray<FRL5WrittenCurve> OfB;
		A.ForEachElement([&OfA](const FRL5WrittenCurve& Curve) { OfA.Add(Curve); });
		B.ForEachElement([&OfB](const FRL5WrittenCurve& Curve) { OfB.Add(Curve); });
		bool bSame = OfA.Num() == OfB.Num();
		for (int32 Index = 0; bSame && Index < OfA.Num(); ++Index)
		{
			bSame = OfA[Index].Name == OfB[Index].Name && OfA[Index].Slot == OfB[Index].Slot && OfA[Index].Flags == OfB[Index].Flags;
		}
		return bSame;
	}

	// Whether two mappings hold the same summary, control and mask curves and tables of every LOD, element for element.
	inline bool SameTables(const FRL5MeshMapping& A, const FRL5MeshMapping& B)
	{
		const FRL5MeshMappingSummary& SummaryOfA = FRL5SharedRigsTestSeam::GetSummary(A);
		const FRL5MeshMappingSummary& SummaryOfB = FRL5SharedRigsTestSeam::GetSummary(B);
		if (A.GetNumLODs() != B.GetNumLODs() || ElementsOf(FRL5SharedRigsTestSeam::GetControlCurves(A)) != ElementsOf(FRL5SharedRigsTestSeam::GetControlCurves(B))
			|| ElementsOf(FRL5SharedRigsTestSeam::GetMaskCurves(A)) != ElementsOf(FRL5SharedRigsTestSeam::GetMaskCurves(B))
			|| A.GetSkeletonFrame().NumComparedJoints != B.GetSkeletonFrame().NumComparedJoints || A.GetSkeletonFrame().ReferenceAngle != B.GetSkeletonFrame().ReferenceAngle
			|| SummaryOfA.Joints != SummaryOfB.Joints || SummaryOfA.MappedJoints != SummaryOfB.MappedJoints
			|| SummaryOfA.MorphTargets != SummaryOfB.MorphTargets || SummaryOfA.MappedMorphTargets != SummaryOfB.MappedMorphTargets
			|| SummaryOfA.AnimatedMaps != SummaryOfB.AnimatedMaps || SummaryOfA.MappedAnimatedMaps != SummaryOfB.MappedAnimatedMaps
			|| SummaryOfA.Controls != SummaryOfB.Controls || SummaryOfA.MappedControls != SummaryOfB.MappedControls
			|| SummaryOfA.MeshRegions != SummaryOfB.MeshRegions || SummaryOfA.MappedMeshRegions != SummaryOfB.MappedMeshRegions)
		{
			return false;
		}
		for (uint32 LOD = 0; LOD < A.GetNumLODs(); ++LOD)
		{
			const FRL5LODMapping& OfA = A.GetLOD(FRL5RigLOD{LOD});
			const FRL5LODMapping& OfB = B.GetLOD(FRL5RigLOD{LOD});
			if (OfA.Joints.Num() != OfB.Joints.Num() || !SameCurves(OfA.Curves, OfB.Curves) || OfA.NumMorphTargetCurves != OfB.NumMorphTargetCurves || OfA.NumAnimatedMapCurves != OfB.NumAnimatedMapCurves)
			{
				return false;
			}
			for (int32 Joint = 0; Joint < OfA.Joints.Num(); ++Joint)
			{
				const FRL5JointMapping& JointOfA = OfA.Joints[Joint];
				const FRL5JointMapping& JointOfB = OfB.Joints[Joint];
				if (JointOfA.Bone != JointOfB.Bone || JointOfA.Written != JointOfB.Written || JointOfA.Read != JointOfB.Read || JointOfA.Base != JointOfB.Base)
				{
					return false;
				}
			}
		}
		return true;
	}

	// Whether Holder's mapping is, table for table, FRL5MeshMapping::Create's from the rig's own plan, the holder's
	// capture, its accepted record or else the rig's names, and the rig's first LOD. The twin is made here, on the game
	// thread.
	inline bool IsTheTwinOfCreate(const FRL5SharedRig& Shared, const FRL5PublishedMapping& Holder)
	{
		const FRL5RigNames* RigNames = FRL5SharedRigsTestSeam::GetNames(Shared);
		const bool bByRecord = Holder.Record.IsSet() && Holder.Record->HasValue();
		if (!Holder.Mapping.IsValid() || (!bByRecord && RigNames == nullptr))
		{
			return false;
		}
		const FRL5MeshNames Names = bByRecord ? *Holder.Record->GetValue() : FRL5MeshNames::Resolve(*RigNames, *Holder.Mesh);
		return SameTables(*Holder.Mapping, *FRL5MeshMapping::Create(Shared.GetRigLogic(), *Shared.GetRigLogic().GetLibraryRig().plan(), Names, *Holder.Mesh, Shared.GetFirstLOD()));
	}

	// Whether Mesh's holder on Shared is mapped, table for table, as Create maps it on Shared from Resolve over the names of
	// Whole, a whole image, read under its LOD count and Composition, from the rig's first LOD.
	inline bool IsMappedAsResolveMapsTheWholeImage(FRL5SharedRig& Shared, const FDNA3Image& Whole, n2io::PersistentId Composition, const USkeletalMesh& Mesh)
	{
		const FRL5PublishedMapping Holder = Shared.GetMapping(Mesh, ERL5NameCheck::Skip);
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Locked = Whole.TryLock();
		const FRL5RigNames Names = FRL5RigNames::Read(Locked, UE::DNA3Module::NumRigLODsOf(Locked->GetDNA(), Composition), Composition);
		const FRL5RigLogic& RigLogic = Shared.GetRigLogic();
		return Holder.Mapping.IsValid()
			&& SameTables(*Holder.Mapping, *FRL5MeshMapping::Create(RigLogic, *RigLogic.GetLibraryRig().plan(), FRL5MeshNames::Resolve(Names, *Holder.Mesh), *Holder.Mesh, Shared.GetFirstLOD()));
	}

	// The authored rig of two LODs at chunk 0 in a layout with no chunk stating every declared LOD: chunk 0 states LOD 0
	// alone and chunk 1 LOD 1 alone. No unit the library publishes keeps the delta group table, so a compile of chunk 0
	// reads that Singleton itself. Null, errors added, where the image does not pass the gates.
	inline FAuthoredRig AuthorGapLayoutRig(FAutomationTestBase& Test)
	{
		FAuthoredRig Rig;
		auto Fragment = AuthorRigFragment(Rig, 1u, 0u, 2u, 0u, TEXT(""));
		{
			auto Spans = Fragment->descriptor().lodSpans();
			verify(Spans.resize(2u, n2io::Propagation::Off));
			Spans[0] = dna3::LODRange{0u, 0u};
			Spans[1] = dna3::LODRange{1u, 1u};
		}
		Rig.Image = ToImage(Test, MoveTemp(Fragment));
		return Rig;
	}

	// NumFragments fragments of one asset, fragment F of NumLODs + F LODs with one joint at each, the last LOD's the
	// root, so a LOD holds its own joint and those past it. Empty, errors added, where a step refuses. bFirstDeclaresNone:
	// fragment 0 declares no LOD count and stores one joint, at its unit 0.
	inline TArray<uint8> AuthorLODImageBytes(FAutomationTestBase& Test, uint32 NumLODs, uint32 NumFragments = 1u, bool bFirstDeclaresNone = false)
	{
		pma::MemoryResource* MemRes = FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);
		auto DNA = pma::makeScoped<dna3::DNA>(MemRes);
		bool bAttached = true;
		for (uint32 Index = 0; Index < NumFragments; ++Index)
		{
			const bool bDeclaresNone = bFirstDeclaresNone && Index == 0;
			const uint32 NumOwnLODs = bDeclaresNone ? 1u : NumLODs + Index;
			auto Fragment = pma::makeScoped<dna3::Fragment>(n2io::DatabaseId{0u}, n2io::AssetId{1u}, n2io::FragmentId{Index}, MemRes);
			verify(dna3algo::setLODRanges(Fragment.get(), bDeclaresNone ? 0u : NumOwnLODs).status == dna3algo::Status::Ok);
			{
				auto Descriptor = Fragment->descriptor();
				SetText(Descriptor.assetName(), TEXT("streamed test rig"));
				Descriptor.setTranslationMeasure(dna3::TranslationMeasure::CM);
				Descriptor.setRotationMeasure(dna3::RotationMeasure::Degree);
				Descriptor.setCoordinateSystem(tdm::coord_sys{tdm::axis_dir::right, tdm::axis_dir::up, tdm::axis_dir::front});
				Descriptor.setRotationSequence(tdm::rot_seq::xyz);
				Descriptor.setRotationSigns(tdm::rot_sign{tdm::rot_dir::positive, tdm::rot_dir::positive, tdm::rot_dir::positive});
				Descriptor.setFaceWindingOrder(dna3::FaceWinding::CCW);
			}
			n2io::PersistentId Parent{};
			for (uint32 LOD = NumOwnLODs; LOD-- > 0;)
			{
				auto Joints = Fragment->joints(LOD);
				Joints.ids().resize(1u);
				const n2io::PersistentId Joint = Joints.ids()[0];
				SetText(Joints.names()[0], *FString::Printf(TEXT("fragment%ulod%u"), Index, LOD));
				Joints.parentIds()[0] = LOD + 1 == NumOwnLODs ? Joint : Parent;
				Joints.neutralTranslations()[0] = tdm::fvec3{0.0f, static_cast<float>(LOD), 0.0f};
				Joints.neutralTranslationAttributes()[0] = dna3::JointAttribute3{dna3::JointAttribute::TranslationX, dna3::JointAttribute::TranslationY, dna3::JointAttribute::TranslationZ};
				Joints.neutralRotations()[0] = tdm::fvec4{0.0f, 0.0f, 0.0f, 1.0f};
				Joints.neutralRotationAttributes()[0] = dna3::JointAttribute4{dna3::JointAttribute::QuaternionX, dna3::JointAttribute::QuaternionY, dna3::JointAttribute::QuaternionZ, dna3::JointAttribute::QuaternionW};
				Joints.neutralScales()[0] = tdm::fvec3{1.0f, 1.0f, 1.0f};
				Joints.neutralScaleAttributes()[0] = dna3::JointAttribute3{dna3::JointAttribute::ScaleX, dna3::JointAttribute::ScaleY, dna3::JointAttribute::ScaleZ};
				Parent = Joint;
			}
			bAttached &= static_cast<bool>(DNA->attach(std::move(Fragment)));
		}

		auto Stream = pma::makeScoped<dna3::MemoryStream>(MemRes);
		if (!bAttached || !DNA->save(Stream.get()))
		{
			Test.AddError(TEXT("the authored LOD rig does not attach or save"));
			return TArray<uint8>();
		}
		TArray<uint8> Bytes;
		Bytes.SetNumUninitialized(static_cast<int32>(Stream->size()));
		Stream->seek(0u);
		Stream->read(reinterpret_cast<char*>(Bytes.GetData()), static_cast<std::size_t>(Bytes.Num()));

		dna3::Result Result;
		const FDNA3ImageTestSeam::FImageResult ImageLoaded = FDNA3ImageTestSeam::Load(TArray<uint8>(Bytes));
		Result = ImageLoaded.Result;
		const TSharedPtr<FDNA3Image> Image = ImageLoaded.Image;
		if (Image.IsValid())
		{
			Result = Image->TryLock()->GetDNA().validate(dna3::ValidationTier::All);
		}
		if (!Result)
		{
			Test.AddError(FString::Printf(TEXT("the authored LOD rig fails a load or structural gate: %hs"), dna3::statusName(Result.status)));
			return TArray<uint8>();
		}
		return Bytes;
	}

	// Bytes, a valid image, as a stored layout in memory.
	inline TSharedRef<FDNA3ImageBulkData> StoredLayoutOf(TConstArrayView<uint8> Bytes)
	{
		return FDNA3ImageBulkData::Create(*FDNA3ImageTestSeam::Load(TArray<uint8>(Bytes)).Image).ToSharedRef();
	}

	// The length of an image's manifest: its bytes ahead of its first unit.
	inline int32 ManifestLength(TConstArrayView<uint8> ImageBytes)
	{
		const char* Base = reinterpret_cast<const char*>(ImageBytes.GetData());
		n2io::AbsOffType First = static_cast<n2io::AbsOffType>(ImageBytes.Num());
		for (const n2io::Index& Entry : *n2io::indexTableOf(Base))
		{
			if (!Entry.ptr.isNull())
			{
				First = FMath::Min(First, Entry.offset(Base));
			}
		}
		return static_cast<int32>(First);
	}

	// A unit of an image's bytes: what its index entry names and where its bytes lie.
	struct FUnitExtent
	{
		n2io::Index Entry;
		uint64 Offset = 0;
	};

	// Every unit of ImageBytes, in the index's order.
	inline TArray<FUnitExtent> ExtentsOf(TConstArrayView<uint8> ImageBytes)
	{
		const char* Base = reinterpret_cast<const char*>(ImageBytes.GetData());
		TArray<FUnitExtent> Extents;
		for (const n2io::Index& Entry : *n2io::indexTableOf(Base))
		{
			if (!Entry.ptr.isNull())
			{
				Extents.Add(FUnitExtent{Entry, static_cast<uint64>(Entry.offset(Base))});
			}
		}
		return Extents;
	}

	// The length of an image's first inline range as FDNA3ImageBulkData::Create cuts it: the image's bytes to the end of
	// the last unit ahead of the first one of a type that is not inline.
	inline int32 FirstInlineRangeLength(TConstArrayView<uint8> ImageBytes)
	{
		int32 End = ManifestLength(ImageBytes);
		for (const FUnitExtent& Extent : ExtentsOf(ImageBytes))
		{
			if (!FDNA3ImageTestSeam::IsInlineUnit(Extent.Entry.type))
			{
				break;
			}
			End = static_cast<int32>(Extent.Offset + Extent.Entry.size);
		}
		return End;
	}

	// The bytes of the units an image's first inline range holds: those a streaming load handed that range makes resident
	// with no read of its source.
	inline uint64 FirstInlineRangeUnitBytes(TConstArrayView<uint8> ImageBytes)
	{
		const uint64 End = static_cast<uint64>(FirstInlineRangeLength(ImageBytes));
		uint64 Held = 0;
		for (const FUnitExtent& Extent : ExtentsOf(ImageBytes))
		{
			Held += Extent.Offset + Extent.Entry.size <= End ? static_cast<uint64>(Extent.Entry.size) : 0u;
		}
		return Held;
	}

	inline const ITargetPlatform* GetRunningTargetPlatform()
	{
		return GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	}

	// A target the editor knows that runs a game on the running platform: one that does not read what an editor reads.
	inline const ITargetPlatform* GameTarget()
	{
		const FString Running = FPlatformProperties::IniPlatformName();
		for (const ITargetPlatform* Target : GetTargetPlatformManagerRef().GetTargetPlatforms())
		{
			if (!UE::DNA3Module::ReadsWhatAnEditorReads(Target->RequiresCookedData(), Target->AllowsEditorObjects()) && Target->IniPlatformName() == Running)
			{
				return Target;
			}
		}
		return nullptr;
	}

	// A cook's PreSave of Object for Target, on the game thread: what a cook's Serialize for Target reads.
	inline void PreSaveForCook(UObject& Object, const ITargetPlatform* Target)
	{
		FObjectSaveContextData SaveContextData;
		SaveContextData.TargetPlatform = Target;
		Object.PreSave(FObjectPreSaveContext(SaveContextData));
	}

	// Object's state as a cook for Target writes it (null: the running target), with no PreSave ahead; false where the
	// save sets its archive in error.
	inline bool CookSerialize(UObject& Object, TArray<uint8>& OutSaved, const ITargetPlatform* InTarget = nullptr)
	{
		const ITargetPlatform* const Target = InTarget != nullptr ? InTarget : GetRunningTargetPlatform();
		FObjectSaveContextData SaveContextData;
		SaveContextData.TargetPlatform = Target;
		FObjectSavePackageSerializeContext SerializeContext(SaveContextData);
		FArchiveCookContext CookContext(Object.GetPackage(), UE::Cook::ECookType::ByTheBook, UE::Cook::ECookingDLC::No, nullptr, nullptr);
		FArchiveSavePackageData SavePackageData(SerializeContext, Target, &CookContext);
		FMemoryWriter Writer(OutSaved, true);
		FObjectAndNameAsStringProxyArchive Archive(Writer, false);
		Archive.SetSavePackageData(&SavePackageData);
		Object.Serialize(Archive);
		return !Archive.IsError();
	}

	// Object's state as a cook for Target writes it (null: the running target), behind its PreSave on the calling (game)
	// thread; false where the save sets its archive in error.
	inline bool CookSave(UObject& Object, TArray<uint8>& OutSaved, const ITargetPlatform* InTarget = nullptr)
	{
		const ITargetPlatform* const Target = InTarget != nullptr ? InTarget : GetRunningTargetPlatform();
		PreSaveForCook(Object, Target);
		return CookSerialize(Object, OutSaved, Target);
	}

	inline bool HoldSameBytes(TConstArrayView<uint8> A, TConstArrayView<uint8> B)
	{
		return A.Num() == B.Num() && FMemory::Memcmp(A.GetData(), B.GetData(), A.Num()) == 0;
	}

	// The names Record holds where it is Mesh's names record of Asset's whole image under the key a game takes -
	// RigNamesDigestOf at the library rig's LODs under the asset's composition -, written again from the parse byte for
	// byte, and its names map the mesh at every first LOD, table for table, as Resolve over the names the image reads
	// maps it; null otherwise.
	inline TSharedPtr<const FRL5MeshNames> ParsedNamesRecordOf(TConstArrayView<uint8> Record, const UDNA3Asset& Asset, const USkeletalMesh& Mesh)
	{
		const TSharedPtr<const FDNA3Image> Image = Asset.GetImage();
		if (!Image.IsValid() || Image->IsStreamed())
		{
			return nullptr;
		}
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Locked = Image->TryLock();
		FRL5Configuration Configuration;
		Configuration.Composition = Asset.GetComposition();
		const TSharedPtr<FRL5RigLogic> Rig = ValueOrNull(FRL5RigLogic::Create(Locked, Configuration));
		if (!Rig.IsValid())
		{
			return nullptr;
		}
		const uint32 NumLODs = static_cast<uint32>(Rig->GetLibraryRig().lods().length());
		const TOptional<uint64> RigDigest = UE::RL5Module::Private::RigNamesDigestOf(Locked, Configuration.Composition, NumLODs);
		const TSharedRef<const FRL5MeshCapture> Capture = FRL5MeshCapture::Read(Mesh);
		if (!RigDigest.IsSet())
		{
			return nullptr;
		}
		const FRL5RecordVerdict Verdict = FRL5MeshNames::FromCooked(Record, RigDigest.GetValue(), *Capture, NumLODs);
		if (!Verdict.HasValue() || !HoldSameBytes(Verdict.GetValue()->ToCooked(RigDigest.GetValue(), *Capture), Record))
		{
			return nullptr;
		}
		const TSharedRef<const FRL5MeshNames>& Parsed = Verdict.GetValue();
		const FRL5MeshNames Resolved = FRL5MeshNames::Resolve(FRL5RigNames::Read(Locked, NumLODs, Configuration.Composition), *Capture);
		const rl5::EvaluationPlan& Plan = *Rig->GetLibraryRig().plan();
		for (uint32 FirstLOD = 0; FirstLOD < NumLODs; ++FirstLOD)
		{
			if (!SameTables(*FRL5MeshMapping::Create(*Rig, Plan, *Parsed, *Capture, FRL5RigLOD{FirstLOD}), *FRL5MeshMapping::Create(*Rig, Plan, Resolved, *Capture, FRL5RigLOD{FirstLOD})))
			{
				return nullptr;
			}
		}
		return Parsed;
	}

	// What a cooked load of Saved into a new user data under Outer hands out; unset where the load does not read Saved to
	// its end or leaves its archive in error, set to null where it keeps no record.
	inline TOptional<TSharedPtr<const TArray<uint8>>> CookedMeshDataLoadedFrom(TArray<uint8>& Saved, UObject* Outer)
	{
		UDNA3AssetUserData* Loaded = NewObject<UDNA3AssetUserData>(Outer, NAME_None, RF_Transient);
		const bool bReadWhole = LoadInto(*Loaded, Saved, true);
		const TSharedPtr<const TArray<uint8>> Carried = Loaded->GetCookedMeshData();
		Loaded->MarkAsGarbage();
		return bReadWhole ? TOptional<TSharedPtr<const TArray<uint8>>>(Carried) : TOptional<TSharedPtr<const TArray<uint8>>>();
	}

	// Mesh's DNA3 user data replaced by what a cooked load of its cook's save for the running target hands out, the names
	// record - the export's last bytes - passed through Tamper ahead of the load and its last Cut bytes dropped, the
	// length ahead of it rewritten to match. Whether the load read the bytes whole and the user data carries a record.
	inline bool GiveTheMeshItsCookedRecord(USkeletalMesh& Mesh, TFunctionRef<void(TArrayView<uint8>)> Tamper, int32 Cut = 0)
	{
		UDNA3AssetUserData* UserData = Mesh.GetAssetUserData<UDNA3AssetUserData>();
		if (UserData == nullptr)
		{
			return false;
		}
		TArray<uint8> Saved;
		const TOptional<TSharedPtr<const TArray<uint8>>> Written = CookSave(*UserData, Saved) ? CookedMeshDataLoadedFrom(Saved, &Mesh) : TOptional<TSharedPtr<const TArray<uint8>>>();
		if (!Written.IsSet() || !Written.GetValue().IsValid() || Written.GetValue()->Num() <= Cut)
		{
			return false;
		}
		const int32 RecordLength = Written.GetValue()->Num();
		Tamper(TArrayView<uint8>(Saved.GetData() + Saved.Num() - RecordLength, RecordLength));
		const int32 CutLength = RecordLength - Cut;
		FMemory::Memcpy(Saved.GetData() + Saved.Num() - RecordLength - static_cast<int32>(sizeof(int32)), &CutLength, sizeof(CutLength));
		Saved.SetNum(Saved.Num() - Cut);
		UDNA3AssetUserData* Loaded = NewObject<UDNA3AssetUserData>(&Mesh, NAME_None, RF_Transient);
		const bool bReadWhole = LoadInto(*Loaded, Saved, true);
		Loaded->DNA3Asset = UserData->DNA3Asset;
		Mesh.RemoveUserDataOfClass(UDNA3AssetUserData::StaticClass());
		Mesh.AddAssetUserData(Loaded);
		return bReadWhole && Loaded->GetCookedMeshData().IsValid();
	}

	// The offset of the DNA3 schema fingerprint a cooked package names behind its layout: where the latest layout and
	// this build's fingerprint stand once in Cooked, as the cook writes them; INDEX_NONE where they stand otherwise.
	inline int32 SchemaFingerprintOffset(const TArray<uint8>& Cooked)
	{
		uint8 Named[sizeof(int32) + sizeof(uint64)];
		const int32 Layout = FDNA3AssetCustomVersion::LatestVersion;
		const uint64 Declarations = FDNA3Module::Get().SchemaFingerprint();
		FMemory::Memcpy(Named, &Layout, sizeof(Layout));
		FMemory::Memcpy(Named + sizeof(Layout), &Declarations, sizeof(Declarations));
		int32 Found = INDEX_NONE;
		for (int32 Index = 0; Index + static_cast<int32>(sizeof(Named)) <= Cooked.Num(); ++Index)
		{
			if (FMemory::Memcmp(Cooked.GetData() + Index, Named, sizeof(Named)) == 0)
			{
				if (Found != INDEX_NONE)
				{
					return INDEX_NONE;
				}
				Found = Index + static_cast<int32>(sizeof(Layout));
			}
		}
		return Found;
	}

	// The LOD a unit is stored at under a rig of NumLODs LODs: the coarsest LOD whose filter admits it, the last where none does.
	// Asked under the LOD sets the entry's fragment in DNA states, through the filters: not the stored layout's own ask.
	inline int32 LODOf(const n2io::Index& Entry, const dna3::DNA& DNA, int32 NumLODs)
	{
		for (int32 LOD = NumLODs - 1; LOD >= 0; --LOD)
		{
			const dna3::filters::LODFilter OneLOD(static_cast<uint32>(LOD), nullptr, FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
			if (dna3::filters::evaluate(&OneLOD, DNA.find(Entry.assetId, Entry.fragmentId), n2io::UnitRangeQuery(Entry.type, Entry.version, Entry.id, Entry.id, Entry.assetId, Entry.fragmentId)) == dna3::filters::Outcome::Kept)
			{
				return LOD;
			}
		}
		return NumLODs - 1;
	}

	// FApp's time, the frame's, set while in scope; the engine's taken back at its end.
	struct FSetCurrentTime
	{
		explicit FSetCurrentTime(double Seconds)
			: Restored(FApp::GetCurrentTime())
		{
			FApp::SetCurrentTime(Seconds);
		}

		~FSetCurrentTime()
		{
			FApp::SetCurrentTime(Restored);
		}

		FSetCurrentTime(const FSetCurrentTime&) = delete;
		FSetCurrentTime& operator=(const FSetCurrentTime&) = delete;

		double Restored;
	};

	// The console variable Name set to Value by code while in scope, that setting taken away at its end. One Error names
	// the variable where a setter of higher priority holds it at another value, which the test then runs under.
	struct FSetByCode
	{
		FSetByCode(const TCHAR* Name, int32 Value)
			: Variable(IConsoleManager::Get().FindConsoleVariable(Name))
		{
			if (Variable != nullptr)
			{
				Variable->Set(Value, ECVF_SetByCode);
				// A float variable is read back as one: its integer truncates a value another setter holds.
				ReportWhereNotTaken(Name, Variable->IsVariableFloat() ? Variable->GetFloat() == static_cast<float>(Value) : Variable->GetInt() == Value);
			}
		}

		FSetByCode(const TCHAR* Name, const TCHAR* Value)
			: Variable(IConsoleManager::Get().FindConsoleVariable(Name))
		{
			if (Variable != nullptr)
			{
				Variable->Set(Value, ECVF_SetByCode);
				ReportWhereNotTaken(Name, Variable->GetString() == Value);
			}
		}

		~FSetByCode()
		{
			if (Variable != nullptr)
			{
				Variable->Unset(ECVF_SetByCode);
			}
		}

		FSetByCode(const FSetByCode&) = delete;
		FSetByCode& operator=(const FSetByCode&) = delete;

		IConsoleVariable* Variable;

	private:
		void ReportWhereNotTaken(const TCHAR* Name, bool bTaken) const
		{
			if (!bTaken)
			{
				UE_LOGF(LogTemp, Error, "%ls is held at %ls by %ls, a setter of higher priority than code: the test runs under that value", Name, *Variable->GetString(),
					GetConsoleVariableSetByName(static_cast<EConsoleVariableFlags>(Variable->GetFlags() & ECVF_SetByMask)));
			}
		}
	};

	// An editor that streams its images as a game does.
	struct FStreamInEditor : FSetByCode
	{
		FStreamInEditor()
			: FSetByCode(TEXT("a.RigLogic5.StreamInEditor"), 1)
		{
		}
	};

	// URL5Settings' three pruning thresholds at 0 while in scope, the project's taken back at its end: a compile from source
	// keeps every row whose delta is not 0.
	struct FNoPruning
	{
		TGuardValue<float> Translation{GetMutableDefault<URL5Settings>()->TranslationPruningThreshold, 0.0f};
		TGuardValue<float> Rotation{GetMutableDefault<URL5Settings>()->RotationPruningThreshold, 0.0f};
		TGuardValue<float> Scale{GetMutableDefault<URL5Settings>()->ScalePruningThreshold, 0.0f};
	};

	// An asset stored by an editor's save, which creates the stored layout of every image as a cook's does, dropped from
	// memory and loaded back: its payloads are its package's. The file is removed with the object.
	struct FStreamedAsset
	{
		FStreamedAsset() = default;
		FStreamedAsset(const FStreamedAsset&) = delete;
		FStreamedAsset& operator=(const FStreamedAsset&) = delete;

		~FStreamedAsset()
		{
			for (UDNA3Asset* Loaded : {Asset, Second})
			{
				if (Loaded != nullptr)
				{
					Loaded->ClearFlags(RF_Public | RF_Standalone);
					Loaded->MarkAsGarbage();
				}
			}
			// The loaded package's loader holds the file open.
			if (Package != nullptr)
			{
				ResetLoaders(Package);
			}
			if (!Filename.IsEmpty() && !IFileManager::Get().Delete(*Filename, false, false, true) && Test != nullptr)
			{
				Test->AddError(FString::Printf(TEXT("the streamed asset's file is left behind: %s"), *Filename));
			}
		}

		// PatchFile changes the saved bytes ahead of the load (false where it does not find them). SecondImageBytes are a
		// second asset's image in the package, Second; which comes first in the file is the save's to say.
		bool Store(FAutomationTestBase& InTest, const TCHAR* Name, TConstArrayView<uint8> ImageBytes, TFunction<bool(TArray<uint8>&)> PatchFile = nullptr,
			TConstArrayView<uint8> SecondImageBytes = TConstArrayView<uint8>(), n2io::PersistentId Composition = n2io::PersistentId())
		{
			Test = &InTest;
			const FString PackageName = FString(TEXT("/Temp/RigLogic5Tests/")) + Name;
			const FString SecondName = FString(Name) + TEXT("Second");
			Filename = FPackageName::LongPackageNameToFilename(PackageName, FPackageName::GetAssetPackageExtension());
			IFileManager::Get().Delete(*Filename, false, false, true);

			TWeakObjectPtr<UDNA3Asset> InMemory;
			TWeakObjectPtr<UDNA3Asset> SecondInMemory;
			{
				UPackage* Saved = CreatePackage(*PackageName);
				bool bHeld = true;
				const auto Hold = [Saved, &bHeld, &InTest](const FString& AssetName, TConstArrayView<uint8> Bytes, n2io::PersistentId Under)
				{
					const TSharedPtr<FDNA3Image> Image = ImportImage(InTest, TArray<uint8>(Bytes));
					UDNA3Asset* Held = NewObject<UDNA3Asset>(Saved, *AssetName, RF_Public | RF_Standalone);
					bHeld &= Image.IsValid() && Held->Import(Image.ToSharedRef(), Under);
					return Held;
				};
				UDNA3Asset* ToSave = Hold(Name, ImageBytes, Composition);
				UDNA3Asset* SecondToSave = SecondImageBytes.Num() > 0 ? Hold(SecondName, SecondImageBytes, n2io::PersistentId()) : nullptr;
				InMemory = ToSave;
				SecondInMemory = SecondToSave;
				bool bSaved = false;
				if (bHeld)
				{
					FSavePackageArgs Arguments;
					Arguments.TopLevelFlags = RF_Public | RF_Standalone;
					bSaved = UPackage::SavePackage(Saved, ToSave, *Filename, Arguments);
				}
				// Every stored layout released behind the write.
				const bool bReleased = FDNA3AssetTestSeam::GetBulkData(*ToSave)->GetImageSize() == 0
					&& (SecondToSave == nullptr || FDNA3AssetTestSeam::GetBulkData(*SecondToSave)->GetImageSize() == 0);
				// The assets in memory give way to the file.
				for (UDNA3Asset* Held : {ToSave, SecondToSave})
				{
					if (Held != nullptr)
					{
						Held->ClearFlags(RF_Public | RF_Standalone);
					}
				}
				if (!InTest.TestTrue(TEXT("the asset takes the image and its package saves, the save's stored layout released"), bSaved && bReleased))
				{
					return false;
				}
			}
			CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
			if (!InTest.TestFalse(TEXT("the saved asset is out of memory before the load"), InMemory.IsValid() || SecondInMemory.IsValid()))
			{
				return false;
			}
			if (PatchFile)
			{
				TArray<uint8> File;
				const bool bPatched = FFileHelper::LoadFileToArray(File, *Filename) && PatchFile(File) && FFileHelper::SaveArrayToFile(File, *Filename);
				if (!InTest.TestTrue(TEXT("the saved file is read, changed and written back"), bPatched))
				{
					return false;
				}
			}
			Package = LoadPackage(nullptr, *PackageName, LOAD_None);
			Asset = Package != nullptr ? FindObject<UDNA3Asset>(Package, Name) : nullptr;
			Second = Package != nullptr && SecondImageBytes.Num() > 0 ? FindObject<UDNA3Asset>(Package, *SecondName) : nullptr;
			return InTest.TestTrue(TEXT("the package loads back with what it holds"), Asset != nullptr && (Second != nullptr || SecondImageBytes.Num() == 0));
		}

		UDNA3Asset* Asset = nullptr;
		UDNA3Asset* Second = nullptr;
		// The file the package was saved to and loads from.
		const FString& GetFilename() const
		{
			return Filename;
		}

	private:
		FAutomationTestBase* Test = nullptr;
		UPackage* Package = nullptr;
		FString Filename;
	};

	// A unit of an image as its index names it, and whether its bytes are there.
	struct FUnitState
	{
		bool operator==(const FUnitState& Other) const
		{
			return AssetId == Other.AssetId && FragmentId == Other.FragmentId && Type == Other.Type && Id == Other.Id && Version == Other.Version && Size == Other.Size && Status == Other.Status;
		}

		// As a unit holding its bytes.
		FUnitState AsReady() const
		{
			FUnitState Ready = *this;
			Ready.Status = n2io::UnitStatus::Ready;
			return Ready;
		}

		n2io::AssetId AssetId = 0;
		n2io::FragmentId FragmentId = 0;
		n2io::UnitType Type = 0;
		n2io::UnitId Id = 0;
		n2io::VersionType Version = 0;
		uint64 Size = 0;
		n2io::UnitStatus Status = n2io::UnitStatus::Discarded;
	};

	class FUnitStates final : public n2io::Enumerator
	{
	public:
		bool visit(n2io::Unit Unit) override
		{
			FUnitState& State = Units.AddDefaulted_GetRef();
			State.AssetId = AssetId;
			State.FragmentId = FragmentId;
			State.Type = Unit.type();
			State.Id = Unit.id();
			State.Version = Unit.version();
			State.Size = static_cast<uint64>(Unit.size());
			State.Status = Unit.status();
			return true;
		}

		n2io::AssetId AssetId = 0;
		n2io::FragmentId FragmentId = 0;
		TArray<FUnitState> Units;
	};

	// The locked image Locked reads, a lock's or a locked image itself; null for an empty lock.
	inline const FDNA3LockedImage* LockedImageOf(const FDNA3LockedImage& LockedImage)
	{
		return &LockedImage;
	}

	template <typename TResidency>
	const FDNA3LockedImage* LockedImageOf(const FDNA3ImageLock<TResidency>& Lock)
	{
		return Lock.IsValid() ? &*Lock : nullptr;
	}

	// Every unit of every fragment of Image, in the fragments' and the index's order. This and the helpers below answer
	// an empty lock - a task holds the image's, or another lock of the statement does - with what no image does: no
	// unit, a size past any, "holds" false.
	template <typename TLocked>
	TArray<FUnitState> UnitsOf(const TLocked& Locked)
	{
		FUnitStates States;
		const FDNA3LockedImage* LockedImage = LockedImageOf(Locked);
		if (LockedImage == nullptr)
		{
			return MoveTemp(States.Units);
		}
		for (const dna3::Fragment* Fragment : LockedImage->GetDNA().fragments())
		{
			States.AssetId = Fragment->assetId();
			States.FragmentId = Fragment->fragmentId();
			Fragment->enumerate(&States);
		}
		return MoveTemp(States.Units);
	}

	inline int32 NumWithStatus(TConstArrayView<FUnitState> Units, n2io::UnitStatus Status)
	{
		int32 Num = 0;
		for (const FUnitState& Unit : Units)
		{
			Num += Unit.Status == Status ? 1 : 0;
		}
		return Num;
	}

	template <typename TLocked>
	uint64 ResidentSizeOf(const TLocked& Locked)
	{
		const FDNA3LockedImage* LockedImage = LockedImageOf(Locked);
		if (LockedImage == nullptr)
		{
			return MAX_uint64;
		}
		uint64 Size = 0;
		for (const dna3::Fragment* Fragment : LockedImage->GetDNA().fragments())
		{
			Size += Fragment->residentSize();
		}
		return Size;
	}

	// Whether the locked image holds the units of its inline data and no other.
	template <typename TLocked>
	bool HoldsTheInlineUnitsAlone(const TLocked& Locked)
	{
		bool bTheInlineUnitsAlone = LockedImageOf(Locked) != nullptr;
		for (const FUnitState& Unit : UnitsOf(Locked))
		{
			bTheInlineUnitsAlone &= Unit.Status == (FDNA3ImageTestSeam::IsInlineUnit(Unit.Type) ? n2io::UnitStatus::Ready : n2io::UnitStatus::Unfetched);
		}
		return bTheInlineUnitsAlone;
	}

	// Whether Unit is of the rig's set past the inline data, what the residency unloads behind a rig: a type DNA3's runtime
	// preset lists or the one unit type the names read, the mesh channels. Spelled apart from the residency's filter, as its oracle.
	inline bool IsOfTheRigsSet(const FUnitState& Unit)
	{
		const dna3::filters::UnitTypeFilter Preset = dna3::filters::presets::runtime();
		bool bListed = Unit.Type == dna3::units::meshBlendShapeChannelMapping;
		for (std::size_t Index = 0; Index < Preset.length; ++Index)
		{
			bListed |= Preset.types[Index] == Unit.Type;
		}
		return bListed && !FDNA3ImageTestSeam::IsInlineUnit(Unit.Type);
	}

	// RigLogic 5's compiled Joints and ML unit types: the two whose values the storage type lays, and of them Joints alone
	// laid at the instruction set's block layout.
	inline n2io::UnitType CompiledJointsUnitType()
	{
		return n2io::sid4("rljt");
	}

	inline n2io::UnitType CompiledMLUnitType()
	{
		return n2io::sid4("rlml");
	}

	// The Joints and GUIToRaw Singleton compiled unit types: a fragment's one unit of each, stored at unit id 0, which is no
	// chunk. A restore adapts the Joints Singleton unit as it adapts the module's chunk units.
	inline n2io::UnitType CompiledJointsSingletonUnitType()
	{
		return n2io::sid4("rljs");
	}

	inline n2io::UnitType CompiledGUIToRawSingletonUnitType()
	{
		return n2io::sid4("rlgs");
	}

	inline bool IsCompiledSingletonUnitType(n2io::UnitType Type)
	{
		return Type == CompiledJointsSingletonUnitType() || Type == CompiledGUIToRawSingletonUnitType();
	}

	// RigLogic 5's compiled unit types, by the names a dump of every built-in writes (measured): the tests' own statement,
	// independent of the extension's table.
	inline TArray<n2io::UnitType, TInlineAllocator<13>> CompiledUnitTypes()
	{
		return {n2io::sid4("rlcm"), CompiledJointsUnitType(), n2io::sid4("rlps"), n2io::sid4("rlam"), n2io::sid4("rlbs"),
			n2io::sid4("rlrb"), CompiledMLUnitType(), n2io::sid4("rltw"), n2io::sid4("rlsw"), n2io::sid4("rlcn"), n2io::sid4("rlgr"),
			CompiledJointsSingletonUnitType(), CompiledGUIToRawSingletonUnitType()};
	}

	inline bool IsCompiledUnitType(n2io::UnitType Type)
	{
		return CompiledUnitTypes().Contains(Type);
	}

	// How many units LockedImage's index lists of one of Types, whatever their status.
	template <typename TLocked>
	uint32 NumUnitsOf(const TLocked& Locked, TConstArrayView<n2io::UnitType> Types)
	{
		uint32 Num = 0;
		for (const FUnitState& Unit : UnitsOf(Locked))
		{
			Num += Types.Contains(Unit.Type) ? 1u : 0u;
		}
		return Num;
	}

	// Whether a cook for a game at Level keeps the unit of Entry by its type, stated by the levels: below Everything an
	// inline unit, one of DNA3's runtime preset, the mesh-to-channel pairs, or a compiled unit; at Everything every unit.
	// Compiled keeps fewer besides, by the compiled rig's filter, which no type states.
	inline bool IsKeptAt(EDNA3CookedContent Level, const n2io::Index& Entry)
	{
		const n2io::UnitTypeFilter Runtime(dna3::filters::presets::runtime());
		const n2io::UnitRangeQuery Bare(Entry.type, n2io::VersionType(), n2io::UnitId(), n2io::UnitId(), n2io::AssetId(), n2io::FragmentId());
		const bool bTheRigReadsIt = FDNA3Module::Get().GetInlineUnits().isUnitRangeNeeded(Bare, nullptr) || IsCompiledUnitType(Entry.type)
			|| Runtime.holdsType(Entry.type) || Entry.type == UE::DNA3Module::MeshChannelsUnitType;
		return Level == EDNA3CookedContent::Everything || bTheRigReadsIt;
	}

	// Whether the locked image holds the units of its inline data and of the rig's set, and no other.
	template <typename TLocked>
	bool HoldsTheRigsUnitsAlone(const TLocked& Locked)
	{
		bool bTheRigsUnitsAlone = LockedImageOf(Locked) != nullptr;
		for (const FUnitState& Unit : UnitsOf(Locked))
		{
			const bool bHeld = FDNA3ImageTestSeam::IsInlineUnit(Unit.Type) || IsOfTheRigsSet(Unit);
			bTheRigsUnitsAlone &= Unit.Status == (bHeld ? n2io::UnitStatus::Ready : n2io::UnitStatus::Unfetched);
		}
		return bTheRigsUnitsAlone;
	}

	// Holds every read back until the test releases it on the game thread with the answer it gives; the release
	// triggers the OnFetched of each Flush whose reads all landed. Records reads and Flushes since StartTheRecord.
	class FHeldByteSource final : public FDNA3ByteSource
	{
	public:
		// Where the source ended, with its image: a test keeps it past both.
		struct FEnd
		{
			int32 Num = 0;
			bool bOnTheGameThread = false;
			// The reads it ended with held or landed and not answered.
			int32 NumUnanswered = 0;
		};

		explicit FHeldByteSource(TConstArrayView<uint8> InImageBytes)
			: ImageBytes(InImageBytes)
		{
			FModuleManager::GetModuleChecked<FRigLogic5TestsModule>(TEXT("RigLogic5Tests")).AddHeldSource([Source = this, Ended = End]()
			{
				if (Ended->Num > 0)
				{
					return false;
				}
				if (Source->NumHeld() > 0)
				{
					Source->Release([](int32) { return n2io::ReadResult::Status::Failed; });
				}
				return true;
			});
		}

		virtual ~FHeldByteSource() override
		{
			++End->Num;
			End->bOnTheGameThread = IsInGameThread();
			End->NumUnanswered = Held.Num() + Landed.Num();
		}

		virtual void IssueRead(std::uint64_t offset, char* destination, std::size_t numBytes, n2io::ReadCallback cb, void* userData, n2io::CancelToken) override
		{
			Held.Add(FRead{offset, destination, numBytes, cb, userData, INDEX_NONE, n2io::ReadResult::Status::Failed});
			Issued.Add(FIssuedRead{offset, static_cast<uint64>(numBytes)});
		}

		virtual std::uint64_t size() const override
		{
			return static_cast<std::uint64_t>(ImageBytes.Num());
		}

		virtual void Flush(UE::Tasks::FTaskEvent OnFetched) override
		{
			++NumFlushes;
			const int32 Flush = Flushes.Add(MoveTemp(OnFetched));
			bool bHoldsOne = false;
			for (FRead& Read : Held)
			{
				if (Read.Flush == INDEX_NONE)
				{
					Read.Flush = Flush;
					bHoldsOne = true;
				}
			}
			if (!bHoldsOne)
			{
				Flushes[Flush].Trigger();
			}
		}

		// Lands every read it holds Cancelled, as the bulk source's storage ends them, unless bCancelEndsNoRead.
		virtual void Cancel() override
		{
			++NumCancels;
			if (!bCancelEndsNoRead)
			{
				Release([](int32) { return n2io::ReadResult::Status::Cancelled; });
			}
		}

		virtual void Advance() override
		{
			const TArray<FRead> Answered = MoveTemp(Landed);
			Landed.Reset();
			for (const FRead& Read : Answered)
			{
				Read.Callback(Read.UserData, n2io::ReadResult(Read.Status, Read.Status == n2io::ReadResult::Status::Done ? Read.NumBytes : 0));
			}
		}

		// Lands the first Num reads held, every one by default, in the order they were issued, the Nth with Answer(N): a
		// Done one with the image's bytes written. The reads behind them stay held. The OnFetched of each Flush whose reads
		// have all landed is triggered last, so the thread its task runs on finds them landed.
		void Release(TFunctionRef<n2io::ReadResult::Status(int32)> Answer, int32 Num = MAX_int32)
		{
			const int32 NumReleased = FMath::Min(Num, Held.Num());
			TArray<int32, TInlineAllocator<4>> Landing;
			for (int32 Index = 0; Index < NumReleased; ++Index)
			{
				FRead& Read = Landed.Add_GetRef(MoveTemp(Held[Index]));
				Read.Status = Answer(Index);
				if (Read.Status == n2io::ReadResult::Status::Done)
				{
					if (Read.Offset + Read.NumBytes <= static_cast<uint64>(ImageBytes.Num()))
					{
						FMemory::Memcpy(Read.Destination, ImageBytes.GetData() + Read.Offset, Read.NumBytes);
						if (Read.Offset == ShortRead.Key && ShortRead.Value < static_cast<uint64>(Read.NumBytes))
						{
							FMemory::Memset(Read.Destination + ShortRead.Value, 0xFF, static_cast<uint64>(Read.NumBytes) - ShortRead.Value);
						}
					}
					else
					{
						Read.Status = n2io::ReadResult::Status::Failed;
					}
				}
				Landing.AddUnique(Read.Flush);
			}
			Held.RemoveAt(0, NumReleased);
			for (const int32 Flush : Landing)
			{
				if (Flush != INDEX_NONE && !Held.ContainsByPredicate([Flush](const FRead& Read) { return Read.Flush == Flush; }))
				{
					Flushes[Flush].Trigger();
				}
			}
		}

		int32 NumHeld() const
		{
			return Held.Num();
		}

		// The record starts again: no Flush counted, no read issued. A held read stays held.
		void StartTheRecord()
		{
			NumFlushes = 0;
			Issued.Reset();
		}

		// Whether a read held reaches a byte of the image's [Offset, Offset + NumBytes).
		bool HoldsAReadInto(uint64 Offset, uint64 NumBytes) const
		{
			for (const FRead& Read : Held)
			{
				if (Read.Offset < Offset + NumBytes && Offset < Read.Offset + static_cast<uint64>(Read.NumBytes))
				{
					return true;
				}
			}
			return false;
		}

		// How many reads of the record reach a byte of the image's [Offset, Offset + NumBytes).
		int32 NumReadsInto(uint64 Offset, uint64 NumBytes) const
		{
			int32 Num = 0;
			for (const FIssuedRead& Read : Issued)
			{
				Num += Read.Offset < Offset + NumBytes && Offset < Read.Offset + Read.NumBytes ? 1 : 0;
			}
			return Num;
		}

		int32 NumFlushes = 0;
		int32 NumCancels = 0;
		// Cancel lands no read, as a storage that cannot stop one in flight: the test lands them.
		bool bCancelEndsNoRead = false;
		const TSharedRef<FEnd> End = MakeShared<FEnd>();
		// The read at image offset Key lands Done with its first Value bytes alone written and the rest 0xFF: a read the
		// storage delivered short, over a block that held 0xFF.
		TPair<uint64, uint64> ShortRead{MAX_uint64, 0u};

	private:
		struct FRead
		{
			uint64 Offset;
			char* Destination;
			std::size_t NumBytes;
			n2io::ReadCallback Callback;
			void* UserData;
			// The index in Flushes of the Flush that issued it; INDEX_NONE ahead of it.
			int32 Flush;
			// Its answer, once landed.
			n2io::ReadResult::Status Status;
		};

		// Every read readAsync was asked for, answered or not.
		struct FIssuedRead
		{
			uint64 Offset;
			uint64 NumBytes;
		};

		TArray<uint8> ImageBytes;
		// Written by the issue, on the thread owning the image, and by the test's game thread, which reads them behind the
		// issue's end; Landed read and emptied by Advance, on the thread owning the image, behind the OnFetched a release
		// triggers.
		TArray<FRead> Held;
		TArray<FRead> Landed;
		TArray<UE::Tasks::FTaskEvent> Flushes;
		TArray<FIssuedRead> Issued;
	};

	// Fetches the inline units of the image Locked is of, as its asset's load does - a fetch through a LOD filter over a
	// descriptor not resident is refused -, Held (null: a source that lands its reads inside the fetch), the image's
	// source, releasing the reads Done. Whether they landed.
	inline bool FetchTheInlineUnits(FDNA3ImageLock<UE::DNA3Module::FMutableResidency>& Locked, FHeldByteSource* Held = nullptr)
	{
		if (!Locked.IsValid())
		{
			return false;
		}
		const UE::Tasks::FTaskEvent Fetched(UE_SOURCE_LOCATION);
		Locked.ExpectFetch(Fetched).Fetch(&FDNA3ImageTestSeam::GetInlineUnits(), Fetched);
		if (Held != nullptr)
		{
			Held->Release([](int32) { return n2io::ReadResult::Status::Done; });
		}
		return Fetched.IsCompleted() && Locked.Commit() == n2io::ReadResult::Status::Done;
	}

	// A transient asset streaming Served through OutHeld, its record started behind the inline units, Name in Package
	// (null: unnamed in the transient package). Null where Served's manifest does not load or its inline units do not land.
	inline UDNA3Asset* MakeHeldAsset(const TSharedRef<FDNA3Image>& Whole, TConstArrayView<uint8> Served, FHeldByteSource*& OutHeld, n2io::PersistentId Composition = n2io::PersistentId(),
		UPackage* Package = nullptr, FName Name = NAME_None)
	{
		FHeldByteSource* Held = new FHeldByteSource(Served);
		const TSharedPtr<FDNA3Image> Streamed = FDNA3ImageTestSeam::Load(Served.Left(ManifestLength(Served)), TUniquePtr<FDNA3ByteSource>(Held)).Image;
		UDNA3Asset* Asset = NewObject<UDNA3Asset>(Package != nullptr ? Package : GetTransientPackage(), Name, RF_Transient);
		FDNA3ImageLock<UE::DNA3Module::FMutableResidency> Locked = Streamed.IsValid() ? Streamed->TryLockToFetch() : FDNA3ImageLock<UE::DNA3Module::FMutableResidency>();
		const bool bTheInlineUnits = FetchTheInlineUnits(Locked, Held);
		Locked = FDNA3ImageLock<UE::DNA3Module::FMutableResidency>();
		if (!bTheInlineUnits || !Asset->Import(Whole, Composition))
		{
			return nullptr;
		}
		Held->StartTheRecord();
		FDNA3AssetTestSeam::HandOut(*Asset, Streamed.ToSharedRef());
		OutHeld = Held;
		return Asset;
	}

	// A pump of frame ends: it goes on behind one that moved, and one still moving behind 64 is a defect of its test,
	// which it stops, its error failing the test.
	struct FFrameEndPump
	{
		bool GoesOn(bool bMoved)
		{
			if (bMoved && ++NumFrameEnds >= 64)
			{
				UE_LOGF(LogTemp, Error, "a pump of frame ends still moves behind 64 of them: it stops");
				return false;
			}
			return bMoved;
		}

		int32 NumFrameEnds = 0;
	};

	// Whether Done answers true within half a minute.
	inline bool WaitUntil(TFunctionRef<bool()> Done)
	{
		const double Deadline = FPlatformTime::Seconds() + 30.0;
		while (!Done() && FPlatformTime::Seconds() < Deadline)
		{
			FPlatformProcess::Sleep(0.001f);
		}
		return Done();
	}

	// The pin What that a game-thread count of a task's work stands where it stood: it stands on the task scheduler
	// having a worker, and where it has none it is skipped (a warning), never passed silently.
	inline void TestNoneOnTheGameThread(FAutomationTestBase& Test, const TCHAR* What, uint32 Count, uint32 Before)
	{
		if (LowLevelTasks::FScheduler::Get().GetNumWorkers() > 0u)
		{
			Test.TestEqual(What, Count, Before);
			return;
		}
		Test.AddWarning(FString::Printf(TEXT("skipped: the task scheduler has no worker, so every task runs inline on the thread that launches it: %s"), What));
	}

	// A failed ensure logs a Warning, then Errors one per line and a last on EnsureFailed: each fails the test unless
	// expected. A line counts for the first expectation it matches, so Message, expected first, is found twice and the
	// condition once; the frames and blank lines, which the build and the call depth decide, at least once.
	inline void ExpectEnsure(FAutomationTestBase& Test, const FString& Condition, const FString& Message)
	{
		Test.AddExpectedErrorPlain(Message, EAutomationExpectedErrorFlags::Contains, 2);
		Test.AddExpectedErrorPlain(TEXT("Script Stack"), EAutomationExpectedErrorFlags::Contains, 1);
		Test.AddExpectedErrorPlain(TEXT("=== Handled ensure: ==="), EAutomationExpectedErrorFlags::Contains, 1);
		Test.AddExpectedErrorPlain(TEXT("Ensure condition failed: ") + Condition, EAutomationExpectedErrorFlags::Contains, 1);
		Test.AddExpectedError(TEXT("^(LogOutputDevice: )?Stack:\\s*$"), EAutomationExpectedErrorFlags::Contains, 1);
		Test.AddExpectedErrorPlain(TEXT("[Callstack]"), EAutomationExpectedErrorFlags::Contains, 0);
		Test.AddExpectedError(TEXT("^(LogOutputDevice: )?\\s*$"), EAutomationExpectedErrorFlags::Contains, 0);
	}

	// The engine's frame ends (URL5SharedRigs::AdvanceFrameEnd) at NowSeconds for Asset's residency, as far as they go
	// with no read to wait for: a task behind reads in flight is not waited for. A LOD reported ahead of these is in use
	// the eviction delay behind NowSeconds.
	inline void EndFrames(UDNA3Asset& Asset, double NowSeconds)
	{
		URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
		for (int32 Frame = 0; Frame < 3; ++Frame)
		{
			// The tasks handed to the game thread run ahead of the frame's end, as in an engine frame.
			FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
			if (const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(Asset); Residency.IsValid() && !Residency->GetImage()->HasFetchInFlight())
			{
				Residency->WaitForTask();
			}
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, NowSeconds);
		}
	}

	// The mapping Mesh's holder on Shared holds now, the holder asked for as a Bind asks with no names compared.
	inline TSharedPtr<const FRL5MeshMapping> HeldMappingOf(FRL5SharedRig& Shared, const USkeletalMesh& Mesh)
	{
		return Shared.GetMapping(Mesh, ERL5NameCheck::Skip).Mapping;
	}

	// The mapping of Mesh's holder on Shared, the rig of Asset's residency: the holder asked for as a Bind asks, then
	// frame ends outside every world's tick at the frame's time, each behind the residency's task ending, until
	// a publish maps it. Null, with an error naming what was waited for, where eight frame ends do not.
	inline TSharedPtr<const FRL5MeshMapping> PublishedMappingOf(FAutomationTestBase& Test, FRL5SharedRig& Shared, UDNA3Asset& Asset, const USkeletalMesh& Mesh, ERL5NameCheck NameCheck)
	{
		URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
		TSharedPtr<const FRL5MeshMapping> Mapping = Shared.GetMapping(Mesh, NameCheck).Mapping;
		const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(Asset);
		for (int32 Frame = 0; Frame < 8 && !Mapping.IsValid() && Residency.IsValid(); ++Frame)
		{
			if (!WaitUntil([&Residency]() { return !Residency->HasTaskInFlight() || Residency->IsTaskComplete(); }))
			{
				Test.AddError(TEXT("the residency's task did not end within half a minute, waited for ahead of a frame end that publishes a mesh's mapping"));
				break;
			}
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, FApp::GetCurrentTime());
			Mapping = Shared.GetMapping(Mesh, NameCheck).Mapping;
		}
		if (!Mapping.IsValid())
		{
			Test.AddError(TEXT("a mesh's mapping was not published within eight frame ends"));
		}
		return Mapping;
	}

	// Asset as a load gives the composed character back, each a test of What: its composition, composing asset and
	// fragments; its rig has the composing asset's LODs and, over Evaluated's objects (a streamed window fetches those
	// alone), evaluates as Expected, bit for bit where whole. False where the rig is not there.
	inline bool TestHoldsTheComposedCharacter(FAutomationTestBase& Test, const TCHAR* What, UDNA3Asset& Asset, n2io::PersistentId Composition,
		const FRL5RigLogic& Expected, TConstArrayView<FAuthoredRig> Evaluated)
	{
		// An asset with no import data - a cooked package's - tags what its whole image holds, whatever the registry
		// holds of it on disk, and none of the six where its image is streamed.
		const TSharedPtr<const FDNA3Image> Held = Asset.GetImage();
		const bool bUntagged = Asset.AssetImportData == nullptr && Held.IsValid() && Held->IsStreamed();
		const auto IsTagged = [&Asset, bUntagged](const TCHAR* Name, const FString& Authored)
		{
			return RegistryTag(Asset, Name) == (bUntagged ? FString() : Authored);
		};
		Test.TestTrue(*FString::Printf(TEXT("%s: it names the composition and is of the composing asset: its id, its name, its LOD count"), What),
			Asset.GetComposition() == Composition && IsTagged(TEXT("AssetId"), TEXT("1")) && IsTagged(TEXT("AssetName"), TEXT("node test rig")) &&
			IsTagged(TEXT("NumLODs"), FString::FromInt(static_cast<int32>(FComposedRig::NumLODs))));
		Test.TestTrue(*FString::Printf(TEXT("%s: it describes each fragment under its own DNA3 asset"), What), Describes(Asset, {1u, 2u}));

		URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
		// The first call waits for a streamed image's one fetch, of the window the inline composition's table pairs, and
		// the task behind it.
		FRL5RigResult Taken = FRL5SharedRigsTestSeam::TakeRig(*Rigs, Asset);
		const TSharedPtr<FRL5SharedRig> Shared = MoveTemp(Taken.Rig);
		const TSharedPtr<const FDNA3Image> Image = Asset.GetImage();
		if (!Test.TestTrue(*FString::Printf(TEXT("%s: its shared rig is created, every unit validated"), What), Shared.IsValid() && Taken.Fetch == ERL5ImageFetch::Resident && static_cast<bool>(Taken.Result)))
		{
			return false;
		}
		Test.TestEqual(*FString::Printf(TEXT("%s: under the composition it stores, the rig has the composing asset's LODs"), What), static_cast<uint32>(Shared->GetRigLogic().GetLibraryRig().lods().length()), FComposedRig::NumLODs);
		bool bSame = Shared->GetRigLogic().GetLibraryRig().lods().length() == Expected.GetLibraryRig().lods().length();
		for (uint32 LOD = 0; bSame && LOD <= Expected.GetLibraryRig().lods().last; ++LOD)
		{
			bSame = AreTheSameOutputsByIdAt(Shared->GetRigLogic(), Expected, Evaluated, LOD);
		}
		// A whole image's rig is made from every unit, as Expected's: slot for slot the same.
		const bool bWhole = Image.IsValid() && !Image->IsStreamed();
		bSame = bSame && (!bWhole || AreTheSameAtEachLOD(EvaluatedAtEachLOD(Shared->GetRigLogic()), EvaluatedAtEachLOD(Expected)));
		return Test.TestTrue(*FString::Printf(TEXT("%s: the rig evaluates at each LOD, bit for bit by object id - and, of a whole image, slot for slot - as the one before"), What), bSame);
	}
}

#endif
