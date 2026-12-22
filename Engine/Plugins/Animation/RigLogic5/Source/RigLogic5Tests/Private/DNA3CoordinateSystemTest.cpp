// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS

#include "DNA.h"
#include "DNA3Asset.h"
#include "DNA3AssetFactory.h"
#include "DNA3AssetImportData.h"
#include "DNA3CoordinateSystem.h"
#include "DNA3LegacyDNAConverter.h"
#include "DNA3CoordinateSystemCustomization.h"
#include "DNA3Editor.h"
#include "DNA3EditorTestSupport.h"
#include "DNA3Image.h"
#include "DNA3ImportDialogModel.h"
#include "DNA3ImportOptions.h"
#include "DNA3ObjectCensus.h"
#include "DNAAsset.h"
#include "DNAAssetUserData.h"
#include "DNACommon.h"
#include "DNAReader.h"
#include "RL5AuthoredRig.h"
#include "SDNA3CoordinateSystem.h"
#include "SDNA3ImportDialog.h"
#include "SharedRigRuntimeContext.h"

#include "CoreMinimal.h"
#include "Containers/ArrayView.h"
#include "DetailWidgetRow.h"
#include "Editor.h"
#include "Editor/Transactor.h"
#include "Engine/SkeletalMesh.h"
#include "Framework/Application/SlateApplication.h"
#include "IDetailPropertyRow.h"
#include "IDetailTreeNode.h"
#include "IPropertyRowGenerator.h"
#include "IPropertyTypeCustomization.h"
#include "Layout/ChildrenBase.h"
#include "Layout/Geometry.h"
#include "Layout/Visibility.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Modules/ModuleManager.h"
#include "PropertyEditorModule.h"
#include "PropertyHandle.h"
#include "Templates/Casts.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"
#include "Widgets/DeclarativeSyntaxSupport.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SComboBox.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/SWidget.h"
#include "Widgets/Text/STextBlock.h"

#include <dna/BinaryStreamWriter.h>
#include <dna3/DNA.h>
#include <dna3/Fragment.h>
#include <dna3/Views.h>
#include <dna3/types/Objects.h>
#include <dna3/views/Descriptor.h>
#include <dna3algo/CoordinateSystem.h>
#include <dna3algo/Types.h>
#include <dna3tools/Convert.h>
#include <pma/ScopedPtr.h>
#include <tdm/CoordSys.h>
#include <tdm/Types.h>
#include <trio/streams/MemoryStream.h>

#include <cmath>
#include <cstdint>
#include <cstring>

namespace UE::DNA3Editor::CoordinateSystemTests
{
	using namespace UE::DNA3Editor::TestSupport;

	// A legacy DNA authored in memory that states one half rotation as a body rig does: "index_01_half", a
	// child of "index_01" at its place, turned about Z by an interpolative TwistAngle solver that reads
	// index_01's quaternion through the poses default, curl (+120 degrees), push (-120) and caps (-20), whose
	// controls drive the half joint's rz at -60, +120 and +20 - half of a positive twist, none of a negative
	// one.
	static TArray<uint8> AuthorLegacyHalfRotationDNA(FAutomationTestBase& Test)
	{
		pma::MemoryResource* MemRes = FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);
		auto Stream = pma::makeScoped<trio::MemoryStream>(MemRes);
		auto Writer = pma::makeScoped<dna::BinaryStreamWriter>(Stream.get(), MemRes);
		DeclareLegacyRig(*Writer);

		Writer->setJointName(0u, "hand");
		Writer->setJointName(1u, "index_01");
		Writer->setJointName(2u, "index_01_half");
		const std::uint16_t Hierarchy[] = {0u, 0u, 1u};
		Writer->setJointHierarchy(Hierarchy, 3u);
		const std::uint16_t Joints[] = {0u, 1u, 2u};
		Writer->setJointIndices(0u, Joints, 3u);
		Writer->setLODJointMapping(0u, 0u);
		const dna::Vector3 Translations[] = {{0.0f, 0.0f, 0.0f}, {5.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}};
		Writer->setNeutralJointTranslations(Translations, 3u);
		const dna::Vector3 Rotations[] = {{0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 20.0f}, {0.0f, 0.0f, 0.0f}};
		Writer->setNeutralJointRotations(Rotations, 3u);
		for (std::uint16_t Joint = 0u; Joint < 3u; ++Joint)
		{
			Writer->setJointTranslationRepresentation(Joint, dna::TranslationRepresentation::Vector);
			Writer->setJointRotationRepresentation(Joint, dna::RotationRepresentation::EulerAngles);
			Writer->setJointScaleRepresentation(Joint, dna::ScaleRepresentation::Vector);
		}

		// The driver's quaternion as raw controls 0 to 3; pose control P is control 4 + P.
		const char* const Quad[] = {"index_01.qx", "index_01.qy", "index_01.qz", "index_01.qw"};
		for (std::uint16_t Element = 0u; Element < 4u; ++Element)
		{
			Writer->setRawControlName(Element, Quad[Element]);
		}
		const char* const Poses[] = {"default", "curl_120", "push_120", "caps_020"};
		for (std::uint16_t Pose = 0u; Pose < 4u; ++Pose)
		{
			Writer->setRBFPoseControlName(Pose, Poses[Pose]);
			Writer->setRBFPoseName(Pose, Poses[Pose]);
			Writer->setRBFPoseScale(Pose, 1.0f);
			const std::uint16_t Control[] = {static_cast<std::uint16_t>(4u + Pose)};
			Writer->setRBFPoseOutputControlIndices(Pose, Control, 1u);
			const float Weight[] = {1.0f};
			Writer->setRBFPoseOutputControlWeights(Pose, Weight, 1u);
		}

		// One joint group: the three posed controls as columns, the half joint's rz as the one row.
		Writer->setJointRowCount(27u);
		Writer->setJointColumnCount(8u);
		const std::uint16_t GroupLODs[] = {1u};
		Writer->setJointGroupLODs(0u, GroupLODs, 1u);
		const std::uint16_t Inputs[] = {5u, 6u, 7u};
		Writer->setJointGroupInputIndices(0u, Inputs, 3u);
		const std::uint16_t Outputs[] = {2u * 9u + 5u};
		Writer->setJointGroupOutputIndices(0u, Outputs, 1u);
		const float Values[] = {-60.0f, 120.0f, 20.0f};
		Writer->setJointGroupValues(0u, Values, 3u);
		const std::uint16_t GroupJoints[] = {2u};
		Writer->setJointGroupJointIndices(0u, GroupJoints, 1u);

		Writer->setRBFSolverName(0u, "index_01_half_UERBFSolver");
		Writer->setRBFSolverType(0u, dna::RBFSolverType::Interpolative);
		Writer->setRBFSolverDistanceMethod(0u, dna::RBFDistanceMethod::TwistAngle);
		Writer->setRBFSolverFunctionType(0u, dna::RBFFunctionType::Linear);
		Writer->setRBFSolverNormalizeMethod(0u, dna::RBFNormalizeMethod::AlwaysNormalize);
		Writer->setRBFSolverTwistAxis(0u, dna::TwistAxis::Z);
		Writer->setRBFSolverRadius(0u, 360.0f);
		Writer->setRBFSolverAutomaticRadius(0u, dna::AutomaticRadius::Off);
		Writer->setRBFSolverWeightThreshold(0u, 0.001f);
		const std::uint16_t Driver[] = {0u, 1u, 2u, 3u};
		Writer->setRBFSolverRawControlIndices(0u, Driver, 4u);
		const std::uint16_t SolverPoses[] = {0u, 1u, 2u, 3u};
		Writer->setRBFSolverPoseIndices(0u, SolverPoses, 4u);
		// Each pose's target, a twist about Z by the pose's angle: (0, 0, sin of half of it, cos of half of it).
		const double Degree = 3.14159265358979323846 / 180.0;
		const float Targets[] = {
			0.0f, 0.0f, 0.0f, 1.0f,
			0.0f, 0.0f, static_cast<float>(std::sin(60.0 * Degree)), static_cast<float>(std::cos(60.0 * Degree)),
			0.0f, 0.0f, -static_cast<float>(std::sin(60.0 * Degree)), static_cast<float>(std::cos(60.0 * Degree)),
			0.0f, 0.0f, -static_cast<float>(std::sin(10.0 * Degree)), static_cast<float>(std::cos(10.0 * Degree))};
		Writer->setRBFSolverRawControlValues(0u, Targets, 16u);
		const std::uint16_t Solvers[] = {0u};
		Writer->setRBFSolverIndices(0u, Solvers, 1u);
		Writer->setLODRBFSolverMapping(0u, 0u);
		return WriteLegacyDNA(Test, *Writer, *Stream);
	}

	static FDNAConfig UnderTransform(FDNAConfig Config)
	{
		Config.CoordinateSystemTransformPolicy = ECoordinateSystemTransformPolicy::Transform;
		return Config;
	}

	static FDNA3CoordinateSystem MakeSystem(EDNA3AxisDirection X, EDNA3AxisDirection Y, EDNA3AxisDirection Z, EDNA3RotationDirection Rotations, EDNA3FaceWinding Winding)
	{
		FDNA3CoordinateSystem System;
		System.XAxis = X;
		System.YAxis = Y;
		System.ZAxis = Z;
		System.XRotation = Rotations;
		System.YRotation = Rotations;
		System.ZRotation = Rotations;
		System.FaceWinding = Winding;
		return System;
	}

	// The system the authored legacy DNA declares, and the one the legacy-compatible configuration names.
	static FDNA3CoordinateSystem SourceSystem()
	{
		return MakeSystem(EDNA3AxisDirection::Left, EDNA3AxisDirection::Up, EDNA3AxisDirection::Front, EDNA3RotationDirection::Positive, EDNA3FaceWinding::CounterClockwise);
	}
	static FDNA3CoordinateSystem CompatibleSystem()
	{
		return MakeSystem(EDNA3AxisDirection::Left, EDNA3AxisDirection::Down, EDNA3AxisDirection::Front, EDNA3RotationDirection::Positive, EDNA3FaceWinding::Clockwise);
	}

	static const tdm::coord_sys SourceAxes = {tdm::axis_dir::left, tdm::axis_dir::up, tdm::axis_dir::front};
	static const tdm::coord_sys CompatibleAxes = {tdm::axis_dir::left, tdm::axis_dir::down, tdm::axis_dir::front};
	static const tdm::coord_sys EngineAxes = {tdm::axis_dir::left, tdm::axis_dir::front, tdm::axis_dir::up};
	static const tdm::rot_sign PositiveSigns = {tdm::rot_dir::positive, tdm::rot_dir::positive, tdm::rot_dir::positive};
	static const tdm::rot_sign EngineSigns = {tdm::rot_dir::negative, tdm::rot_dir::negative, tdm::rot_dir::positive};

	// ERotationSequence's values are tdm::rot_seq's.
	static_assert(static_cast<int32>(ERotationSequence::XYZ) == static_cast<int32>(tdm::rot_seq::xyz));
	static_assert(static_cast<int32>(ERotationSequence::ZYX) == static_cast<int32>(tdm::rot_seq::zyx));

	// The sequence the library's detector names for the authored DNA's XYZ in a system.
	static tdm::rot_seq DetectedSequence(const tdm::coord_sys& Axes)
	{
		return dna3algo::detectRotationSequence(SourceAxes, tdm::rot_seq::xyz, Axes);
	}

	// Whether every fragment of the asset's stored image declares the system and the sequence.
	static bool Declares(const UDNA3Asset* Asset, const tdm::coord_sys& Axes, const tdm::rot_sign& Signs, tdm::rot_seq Sequence, dna3::FaceWinding Winding)
	{
		const TSharedPtr<const FDNA3Image> Image = Asset != nullptr ? Asset->GetImage() : nullptr;
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedImage = Image.IsValid() ? Image->TryLock() : FDNA3ImageLock<UE::DNA3Module::FFixedResidency>();
		if (!Image.IsValid() || LockedImage->GetDNA().fragments().size() == 0)
		{
			return false;
		}
		for (const dna3::Fragment* Fragment : LockedImage->GetDNA().fragments())
		{
			const dna3::Descriptor<dna3::ReadOnly> Descriptor = Fragment->descriptor();
			if (!(Descriptor.coordinateSystem() == Axes) || !(Descriptor.rotationSigns() == Signs) || Descriptor.rotationSequence() != Sequence || Descriptor.faceWindingOrder() != Winding)
			{
				return false;
			}
		}
		return true;
	}

	// Whether the asset's stored image holds the joint authored at (1, 2, 3) at (X, Y, Z).
	static bool StoresTheJointAt(const UDNA3Asset* Asset, float X, float Y, float Z)
	{
		const TSharedPtr<const FDNA3Image> Image = Asset != nullptr ? Asset->GetImage() : nullptr;
		if (!Image.IsValid())
		{
			return false;
		}
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedImage = Image->TryLock();
		for (const dna3::Fragment* Fragment : LockedImage->GetDNA().fragments())
		{
			const auto Joints = Fragment->joints(0u);
			for (n2io::LengthType Slot = 0; Slot < Joints.ids().length(); ++Slot)
			{
				const auto Name = Joints.names()[Slot];
				if (Name.length() == 2u && std::memcmp(Name.data(), "j1", 2u) == 0)
				{
					const tdm::fvec3 Translation = Joints.neutralTranslations()[Slot];
					return Translation[0] == X && Translation[1] == Y && Translation[2] == Z;
				}
			}
		}
		return false;
	}

	// A frame of a widget that is in no window; Widget is required.
	static void Frame(SDNA3CoordinateSystem* Widget)
	{
		check(Widget != nullptr);
		Widget->Tick(FGeometry(), 0.0, 0.0f);
		Widget->SlatePrepass(1.0f);
	}

	// The text of the first text block under a widget, depth first; empty where there is none.
	static FString FirstText(const TSharedRef<SWidget>& Widget)
	{
		if (Widget->GetType() == FName(TEXT("STextBlock")))
		{
			return StaticCastSharedRef<STextBlock>(Widget)->GetText().ToString();
		}
		FChildren* Children = Widget->GetChildren();
		for (int32 Index = 0; Index < Children->Num(); ++Index)
		{
			const FString Text = FirstText(Children->GetChildAt(Index));
			if (!Text.IsEmpty())
			{
				return Text;
			}
		}
		return FString();
	}

	// The row a details view over Objects gives their coordinate system property: its handle, its value
	// widget and the coordinate system widget in it, null where the row holds none.
	struct FDetailsRow
	{
		TSharedPtr<IPropertyRowGenerator> Generator;
		TSharedPtr<IPropertyHandle> Handle;
		TSharedPtr<SWidget> Value;
		TSharedPtr<SDNA3CoordinateSystem> Widget;
	};

	static FDetailsRow MakeDetailsRow(const TArray<UObject*>& Objects)
	{
		FDetailsRow Row;
		FPropertyEditorModule& PropertyModule = FModuleManager::LoadModuleChecked<FPropertyEditorModule>("PropertyEditor");
		Row.Generator = PropertyModule.CreatePropertyRowGenerator(FPropertyRowGeneratorArgs());
		Row.Generator->SetObjects(Objects);
		if (const TSharedPtr<IDetailTreeNode> Node = FindRow(Row.Generator->GetRootTreeNodes(), TEXT("CoordinateSystem")))
		{
			Row.Handle = Node->CreatePropertyHandle();
			Row.Value = Node->CreateNodeWidgets().ValueWidget;
			if (Row.Value.IsValid())
			{
				Row.Value->SlatePrepass(1.0f);
				const TArray<TSharedRef<SDNA3CoordinateSystem>> Widgets = Tagged<SDNA3CoordinateSystem>(Row.Value.ToSharedRef(), SDNA3CoordinateSystem::WidgetTag);
				Row.Widget = Widgets.Num() == 1 ? Widgets[0].ToSharedPtr() : nullptr;
			}
		}
		return Row;
	}

	class FNoCustomizationUtils final : public IPropertyTypeCustomizationUtils
	{
	public:
		virtual TSharedPtr<FAssetThumbnailPool> GetThumbnailPool() const override
		{
			return nullptr;
		}
	};
}

// The system a conversion offers is the legacy asset's configuration, not what its reader declares: an asset
// made as the RigLogic plugin makes one under the legacy-compatible configuration keeps its reader in the
// source's system (left, up, front; counter-clockwise) while its rig is built from, and it is configured in,
// the other (left, down, front; clockwise) - the dialog's first state is the configured one, and so is the
// system a conversion that asks nobody stores in: the image declares it and holds a joint authored at
// (1, 2, 3) at (1, -2, 3). A skeletal mesh carrying that asset is offered the same. An asset under the
// engine's own configuration is offered that, and holds the joint at (1, 3, 2).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ConvertOffersTheLegacyAssetsConfiguration,
	"RigLogic5.DNA3.Convert.TheSystemOfferedIsTheLegacyAssetsConfiguration",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ConvertOffersTheLegacyAssetsConfiguration::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::CoordinateSystemTests;

	const FScopedFile File(*this, TEXT("CoordinateSystemOffered.dna"), AuthorLegacyDNA(*this));
	if (File.Path.IsEmpty())
	{
		return false;
	}
	UDNA* Legacy = MakeLegacyAsset(*this, File.Path, TEXT("SystemOffered"), FDNAConfig::Legacy(ECoordinateSystemTransformPolicy::Transform));
	if (Legacy == nullptr)
	{
		return false;
	}
	const TSharedPtr<IDNAReader> Reader = Legacy->GetDNAReader();
	if (!TestTrue(TEXT("the legacy asset holds a reader"), Reader.IsValid()))
	{
		Release(Legacy);
		return false;
	}
	const FCoordinateSystem LegacySourceAxes(EDirection::Left, EDirection::Up, EDirection::Front);
	const FCoordinateSystem LegacyCompatibleAxes(EDirection::Left, EDirection::Down, EDirection::Front);
	TestTrue(TEXT("the legacy asset's reader is kept in the source's system"), Reader->GetCoordinateSystem() == LegacySourceAxes && Reader->GetFaceWindingOrder() == EFaceWindingOrder::CCW);
	TestTrue(TEXT("while its configuration names the legacy-compatible one"), Legacy->DNAConfig.CoordinateSystem == LegacyCompatibleAxes && Legacy->DNAConfig.FaceWindingOrder == EFaceWindingOrder::CW);
	const TSharedPtr<FSharedRigRuntimeContext> Rig = Legacy->GetRigRuntimeContext();
	TestTrue(TEXT("and its rig is built from a reader in the configured system"), Rig.IsValid() && Rig->DNAReader.IsValid() && Rig->DNAReader->GetCoordinateSystem() == LegacyCompatibleAxes);

	const FImportLog Log(ELogVerbosity::Display);
	UDNA3AssetFactory* Asking = NewObject<UDNA3AssetFactory>(GetTransientPackage());
	FDNA3CoordinateSystem Offered = SourceSystem();
	bool bCouldImport = false;
	Asking->DialogPresenter = [&Offered, &bCouldImport](FDNA3ImportDialogModel& Model)
	{
		Offered = Model.GetCoordinateSystem();
		bCouldImport = Model.CanImport();
		return true;
	};
	UDNA3Asset* Converted = FDNA3LegacyDNAConverter().Convert(Legacy, *Asking).Asset;
	TestTrue(TEXT("the dialog's first state is the configured system"), Offered == CompatibleSystem());
	TestTrue(TEXT("which may be imported"), bCouldImport);
	if (TestNotNull(TEXT("the legacy asset converts"), Converted))
	{
		TestTrue(TEXT("the import data records the configured system"), Converted->AssetImportData != nullptr && Converted->AssetImportData->CoordinateSystem == CompatibleSystem());
		TestTrue(TEXT("the stored image declares it, under the sequence DNA3 detects for it"), Declares(Converted, CompatibleAxes, PositiveSigns, DetectedSequence(CompatibleAxes), dna3::FaceWinding::CW));
		TestTrue(TEXT("and holds the joint authored at (1, 2, 3) at (1, -2, 3)"), StoresTheJointAt(Converted, 1.0f, -2.0f, 3.0f));
	}
	const TArray<uint8> Asked = ImageBytes(Converted);

	UDNA3Asset* Again = FDNA3LegacyDNAConverter().Convert(Legacy, *UE::DNA3Converter::MakeFactoryAskingNobody()).Asset;
	TestTrue(TEXT("a conversion that asks nobody converts into the same asset"), Again != nullptr && Again == Converted);
	TestTrue(TEXT("in the configured system"), Again != nullptr && Again->AssetImportData != nullptr && Again->AssetImportData->CoordinateSystem == CompatibleSystem());
	TestTrue(TEXT("the same bytes"), Asked.Num() > 0 && SameBytes(ImageBytes(Again), Asked));

	UPackage* MeshPackage = CreatePackage(TEXT("/Temp/RigLogic5Tests/SystemOfferedMesh"));
	MeshPackage->SetFlags(RF_Transient);
	USkeletalMesh* Mesh = NewObject<USkeletalMesh>(MeshPackage, TEXT("SystemOfferedMesh"), RF_Public | RF_Standalone | RF_Transient);
	UDNAAssetUserData* UserData = NewObject<UDNAAssetUserData>(Mesh, NAME_None, RF_Transient);
	UserData->DNAAsset = Legacy;
	Mesh->AddAssetUserData(UserData);
	Offered = SourceSystem();
	UDNA3Asset* OfTheMesh = FDNA3LegacyDNAConverter().Convert(Mesh, *Asking).Asset;
	Asking->DialogPresenter = nullptr;
	TestTrue(TEXT("a mesh carrying the legacy asset is offered the configured system too"), Offered == CompatibleSystem());
	TestTrue(TEXT("and stores the same bytes"), OfTheMesh != nullptr && SameBytes(ImageBytes(OfTheMesh), Asked));
	TestFalse(TEXT("no line names a default: the configuration named the system"), Log.Lines.ContainsByPredicate([](const FImportLog::FLine& Line) { return Line.Text.Contains(TEXT("no legacy configuration")); }));
	Release(OfTheMesh);
	Release(Mesh);
	Release(Converted);
	Release(Legacy);

	UDNA* Engine = MakeLegacyAsset(*this, File.Path, TEXT("SystemOfferedEngine"), UnderTransform(FDNAConfig()));
	if (Engine != nullptr)
	{
		// This asset's reader holds the DNA in the configured system already, under the sequence the
		// RigLogic plugin declares there: the image is stored as converted, sequence and all.
		const tdm::rot_seq ReadersSequence = static_cast<tdm::rot_seq>(Engine->GetDNAReader()->GetRotationSequence());
		UDNA3Asset* InTheEngines = FDNA3LegacyDNAConverter().Convert(Engine, *UE::DNA3Converter::MakeFactoryAskingNobody()).Asset;
		if (TestNotNull(TEXT("an asset under the engine's own configuration converts"), InTheEngines))
		{
			TestTrue(TEXT("into the engine's own system"), InTheEngines->AssetImportData != nullptr && InTheEngines->AssetImportData->CoordinateSystem == FDNA3CoordinateSystem());
			TestTrue(TEXT("which the stored image declares, under the legacy reader's sequence"), Declares(InTheEngines, EngineAxes, EngineSigns, ReadersSequence, dna3::FaceWinding::CW));
			TestTrue(TEXT("holding the joint at (1, 3, 2)"), StoresTheJointAt(InTheEngines, 1.0f, 3.0f, 2.0f));
		}
		Release(InTheEngines);
		Release(Engine);
	}
	return true;
}

// The system offered is a first state: changed in the dialog - chosen in the coordinate system widget, applied,
// then Import - the conversion stores the image in the system the person chose, here the engine's own, and
// the asset records it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ConvertStoresTheSystemChangedInTheDialog,
	"RigLogic5.DNA3.Convert.ASystemChangedInTheDialogIsTheOneStored",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ConvertStoresTheSystemChangedInTheDialog::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::CoordinateSystemTests;

	if (!FSlateApplication::IsInitialized())
	{
		AddWarning(TEXT("skipped: this run has no Slate application, so no widget can be built"));
		return true;
	}
	const FScopedFile File(*this, TEXT("CoordinateSystemChanged.dna"), AuthorLegacyDNA(*this));
	if (File.Path.IsEmpty())
	{
		return false;
	}
	UDNA* Legacy = MakeLegacyAsset(*this, File.Path, TEXT("SystemChanged"), FDNAConfig::Legacy(ECoordinateSystemTransformPolicy::Transform));
	if (Legacy == nullptr)
	{
		return false;
	}

	UDNA3AssetFactory* Factory = NewObject<UDNA3AssetFactory>(GetTransientPackage());
	bool bOfferedTheConfigured = false;
	bool bStagedBeforeApply = false;
	Factory->DialogPresenter = [&bOfferedTheConfigured, &bStagedBeforeApply](FDNA3ImportDialogModel& Model)
	{
		bOfferedTheConfigured = Model.GetCoordinateSystem() == CompatibleSystem();
		const TSharedRef<SDNA3ImportDialog> Dialog = SNew(SDNA3ImportDialog).Model(&Model);
		Dialog->SlatePrepass(1.0f);
		const TArray<TSharedRef<SDNA3CoordinateSystem>> Systems = Tagged<SDNA3CoordinateSystem>(Dialog, SDNA3CoordinateSystem::WidgetTag);
		const TArray<TSharedRef<SButton>> Applies = Tagged<SButton>(Dialog, SDNA3CoordinateSystem::ApplyTag);
		const TArray<TSharedRef<SButton>> Imports = Tagged<SButton>(Dialog, SDNA3ImportDialog::ImportTag);
		if (Systems.Num() != 1 || Applies.Num() != 1 || Imports.Num() != 1)
		{
			return false;
		}
		ChooseAll(&Systems[0].Get(), FDNA3CoordinateSystem());
		bStagedBeforeApply = Model.GetCoordinateSystem() == CompatibleSystem();
		Applies[0]->SimulateClick();
		Imports[0]->SimulateClick();
		return Dialog->WasConfirmed();
	};
	UDNA3Asset* Converted = FDNA3LegacyDNAConverter().Convert(Legacy, *Factory).Asset;
	Factory->DialogPresenter = nullptr;
	TestTrue(TEXT("the dialog opens on the legacy asset's configured system"), bOfferedTheConfigured);
	TestTrue(TEXT("which the choices leave until Apply"), bStagedBeforeApply);
	if (TestNotNull(TEXT("the conversion goes ahead"), Converted))
	{
		TestTrue(TEXT("the import data records the system chosen"), Converted->AssetImportData != nullptr && Converted->AssetImportData->CoordinateSystem == FDNA3CoordinateSystem());
		TestTrue(TEXT("the stored image declares it, under the sequence DNA3 detects for it"), Declares(Converted, EngineAxes, EngineSigns, DetectedSequence(EngineAxes), dna3::FaceWinding::CW));
		TestTrue(TEXT("which is XZY"), DetectedSequence(EngineAxes) == tdm::rot_seq::xzy);
		TestTrue(TEXT("and holds the joint authored at (1, 2, 3) at (1, 3, 2)"), StoresTheJointAt(Converted, 1.0f, 3.0f, 2.0f));
	}
	Release(Converted);
	Release(Legacy);
	return true;
}

// A legacy DNA no configuration names a system for is offered the one its DNA declares, stored as converted
// with nothing re-expressed, and a conversion that makes the asset says so in one line: the RigLogic plugin's
// older asset user data, which has no configuration; an asset whose configuration is under the Preserve
// policy; one whose configuration holds a rotation direction that is none, an axis that is no direction or a
// winding that is none. A dialog closed without Import logs no such line.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ConvertOffersTheDeclaredSystemWithoutAConfiguredOne,
	"RigLogic5.DNA3.Convert.ALegacyDNAWithNoConfiguredSystemIsOfferedItsOwn",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ConvertOffersTheDeclaredSystemWithoutAConfiguredOne::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::CoordinateSystemTests;

	const FScopedFile File(*this, TEXT("CoordinateSystemAbsent.dna"), AuthorLegacyDNA(*this));
	if (File.Path.IsEmpty())
	{
		return false;
	}
	const auto NumNamingTheDefault = [](const FImportLog& Log)
	{
		int32 Num = 0;
		for (const FImportLog::FLine& Line : Log.Lines)
		{
			Num += Line.Verbosity == ELogVerbosity::Log && Line.Text.Contains(TEXT("no legacy configuration names its coordinate system")) ? 1 : 0;
		}
		return Num;
	};
	const auto IsOfferedItsOwn = [this, &NumNamingTheDefault](UObject* LegacyObject, const TCHAR* What)
	{
		const FImportLog Log(ELogVerbosity::Log);
		UDNA3AssetFactory* Factory = NewObject<UDNA3AssetFactory>(GetTransientPackage());
		FDNA3CoordinateSystem Offered;
		bool bConfirm = false;
		Factory->DialogPresenter = [&Offered, &bConfirm](FDNA3ImportDialogModel& Model)
		{
			Offered = Model.GetCoordinateSystem();
			return bConfirm;
		};
		TestNull(*FString::Printf(TEXT("%s: a dialog closed without Import converts nothing"), What), FDNA3LegacyDNAConverter().Convert(LegacyObject, *Factory).Asset);
		TestEqual(*FString::Printf(TEXT("%s: and logs no line naming the default"), What), NumNamingTheDefault(Log), 0);
		bConfirm = true;
		UDNA3Asset* Converted = FDNA3LegacyDNAConverter().Convert(LegacyObject, *Factory).Asset;
		Factory->DialogPresenter = nullptr;
		TestTrue(*FString::Printf(TEXT("%s: the dialog's first state is the system the DNA declares"), What), Offered == SourceSystem());
		if (!TestNotNull(*FString::Printf(TEXT("%s: converts"), What), Converted))
		{
			return;
		}
		TestTrue(*FString::Printf(TEXT("%s: the import data records the declared system"), What), Converted->AssetImportData != nullptr && Converted->AssetImportData->CoordinateSystem == SourceSystem());
		TestTrue(*FString::Printf(TEXT("%s: the stored image declares it"), What), Declares(Converted, SourceAxes, PositiveSigns, tdm::rot_seq::xyz, dna3::FaceWinding::CCW));
		TestTrue(*FString::Printf(TEXT("%s: the joint authored at (1, 2, 3) is stored there"), What), StoresTheJointAt(Converted, 1.0f, 2.0f, 3.0f));
		TestEqual(*FString::Printf(TEXT("%s: the conversion says so in one line"), What), NumNamingTheDefault(Log), 1);
		TestTrue(*FString::Printf(TEXT("%s: converted again into the same asset"), What), FDNA3LegacyDNAConverter().Convert(LegacyObject, *UE::DNA3Converter::MakeFactoryAskingNobody()).Asset == Converted);
		TestEqual(*FString::Printf(TEXT("%s: it says so again"), What), NumNamingTheDefault(Log), 2);
		Release(Converted);
	};

	UPackage* MeshPackage = CreatePackage(TEXT("/Temp/RigLogic5Tests/SystemAbsentMesh"));
	MeshPackage->SetFlags(RF_Transient);
	USkeletalMesh* Mesh = NewObject<USkeletalMesh>(MeshPackage, TEXT("SystemAbsentMesh"), RF_Public | RF_Standalone | RF_Transient);
	UDNAAsset* Older = NewObject<UDNAAsset>(Mesh, NAME_None, RF_Transient);
	if (TestTrue(TEXT("the older legacy asset user data initializes from the authored file"), Older->Init(File.Path)))
	{
		Mesh->AddAssetUserData(Older);
		IsOfferedItsOwn(Mesh, TEXT("the older asset user data"));
	}
	Release(Mesh);

	if (UDNA* Preserved = MakeLegacyAsset(*this, File.Path, TEXT("SystemAbsentPreserve"), FDNAConfig()))
	{
		TestTrue(TEXT("a default configuration is under the Preserve policy"), Preserved->DNAConfig.CoordinateSystemTransformPolicy == ECoordinateSystemTransformPolicy::Preserve);
		IsOfferedItsOwn(Preserved, TEXT("a configuration under Preserve"));
		Release(Preserved);
	}

	// Each of these configurations names the legacy-compatible system but for one value that is no value:
	// taken as it reads, another system than the declared one would be offered.
	const FDNAConfig Compatible = FDNAConfig::Legacy(ECoordinateSystemTransformPolicy::Transform);
	if (UDNA* Unsigned = MakeLegacyAsset(*this, File.Path, TEXT("SystemAbsentSign"), Compatible))
	{
		Unsigned->DNAConfig.RotationSign = FRotationSign(ERotationDirection::Positive, ERotationDirection::None, ERotationDirection::Positive);
		IsOfferedItsOwn(Unsigned, TEXT("a configuration with a rotation direction that is none"));
		Release(Unsigned);
	}
	if (UDNA* Undirected = MakeLegacyAsset(*this, File.Path, TEXT("SystemAbsentAxis"), Compatible))
	{
		Undirected->DNAConfig.CoordinateSystem.XAxis = static_cast<EDirection>(static_cast<uint8>(EDirection::Back) + 1);
		IsOfferedItsOwn(Undirected, TEXT("a configuration with an axis that is no direction"));
		Release(Undirected);
	}
	if (UDNA* Unwound = MakeLegacyAsset(*this, File.Path, TEXT("SystemAbsentWinding"), Compatible))
	{
		Unwound->DNAConfig.FaceWindingOrder = static_cast<EFaceWindingOrder>(static_cast<uint8>(EFaceWindingOrder::CW) + 1);
		IsOfferedItsOwn(Unwound, TEXT("a configuration with a winding that is none"));
		Release(Unwound);
	}
	return true;
}

// A configuration whose axes span no system - two of them along one dimension - is offered as it stands and
// refused: the dialog opens on it with Import disabled under the library's own verdict; valid choices turn the
// refusal line to the choices awaiting Apply, applying them enables Import, and the reset arrow returns to the
// refused system; a dialog closed on it converts nothing; a conversion that asks nobody is refused with the
// conversion's line, makes nothing and leaves no package.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ConvertRefusesAConfiguredSystemThatSpansNone,
	"RigLogic5.DNA3.Convert.AConfiguredSystemThatSpansNoneIsOfferedAndRefused",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ConvertRefusesAConfiguredSystemThatSpansNone::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::CoordinateSystemTests;

	if (!FSlateApplication::IsInitialized())
	{
		AddWarning(TEXT("skipped: this run has no Slate application, so no widget can be built"));
		return true;
	}
	const FScopedFile File(*this, TEXT("CoordinateSystemSpansNone.dna"), AuthorLegacyDNA(*this));
	if (File.Path.IsEmpty())
	{
		return false;
	}
	UDNA* Legacy = MakeLegacyAsset(*this, File.Path, TEXT("SystemSpansNone"), UnderTransform(FDNAConfig::Source()));
	if (Legacy == nullptr)
	{
		return false;
	}
	Legacy->DNAConfig.CoordinateSystem.YAxis = EDirection::Right;
	FDNA3CoordinateSystem SpansNone = SourceSystem();
	SpansNone.YAxis = EDNA3AxisDirection::Right;

	UDNA3AssetFactory* Asking = NewObject<UDNA3AssetFactory>(GetTransientPackage());
	Asking->DialogPresenter = [this, &SpansNone](FDNA3ImportDialogModel& Model)
	{
		TestTrue(TEXT("the dialog's first state is the configured system as it stands"), Model.GetCoordinateSystem() == SpansNone);
		TestFalse(TEXT("which cannot be imported"), Model.CanImport());
		TestTrue(TEXT("under the library's verdict on the target"), Model.GetCoordinateSystemVerdict() == dna3algo::Status::InvalidTarget);

		const TSharedRef<SDNA3ImportDialog> Dialog = SNew(SDNA3ImportDialog).Model(&Model);
		Dialog->SlatePrepass(1.0f);
		const TArray<TSharedRef<SDNA3CoordinateSystem>> Systems = Tagged<SDNA3CoordinateSystem>(Dialog, SDNA3CoordinateSystem::WidgetTag);
		const TArray<TSharedRef<SButton>> Applies = Tagged<SButton>(Dialog, SDNA3CoordinateSystem::ApplyTag);
		const TArray<TSharedRef<SButton>> Resets = Tagged<SButton>(Dialog, SDNA3CoordinateSystem::ResetTag);
		const TArray<TSharedRef<SButton>> Imports = Tagged<SButton>(Dialog, SDNA3ImportDialog::ImportTag);
		const TArray<TSharedRef<STextBlock>> Refusals = Tagged<STextBlock>(Dialog, SDNA3ImportDialog::RefusalTag);
		if (Systems.Num() != 1 || Applies.Num() != 1 || Resets.Num() != 1 || Imports.Num() != 1 || Refusals.Num() != 1)
		{
			AddError(TEXT("the dialog does not hold one coordinate system widget, Apply, reset arrow, Import and refusal line"));
			return false;
		}
		TestFalse(TEXT("Import and Apply start disabled"), Imports[0]->IsEnabled() || Applies[0]->IsEnabled());
		TestEqual(TEXT("the refusal line carries the model's refusal of the system"), Refusals[0]->GetText().ToString(), Model.GetRefusal().ToString());

		ChooseAll(&Systems[0].Get(), SourceSystem());
		Dialog->SlatePrepass(1.0f);
		TestTrue(TEXT("valid choices may be applied"), Applies[0]->IsEnabled());
		TestFalse(TEXT("Import stays disabled until they are"), Imports[0]->IsEnabled());
		TestTrue(TEXT("and the refusal line turns to the choices awaiting Apply"), Refusals[0]->GetText().ToString().Contains(TEXT("not applied")));
		Applies[0]->SimulateClick();
		Dialog->SlatePrepass(1.0f);
		TestTrue(TEXT("applied, they lift the refusal"), Model.CanImport() && Imports[0]->IsEnabled() && Model.GetCoordinateSystem() == SourceSystem());
		Resets[0]->SimulateClick();
		Dialog->SlatePrepass(1.0f);
		TestTrue(TEXT("the reset arrow returns to the refused system"), Model.GetCoordinateSystem() == SpansNone && !Model.CanImport() && !Imports[0]->IsEnabled());
		Imports[0]->SimulateClick();
		return Dialog->WasConfirmed();
	};
	const FDNA3ImportResult Closed = FDNA3LegacyDNAConverter().Convert(Legacy, *Asking);
	TestNull(TEXT("a dialog closed on the refused system converts nothing"), Closed.Asset);
	Asking->DialogPresenter = nullptr;
	TestTrue(TEXT("which is a cancellation: the legacy DNA itself passed"), Closed.bOperationCanceled);
	TestFalse(TEXT("no package is left beside the legacy asset"), PackageStands(TEXT("/Temp/RigLogic5Tests/SystemSpansNone_DNA3")));

	AddExpectedError(TEXT("the coordinate system conversion refused the image: InvalidTarget"), EAutomationExpectedErrorFlags::Contains, 1);
	const FDNA3ImportResult Unasked = FDNA3LegacyDNAConverter().Convert(Legacy, *UE::DNA3Converter::MakeFactoryAskingNobody());
	TestNull(TEXT("a conversion that asks nobody is refused"), Unasked.Asset);
	TestFalse(TEXT("which is no cancellation"), Unasked.bOperationCanceled);
	TestFalse(TEXT("and leaves no package"), PackageStands(TEXT("/Temp/RigLogic5Tests/SystemSpansNone_DNA3")));
	Release(Legacy);
	return true;
}

// A conversion under the default options rewrites a legacy half rotation as a twist: the authored rig's
// TwistAngle solver, which DNA3Tools' converter keeps as an RBF solver when asked not to rewrite, is one twist
// and no solver in the source the factory converts, whose report holds the pass's entry.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ConvertRewritesAHalfRotationUnderTheDefaultOptions,
	"RigLogic5.DNA3.Convert.AHalfRotationIsRewrittenAsATwistUnderTheDefaultOptions",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ConvertRewritesAHalfRotationUnderTheDefaultOptions::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::CoordinateSystemTests;

	const TArray<uint8> Legacy = AuthorLegacyHalfRotationDNA(*this);
	if (Legacy.IsEmpty())
	{
		return false;
	}

	dna3tools::ImportConfig Kept;
	Kept.rewriteHalfRotationsAsTwists = false;
	const av::ConstArrayView<char> LegacyBytes{reinterpret_cast<const char*>(Legacy.GetData()), static_cast<std::size_t>(Legacy.Num())};
	const pma::ScopedPtr<trio::MemoryStream> Stream = pma::makeScoped<trio::MemoryStream>(FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
	TSharedPtr<FDNA3Image> Unrewritten;
	if (dna3tools::convertDNAToDNA3Stream(LegacyBytes, Stream.get(), nullptr, &Kept, FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch)))
	{
		TArray<uint8> Bytes;
		Bytes.Append(reinterpret_cast<const uint8*>(Stream->mappedData()), static_cast<int32>(Stream->mappedSize()));
		Unrewritten = FDNA3ImageTestSeam::Load(MoveTemp(Bytes)).Image;
	}
	if (!TestTrue(TEXT("the authored legacy DNA converts without the rewrite"), Unrewritten.IsValid()))
	{
		return false;
	}
	const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedUnrewritten = Unrewritten->TryLock();
	TestEqual(TEXT("without the rewrite: the solver stays an RBF solver"), UE::DNA3Editor::CountDefinedObjects(LockedUnrewritten->GetDNA(), dna3::objects::RBFSolver), 1);
	TestEqual(TEXT("without the rewrite: no twist"), UE::DNA3Editor::CountDefinedObjects(LockedUnrewritten->GetDNA(), dna3::objects::Twist), 0);

	const FDNA3ImportSource Source = FDNA3LegacyDNAConverter().ConvertSource(TEXT("authored"), Legacy);
	if (!TestTrue(TEXT("under the default options the authored legacy DNA converts and passes"), Source.Image.IsValid()))
	{
		return false;
	}
	const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedSource = Source.Image->TryLock();
	TestEqual(TEXT("under the default options: the solver is gone"), UE::DNA3Editor::CountDefinedObjects(LockedSource->GetDNA(), dna3::objects::RBFSolver), 0);
	TestEqual(TEXT("under the default options: one twist stands for it"), UE::DNA3Editor::CountDefinedObjects(LockedSource->GetDNA(), dna3::objects::Twist), 1);
	TestTrue(TEXT("and the conversion's report holds the pass's entry"), Source.Conversion.Contains(TEXT("REWRITE")));
	return true;
}

// FDNA3CoordinateSystem declares its members in the order of the legacy FDNAConfig: the rotation sequence
// between the rotations and the face winding.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CoordinateSystemDeclaresTheLegacyOrder,
	"RigLogic5.DNA3.CoordinateSystem.TheStructDeclaresItsMembersInTheLegacyOrder",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CoordinateSystemDeclaresTheLegacyOrder::RunTest(const FString& Parameters)
{
	TArray<FString> Declared;
	for (TFieldIterator<FProperty> Property(FDNA3CoordinateSystem::StaticStruct()); Property; ++Property)
	{
		Declared.Add(Property->GetName());
	}
	return TestEqual(TEXT("the struct declares its members in the order of the legacy FDNAConfig"),
		FString::Join(Declared, TEXT(", ")), FString(TEXT("XAxis, YAxis, ZAxis, XRotation, YRotation, ZRotation, RotationSequence, FaceWinding")));
}

// The coordinate system widget stages its choices: a choice, made in a combo, changes nothing of the host; Apply
// is enabled only for pending changes whose axes use three different dimensions, and says why not in its tooltip
// and, while choices are pending, on the line under the rows; Apply hands the host every member in one call;
// the reset arrow hands it the reset system and discards the choices; a host changed elsewhere is taken up at
// the next tick and the choices dropped; a host that cannot be edited has its combos disabled and no button; a
// member the host's objects disagree on shows "Multiple Values", refuses Apply until chosen and is pending
// once it is.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CoordinateSystemWidgetStagesChoices,
	"RigLogic5.DNA3.CoordinateSystem.TheWidgetStagesChoicesUntilApply",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CoordinateSystemWidgetStagesChoices::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::CoordinateSystemTests;

	if (!FSlateApplication::IsInitialized())
	{
		AddWarning(TEXT("skipped: this run has no Slate application, so no widget can be built"));
		return true;
	}
	using FCombo = SComboBox<TSharedPtr<uint8>>;
	const FDNA3CoordinateSystem Engine;
	FDNA3CoordinateSystemHeld Host;
	bool bEditable = true;
	int32 NumApplied = 0;
	const TSharedRef<SDNA3CoordinateSystem> Widget = SNew(SDNA3CoordinateSystem)
		.System_Lambda([&Host]() { return Host; })
		.IsEditable_Lambda([&bEditable]() { return bEditable; })
		.OnApply_Lambda([&Host, &NumApplied](const FDNA3CoordinateSystem& Applied)
		{
			Host.System = Applied;
			Host.MultipleValues = 0;
			++NumApplied;
		})
		.ResetSystem(Engine);
	Widget->SlatePrepass(1.0f);

	const TArray<TSharedRef<FCombo>> Combos = Tagged<FCombo>(Widget, SDNA3CoordinateSystem::ComboTag);
	const TArray<TSharedRef<SButton>> Applies = Tagged<SButton>(Widget, SDNA3CoordinateSystem::ApplyTag);
	const TArray<TSharedRef<SButton>> Resets = Tagged<SButton>(Widget, SDNA3CoordinateSystem::ResetTag);
	const TArray<TSharedRef<STextBlock>> Lines = Tagged<STextBlock>(Widget, SDNA3CoordinateSystem::RefusalTag);
	const TArray<TSharedRef<SEditableTextBox>> Sequences = Tagged<SEditableTextBox>(Widget, SDNA3CoordinateSystem::RotationSequenceTag);
	if (!TestEqual(TEXT("a combo per member"), Combos.Num(), SDNA3CoordinateSystem::NumMembers) || !TestEqual(TEXT("one Apply button"), Applies.Num(), 1) ||
		!TestEqual(TEXT("one reset arrow"), Resets.Num(), 1) || !TestEqual(TEXT("one line under the rows"), Lines.Num(), 1) ||
		!TestEqual(TEXT("one sequence field"), Sequences.Num(), 1))
	{
		return false;
	}
	const TSharedRef<SButton>& Apply = Applies[0];
	const TSharedRef<SButton>& Reset = Resets[0];
	const FString Rule = TEXT("Each axis must use a different spatial dimension (Left/Right, Up/Down, Front/Back).");
	// A widget reads the state the last layout pass gave it.
	const auto Choose = [&Widget](EDNA3CoordinateSystemMember Member, uint8 Value)
	{
		Widget->Choose(Member, Value);
		Widget->SlatePrepass(1.0f);
	};
	const auto Click = [&Widget](const TSharedRef<SButton>& Button)
	{
		Button->SimulateClick();
		Widget->SlatePrepass(1.0f);
	};

	// Each member is the struct's member of its name, alone: a value no default holds, set through the member.
	struct FNamed
	{
		EDNA3CoordinateSystemMember Member;
		const TCHAR* Name;
		uint8 Value;
		FDNA3CoordinateSystem Expected;
	};
	FNamed Named[] = {
		{EDNA3CoordinateSystemMember::XAxis, TEXT("XAxis"), static_cast<uint8>(EDNA3AxisDirection::Back), Engine},
		{EDNA3CoordinateSystemMember::YAxis, TEXT("YAxis"), static_cast<uint8>(EDNA3AxisDirection::Back), Engine},
		{EDNA3CoordinateSystemMember::ZAxis, TEXT("ZAxis"), static_cast<uint8>(EDNA3AxisDirection::Back), Engine},
		{EDNA3CoordinateSystemMember::XRotation, TEXT("XRotation"), static_cast<uint8>(EDNA3RotationDirection::Positive), Engine},
		{EDNA3CoordinateSystemMember::YRotation, TEXT("YRotation"), static_cast<uint8>(EDNA3RotationDirection::Positive), Engine},
		{EDNA3CoordinateSystemMember::ZRotation, TEXT("ZRotation"), static_cast<uint8>(EDNA3RotationDirection::Negative), Engine},
		{EDNA3CoordinateSystemMember::FaceWinding, TEXT("FaceWinding"), static_cast<uint8>(EDNA3FaceWinding::CounterClockwise), Engine},
	};
	Named[0].Expected.XAxis = EDNA3AxisDirection::Back;
	Named[1].Expected.YAxis = EDNA3AxisDirection::Back;
	Named[2].Expected.ZAxis = EDNA3AxisDirection::Back;
	Named[3].Expected.XRotation = EDNA3RotationDirection::Positive;
	Named[4].Expected.YRotation = EDNA3RotationDirection::Positive;
	Named[5].Expected.ZRotation = EDNA3RotationDirection::Negative;
	Named[6].Expected.FaceWinding = EDNA3FaceWinding::CounterClockwise;
	TestEqual(TEXT("the members named are the members there are"), static_cast<int32>(UE_ARRAY_COUNT(Named)), SDNA3CoordinateSystem::NumMembers);
	for (const FNamed& Member : Named)
	{
		FDNA3CoordinateSystem Set = Engine;
		SDNA3CoordinateSystem::SetMember(&Set, Member.Member, Member.Value);
		TestTrue(*FString::Printf(TEXT("member %s is the struct's member of that name, set alone"), Member.Name), Set == Member.Expected && !(Set == Engine));
		TestEqual(*FString::Printf(TEXT("member %s reads back"), Member.Name), SDNA3CoordinateSystem::GetMember(Set, Member.Member), Member.Value);
		TestEqual(*FString::Printf(TEXT("member %s bears the property's name"), Member.Name), SDNA3CoordinateSystem::GetMemberName(Member.Member), FName(Member.Name));
	}

	TestTrue(TEXT("the choices start as the host's system"), Widget->GetStaged() == Engine && !Widget->HasPendingChanges());
	Choose(EDNA3CoordinateSystemMember::XAxis, static_cast<uint8>(EDNA3AxisDirection::Back) + 1);
	TestTrue(TEXT("a value that is no enumerator of the member is no choice"), Widget->GetStaged() == Engine && !Widget->HasPendingChanges());
	bool bCombosShowTheStaged = true;
	for (int32 Member = 0; Member < SDNA3CoordinateSystem::NumMembers; ++Member)
	{
		const TSharedPtr<uint8> Selected = Combos[Member]->GetSelectedItem();
		bCombosShowTheStaged = bCombosShowTheStaged && Selected.IsValid() && *Selected == SDNA3CoordinateSystem::GetMember(Engine, static_cast<EDNA3CoordinateSystemMember>(Member));
	}
	TestTrue(TEXT("each combo, in the members' order, has its member's choice selected"), bCombosShowTheStaged);
	TestEqual(TEXT("and shows it by name"), FirstText(Combos[static_cast<int32>(EDNA3CoordinateSystemMember::YAxis)]), FString(TEXT("Front")));
	TestFalse(TEXT("Apply starts disabled"), Apply->IsEnabled());
	TestEqual(TEXT("saying nothing is pending"), Widget->GetApplyToolTip().ToString(), FString(TEXT("No pending changes")));
	TestTrue(TEXT("no reset is offered for the reset system itself"), Reset->GetVisibility() == EVisibility::Hidden);
	TestTrue(TEXT("a host that validates nothing shows no sequence"), Sequences[0]->GetVisibility() == EVisibility::Collapsed);

	// A choice made in the combo itself. The engine's Z is up: Y down shares its dimension.
	Combos[static_cast<int32>(EDNA3CoordinateSystemMember::YAxis)]->SetSelectedItem(MakeShared<uint8>(static_cast<uint8>(EDNA3AxisDirection::Down)));
	Widget->SlatePrepass(1.0f);
	TestTrue(TEXT("a choice in a combo is a choice of its member"), Widget->GetStaged().YAxis == EDNA3AxisDirection::Down && Widget->GetStaged().ZAxis == EDNA3AxisDirection::Up);
	TestTrue(TEXT("a choice changes nothing of the host"), Host.System == Engine && NumApplied == 0);
	TestTrue(TEXT("and is pending"), Widget->HasPendingChanges());
	TestFalse(TEXT("two axes along one dimension cannot be applied"), Widget->CanApply() || Apply->IsEnabled());
	TestEqual(TEXT("the tooltip gives the rule"), Widget->GetApplyToolTip().ToString(), Rule);
	TestEqual(TEXT("and so does the line under the rows"), Lines[0]->GetText().ToString(), Rule);
	TestTrue(TEXT("which shows while such choices are pending"), Lines[0]->GetVisibility() == EVisibility::Visible);
	Click(Apply);
	TestTrue(TEXT("a click on the disabled Apply changes nothing"), Host.System == Engine && NumApplied == 0);

	Choose(EDNA3CoordinateSystemMember::ZAxis, static_cast<uint8>(EDNA3AxisDirection::Front));
	Choose(EDNA3CoordinateSystemMember::XRotation, static_cast<uint8>(EDNA3RotationDirection::Positive));
	Choose(EDNA3CoordinateSystemMember::FaceWinding, static_cast<uint8>(EDNA3FaceWinding::CounterClockwise));
	FDNA3CoordinateSystem Chosen = Engine;
	Chosen.YAxis = EDNA3AxisDirection::Down;
	Chosen.ZAxis = EDNA3AxisDirection::Front;
	Chosen.XRotation = EDNA3RotationDirection::Positive;
	Chosen.FaceWinding = EDNA3FaceWinding::CounterClockwise;
	TestTrue(TEXT("choices over three dimensions may be applied"), Widget->CanApply() && Apply->IsEnabled() && Widget->GetRefusal().IsEmpty());
	TestEqual(TEXT("and the tooltip says so"), Widget->GetApplyToolTip().ToString(), FString(TEXT("Apply coordinate system changes")));
	TestTrue(TEXT("the line under the rows is gone"), Lines[0]->GetVisibility() == EVisibility::Collapsed);
	TestTrue(TEXT("still nothing of the host has changed"), Host.System == Engine && NumApplied == 0);
	TestTrue(TEXT("a reset is offered over pending changes"), Reset->GetVisibility() == EVisibility::Visible);

	Click(Apply);
	TestEqual(TEXT("Apply hands the host one change"), NumApplied, 1);
	TestTrue(TEXT("of every member chosen"), Host.System == Chosen);
	TestTrue(TEXT("after which nothing is pending"), !Widget->HasPendingChanges() && !Apply->IsEnabled());

	Choose(EDNA3CoordinateSystemMember::XAxis, static_cast<uint8>(EDNA3AxisDirection::Right));
	Click(Reset);
	TestEqual(TEXT("the reset arrow hands the host one change"), NumApplied, 2);
	TestTrue(TEXT("the reset system"), Host.System == Engine);
	TestTrue(TEXT("and discards the choices"), Widget->GetStaged() == Engine && !Widget->HasPendingChanges());

	Choose(EDNA3CoordinateSystemMember::XAxis, static_cast<uint8>(EDNA3AxisDirection::Right));
	Click(Reset);
	TestEqual(TEXT("over a host already holding the reset system it discards the choices alone"), NumApplied, 2);
	TestTrue(TEXT("leaving none"), Widget->GetStaged() == Engine && !Widget->HasPendingChanges());

	// The host changes under pending changes, as an undo changes it: nothing notifies the widget.
	Choose(EDNA3CoordinateSystemMember::XAxis, static_cast<uint8>(EDNA3AxisDirection::Right));
	Host.System = Chosen;
	TestTrue(TEXT("choices stand until the next tick"), Widget->GetStaged().XAxis == EDNA3AxisDirection::Right);
	Frame(&Widget.Get());
	TestTrue(TEXT("at which a host changed elsewhere is taken up and the choices dropped"), Widget->GetStaged() == Chosen && !Widget->HasPendingChanges());
	Choose(EDNA3CoordinateSystemMember::XAxis, static_cast<uint8>(EDNA3AxisDirection::Right));
	Frame(&Widget.Get());
	TestTrue(TEXT("a tick over an unchanged host leaves the choices"), Widget->GetStaged().XAxis == EDNA3AxisDirection::Right && Widget->HasPendingChanges());
	Widget->DiscardStaged();

	bEditable = false;
	Choose(EDNA3CoordinateSystemMember::XAxis, static_cast<uint8>(EDNA3AxisDirection::Right));
	TestTrue(TEXT("a host that cannot be edited takes no choice"), Widget->GetStaged() == Chosen && !Widget->HasPendingChanges());
	TestTrue(TEXT("shows no Apply"), Apply->GetVisibility() == EVisibility::Collapsed);
	TestTrue(TEXT("and no reset"), Reset->GetVisibility() == EVisibility::Collapsed);
	TestFalse(TEXT("and has its combos disabled"), Combos[0]->IsEnabled() || Combos[SDNA3CoordinateSystem::NumMembers - 1]->IsEnabled());
	bEditable = true;

	// The host's objects disagree on Y.
	const int32 Y = static_cast<int32>(EDNA3CoordinateSystemMember::YAxis);
	Host.System = Engine;
	Host.MultipleValues = FDNA3CoordinateSystemHeld::BitOf(EDNA3CoordinateSystemMember::YAxis);
	Frame(&Widget.Get());
	TestTrue(TEXT("a member the host's objects disagree on is no pending choice"), !Widget->HasPendingChanges());
	TestEqual(TEXT("its combo says so"), FirstText(Combos[Y]), FString(TEXT("Multiple Values")));
	TestFalse(TEXT("and has nothing selected"), Combos[Y]->GetSelectedItem().IsValid());
	TestFalse(TEXT("it refuses Apply until chosen"), Widget->GetRefusal().IsEmpty() || Widget->CanApply());
	Choose(EDNA3CoordinateSystemMember::XRotation, static_cast<uint8>(EDNA3RotationDirection::Positive));
	TestFalse(TEXT("whatever else is chosen"), Widget->CanApply());
	Choose(EDNA3CoordinateSystemMember::YAxis, static_cast<uint8>(EDNA3AxisDirection::Front));
	TestTrue(TEXT("chosen, it is pending though it is the value the system held"), Widget->HasPendingChanges() && Widget->CanApply());
	TestEqual(TEXT("and its combo shows the choice"), FirstText(Combos[Y]), FString(TEXT("Front")));
	Click(Apply);
	FDNA3CoordinateSystem Agreed = Engine;
	Agreed.XRotation = EDNA3RotationDirection::Positive;
	TestEqual(TEXT("and Apply hands the host one change"), NumApplied, 3);
	TestTrue(TEXT("of every member"), Host.System == Agreed && Host.MultipleValues == 0);
	return true;
}

// A host that gives a verdict rules the widget: a system the widget's own rule accepts cannot be applied where
// the host refuses it, and the reason shown is the host's; where the axes also break the rule, the rule is said
// beside the host's reason, and it holds alone where the host has nothing against them; the sequence field
// shows the host's sequence for the choices, and Revalidate asks again when what the host validates against has
// changed.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CoordinateSystemWidgetFollowsTheHostsVerdict,
	"RigLogic5.DNA3.CoordinateSystem.TheHostsVerdictRulesTheWidget",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CoordinateSystemWidgetFollowsTheHostsVerdict::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::CoordinateSystemTests;

	if (!FSlateApplication::IsInitialized())
	{
		AddWarning(TEXT("skipped: this run has no Slate application, so no widget can be built"));
		return true;
	}
	// The host refuses a system that turns positively about X, and whatever it is asked to refuse.
	enum class EHost : uint8
	{
		RefusesAxesOverOneDimension,
		AcceptsAnyAxes,
		RefusesAll,
	};
	const FString Rule = TEXT("Each axis must use a different spatial dimension (Left/Right, Up/Down, Front/Back).");
	FDNA3CoordinateSystemHeld Host;
	EHost Validating = EHost::RefusesAxesOverOneDimension;
	int32 NumValidated = 0;
	const TSharedRef<SDNA3CoordinateSystem> Widget = SNew(SDNA3CoordinateSystem)
		.System_Lambda([&Host]() { return Host; })
		.OnApply_Lambda([&Host](const FDNA3CoordinateSystem& Applied) { Host.System = Applied; })
		.OnValidate_Lambda([&Validating, &NumValidated](const FDNA3CoordinateSystem& Validated)
		{
			++NumValidated;
			FDNA3CoordinateSystemVerdict Verdict;
			if (Validating == EHost::RefusesAll || Validated.XRotation == EDNA3RotationDirection::Positive ||
				(Validating == EHost::RefusesAxesOverOneDimension && !SDNA3CoordinateSystem::SpansThreeDimensions(Validated)))
			{
				Verdict.Refusal = FText::FromString(TEXT("the host refuses"));
			}
			else
			{
				Verdict.RotationSequence = FText::FromString(Validated.YAxis == EDNA3AxisDirection::Front ? TEXT("first") : TEXT("second"));
			}
			return Verdict;
		});
	Widget->SlatePrepass(1.0f);
	const TArray<TSharedRef<SButton>> Applies = Tagged<SButton>(Widget, SDNA3CoordinateSystem::ApplyTag);
	const TArray<TSharedRef<SButton>> Resets = Tagged<SButton>(Widget, SDNA3CoordinateSystem::ResetTag);
	const TArray<TSharedRef<SEditableTextBox>> Sequences = Tagged<SEditableTextBox>(Widget, SDNA3CoordinateSystem::RotationSequenceTag);
	if (!TestEqual(TEXT("one Apply button"), Applies.Num(), 1) || !TestEqual(TEXT("one reset arrow"), Resets.Num(), 1) || !TestEqual(TEXT("one sequence field"), Sequences.Num(), 1))
	{
		return false;
	}
	const auto Choose = [&Widget](EDNA3CoordinateSystemMember Member, uint8 Value)
	{
		Widget->Choose(Member, Value);
		Widget->SlatePrepass(1.0f);
	};
	TestTrue(TEXT("a host that names no reset system gets no reset arrow"), Resets[0]->GetVisibility() == EVisibility::Collapsed);
	TestTrue(TEXT("a host that validates shows a sequence field"), Sequences[0]->GetVisibility() == EVisibility::Visible);
	TestEqual(TEXT("with the host's sequence for its own system"), Sequences[0]->GetText().ToString(), FString(TEXT("first")));

	Choose(EDNA3CoordinateSystemMember::XRotation, static_cast<uint8>(EDNA3RotationDirection::Positive));
	TestTrue(TEXT("the widget's own rule accepts the choices"), SDNA3CoordinateSystem::SpansThreeDimensions(Widget->GetStaged()));
	TestFalse(TEXT("and the host's refusal rules"), Widget->CanApply() || Applies[0]->IsEnabled());
	TestEqual(TEXT("the reason shown is the host's alone"), Widget->GetRefusal().ToString(), FString(TEXT("the host refuses")));
	TestEqual(TEXT("in the tooltip too"), Widget->GetApplyToolTip().ToString(), FString(TEXT("the host refuses")));
	TestTrue(TEXT("and no sequence is shown"), Sequences[0]->GetText().IsEmpty());

	Choose(EDNA3CoordinateSystemMember::XRotation, static_cast<uint8>(EDNA3RotationDirection::Negative));
	Choose(EDNA3CoordinateSystemMember::YAxis, static_cast<uint8>(EDNA3AxisDirection::Down));
	TestEqual(TEXT("where the axes break the rule too, it is said beside the host's reason"), Widget->GetRefusal().ToString(), FString(TEXT("the host refuses. ")) + Rule);
	Validating = EHost::AcceptsAnyAxes;
	Widget->Revalidate();
	TestEqual(TEXT("and it holds alone where the host has nothing against the axes"), Widget->GetRefusal().ToString(), Rule);
	TestFalse(TEXT("so such choices cannot be applied"), Widget->CanApply());
	Validating = EHost::RefusesAxesOverOneDimension;

	Choose(EDNA3CoordinateSystemMember::ZAxis, static_cast<uint8>(EDNA3AxisDirection::Front));
	TestTrue(TEXT("choices the host accepts may be applied"), Widget->CanApply());
	TestEqual(TEXT("and the sequence field shows the host's sequence for them"), Sequences[0]->GetText().ToString(), FString(TEXT("second")));

	const int32 NumValidatedBefore = NumValidated;
	Validating = EHost::RefusesAll;
	TestTrue(TEXT("the verdict is the last one asked"), Widget->CanApply());
	Widget->Revalidate();
	TestEqual(TEXT("until Revalidate asks once more"), NumValidated, NumValidatedBefore + 1);
	TestFalse(TEXT("and that verdict rules"), Widget->CanApply());
	return true;
}

// A details view shows a coordinate system property as one row holding the widget. Over an editable property
// Apply writes every member of every selected object as one change each, in one transaction that an undo takes
// back whole, the widget taking the undone value up; a change made elsewhere discards the choices; objects that
// disagree on a member show it undetermined until a choice; the row's reset arrow shows while the property differs
// from its default or choices are pending, and resets both; over a property that cannot be edited - an asset's
// import provenance - the row has no Apply and its combos are disabled.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CoordinateSystemDetailsRowAppliesInOneChange,
	"RigLogic5.DNA3.CoordinateSystem.ADetailsRowAppliesEveryMemberInOneChange",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CoordinateSystemDetailsRowAppliesInOneChange::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::CoordinateSystemTests;

	if (!FSlateApplication::IsInitialized() || GEditor == nullptr || GEditor->Trans == nullptr)
	{
		AddWarning(TEXT("skipped: this run has no Slate application or no transaction buffer, so no details row can be driven"));
		return true;
	}
	// The test applies, undoes and counts transactions: a person's undo history is not its to use.
	if (!FApp::IsUnattended())
	{
		AddWarning(TEXT("skipped: an attended run's undo history is left alone; the test runs unattended"));
		return true;
	}
	GEditor->ResetTransaction(FText::FromString(TEXT("RigLogic5 coordinate system test")));
	const FDNA3CoordinateSystem Engine;
	UDNA3ImportOptions* First = NewObject<UDNA3ImportOptions>(GetTransientPackage(), NAME_None, RF_Transactional);
	UDNA3ImportOptions* Second = NewObject<UDNA3ImportOptions>(GetTransientPackage(), NAME_None, RF_Transactional);
	TMap<const UObject*, int32> NumChanges;
	const FDelegateHandle Changes = FCoreUObjectDelegates::OnObjectPropertyChanged.AddLambda([&NumChanges] AUTORTFM_ENABLE (UObject* Object, FPropertyChangedEvent&)
	{
		++NumChanges.FindOrAdd(Object);
	});

	{
		const FDetailsRow Row = MakeDetailsRow({First});
		if (TestTrue(TEXT("the options' coordinate system is one row holding the widget"), Row.Widget.IsValid() && Row.Handle.IsValid()))
		{
			const TArray<TSharedRef<SButton>> Applies = Tagged<SButton>(Row.Value.ToSharedRef(), SDNA3CoordinateSystem::ApplyTag);
			TestTrue(TEXT("with an Apply button, for a property that can be edited"), Applies.Num() == 1 && Applies[0]->GetVisibility() == EVisibility::Visible);
			TestTrue(TEXT("its choices start as the property"), Row.Widget->GetStaged() == First->CoordinateSystem && !Row.Widget->HasPendingChanges());

			ChooseAll(Row.Widget.Get(), CompatibleSystem());
			TestTrue(TEXT("choices change nothing of the object"), First->CoordinateSystem == Engine && NumChanges.FindRef(First) == 0);
			const int32 NumTransactions = GEditor->Trans->GetQueueLength();
			if (Applies.Num() == 1)
			{
				Applies[0]->SimulateClick();
			}
			TestTrue(TEXT("Apply writes every member"), First->CoordinateSystem == CompatibleSystem());
			TestEqual(TEXT("as one change of the object"), NumChanges.FindRef(First), 1);
			TestFalse(TEXT("after which nothing is pending"), Row.Widget->HasPendingChanges());
			if (TestEqual(TEXT("in one transaction"), GEditor->Trans->GetQueueLength(), NumTransactions + 1))
			{
				TestEqual(TEXT("named for it"), GEditor->Trans->GetTransaction(NumTransactions)->GetTitle().ToString(), FString(TEXT("Set Coordinate System")));
				TestTrue(TEXT("which an undo takes back whole"), GEditor->UndoTransaction() && First->CoordinateSystem == Engine);
				TestTrue(TEXT("the widget still holding what it applied until the next tick"), Row.Widget->GetStaged() == CompatibleSystem());
				Frame(Row.Widget.Get());
				TestTrue(TEXT("at which it takes the undone value up, nothing pending"), Row.Widget->GetStaged() == Engine && !Row.Widget->HasPendingChanges());
			}

			// A change made through another handle of the property.
			Row.Widget->Choose(EDNA3CoordinateSystemMember::XAxis, static_cast<uint8>(EDNA3AxisDirection::Right));
			const TSharedPtr<IPropertyHandle> Winding = Row.Handle->GetChildHandle(SDNA3CoordinateSystem::GetMemberName(EDNA3CoordinateSystemMember::FaceWinding));
			if (TestTrue(TEXT("the property has a handle for a member"), Winding.IsValid()))
			{
				Winding->SetValue(static_cast<uint8>(EDNA3FaceWinding::CounterClockwise));
				Frame(Row.Widget.Get());
				TestTrue(TEXT("a change made elsewhere discards the choices and is taken up"), !Row.Widget->HasPendingChanges() && Row.Widget->GetStaged() == First->CoordinateSystem);
				TestTrue(TEXT("the object holding that change"), First->CoordinateSystem.FaceWinding == EDNA3FaceWinding::CounterClockwise && First->CoordinateSystem.XAxis == EDNA3AxisDirection::Left);
			}
		}
	}

	First->CoordinateSystem = Engine;
	Second->CoordinateSystem = Engine;
	Second->CoordinateSystem.YAxis = EDNA3AxisDirection::Back;
	NumChanges.Reset();
	{
		const FDetailsRow Row = MakeDetailsRow({First, Second});
		if (TestTrue(TEXT("two objects share one row"), Row.Widget.IsValid()))
		{
			TestTrue(TEXT("a member they disagree on is no pending choice and refuses Apply"), !Row.Widget->HasPendingChanges() && !Row.Widget->GetRefusal().IsEmpty());
			Row.Widget->Choose(EDNA3CoordinateSystemMember::YAxis, static_cast<uint8>(EDNA3AxisDirection::Front));
			TestTrue(TEXT("chosen, it may be applied"), Row.Widget->CanApply());
			const TArray<TSharedRef<SButton>> Applies = Tagged<SButton>(Row.Value.ToSharedRef(), SDNA3CoordinateSystem::ApplyTag);
			const int32 NumTransactions = GEditor->Trans->GetQueueLength();
			if (Applies.Num() == 1)
			{
				Applies[0]->SimulateClick();
			}
			TestTrue(TEXT("Apply writes the choices to both objects"), First->CoordinateSystem == Engine && Second->CoordinateSystem == Engine);
			TestTrue(TEXT("as one change of each"), NumChanges.FindRef(First) == 1 && NumChanges.FindRef(Second) == 1);
			TestEqual(TEXT("in one transaction"), GEditor->Trans->GetQueueLength(), NumTransactions + 1);
		}
	}

	// The row's reset arrow, through the customization itself: the row generator hands out no row's arrow.
	// Its handler is run as it stands: the engine defers a click on the arrow to its next tick.
	NumChanges.Reset();
	{
		const FDetailsRow Row = MakeDetailsRow({First});
		const TSharedRef<IPropertyTypeCustomization> Customization = FDNA3CoordinateSystemCustomization::MakeInstance();
		FDetailWidgetRow Header;
		FNoCustomizationUtils Utils;
		if (TestTrue(TEXT("the options' coordinate system has a handle"), Row.Handle.IsValid()))
		{
			Customization->CustomizeHeader(Row.Handle.ToSharedRef(), Header, Utils);
			Header.ValueContent().Widget->SlatePrepass(1.0f);
			const TArray<TSharedRef<SDNA3CoordinateSystem>> Widgets = Tagged<SDNA3CoordinateSystem>(Header.ValueContent().Widget, SDNA3CoordinateSystem::WidgetTag);
			if (TestTrue(TEXT("the customization's row holds the widget and overrides the reset arrow"), Widgets.Num() == 1 && Header.CustomResetToDefault.IsSet()))
			{
				const TArray<TSharedRef<SEditableTextBox>> Sequences = Tagged<SEditableTextBox>(Header.ValueContent().Widget, SDNA3CoordinateSystem::RotationSequenceTag);
				if (TestEqual(TEXT("the widget holds one rotation sequence field"), Sequences.Num(), 1))
				{
					TestTrue(TEXT("a property that can be edited is a request and states no rotation sequence"), Sequences[0]->GetText().IsEmpty());
				}
				const FResetToDefaultOverride& Arrow = Header.CustomResetToDefault.GetValue();
				TestFalse(TEXT("no reset arrow over the default with nothing pending"), Arrow.IsResetToDefaultVisible(Row.Handle));
				Widgets[0]->Choose(EDNA3CoordinateSystemMember::XAxis, static_cast<uint8>(EDNA3AxisDirection::Right));
				TestTrue(TEXT("the arrow shows over pending changes alone"), Arrow.IsResetToDefaultVisible(Row.Handle));
				Arrow.GetPropertyResetToDefaultDelegate().Execute(Row.Handle);
				TestTrue(TEXT("and discards them, the property unchanged"), !Widgets[0]->HasPendingChanges() && First->CoordinateSystem == Engine && NumChanges.FindRef(First) == 0);

				const TArray<TSharedRef<SButton>> Applies = Tagged<SButton>(Header.ValueContent().Widget, SDNA3CoordinateSystem::ApplyTag);
				ChooseAll(&Widgets[0].Get(), CompatibleSystem());
				if (Applies.Num() == 1)
				{
					Applies[0]->SimulateClick();
				}
				NumChanges.Reset();
				TestTrue(TEXT("the arrow shows over a property that differs from its default"), First->CoordinateSystem == CompatibleSystem() && Arrow.IsResetToDefaultVisible(Row.Handle));
				Widgets[0]->Choose(EDNA3CoordinateSystemMember::XAxis, static_cast<uint8>(EDNA3AxisDirection::Right));
				Arrow.GetPropertyResetToDefaultDelegate().Execute(Row.Handle);
				TestTrue(TEXT("and resets it"), First->CoordinateSystem == Engine);
				TestEqual(TEXT("as one change of the object"), NumChanges.FindRef(First), 1);
				TestTrue(TEXT("the choices discarded with it"), Widgets[0]->GetStaged() == Engine && !Widgets[0]->HasPendingChanges());
			}
		}
	}
	FCoreUObjectDelegates::OnObjectPropertyChanged.Remove(Changes);

	UPackage* Package = CreatePackage(TEXT("/Temp/RigLogic5Tests/SystemDetails"));
	Package->SetFlags(RF_Transient);
	UDNA3Asset* Asset = NewObject<UDNA3Asset>(Package, TEXT("SystemDetails"), RF_Public | RF_Standalone | RF_Transient);
	UDNA3ImportOptions* Stored = NewObject<UDNA3ImportOptions>(GetTransientPackage());
	Stored->CoordinateSystem = CompatibleSystem();
	if (TestTrue(TEXT("the authored legacy DNA converts into an asset"), UDNA3AssetFactory::ImportSource(FDNA3LegacyDNAConverter().ConvertSource(TEXT("authored"), AuthorLegacyDNA(*this)), *Stored, Asset)))
	{
		const FDetailsRow Row = MakeDetailsRow({Asset});
		if (TestTrue(TEXT("an asset's provenance shows its coordinate system as one row holding the widget"), Row.Widget.IsValid()))
		{
			TestTrue(TEXT("showing the system the import stored the image in"), Row.Widget->GetStaged() == CompatibleSystem());
			const TSharedRef<SWidget> Value = Row.Value.ToSharedRef();
			const TArray<TSharedRef<SButton>> Applies = Tagged<SButton>(Value, SDNA3CoordinateSystem::ApplyTag);
			const TArray<TSharedRef<SWidget>> Combos = Tagged<SWidget>(Value, SDNA3CoordinateSystem::ComboTag);
			TestTrue(TEXT("with no Apply, for a property that cannot be edited"), Applies.Num() == 1 && Applies[0]->GetVisibility() == EVisibility::Collapsed);
			TestTrue(TEXT("its combos disabled"), Combos.Num() == SDNA3CoordinateSystem::NumMembers && !Combos[0]->IsEnabled() && !Combos[SDNA3CoordinateSystem::NumMembers - 1]->IsEnabled());
			Row.Widget->Choose(EDNA3CoordinateSystemMember::XAxis, static_cast<uint8>(EDNA3AxisDirection::Right));
			TestTrue(TEXT("and no choice taken"), !Row.Widget->HasPendingChanges() && Asset->AssetImportData != nullptr && Asset->AssetImportData->CoordinateSystem == CompatibleSystem());
			const TArray<TSharedRef<SEditableTextBox>> Sequences = Tagged<SEditableTextBox>(Value, SDNA3CoordinateSystem::RotationSequenceTag);
			TestTrue(TEXT("its rotation sequence shown: the one the import recorded"), Sequences.Num() == 1 && Sequences[0]->GetVisibility() == EVisibility::Visible && Asset->AssetImportData != nullptr &&
				Sequences[0]->GetText().ToString() == UEnum::GetDisplayValueAsText(Asset->AssetImportData->CoordinateSystem.RotationSequence).ToString());

			const TSharedRef<IPropertyTypeCustomization> Customization = FDNA3CoordinateSystemCustomization::MakeInstance();
			FDetailWidgetRow Header;
			FNoCustomizationUtils Utils;
			Customization->CustomizeHeader(Row.Handle.ToSharedRef(), Header, Utils);
			TestTrue(TEXT("and no reset arrow, though the system is not the default one"), Header.CustomResetToDefault.IsSet() && !Header.CustomResetToDefault.GetValue().IsResetToDefaultVisible(Row.Handle));
		}
		// No computation gives a sequence the import did not record: the field reads the member.
		if (Asset->AssetImportData != nullptr)
		{
			Asset->AssetImportData->CoordinateSystem.RotationSequence = Asset->AssetImportData->CoordinateSystem.RotationSequence == EDNA3RotationSequence::ZYX ? EDNA3RotationSequence::YXZ : EDNA3RotationSequence::ZYX;
			const EDNA3RotationSequence Written = Asset->AssetImportData->CoordinateSystem.RotationSequence;
			const FDetailsRow Rewritten = MakeDetailsRow({Asset});
			const TArray<TSharedRef<SEditableTextBox>> Sequences = Rewritten.Value.IsValid() ? Tagged<SEditableTextBox>(Rewritten.Value.ToSharedRef(), SDNA3CoordinateSystem::RotationSequenceTag) : TArray<TSharedRef<SEditableTextBox>>();
			TestTrue(TEXT("a sequence written into the import data is the one shown"), Sequences.Num() == 1 && Sequences[0]->GetText().ToString() == UEnum::GetDisplayValueAsText(Written).ToString());
		}
	}
	Release(Asset);
	GEditor->ResetTransaction(FText::FromString(TEXT("RigLogic5 coordinate system test")));
	return true;
}

#endif
