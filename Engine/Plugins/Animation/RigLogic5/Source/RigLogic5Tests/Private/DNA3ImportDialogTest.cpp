// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS

#include "DNA3Asset.h"
#include "DNA3AssetDetails.h"
#include "DNA3AssetFactory.h"
#include "DNA3AssetImportData.h"
#include "DNA3CoordinateSystem.h"
#include "DNA3Editor.h"
#include "DNA3EditorTestSupport.h"
#include "DNA3Image.h"
#include "DNA3ImportDialogModel.h"
#include "DNA3ObjectCensus.h"
#include "DNA3ImportOptions.h"
#include "RL5AuthoredRig.h"
#include "RL5StoredAsset.h"
#include "SDNA3CoordinateSystem.h"
#include "SDNA3ImportDialog.h"

#include "CoreMinimal.h"
#include "Algo/AllOf.h"
#include "Algo/Find.h"
#include "AssetImportTask.h"
#include "AutomatedAssetImportData.h"
#include "Containers/ArrayView.h"
#include "Editor.h"
#include "EditorFramework/AssetImportData.h"
#include "EditorReimportHandler.h"
#include "Framework/Application/SlateApplication.h"
#include "HAL/CriticalSection.h"
#include "HAL/FileManager.h"
#include "Layout/ChildrenBase.h"
#include "Misc/AutomationTest.h"
#include "Misc/FeedbackContext.h"
#include "Misc/FileHelper.h"
#include "Misc/OutputDevice.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"
#include "Styling/CheckBoxState.h"
#include "Templates/Casts.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"
#include "Widgets/DeclarativeSyntaxSupport.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/SNullWidget.h"
#include "Widgets/SToolTip.h"
#include "Widgets/SWidget.h"
#include "Widgets/Text/STextBlock.h"

#include <dna3/DNA.h>
#include <dna3/Fragment.h>
#include <dna3/Views.h>
#include <dna3/types/Aliases.h>
#include <dna3/types/Objects.h>
#include <dna3/views/Descriptor.h>
#include <dna3algo/CoordinateSystem.h>
#include <dna3algo/Types.h>
#include <pma/ScopedPtr.h>
#include <tdm/CoordSys.h>
#include <tdm/Types.h>

namespace UE::DNA3Editor::DialogTests
{
	using namespace UE::DNA3Editor::TestSupport;

	// The fragments of the database the tests author, so that no data fixture is needed: five assets,
	// the first of two fragments, the third stating no name, the fourth stating the second's, the fifth
	// stating one no asset can bear and declaring the engine's coordinate system where the others
	// declare the authored one. Every fragment stands alone - joints under one root, raw controls
	// nothing reads - so any subset of them is a valid image. Authored composed, fragment 0 of the first
	// and of the second asset each hold a root part listing their objects, and the first's holds a
	// composition, "character", that attaches the second's part under the first's root joint, which a
	// part under the first's root part lists alone: it names the assets 1 and 2 and no other.
	struct FAuthoredFragment
	{
		uint32 AssetId;
		uint32 FragmentId;
		const TCHAR* AssetName;
		const TCHAR* FragmentName;
		int32 NumJoints;
		int32 NumControls;
		bool bInTheEnginesSystem;
	};
	static const FAuthoredFragment AuthoredFragments[] = {
		{1u, 0u, TEXT("first"), TEXT("body"), 3, 2, false},
		{1u, 1u, TEXT("first"), TEXT("head"), 2, 0, false},
		{2u, 0u, TEXT("second"), TEXT("whole"), 4, 1, false},
		{3u, 0u, TEXT(""), TEXT(""), 1, 0, false},
		{4u, 0u, TEXT("second"), TEXT(""), 1, 0, false},
		{5u, 0u, TEXT("a/b"), TEXT(""), 1, 0, true},
	};
	static const int32 WholeDatabase[] = {0, 1, 2, 3, 4, 5};
	static const int32 BodyAlone[] = {0};
	static const int32 HeadAlone[] = {1};
	static const int32 FirstWhole[] = {0, 1};
	static const int32 SecondAlone[] = {2};
	static const int32 ThirdAlone[] = {3};
	static const int32 FourthAlone[] = {4};
	static const int32 ComposedAssets[] = {0, 1, 2};
	static const int32 ComposingAssetWithTheThird[] = {0, 1, 3};

	// The first object of a kind fragment 0 of an asset of the authored database assigns.
	static n2io::PersistentId FirstOf(uint32 AssetId, n2io::ObjectType ObjectType)
	{
		return n2io::PersistentId::make(n2io::DatabaseId{7u}, n2io::AssetId{AssetId}, n2io::FragmentId{0u}, ObjectType, 0u);
	}

	static n2io::PersistentId AuthoredComposition()
	{
		return FirstOf(1u, dna3::objects::Composition);
	}

	// The authored system and the engine's in the library's terms.
	static const tdm::coord_sys AuthoredAxes = {tdm::axis_dir::right, tdm::axis_dir::up, tdm::axis_dir::front};
	static const tdm::rot_sign AuthoredSigns = {tdm::rot_dir::positive, tdm::rot_dir::positive, tdm::rot_dir::positive};
	static const tdm::coord_sys EngineAxes = {tdm::axis_dir::left, tdm::axis_dir::front, tdm::axis_dir::up};
	static const tdm::rot_sign EngineSigns = {tdm::rot_dir::negative, tdm::rot_dir::negative, tdm::rot_dir::positive};

	template <typename BufferType>
	static void SetText(BufferType Text, const TCHAR* Value)
	{
		const FTCHARToUTF8 Converted(Value);
		Text.resize(static_cast<n2io::LengthType>(Converted.Length()));
		for (int32 Index = 0; Index < Converted.Length(); ++Index)
		{
			Text[static_cast<n2io::LengthType>(Index)] = Converted.Get()[Index];
		}
	}

	enum class EDefect : uint8
	{
		None,
		// A mesh declaring another vertex count than its position pool holds: an Error of the semantic validation.
		MeshCount,
		// Every joint under one name and every raw control under another: a Warning of the semantic
		// validation for each after the first of its kind in the image.
		Names,
		// MeshCount, the mesh also mapped to its one channel twice: two Errors of two codes.
		MeshCountAndMapping,
		// A blend shape channel in an asset's fragment 0 and, in its other fragments, a mesh mapped to that
		// channel: sound as a whole, and an Error of the semantic validation in an image without fragment 0.
		AcrossFragments,
	};

	static pma::ScopedPtr<dna3::Fragment> AuthorFragment(const FAuthoredFragment& Authored, EDefect Defect, bool bComposed)
	{
		pma::MemoryResource* MemRes = FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);
		auto Fragment = pma::makeScoped<dna3::Fragment>(n2io::DatabaseId{7u}, n2io::AssetId{Authored.AssetId}, n2io::FragmentId{Authored.FragmentId}, MemRes);

		verify(dna3algo::setLODRanges(Fragment.get(), 1u).status == dna3algo::Status::Ok);
		auto Descriptor = Fragment->descriptor();
		SetText(Descriptor.databaseName(), TEXT("authored"));
		SetText(Descriptor.assetName(), Authored.AssetName);
		SetText(Descriptor.fragmentName(), Authored.FragmentName);
		Descriptor.setTranslationMeasure(dna3::TranslationMeasure::CM);
		Descriptor.setRotationMeasure(dna3::RotationMeasure::Degree);
		Descriptor.setCoordinateSystem(Authored.bInTheEnginesSystem ? EngineAxes : AuthoredAxes);
		Descriptor.setRotationSequence(tdm::rot_seq::xyz);
		Descriptor.setRotationSigns(Authored.bInTheEnginesSystem ? EngineSigns : AuthoredSigns);
		Descriptor.setFaceWindingOrder(Authored.bInTheEnginesSystem ? dna3::FaceWinding::CW : dna3::FaceWinding::CCW);

		// Joint j sits at (j, 2j, 3j) under the root, joint 0.
		auto Joints = Fragment->joints(0u);
		Joints.ids().resize(static_cast<n2io::LengthType>(Authored.NumJoints));
		const n2io::PersistentId Root = Joints.ids()[0];
		for (int32 Index = 0; Index < Authored.NumJoints; ++Index)
		{
			const n2io::LengthType Slot = static_cast<n2io::LengthType>(Index);
			const float At = static_cast<float>(Index);
			SetText(Joints.names()[Slot], Defect == EDefect::Names ? TEXT("joint") : *FString::Printf(TEXT("a%uf%uj%d"), Authored.AssetId, Authored.FragmentId, Index));
			Joints.parentIds()[Slot] = Root;
			Joints.neutralTranslations()[Slot] = tdm::fvec3{At, 2.0f * At, 3.0f * At};
			Joints.neutralTranslationAttributes()[Slot] = dna3::JointAttribute3{dna3::JointAttribute::TranslationX, dna3::JointAttribute::TranslationY, dna3::JointAttribute::TranslationZ};
			Joints.neutralRotations()[Slot] = tdm::fvec4{0.0f, 0.0f, 0.0f, 1.0f};
			Joints.neutralRotationAttributes()[Slot] = dna3::JointAttribute4{dna3::JointAttribute::QuaternionX, dna3::JointAttribute::QuaternionY, dna3::JointAttribute::QuaternionZ, dna3::JointAttribute::QuaternionW};
			Joints.neutralScales()[Slot] = tdm::fvec3{1.0f, 1.0f, 1.0f};
			Joints.neutralScaleAttributes()[Slot] = dna3::JointAttribute3{dna3::JointAttribute::ScaleX, dna3::JointAttribute::ScaleY, dna3::JointAttribute::ScaleZ};
		}

		if (Authored.NumControls > 0)
		{
			auto Controls = Fragment->rawControls(0u);
			Controls.ids().resize(static_cast<n2io::LengthType>(Authored.NumControls));
			for (int32 Index = 0; Index < Authored.NumControls; ++Index)
			{
				SetText(Controls.names()[static_cast<n2io::LengthType>(Index)], Defect == EDefect::Names ? TEXT("control") : *FString::Printf(TEXT("a%uf%u.c%d"), Authored.AssetId, Authored.FragmentId, Index));
			}
		}

		if (bComposed && Authored.FragmentId == 0u && (Authored.AssetId == 1u || Authored.AssetId == 2u))
		{
			Fragment->parts().ids().resize(1u);
			const n2io::PersistentId Part = Fragment->parts().ids()[0];
			TArray<n2io::PersistentId> Listed;
			for (int32 Index = 0; Index < Authored.NumJoints; ++Index)
			{
				Listed.Add(Fragment->joints(0u).ids()[static_cast<n2io::LengthType>(Index)]);
			}
			UE::RL5Module::Tests::ListMembers(*Fragment, Part, dna3::objects::Joint, Listed);
			Listed.Reset();
			for (int32 Index = 0; Index < Authored.NumControls; ++Index)
			{
				Listed.Add(Fragment->rawControls(0u).ids()[static_cast<n2io::LengthType>(Index)]);
			}
			if (Listed.Num() > 0)
			{
				UE::RL5Module::Tests::ListMembers(*Fragment, Part, dna3::objects::RawControl, Listed);
			}
			if (Authored.AssetId == 1u)
			{
				const n2io::PersistentId Endpoint = UE::RL5Module::Tests::AuthorEndpointPart(*Fragment, Part, Root);
				// The children are parallel to the parents.
				Fragment->compositions().ids().resize(1u);
				SetText(Fragment->compositions().names()[0], TEXT("character"));
				Fragment->compositions().attachmentParentPartIds()[0].resize(2u);
				Fragment->compositions().attachmentChildPartIds()[0][0] = Part;
				Fragment->compositions().attachmentParentPartIds()[0][1] = Endpoint;
				Fragment->compositions().attachmentChildPartIds()[0][1] = FirstOf(2u, dna3::objects::Part);
			}
		}

		if (Defect == EDefect::MeshCount || Defect == EDefect::MeshCountAndMapping)
		{
			auto Channels = Fragment->blendShapeChannels(0u);
			Channels.ids().resize(1u);
			SetText(Channels.names()[0], TEXT("channel"));
			auto Meshes = Fragment->meshes(0u);
			Meshes.ids().resize(1u);
			SetText(Meshes.names()[0], TEXT("mesh"));
			Meshes.numVertices()[0] = 3u;
			auto Geometries = Fragment->meshGeometries(0u).geometries();
			Geometries.resize(1u);
			Geometries[0].meshId() = Meshes.ids()[0];
			Geometries[0].positions().resize(1u);
			auto Pairs = Fragment->meshBlendShapeChannelMappings(0u).mappings();
			Pairs.resize(Defect == EDefect::MeshCount ? 1u : 2u);
			for (n2io::LengthType Index = 0; Index < Pairs.length(); ++Index)
			{
				Pairs[Index] = dna3::MeshBlendShapeChannelMapping{Meshes.ids()[0], Channels.ids()[0]};
			}
		}
		if (Defect == EDefect::AcrossFragments && Authored.FragmentId == 0u)
		{
			auto Channels = Fragment->blendShapeChannels(0u);
			Channels.ids().resize(1u);
			SetText(Channels.names()[0], TEXT("channel"));
		}
		if (Defect == EDefect::AcrossFragments && Authored.FragmentId != 0u)
		{
			auto Meshes = Fragment->meshes(0u);
			Meshes.ids().resize(1u);
			SetText(Meshes.names()[0], TEXT("mesh"));
			auto Pairs = Fragment->meshBlendShapeChannelMappings(0u).mappings();
			Pairs.resize(1u);
			// Fragment 0's first blend shape channel, as that fragment assigns it.
			Pairs[0] = dna3::MeshBlendShapeChannelMapping{Meshes.ids()[0], n2io::PersistentId::make(n2io::DatabaseId{7u}, n2io::AssetId{Authored.AssetId}, n2io::FragmentId{0u}, dna3::objects::BlendShapeChannel, 0u)};
		}
		return Fragment;
	}

	// The canonical image of the listed rows of AuthoredFragments; empty, with an error, when a step refuses.
	static TArray<uint8> AuthorImage(FAutomationTestBase& Test, TConstArrayView<int32> Rows, EDefect Defect = EDefect::None, bool bComposed = false)
	{
		auto DNA = pma::makeScoped<dna3::DNA>(FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
		for (const int32 Row : Rows)
		{
			if (!DNA->attach(AuthorFragment(AuthoredFragments[Row], Defect, bComposed)))
			{
				Test.AddError(TEXT("an authored fragment does not attach"));
				return TArray<uint8>();
			}
		}
		return CanonicalBytes(Test, *DNA);
	}

	// The image the library itself makes of an image in the authored system, in the engine's: a mutable
	// load, its conversion with the sequence its detector names, a canonical save.
	static TArray<uint8> InTheEnginesSystem(FAutomationTestBase& Test, TConstArrayView<uint8> Bytes)
	{
		pma::MemoryResource* MemRes = FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);
		auto Source = pma::makeScoped<dna3::MemoryStream>(MemRes);
		auto DNA = pma::makeScoped<dna3::DNA>(MemRes);
		auto Target = pma::makeScoped<dna3::MemoryStream>(MemRes);
		TArray<uint8> Converted;
		if (!Source->write(reinterpret_cast<const char*>(Bytes.GetData()), static_cast<std::size_t>(Bytes.Num())) || !Source->seek(0) || !DNA->load(Source.get()) ||
			!dna3algo::convertCoordinateSystem(DNA.get(), EngineAxes, dna3algo::detectRotationSequence(AuthoredAxes, tdm::rot_seq::xyz, EngineAxes), EngineSigns, dna3::FaceWinding::CW, MemRes) ||
			!DNA->save(Target.get(), dna3::SavePolicy::Canonical))
		{
			Test.AddError(TEXT("the library does not load, convert or save the authored image"));
			return Converted;
		}
		Converted.Append(reinterpret_cast<const uint8*>(Target->mappedData()), static_cast<int32>(Target->mappedSize()));
		return Converted;
	}

	// One import through the factory as the editor runs it, the dialog stood in for by a presenter.
	struct FDialogImport
	{
		UDNA3Asset* Asset = nullptr;
		TArray<UDNA3Asset*> Further;
		UPackage* Package = nullptr;
		bool bCancelled = false;
		int32 NumShown = 0;
		UDNA3AssetFactory* Factory = nullptr;

		// Whether an object is at the import's destination.
		bool HoldsAnObject(const TCHAR* Name) const
		{
			return StaticFindObjectFast(UObject::StaticClass(), Package, FName(Name), EFindObjectFlags::None, RF_NoFlags, EInternalObjectFlags::Garbage) != nullptr;
		}

		void Release()
		{
			TArray<UDNA3Asset*> Assets = Further;
			Assets.Add(Asset);
			for (UDNA3Asset* Made : Assets)
			{
				if (Made != nullptr)
				{
					Made->ClearFlags(RF_Public | RF_Standalone);
					Made->MarkAsGarbage();
				}
			}
		}
	};

	struct FImportRequest
	{
		// Of the task; a presenter set stands in for the dialog.
		bool bAutomatedTask = false;
		bool bAutomatedData = false;
		UDNA3ImportOptions* Options = nullptr;
		TFunction<bool(FDNA3ImportDialogModel&)> Presenter;
	};

	static FDialogImport Import(const FString& Path, const TCHAR* Name, const FImportRequest& Request)
	{
		FDialogImport Made;
		Made.Factory = NewObject<UDNA3AssetFactory>(GetTransientPackage());
		UAssetImportTask* Task = NewObject<UAssetImportTask>(GetTransientPackage());
		Task->bAutomated = Request.bAutomatedTask;
		Task->Filename = Path;
		Task->Options = Request.Options;
		Made.Factory->AssetImportTask = Task;
		if (Request.bAutomatedData)
		{
			Made.Factory->SetAutomatedAssetImportData(NewObject<UAutomatedAssetImportData>(GetTransientPackage()));
		}
		if (Request.Presenter)
		{
			Made.Factory->DialogPresenter = [&Made, &Request](FDNA3ImportDialogModel& Model)
			{
				++Made.NumShown;
				return Request.Presenter(Model);
			};
		}

		Made.Package = CreatePackage(*FString::Printf(TEXT("/Temp/RigLogic5Tests/%s"), Name));
		Made.Package->SetFlags(RF_Transient);
		Made.Asset = Cast<UDNA3Asset>(Made.Factory->ImportObject(UDNA3Asset::StaticClass(), Made.Package, FName(Name), RF_Public | RF_Standalone | RF_Transient, Path, nullptr, Made.bCancelled));
		for (UObject* Object : Made.Factory->GetAdditionalImportedObjects())
		{
			Made.Further.Add(Cast<UDNA3Asset>(Object));
		}
		// The presenter refers to this function's locals.
		Made.Factory->DialogPresenter = nullptr;
		return Made;
	}

	static FDialogImport ImportThroughDialog(const FString& Path, const TCHAR* Name, TFunction<bool(FDNA3ImportDialogModel&)> Presenter)
	{
		FImportRequest Request;
		Request.Presenter = MoveTemp(Presenter);
		return Import(Path, Name, Request);
	}

	static bool StoresExactly(const UDNA3Asset* Asset, const TArray<uint8>& Expected)
	{
		const TSharedPtr<const FDNA3Image> Image = Asset != nullptr ? Asset->GetImage() : nullptr;
		return Image.IsValid() && Expected.Num() > 0 && Image->GetBytes().Num() == Expected.Num() && FMemory::Memcmp(Image->GetBytes().GetData(), Expected.GetData(), Expected.Num()) == 0;
	}

	// Whether Asset describes exactly the listed rows of AuthoredFragments, each under its DNA3 asset.
	static bool Describes(const UDNA3Asset* Asset, TConstArrayView<int32> Rows)
	{
		const TSharedPtr<const FDNA3Image> Image = Asset != nullptr ? Asset->GetImage() : nullptr;
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedImage = Image.IsValid() ? Image->TryLock() : FDNA3ImageLock<UE::DNA3Module::FFixedResidency>();
		bool bDescribes = Image.IsValid() && static_cast<int32>(LockedImage->GetDNA().fragments().size()) == Rows.Num();
		for (int32 Index = 0; bDescribes && Index < Rows.Num(); ++Index)
		{
			const FAuthoredFragment& Authored = AuthoredFragments[Rows[Index]];
			const dna3::Fragment* Held = LockedImage->GetDNA().fragments()[Index];
			bDescribes = static_cast<uint32>(Held->assetId()) == Authored.AssetId && static_cast<uint32>(Held->fragmentId()) == Authored.FragmentId && UE::DNA3Editor::TextOf(Held->descriptor().fragmentName()) == Authored.FragmentName;
		}
		return bDescribes;
	}

	static TArray<uint32> FragmentIdsOf(const UDNA3Asset* Asset)
	{
		TArray<uint32> Ids;
		if (Asset != nullptr)
		{
			if (const TSharedPtr<const FDNA3Image> Image = Asset->GetImage())
			{
				const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedImage = Image->TryLock();
				for (const dna3::Fragment* Fragment : LockedImage->GetDNA().fragments())
				{
					Ids.Add(static_cast<uint32>(Fragment->fragmentId()));
				}
			}
		}
		return Ids;
	}
}

// The model lists the assets and fragments of a multi-asset image as the image states them - ids, names,
// LOD counts, the object types with their counts - against the table the image was authored from, every
// fragment ticked; options naming an asset, or fragments of one, tick those alone; the sequence is one where
// the ticked assets agree and one per asset where they do not.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ImportDialogListsTheFragmentsOfTheImage,
	"RigLogic5.DNA3.ImportDialog.TheModelListsTheFragmentsOfTheImage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ImportDialogListsTheFragmentsOfTheImage::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::DialogTests;

	const FScopedFile File(*this, TEXT("DialogListing.dna3"), AuthorImage(*this, WholeDatabase));
	if (File.Path.IsEmpty())
	{
		return false;
	}
	const FDNA3ImportSource Source = UDNA3AssetFactory::ReadSource(File.Path);
	if (!TestTrue(TEXT("the authored database passes its validation as read"), Source.Image.IsValid()))
	{
		return false;
	}

	FDNA3ImportDialogModel Model(Source, *GetDefault<UDNA3ImportOptions>());
	int32 NumListed = 0;
	TArray<uint32> AssetIds;
	for (const FDNA3ImportDialogAsset& Asset : Model.GetAssets())
	{
		AssetIds.Add(Asset.AssetId);
		TestEqual(TEXT("database id"), Asset.DatabaseId, 7u);
		TestEqual(TEXT("database name"), Asset.DatabaseName, FString(TEXT("authored")));
		for (const FDNA3ImportDialogFragment& Listed : Asset.Fragments)
		{
			const FAuthoredFragment* Authored = Algo::FindByPredicate(AuthoredFragments, [&Asset, &Listed](const FAuthoredFragment& Candidate) { return Candidate.AssetId == Asset.AssetId && Candidate.FragmentId == Listed.FragmentId; });
			if (!TestNotNull(*FString::Printf(TEXT("fragment %u of asset %u was authored"), Listed.FragmentId, Asset.AssetId), Authored))
			{
				continue;
			}
			++NumListed;
			TestEqual(TEXT("asset name"), Asset.Name, FString(Authored->AssetName));
			TestEqual(TEXT("fragment name"), Listed.Name, FString(Authored->FragmentName));
			TestEqual(TEXT("LOD count"), Listed.NumLODs, 1);
			TestTrue(TEXT("ticked"), Listed.bSelected);
			TestEqual(TEXT("object types"), Listed.ObjectTypes.Num(), Authored->NumControls > 0 ? 2 : 1);
			for (const FDNA3ImportDialogObjectType& ObjectType : Listed.ObjectTypes)
			{
				const bool bJoints = FCString::Strcmp(ObjectType.Label, TEXT("Joints")) == 0;
				TestTrue(TEXT("the type is joints or raw controls"), bJoints || FCString::Strcmp(ObjectType.Label, TEXT("Raw controls")) == 0);
				TestEqual(TEXT("objects of the type"), ObjectType.Num, bJoints ? Authored->NumJoints : Authored->NumControls);
			}
		}
	}
	TestEqual(TEXT("every authored fragment is listed once"), NumListed, static_cast<int32>(UE_ARRAY_COUNT(AuthoredFragments)));
	TestTrue(TEXT("the assets are listed once each"), AssetIds == TArray<uint32>({1u, 2u, 3u, 4u, 5u}));
	TestEqual(TEXT("fragments of the first asset"), Model.GetAssets().Num() > 0 ? Model.GetAssets()[0].Fragments.Num() : 0, 2);
	TestTrue(TEXT("the import may go ahead"), Model.CanImport());
	TestEqual(TEXT("one import per asset"), Model.MakeImports().Num(), 5);

	// The fifth asset declares the engine's system already; the others are relabelled into it.
	TestEqual(TEXT("assets that disagree show a sequence each"), Model.GetRotationSequence(), FString(TEXT("XZY (asset 1), XZY (asset 2), XZY (asset 3), XZY (asset 4), XYZ (asset 5)")));
	Model.SetAssetSelected(4, false);
	TestEqual(TEXT("assets that agree show one"), Model.GetRotationSequence(), FString(TEXT("XZY")));

	UDNA3ImportOptions* Second = NewObject<UDNA3ImportOptions>(GetTransientPackage());
	Second->AssetId = 2;
	const FDNA3ImportDialogModel Narrowed(Source, *Second);
	TestEqual(TEXT("options naming an asset tick none of the first asset's fragments"), Narrowed.GetNumSelectedFragments(0), 0);
	TestEqual(TEXT("its own"), Narrowed.GetNumSelectedFragments(1), 1);
	TestEqual(TEXT("and none of the third's"), Narrowed.GetNumSelectedFragments(2), 0);

	UDNA3ImportOptions* Head = NewObject<UDNA3ImportOptions>(GetTransientPackage());
	Head->AssetId = 1;
	Head->FragmentIds = {1u};
	const FDNA3ImportDialogModel NarrowedToAFragment(Source, *Head);
	TestTrue(TEXT("options naming a fragment tick that fragment alone"), NarrowedToAFragment.GetNumSelectedFragments(0) == 1 && NarrowedToAFragment.GetAssets()[0].Fragments[1].bSelected && NarrowedToAFragment.GetNumSelectedFragments(1) == 0);

	return true;
}

// A selection imports exactly itself: with one fragment of the first asset unticked, the import makes one
// asset per DNA3 asset - the first under the import's name holding the ticked fragment alone, the others
// beside it under the name the image states, or under the id where it states none, one an earlier asset took
// or one no asset can bear - and each stores, byte for byte, the image of its fragments authored alone. A
// reimport of the narrowed asset takes the same fragment again and asks nobody.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ImportDialogASelectionImportsExactlyThat,
	"RigLogic5.DNA3.ImportDialog.ASelectionImportsExactlyThatAndNothingElse",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ImportDialogASelectionImportsExactlyThat::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::DialogTests;

	const FScopedFile File(*this, TEXT("DialogSelection.dna3"), AuthorImage(*this, WholeDatabase));
	if (File.Path.IsEmpty())
	{
		return false;
	}

	FDialogImport Made = ImportThroughDialog(File.Path, TEXT("DialogSelection"), [](FDNA3ImportDialogModel& Model)
	{
		Model.SetCoordinateSystem(AuthoredSystem());
		Model.SetFragmentSelected(0, 0, false);
		return true;
	});
	TestEqual(TEXT("the dialog is shown once"), Made.NumShown, 1);
	TestFalse(TEXT("the import is not cancelled"), Made.bCancelled);
	if (TestNotNull(TEXT("the first asset is imported"), Made.Asset) && TestEqual(TEXT("further assets"), Made.Further.Num(), 4) && TestFalse(TEXT("each further asset is imported"), Made.Further.Contains(nullptr)))
	{
		TestEqual(TEXT("the first asset's id"), UE::RL5Module::Tests::RegistryTag(*Made.Asset, TEXT("AssetId")), FString(TEXT("1")));
		TestTrue(TEXT("it holds the ticked fragment alone"), FragmentIdsOf(Made.Asset) == TArray<uint32>({1u}));
		TestTrue(TEXT("and stores the image of that fragment authored alone"), StoresExactly(Made.Asset, AuthorImage(*this, HeadAlone)));
		TestTrue(TEXT("its import data names the fragment"), Made.Asset->AssetImportData != nullptr && Made.Asset->AssetImportData->FragmentIds == TArray<uint32>({1u}));

		TestEqual(TEXT("the second asset's id"), UE::RL5Module::Tests::RegistryTag(*Made.Further[0], TEXT("AssetId")), FString(TEXT("2")));
		TestEqual(TEXT("it is named after the asset as the image states it"), Made.Further[0]->GetPathName(), FString(TEXT("/Temp/RigLogic5Tests/DialogSelection_second.DialogSelection_second")));
		TestTrue(TEXT("and stores the image of the asset authored alone"), StoresExactly(Made.Further[0], AuthorImage(*this, SecondAlone)));
		TestTrue(TEXT("its import data names no fragment: the whole asset"), Made.Further[0]->AssetImportData != nullptr && Made.Further[0]->AssetImportData->FragmentIds.IsEmpty());

		TestEqual(TEXT("the third asset's id"), UE::RL5Module::Tests::RegistryTag(*Made.Further[1], TEXT("AssetId")), FString(TEXT("3")));
		TestEqual(TEXT("an asset the image states no name for is named by its id"), Made.Further[1]->GetPathName(), FString(TEXT("/Temp/RigLogic5Tests/DialogSelection_3.DialogSelection_3")));
		TestTrue(TEXT("and stores the image of the asset authored alone"), StoresExactly(Made.Further[1], AuthorImage(*this, ThirdAlone)));

		TestEqual(TEXT("the fourth asset's id"), UE::RL5Module::Tests::RegistryTag(*Made.Further[2], TEXT("AssetId")), FString(TEXT("4")));
		TestEqual(TEXT("an asset stating a name an earlier one took is named by its id"), Made.Further[2]->GetPathName(), FString(TEXT("/Temp/RigLogic5Tests/DialogSelection_4.DialogSelection_4")));
		TestTrue(TEXT("and stores the image of the asset authored alone"), StoresExactly(Made.Further[2], AuthorImage(*this, FourthAlone)));

		TestEqual(TEXT("the fifth asset's id"), UE::RL5Module::Tests::RegistryTag(*Made.Further[3], TEXT("AssetId")), FString(TEXT("5")));
		TestEqual(TEXT("an asset stating a name no asset can bear is named by its id"), Made.Further[3]->GetPathName(), FString(TEXT("/Temp/RigLogic5Tests/DialogSelection_5.DialogSelection_5")));
		if (const TSharedPtr<const FDNA3Image> Image = Made.Further[3]->GetImage())
		{
			TestTrue(TEXT("and, authored in the engine's system, is stored in the dialog's"), Image->TryLock()->GetDNA().fragments()[0]->descriptor().coordinateSystem() == AuthoredAxes);
		}

		const int32 NumShown = Made.NumShown;
		Made.Factory->DialogPresenter = [&Made](FDNA3ImportDialogModel&) { ++Made.NumShown; return true; };
		TestTrue(TEXT("the narrowed asset reimports"), Made.Factory->Reimport(Made.Asset) == EReimportResult::Succeeded);
		Made.Factory->DialogPresenter = nullptr;
		TestEqual(TEXT("a reimport shows no dialog"), Made.NumShown, NumShown);
		TestTrue(TEXT("and stores the same fragment again"), StoresExactly(Made.Asset, AuthorImage(*this, HeadAlone)));

		// The asset's twin holding the bytes with their header overwritten: it hands out no image, and the
		// editor's reimport makes it whole; the undo of that reimport gives back what the asset held, no image,
		// reading no byte and running no gate, and the redo the image.
		UDNA3Asset* Invalid = DuplicateObject<UDNA3Asset>(Made.Asset, GetTransientPackage());
		// Once, as the asset is loaded: an undo runs no gate.
		AddExpectedErrorPlain(Invalid->GetPathName() + TEXT(": the stored image fails the load gates (Header, IndexTable): InvalidHeader"), EAutomationExpectedErrorFlags::Contains, 1);
		if (UE::RL5Module::Tests::LoadInPlace(*this, *Invalid, *Invalid, UE::RL5Module::Tests::BreakTheHeader))
		{
			TestFalse(TEXT("an asset whose bytes the load gates refuse hands out no image"), Invalid->GetImage().IsValid());
			Invalid->SetFlags(RF_Transactional);
			GEditor->BeginTransaction(FText::FromString(TEXT("RigLogic5 test: reimport")));
			TestTrue(TEXT("the invalid asset reimports"), Made.Factory->Reimport(Invalid) == EReimportResult::Succeeded);
			GEditor->EndTransaction();
			TestTrue(TEXT("and stores the same fragment again"), StoresExactly(Invalid, AuthorImage(*this, HeadAlone)));
			if (TestTrue(TEXT("the reimport undoes"), GEditor->UndoTransaction()))
			{
				TestFalse(TEXT("the undone asset hands out no image again"), Invalid->GetImage().IsValid());
				TestTrue(TEXT("the reimport redoes"), GEditor->RedoTransaction());
				TestTrue(TEXT("the redone asset stores the same fragment"), StoresExactly(Invalid, AuthorImage(*this, HeadAlone)));
			}
		}
		Invalid->MarkAsGarbage();

		// The asset's twin as an import that recorded no DatabaseName to NumFragments left it, by another build,
		// its source moved to a file of other bytes, reimported in a transaction: the undo gives back its image,
		// its six tags and its import data byte for byte, and the redo the reimport's.
		const FScopedFile Moved(*this, TEXT("DialogSelectionMoved.dna3"), AuthorImage(*this, HeadAlone, EDefect::Names));
		UDNA3Asset* Earlier = DuplicateObject<UDNA3Asset>(Made.Asset, GetTransientPackage());
		if (!Moved.Path.IsEmpty() && TestTrue(TEXT("the twin holds import data"), Earlier->AssetImportData != nullptr))
		{
			UDNA3AssetImportData* Recorded = Earlier->AssetImportData;
			Recorded->DatabaseName.Reset();
			Recorded->AssetName.Reset();
			Recorded->NumLODs = 0u;
			Recorded->NumFragments = 0u;
			Recorded->DNA3Revision = TEXT("0000000000000000000000000000000000000000");
			Made.Factory->SetReimportPaths(Earlier, TArray<FString>({Moved.Path}));
			const FString UnrecordedTags = TEXT("DatabaseId=7, DatabaseName=, AssetId=1, AssetName=, NumLODs=0, NumFragments=0");
			TestEqual(TEXT("the twin's tags are what its import data recorded"), UE::RL5Module::Tests::ImageTagsOf(*Earlier), UnrecordedTags);
			const TArray<uint8> RecordedBefore = UE::RL5Module::Tests::SerializedState(*Recorded);
			Earlier->SetFlags(RF_Transactional);
			GEditor->BeginTransaction(FText::FromString(TEXT("RigLogic5 test: reimport over an earlier record")));
			TestTrue(TEXT("the twin reimports"), Made.Factory->Reimport(Earlier) == EReimportResult::Succeeded);
			GEditor->EndTransaction();
			const TArray<uint8> RecordedAfter = UE::RL5Module::Tests::SerializedState(*Earlier->AssetImportData);
			TestTrue(TEXT("and stores the moved file's image"), StoresExactly(Earlier, AuthorImage(*this, HeadAlone, EDefect::Names)));
			TestEqual(TEXT("its tags are the first import's"), UE::RL5Module::Tests::ImageTagsOf(*Earlier), UE::RL5Module::Tests::ImageTagsOf(*Made.Asset));
			TestTrue(TEXT("and its import data changed"), RecordedAfter != RecordedBefore);
			if (TestTrue(TEXT("the reimport over an earlier record undoes"), GEditor->UndoTransaction()))
			{
				TestTrue(TEXT("the undone twin stores the first import's image again"), StoresExactly(Earlier, AuthorImage(*this, HeadAlone)));
				TestEqual(TEXT("its tags are the earlier record's again"), UE::RL5Module::Tests::ImageTagsOf(*Earlier), UnrecordedTags);
				TestTrue(TEXT("and its import data is the earlier record, byte for byte"), Earlier->AssetImportData == Recorded && UE::RL5Module::Tests::SerializedState(*Recorded) == RecordedBefore);
				TestTrue(TEXT("the reimport over an earlier record redoes"), GEditor->RedoTransaction());
				TestTrue(TEXT("the redone twin stores the moved file's image"), StoresExactly(Earlier, AuthorImage(*this, HeadAlone, EDefect::Names)));
				TestEqual(TEXT("its tags are the first import's again"), UE::RL5Module::Tests::ImageTagsOf(*Earlier), UE::RL5Module::Tests::ImageTagsOf(*Made.Asset));
				TestTrue(TEXT("and its import data is the reimport's, byte for byte"), Earlier->AssetImportData == Recorded && UE::RL5Module::Tests::SerializedState(*Recorded) == RecordedAfter);
			}
		}
		Earlier->MarkAsGarbage();
	}
	Made.Release();

	FDialogImport Whole = ImportThroughDialog(File.Path, TEXT("DialogSelectionWhole"), [](FDNA3ImportDialogModel& Model)
	{
		Model.SetCoordinateSystem(AuthoredSystem());
		for (int32 AssetIndex = 1; AssetIndex < Model.GetAssets().Num(); ++AssetIndex)
		{
			Model.SetAssetSelected(AssetIndex, false);
		}
		return true;
	});
	if (TestNotNull(TEXT("the first asset is imported whole"), Whole.Asset))
	{
		TestEqual(TEXT("with no further asset"), Whole.Further.Num(), 0);
		TestTrue(TEXT("it holds both fragments"), FragmentIdsOf(Whole.Asset) == TArray<uint32>({0u, 1u}));
		TestTrue(TEXT("and stores the image of the asset authored alone"), StoresExactly(Whole.Asset, AuthorImage(*this, FirstWhole)));
	}
	Whole.Release();
	return true;
}

// The dialog's coordinate system is the one the import stores the image in: left at the engine's own, the
// stored image declares it and the sequence the library's detector names (XZY for a rig authored XYZ with Y up
// and Z front), a joint authored at (1, 2, 3) sits at (-1, 3, 2), and the bytes are the library's own
// conversion; set to the rig's own system, the image is kept as read. The model's read-only sequence follows.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ImportDialogTheCoordinateSystemReachesTheFactory,
	"RigLogic5.DNA3.ImportDialog.TheCoordinateSystemReachesTheFactory",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ImportDialogTheCoordinateSystemReachesTheFactory::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::DialogTests;

	const TArray<uint8> Authored = AuthorImage(*this, SecondAlone);
	const FScopedFile File(*this, TEXT("DialogSystem.dna3"), Authored);
	if (File.Path.IsEmpty())
	{
		return false;
	}

	FString ShownSequence;
	FDialogImport Engine = ImportThroughDialog(File.Path, TEXT("DialogSystemEngine"), [&ShownSequence](FDNA3ImportDialogModel& Model)
	{
		ShownSequence = Model.GetRotationSequence();
		return true;
	});
	TestEqual(TEXT("the dialog shows the detected sequence for the engine's system"), ShownSequence, FString(TEXT("XZY")));
	if (TestNotNull(TEXT("the asset is imported"), Engine.Asset))
	{
		TestTrue(TEXT("the import data records the engine's system"), Engine.Asset->AssetImportData != nullptr && Engine.Asset->AssetImportData->CoordinateSystem == FDNA3CoordinateSystem());
		TestTrue(TEXT("the stored bytes are the library's conversion to the engine's system"), StoresExactly(Engine.Asset, InTheEnginesSystem(*this, Authored)));
		if (const TSharedPtr<const FDNA3Image> Image = Engine.Asset->GetImage())
		{
			const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedImage = Image->TryLock();
			const dna3::Fragment* Fragment = LockedImage->GetDNA().fragments()[0];
			const dna3::Descriptor<dna3::ReadOnly> Descriptor = Fragment->descriptor();
			TestTrue(TEXT("the stored image declares the engine's axes"), Descriptor.coordinateSystem() == EngineAxes);
			TestTrue(TEXT("the engine's rotation directions"), Descriptor.rotationSigns() == EngineSigns);
			TestTrue(TEXT("the sequence the detector names"), Descriptor.rotationSequence() == dna3algo::detectRotationSequence(AuthoredAxes, tdm::rot_seq::xyz, EngineAxes));
			TestTrue(TEXT("which is XZY"), Descriptor.rotationSequence() == tdm::rot_seq::xzy);
			TestTrue(TEXT("and clockwise faces"), Descriptor.faceWindingOrder() == dna3::FaceWinding::CW);
			const tdm::fvec3 Translation = Fragment->joints(0u).neutralTranslations()[1];
			TestTrue(TEXT("a joint authored at (1, 2, 3) is stored at (-1, 3, 2)"), Translation[0] == -1.0f && Translation[1] == 3.0f && Translation[2] == 2.0f);
		}
	}
	Engine.Release();

	FDialogImport Own = ImportThroughDialog(File.Path, TEXT("DialogSystemOwn"), [&ShownSequence](FDNA3ImportDialogModel& Model)
	{
		Model.SetCoordinateSystem(AuthoredSystem());
		ShownSequence = Model.GetRotationSequence();
		return true;
	});
	TestEqual(TEXT("the dialog shows the rig's own sequence for the rig's own system"), ShownSequence, FString(TEXT("XYZ")));
	if (TestNotNull(TEXT("the asset is imported in its own system"), Own.Asset))
	{
		TestTrue(TEXT("the import data records that system"), Own.Asset->AssetImportData != nullptr && Own.Asset->AssetImportData->CoordinateSystem == AuthoredSystem());
		TestTrue(TEXT("and the image is kept as read"), StoresExactly(Own.Asset, Authored));
	}
	Own.Release();
	return true;
}

// Two axes in one direction span no system: the model refuses the import in the library's word for it - the
// status the library's conversion itself gives the image - shows no sequence, makes no import, and a dialog
// closed on it is a cancelled import that leaves no asset; a valid system lifts the refusal.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ImportDialogAnInvalidSystemDisablesImport,
	"RigLogic5.DNA3.ImportDialog.AnInvalidSystemDisablesImportWithTheLibrarysVerdict",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ImportDialogAnInvalidSystemDisablesImport::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::DialogTests;

	const TArray<uint8> Authored = AuthorImage(*this, SecondAlone);
	const FScopedFile File(*this, TEXT("DialogNoSystem.dna3"), Authored);
	if (File.Path.IsEmpty())
	{
		return false;
	}
	FDNA3CoordinateSystem NoSystem;
	NoSystem.YAxis = NoSystem.XAxis;

	// The library's own verdict on the image and that target.
	dna3algo::Status Verdict = dna3algo::Status::Ok;
	{
		pma::MemoryResource* MemRes = FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);
		auto Stream = pma::makeScoped<dna3::MemoryStream>(MemRes);
		auto DNA = pma::makeScoped<dna3::DNA>(MemRes);
		const tdm::coord_sys NoAxes = {tdm::axis_dir::left, tdm::axis_dir::left, tdm::axis_dir::up};
		if (TestTrue(TEXT("the library loads the authored image"), Stream->write(reinterpret_cast<const char*>(Authored.GetData()), static_cast<std::size_t>(Authored.Num())) && Stream->seek(0) && DNA->load(Stream.get())))
		{
			Verdict = dna3algo::convertCoordinateSystem(DNA.get(), NoAxes, dna3algo::detectRotationSequence(AuthoredAxes, tdm::rot_seq::xyz, NoAxes), EngineSigns, dna3::FaceWinding::CW, MemRes).status;
		}
	}
	TestTrue(TEXT("the library refuses the target as invalid"), Verdict == dna3algo::Status::InvalidTarget);

	FDNA3ImportDialogModel Model(UDNA3AssetFactory::ReadSource(File.Path), *GetDefault<UDNA3ImportOptions>());
	TestTrue(TEXT("the engine's system may be imported"), Model.CanImport() && Model.GetCoordinateSystemVerdict() == dna3algo::Status::Ok);
	Model.SetCoordinateSystem(NoSystem);
	TestFalse(TEXT("no system may not"), Model.CanImport());
	TestTrue(TEXT("the model's verdict is the library's"), Model.GetCoordinateSystemVerdict() == Verdict);
	TestTrue(TEXT("the refusal carries the library's word for it"), Model.GetRefusal().ToString().Contains(UTF8_TO_TCHAR(dna3algo::statusName(Verdict)), ESearchCase::CaseSensitive));
	TestTrue(TEXT("no sequence is shown"), Model.GetRotationSequence().IsEmpty());
	TestEqual(TEXT("no import is made"), Model.MakeImports().Num(), 0);
	Model.SetCoordinateSystem(AuthoredSystem());
	TestTrue(TEXT("a valid system lifts the refusal"), Model.CanImport() && Model.GetRefusal().IsEmpty());

	FDialogImport Made = ImportThroughDialog(File.Path, TEXT("DialogNoSystem"), [&NoSystem](FDNA3ImportDialogModel& Shown)
	{
		Shown.SetCoordinateSystem(NoSystem);
		return true;
	});
	TestEqual(TEXT("the dialog is shown once"), Made.NumShown, 1);
	TestNull(TEXT("a dialog closed on a refused system imports nothing"), Made.Asset);
	TestTrue(TEXT("the import is reported cancelled: the file itself passed"), Made.bCancelled);
	TestFalse(TEXT("and nothing is at the destination"), Made.HoldsAnObject(TEXT("DialogNoSystem")));
	Made.Release();
	return true;
}

// A file the load and structural gates pass is listed, and the semantic validation judges the asset taken: of
// a file of a sound asset and one with an Error, the sound one imports through the dialog fully validated and
// the other is refused with its line, leaving no asset. An image that fails its validation as read cannot be
// imported from the dialog and is not listed: one that passes the load gates with a broken unit layout is
// refused by the structural gates; one the load gates refuse by those; a dialog closed on any of them is a
// failed import, not a cancelled one, and leaves no asset.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ImportDialogAnImageFailingValidationCannotBeImported,
	"RigLogic5.DNA3.ImportDialog.AnImageFailingValidationCannotBeImported",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ImportDialogAnImageFailingValidationCannotBeImported::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::DialogTests;

	const TArray<uint8> Sound = AuthorImage(*this, SecondAlone);
	auto TwoAssets = pma::makeScoped<dna3::DNA>(FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
	const bool bAuthored = TwoAssets->attach(AuthorFragment(AuthoredFragments[SecondAlone[0]], EDefect::None, false)) &&
		TwoAssets->attach(AuthorFragment(AuthoredFragments[ThirdAlone[0]], EDefect::MeshCount, false));
	const FScopedFile Defective(*this, TEXT("DialogDefective.dna3"), bAuthored ? CanonicalBytes(*this, *TwoAssets) : TArray<uint8>());
	TArray<uint8> Half = Sound;
	Half.SetNum(Half.Num() / 2);
	const FScopedFile Truncated(*this, TEXT("DialogTruncated.dna3"), Half);
	if (Defective.Path.IsEmpty() || Truncated.Path.IsEmpty())
	{
		return false;
	}
	AddExpectedError(TEXT("asset 3: the image as stored failed the semantic validation"), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedError(TEXT("asset 3: the image as stored: the first error"), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedError(TEXT("the image failed the load gates"), EAutomationExpectedErrorFlags::Contains, 0);

	const auto Confirm = [](FDNA3ImportDialogModel&) { return true; };
	{
		const FDNA3ImportDialogModel Model(UDNA3AssetFactory::ReadSource(Defective.Path), *GetDefault<UDNA3ImportOptions>());
		TestTrue(TEXT("the file of a sound asset and one with an Error passes as read, with no finding"), Model.GetSource().Image.IsValid() && Model.GetSource().Report.Refusal == EDNA3ImportRefusal::None && Model.GetSource().Report.IssueStats.IsEmpty());
		TestTrue(TEXT("both its assets are listed"), Model.GetAssets().Num() == 2 && Model.GetAssets()[0].AssetId == 2u && Model.GetAssets()[1].AssetId == 3u);
		TestTrue(TEXT("and it may be imported"), Model.CanImport());

		FDialogImport Taken = ImportThroughDialog(Defective.Path, TEXT("DialogDefectiveSound"), [](FDNA3ImportDialogModel& Shown)
		{
			Shown.SetCoordinateSystem(AuthoredSystem());
			Shown.SetAssetSelected(1, false);
			return true;
		});
		TestTrue(TEXT("the sound asset taken imports"), Taken.Asset != nullptr && Taken.Further.IsEmpty() && StoresExactly(Taken.Asset, Sound));
		TestTrue(TEXT("its image fully validated"), Taken.Asset != nullptr && Taken.Asset->GetImage()->TryLock()->IsFullyValidated());
		Taken.Release();

		FDialogImport Made = ImportThroughDialog(Defective.Path, TEXT("DialogDefective"), [](FDNA3ImportDialogModel& Shown) { Shown.SetAssetSelected(0, false); return true; });
		TestEqual(TEXT("the dialog is shown once"), Made.NumShown, 1);
		TestNull(TEXT("the asset with the Error taken imports nothing"), Made.Asset);
		TestFalse(TEXT("the import failed: it is not reported cancelled"), Made.bCancelled);
		TestFalse(TEXT("and nothing is at the destination"), Made.HoldsAnObject(TEXT("DialogDefective")));
		Made.Release();
	}
	{
		const FDNA3ImportDialogModel Model(UDNA3AssetFactory::ReadSource(Truncated.Path), *GetDefault<UDNA3ImportOptions>());
		TestTrue(TEXT("the truncated image is refused by the load gates"), !Model.GetSource().Image.IsValid() && Model.GetSource().Report.Refusal == EDNA3ImportRefusal::Load);
		TestEqual(TEXT("nothing of it is listed"), Model.GetAssets().Num(), 0);
		TestFalse(TEXT("it may not be imported"), Model.CanImport());
		TestTrue(TEXT("the refusal is the load gates' line"), !Model.GetSource().Refusal.IsEmpty() && Model.GetRefusal().ToString() == Model.GetSource().Refusal);

		FDialogImport Made = ImportThroughDialog(Truncated.Path, TEXT("DialogTruncated"), Confirm);
		TestNull(TEXT("a dialog closed on it imports nothing"), Made.Asset);
		TestFalse(TEXT("the import failed: it is not reported cancelled"), Made.bCancelled);
		TestFalse(TEXT("and nothing is at the destination"), Made.HoldsAnObject(TEXT("DialogTruncated")));
		Made.Release();
	}

	// An image behind sound load gates with a broken unit layout is found, not authored: one word of the
	// sound image after another is overwritten until the library's own gates place the result in that class.
	TArray<uint8> Broken;
	for (int32 Word = 0; (Word + 1) * 4 <= Sound.Num() && Broken.IsEmpty(); ++Word)
	{
		TArray<uint8> Candidate = Sound;
		FMemory::Memset(Candidate.GetData() + Word * 4, 0xF0, 4);
		TArray<uint8> Kept = Candidate;
		const TSharedPtr<FDNA3Image> Image = FDNA3ImageTestSeam::Load(MoveTemp(Candidate)).Image;
		if (Image.IsValid() && !Image->TryLock()->GetDNA().validate(dna3::ValidationTier::UnitLayout))
		{
			Broken = MoveTemp(Kept);
		}
	}
	if (Broken.IsEmpty())
	{
		AddWarning(TEXT("skipped in part: no word of the authored image breaks its unit layout behind sound load gates"));
		return true;
	}
	const FScopedFile BrokenFile(*this, TEXT("DialogBrokenLayout.dna3"), Broken);
	if (!BrokenFile.Path.IsEmpty())
	{
		AddExpectedError(TEXT("the image as read failed the structural validation gates"), EAutomationExpectedErrorFlags::Contains, 1);
		const FDNA3ImportDialogModel Model(UDNA3AssetFactory::ReadSource(BrokenFile.Path), *GetDefault<UDNA3ImportOptions>());
		TestTrue(TEXT("the image with a broken unit layout is refused by the structural gates"), !Model.GetSource().Image.IsValid() && Model.GetSource().Report.Refusal == EDNA3ImportRefusal::Structural);
		TestEqual(TEXT("nothing of it is read into a listing"), Model.GetAssets().Num(), 0);
		TestFalse(TEXT("it may not be imported"), Model.CanImport());
	}
	return true;
}

// Cancel imports nothing: the factory reports the operation cancelled, hands out no asset and no further
// asset, and nothing is at the destination or beside it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ImportDialogCancelLeavesNoAsset,
	"RigLogic5.DNA3.ImportDialog.CancelLeavesNoAsset",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ImportDialogCancelLeavesNoAsset::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::DialogTests;

	const FScopedFile File(*this, TEXT("DialogCancel.dna3"), AuthorImage(*this, WholeDatabase));
	if (File.Path.IsEmpty())
	{
		return false;
	}
	bool bCouldImport = false;
	FDialogImport Made = ImportThroughDialog(File.Path, TEXT("DialogCancel"), [&bCouldImport](FDNA3ImportDialogModel& Model)
	{
		bCouldImport = Model.CanImport();
		return false;
	});
	TestEqual(TEXT("the dialog is shown once"), Made.NumShown, 1);
	TestTrue(TEXT("over a source it could have imported"), bCouldImport);
	TestTrue(TEXT("the import is reported cancelled"), Made.bCancelled);
	TestNull(TEXT("no asset is handed out"), Made.Asset);
	TestEqual(TEXT("and no further asset"), Made.Further.Num(), 0);
	TestFalse(TEXT("nothing is at the destination"), Made.HoldsAnObject(TEXT("DialogCancel")));
	TestNull(TEXT("nor beside it"), FindPackage(nullptr, TEXT("/Temp/RigLogic5Tests/DialogCancel_second")));
	Made.Release();
	return true;
}

// An import a task flags automated, or automated import data marks, is asked nothing even with a presenter set,
// and imports with its options; in a run nobody attends, as this one, an import neither marks opens no window.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ImportDialogAnAutomatedImportShowsNoWindow,
	"RigLogic5.DNA3.ImportDialog.AnAutomatedImportShowsNoWindow",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ImportDialogAnAutomatedImportShowsNoWindow::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::DialogTests;

	const FScopedFile File(*this, TEXT("DialogAutomated.dna3"), AuthorImage(*this, SecondAlone));
	if (File.Path.IsEmpty())
	{
		return false;
	}

	FImportRequest Request;
	Request.Presenter = [](FDNA3ImportDialogModel&) { return false; };
	Request.bAutomatedTask = true;
	FDialogImport AutomatedTask = Import(File.Path, TEXT("DialogAutomatedTask"), Request);
	TestEqual(TEXT("an automated task is shown no dialog"), AutomatedTask.NumShown, 0);
	TestFalse(TEXT("and is not cancelled"), AutomatedTask.bCancelled);
	TestNotNull(TEXT("it imports"), AutomatedTask.Asset);
	AutomatedTask.Release();

	Request.bAutomatedTask = false;
	Request.bAutomatedData = true;
	FDialogImport AutomatedData = Import(File.Path, TEXT("DialogAutomatedData"), Request);
	TestEqual(TEXT("automated import data is shown no dialog"), AutomatedData.NumShown, 0);
	TestNotNull(TEXT("and imports"), AutomatedData.Asset);
	AutomatedData.Release();

	FDialogImport Unattended = Import(File.Path, TEXT("DialogUnattended"), FImportRequest());
	TestFalse(TEXT("a run nobody attends asks no person"), Unattended.Factory->IsInteractiveImport());
	TestNotNull(TEXT("and imports with the task's options"), Unattended.Asset);
	Unattended.Release();
	return true;
}

// Without a dialog the options name what an import takes: the fragments of an asset they list and no other; a
// fragment the asset does not hold and an asset id past the ids an image can state are refused and leave the
// asset as it was.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ImportDialogAnImportTakesTheFragmentsItsOptionsName,
	"RigLogic5.DNA3.ImportDialog.AnImportTakesTheFragmentsItsOptionsName",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ImportDialogAnImportTakesTheFragmentsItsOptionsName::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::DialogTests;

	const FScopedFile File(*this, TEXT("DialogOptions.dna3"), AuthorImage(*this, WholeDatabase));
	if (File.Path.IsEmpty())
	{
		return false;
	}
	const TArray<uint8> Body = AuthorImage(*this, BodyAlone);
	UDNA3ImportOptions* Options = NewObject<UDNA3ImportOptions>(GetTransientPackage());
	Options->CoordinateSystem = AuthoredSystem();
	Options->AssetId = 1;
	Options->FragmentIds = {0u};
	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	TestTrue(TEXT("the options' fragment imports"), UDNA3AssetFactory::ImportFile(File.Path, *Options, Asset));
	TestTrue(TEXT("and is all the asset stores"), StoresExactly(Asset, Body) && FragmentIdsOf(Asset) == TArray<uint32>({0u}));

	AddExpectedError(TEXT("the asset holds no fragment 9"), EAutomationExpectedErrorFlags::Contains, 1);
	Options->FragmentIds = {0u, 9u};
	TestFalse(TEXT("a fragment the asset does not hold is refused"), UDNA3AssetFactory::ImportFile(File.Path, *Options, Asset));
	TestTrue(TEXT("and leaves the asset as it was"), StoresExactly(Asset, Body) && Asset->AssetImportData != nullptr && Asset->AssetImportData->FragmentIds == TArray<uint32>({0u}));

	AddExpectedError(TEXT("the image holds no asset 4294967297"), EAutomationExpectedErrorFlags::Contains, 1);
	Options->FragmentIds = {0u};
	Options->AssetId = 0x100000001ll;
	TestFalse(TEXT("an asset id that only reads as the first asset's when truncated to 32 bits is refused"), UDNA3AssetFactory::ImportFile(File.Path, *Options, Asset));
	TestTrue(TEXT("and leaves the asset as it was"), StoresExactly(Asset, Body));
	Asset->MarkAsGarbage();
	return true;
}

// An import over an asset imports into it: the object stays, a refusal leaves its bytes as they were, and a
// further asset is imported over an asset beside the import only where that one holds the same DNA3 asset -
// another there is left alone and the further asset left out.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ImportDialogAnImportOverAnAssetImportsIntoIt,
	"RigLogic5.DNA3.ImportDialog.AnImportOverAnAssetImportsIntoIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ImportDialogAnImportOverAnAssetImportsIntoIt::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::DialogTests;

	const TArray<uint8> Second = AuthorImage(*this, SecondAlone);
	const TArray<uint8> Third = AuthorImage(*this, ThirdAlone);
	const FScopedFile SecondFile(*this, TEXT("DialogOverSecond.dna3"), Second);
	const FScopedFile ThirdFile(*this, TEXT("DialogOverThird.dna3"), Third);
	const FScopedFile Database(*this, TEXT("DialogOverDatabase.dna3"), AuthorImage(*this, WholeDatabase));
	if (SecondFile.Path.IsEmpty() || ThirdFile.Path.IsEmpty() || Database.Path.IsEmpty())
	{
		return false;
	}
	const auto InTheAuthoredSystem = [](FDNA3ImportDialogModel& Model)
	{
		Model.SetCoordinateSystem(AuthoredSystem());
		return true;
	};

	FDialogImport First = ImportThroughDialog(SecondFile.Path, TEXT("DialogOver"), InTheAuthoredSystem);
	if (!TestNotNull(TEXT("the second asset is imported"), First.Asset))
	{
		return false;
	}

	// A refusal after the dialog: options naming an asset the file does not hold.
	AddExpectedError(TEXT("the image holds no asset 99"), EAutomationExpectedErrorFlags::Contains, 1);
	FImportRequest Absent;
	Absent.bAutomatedTask = true;
	Absent.Options = NewObject<UDNA3ImportOptions>(GetTransientPackage());
	Absent.Options->AssetId = 99;
	FDialogImport Refused = Import(SecondFile.Path, TEXT("DialogOver"), Absent);
	TestNull(TEXT("a refused import over the asset hands out nothing"), Refused.Asset);
	TestTrue(TEXT("the asset is still at the destination"), Refused.HoldsAnObject(TEXT("DialogOver")) && IsValid(First.Asset));
	TestTrue(TEXT("with its bytes as they were"), StoresExactly(First.Asset, Second));

	FDialogImport Over = ImportThroughDialog(ThirdFile.Path, TEXT("DialogOver"), InTheAuthoredSystem);
	TestTrue(TEXT("an import over the asset hands out the same object"), Over.Asset == First.Asset);
	TestTrue(TEXT("now holding the imported asset"), UE::RL5Module::Tests::RegistryTag(*First.Asset, TEXT("AssetId")) == TEXT("3") && StoresExactly(First.Asset, Third));
	First.Release();

	// Beside the import's destination: an asset holding the third DNA3 asset where the second's would go.
	FImportRequest Automated;
	Automated.bAutomatedTask = true;
	FDialogImport Foreign = Import(ThirdFile.Path, TEXT("DialogBeside_second"), Automated);
	if (!TestNotNull(TEXT("the asset beside the destination is imported"), Foreign.Asset))
	{
		return false;
	}
	const TArray<uint8> ForeignBytes(Foreign.Asset->GetImage()->GetBytes());
	// Once per import below.
	AddExpectedError(TEXT("DialogBeside_second holds something other than DNA3 asset 2"), EAutomationExpectedErrorFlags::Contains, 2);
	FDialogImport Many = ImportThroughDialog(Database.Path, TEXT("DialogBeside"), InTheAuthoredSystem);
	if (TestNotNull(TEXT("the database's first asset is imported"), Many.Asset) && TestEqual(TEXT("further assets, the second left out"), Many.Further.Num(), 3))
	{
		TestTrue(TEXT("the third, fourth and fifth are imported"), UE::RL5Module::Tests::RegistryTag(*Many.Further[0], TEXT("AssetId")) == TEXT("3") && UE::RL5Module::Tests::RegistryTag(*Many.Further[1], TEXT("AssetId")) == TEXT("4") && UE::RL5Module::Tests::RegistryTag(*Many.Further[2], TEXT("AssetId")) == TEXT("5"));
		TestTrue(TEXT("the asset beside the destination is as it was"), UE::RL5Module::Tests::RegistryTag(*Foreign.Asset, TEXT("AssetId")) == TEXT("3") &&StoresExactly(Foreign.Asset, ForeignBytes));

		FDialogImport Again = ImportThroughDialog(Database.Path, TEXT("DialogBeside"), InTheAuthoredSystem);
		TestTrue(TEXT("the same import again hands out the same objects"), Again.Asset == Many.Asset && Again.Further == Many.Further);
	}
	Many.Release();
	Foreign.Release();
	return true;
}

// The dialog widget, built and laid out in no window, shows the model and passes each tick and button to it: a
// tick per asset and per fragment, in the model's order; a fragment's tick unticks it in the model; the Import
// button follows the model's verdict and the refusal line carries its text. The coordinate system is the one
// widget's: its choices reach the model at Apply and not before, Import waits for them with the reason on the
// refusal line, the sequence field follows the choices, choices the library refuses cannot be applied and say why,
// and the reset arrow returns the model to the system the dialog opened with. Import confirms, Cancel does not.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ImportDialogTheWidgetShowsTheModel,
	"RigLogic5.DNA3.ImportDialog.TheWidgetShowsTheModelAndPassesChoicesToIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ImportDialogTheWidgetShowsTheModel::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::DialogTests;

	if (!FSlateApplication::IsInitialized())
	{
		AddWarning(TEXT("skipped: this run has no Slate application, so no widget can be built"));
		return true;
	}
	const FScopedFile File(*this, TEXT("DialogWidget.dna3"), AuthorImage(*this, WholeDatabase));
	if (File.Path.IsEmpty())
	{
		return false;
	}
	FDNA3ImportDialogModel Model(UDNA3AssetFactory::ReadSource(File.Path), *GetDefault<UDNA3ImportOptions>());
	const TSharedRef<SDNA3ImportDialog> Dialog = SNew(SDNA3ImportDialog).Model(&Model);
	Dialog->SlatePrepass(1.0f);

	const TArray<TSharedRef<SCheckBox>> AssetTicks = Tagged<SCheckBox>(Dialog, SDNA3ImportDialog::AssetTickTag);
	const TArray<TSharedRef<SCheckBox>> FragmentTicks = Tagged<SCheckBox>(Dialog, SDNA3ImportDialog::FragmentTickTag);
	const TArray<TSharedRef<SButton>> Imports = Tagged<SButton>(Dialog, SDNA3ImportDialog::ImportTag);
	const TArray<TSharedRef<SButton>> Cancels = Tagged<SButton>(Dialog, SDNA3ImportDialog::CancelTag);
	const TArray<TSharedRef<STextBlock>> Refusals = Tagged<STextBlock>(Dialog, SDNA3ImportDialog::RefusalTag);
	const TArray<TSharedRef<SDNA3CoordinateSystem>> Systems = Tagged<SDNA3CoordinateSystem>(Dialog, SDNA3CoordinateSystem::WidgetTag);
	const TArray<TSharedRef<SWidget>> Combos = Tagged<SWidget>(Dialog, SDNA3CoordinateSystem::ComboTag);
	const TArray<TSharedRef<SButton>> Applies = Tagged<SButton>(Dialog, SDNA3CoordinateSystem::ApplyTag);
	const TArray<TSharedRef<SButton>> Resets = Tagged<SButton>(Dialog, SDNA3CoordinateSystem::ResetTag);
	const TArray<TSharedRef<SEditableTextBox>> Sequences = Tagged<SEditableTextBox>(Dialog, SDNA3CoordinateSystem::RotationSequenceTag);
	if (!TestEqual(TEXT("a tick per asset"), AssetTicks.Num(), 5) || !TestEqual(TEXT("a tick per fragment"), FragmentTicks.Num(), 6) ||
		!TestEqual(TEXT("one Import button"), Imports.Num(), 1) || !TestEqual(TEXT("one Cancel button"), Cancels.Num(), 1) ||
		!TestEqual(TEXT("one refusal line"), Refusals.Num(), 1) || !TestEqual(TEXT("one coordinate system widget"), Systems.Num(), 1) ||
		!TestEqual(TEXT("a combo per member of the system, and no other"), Combos.Num(), SDNA3CoordinateSystem::NumMembers) || !TestEqual(TEXT("one Apply button"), Applies.Num(), 1) ||
		!TestEqual(TEXT("one reset arrow"), Resets.Num(), 1) || !TestEqual(TEXT("one sequence field"), Sequences.Num(), 1))
	{
		return false;
	}

	TestTrue(TEXT("every tick starts checked"), AssetTicks[0]->IsChecked() && FragmentTicks[0]->IsChecked() && FragmentTicks[5]->IsChecked());
	TestTrue(TEXT("Import starts enabled"), Imports[0]->IsEnabled());
	TestEqual(TEXT("the sequence field shows the model's"), Sequences[0]->GetText().ToString(), Model.GetRotationSequence());
	TestFalse(TEXT("which is not empty"), Model.GetRotationSequence().IsEmpty());

	// A tick reads the state the last layout pass gave it.
	const auto Toggle = [&Dialog](const TSharedRef<SCheckBox>& Tick)
	{
		Tick->ToggleCheckedState();
		Dialog->SlatePrepass(1.0f);
	};

	Toggle(FragmentTicks[0]);
	TestFalse(TEXT("a fragment's tick unticks it in the model"), Model.GetAssets()[0].Fragments[0].bSelected);
	TestTrue(TEXT("and no other"), Model.GetAssets()[0].Fragments[1].bSelected && Model.GetNumSelectedFragments(1) == 1);
	TestTrue(TEXT("its asset's tick shows a part"), AssetTicks[0]->GetCheckedState() == ECheckBoxState::Undetermined);

	for (const TSharedRef<SCheckBox>& AssetTick : AssetTicks)
	{
		Toggle(AssetTick);
	}
	int32 NumTicked = 0;
	for (int32 AssetIndex = 0; AssetIndex < Model.GetAssets().Num(); ++AssetIndex)
	{
		NumTicked += Model.GetNumSelectedFragments(AssetIndex);
	}
	TestEqual(TEXT("the asset ticks untick every fragment in the model"), NumTicked, 0);
	TestFalse(TEXT("Import is disabled with nothing ticked"), Imports[0]->IsEnabled());
	TestEqual(TEXT("the refusal line carries the model's refusal"), Refusals[0]->GetText().ToString(), Model.GetRefusal().ToString());
	TestFalse(TEXT("which is not empty"), Model.GetRefusal().IsEmpty());
	Imports[0]->SimulateClick();
	TestFalse(TEXT("Import does not confirm a refused dialog"), Dialog->WasConfirmed());

	Toggle(FragmentTicks[2]);
	TestTrue(TEXT("a fragment ticked again enables Import"), Model.GetNumSelectedFragments(1) == 1 && Imports[0]->IsEnabled());
	TestEqual(TEXT("the sequence field shows the ticked asset's sequence"), Sequences[0]->GetText().ToString(), FString(TEXT("XZY")));

	const TSharedRef<SDNA3CoordinateSystem>& System = Systems[0];
	const FDNA3CoordinateSystem Opened = Model.GetCoordinateSystem();
	const FDNA3CoordinateSystem Authored = AuthoredSystem();
	TestFalse(TEXT("nothing is pending and Apply is disabled before a choice"), System->HasPendingChanges() || Applies[0]->IsEnabled());
	ChooseAll(&System.Get(), Authored);
	Dialog->SlatePrepass(1.0f);
	TestTrue(TEXT("choices do not reach the model before Apply"), Model.GetCoordinateSystem() == Opened);
	TestTrue(TEXT("they are pending and may be applied"), System->HasPendingChanges() && Applies[0]->IsEnabled());
	TestEqual(TEXT("the sequence field follows the choices"), Sequences[0]->GetText().ToString(), FString(TEXT("XYZ")));
	TestEqual(TEXT("while the model's is still the applied system's"), Model.GetRotationSequence(), FString(TEXT("XZY")));
	TestFalse(TEXT("Import waits for pending changes"), Imports[0]->IsEnabled());
	TestTrue(TEXT("and the refusal line says so"), Refusals[0]->GetText().ToString().Contains(TEXT("not applied")));
	Imports[0]->SimulateClick();
	TestFalse(TEXT("Import does not confirm over pending changes"), Dialog->WasConfirmed());
	Toggle(FragmentTicks[2]);
	TestTrue(TEXT("a tick asks the verdict on pending changes again: nothing ticked has no sequence"), Sequences[0]->GetText().IsEmpty());
	Toggle(FragmentTicks[2]);
	TestEqual(TEXT("and the fragment ticked again has the choices' sequence"), Sequences[0]->GetText().ToString(), FString(TEXT("XYZ")));

	Applies[0]->SimulateClick();
	Dialog->SlatePrepass(1.0f);
	TestTrue(TEXT("Apply hands the model every choice at once"), Model.GetCoordinateSystem() == Authored);
	TestEqual(TEXT("the model's sequence follows"), Model.GetRotationSequence(), FString(TEXT("XYZ")));
	TestTrue(TEXT("nothing is pending and Import is enabled again"), !System->HasPendingChanges() && !Applies[0]->IsEnabled() && Imports[0]->IsEnabled());

	// Y along X's dimension: the library refuses the target, and its word is the widget's.
	System->Choose(EDNA3CoordinateSystemMember::YAxis, static_cast<uint8>(EDNA3AxisDirection::Left));
	Dialog->SlatePrepass(1.0f);
	TestFalse(TEXT("choices the library refuses cannot be applied"), Applies[0]->IsEnabled());
	TestTrue(TEXT("the widget says the library's word for it"), System->GetRefusal().ToString().Contains(UTF8_TO_TCHAR(dna3algo::statusName(dna3algo::Status::InvalidTarget)), ESearchCase::CaseSensitive));
	TestTrue(TEXT("and the rule that explains it"), System->GetRefusal().ToString().Contains(TEXT("different spatial dimension")));
	TestTrue(TEXT("no sequence is shown for them"), Sequences[0]->GetText().IsEmpty());
	Applies[0]->SimulateClick();
	TestTrue(TEXT("and a click on Apply changes nothing"), Model.GetCoordinateSystem() == Authored && !Imports[0]->IsEnabled());

	Resets[0]->SimulateClick();
	Dialog->SlatePrepass(1.0f);
	TestTrue(TEXT("the reset arrow returns the model to the system the dialog opened with"), Model.GetCoordinateSystem() == Opened);
	TestTrue(TEXT("and discards the choices"), !System->HasPendingChanges() && System->GetStaged() == Opened && Imports[0]->IsEnabled());
	TestEqual(TEXT("the sequence field shows that system's sequence"), Sequences[0]->GetText().ToString(), FString(TEXT("XZY")));

	Cancels[0]->SimulateClick();
	TestFalse(TEXT("Cancel does not confirm"), Dialog->WasConfirmed());
	Imports[0]->SimulateClick();
	TestTrue(TEXT("Import confirms"), Dialog->WasConfirmed());
	TestEqual(TEXT("an image holding no composition shows no tick of one"), Tagged<SCheckBox>(Dialog, SDNA3ImportDialog::CompositionTickTag).Num(), 0);

	const FScopedFile ComposedFile(*this, TEXT("DialogWidgetComposed.dna3"), AuthorImage(*this, WholeDatabase, EDefect::None, true));
	if (ComposedFile.Path.IsEmpty())
	{
		return false;
	}
	FDNA3ImportDialogModel ComposedModel(UDNA3AssetFactory::ReadSource(ComposedFile.Path), *GetDefault<UDNA3ImportOptions>());
	const TSharedRef<SDNA3ImportDialog> ComposedDialog = SNew(SDNA3ImportDialog).Model(&ComposedModel);
	ComposedDialog->SlatePrepass(1.0f);
	const TArray<TSharedRef<SCheckBox>> CompositionTicks = Tagged<SCheckBox>(ComposedDialog, SDNA3ImportDialog::CompositionTickTag);
	if (TestEqual(TEXT("a tick per composition"), CompositionTicks.Num(), 1) && TestEqual(TEXT("beside the ticks of the assets"), Tagged<SCheckBox>(ComposedDialog, SDNA3ImportDialog::AssetTickTag).Num(), 5))
	{
		TestTrue(TEXT("a composition's tick starts unchecked, as the model has it"), !CompositionTicks[0]->IsChecked() && !ComposedModel.GetCompositions()[0].bSelected);
		CompositionTicks[0]->ToggleCheckedState();
		ComposedDialog->SlatePrepass(1.0f);
		TestTrue(TEXT("ticking it ticks the composition in the model, and no fragment"), CompositionTicks[0]->IsChecked() && ComposedModel.GetCompositions()[0].bSelected && ComposedModel.MakeImports().Num() == 6);
	}
	return true;
}

// The dialog lays its sections as a details view's categories, each heading once; every tick's text is the line in
// full, its tooltip the same text, so a line too long for the dialog's width is still read whole.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ImportDialogLaysItsSectionsAsCategoriesAndEveryTickReadsWhole,
	"RigLogic5.DNA3.ImportDialog.LaysItsSectionsAsCategoriesAndEveryTickReadsWhole",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ImportDialogLaysItsSectionsAsCategoriesAndEveryTickReadsWhole::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::DialogTests;

	if (!FSlateApplication::IsInitialized())
	{
		AddWarning(TEXT("skipped: this run has no Slate application, so no widget can be built"));
		return true;
	}
	const FScopedFile File(*this, TEXT("DialogLayout.dna3"), AuthorImage(*this, WholeDatabase, EDefect::None, true));
	if (File.Path.IsEmpty())
	{
		return false;
	}
	FDNA3ImportDialogModel Model(UDNA3AssetFactory::ReadSource(File.Path), *GetDefault<UDNA3ImportOptions>());
	const TSharedRef<SDNA3ImportDialog> Dialog = SNew(SDNA3ImportDialog).Model(&Model);
	Dialog->SlatePrepass(1.0f);

	// The text blocks under Widget, in the tree's order.
	TFunction<TArray<TSharedRef<STextBlock>>(const TSharedRef<SWidget>&)> TextsUnder;
	TextsUnder = [&TextsUnder](const TSharedRef<SWidget>& Widget)
	{
		TArray<TSharedRef<STextBlock>> Found;
		if (Widget->GetType() == FName(TEXT("STextBlock")))
		{
			Found.Add(StaticCastSharedRef<STextBlock>(Widget));
		}
		FChildren* Children = Widget->GetChildren();
		for (int32 Index = 0; Index < Children->Num(); ++Index)
		{
			Found.Append(TextsUnder(Children->GetChildAt(Index)));
		}
		return Found;
	};
	const TArray<TSharedRef<STextBlock>> Texts = TextsUnder(Dialog);
	for (const TCHAR* Heading : {TEXT("File"), TEXT("Validation"), TEXT("Compositions, Assets and Fragments"), TEXT("Coordinate System")})
	{
		TestEqual(FString::Printf(TEXT("the heading %s stands once"), Heading), Texts.FilterByPredicate([Heading](const TSharedRef<STextBlock>& Text) { return Text->GetText().ToString() == Heading; }).Num(), 1);
	}

	TArray<TSharedRef<SCheckBox>> Ticks = Tagged<SCheckBox>(Dialog, SDNA3ImportDialog::CompositionTickTag);
	Ticks.Append(Tagged<SCheckBox>(Dialog, SDNA3ImportDialog::AssetTickTag));
	Ticks.Append(Tagged<SCheckBox>(Dialog, SDNA3ImportDialog::FragmentTickTag));
	// The fragment counting the most object types: its line is the longest.
	int32 NumFragments = 0;
	const FDNA3ImportDialogFragment* Longest = nullptr;
	for (const FDNA3ImportDialogAsset& Asset : Model.GetAssets())
	{
		NumFragments += Asset.Fragments.Num();
		for (const FDNA3ImportDialogFragment& Fragment : Asset.Fragments)
		{
			Longest = Longest == nullptr || Fragment.ObjectTypes.Num() > Longest->ObjectTypes.Num() ? &Fragment : Longest;
		}
	}
	if (!TestEqual(TEXT("a tick per composition, asset and fragment"), Ticks.Num(), Model.GetCompositions().Num() + Model.GetAssets().Num() + NumFragments) ||
		!TestNotNull(TEXT("of an image holding each, a fragment"), Longest) ||
		!TestTrue(TEXT("of an image holding each, a fragment counting objects"), Model.GetCompositions().Num() > 0 && !Longest->ObjectTypes.IsEmpty()))
	{
		return false;
	}
	bool bLongestWhole = false;
	for (const TSharedRef<SCheckBox>& Tick : Ticks)
	{
		const TArray<TSharedRef<STextBlock>> Line = TextsUnder(Tick);
		if (!TestEqual(TEXT("a tick holds one line of text"), Line.Num(), 1))
		{
			return false;
		}
		const FString Shown = Line[0]->GetText().ToString();
		// A text tooltip is the application's own type (FSlateApplication::MakeToolTip: a deferred one); the widget it
		// shows is an SToolTip, checked by its type before it is read as one.
		const TSharedPtr<IToolTip> Tip = Line[0]->GetToolTip();
		const TSharedRef<SWidget> TipWidget = Tip.IsValid() ? Tip->AsWidget() : SNullWidget::NullWidget;
		TestTrue(FString::Printf(TEXT("the line's tooltip is the line: %s"), *Shown), TipWidget->GetType() == FName(TEXT("SToolTip")) && StaticCastSharedRef<SToolTip>(TipWidget)->GetTextTooltip().ToString() == Shown);
		bLongestWhole = bLongestWhole || (Shown.StartsWith(FString::Printf(TEXT("Fragment %u: "), Longest->FragmentId)) &&
			Algo::AllOf(Longest->ObjectTypes, [&Shown](const FDNA3ImportDialogObjectType& ObjectType) { return Shown.Contains(FString::Printf(TEXT("%s %d"), ObjectType.Label, ObjectType.Num)); }));
	}
	TestTrue(TEXT("the longest line names every object type its fragment counts"), bLongestWhole);
	return true;
}

// An import logs one line: where the asset went, which asset it is, what it holds in numbers and its warnings
// counted by code - those of the image as stored, which here holds one fragment of the two the file holds. The
// findings themselves reach the log only where Verbose is shown, one line each behind the line of the image as
// stored (the image as read is judged by the load and structural gates alone), and the one line stays one.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ImportLogsOneLine,
	"RigLogic5.DNA3.Import.AnImportLogsOneLine",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ImportLogsOneLine::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::DialogTests;

	// Asset 1 in its two fragments: five joints under one name and two raw controls under another, a warning
	// for each but the first joint and the first control. The first fragment holds three of the joints and both
	// controls.
	const FScopedFile File(*this, TEXT("ImportLogged.dna3"), AuthorImage(*this, FirstWhole, EDefect::Names));
	if (File.Path.IsEmpty())
	{
		return false;
	}
	FImportRequest Request;
	Request.bAutomatedTask = true;
	Request.Options = NewObject<UDNA3ImportOptions>(GetTransientPackage());
	Request.Options->AssetId = 1;
	Request.Options->FragmentIds = {0u};

	FDialogImport Made;
	{
		FImportLog Log(ELogVerbosity::Log);
		Made = Import(File.Path, TEXT("ImportLogged"), Request);
		if (!TestNotNull(TEXT("the fragment imports"), Made.Asset))
		{
			return false;
		}
		if (TestEqual(TEXT("the import logs one line"), Log.Lines.Num(), 1))
		{
			TestEqual(TEXT("at Log"), static_cast<int32>(Log.Lines[0].Verbosity), static_cast<int32>(ELogVerbosity::Log));
			const FString Expected = FString::Printf(TEXT("%s: imported into %s: asset 1 of database 7, 1 fragment, 1 LOD, 3 joints, 2 raw controls, %lld bytes; 3 warnings (DuplicateName x3); "),
				*File.Path, *Made.Asset->GetPathName(), static_cast<long long>(Made.Asset->GetImage().IsValid() ? Made.Asset->GetImage()->GetBytes().Num() : -1));
			TestEqual(TEXT("the line up to the time the import took"), Log.Lines[0].Text.Left(Expected.Len()), Expected);
			TestTrue(TEXT("which ends it"), Log.Lines[0].Text.EndsWith(TEXT(" ms"), ESearchCase::CaseSensitive));
		}
	}

	FImportLog Log(ELogVerbosity::Verbose);
	TestTrue(TEXT("the file imports again"), UDNA3AssetFactory::ImportFile(File.Path, *Request.Options, Made.Asset));
	int32 NumAboveVerbose = 0;
	int32 NumFindings = 0;
	TArray<int32> FindingsAfter = {0, 0};
	int32 NumImporting = 0;
	for (const FImportLog::FLine& Line : Log.Lines)
	{
		NumAboveVerbose += Line.Verbosity != ELogVerbosity::Verbose ? 1 : 0;
		if (Line.Verbosity == ELogVerbosity::Verbose && Line.Text.StartsWith(TEXT("the image: [Warning] DuplicateName "), ESearchCase::CaseSensitive))
		{
			++NumFindings;
			if (NumImporting > 0 && NumImporting <= FindingsAfter.Num())
			{
				++FindingsAfter[NumImporting - 1];
			}
		}
		const FString Stages[] = {FString::Printf(TEXT("%s: importing the image as read"), *File.Path), FString::Printf(TEXT("%s: asset 1: importing the image as stored"), *File.Path)};
		if (Line.Verbosity == ELogVerbosity::Verbose && NumImporting < static_cast<int32>(UE_ARRAY_COUNT(Stages)) && Line.Text == Stages[NumImporting])
		{
			++NumImporting;
		}
	}
	TestEqual(TEXT("with Verbose shown the import still logs one line above it"), NumAboveVerbose, 1);
	TestEqual(TEXT("and each finding of the image as stored, three"), NumFindings, 3);
	TestEqual(TEXT("one line names the file as read, then one the file and the asset as stored"), NumImporting, 2);
	TestEqual(TEXT("none behind the line of the image as read"), FindingsAfter[0], 0);
	TestEqual(TEXT("three behind the line of the image as stored"), FindingsAfter[1], 3);
	Made.Release();

	// A composition: one line where the image holds every asset it names, and one Warning more, naming the
	// composition by its id, where the source lacks one.
	UDNA3ImportOptions* Composed = NewObject<UDNA3ImportOptions>(GetTransientPackage());
	Composed->CoordinateSystem = AuthoredSystem();
	Composed->AssetId = 1;
	Composed->Composition = FDNA3PersistentId(AuthoredComposition());
	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	{
		const FScopedFile Whole(*this, TEXT("ImportLoggedComposed.dna3"), AuthorImage(*this, WholeDatabase, EDefect::None, true));
		FImportLog ComposedLog(ELogVerbosity::Log);
		TestTrue(TEXT("a composition whose assets the file holds imports"), !Whole.Path.IsEmpty() && UDNA3AssetFactory::ImportFile(Whole.Path, *Composed, Asset));
		if (TestEqual(TEXT("and logs one line"), ComposedLog.Lines.Num(), 1))
		{
			const FString Expected = FString::Printf(TEXT("%s: imported into %s: asset 1 of database 7 under composition 0 of fragment 0 of asset 1, 2 assets, 3 fragments, 1 LOD, 9 joints, 3 raw controls, %lld bytes; no warnings; "),
				*Whole.Path, *Asset->GetPathName(), static_cast<long long>(Asset->GetImage().IsValid() ? Asset->GetImage()->GetBytes().Num() : -1));
			TestEqual(TEXT("which names the composition and counts its assets"), ComposedLog.Lines[0].Text.Left(Expected.Len()), Expected);
		}
	}
	{
		const FScopedFile Partial(*this, TEXT("ImportLoggedPartial.dna3"), AuthorImage(*this, ComposingAssetWithTheThird, EDefect::None, true));
		const FString Warning = FString::Printf(TEXT("%s: composition 0 of fragment 0 of asset 1 is partial in %s: the image holds not every fragment it names"), *Partial.Path, *Asset->GetPathName());
		AddExpectedErrorPlain(Warning, EAutomationExpectedErrorFlags::Contains, 1);
		FImportLog PartialLog(ELogVerbosity::Log);
		TestTrue(TEXT("a composition one of whose assets the file lacks imports"), !Partial.Path.IsEmpty() && UDNA3AssetFactory::ImportFile(Partial.Path, *Composed, Asset));
		int32 NumAtLog = 0;
		for (const FImportLog::FLine& Line : PartialLog.Lines)
		{
			NumAtLog += Line.Verbosity == ELogVerbosity::Log ? 1 : 0;
		}
		TestTrue(TEXT("and logs its one line and one more, the composition named as partial"), PartialLog.Lines.Num() == 2 && NumAtLog == 1 && PartialLog.Lines[1].Text == Warning);
	}
	Asset->MarkAsGarbage();
	return true;
}

// A refused import logs its reason and makes no asset: two lines where the semantic validation refuses the
// image as stored, naming the asset taken - its verdict with the findings counted by code, then the first Error
// finding - and one where the load gates do.
// The framework hands an error or a warning the test expects on to the log as Verbose, so its own count of
// them is what says the lines are no less than warnings.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ImportARefusalLogsItsReasonAndMakesNoAsset,
	"RigLogic5.DNA3.Import.ARefusalLogsItsReasonAndMakesNoAsset",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ImportARefusalLogsItsReasonAndMakesNoAsset::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::DialogTests;

	// Asset 2 with a mesh miscounting its vertices and mapped to one channel twice, an Error of its own code each.
	const FScopedFile Defective(*this, TEXT("ImportDefective.dna3"), AuthorImage(*this, SecondAlone, EDefect::MeshCountAndMapping));
	// Asset 1, its second fragment's mesh mapped to a channel of its first.
	const FScopedFile Parted(*this, TEXT("ImportParted.dna3"), AuthorImage(*this, FirstWhole, EDefect::AcrossFragments));
	TArray<uint8> Half = AuthorImage(*this, SecondAlone);
	Half.SetNum(Half.Num() / 2);
	const FScopedFile Truncated(*this, TEXT("ImportTruncated.dna3"), Half);
	if (Defective.Path.IsEmpty() || Parted.Path.IsEmpty() || Truncated.Path.IsEmpty())
	{
		return false;
	}
	AddExpectedError(TEXT("the image as stored"), EAutomationExpectedErrorFlags::Contains, 4);
	AddExpectedError(TEXT("the image failed the load gates"), EAutomationExpectedErrorFlags::Contains, 1);
	FImportRequest Request;
	Request.bAutomatedTask = true;
	{
		FImportLog Log(ELogVerbosity::Log);
		FDialogImport Made = Import(Defective.Path, TEXT("ImportDefective"), Request);
		TestNull(TEXT("an image with an Error finding imports nothing"), Made.Asset);
		TestFalse(TEXT("and leaves nothing at the destination"), Made.HoldsAnObject(TEXT("ImportDefective")));
		if (TestEqual(TEXT("the refusal logs two lines"), Log.Lines.Num(), 2))
		{
			const FString Verdict = FString::Printf(TEXT("%s: asset 2: the image as stored failed the semantic validation: "), *Defective.Path);
			const FString Counts = TEXT(", 2 errors (MeshBlendShapeChannelMappingDuplicate x1, MeshCountMismatch x1), no warnings");
			TestEqual(TEXT("the first is the verdict"), Log.Lines[0].Text.Left(Verdict.Len()), Verdict);
			TestEqual(TEXT("with the findings counted by code"), Log.Lines[0].Text.Right(Counts.Len()), Counts);
			const FString First = FString::Printf(TEXT("%s: asset 2: the image as stored: the first error: [Error] MeshBlendShapeChannelMappingDuplicate "), *Defective.Path);
			TestEqual(TEXT("the second is the first Error finding"), Log.Lines[1].Text.Left(First.Len()), First);
		}
		Made.Release();
	}
	{
		FImportRequest Part = Request;
		Part.Options = NewObject<UDNA3ImportOptions>(GetTransientPackage());
		Part.Options->AssetId = 1;
		Part.Options->FragmentIds = {1u};
		FImportLog Log(ELogVerbosity::Log);
		FDialogImport Made = Import(Parted.Path, TEXT("ImportParted"), Part);
		TestNull(TEXT("a fragment whose reference leaves it imports nothing"), Made.Asset);
		TestFalse(TEXT("and leaves nothing at the destination"), Made.HoldsAnObject(TEXT("ImportParted")));
		if (TestEqual(TEXT("the refusal logs two lines"), Log.Lines.Num(), 2))
		{
			const FString Verdict = FString::Printf(TEXT("%s: asset 1: the image as stored failed the semantic validation: "), *Parted.Path);
			const FString Counts = TEXT(", 1 error (DanglingReference x1), no warnings");
			TestEqual(TEXT("the first is the stored image's verdict"), Log.Lines[0].Text.Left(Verdict.Len()), Verdict);
			TestEqual(TEXT("with the findings counted by code"), Log.Lines[0].Text.Right(Counts.Len()), Counts);
			const FString First = FString::Printf(TEXT("%s: asset 1: the image as stored: the first error: [Error] DanglingReference "), *Parted.Path);
			TestEqual(TEXT("the second is the first Error finding"), Log.Lines[1].Text.Left(First.Len()), First);
		}
		Made.Release();
	}
	{
		FImportLog Log(ELogVerbosity::Log);
		FDialogImport Made = Import(Truncated.Path, TEXT("ImportTruncated"), Request);
		TestNull(TEXT("an image the load gates refuse imports nothing"), Made.Asset);
		TestFalse(TEXT("and leaves nothing at the destination"), Made.HoldsAnObject(TEXT("ImportTruncated")));
		if (TestEqual(TEXT("the refusal logs one line"), Log.Lines.Num(), 1))
		{
			const FString Verdict = FString::Printf(TEXT("%s: the image failed the load gates: "), *Truncated.Path);
			TestEqual(TEXT("the load gates' verdict"), Log.Lines[0].Text.Left(Verdict.Len()), Verdict);
		}
		Made.Release();
	}
	return true;
}

// The model lists the compositions the fragments of the image hold, each with the DNA3 assets it names that
// the image holds, unticked at first and beside every fragment's tick: a ticked composition is one more import,
// behind those of the assets, of the composing asset under the composition with no fragment named; it alone may
// be imported, and nothing ticked may not. Options naming a composition tick it and no fragment. An image
// holding no composition lists none.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ImportDialogListsTheCompositionsOfTheImage,
	"RigLogic5.DNA3.ImportDialog.TheModelListsTheCompositionsOfTheImage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ImportDialogListsTheCompositionsOfTheImage::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::DialogTests;

	const FScopedFile File(*this, TEXT("DialogCompositions.dna3"), AuthorImage(*this, WholeDatabase, EDefect::None, true));
	const FScopedFile Plain(*this, TEXT("DialogNoCompositions.dna3"), AuthorImage(*this, WholeDatabase));
	if (File.Path.IsEmpty() || Plain.Path.IsEmpty())
	{
		return false;
	}
	const FDNA3ImportSource Source = UDNA3AssetFactory::ReadSource(File.Path);
	if (!TestTrue(TEXT("the authored database with its composition passes its validation as read"), Source.Image.IsValid()))
	{
		return false;
	}
	TestEqual(TEXT("an image holding no composition lists none"), FDNA3ImportDialogModel(UDNA3AssetFactory::ReadSource(Plain.Path), *GetDefault<UDNA3ImportOptions>()).GetCompositions().Num(), 0);

	FDNA3ImportDialogModel Model(Source, *GetDefault<UDNA3ImportOptions>());
	if (!TestEqual(TEXT("the image's one composition is listed"), Model.GetCompositions().Num(), 1))
	{
		return false;
	}
	const FDNA3ImportDialogComposition& Listed = Model.GetCompositions()[0];
	TestTrue(TEXT("by its id and its name"), Listed.Id == AuthoredComposition() && Listed.Name == TEXT("character"));
	TestTrue(TEXT("with the assets it names, its own first, and no other"), Listed.AssetIds == TArray<uint32>({1u, 2u}));
	TestFalse(TEXT("unticked at first"), Listed.bSelected);
	TestEqual(TEXT("beside every fragment's tick: one import per asset"), Model.MakeImports().Num(), 5);

	Model.SetCompositionSelected(0, true);
	const TArray<FDNA3ImportDialogImport> Imports = Model.MakeImports();
	if (TestEqual(TEXT("a ticked composition is one more import"), Imports.Num(), 6))
	{
		const FDNA3ImportDialogImport& Last = Imports[5];
		TestTrue(TEXT("behind the assets', of the composing asset under the composition with no fragment named, under the composition's name"),
			Last.Options->AssetId == 1 && Last.Options->Composition.GetId() == AuthoredComposition() && Last.Options->FragmentIds.IsEmpty() && Last.AssetName == TEXT("character"));
		TestTrue(TEXT("an asset's own import names no composition"), Imports[0].Options->Composition == FDNA3PersistentId() && Imports[0].Options->AssetId == 1);
	}
	for (int32 AssetIndex = 0; AssetIndex < Model.GetAssets().Num(); ++AssetIndex)
	{
		Model.SetAssetSelected(AssetIndex, false);
	}
	TestTrue(TEXT("a composition alone may be imported"), Model.CanImport() && Model.MakeImports().Num() == 1);
	TestEqual(TEXT("its image declares the sequence of its assets"), Model.GetRotationSequence(), FString(TEXT("XZY")));
	Model.SetCompositionSelected(0, false);
	TestTrue(TEXT("nothing ticked may not"), !Model.CanImport() && Model.GetRefusal().ToString() == TEXT("No fragment and no composition is selected.") && Model.MakeImports().IsEmpty());

	UDNA3ImportOptions* Composed = NewObject<UDNA3ImportOptions>(GetTransientPackage());
	Composed->AssetId = 1;
	Composed->Composition = FDNA3PersistentId(AuthoredComposition());
	const FDNA3ImportDialogModel Narrowed(Source, *Composed);
	TestTrue(TEXT("options naming a composition tick it and no fragment"),
		Narrowed.GetCompositions()[0].bSelected && Narrowed.GetNumSelectedFragments(0) == 0 && Narrowed.GetNumSelectedFragments(1) == 0 && Narrowed.MakeImports().Num() == 1);
	return true;
}

// A ticked composition imports its DNA3 assets into one asset. With every asset unticked but the third and the
// composition ticked, the import makes the third asset's own Unreal asset under the import's name, as ever, and
// beside it one named after the composition: it names the composition, is of the composing asset, describes
// each fragment under its DNA3 asset and stores, byte for byte, the image of the fragments of the composition's
// assets authored alone - every fragment of both, none of another asset.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ImportDialogATickedCompositionImportsItsMemberAssets,
	"RigLogic5.DNA3.ImportDialog.ATickedCompositionImportsItsMemberAssetsIntoOneAsset",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ImportDialogATickedCompositionImportsItsMemberAssets::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::DialogTests;

	const FScopedFile File(*this, TEXT("DialogComposed.dna3"), AuthorImage(*this, WholeDatabase, EDefect::None, true));
	const TArray<uint8> Composed = AuthorImage(*this, ComposedAssets, EDefect::None, true);
	const TArray<uint8> Third = AuthorImage(*this, ThirdAlone, EDefect::None, true);
	if (File.Path.IsEmpty() || Composed.IsEmpty() || Third.IsEmpty())
	{
		return false;
	}
	FDialogImport Made = ImportThroughDialog(File.Path, TEXT("DialogComposed"), [](FDNA3ImportDialogModel& Model)
	{
		for (int32 AssetIndex = 0; AssetIndex < Model.GetAssets().Num(); ++AssetIndex)
		{
			Model.SetAssetSelected(AssetIndex, Model.GetAssets()[AssetIndex].AssetId == 3u);
		}
		Model.SetCompositionSelected(0, true);
		Model.SetCoordinateSystem(AuthoredSystem());
		return true;
	});
	TestEqual(TEXT("the dialog is shown once"), Made.NumShown, 1);
	if (!TestNotNull(TEXT("the import makes its first asset"), Made.Asset) || !TestEqual(TEXT("and one beside it"), Made.Further.Num(), 1) || !TestNotNull(TEXT("the composition's"), Made.Further[0]))
	{
		Made.Release();
		return false;
	}
	TestTrue(TEXT("the ticked asset is imported as ever: its own fragments, no composition named"),
		StoresExactly(Made.Asset, Third) && UE::RL5Module::Tests::RegistryTag(*Made.Asset, TEXT("AssetId")) == TEXT("3") &&Made.Asset->GetComposition() == n2io::PersistentId());
	const UDNA3Asset* Whole = Made.Further[0];
	TestEqual(TEXT("the composition's asset is named after it"), Whole->GetName(), FString(TEXT("DialogComposed_character")));
	TestTrue(TEXT("it names the composition, is of the composing asset and names no fragment taken"),
		Whole->GetComposition() == AuthoredComposition() && UE::RL5Module::Tests::RegistryTag(*Whole, TEXT("AssetId")) == TEXT("1") && UE::RL5Module::Tests::RegistryTag(*Whole, TEXT("AssetName")) == TEXT("first") && Whole->AssetImportData != nullptr && Whole->AssetImportData->FragmentIds.IsEmpty());
	TestTrue(TEXT("it describes each fragment under its DNA3 asset"), Describes(Whole, ComposedAssets));
	TestTrue(TEXT("it stores, byte for byte, the image of the fragments of the composition's assets authored alone"), StoresExactly(Whole, Composed));
	Made.Release();
	return true;
}

// What an import refuses of several assets, the asset as it was and one line each: an image of several
// assets with none named; fragments named beside a composition; an id that is no composition's; a
// composition the named asset's fragments do not hold - one of another asset, and one the asset's fragment
// does not hold; an asset the image lacks. An image holding an asset the composition does not name is not
// refused: that asset is left out.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ImportDialogAnImportRefusesWhatItsCompositionDoesNotAllow,
	"RigLogic5.DNA3.ImportDialog.AnImportRefusesWhatItsCompositionDoesNotAllow",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ImportDialogAnImportRefusesWhatItsCompositionDoesNotAllow::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::DialogTests;

	const FScopedFile File(*this, TEXT("DialogComposedRefusals.dna3"), AuthorImage(*this, WholeDatabase, EDefect::None, true));
	const TArray<uint8> Composed = AuthorImage(*this, ComposedAssets, EDefect::None, true);
	if (File.Path.IsEmpty() || Composed.IsEmpty())
	{
		return false;
	}
	UDNA3ImportOptions* Options = NewObject<UDNA3ImportOptions>(GetTransientPackage());
	Options->CoordinateSystem = AuthoredSystem();
	Options->AssetId = 1;
	Options->Composition = FDNA3PersistentId(AuthoredComposition());
	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	if (!TestTrue(TEXT("the composition imports out of the whole database, the assets it does not name left out"),
		UDNA3AssetFactory::ImportFile(File.Path, *Options, Asset) && StoresExactly(Asset, Composed) && Describes(Asset, ComposedAssets)))
	{
		return false;
	}
	const TArray<uint8> State = UE::RL5Module::Tests::SerializedState(*Asset);
	const auto Refuses = [this, &File, Options, Asset, &State](const TCHAR* What, const TCHAR* Line)
	{
		AddExpectedErrorPlain(Line, EAutomationExpectedErrorFlags::Contains, 1);
		const bool bImported = UDNA3AssetFactory::ImportFile(File.Path, *Options, Asset);
		TestTrue(*FString::Printf(TEXT("%s is refused and leaves the asset as it was"), What), !bImported && UE::RL5Module::Tests::SerializedState(*Asset) == State);
	};

	Options->AssetId = INDEX_NONE;
	Options->Composition = FDNA3PersistentId();
	Refuses(TEXT("an image of several assets with none named"), TEXT("the image holds 5 assets (ids 1, 2, 3, 4, 5); a UDNA3Asset holds one, or those one composition of it names"));

	Options->AssetId = 1;
	Options->Composition = FDNA3PersistentId(AuthoredComposition());
	Options->FragmentIds = {0u};
	Refuses(TEXT("fragments named beside a composition"), TEXT("composition 0 of fragment 0 of asset 1 is taken with its DNA3 assets whole; UDNA3ImportOptions::FragmentIds names fragments (0) beside it"));

	Options->FragmentIds.Reset();
	Options->AssetId = 2;
	Refuses(TEXT("a composition of another asset than the one named"), TEXT("no fragment of asset 2 holds composition 0 of fragment 0 of asset 1"));

	Options->AssetId = 1;
	Options->Composition = FDNA3PersistentId(FirstOf(1u, dna3::objects::Joint));
	Refuses(TEXT("an id that is no composition's"), TEXT("UDNA3ImportOptions::Composition names an object of type"));

	Options->Composition = FDNA3PersistentId(n2io::PersistentId::make(n2io::DatabaseId{7u}, n2io::AssetId{1u}, n2io::FragmentId{0u}, dna3::objects::Composition, 1u));
	Refuses(TEXT("a composition the asset's fragment does not hold"), TEXT("no fragment of asset 1 holds composition 1 of fragment 0 of asset 1"));

	Options->AssetId = 99;
	Options->Composition = FDNA3PersistentId(AuthoredComposition());
	Refuses(TEXT("an asset the image lacks"), TEXT("the image holds no asset 99"));
	Asset->MarkAsGarbage();
	return true;
}

// A composed asset reimports by its composition. Imported from a file that lacks one of the composition's
// assets - one Warning says so - it holds the composing asset alone; reimported from the file holding every
// asset, it holds both, under the same composition, with no warning. An asset whose image no longer loads
// reimports the same way: what it takes is read from its properties, not from its image.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetAComposedAssetReimportsByItsComposition,
	"RigLogic5.DNA3.Asset.AComposedAssetReimportsByItsComposition",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetAComposedAssetReimportsByItsComposition::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::DialogTests;

	const TArray<uint8> Partial = AuthorImage(*this, ComposingAssetWithTheThird, EDefect::None, true);
	const TArray<uint8> Whole = AuthorImage(*this, WholeDatabase, EDefect::None, true);
	const TArray<uint8> Composed = AuthorImage(*this, ComposedAssets, EDefect::None, true);
	const TArray<uint8> First = AuthorImage(*this, FirstWhole, EDefect::None, true);
	const FScopedFile File(*this, TEXT("ComposedReimport.dna3"), Partial);
	if (File.Path.IsEmpty() || Whole.IsEmpty() || Composed.IsEmpty() || First.IsEmpty())
	{
		return false;
	}
	FImportRequest Request;
	Request.bAutomatedTask = true;
	Request.Options = NewObject<UDNA3ImportOptions>(GetTransientPackage());
	Request.Options->CoordinateSystem = AuthoredSystem();
	Request.Options->AssetId = 1;
	Request.Options->Composition = FDNA3PersistentId(AuthoredComposition());

	AddExpectedErrorPlain(TEXT("composition 0 of fragment 0 of asset 1 is partial in"), EAutomationExpectedErrorFlags::Contains, 1);
	FDialogImport Made = Import(File.Path, TEXT("ComposedReimport"), Request);
	if (!TestNotNull(TEXT("the composition imports from a file that lacks one of its assets"), Made.Asset))
	{
		return false;
	}
	TestTrue(TEXT("and holds the composing asset alone, under the composition"),
		StoresExactly(Made.Asset, First) && Describes(Made.Asset, FirstWhole) && Made.Asset->GetComposition() == AuthoredComposition());

	if (TestTrue(TEXT("the file gains the asset it lacked"), FFileHelper::SaveArrayToFile(Whole, *File.Path)))
	{
		TestTrue(TEXT("the asset reimports"), Made.Factory->Reimport(Made.Asset) == EReimportResult::Succeeded);
		TestEqual(TEXT("and asks nobody"), Made.NumShown, 0);
		TestTrue(TEXT("it holds every asset the composition names, and no other, under the same composition"),
			StoresExactly(Made.Asset, Composed) && Describes(Made.Asset, ComposedAssets) && Made.Asset->GetComposition() == AuthoredComposition() && UE::RL5Module::Tests::RegistryTag(*Made.Asset, TEXT("AssetId")) == TEXT("1"));

		AddExpectedError(TEXT("import or convert the asset again"), EAutomationExpectedErrorFlags::Contains, 1);
		if (UE::RL5Module::Tests::LoadInPlace(*this, *Made.Asset, *Made.Asset, UE::RL5Module::Tests::BreakTheHeader))
		{
			TestFalse(TEXT("an asset whose stored bytes the load gates refuse hands out no image"), Made.Asset->GetImage().IsValid());
			TestTrue(TEXT("it reimports all the same"), Made.Factory->Reimport(Made.Asset) == EReimportResult::Succeeded);
			TestTrue(TEXT("and holds every asset the composition names again"), StoresExactly(Made.Asset, Composed) && Made.Asset->GetComposition() == AuthoredComposition());
		}
	}
	Made.Release();
	return true;
}

// The details name each fragment under its DNA3 asset: of a composed asset holding a fragment 0 in each of two
// DNA3 assets, each fragment's row names its asset and its fragment id and shows the description the asset keeps
// under both, the second asset's fragment 0 its own and not the first's.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetTheDetailsNameEachFragmentUnderItsAsset,
	"RigLogic5.DNA3.Asset.TheDetailsNameEachFragmentUnderItsAsset",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetTheDetailsNameEachFragmentUnderItsAsset::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::DialogTests;

	const FScopedFile File(*this, TEXT("ComposedDetails.dna3"), AuthorImage(*this, ComposedAssets, EDefect::None, true));
	if (File.Path.IsEmpty())
	{
		return false;
	}
	UDNA3ImportOptions* Options = NewObject<UDNA3ImportOptions>(GetTransientPackage());
	Options->CoordinateSystem = AuthoredSystem();
	Options->AssetId = 1;
	Options->Composition = FDNA3PersistentId(AuthoredComposition());
	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	if (!TestTrue(TEXT("the composed asset imports"), UDNA3AssetFactory::ImportFile(File.Path, *Options, Asset) && Describes(Asset, ComposedAssets)))
	{
		return false;
	}
	const TSharedPtr<const FDNA3Image> Image = Asset->GetImage();
	const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedImage = Image.IsValid() ? Image->TryLock() : FDNA3ImageLock<UE::DNA3Module::FFixedResidency>();
	if (!TestTrue(TEXT("the composed asset hands out its image"), Image.IsValid() && LockedImage->GetDNA().fragments().size() == 3))
	{
		return false;
	}
	TArray<FString> Names;
	TArray<FString> Values;
	for (const FDNA3AssetDetailsRow& Row : FDNA3AssetDetails::MakeRows(*Asset))
	{
		if (Row.Name.ToString().StartsWith(TEXT("Asset ")))
		{
			Names.Add(Row.Name.ToString());
			Values.Add(Row.Value.ToString());
		}
	}
	TestTrue(TEXT("a row per fragment names its DNA3 asset and its fragment id"), Names == TArray<FString>({TEXT("Asset 1, fragment 0"), TEXT("Asset 1, fragment 1"), TEXT("Asset 2, fragment 0")}));
	bool bItsOwn = Values.Num() == 3;
	for (int32 Index = 0; bItsOwn && Index < 3; ++Index)
	{
		const dna3::Fragment& Held = *LockedImage->GetDNA().fragments()[Index];
		const FString Name = UE::DNA3Editor::TextOf(Held.descriptor().fragmentName());
		const UE::DNA3Editor::FUnitCensus Census = UE::DNA3Editor::CountResidentUnits(Held);
		bItsOwn = Values[Index] == FString::Printf(TEXT("%s: %s units, %s bytes"), Name.IsEmpty() ? TEXT("(unnamed)") : *Name, *FText::AsNumber(Census.Num).ToString(), *FText::AsNumber(Census.Size).ToString());
	}
	TestTrue(TEXT("and shows each fragment's name, units and bytes as its image holds them"), bItsOwn);
	TestTrue(TEXT("the two fragments 0 are distinguished: their descriptions differ"),
		UE::DNA3Editor::TextOf(LockedImage->GetDNA().fragments()[0]->descriptor().fragmentName()) == TEXT("body") && UE::DNA3Editor::TextOf(LockedImage->GetDNA().fragments()[2]->descriptor().fragmentName()) == TEXT("whole")
		&& UE::DNA3Editor::CountResidentUnits(*LockedImage->GetDNA().fragments()[0]).Size != UE::DNA3Editor::CountResidentUnits(*LockedImage->GetDNA().fragments()[2]).Size);
	Asset->MarkAsGarbage();
	return true;
}

// The coordinate system over a composition. A ticked composition's stored image is validated as one image of
// every fragment of the assets it names: with nothing else ticked the model shows the one sequence of its
// assets; beside a ticked asset whose image declares another sequence it is listed behind the assets, as a
// composition of its asset; under a system the library refuses for its fragments the import is refused for
// the coordinate system, with the library's verdict and no sequence; and unticked it is not validated at all.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ImportDialogTheCoordinateSystemIsValidatedOverATickedComposition,
	"RigLogic5.DNA3.ImportDialog.TheCoordinateSystemIsValidatedOverATickedCompositionsAssets",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ImportDialogTheCoordinateSystemIsValidatedOverATickedComposition::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::DialogTests;

	const FScopedFile File(*this, TEXT("DialogComposedSystem.dna3"), AuthorImage(*this, WholeDatabase, EDefect::None, true));
	if (File.Path.IsEmpty())
	{
		return false;
	}
	FDNA3ImportDialogModel Model(UDNA3AssetFactory::ReadSource(File.Path), *GetDefault<UDNA3ImportOptions>());
	if (!TestEqual(TEXT("the image's one composition is listed"), Model.GetCompositions().Num(), 1) || !TestEqual(TEXT("beside its five assets"), Model.GetAssets().Num(), 5))
	{
		return false;
	}
	for (int32 AssetIndex = 0; AssetIndex < Model.GetAssets().Num(); ++AssetIndex)
	{
		Model.SetAssetSelected(AssetIndex, false);
	}
	FDNA3CoordinateSystem NoSystem;
	NoSystem.YAxis = NoSystem.XAxis;
	const FDNA3CoordinateSystemValidation Unticked = Model.ValidateCoordinateSystem(NoSystem);
	TestTrue(TEXT("an unticked composition is not validated: no system is refused for it, and none has a sequence"),
		Unticked.Status == dna3algo::Status::Ok && Unticked.RotationSequence.IsEmpty() && Model.GetRotationSequence().IsEmpty());

	Model.SetCompositionSelected(0, true);
	TestTrue(TEXT("ticked, with nothing else, it may be imported in the engine's system"), Model.CanImport() && Model.GetCoordinateSystemVerdict() == dna3algo::Status::Ok);
	TestEqual(TEXT("and shows the one sequence of its assets"), Model.GetRotationSequence(), FString(TEXT("XZY")));
	// The fifth asset declares the engine's system already.
	Model.SetAssetSelected(4, true);
	TestEqual(TEXT("beside an asset of another sequence it is listed behind the assets, as a composition of its asset"),
		Model.GetRotationSequence(), FString(TEXT("XYZ (asset 5), XZY (a composition of asset 1)")));
	Model.SetAssetSelected(4, false);

	const FDNA3CoordinateSystemValidation Refused = Model.ValidateCoordinateSystem(NoSystem);
	TestTrue(TEXT("a system the library refuses for its fragments is refused for it, in the library's verdict"), Refused.Status == dna3algo::Status::InvalidTarget && Refused.RotationSequence.IsEmpty());
	Model.SetCoordinateSystem(NoSystem);
	TestTrue(TEXT("the import is then refused for the coordinate system, and no sequence is shown"),
		!Model.CanImport() && Model.IsRefusedForTheCoordinateSystem() && Model.GetCoordinateSystemVerdict() == dna3algo::Status::InvalidTarget && Model.GetRotationSequence().IsEmpty() && Model.MakeImports().IsEmpty());
	return true;
}

// A slot of a fragment's composition table whose key is null never reaches the model. No call of the library
// leaves such a slot, so the key of an image's second composition is overwritten with the null id and the
// image saved again by the library, its hashes made anew: the library reads the slot, the structural gates
// refuse the image as read, and the model lists no composition and no asset of it and imports nothing.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ImportDialogAnImageWithACompositionSlotWithoutAKeyIsRefusedAsRead,
	"RigLogic5.DNA3.ImportDialog.AnImageWithACompositionSlotWithoutAKeyIsRefusedAsRead",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ImportDialogAnImageWithACompositionSlotWithoutAKeyIsRefusedAsRead::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::DialogTests;

	pma::MemoryResource* MemRes = FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);
	const n2io::PersistentId Second = n2io::PersistentId::make(n2io::DatabaseId{7u}, n2io::AssetId{1u}, n2io::FragmentId{0u}, dna3::objects::Composition, 1u);
	TArray<uint8> Bytes;
	{
		auto DNA = pma::makeScoped<dna3::DNA>(MemRes);
		auto Stream = pma::makeScoped<dna3::MemoryStream>(MemRes);
		bool bAuthored = true;
		for (const int32 Row : ComposedAssets)
		{
			auto Fragment = AuthorFragment(AuthoredFragments[Row], EDefect::None, true);
			if (Row == 0)
			{
				bAuthored = bAuthored && Fragment->compositions().ids().resize(2u) && Fragment->compositions().ids()[1] == Second;
			}
			bAuthored = bAuthored && static_cast<bool>(DNA->attach(MoveTemp(Fragment)));
		}
		if (!TestTrue(TEXT("the image with a second composition is authored and saved"), bAuthored && static_cast<bool>(DNA->save(Stream.get(), dna3::SavePolicy::Canonical))))
		{
			return false;
		}
		Bytes.Append(reinterpret_cast<const uint8*>(Stream->mappedData()), static_cast<int32>(Stream->mappedSize()));
	}
	{
		// The key as the image stores it, found once, overwritten with the null id.
		const n2io::PersistentId Null;
		int32 NumFound = 0;
		int32 FoundAt = INDEX_NONE;
		for (int32 At = 0; At + static_cast<int32>(sizeof(Second)) <= Bytes.Num(); ++At)
		{
			if (FMemory::Memcmp(&Bytes[At], &Second, sizeof(Second)) == 0)
			{
				++NumFound;
				FoundAt = At;
			}
		}
		if (!TestEqual(TEXT("the second composition's key is stored once"), NumFound, 1))
		{
			return false;
		}
		FMemory::Memcpy(&Bytes[FoundAt], &Null, sizeof(Null));
		auto Source = pma::makeScoped<dna3::MemoryStream>(MemRes);
		auto DNA = pma::makeScoped<dna3::DNA>(MemRes);
		auto Target = pma::makeScoped<dna3::MemoryStream>(MemRes);
		if (!TestTrue(TEXT("the library loads the patched image"), Source->write(reinterpret_cast<const char*>(Bytes.GetData()), static_cast<std::size_t>(Bytes.Num())) && Source->seek(0) && DNA->load(Source.get())))
		{
			return false;
		}
		const dna3::Fragment* Holder = DNA->find(n2io::AssetId{1u}, n2io::FragmentId{0u});
		if (!TestTrue(TEXT("its composition table holds a slot whose key is null behind its composition, and it saves with its hashes made anew"),
			Holder != nullptr && Holder->compositions().ids().length() == 2u && Holder->compositions().ids()[0] == AuthoredComposition() && Holder->compositions().ids()[1] == n2io::PersistentId()
			&& DNA->save(Target.get(), dna3::SavePolicy::Canonical)))
		{
			return false;
		}
		Bytes.Reset();
		Bytes.Append(reinterpret_cast<const uint8*>(Target->mappedData()), static_cast<int32>(Target->mappedSize()));
	}
	const FScopedFile File(*this, TEXT("DialogNullSlot.dna3"), Bytes);
	if (File.Path.IsEmpty())
	{
		return false;
	}
	AddExpectedErrorPlain(TEXT("the image as read failed the structural validation gates: CorruptUnit"), EAutomationExpectedErrorFlags::Contains, 1);
	const FDNA3ImportSource Source = UDNA3AssetFactory::ReadSource(File.Path);
	TestTrue(TEXT("the structural gates refuse the image as read: no typed view may read it"), !Source.Image.IsValid() && Source.Report.Refusal == EDNA3ImportRefusal::Structural);
	const FDNA3ImportDialogModel Model(Source, *GetDefault<UDNA3ImportOptions>());
	TestTrue(TEXT("the model lists no composition and no asset of it, and nothing may be imported"),
		Model.GetCompositions().IsEmpty() && Model.GetAssets().IsEmpty() && !Model.CanImport() && Model.MakeImports().IsEmpty());
	return true;
}

// A composition is named by its id whole. An import under an id no fragment of the named asset holds is
// refused with one line that names the id by its ordinal, its fragment and its asset, each its own number.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ImportARefusalNamesACompositionByItsWholeId,
	"RigLogic5.DNA3.Import.ARefusalNamesACompositionByItsOrdinalItsFragmentAndItsAsset",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ImportARefusalNamesACompositionByItsWholeId::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::DialogTests;

	const FScopedFile File(*this, TEXT("ImportNamedComposition.dna3"), AuthorImage(*this, WholeDatabase, EDefect::None, true));
	if (File.Path.IsEmpty())
	{
		return false;
	}
	UDNA3ImportOptions* Options = NewObject<UDNA3ImportOptions>(GetTransientPackage());
	Options->CoordinateSystem = AuthoredSystem();
	Options->AssetId = 1;
	Options->Composition = FDNA3PersistentId(n2io::PersistentId::make(n2io::DatabaseId{7u}, n2io::AssetId{2u}, n2io::FragmentId{1u}, dna3::objects::Composition, 3u));
	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	const TArray<uint8> State = UE::RL5Module::Tests::SerializedState(*Asset);
	AddExpectedErrorPlain(TEXT("no fragment of asset 1 holds composition 3 of fragment 1 of asset 2"), EAutomationExpectedErrorFlags::Contains, 1);
	TestTrue(TEXT("the import is refused and leaves the asset as it was"), !UDNA3AssetFactory::ImportFile(File.Path, *Options, Asset) && UE::RL5Module::Tests::SerializedState(*Asset) == State);
	Asset->MarkAsGarbage();
	return true;
}

// A script's import: an automated UAssetImportTask whose options were set by property name alone, each from its
// text as the editor's scripting sets one, imports the composition they name, byte for byte the image of its
// assets authored alone, and shows no dialog.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ImportAScriptedTaskImportsTheCompositionItsOptionsName,
	"RigLogic5.DNA3.Import.AnAutomatedTaskWhoseOptionsAreSetByPropertyNameImportsTheNamedComposition",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ImportAScriptedTaskImportsTheCompositionItsOptionsName::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::DialogTests;

	const FScopedFile File(*this, TEXT("ScriptedComposition.dna3"), AuthorImage(*this, WholeDatabase, EDefect::None, true));
	const TArray<uint8> Composed = AuthorImage(*this, ComposedAssets, EDefect::None, true);
	if (File.Path.IsEmpty() || Composed.IsEmpty())
	{
		return false;
	}
	UDNA3ImportOptions* Options = NewObject<UDNA3ImportOptions>(GetTransientPackage());
	const auto SetByName = [Options](const TCHAR* Name, const FString& Text)
	{
		const FProperty* Property = UDNA3ImportOptions::StaticClass()->FindPropertyByName(FName(Name));
		return Property != nullptr && Property->ImportText_InContainer(*Text, Options, Options, PPF_None) != nullptr;
	};
	const FDNA3PersistentId Composition(AuthoredComposition());
	const FDNA3CoordinateSystem System = AuthoredSystem();
	FString SystemText;
	// Exported against the struct's defaults, as the editor exports a value: against none, a member at its enum's
	// first value is left out and the import keeps the default it lands on.
	const FDNA3CoordinateSystem Defaults;
	FindFProperty<FStructProperty>(UDNA3ImportOptions::StaticClass(), TEXT("CoordinateSystem"))->ExportTextItem_Direct(SystemText, &System, &Defaults, nullptr, PPF_None);
	TestTrue(TEXT("each option is set by its property's name"),
		SetByName(TEXT("AssetId"), TEXT("1")) &&
		SetByName(TEXT("Composition"), FString::Printf(TEXT("(Hi=%llu,Lo=%llu)"), static_cast<unsigned long long>(Composition.Hi), static_cast<unsigned long long>(Composition.Lo))) &&
		SetByName(TEXT("CoordinateSystem"), SystemText));
	TestTrue(TEXT("and holds what was set"), Options->AssetId == 1 && Options->Composition == Composition && Options->CoordinateSystem == System);

	FImportRequest Request;
	Request.bAutomatedTask = true;
	Request.Options = Options;
	FDialogImport Made = Import(File.Path, TEXT("ScriptedComposition"), Request);
	TestEqual(TEXT("no dialog is shown"), Made.NumShown, 0);
	if (TestNotNull(TEXT("the task imports"), Made.Asset))
	{
		TestTrue(TEXT("the composition the options name"), Made.Asset->GetComposition() == AuthoredComposition() && UE::RL5Module::Tests::RegistryTag(*Made.Asset, TEXT("AssetId")) == TEXT("1"));
		TestTrue(TEXT("storing, byte for byte, the image of its assets authored alone"), StoresExactly(Made.Asset, Composed));
	}
	Made.Release();
	return true;
}

// The feedback context an import is handed, recording each line it gets and logging it as GWarn does.
class FDNA3RecordedFeedback final : public FFeedbackContext
{
public:
	struct FLine
	{
		FString Text;
		ELogVerbosity::Type Verbosity;
		FName Category;
	};

	virtual void Serialize(const TCHAR* Text, ELogVerbosity::Type Verbosity, const FName& Category) override
	{
		Lines.Add({Text, static_cast<ELogVerbosity::Type>(Verbosity & ELogVerbosity::VerbosityMask), Category});
		GLog->Serialize(Text, Verbosity, Category);
	}

	TArray<FLine> Lines;
};

// A refused import reaches the feedback context the factory is handed: the load gates' refusal of a truncated
// image, and the refusal of an asset id the image does not hold, each one Error line under LogDNA3Editor, as
// logged, and nothing at the destination.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ImportARefusedImportReachesTheFeedbackContext,
	"RigLogic5.DNA3.Import.ARefusedImportReachesTheFeedbackContext",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ImportARefusedImportReachesTheFeedbackContext::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::DialogTests;

	TArray<uint8> Half = AuthorImage(*this, SecondAlone);
	Half.SetNum(Half.Num() / 2);
	const FScopedFile Truncated(*this, TEXT("FeedbackTruncated.dna3"), Half);
	const FScopedFile Whole(*this, TEXT("FeedbackWhole.dna3"), AuthorImage(*this, SecondAlone));
	if (Truncated.Path.IsEmpty() || Whole.Path.IsEmpty())
	{
		return false;
	}
	AddExpectedError(TEXT("the image failed the load gates"), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedError(TEXT("the image holds no asset 99"), EAutomationExpectedErrorFlags::Contains, 1);
	const auto ImportWith = [this](const FString& Path, const TCHAR* Name, UDNA3ImportOptions* Options, FDNA3RecordedFeedback& Feedback)
	{
		UDNA3AssetFactory* Factory = NewObject<UDNA3AssetFactory>(GetTransientPackage());
		UAssetImportTask* Task = NewObject<UAssetImportTask>(GetTransientPackage());
		Task->bAutomated = true;
		Task->Filename = Path;
		Task->Options = Options;
		Factory->AssetImportTask = Task;
		UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Temp/RigLogic5Tests/%s"), Name));
		Package->SetFlags(RF_Transient);
		bool bCancelled = false;
		const UObject* Made = Factory->FactoryCreateFile(UDNA3Asset::StaticClass(), Package, FName(Name), RF_Public | RF_Standalone | RF_Transient, Path, nullptr, &Feedback, bCancelled);
		TestNull(*FString::Printf(TEXT("%s imports nothing"), Name), Made);
		TestFalse(*FString::Printf(TEXT("%s leaves nothing at the destination"), Name), HoldsAnObject(*Package->GetName(), Name));
	};
	const auto IsTheOneRefusal = [](const FDNA3RecordedFeedback& Feedback, const FString& Starts)
	{
		return Feedback.Lines.Num() == 1 && Feedback.Lines[0].Verbosity == ELogVerbosity::Error && Feedback.Lines[0].Category == LogDNA3Editor.GetCategoryName() && Feedback.Lines[0].Text.StartsWith(Starts);
	};

	FDNA3RecordedFeedback Gates;
	ImportWith(Truncated.Path, TEXT("FeedbackTruncated"), nullptr, Gates);
	TestTrue(TEXT("the load gates' refusal reaches the context as one Error line"), IsTheOneRefusal(Gates, FString::Printf(TEXT("%s: the image failed the load gates: "), *Truncated.Path)));

	UDNA3ImportOptions* Absent = NewObject<UDNA3ImportOptions>(GetTransientPackage());
	Absent->AssetId = 99;
	FDNA3RecordedFeedback Options;
	ImportWith(Whole.Path, TEXT("FeedbackAbsentAsset"), Absent, Options);
	TestTrue(TEXT("and so does the refusal of an asset the image does not hold"), IsTheOneRefusal(Options, FString::Printf(TEXT("%s: the image holds no asset 99"), *Whole.Path)));
	return true;
}

#endif
