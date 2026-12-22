// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "DNA3Asset.h"
#include "DNA3Image.h"
#include "DNA3ImportReport.h"
#include "RL5Configuration.h"
#include "RL5EvaluationOracle.h"
#include "RL5RigInstance.h"
#include "RL5RigLogic.h"
#include "RL5SharedRig.h"
#include "RL5StoredAsset.h"
#include "RL5StreamedImage.h"

#include "CoreMinimal.h"
#include "Containers/ArrayView.h"
#include "Engine/Engine.h"
#include "HAL/FileManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"

#include <dna3algo/Validation.h>
#include <riglogic5/riglogic/Modules.h>

namespace UE::RL5Module::Tests
{
	// The DNA test suite, a directory outside the depot: DNA3 images under dna3/ and, for the images that have
	// them, the standalone library's outputs under rl5expected/, written by Source/RL5ExpectedOutputs.
	static FString SuitePath(const TCHAR* Relative)
	{
		return FPaths::Combine(FPlatformMisc::GetEnvironmentVariable(TEXT("DNA3_TEST_SUITE_DIR")), Relative);
	}

	// False, with the skip warning, on a machine that names no suite: the suite's location is never assumed.
	static bool SuiteNamed(FAutomationTestBase& Test)
	{
		if (FPlatformMisc::GetEnvironmentVariable(TEXT("DNA3_TEST_SUITE_DIR")).IsEmpty())
		{
			Test.AddWarning(TEXT("skipped: DNA3_TEST_SUITE_DIR is not set; it names the suite directory"));
			return false;
		}
		return true;
	}

	// Every DNA3 image of the suite, in name order, whichever rigs they are. A machine without the suite
	// reports the test as skipped (a warning), never as passed silently.
	static TArray<FString> SuiteImagePaths(FAutomationTestBase& Test)
	{
		if (!SuiteNamed(Test))
		{
			return TArray<FString>();
		}
		const FString Directory = SuitePath(TEXT("dna3"));
		TArray<FString> Names;
		IFileManager::Get().FindFiles(Names, *FPaths::Combine(Directory, TEXT("*.dna3")), true, false);
		Names.Sort();
		TArray<FString> Paths;
		for (const FString& Name : Names)
		{
			Paths.Add(FPaths::Combine(Directory, Name));
		}
		if (Paths.IsEmpty())
		{
			Test.AddWarning(FString::Printf(TEXT("skipped: %s holds no .dna3 image; DNA3_TEST_SUITE_DIR names the suite directory"), *Directory));
		}
		return Paths;
	}

	// The standalone library's outputs for a suite image, beside the suite and never in the depot.
	static FString ExpectedPath(const FString& ImagePath)
	{
		return SuitePath(*FPaths::Combine(TEXT("rl5expected"), FPaths::GetBaseFilename(ImagePath) + TEXT(".rl5expected")));
	}

	// The image FDNA3Image::Import makes of a suite's file, the one an asset takes. Null with an error for a file the load
	// gates refuse; null with a warning for one the import's other gates refuse, which a suite may hold.
	static TSharedPtr<FDNA3Image> LoadSuiteImage(FAutomationTestBase& Test, const FString& Path)
	{
		TArray<uint8> Bytes;
		if (!Test.TestTrue(*FString::Printf(TEXT("%s reads"), *Path), FFileHelper::LoadFileToArray(Bytes, *Path)))
		{
			return nullptr;
		}
		FDNA3ImportedImage Imported = FDNA3Image::Import(MoveTemp(Bytes));
		if (!Test.TestTrue(*FString::Printf(TEXT("the library loads %s"), *Path), Imported.Report.Refusal != EDNA3ImportRefusal::Load))
		{
			return nullptr;
		}
		if (!Imported.Image.IsValid())
		{
			Test.AddWarning(FString::Printf(TEXT("skipped: %s does not pass the import's gates: %s"), *Path, *Imported.Report.Verdict));
			return nullptr;
		}
		return Imported.Image;
	}

	// The first suite image a rig can be created from.
	static TSharedPtr<FDNA3Image> LoadFirstSuiteImage(FAutomationTestBase& Test)
	{
		for (const FString& Path : SuiteImagePaths(Test))
		{
			const TSharedPtr<FDNA3Image> Image = LoadSuiteImage(Test, Path);
			if (Image.IsValid())
			{
				return Image;
			}
		}
		return nullptr;
	}

	// The frame's inputs, as the generator of the expected outputs feeds them: every raw control, then every
	// joint's rotation delta, which the rig refuses for a joint a module writes.
	static void Feed(FRL5RigInstance& Instance, uint32 Lane, const rl5::ControlList& RawControls, const std::vector<n2io::PersistentId>& Joints, uint32 Frame)
	{
		uint32 Index = 0;
		for (const n2io::PersistentId Control : RawControls)
		{
			Instance.GetLibraryInstance().setControl(Lane, Control, rl5oracle::controlValue(Frame, Index++));
		}
		for (std::size_t JointIndex = 0; JointIndex < Joints.size(); ++JointIndex)
		{
			float XYZW[4] = {};
			rl5oracle::jointRotation(Frame, static_cast<uint32>(JointIndex), XYZW);
			Instance.GetLibraryInstance().setTransform(Lane, Joints[JointIndex], rl5::fquat{XYZW[0], XYZW[1], XYZW[2], XYZW[3]});
		}
	}

	// The same inputs, handed to an instance of the library directly.
	static void FeedLibrary(rl5::RigInstance& Instance, const rl5::ControlList& RawControls, const std::vector<n2io::PersistentId>& Joints, uint32 Frame)
	{
		uint32 Index = 0;
		for (const n2io::PersistentId Control : RawControls)
		{
			Instance.setControl(0u, Control, rl5oracle::controlValue(Frame, Index++));
		}
		for (std::size_t JointIndex = 0; JointIndex < Joints.size(); ++JointIndex)
		{
			float XYZW[4] = {};
			rl5oracle::jointRotation(Frame, static_cast<uint32>(JointIndex), XYZW);
			Instance.setTransform(0u, Joints[JointIndex], rl5::fquat{XYZW[0], XYZW[1], XYZW[2], XYZW[3]});
		}
	}

	// One configuration and LOD of a rig, evaluated through the wrappers and through the library directly in this
	// process over the same inputs: every space holds the same bits after every frame. bOutEvaluated is whether
	// the evaluation changed a value an instance fed the same inputs and never evaluated holds, so a comparison
	// of two instances that computed nothing does not count.
	static bool RunLibraryCase(FAutomationTestBase& Test, const FString& Label, const FDNA3LockedImage& LockedImage, const std::vector<n2io::PersistentId>& Joints, rl5::InstructionSet InstructionSet, uint32 LOD, bool& bOutEvaluated)
	{
		bOutEvaluated = false;
		const FString What = FString::Printf(TEXT("%s, instruction set %d, LOD %u"), *Label, static_cast<int32>(InstructionSet), LOD);

		FRL5Configuration Configuration;
		Configuration.InstructionSet = static_cast<ERL5InstructionSet>(InstructionSet);
		Configuration.FloatingPointType = ERL5FloatingPointType::HalfFloat;
		rl5::Configuration LibraryConfiguration;
		LibraryConfiguration.cpu.instructionSet = InstructionSet;
		LibraryConfiguration.rotationType = rl5::RotationType::Quaternions;
		LibraryConfiguration.cpu.floatingPointType = rl5::FloatingPointType::HalfFloat;

		const TSharedPtr<FRL5RigLogic> Rig = ValueOrNull(FRL5RigLogic::Create(LockedImage, Configuration));
		const pma::ScopedPtr<rl5::Modules> Modules{rl5::Modules::builtins()};
		const pma::ScopedPtr<rl5::RigLogic> LibraryRig{rl5::RigLogic::create(LockedImage.GetDNA(), *Modules, &LibraryConfiguration)};
		if (!Test.TestTrue(*FString::Printf(TEXT("%s: both rigs are created"), *What), Rig.IsValid() && static_cast<bool>(LibraryRig)))
		{
			return false;
		}
		const TUniquePtr<FRL5RigInstance> Instance = FRL5RigInstance::Create(*Rig, 1);
		const TUniquePtr<FRL5RigInstance> InputsOnly = FRL5RigInstance::Create(*Rig, 1);
		const pma::ScopedPtr<rl5::RigInstance> LibraryInstance{rl5::RigInstance::create(*LibraryRig, 1u)};
		if (!Test.TestTrue(*FString::Printf(TEXT("%s: the instances are created"), *What), Instance.IsValid() && InputsOnly.IsValid() && static_cast<bool>(LibraryInstance)))
		{
			return false;
		}
		const bool bLODSet = static_cast<bool>(Instance->GetLibraryInstance().setLOD(0, LOD)) && static_cast<bool>(InputsOnly->GetLibraryInstance().setLOD(0, LOD)) && static_cast<bool>(LibraryInstance->setLOD(0u, LOD));
		if (!Test.TestTrue(*FString::Printf(TEXT("%s: the LOD is set"), *What), bLODSet))
		{
			return false;
		}

		const rl5::ActiveFeatures Active = Rig->GetLibraryRig().configuration().active();
		const rl5::ActiveFeatures LibraryActive = LibraryRig->configuration().active();
		const bool bSameKernels =
			Active.instructionSet == LibraryActive.instructionSet &&
			Active.floatingPointType == LibraryActive.floatingPointType &&
			Active.floatingPointModel == LibraryActive.floatingPointModel;
		if (!Test.TestTrue(*FString::Printf(TEXT("%s: both rigs resolve to the same kernels"), *What), bSameKernels))
		{
			return false;
		}

		const rl5::ControlList RawControls = Rig->GetLibraryRig().controls(rl5::ControlType::Raw);
		for (uint32 Frame = 0; Frame < rl5oracle::kFrameCount; ++Frame)
		{
			Feed(*Instance, 0, RawControls, Joints, Frame);
			Feed(*InputsOnly, 0, RawControls, Joints, Frame);
			FeedLibrary(*LibraryInstance, RawControls, Joints, Frame);
			Rig->Evaluate(*Instance);
			LibraryRig->evaluate(LibraryInstance.get());
			for (const uint8 Space : rl5oracle::kSpaces)
			{
				const TConstArrayView<float> Values = static_cast<const FRL5RigInstance&>(*Instance).GetValues(static_cast<rl5::AddressSpace>(Space));
				const TConstArrayView<float> Fed = static_cast<const FRL5RigInstance&>(*InputsOnly).GetValues(static_cast<rl5::AddressSpace>(Space));
				const rl5::ConstArrayView<float> LibraryValues = static_cast<const rl5::RigInstance&>(*LibraryInstance).values(static_cast<rl5::AddressSpace>(Space));
				if (!Test.TestEqual(*FString::Printf(TEXT("%s, frame %u, space %d: value count"), *What, Frame, Space), static_cast<uint64>(Values.Num()), static_cast<uint64>(LibraryValues.size())))
				{
					return false;
				}
				int32 First = INDEX_NONE;
				int32 Differing = 0;
				for (int32 Index = 0; Index < Values.Num(); ++Index)
				{
					if (FMemory::Memcmp(&Values[Index], &LibraryValues[static_cast<std::size_t>(Index)], sizeof(float)) != 0)
					{
						First = (First == INDEX_NONE) ? Index : First;
						++Differing;
					}
				}
				if (Differing != 0)
				{
					Test.AddError(FString::Printf(TEXT("%s, frame %u, space %d: %d of %d values differ from the library's, the first at %d: %.9g here, %.9g there"),
						*What, Frame, Space, Differing, Values.Num(), First, Values[First], LibraryValues[static_cast<std::size_t>(First)]));
					return false;
				}
				bOutEvaluated |= (Fed.Num() != Values.Num()) || (FMemory::Memcmp(Fed.GetData(), Values.GetData(), Values.Num() * sizeof(float)) != 0);
			}
		}
		return true;
	}

	// The bytes of every space after each of the oracle's frames, one single-lane instance at LOD 0; empty with an
	// error when the instance is refused.
	static TArray<uint8> EvaluatedBytes(FAutomationTestBase& Test, const FRL5RigLogic& Rig, const std::vector<n2io::PersistentId>& Joints)
	{
		TArray<uint8> Bytes;
		const TUniquePtr<FRL5RigInstance> Instance = FRL5RigInstance::Create(Rig, 1);
		if (!Test.TestTrue(TEXT("the instance is created at LOD 0"), Instance.IsValid() && static_cast<bool>(Instance->GetLibraryInstance().setLOD(0, 0))))
		{
			return Bytes;
		}
		const rl5::ControlList RawControls = Rig.GetLibraryRig().controls(rl5::ControlType::Raw);
		for (uint32 Frame = 0; Frame < rl5oracle::kFrameCount; ++Frame)
		{
			Feed(*Instance, 0, RawControls, Joints, Frame);
			Rig.Evaluate(*Instance);
			for (const uint8 Space : rl5oracle::kSpaces)
			{
				const TConstArrayView<float> Values = static_cast<const FRL5RigInstance&>(*Instance).GetValues(static_cast<rl5::AddressSpace>(Space));
				Bytes.Append(reinterpret_cast<const uint8*>(Values.GetData()), Values.Num() * static_cast<int32>(sizeof(float)));
			}
		}
		return Bytes;
	}

	// Reads Count bytes at Offset and advances it; false past the end.
	static bool Read(const TArray<uint8>& File, int64& Offset, void* Out, int64 Count)
	{
		if (Count < 0 || Offset + Count > File.Num())
		{
			return false;
		}
		FMemory::Memcpy(Out, File.GetData() + Offset, Count);
		Offset += Count;
		return true;
	}

	// Advances Offset past one case's frames; false when the file ends inside them.
	static bool SkipFrames(uint32 FrameCount, const TArray<uint8>& Expected, int64& Offset)
	{
		for (uint32 Frame = 0; Frame < FrameCount; ++Frame)
		{
			for (int32 Space = 0; Space < UE_ARRAY_COUNT(rl5oracle::kSpaces); ++Space)
			{
				uint32 Count = 0;
				if (!Read(Expected, Offset, &Count, sizeof(Count)) || Offset + static_cast<int64>(Count) * sizeof(float) > Expected.Num())
				{
					return false;
				}
				Offset += static_cast<int64>(Count) * sizeof(float);
			}
		}
		return true;
	}

	// Evaluates one case through the wrappers and holds every frame's spaces to the expected bytes at Offset.
	// bOutCompared is false for a case this machine resolves to other kernels than the expected outputs', skipped.
	static bool RunExpectedCase(FAutomationTestBase& Test, const FString& Label, const FDNA3LockedImage& LockedImage, const std::vector<n2io::PersistentId>& Joints, const rl5oracle::Case& Case, uint32 FrameCount, const TArray<uint8>& Expected, int64& Offset, bool& bOutCompared)
	{
		bOutCompared = false;
		const FString What = FString::Printf(TEXT("%s, instruction set %d, LOD %u"), *Label, Case.requestedInstructionSet, Case.lod);

		FRL5Configuration Configuration;
		Configuration.InstructionSet = static_cast<ERL5InstructionSet>(Case.requestedInstructionSet);
		Configuration.FloatingPointType = ERL5FloatingPointType::HalfFloat;

		const rl5::Result Verdict = FRL5RigLogic::Validate(LockedImage, Configuration);
		Test.TestTrue(*FString::Printf(TEXT("%s: Validate accepts the rig"), *What), static_cast<bool>(Verdict));
		const TSharedPtr<FRL5RigLogic> Rig = ValueOrNull(FRL5RigLogic::Create(LockedImage, Configuration));
		if (!Test.TestTrue(*FString::Printf(TEXT("%s: the rig is created"), *What), Rig.IsValid()))
		{
			return false;
		}
		const TUniquePtr<FRL5RigInstance> Instance = FRL5RigInstance::Create(*Rig, 1);
		if (!Test.TestTrue(*FString::Printf(TEXT("%s: the instance is created"), *What), Instance.IsValid()))
		{
			return false;
		}
		if (!Test.TestTrue(*FString::Printf(TEXT("%s: the LOD is set"), *What), static_cast<bool>(Instance->GetLibraryInstance().setLOD(0, Case.lod))))
		{
			return false;
		}

		// A request is a ceiling the build and the machine resolve, and another resolution runs other kernels,
		// whose bits differ by design. The scalar kernels resolve alike everywhere, so that case always compares.
		// Default is RL5Lib's one kernel set, the Precise TUs under the editor's Precise flags, held to the standalone Precise bits.
		const rl5::ActiveFeatures Active = Rig->GetLibraryRig().configuration().active();
		const rl5::FloatingPointModel RunModel = Active.floatingPointModel == rl5::FloatingPointModel::Default ? rl5::FloatingPointModel::Precise : Active.floatingPointModel;
		const bool bSameKernels =
			static_cast<uint8>(Active.instructionSet) == Case.resolvedInstructionSet &&
			static_cast<uint8>(Active.floatingPointType) == Case.resolvedFloatingPointType &&
			static_cast<uint8>(RunModel) == Case.resolvedFloatingPointModel;
		if (!bSameKernels)
		{
			const FString Message = FString::Printf(TEXT("%s: resolves here to instruction set %d, floating point type %d, model %d; the expected outputs were generated with %d, %d, %d"),
				*What, static_cast<int32>(Active.instructionSet), static_cast<int32>(Active.floatingPointType), static_cast<int32>(Active.floatingPointModel),
				Case.resolvedInstructionSet, Case.resolvedFloatingPointType, Case.resolvedFloatingPointModel);
			if (Case.requestedInstructionSet == static_cast<uint8>(rl5::InstructionSet::Scalar))
			{
				Test.AddError(Message);
				return false;
			}
			Test.AddWarning(FString(TEXT("skipped: ")) + Message);
			return Test.TestTrue(TEXT("the expected outputs hold the skipped case"), SkipFrames(FrameCount, Expected, Offset));
		}
		bOutCompared = true;

		const rl5::ControlList RawControls = Rig->GetLibraryRig().controls(rl5::ControlType::Raw);
		for (uint32 Frame = 0; Frame < FrameCount; ++Frame)
		{
			Feed(*Instance, 0, RawControls, Joints, Frame);
			Rig->Evaluate(*Instance);
			for (const uint8 Space : rl5oracle::kSpaces)
			{
				const TConstArrayView<float> Values = static_cast<const FRL5RigInstance&>(*Instance).GetValues(static_cast<rl5::AddressSpace>(Space));
				uint32 ExpectedCount = 0;
				if (!Test.TestTrue(TEXT("the expected outputs hold the frame"), Read(Expected, Offset, &ExpectedCount, sizeof(ExpectedCount))))
				{
					return false;
				}
				const int64 ExpectedBytes = static_cast<int64>(ExpectedCount) * sizeof(float);
				if (!Test.TestTrue(TEXT("the expected outputs hold the frame's values"), Offset + ExpectedBytes <= Expected.Num()))
				{
					return false;
				}
				const float* ExpectedValues = reinterpret_cast<const float*>(Expected.GetData() + Offset);
				Offset += ExpectedBytes;
				if (!Test.TestEqual(*FString::Printf(TEXT("%s, frame %u, space %d: value count"), *What, Frame, Space), static_cast<uint32>(Values.Num()), ExpectedCount))
				{
					return false;
				}
				if (FMemory::Memcmp(Values.GetData(), ExpectedValues, ExpectedBytes) != 0)
				{
					int32 First = INDEX_NONE;
					int32 Differing = 0;
					for (int32 Index = 0; Index < Values.Num(); ++Index)
					{
						if (FMemory::Memcmp(&Values[Index], &ExpectedValues[Index], sizeof(float)) != 0)
						{
							First = (First == INDEX_NONE) ? Index : First;
							++Differing;
						}
					}
					Test.AddError(FString::Printf(TEXT("%s, frame %u, space %d: %d of %d values differ from the standalone library's, the first at %d: %.9g here, %.9g expected"),
						*What, Frame, Space, Differing, Values.Num(), First, Values[First], ExpectedValues[First]));
					return false;
				}
			}
		}
		return true;
	}

	// Every case of a suite image's expected outputs, evaluated through the wrappers; the count of cases compared.
	static uint32 RunExpected(FAutomationTestBase& Test, const FString& ImagePath, const FDNA3Image& Image, const TArray<uint8>& Expected)
	{
		const FString Label = FPaths::GetBaseFilename(ImagePath);
		int64 Offset = 0;
		rl5oracle::Header Header = {};
		if (!Test.TestTrue(TEXT("the expected outputs hold a header"), Read(Expected, Offset, &Header, sizeof(Header))))
		{
			return 0;
		}
		if (!Test.TestTrue(TEXT("the expected outputs are of this layout"), Header.magic == rl5oracle::kMagic && Header.version == rl5oracle::kVersion))
		{
			return 0;
		}
		const TConstArrayView<uint8> Bytes = Image.GetBytes();
		const bool bSameImage = Header.imageSize == static_cast<uint64>(Bytes.Num()) && Header.imageHash == rl5oracle::hashBytes(Bytes.GetData(), static_cast<std::size_t>(Bytes.Num()));
		if (!Test.TestTrue(*FString::Printf(TEXT("%s: the suite image is the one the expected outputs were generated from"), *Label), bSameImage))
		{
			return 0;
		}
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedImage = Image.TryLock();
		const std::vector<n2io::PersistentId> Joints = rl5oracle::definedJoints(LockedImage->GetDNA());
		uint32 ComparedCount = 0;
		for (uint32 Index = 0; Index < Header.caseCount; ++Index)
		{
			rl5oracle::Case Case = {};
			if (!Test.TestTrue(TEXT("the expected outputs hold the case"), Read(Expected, Offset, &Case, sizeof(Case))))
			{
				return ComparedCount;
			}
			bool bCompared = false;
			if (!RunExpectedCase(Test, Label, LockedImage, Joints, Case, Header.frameCount, Expected, Offset, bCompared))
			{
				return ComparedCount;
			}
			ComparedCount += bCompared ? 1 : 0;
		}
		Test.TestTrue(*FString::Printf(TEXT("%s: cases were compared"), *Label), ComparedCount > 0);
		Test.TestEqual(TEXT("every expected byte was compared"), Offset, static_cast<int64>(Expected.Num()));
		return ComparedCount;
	}
}

// A rig created and evaluated through the wrappers computes, bit for bit, what a rig the library creates directly
// in this process computes for the same image, configuration and inputs: every suite image, every instruction set
// as a ceiling, the highest and the lowest LOD.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5WrappersEvaluateAsTheLibrary,
	"RigLogic5.RL5.Evaluate.WrappersEvaluateAsTheLibrary",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5WrappersEvaluateAsTheLibrary::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	// Named sets, never Any: each is a ceiling this build and machine resolve.
	const rl5::InstructionSet InstructionSets[] = {rl5::InstructionSet::Scalar, rl5::InstructionSet::SSE, rl5::InstructionSet::AVX, rl5::InstructionSet::AVX512};

	const TArray<FString> Paths = SuiteImagePaths(*this);
	uint32 EvaluatedCount = 0;
	for (const FString& Path : Paths)
	{
		const TSharedPtr<FDNA3Image> Image = LoadSuiteImage(*this, Path);
		if (!Image.IsValid())
		{
			continue;
		}
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedImage = Image->TryLock();
		const TSharedPtr<FRL5RigLogic> DefaultRig = ValueOrNull(FRL5RigLogic::Create(LockedImage, FRL5Configuration()));
		if (!TestTrue(*FString::Printf(TEXT("%s: the rig is created"), *Path), DefaultRig.IsValid()))
		{
			continue;
		}
		const uint32 LowestLOD = DefaultRig->GetLibraryRig().lods().last;
		const FString Label = FPaths::GetBaseFilename(Path);
		const std::vector<n2io::PersistentId> Joints = rl5oracle::definedJoints(LockedImage->GetDNA());
		for (const rl5::InstructionSet InstructionSet : InstructionSets)
		{
			for (uint32 LOD = 0; LOD <= LowestLOD; LOD += FMath::Max(LowestLOD, 1u))
			{
				bool bEvaluated = false;
				RunLibraryCase(*this, Label, LockedImage, Joints, InstructionSet, LOD, bEvaluated);
				EvaluatedCount += bEvaluated ? 1 : 0;
			}
		}
	}
	if (!Paths.IsEmpty())
	{
		TestTrue(TEXT("an evaluation computed outputs"), EvaluatedCount > 0);
	}
	return true;
}

// The plugin's build of the library computes, bit for bit, what the standalone build computed: every suite image
// that has expected outputs beside the suite, in every case this machine resolves to the kernels they were
// generated with. An image without expected outputs is reported as skipped.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5WrappersEvaluateAsTheStandaloneBuild,
	"RigLogic5.RL5.Evaluate.WrappersEvaluateAsTheStandaloneBuild",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5WrappersEvaluateAsTheStandaloneBuild::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	for (const FString& Path : SuiteImagePaths(*this))
	{
		const FString Expected = ExpectedPath(Path);
		if (!FPaths::FileExists(Expected))
		{
			AddWarning(FString::Printf(TEXT("skipped: %s is not present; Source/RL5ExpectedOutputs writes it"), *Expected));
			continue;
		}
		const TSharedPtr<FDNA3Image> Image = LoadSuiteImage(*this, Path);
		TArray<uint8> ExpectedBytes;
		if (Image.IsValid() && TestTrue(*FString::Printf(TEXT("%s reads"), *Expected), FFileHelper::LoadFileToArray(ExpectedBytes, *Expected)))
		{
			RunExpected(*this, Path, *Image, ExpectedBytes);
		}
	}
	return true;
}

// A Configuration the library refuses: Validate names the refusal, Create answers null and logs it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5RefusedConfigurationCreatesNoRig,
	"RigLogic5.RL5.Create.RefusedConfigurationCreatesNoRig",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5RefusedConfigurationCreatesNoRig::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	const TSharedPtr<FDNA3Image> Image = LoadFirstSuiteImage(*this);
	if (!Image.IsValid())
	{
		return true;
	}

	FRL5Configuration Configuration;
	Configuration.TranslationPruningThreshold = -1.0f;
	TestTrue(TEXT("Validate names the invalid Configuration"), FRL5RigLogic::Validate(Image->TryLock(), Configuration) == rl5::Result(rl5::Status::InvalidConfiguration));

	const TValueOrError<TSharedRef<FRL5RigLogic>, rl5::Result> Refused = FRL5RigLogic::Create(Image->TryLock(), Configuration);
	TestFalse(TEXT("Create makes no rig"), Refused.HasValue());
	TestTrue(TEXT("and hands out the refusal Validate names"), RefusalOf(Refused) == rl5::Result(rl5::Status::InvalidConfiguration));

	TestTrue(TEXT("the default Configuration is accepted"), static_cast<bool>(FRL5RigLogic::Validate(Image->TryLock(), FRL5Configuration())));
	const TValueOrError<TSharedRef<FRL5RigLogic>, rl5::Result> Made = FRL5RigLogic::Create(Image->TryLock(), FRL5Configuration());
	TestTrue(TEXT("and creates the rig"), Made.HasValue());
	TestTrue(TEXT("handing out no refusal"), static_cast<bool>(RefusalOf(Made)));
	return true;
}

// Twin assets of one image: the one holding the bytes as stored compiles its shared rig; the one holding them
// with their header overwritten, asked for a rig before anything read its image, compiles none, is refused for
// its image with no rig validated, and logs its one line however often it is asked.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AssetThatHandsOutNoImageCompilesNoRig,
	"RigLogic5.RL5.Create.AnAssetThatHandsOutNoImageCompilesNoRig",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AssetThatHandsOutNoImageCompilesNoRig::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	const TSharedPtr<FDNA3Image> Image = LoadFirstSuiteImage(*this);
	if (!Image.IsValid())
	{
		return true;
	}
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}

	const TStrongObjectPtr<UDNA3Asset> Asset(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
	if (!TestTrue(TEXT("the asset takes the image"), Asset->Import(Image.ToSharedRef())))
	{
		return false;
	}
	{
		const FRL5RigResult Taken = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Asset);
		TestTrue(TEXT("an asset holding the bytes as stored compiles its rig"), Taken.Rig.IsValid());
		TestTrue(TEXT("with no refusal of its rig"), static_cast<bool>(Taken.Result));
	}

	const TStrongObjectPtr<UDNA3Asset> Other(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
	// Exactly once, however often a node asks: the load initializes the image and logs the line.
	AddExpectedError(TEXT("import or convert the asset again"), EAutomationExpectedErrorFlags::Contains, 1);
	if (!LoadInPlace(*this, *Other, *Asset, BreakTheHeader))
	{
		return false;
	}
	const FRL5RigResult Refused = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Other);
	TestFalse(TEXT("an asset whose bytes the load gates refuse compiles no rig"), Refused.Rig.IsValid());
	TestTrue(TEXT("the refusal is its image's, no rig was validated"), !Other->GetImage().IsValid() && static_cast<bool>(Refused.Result));
	TestFalse(TEXT("asked again, it compiles none"), FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Other).Rig.IsValid());
	TestTrue(TEXT("the refused asset holds as many bytes"), FDNA3AssetTestSeam::GetBulkData(*Other)->GetImageSize() == Asset->GetImage()->GetBytes().Num());
	return true;
}

// A real package: the asset saved under the project's Saved directory, dropped from memory and loaded back
// holds the image's bytes, passes the gates of UDNA3Asset::GetImage, and its shared rig evaluates the oracle's
// frames to the bits the asset's shared rig did before the save.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AssetSavedAndLoadedBackEvaluatesTheSameBits,
	"RigLogic5.RL5.Evaluate.AnAssetSavedAndLoadedBackEvaluatesTheSameBits",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AssetSavedAndLoadedBackEvaluatesTheSameBits::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	const TSharedPtr<FDNA3Image> Image = LoadFirstSuiteImage(*this);
	if (!Image.IsValid())
	{
		return true;
	}
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}

	const std::vector<n2io::PersistentId> Joints = rl5oracle::definedJoints(Image->TryLock()->GetDNA());
	TArray<uint8> BytesBefore;

	FString SavedAssetId;
	FString SavedNumFragments;
	FStoredAsset Stored;
	if (!Stored.Store(*this, TEXT("SavedAsset"), Image->GetBytes(), [&](UDNA3Asset& Asset)
		{
			if (const TSharedPtr<FRL5SharedRig> Before = FRL5SharedRigsTestSeam::TakeRig(*Rigs, Asset).Rig)
			{
				BytesBefore = EvaluatedBytes(*this, Before->GetRigLogic(), Joints);
			}
			SavedAssetId = RegistryTag(Asset, TEXT("AssetId"));
			SavedNumFragments = RegistryTag(Asset, TEXT("NumFragments"));
		}, [](TArrayView<uint8>) {}))
	{
		return false;
	}
	if (!TestTrue(TEXT("the asset's shared rig evaluates before the save"), BytesBefore.Num() > 0))
	{
		return false;
	}
	UDNA3Asset* Loaded = Stored.Asset;
	TestTrue(TEXT("the saved asset's id is tagged"), !SavedAssetId.IsEmpty() && !SavedNumFragments.IsEmpty());
	TestEqual(TEXT("the loaded asset's id"), RegistryTag(*Loaded, TEXT("AssetId")), SavedAssetId);
	TestEqual(TEXT("the loaded asset's fragment count"), RegistryTag(*Loaded, TEXT("NumFragments")), SavedNumFragments);

	const TSharedPtr<const FDNA3Image> LoadedImage = Loaded->GetImage();
	if (TestTrue(TEXT("the loaded asset hands out its image"), LoadedImage.IsValid()))
	{
		TestTrue(TEXT("read anew from the package"), LoadedImage.Get() != Image.Get());
		TestTrue(TEXT("with the bytes that were saved"),
			LoadedImage->GetBytes().Num() == Image->GetBytes().Num() &&
			FMemory::Memcmp(LoadedImage->GetBytes().GetData(), Image->GetBytes().GetData(), Image->GetBytes().Num()) == 0);

		const TSharedPtr<FRL5SharedRig> Shared = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Loaded).Rig;
		if (TestTrue(TEXT("the loaded asset compiles its shared rig"), Shared.IsValid()))
		{
			const std::vector<n2io::PersistentId> LoadedJoints = rl5oracle::definedJoints(LoadedImage->TryLock()->GetDNA());
			TestTrue(TEXT("the loaded image defines the same joints"), LoadedJoints == Joints);
			const TArray<uint8> BytesAfter = EvaluatedBytes(*this, Shared->GetRigLogic(), LoadedJoints);
			TestTrue(TEXT("the loaded asset's rig evaluates to the same bits"), BytesAfter == BytesBefore);
			AddInfo(FString::Printf(TEXT("output hash before %016llx, after %016llx, over %d bytes"),
				static_cast<unsigned long long>(rl5oracle::hashBytes(BytesBefore.GetData(), static_cast<std::size_t>(BytesBefore.Num()))),
				static_cast<unsigned long long>(rl5oracle::hashBytes(BytesAfter.GetData(), static_cast<std::size_t>(BytesAfter.Num()))),
				BytesBefore.Num()));
		}
	}
	return true;
}

// A default-constructed FRL5Configuration is the library's default Configuration, field for field: the wrapper's rig
// resolves to the kernels, floating point type and slots of a rig the library creates with no Configuration, and
// computes the same bits.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5DefaultConfigurationIsTheLibrarysDefault,
	"RigLogic5.RL5.Create.DefaultConfigurationIsTheLibrarysDefault",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5DefaultConfigurationIsTheLibrarysDefault::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	const TSharedPtr<FDNA3Image> Image = LoadFirstSuiteImage(*this);
	if (!Image.IsValid())
	{
		return true;
	}

	const FRL5Configuration Configuration;
	const rl5::Configuration LibraryDefault{};
	TestTrue(TEXT("the pruning thresholds are the library's defaults"),
		Configuration.TranslationPruningThreshold == LibraryDefault.translationPruningThreshold && Configuration.RotationPruningThreshold == LibraryDefault.rotationPruningThreshold
		&& Configuration.ScalePruningThreshold == LibraryDefault.scalePruningThreshold);
	TestTrue(TEXT("the GUI mapping and the composition are the library's defaults"), Configuration.GUIMapping == LibraryDefault.guiMapping && Configuration.Composition == LibraryDefault.composition);
	TestTrue(TEXT("the instruction set is the library's default"), static_cast<uint8>(Configuration.InstructionSet) == static_cast<uint8>(LibraryDefault.cpu.instructionSet));
	TestTrue(TEXT("the floating point type is the library's default"), static_cast<uint8>(Configuration.FloatingPointType) == static_cast<uint8>(LibraryDefault.cpu.floatingPointType));
	TestTrue(TEXT("the floating point model is the library's default"), static_cast<uint8>(Configuration.FloatingPointModel) == static_cast<uint8>(LibraryDefault.cpu.floatingPointModel));
	TestTrue(TEXT("the prefetch is the library's default"), Configuration.bPrefetch == LibraryDefault.cpu.prefetch);

	const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedImage = Image->TryLock();
	const TSharedPtr<FRL5RigLogic> Rig = ValueOrNull(FRL5RigLogic::Create(LockedImage, Configuration));
	const pma::ScopedPtr<rl5::Modules> Modules{rl5::Modules::builtins()};
	const pma::ScopedPtr<rl5::RigLogic> LibraryRig{rl5::RigLogic::create(LockedImage->GetDNA(), *Modules)};
	if (!TestTrue(TEXT("both rigs are created"), Rig.IsValid() && static_cast<bool>(LibraryRig)))
	{
		return false;
	}
	const TUniquePtr<FRL5RigInstance> Instance = FRL5RigInstance::Create(*Rig, 1);
	const TUniquePtr<FRL5RigInstance> InputsOnly = FRL5RigInstance::Create(*Rig, 1);
	const pma::ScopedPtr<rl5::RigInstance> LibraryInstance{rl5::RigInstance::create(*LibraryRig, 1u)};
	if (!TestTrue(TEXT("the instances are created"), Instance.IsValid() && InputsOnly.IsValid() && static_cast<bool>(LibraryInstance)))
	{
		return false;
	}

	const rl5::Stats Stats = Rig->GetStats();
	rl5::Stats LibraryStats = {};
	LibraryRig->stats(&LibraryStats);
	const rl5::ActiveFeatures Active = Rig->GetLibraryRig().configuration().active();
	const rl5::ActiveFeatures LibraryActive = LibraryRig->configuration().active();
	const bool bSameStats =
		Active.instructionSet == LibraryActive.instructionSet &&
		Active.floatingPointType == LibraryActive.floatingPointType &&
		Active.floatingPointModel == LibraryActive.floatingPointModel &&
		Rig->GetLibraryRig().lods().length() == LibraryRig->lods().length() &&
		Stats.numUnits == LibraryStats.numUnits &&
		Stats.numSteps == LibraryStats.numSteps &&
		Stats.numControlSlots == LibraryStats.numControlSlots &&
		Stats.numTransformSlots == LibraryStats.numTransformSlots;
	TestTrue(TEXT("both rigs resolve alike"), bSameStats);
	TestTrue(TEXT("the floating point model resolves to Default: one kernel set, under RL5Lib's flags"), Active.floatingPointModel == rl5::FloatingPointModel::Default);

	const rl5::ControlList RawControls = Rig->GetLibraryRig().controls(rl5::ControlType::Raw);
	const std::vector<n2io::PersistentId> Joints = rl5oracle::definedJoints(LockedImage->GetDNA());
	Feed(*Instance, 0, RawControls, Joints, 0);
	Feed(*InputsOnly, 0, RawControls, Joints, 0);
	FeedLibrary(*LibraryInstance, RawControls, Joints, 0);
	Rig->Evaluate(*Instance);
	LibraryRig->evaluate(LibraryInstance.get());
	bool bComputed = false;
	for (const uint8 Space : rl5oracle::kSpaces)
	{
		const TConstArrayView<float> Values = static_cast<const FRL5RigInstance&>(*Instance).GetValues(static_cast<rl5::AddressSpace>(Space));
		const TConstArrayView<float> Fed = static_cast<const FRL5RigInstance&>(*InputsOnly).GetValues(static_cast<rl5::AddressSpace>(Space));
		const rl5::ConstArrayView<float> LibraryValues = static_cast<const rl5::RigInstance&>(*LibraryInstance).values(static_cast<rl5::AddressSpace>(Space));
		const bool bEqual = static_cast<std::size_t>(Values.Num()) == LibraryValues.size() && FMemory::Memcmp(Values.GetData(), LibraryValues.data(), Values.Num() * sizeof(float)) == 0;
		TestTrue(*FString::Printf(TEXT("space %d: the wrapper's rig computes the library rig's bits"), Space), bEqual);
		// A value an instance fed the same inputs and never evaluated does not hold.
		bComputed |= (Fed.Num() != Values.Num()) || (FMemory::Memcmp(Fed.GetData(), Values.GetData(), Values.Num() * sizeof(float)) != 0);
	}
	TestTrue(TEXT("the evaluation computed outputs"), bComputed);
	return true;
}

// Bit-compared: a character shifted one lane within the first eight lanes, or kept at lane 8, and every padding lane against its slot's neutral.
// Characters 7 and 8 shifted across the tile's edge are not: a lane outside a full tile sums Joints and ML rows in another order, and what is computed from
// an ML row's outputs, the controls every other module reads, inherits the difference (Configuration.h, Precise).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5LanesAreIndependentCharacters,
	"RigLogic5.RL5.Evaluate.LanesAreIndependentCharacters",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5LanesAreIndependentCharacters::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	const TSharedPtr<FDNA3Image> Image = LoadFirstSuiteImage(*this);
	if (!Image.IsValid())
	{
		return true;
	}
	const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedImage = Image->TryLock();
	const TSharedPtr<FRL5RigLogic> Rig = ValueOrNull(FRL5RigLogic::Create(LockedImage, FRL5Configuration()));
	if (!TestTrue(TEXT("the rig is created"), Rig.IsValid()))
	{
		return false;
	}

	const rl5::ControlList RawControls = Rig->GetLibraryRig().controls(rl5::ControlType::Raw);
	const std::vector<n2io::PersistentId> Joints = rl5oracle::definedJoints(LockedImage->GetDNA());
	TestTrue(TEXT("the rig has raw controls"), RawControls.length() > 0u);
	// Character 1 is one LOD down where the rig has one.
	const uint32 LowerLOD = FMath::Min(1u, Rig->GetLibraryRig().lods().last);
	bool bOutputsMove = false;
	// A set that tiles rounds the stride up to whole tile vectors, 9 lanes to 16 under AVX and AVX-512 and to 12 under NEON;
	// 3 and 8 lanes, and every lane count under SSE and Scalar, stride as the lanes: padding lanes exist at 9 on those alone.
	for (const uint32 NumLanes : {3u, 8u, 9u})
	{
		// The lanes a tile of eight, the widest an instruction set runs, holds; every narrower tile divides it.
		const uint32 NumTiled = FMath::Min(NumLanes, 8u);
		// Character c below Within sits at lane (c + Shift) % Within, every other at lane c.
		const auto LaneOf = [](uint32 Character, uint32 Shift, uint32 Within)
		{
			return Character < Within ? (Character + Shift) % Within : Character;
		};
		const auto MakeEvaluated = [&](uint32 Shift, uint32 Within) -> TUniquePtr<FRL5RigInstance>
		{
			TUniquePtr<FRL5RigInstance> Instance = FRL5RigInstance::Create(*Rig, NumLanes);
			if (!Instance.IsValid())
			{
				return nullptr;
			}
			for (uint32 Character = 0; Character < NumLanes; ++Character)
			{
				const uint32 Lane = LaneOf(Character, Shift, Within);
				Instance->GetLibraryInstance().setLOD(Lane, (Character == 1) ? LowerLOD : 0);
				Feed(*Instance, Lane, RawControls, Joints, Character);
			}
			Rig->Evaluate(*Instance);
			return Instance;
		};
		const TUniquePtr<FRL5RigInstance> InPlace = MakeEvaluated(0, NumTiled);
		const TUniquePtr<FRL5RigInstance> Shifted = MakeEvaluated(1, NumTiled);
		// Never fed nor evaluated: its lane 0 holds each slot's neutral.
		const TUniquePtr<FRL5RigInstance> Fresh = FRL5RigInstance::Create(*Rig, NumLanes);
		if (!TestTrue(*FString::Printf(TEXT("%u lanes: the instances are created"), NumLanes), InPlace.IsValid() && Shifted.IsValid() && Fresh.IsValid()))
		{
			return false;
		}

		const uint32 Stride = InPlace->GetLibraryInstance().laneStride();
		TestTrue(*FString::Printf(TEXT("%u lanes: the lane stride holds the lanes"), NumLanes), Stride >= NumLanes);
		TestTrue(*FString::Printf(TEXT("%u lanes: the instances stride alike"), NumLanes),
			Shifted->GetLibraryInstance().laneStride() == Stride && Fresh->GetLibraryInstance().laneStride() == Stride);
		int32 NumPaddingCompared = 0;
		for (const uint8 Space : rl5oracle::kSpaces)
		{
			const TConstArrayView<float> A = static_cast<const FRL5RigInstance&>(*InPlace).GetValues(static_cast<rl5::AddressSpace>(Space));
			const TConstArrayView<float> B = static_cast<const FRL5RigInstance&>(*Shifted).GetValues(static_cast<rl5::AddressSpace>(Space));
			const TConstArrayView<float> N = static_cast<const FRL5RigInstance&>(*Fresh).GetValues(static_cast<rl5::AddressSpace>(Space));
			const int32 SlotCount = A.Num() / static_cast<int32>(Stride);
			if (!TestTrue(*FString::Printf(TEXT("%u lanes, space %d: value count, whole rows of the stride"), NumLanes, Space),
				B.Num() == A.Num() && N.Num() == A.Num() && A.Num() == SlotCount * static_cast<int32>(Stride)))
			{
				return false;
			}
			for (uint32 Character = 0; Character < NumLanes; ++Character)
			{
				int32 Differing = 0;
				for (int32 Slot = 0; Slot < SlotCount; ++Slot)
				{
					const float& InPlaceValue = A[static_cast<int32>(rl5::address(static_cast<rl5::Slot>(Slot), Character, Stride))];
					const float& ShiftedValue = B[static_cast<int32>(rl5::address(static_cast<rl5::Slot>(Slot), LaneOf(Character, 1u, NumTiled), Stride))];
					Differing += (FMemory::Memcmp(&InPlaceValue, &ShiftedValue, sizeof(float)) != 0) ? 1 : 0;
					// Two characters holding different bits in one slot: the comparison above is not of equal lanes.
					const float& OtherCharacter = A[static_cast<int32>(rl5::address(static_cast<rl5::Slot>(Slot), (Character + 1) % NumLanes, Stride))];
					bOutputsMove |= (Space != 0) && (FMemory::Memcmp(&InPlaceValue, &OtherCharacter, sizeof(float)) != 0);
				}
				TestEqual(*FString::Printf(TEXT("%u lanes, character %u, space %d: slots differing between the two placements"), NumLanes, Character, Space), Differing, 0);
			}
			int32 PaddingDiffering = 0;
			for (int32 Slot = 0; Slot < SlotCount; ++Slot)
			{
				const float& Neutral = N[static_cast<int32>(rl5::address(static_cast<rl5::Slot>(Slot), 0u, Stride))];
				for (uint32 Lane = NumLanes; Lane < Stride; ++Lane)
				{
					const int32 Element = static_cast<int32>(rl5::address(static_cast<rl5::Slot>(Slot), Lane, Stride));
					PaddingDiffering += (FMemory::Memcmp(&A[Element], &Neutral, sizeof(float)) != 0) ? 1 : 0;
					PaddingDiffering += (FMemory::Memcmp(&B[Element], &Neutral, sizeof(float)) != 0) ? 1 : 0;
					++NumPaddingCompared;
				}
			}
			TestEqual(*FString::Printf(TEXT("%u lanes, space %d: padding lane values not the slot's neutral behind the evaluate"), NumLanes, Space), PaddingDiffering, 0);
		}
		if (Stride > NumLanes)
		{
			TestTrue(*FString::Printf(TEXT("%u lanes in a stride of %u: padding lanes are compared"), NumLanes, Stride), NumPaddingCompared > 0);
		}
		if (NumLanes > NumTiled)
		{
			// Character c at lane (c + 1) % NumLanes: characters NumTiled - 1 and NumTiled cross the tile's edge, every other
			// stays inside the tile.
			const TUniquePtr<FRL5RigInstance> Crossing = MakeEvaluated(1, NumLanes);
			if (!TestTrue(*FString::Printf(TEXT("%u lanes: the instance crossing the tile's edge is created and strides alike"), NumLanes),
				Crossing.IsValid() && Crossing->GetLibraryInstance().laneStride() == Stride))
			{
				return false;
			}
			// This test's own bound, not Configuration.h's: the contract's 2 (n + 2) 2^-23 (sum |w x| + |b|) scales with terms the
			// outputs do not show. A relative 1e-4, an absolute 1e-6 near zero: a tripwire for a gross difference; the ULP figure
			// said below is what a person reads.
			constexpr float Relative = 1.0e-4f;
			constexpr float Floor = 1.0e-6f;
			// Sign-magnitude bits ordered as integers: a negative float mirrored below zero.
			const auto Ordered = [](float Value) -> int64
			{
				int32 Bits = 0;
				FMemory::Memcpy(&Bits, &Value, sizeof(float));
				return Bits < 0 ? static_cast<int64>(MIN_int32) - Bits : static_cast<int64>(Bits);
			};
			int64 LargestUlps = 0;
			int32 NumBitsDiffering = 0;
			int32 NumOutside = 0;
			for (const uint8 Space : rl5oracle::kSpaces)
			{
				const TConstArrayView<float> A = static_cast<const FRL5RigInstance&>(*InPlace).GetValues(static_cast<rl5::AddressSpace>(Space));
				const TConstArrayView<float> C = static_cast<const FRL5RigInstance&>(*Crossing).GetValues(static_cast<rl5::AddressSpace>(Space));
				if (!TestEqual(*FString::Printf(TEXT("%u lanes, space %d: value count of the instance crossing the tile's edge"), NumLanes, Space), C.Num(), A.Num()))
				{
					return false;
				}
				const int32 SlotCount = A.Num() / static_cast<int32>(Stride);
				for (uint32 Character = 0; Character < NumLanes; ++Character)
				{
					const uint32 Lane = (Character + 1) % NumLanes;
					const bool bCrossesTheEdge = Character >= NumTiled || Lane >= NumTiled;
					for (int32 Slot = 0; Slot < SlotCount; ++Slot)
					{
						const float InPlaceValue = A[static_cast<int32>(rl5::address(static_cast<rl5::Slot>(Slot), Character, Stride))];
						const float CrossingValue = C[static_cast<int32>(rl5::address(static_cast<rl5::Slot>(Slot), Lane, Stride))];
						const bool bSameBits = FMemory::Memcmp(&InPlaceValue, &CrossingValue, sizeof(float)) == 0;
						if (!bCrossesTheEdge)
						{
							NumBitsDiffering += bSameBits ? 0 : 1;
							continue;
						}
						LargestUlps = FMath::Max(LargestUlps, FMath::Abs(Ordered(InPlaceValue) - Ordered(CrossingValue)));
						// A NaN on either side fails, its bits matching or not; an infinity passes on matching bits alone.
						const bool bNaN = FMath::IsNaN(InPlaceValue) || FMath::IsNaN(CrossingValue);
						const bool bWithin = bSameBits
							|| (FMath::IsFinite(InPlaceValue) && FMath::IsFinite(CrossingValue)
								&& FMath::Abs(InPlaceValue - CrossingValue) <= FMath::Max(Floor, Relative * FMath::Max(FMath::Abs(InPlaceValue), FMath::Abs(CrossingValue))));
						NumOutside += (bNaN || !bWithin) ? 1 : 0;
					}
				}
			}
			TestEqual(*FString::Printf(TEXT("%u lanes: slots differing between the two placements outside the characters crossing the tile's edge"), NumLanes), NumBitsDiffering, 0);
			TestEqual(*FString::Printf(TEXT("%u lanes: values of the characters crossing the tile's edge farther apart than the test's tripwire"), NumLanes), NumOutside, 0);
			FString FirstDiffering;
			int32 NumNamed = 0;
			for (int32 JointIndex = 0; JointIndex < static_cast<int32>(Joints.size()) && NumNamed < 3; ++JointIndex)
			{
				for (uint8 Attribute = static_cast<uint8>(dna3::JointAttribute::TranslationX); Attribute <= static_cast<uint8>(dna3::JointAttribute::ScaleZ) && NumNamed < 3; ++Attribute)
				{
					for (uint32 Character = 0; Character < NumLanes && NumNamed < 3; ++Character)
					{
						const float InPlaceValue = InPlace->GetLibraryInstance().transform(Character, Joints[JointIndex], static_cast<dna3::JointAttribute>(Attribute));
						const float CrossingValue = Crossing->GetLibraryInstance().transform((Character + 1) % NumLanes, Joints[JointIndex], static_cast<dna3::JointAttribute>(Attribute));
						if (FMemory::Memcmp(&InPlaceValue, &CrossingValue, sizeof(float)) != 0)
						{
							FirstDiffering += FString::Printf(TEXT(" character %u, joint %u, attribute %u: %.9g against %.9g;"), Character, Joints[JointIndex].ordinal(), static_cast<uint32>(Attribute), InPlaceValue, CrossingValue);
							++NumNamed;
						}
					}
				}
			}
			AddInfo(FString::Printf(TEXT("%u lanes in a stride of %u: the characters moved across the tile's edge are at most %lld ULPs apart; the first differing joint attributes:%s"),
				NumLanes, Stride, static_cast<long long>(LargestUlps), FirstDiffering.IsEmpty() ? TEXT(" none") : *FirstDiffering));
		}
	}
	TestTrue(TEXT("the characters' outputs differ from one another"), bOutputsMove);
	return true;
}

#endif
