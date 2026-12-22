// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "DNA3Asset.h"
#include "DNA3AssetCustomVersion.h"
#include "DNA3AssetTestSeam.h"
#include "DNA3AssetUserData.h"
#include "DNA3Image.h"
#include "DNA3ImageExtension.h"
#include "DNA3Module.h"
#include "RL5AnimNodeFixture.h"
#include "RL5AuthoredRig.h"
#include "RL5Configuration.h"
#include "RL5ImageExtension.h"
#include "RL5MeshNames.h"
#include "RL5Result.h"
#include "RL5RigLogic.h"
#include "RL5Settings.h"
#include "RL5SharedRig.h"
#include "RL5SharedRigsTestSeam.h"
#include "RL5StoredAsset.h"
#include "RL5StreamedImage.h"

#include "CoreMinimal.h"
#include "Algo/Count.h"
#include "Async/Async.h"
#include "Cooker/CookDependency.h"
#include "Cooker/CookDependencyContext.h"
#include "Cooker/CookEvents.h"
#include "Engine/Engine.h"
#include "Engine/SkeletalMesh.h"
#include "Hash/Blake3.h"
#include "HAL/IConsoleManager.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Misc/AutomationTest.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/DataDrivenPlatformInfoRegistry.h"
#include "Misc/DataValidation.h"
#include "Misc/Optional.h"
#include "Modules/ModuleManager.h"
#include "PlatformInfo.h"
#include "UObject/Class.h"
#include "UObject/CookEnums.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"

#include <dna3/DNA.h>
#include <dna3/Fragment.h>
#include <dna3/Introspect.h>
#include <dna3/views/Descriptor.h>
#include <pma/ScopedPtr.h>
#include <riglogic5/types/Status.h>
#include <tdm/Types.h>

namespace UE::RL5Module::CookTests
{
	using namespace UE::RL5Module::Tests;

	static ITargetPlatformManagerModule& TargetPlatforms()
	{
		return GetTargetPlatformManagerRef();
	}

	// A target the editor knows of another ini platform than Running's whose build runs the families Running's runs, so a
	// set named for both resolves alike; none where the editor knows no such target.
	static const ITargetPlatform* OtherPlatformOfTheFamiliesOf(const ITargetPlatform* Running)
	{
		const FRL5TargetBuild Families = URL5Settings::OfTargetBuild(FName(*Running->IniPlatformName()));
		ITargetPlatform* const* Found = TargetPlatforms().GetTargetPlatforms().FindByPredicate([Running, &Families](const ITargetPlatform* Target)
		{
			const FRL5TargetBuild Build = URL5Settings::OfTargetBuild(FName(*Target->IniPlatformName()));
			return Target->IniPlatformName() != Running->IniPlatformName() && Build.bX86 == Families.bX86 && Build.bArm == Families.bArm;
		});
		return Found != nullptr ? *Found : nullptr;
	}

	// What Hash adds to a cook dependency context; none where it reports an error.
	static TOptional<FBlake3Hash> HashThrough(TFunctionRef<void(UE::Cook::FCookDependencyContext&)> Hash)
	{
		FBlake3 Hasher;
		bool bError = false;
		UE::Cook::FCookDependencyContext Context(&Hasher, [&bError](ELogVerbosity::Type, FString&&, bool bInvalidated)
		{
			bError |= bInvalidated;
		}, NAME_None);
		Hash(Context);
		return bError ? TOptional<FBlake3Hash>() : TOptional<FBlake3Hash>(Hasher.Finalize());
	}

	// A cook's PostSaveRoot of Asset's package for Target.
	static void PostSaveRootForCook(UDNA3Asset& Asset, const ITargetPlatform* Target)
	{
		FObjectSaveContextData SaveContextData;
		SaveContextData.TargetPlatform = Target;
		Asset.PostSaveRoot(FObjectPostSaveRootContext(SaveContextData));
	}

	// Whether a cook's Serialize of Asset for Target sets its archive in error; Saved takes what it wrote.
	static bool CookSerializeFails(UDNA3Asset& Asset, const ITargetPlatform* Target, TArray<uint8>& Saved)
	{
		return !CookSerialize(Asset, Saved, Target);
	}

	static bool CookSerializeFails(UDNA3Asset& Asset, const ITargetPlatform* Target)
	{
		TArray<uint8> Saved;
		return CookSerializeFails(Asset, Target, Saved);
	}

	// An image the unit layout gate takes and the semantic validation refuses: a fragment stating a LOD set past the
	// LODs it declares, none.
	static TSharedPtr<FDNA3Image> AuthorRefusedImage(FAutomationTestBase& Test)
	{
		FAuthoredRig Declaring;
		FAuthoredRig Beyond;
		auto DNA = pma::makeScoped<dna3::DNA>(FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
		auto BeyondFragment = AuthorRigFragment(Beyond, 1u, 1u, 1u, 0u, TEXT("none_"));
		BeyondFragment->descriptor().setNumLODs(0u);
		if (!Test.TestTrue(TEXT("the authored fragments attach"),
			DNA->attach(AuthorRigFragment(Declaring, 1u, 0u, 2u, 0u, TEXT(""))) && DNA->attach(MoveTemp(BeyondFragment))))
		{
			return nullptr;
		}
		const FKnownIssue PastTheCount = {dna3algo::IssueCode::LODSetBeyondDeclared, "lodSpans"};
		return ToImage(Test, *DNA, &PastTheCount);
	}

	static FBlake3Hash ClassSchema()
	{
		FBlake3 Hash;
		FAppendToClassSchemaContext Context(&Hash);
		UDNA3Asset::StaticClass()->CallAppendToClassSchema(Context);
		return Hash.Finalize();
	}

	static ERL5FloatingPointType OtherThan(ERL5FloatingPointType Type)
	{
		return Type == ERL5FloatingPointType::Float ? ERL5FloatingPointType::HalfFloat : ERL5FloatingPointType::Float;
	}

	static ERL5CookedFloatingPointType SettingOf(ERL5FloatingPointType Type)
	{
		return Type == ERL5FloatingPointType::Float ? ERL5CookedFloatingPointType::Float : ERL5CookedFloatingPointType::HalfFloat;
	}

	// A cook of Rig's image for Target under the representation policy Policy, in the cooking machine's joints block
	// layout, its package read back streamed as a game reads a cooked one: whether the asset carries Expected, which no
	// running platform's setting replaces, and its rig runs Expected, under Compiled restoring every unit it holds from
	// its compiled unit.
	static bool RunsTheCookedType(FAutomationTestBase& Test, const FString& What, const FAuthoredRig& Rig, const ITargetPlatform* Target, const TCHAR* Policy, ERL5FloatingPointType Expected)
	{
		URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
		if (!Test.TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
		{
			return false;
		}
		const FSetByCode Representation(TEXT("a.RigLogic5.RepresentationPolicy"), Policy);
		const bool bCompiled = FCString::Strcmp(Policy, TEXT("Compiled")) == 0;
		URL5Settings* Settings = GetMutableDefault<URL5Settings>();
		const FPerPlatformRL5JointsLayout LayoutWas = Settings->JointsLayout;
		Settings->JointsLayout = FPerPlatformRL5JointsLayout();
		Settings->JointsLayout.Default = static_cast<int32>(ERL5CookedJointsLayout::FollowTheCookingMachine);
		UDNA3Asset* Source = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
		TArray<uint8> Cooked;
		const bool bCooked = Source->Import(Rig.Image.ToSharedRef()) && CookSave(*Source, Cooked, Target);
		Source->MarkAsGarbage();
		Settings->JointsLayout = LayoutWas;
		if (!Test.TestTrue(*FString::Printf(TEXT("%s: a cook saves the asset"), *What), bCooked))
		{
			return false;
		}
		const FStreamInEditor AsAGame;
		UDNA3Asset* InAGame = LoadFrom(Cooked, true);
		const TOptional<FRL5Configuration> Carried = FRL5Configuration::OfAsset(*InAGame, nullptr);
		const bool bCarried = Carried.IsSet() && Carried->FloatingPointType == Expected;
		bool bRuns = false;
		{
			const FRL5RigResult Taken = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *InAGame);
			if (Taken.Rig.IsValid())
			{
				const rl5::Stats Stats = Taken.Rig->GetRigLogic().GetStats();
				bRuns = Taken.Rig->GetRigLogic().GetLibraryRig().configuration().active().floatingPointType == static_cast<rl5::FloatingPointType>(Expected)
					&& (!bCompiled || (Stats.numRefusedUnits == 0u && Stats.numRestoredUnits > 0u));
			}
		}
		InAGame->MarkAsGarbage();
		return Test.TestTrue(*FString::Printf(TEXT("%s: the cooked asset carries the type and the game's rig runs it%s"), *What,
			bCompiled ? TEXT(", every unit restored, none refused") : TEXT("")), bCarried && bRuns);
	}

	// What a cook of an image for one target wrote (empty where its save failed), and the configuration the extension
	// resolved for that target.
	struct FCookedUnderModel
	{
		TArray<uint8> Bytes;
		TArray<uint8> Carried;
	};

	// A cook of Source for Target in the cooking machine's joints block layout, Float, the floating point model set to
	// Model and SSE for it. Two cooks compared are of one asset: the import data it references is named by its own
	// object's path.
	FCookedUnderModel CookUnderModel(UDNA3Asset& Source, const ITargetPlatform* Target, ERL5FloatingPointModel Model)
	{
		URL5Settings* Settings = GetMutableDefault<URL5Settings>();
		const FPerPlatformRL5FloatingPointType TypeWas = Settings->FloatingPointType;
		const FPerPlatformRL5FloatingPointModel ModelWas = Settings->FloatingPointModel;
		const FPerPlatformRL5InstructionSet SetWas = Settings->InstructionSet;
		const FPerPlatformRL5JointsLayout LayoutWas = Settings->JointsLayout;
		const FName Platform(*Target->IniPlatformName());
		Settings->FloatingPointType = FPerPlatformRL5FloatingPointType();
		Settings->FloatingPointType.PerPlatform.Add(Platform, static_cast<int32>(ERL5CookedFloatingPointType::Float));
		Settings->FloatingPointModel = FPerPlatformRL5FloatingPointModel();
		Settings->FloatingPointModel.PerPlatform.Add(Platform, static_cast<int32>(Model));
		Settings->InstructionSet = FPerPlatformRL5InstructionSet();
		Settings->InstructionSet.PerPlatform.Add(Platform, static_cast<int32>(ERL5InstructionSet::SSE));
		Settings->JointsLayout = FPerPlatformRL5JointsLayout();
		Settings->JointsLayout.Default = static_cast<int32>(ERL5CookedJointsLayout::FollowTheCookingMachine);
		const FRL5ImageExtension Extension;
		FCookedUnderModel Cooked;
		Cooked.Carried = Extension.GetCookedConfiguration(Target);
		if (!CookSave(Source, Cooked.Bytes, Target))
		{
			Cooked.Bytes.Reset();
		}
		Settings->FloatingPointType = TypeWas;
		Settings->FloatingPointModel = ModelWas;
		Settings->InstructionSet = SetWas;
		Settings->JointsLayout = LayoutWas;
		return Cooked;
	}

	// The offset of the length byte of the configuration two cooks of one image carry, Precise's and Fast's, which differ
	// in the floating point model alone: their archives differ in that one byte, the configuration's one that differs;
	// INDEX_NONE where they differ otherwise.
	int32 ConfigurationOffset(const FCookedUnderModel& Precise, const FCookedUnderModel& Fast)
	{
		int32 InTheConfiguration = INDEX_NONE;
		for (int32 Index = 0; Index < Precise.Carried.Num() && Precise.Carried.Num() == Fast.Carried.Num(); ++Index)
		{
			InTheConfiguration = Precise.Carried[Index] != Fast.Carried[Index] ? Index : InTheConfiguration;
		}
		if (Precise.Bytes.IsEmpty() || Precise.Bytes.Num() != Fast.Bytes.Num() || InTheConfiguration == INDEX_NONE)
		{
			return INDEX_NONE;
		}
		int32 Differing = INDEX_NONE;
		for (int32 Index = 0; Index < Precise.Bytes.Num(); ++Index)
		{
			if (Precise.Bytes[Index] != Fast.Bytes[Index])
			{
				if (Differing != INDEX_NONE)
				{
					return INDEX_NONE;
				}
				Differing = Index;
			}
		}
		const int32 Offset = Differing - 1 - InTheConfiguration;
		return Offset >= 0 && Precise.Bytes[Offset] == Precise.Carried.Num() ? Offset : INDEX_NONE;
	}

	// Cooked with the layout its package names in its own bytes, the int32 ahead of the schema fingerprint ahead of the
	// configuration's length byte at Offset, replaced by Layout: every other byte as the cook wrote it.
	TArray<uint8> NamingTheLayout(const TArray<uint8>& Cooked, int32 Offset, int32 Layout)
	{
		TArray<uint8> Named = Cooked;
		FMemory::Memcpy(Named.GetData() + Offset - static_cast<int32>(sizeof(uint64) + sizeof(Layout)), &Layout, sizeof(Layout));
		return Named;
	}

	// The offset of the DNA3 schema fingerprint an editor's package names: where this build's fingerprint stands once in
	// Saved; INDEX_NONE where it stands otherwise.
	int32 EditorSchemaFingerprintOffset(const TArray<uint8>& Saved)
	{
		const uint64 Declarations = FDNA3Module::Get().SchemaFingerprint();
		int32 Found = INDEX_NONE;
		for (int32 Index = 0; Index + static_cast<int32>(sizeof(Declarations)) <= Saved.Num(); ++Index)
		{
			if (FMemory::Memcmp(Saved.GetData() + Index, &Declarations, sizeof(Declarations)) == 0)
			{
				if (Found != INDEX_NONE)
				{
					return INDEX_NONE;
				}
				Found = Index;
			}
		}
		return Found;
	}
}

// FDNA3Module::LogCookWithoutImageExtension says it once a module, whatever the number of assets cooked with no extension.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookACookWithNoImageExtensionLogsOneError,
	"RigLogic5.DNA3.Cook.ACookWithNoImageExtensionLogsOneError",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookACookWithNoImageExtensionLogsOneError::RunTest(const FString& Parameters)
{
	// A module object of its own: the loaded module may have said it already.
	FDNA3Module Module;
	AddExpectedErrorPlain(TEXT("/Temp/RigLogic5Tests/First: no image extension is registered"), EAutomationExpectedErrorFlags::Contains, 1);
	Module.LogCookWithoutImageExtension(TEXT("/Temp/RigLogic5Tests/First"));
	Module.LogCookWithoutImageExtension(TEXT("/Temp/RigLogic5Tests/Second"));
	return true;
}

// dna3::fingerprint(Declaration) is a walk at run time, never a constant expression: the value of the vendored declarations
// is pinned here. A cook for another platform writes this build's value, which the target's own build computes alike.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookTheSchemaFingerprintIsTheVendoredDeclarationsValue,
	"RigLogic5.DNA3.Cook.TheSchemaFingerprintIsTheVendoredDeclarationsValue",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookTheSchemaFingerprintIsTheVendoredDeclarationsValue::RunTest(const FString& Parameters)
{
	const uint64 Declarations = FDNA3Module::Get().SchemaFingerprint();
	TestEqual(TEXT("the value the module holds is a fresh walk's"), Declarations, static_cast<uint64>(dna3::fingerprint(n2io::walk::FingerprintScope::Declaration)));
	TestEqual(TEXT("a second read answers the first"), FDNA3Module::Get().SchemaFingerprint(), Declarations);
	TestEqual(TEXT("the vendored DNA3's declarations (41750e17, unchanged at fb3790a2): a change of them moves this pin"), Declarations, static_cast<uint64>(0x17614C33C506D9E2ull));
	return true;
}

// Each of a cook's three outcomes is read from its Status: Cooked holds bytes and no error; NothingToAdd, under the
// representation policy Source, neither; Refused, for bytes the dump does not load, an error and no bytes.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookACookedImageNamesItsStatus,
	"RigLogic5.DNA3.Cook.ACookedImageNamesItsStatus",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookACookedImageNamesItsStatus::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	const ITargetPlatform* Running = TargetPlatforms().GetRunningTargetPlatform();
	if (!Rig.Image.IsValid() || !TestNotNull(TEXT("the running platform's target"), Running))
	{
		return false;
	}
	const FRL5ImageExtension Extension;
	const FDNA3CookedImage Cooked = Extension.CookImage(*Rig.Image, n2io::PersistentId(), Running);
	TestTrue(TEXT("Cooked: the bytes, no error"), Cooked.Status == EDNA3CookStatus::Cooked && Cooked.Bytes.Num() > 0 && Cooked.Message.IsEmpty());
	{
		const FSetByCode Source(TEXT("a.RigLogic5.RepresentationPolicy"), TEXT("Source"));
		const FDNA3CookedImage UnderSource = Extension.CookImage(*Rig.Image, n2io::PersistentId(), Running);
		TestTrue(TEXT("NothingToAdd under Source: no bytes, no error"), UnderSource.Status == EDNA3CookStatus::NothingToAdd && UnderSource.Bytes.IsEmpty() && UnderSource.Message.IsEmpty());
	}
	const uint8 NotAnImage[] = {1, 2, 3, 4, 5, 6, 7, 8};
	const FDNA3CookedImage Refused = FRL5RigLogic::DumpCompiledUnits(NotAnImage, FRL5Configuration(n2io::PersistentId(), Running), FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
	TestTrue(TEXT("Refused: an error, no bytes"), Refused.Status == EDNA3CookStatus::Refused && Refused.Bytes.IsEmpty() && !Refused.Message.IsEmpty());
	return true;
}

// A dump under a Configuration whose instruction set is Any states no target: the library refuses it, and the cook
// writes no bytes; the same Configuration stating the set this machine runs is dumped.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookADumpUnderAnyInstructionSetIsRefused,
	"RigLogic5.DNA3.Cook.ADumpUnderAnyInstructionSetIsRefusedAsAnInvalidConfiguration",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookADumpUnderAnyInstructionSetIsRefused::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	if (!Rig.Image.IsValid())
	{
		return false;
	}
	pma::MemoryResource* Scratch = FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);
	FRL5Configuration UnderAny = FRL5Configuration(n2io::PersistentId(), nullptr);
	UnderAny.InstructionSet = ERL5InstructionSet::Any;
	const FDNA3CookedImage Refused = FRL5RigLogic::DumpCompiledUnits(Rig.Image->GetBytes(), UnderAny, Scratch);
	TestTrue(*FString::Printf(TEXT("Refused, no bytes, the library's InvalidConfiguration: %s"), *Refused.Message),
		Refused.Status == EDNA3CookStatus::Refused && Refused.Bytes.IsEmpty() && Refused.Message == TEXT("the dump refused: InvalidConfiguration, data 0"));
	const FRL5Configuration Stated = FRL5Configuration(n2io::PersistentId(), nullptr).Resolved();
	const FDNA3CookedImage Dumped = FRL5RigLogic::DumpCompiledUnits(Rig.Image->GetBytes(), Stated, Scratch);
	return TestTrue(TEXT("the set this machine runs, stated, is dumped"), Dumped.Status == EDNA3CookStatus::Cooked && Dumped.Bytes.Num() > 0);
}

// A rig stored in rotation sequence YZX, which the engine build compiles no kernels for, is refused by the library as
// RotationSequenceNotSupported naming it, at its create, by the cook and by the shared rig, each line naming the sequence; the
// same rig stored XZY cooks and makes its rig. Under any other status the result reads as the library names it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsARigInASequenceTheBuildDoesNotSupportIsRefusedNamingIt,
	"RigLogic5.RL5.CompiledUnits.ARigStoredInARotationSequenceTheBuildDoesNotSupportIsRefusedNamingTheSequence",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsARigInASequenceTheBuildDoesNotSupportIsRefusedNamingIt::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	const FString Named = TEXT("RotationSequenceNotSupported: the rig is stored in rotation sequence YZX, which this build does not compile");
	const auto StoredIn = [](tdm::rot_seq Sequence)
	{
		return [Sequence](dna3::Fragment& Fragment) { Fragment.descriptor().setRotationSequence(Sequence); };
	};
	const FAuthoredRig Dropped = AuthorRig(*this, 1u, StoredIn(tdm::rot_seq::yzx));
	const FAuthoredRig Kept = AuthorRig(*this, 1u, StoredIn(tdm::rot_seq::xzy));
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Dropped.Image.IsValid() || !Kept.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	pma::MemoryResource* Scratch = FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);

	rl5::Result Refusal;
	{
		// Ended ahead of the shared rig's take, which locks the same image.
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Locked = Dropped.Image->TryLock();
		Refusal = FRL5RigLogic::Validate(Locked, FRL5Configuration());
		TestTrue(TEXT("the library refuses the rig: no kernel converts its sequence, the one it names"),
			Refusal.status == rl5::Status::RotationSequenceNotSupported && Refusal.data == static_cast<std::size_t>(tdm::rot_seq::yzx));
	}
	TestEqual(TEXT("the refusal names the sequence"), UE::RL5Module::Private::DescribeResult(Refusal), Named);
	TestEqual(TEXT("another status reads as the library names it"), UE::RL5Module::Private::DescribeResult(rl5::Result(rl5::Status::InvalidConfiguration, 3u)), FString(TEXT("InvalidConfiguration, data 3")));

	const FDNA3CookedImage Cooked = FRL5RigLogic::DumpCompiledUnits(Dropped.Image->GetBytes(), FRL5Configuration(n2io::PersistentId(), nullptr).Resolved(), Scratch);
	TestTrue(TEXT("the cook refuses the rig, its line naming the sequence"), Cooked.Status == EDNA3CookStatus::Refused && Cooked.Bytes.IsEmpty() &&
		Cooked.Message == TEXT("the dump refused: ") + Named);
	const FDNA3CookedImage KeptCooked = FRL5RigLogic::DumpCompiledUnits(Kept.Image->GetBytes(), FRL5Configuration(n2io::PersistentId(), nullptr).Resolved(), Scratch);
	TestTrue(TEXT("the same rig stored XZY cooks"), KeptCooked.Status == EDNA3CookStatus::Cooked && KeptCooked.Bytes.Num() > 0);

	const TStrongObjectPtr<UDNA3Asset> DroppedAsset(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
	const TStrongObjectPtr<UDNA3Asset> KeptAsset(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
	if (!TestTrue(TEXT("the assets take the images"), DroppedAsset->Import(Dropped.Image.ToSharedRef()) && KeptAsset->Import(Kept.Image.ToSharedRef())))
	{
		return false;
	}
	AddExpectedErrorPlain(DroppedAsset->GetPathName() + TEXT(": the rig was refused: ") + Named, EAutomationExpectedErrorFlags::Contains, 1);
	const FRL5RigResult Taken = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *DroppedAsset);
	TestTrue(TEXT("the shared rig is refused as the library refuses it"), !Taken.Rig.IsValid() && Taken.Result == Refusal);
	TestTrue(TEXT("and the rig stored XZY is made"), FRL5SharedRigsTestSeam::TakeRig(*Rigs, *KeptAsset).Rig.IsValid());
	return true;
}

// The floating point type of every target platform the editor knows is URL5Settings' for it: Auto resolved by the
// platform group where its build holds half floats, Float on Desktop, Float on every platform whose build holds none; a
// default and a value of the platform's own replace it, the platform's first.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookTheCookReadsTheFloatingPointTypeOfItsTargetFromTheSettings,
	"RigLogic5.RL5.CompiledUnits.TheCookReadsTheFloatingPointTypeOfItsTargetFromTheSettings",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookTheCookReadsTheFloatingPointTypeOfItsTargetFromTheSettings::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	URL5Settings* Settings = GetMutableDefault<URL5Settings>();
	const FPerPlatformRL5FloatingPointType AsItWas = Settings->FloatingPointType;
	Settings->FloatingPointType = FPerPlatformRL5FloatingPointType();
	for (const ITargetPlatform* Target : TargetPlatforms().GetTargetPlatforms())
	{
		const bool bHalfFloats = URL5Settings::OfTargetBuild(FName(*Target->IniPlatformName())).bHalfFloats;
		const ERL5FloatingPointType ByGroup = bHalfFloats && Target->GetPlatformInfo().PlatformGroupName != FName(TEXT("Desktop")) ? ERL5FloatingPointType::HalfFloat : ERL5FloatingPointType::Float;
		TestTrue(*FString::Printf(TEXT("%s: Auto is its platform group's type, Float where its build holds no half floats"), *Target->PlatformName()),
			FRL5Configuration(n2io::PersistentId(), Target).FloatingPointType == ByGroup);
	}
	const ITargetPlatform* Running = TargetPlatforms().GetRunningTargetPlatform();
	if (TestNotNull(TEXT("the running platform's target"), Running))
	{
		Settings->FloatingPointType.Default = static_cast<int32>(ERL5CookedFloatingPointType::HalfFloat);
		TestTrue(TEXT("a default of HalfFloat is the running platform's type"), FRL5Configuration(n2io::PersistentId(), Running).FloatingPointType == ERL5FloatingPointType::HalfFloat);
		TestTrue(TEXT("and the type of no named target: the editor's running platform's"), FRL5Configuration(n2io::PersistentId(), nullptr).FloatingPointType == ERL5FloatingPointType::HalfFloat);
		Settings->FloatingPointType.PerPlatform.Add(FName(*Running->IniPlatformName()), static_cast<int32>(ERL5CookedFloatingPointType::Float));
		TestTrue(TEXT("the platform's own Float wins over the default"), FRL5Configuration(n2io::PersistentId(), Running).FloatingPointType == ERL5FloatingPointType::Float);
	}
	Settings->FloatingPointType = AsItWas;
	return true;
}

// A cooked game's rig runs the floating point type URL5Settings gives the cook's target, which the cooked asset carries:
// for a target whose Auto resolves to another type than the cooking machine's own, and for the running target set to the
// other type, the rig runs that type and restores every unit; behind a cook of the source units alone it runs that type.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsACookedGameRunsTheTypeTheSettingGivesItsTarget,
	"RigLogic5.RL5.CompiledUnits.ACookedGameRunsTheFloatingPointTypeTheSettingGivesItsTarget",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsACookedGameRunsTheTypeTheSettingGivesItsTarget::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	const FAuthoredRig Rig = AuthorRig(*this, 2u);
	const ITargetPlatform* Running = TargetPlatforms().GetRunningTargetPlatform();
	if (!Rig.Image.IsValid() || !TestNotNull(TEXT("the running platform's target"), Running))
	{
		return false;
	}
	URL5Settings* Settings = GetMutableDefault<URL5Settings>();
	const FPerPlatformRL5FloatingPointType AsItWas = Settings->FloatingPointType;
	Settings->FloatingPointType = FPerPlatformRL5FloatingPointType();
	const ERL5FloatingPointType RunningAuto = FRL5Configuration(n2io::PersistentId(), Running).FloatingPointType;
	ITargetPlatform* const* OtherAuto = TargetPlatforms().GetTargetPlatforms().FindByPredicate([RunningAuto](const ITargetPlatform* Target)
	{
		return FRL5Configuration(n2io::PersistentId(), Target).FloatingPointType != RunningAuto;
	});
	if (OtherAuto != nullptr)
	{
		RunsTheCookedType(*this, FString::Printf(TEXT("%s under Auto"), *(*OtherAuto)->PlatformName()), Rig, *OtherAuto, TEXT("Compiled"), OtherThan(RunningAuto));
	}
	else
	{
		AddInfo(TEXT("no target platform this editor knows resolves Auto to another type than the running one: that case is not run"));
	}
	Settings->FloatingPointType.PerPlatform.Add(FName(*Running->IniPlatformName()), static_cast<int32>(SettingOf(OtherThan(RunningAuto))));
	RunsTheCookedType(*this, FString::Printf(TEXT("%s set to the other type"), *Running->PlatformName()), Rig, Running, TEXT("Compiled"), OtherThan(RunningAuto));
	RunsTheCookedType(*this, FString::Printf(TEXT("%s set to the other type, the source units alone"), *Running->PlatformName()), Rig, Running, TEXT("Source"), OtherThan(RunningAuto));
	Settings->FloatingPointType = AsItWas;
	return true;
}

// A build without the editor makes no rig of an asset whose package carries no configuration a cook resolved: one
// error line names the asset and no value is guessed. An editor makes it under its running platform's settings, and a
// cooked package's configuration makes it with no editor.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsAGameRefusesTheRigOfAnAssetCarryingNoConfiguration,
	"RigLogic5.RL5.CompiledUnits.AGameRefusesTheRigOfAnAssetThatCarriesNoCookedConfiguration",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsAGameRefusesTheRigOfAnAssetCarryingNoConfiguration::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Rig.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	UDNA3Asset* Uncooked = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	if (!TestTrue(TEXT("an asset takes the image"), Uncooked->Import(Rig.Image.ToSharedRef())))
	{
		return false;
	}
	AddExpectedErrorPlain(Uncooked->GetPathName() + TEXT(": no rig is made: the asset carries no configuration a cook resolved for its platform"), EAutomationExpectedErrorFlags::Contains, 1);
	TestTrue(TEXT("with no editor, an asset no cook wrote has no residency"),
		Uncooked->GetCookedConfiguration().IsEmpty() && !FRL5SharedRigsTestSeam::GetResidencyWithoutAnEditor(*Rigs, *Uncooked).IsValid());
	TestTrue(TEXT("an editor makes its residency under the running platform's setting"), Rigs->GetResidency(*Uncooked).IsValid());
	TArray<uint8> Cooked;
	if (TestTrue(TEXT("a cook saves the asset"), CookSave(*Uncooked, Cooked)))
	{
		UDNA3Asset* InAGame = LoadFrom(Cooked, true);
		TestTrue(TEXT("with no editor, the cooked package's type makes the residency"),
			!InAGame->GetCookedConfiguration().IsEmpty() && FRL5SharedRigsTestSeam::GetResidencyWithoutAnEditor(*Rigs, *InAGame).IsValid());
		InAGame->MarkAsGarbage();
	}
	Uncooked->MarkAsGarbage();
	return true;
}

// A cook's Serialize writes what its PreSave made and validates nothing. Of an image the semantic validation refuses,
// handed out as a package saved before the import's gate would hand it out: no PreSave, the save fails with its line; behind one PreSave, each save fails with the refusal's line, on the game
// thread and on another. Of an image every gate passes: behind its PreSave the save writes the layout.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookACooksSerializeWritesWhatItsPreSaveMade,
	"RigLogic5.DNA3.Cook.ACooksSerializeWritesWhatItsPreSaveMadeAndValidatesNothing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookACooksSerializeWritesWhatItsPreSaveMade::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	const TSharedPtr<FDNA3Image> Refused = AuthorRefusedImage(*this);
	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	const ITargetPlatform* Running = TargetPlatforms().GetRunningTargetPlatform();
	if (!Refused.IsValid() || !Rig.Image.IsValid() || !TestNotNull(TEXT("the running platform's target"), Running))
	{
		return false;
	}
	UDNA3Asset* Holder = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	UDNA3Asset* Sound = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	if (!TestTrue(TEXT("an asset takes the image every gate passes and refuses the other"), !Holder->Import(Refused.ToSharedRef()) && Sound->Import(Rig.Image.ToSharedRef())))
	{
		return false;
	}
	FDNA3AssetTestSeam::HandOut(*Holder, Refused.ToSharedRef());
	AddExpectedErrorPlain(Holder->GetPathName() + TEXT(": the image is not cooked: no PreSave of the cook for its target platform prepared it"), EAutomationExpectedErrorFlags::Contains, 1);
	TestTrue(TEXT("no PreSave: the save fails"), CookSerializeFails(*Holder, Running));
	PreSaveForCook(*Holder, Running);
	AddExpectedErrorPlain(Holder->GetPathName() + TEXT(": the image is not cooked: it fails the semantic validation"), EAutomationExpectedErrorFlags::Contains, 3);
	TestTrue(TEXT("behind its PreSave the save fails"), CookSerializeFails(*Holder, Running));
	TestTrue(TEXT("and again"), CookSerializeFails(*Holder, Running));
	TestTrue(TEXT("and on another thread"), Async(EAsyncExecution::Thread, [Holder, Running]() { return CookSerializeFails(*Holder, Running); }).Get());
	PreSaveForCook(*Sound, Running);
	TArray<uint8> Saved;
	TestTrue(TEXT("an image every gate passes is written behind its PreSave"), !CookSerializeFails(*Sound, Running, Saved) && Saved.Num() > 0);
	Holder->MarkAsGarbage();
	Sound->MarkAsGarbage();
	return true;
}

// Two target platforms prepared in one session, the second's PreSave ahead of the first's save: each save writes the
// layout of its own platform. Behind the root's PostSaveRoot for the first, a save of each again with no PreSave, as the
// cooker's -DiffOnly and -IncrementalValidate passes save, writes the same bytes with no error; behind
// ClearAllCachedCookedPlatformData no layout stands.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookTwoPlatformsCookedInOneSession,
	"RigLogic5.DNA3.Cook.TwoPlatformsCookedInOneSessionEachStoreTheirOwnLayout",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookTwoPlatformsCookedInOneSession::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	const TArray<ITargetPlatform*>& Platforms = TargetPlatforms().GetTargetPlatforms();
	if (Platforms.Num() < 2)
	{
		AddWarning(TEXT("skipped: the editor knows fewer than two target platforms"));
		return true;
	}
	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	if (!Rig.Image.IsValid() || !TestTrue(TEXT("the asset takes the image"), Asset->Import(Rig.Image.ToSharedRef())))
	{
		return false;
	}
	PreSaveForCook(*Asset, Platforms[0]);
	PreSaveForCook(*Asset, Platforms[1]);
	TArray<uint8> First;
	TArray<uint8> Second;
	TestTrue(TEXT("each platform's save writes its layout"), !CookSerializeFails(*Asset, Platforms[0], First) && !CookSerializeFails(*Asset, Platforms[1], Second) && First.Num() > 0 && Second.Num() > 0);
	PostSaveRootForCook(*Asset, Platforms[0]);
	TArray<uint8> FirstAgain;
	TArray<uint8> SecondAgain;
	TestTrue(TEXT("behind the first platform's PostSaveRoot, a save of each again with no PreSave writes the same bytes, no error"),
		!CookSerializeFails(*Asset, Platforms[0], FirstAgain) && FirstAgain == First && !CookSerializeFails(*Asset, Platforms[1], SecondAgain) && SecondAgain == Second);
	Asset->ClearAllCachedCookedPlatformData();
	AddExpectedErrorPlain(Asset->GetPathName() + TEXT(": the image is not cooked: no PreSave of the cook for its target platform prepared it"), EAutomationExpectedErrorFlags::Contains, 2);
	TestTrue(TEXT("behind ClearAllCachedCookedPlatformData neither platform's layout stands"), CookSerializeFails(*Asset, Platforms[0]) && CookSerializeFails(*Asset, Platforms[1]));
	Asset->MarkAsGarbage();
	return true;
}

// The cook schema holds the code the asset's gates depend on - the revisions of N2IO and DNA3, pinned by
// RigLogic5.DNA3.Asset.AStoredImageIsHandedOutOnlyBehindItsGates - and nothing a project or platform sets: a setting
// and the console variable a cook reads are the package's declared dependencies, so neither changes it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookTheClassSchemaHoldsNoSettingACookReads,
	"RigLogic5.DNA3.Cook.TheClassSchemaHoldsNoSettingACookReads",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookTheClassSchemaHoldsNoSettingACookReads::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	const FBlake3Hash AsItIs = ClassSchema();
	FBlake3Hash UnderSource;
	{
		const FSetByCode Source(TEXT("a.RigLogic5.RepresentationPolicy"), TEXT("Source"));
		UnderSource = ClassSchema();
	}
	URL5Settings* Settings = GetMutableDefault<URL5Settings>();
	const int32 DefaultWas = Settings->FloatingPointType.Default;
	Settings->FloatingPointType.Default = static_cast<int32>(ERL5CookedFloatingPointType::HalfFloat);
	const FBlake3Hash UnderHalfFloat = ClassSchema();
	Settings->FloatingPointType.Default = DefaultWas;
	return TestTrue(TEXT("neither the console variable nor the setting changes the class schema"), AsItIs == UnderSource && AsItIs == UnderHalfFloat);
}

// The image extension declares three dependencies of a cook for a target: the console variable
// a.RigLogic5.RepresentationPolicy, the settings object URL5Settings, and the function hashing the RigLogic 5 revision
// its compiled units are dumped by, which the class schema does not hold, and what the cook resolved for the target.
// Counted, not named: no engine plugin reads a declared dependency back.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookTheImageExtensionDeclaresThreeDependencies,
	"RigLogic5.DNA3.Cook.TheImageExtensionDeclaresThreeDependenciesTheRigLogic5RevisionAmongThem",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookTheImageExtensionDeclaresThreeDependencies::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	const ITargetPlatform* Running = TargetPlatforms().GetRunningTargetPlatform();
	if (!TestNotNull(TEXT("the running platform's target"), Running))
	{
		return false;
	}
	const FRL5ImageExtension Extension;
	const TArray<UE::Cook::FCookDependency, TInlineAllocator<3>> Dependencies = Extension.GetCookDependencies(Running, EDNA3CookOutput::Image);
	return TestTrue(TEXT("the image extension declares three dependencies: the console variable, the settings object and the RigLogic 5 revision"), Dependencies.Num() == 3);
}

// A cook's save of a skeletal mesh's DNA3 user data writes the names record the image extension makes of the asset's
// whole image for the mesh, the same bytes whatever level the asset's cooked content names: the record is made from the
// source image and the mesh alone. A cooked load hands those bytes out, the mesh's record under the key a game takes,
// whose names map the mesh at every first LOD as Resolve maps them, every bone a joint of it. A save with no PreSave for
// its target writes none, and a cooked load of that keeps none, reading to its end.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookAMeshsUserDataCarriesTheNamesRecordAtEveryCookLevel,
	"RigLogic5.DNA3.Cook.AMeshsUserDataCarriesTheNamesRecordAtEveryCookLevel",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookAMeshsUserDataCarriesTheNamesRecordAtEveryCookLevel::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	FAnimNodeFixture Fixture;
	if (!Fixture.BuildMesh(*this, true, 2u))
	{
		return false;
	}
	UDNA3AssetUserData* UserData = Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>();
	const ITargetPlatform* Running = TargetPlatforms().GetRunningTargetPlatform();
	if (!TestNotNull(TEXT("the mesh's DNA3 user data"), UserData) || !TestNotNull(TEXT("the running platform's target"), Running))
	{
		return false;
	}
	TArray<uint8> Unprepared;
	const bool bUnprepared = CookSerialize(*UserData, Unprepared, Running);
	const TOptional<TSharedPtr<const TArray<uint8>>> NoneCarried = CookedMeshDataLoadedFrom(Unprepared, Fixture.Mesh.Get());
	TestTrue(TEXT("a save with no PreSave for its target writes no record, and a cooked load of it keeps none, reading to its end"),
		bUnprepared && NoneCarried.IsSet() && !NoneCarried.GetValue().IsValid());
	TArray<uint8> Record;
	for (const EDNA3CookedContent Level : {EDNA3CookedContent::Runtime, EDNA3CookedContent::Everything, EDNA3CookedContent::Compiled})
	{
		Fixture.Asset->CookedContent.Default = static_cast<int32>(Level);
		TArray<uint8> Saved;
		const bool bSaved = CookSave(*UserData, Saved, Running);
		const TOptional<TSharedPtr<const TArray<uint8>>> Carried = CookedMeshDataLoadedFrom(Saved, Fixture.Mesh.Get());
		const bool bCarried = bSaved && Carried.IsSet() && Carried.GetValue().IsValid() && !Carried.GetValue()->IsEmpty();
		if (bCarried && Record.IsEmpty())
		{
			Record = *Carried.GetValue();
		}
		TestTrue(*FString::Printf(TEXT("%s: the cooked load hands out the record, the same bytes at every level"), *StaticEnum<EDNA3CookedContent>()->GetNameStringByValue(static_cast<int64>(Level))),
			bCarried && *Carried.GetValue() == Record);
	}
	Fixture.Asset->CookedContent.Default = static_cast<int32>(EDNA3CookedContent::Runtime);
	const TSharedPtr<const FRL5MeshNames> Parsed = ParsedNamesRecordOf(Record, *Fixture.Asset, *Fixture.Mesh);
	if (!TestTrue(TEXT("the record is the mesh's under the key a game takes, and maps it at every first LOD as Resolve does"), Parsed.IsValid()))
	{
		return false;
	}
	const FRL5MeshNames::FJoint* Root = Parsed->Joints.FindByPredicate([](const FRL5MeshNames::FJoint& Joint)
	{
		return Joint.bRoot;
	});
	return TestTrue(TEXT("every bone is a joint of the record, the root joint on bone 0"),
		Parsed->Joints.Num() == Fixture.Mesh->GetRefSkeleton().GetNum() && Root != nullptr && Root->Bone == 0);
}

// Two platforms in one cook: each target's PreSave prepares its own record and each target's save writes it; a second
// PreSave for one target, its user data naming no asset then, replaces that target's record alone.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookTwoPlatformsCookAMeshsUserDataEachWithItsOwnRecord,
	"RigLogic5.DNA3.Cook.TwoPlatformsCookAMeshsUserDataEachWithItsOwnRecord",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookTwoPlatformsCookAMeshsUserDataEachWithItsOwnRecord::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	const TArray<ITargetPlatform*>& Platforms = TargetPlatforms().GetTargetPlatforms();
	if (Platforms.Num() < 2)
	{
		AddWarning(TEXT("skipped: the editor knows fewer than two target platforms"));
		return true;
	}
	FAnimNodeFixture Fixture;
	if (!Fixture.BuildMesh(*this, true, 2u))
	{
		return false;
	}
	UDNA3AssetUserData* UserData = Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>();
	if (!TestNotNull(TEXT("the mesh's DNA3 user data"), UserData))
	{
		return false;
	}
	PreSaveForCook(*UserData, Platforms[0]);
	PreSaveForCook(*UserData, Platforms[1]);
	TArray<uint8> First;
	TArray<uint8> Second;
	const bool bSaved = CookSerialize(*UserData, First, Platforms[0]) && CookSerialize(*UserData, Second, Platforms[1]);
	const TOptional<TSharedPtr<const TArray<uint8>>> OfFirst = CookedMeshDataLoadedFrom(First, Fixture.Mesh.Get());
	const TOptional<TSharedPtr<const TArray<uint8>>> OfSecond = CookedMeshDataLoadedFrom(Second, Fixture.Mesh.Get());
	TestTrue(TEXT("each platform's save writes its record, the same bytes, the mesh's"), bSaved && OfFirst.IsSet() && OfSecond.IsSet() && OfFirst.GetValue().IsValid()
		&& OfSecond.GetValue().IsValid() && *OfFirst.GetValue() == *OfSecond.GetValue() && ParsedNamesRecordOf(*OfFirst.GetValue(), *Fixture.Asset, *Fixture.Mesh).IsValid());
	UserData->DNA3Asset = nullptr;
	PreSaveForCook(*UserData, Platforms[0]);
	UserData->DNA3Asset = Fixture.Asset.Get();
	TArray<uint8> FirstAgain;
	TArray<uint8> SecondAgain;
	const bool bSavedAgain = CookSerialize(*UserData, FirstAgain, Platforms[0]) && CookSerialize(*UserData, SecondAgain, Platforms[1]);
	const TOptional<TSharedPtr<const TArray<uint8>>> OfFirstAgain = CookedMeshDataLoadedFrom(FirstAgain, Fixture.Mesh.Get());
	TestTrue(TEXT("behind the first platform's second PreSave, with no asset named, its save writes no record and the second's writes the same bytes as before"),
		bSavedAgain && OfFirstAgain.IsSet() && !OfFirstAgain.GetValue().IsValid() && SecondAgain == Second);
	return true;
}

// A cook's save of a mesh's DNA3 user data saved again for its target with no PreSave between, as the cooker's -DiffOnly
// and -IncrementalValidate passes save, writes the same record; behind ClearAllCachedCookedPlatformData a save writes
// none.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookAMeshsUserDataSavedAgainWithNoPreSaveWritesTheSameRecord,
	"RigLogic5.DNA3.Cook.AMeshsUserDataSavedAgainForItsTargetWithNoPreSaveWritesTheSameRecordUntilItsCookedDataIsCleared",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookAMeshsUserDataSavedAgainWithNoPreSaveWritesTheSameRecord::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	FAnimNodeFixture Fixture;
	if (!Fixture.BuildMesh(*this, true, 2u))
	{
		return false;
	}
	UDNA3AssetUserData* UserData = Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>();
	const ITargetPlatform* Running = TargetPlatforms().GetRunningTargetPlatform();
	if (!TestNotNull(TEXT("the mesh's DNA3 user data"), UserData) || !TestNotNull(TEXT("the running platform's target"), Running))
	{
		return false;
	}
	TArray<uint8> First;
	TArray<uint8> Again;
	const bool bSaved = CookSave(*UserData, First, Running) && CookSerialize(*UserData, Again, Running);
	const TOptional<TSharedPtr<const TArray<uint8>>> OfFirst = CookedMeshDataLoadedFrom(First, Fixture.Mesh.Get());
	TestTrue(TEXT("the first save writes the record and the save behind it, with no PreSave, the same bytes"),
		bSaved && OfFirst.IsSet() && OfFirst.GetValue().IsValid() && !OfFirst.GetValue()->IsEmpty() && Again == First);
	UserData->ClearAllCachedCookedPlatformData();
	TArray<uint8> Cleared;
	const bool bSavedCleared = CookSerialize(*UserData, Cleared, Running);
	const TOptional<TSharedPtr<const TArray<uint8>>> OfCleared = CookedMeshDataLoadedFrom(Cleared, Fixture.Mesh.Get());
	TestTrue(TEXT("behind ClearAllCachedCookedPlatformData a save writes no record"), bSavedCleared && OfCleared.IsSet() && !OfCleared.GetValue().IsValid());
	return true;
}

// A cooked load of a mesh's user data with no usable record keeps none, is no error and reads on to the export's end:
// the bytes of a package cooked by a build that wrote none (the tagged properties alone), an absent record, a layout
// byte other than 0 and 1, a layout byte of 0 with bytes behind it, a negative length, lengths short of the record and
// past the bytes, and every cut of a written record. A user data that
// held a record keeps none behind such a load. The layout byte a cook's save writes is the one the class schema holds.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookACookedLoadOfUserDataWithNoUsableRecordKeepsNone,
	"RigLogic5.DNA3.Cook.ACookedLoadOfUserDataWithNoUsableRecordKeepsNoneAndReadsToTheExportsEnd",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookACookedLoadOfUserDataWithNoUsableRecordKeepsNone::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	FAnimNodeFixture Fixture;
	if (!Fixture.BuildMesh(*this, true, 2u))
	{
		return false;
	}
	UDNA3AssetUserData* UserData = Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>();
	if (!TestNotNull(TEXT("the mesh's DNA3 user data"), UserData))
	{
		return false;
	}
	TArray<uint8> Saved;
	UDNA3AssetUserData* Holder = NewObject<UDNA3AssetUserData>(Fixture.Mesh.Get(), NAME_None, RF_Transient);
	const bool bLoaded = CookSave(*UserData, Saved) && LoadInto(*Holder, Saved, true);
	const TSharedPtr<const TArray<uint8>> Record = Holder->GetCookedMeshData();
	if (!TestTrue(TEXT("a cook's save writes a record a cooked load hands out"), bLoaded && Record.IsValid() && !Record->IsEmpty()))
	{
		return false;
	}
	// The layout byte, the length and the record end the export.
	const int32 LayoutAt = Saved.Num() - 1 - static_cast<int32>(sizeof(int32)) - Record->Num();
	const int32 LengthAt = LayoutAt + 1;
	TestTrue(TEXT("the layout byte the save writes is the one the class schema holds, 1"), Saved[LayoutAt] == 1u);
	const auto KeepsNone = [this, Holder, &Saved](const FString& What, TArray<uint8> Bytes)
	{
		TArray<uint8> Again = Saved;
		const bool bHeld = LoadInto(*Holder, Again, true) && Holder->GetCookedMeshData().IsValid();
		const bool bReadWhole = LoadInto(*Holder, Bytes, true);
		TestTrue(*FString::Printf(TEXT("%s: the load reads to the export's end with no error, and the user data that held a record keeps none"), *What),
			bHeld && bReadWhole && !Holder->GetCookedMeshData().IsValid());
	};
	KeepsNone(TEXT("the tagged properties alone"), SerializedState(*UserData));
	TArray<uint8> Absent(Saved.GetData(), LayoutAt + 1);
	Absent[LayoutAt] = 0;
	KeepsNone(TEXT("a layout byte of 0"), Absent);
	TArray<uint8> Zeroed = Saved;
	Zeroed[LayoutAt] = 0;
	KeepsNone(TEXT("a layout byte of 0 with the length and the record behind it"), Zeroed);
	TArray<uint8> OtherLayout = Saved;
	OtherLayout[LayoutAt] = 2;
	KeepsNone(TEXT("a layout byte of 2"), OtherLayout);
	for (const int32 Length : {-1, 0, Record->Num() - 1, Record->Num() + 1, MAX_int32})
	{
		TArray<uint8> Lying = Saved;
		FMemory::Memcpy(Lying.GetData() + LengthAt, &Length, sizeof(Length));
		KeepsNone(FString::Printf(TEXT("a length of %d"), Length), Lying);
	}
	for (int32 Cut = LayoutAt + 1; Cut < Saved.Num(); ++Cut)
	{
		KeepsNone(FString::Printf(TEXT("the bytes cut at %d of %d"), Cut, Saved.Num()), TArray<uint8>(Saved.GetData(), Cut));
	}
	Holder->MarkAsGarbage();
	return true;
}

// A cook's PlatformCookDependencies event on a mesh's DNA3 user data declares two save build dependencies: the image
// extension's function hashing the code the names record is made by, and the DNA3 asset's package, whose source bytes
// the record is made from. Its twin naming no asset declares none.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookAMeshsUserDataDeclaresTheRecordsCodeAndTheAssetsPackage,
	"RigLogic5.DNA3.Cook.AMeshsUserDataDeclaresTheRecordsCodeAndTheAssetsPackage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookAMeshsUserDataDeclaresTheRecordsCodeAndTheAssetsPackage::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	FAnimNodeFixture Fixture;
	if (!Fixture.BuildMesh(*this, true, 2u))
	{
		return false;
	}
	UDNA3AssetUserData* UserData = Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>();
	const ITargetPlatform* Running = TargetPlatforms().GetRunningTargetPlatform();
	if (!TestNotNull(TEXT("the mesh's DNA3 user data"), UserData) || !TestNotNull(TEXT("the running platform's target"), Running))
	{
		return false;
	}
	const auto Declared = [UserData, Running]()
	{
		FObjectSaveContextData SaveContextData;
		SaveContextData.TargetPlatform = Running;
		UE::Cook::FCookEventContext CookContext(SaveContextData);
		UserData->OnCookEvent(UE::Cook::ECookEvent::PlatformCookDependencies, CookContext);
		const TArray<UE::Cook::FCookDependency>* Saved = SaveContextData.BuildResultDependencies.Find(UE::Cook::BuildResult::NAME_Save);
		return Saved != nullptr ? *Saved : TArray<UE::Cook::FCookDependency>();
	};
	const TArray<UE::Cook::FCookDependency> Dependencies = Declared();
	const FName AssetPackage = Fixture.Asset->GetPackage()->GetFName();
	TestTrue(TEXT("the event declares the record's code and the asset's package, and no other"), Dependencies.Num() == 2
		&& Dependencies.ContainsByPredicate([](const UE::Cook::FCookDependency& Each) { return Each.GetType() == UE::Cook::ECookDependency::Function && Each.GetFunctionName() == FName(TEXT("HashMeshNamesRecordForm")); })
		&& Dependencies.ContainsByPredicate([AssetPackage](const UE::Cook::FCookDependency& Each) { return Each.GetType() == UE::Cook::ECookDependency::Package && Each.GetPackageName() == AssetPackage; }));
	UserData->DNA3Asset = nullptr;
	const TArray<UE::Cook::FCookDependency> OfNone = Declared();
	UserData->DNA3Asset = Fixture.Asset.Get();
	return TestTrue(TEXT("naming no asset, it declares none"), OfNone.IsEmpty());
}

// The user data's class schema is its base's, then the layout of its cooked form, 1, then what the editor's configuration
// appends for the class and its bases.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookTheUserDatasClassSchemaHoldsTheLayoutOfItsCookedForm,
	"RigLogic5.DNA3.Cook.TheUserDatasClassSchemaHoldsTheLayoutOfItsCookedForm",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookTheUserDatasClassSchemaHoldsTheLayoutOfItsCookedForm::RunTest(const FString& Parameters)
{
	FBlake3 OfTheClass;
	FAppendToClassSchemaContext ClassContext(&OfTheClass);
	UDNA3AssetUserData::StaticClass()->CallAppendToClassSchema(ClassContext);
	FBlake3 OfTheBaseAndTheLayout;
	FAppendToClassSchemaContext BaseContext(&OfTheBaseAndTheLayout);
	UObject::AppendToClassSchema(BaseContext);
	const uint8 Layout = 1;
	BaseContext.Update(&Layout, sizeof(Layout));
	for (const UClass* Class = UDNA3AssetUserData::StaticClass(); Class != nullptr; Class = Class->GetSuperClass())
	{
		FString Configured;
		if (GConfig->GetString(TEXT("AppendToClassSchema"), *Class->GetPathName(), Configured, GEditorIni))
		{
			Configured.TrimStartAndEndInline();
			if (!Configured.IsEmpty())
			{
				BaseContext.Update(*Configured, sizeof(**Configured) * Configured.Len());
			}
		}
	}
	return TestTrue(TEXT("the class schema holds the layout of the cooked form"), OfTheClass.Finalize() == OfTheBaseAndTheLayout.Finalize());
}

// The image extension's cook dependency function, run over the arguments a cook for a target records, hashes what the
// cook resolves for that target: equal for two targets whose resolved floating point type, model, game's instruction set
// and cooked instruction set are equal, the editor's and a game's of one platform or two platforms set alike; different
// where one of them differs. Over explicit resolved values, as no seam moves the platform table with the settings
// unchanged, a change of any one of the four moves the hash.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SettingsTheCookDependencyHashesWhatTheCookResolved,
	"RigLogic5.RL5.Settings.TheCookDependencyHashesWhatTheCookResolvesForItsTarget",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SettingsTheCookDependencyHashesWhatTheCookResolved::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	const ITargetPlatform* Running = TargetPlatforms().GetRunningTargetPlatform();
	const ITargetPlatform* Game = GameTarget();
	if (!TestNotNull(TEXT("the running platform's target"), Running) || !TestNotNull(TEXT("a game's target of the running platform"), Game))
	{
		return false;
	}
	const FRL5ImageExtension Extension;
	const auto HashFor = [&Extension](const ITargetPlatform* Target)
	{
		const TArray<UE::Cook::FCookDependency, TInlineAllocator<3>> Dependencies = Extension.GetCookDependencies(Target, EDNA3CookOutput::Image);
		const UE::Cook::FCookDependency* Function = Dependencies.FindByPredicate([](const UE::Cook::FCookDependency& Each)
		{
			return Each.GetType() == UE::Cook::ECookDependency::Function;
		});
		return Function != nullptr ? HashThrough([Function](UE::Cook::FCookDependencyContext& Context) { FRL5ImageExtension::HashCookDependency(Function->GetFunctionArgs(), Context); })
			: TOptional<FBlake3Hash>();
	};
	const auto Resolves = [](const ITargetPlatform* Target)
	{
		const FRL5Configuration Dumped = FRL5ImageExtension::GetDumpConfiguration(n2io::PersistentId(), Target);
		const FRL5Configuration Carried = FRL5Configuration(n2io::PersistentId(), Target);
		return TArray<uint8>{static_cast<uint8>(Dumped.FloatingPointType), static_cast<uint8>(Carried.FloatingPointModel), static_cast<uint8>(Carried.InstructionSet),
			static_cast<uint8>(Dumped.InstructionSet)};
	};
	const TOptional<FBlake3Hash> OfRunning = HashFor(Running);
	const TOptional<FBlake3Hash> OfGame = HashFor(Game);
	TestTrue(*FString::Printf(TEXT("%s and %s, named apart, resolve alike and hash alike"), *Running->PlatformName(), *Game->PlatformName()),
		Running->PlatformName() != Game->PlatformName() && Resolves(Running) == Resolves(Game) && OfRunning.IsSet() && OfRunning == OfGame);

	const ITargetPlatform* const Other = OtherPlatformOfTheFamiliesOf(Running);
	if (Other == nullptr)
	{
		AddWarning(TEXT("two platforms not run: the editor knows no target platform of another ini platform whose build runs the running one's families"));
	}
	else
	{
		URL5Settings* Settings = GetMutableDefault<URL5Settings>();
		const FPerPlatformRL5FloatingPointType TypeWas = Settings->FloatingPointType;
		const FPerPlatformRL5FloatingPointModel ModelWas = Settings->FloatingPointModel;
		const FPerPlatformRL5InstructionSet InstructionSetWas = Settings->InstructionSet;
		const FPerPlatformRL5JointsLayout LayoutWas = Settings->JointsLayout;
		Settings->FloatingPointType = FPerPlatformRL5FloatingPointType();
		Settings->FloatingPointType.Default = static_cast<int32>(ERL5CookedFloatingPointType::Float);
		Settings->FloatingPointModel = FPerPlatformRL5FloatingPointModel();
		Settings->FloatingPointModel.Default = static_cast<int32>(ERL5FloatingPointModel::Precise);
		Settings->InstructionSet = FPerPlatformRL5InstructionSet();
		Settings->InstructionSet.Default = static_cast<int32>(ERL5InstructionSet::AVX);
		Settings->JointsLayout = FPerPlatformRL5JointsLayout();
		Settings->JointsLayout.Default = static_cast<int32>(ERL5CookedJointsLayout::SixteenRows);
		const TOptional<FBlake3Hash> Alike = HashFor(Running);
		TestTrue(*FString::Printf(TEXT("%s and %s set alike resolve alike and hash alike"), *Running->PlatformName(), *Other->PlatformName()),
			Resolves(Running) == Resolves(Other) && Alike.IsSet() && Alike == HashFor(Other));
		const FName OtherName(*Other->IniPlatformName());
		Settings->FloatingPointModel.PerPlatform.Add(OtherName, static_cast<int32>(ERL5FloatingPointModel::Fast));
		TestTrue(TEXT("the floating point model resolved apart: hashed apart"), HashFor(Other).IsSet() && HashFor(Other) != Alike);
		Settings->FloatingPointModel.PerPlatform.Remove(OtherName);
		Settings->InstructionSet.PerPlatform.Add(OtherName, static_cast<int32>(ERL5InstructionSet::SSE));
		TestTrue(TEXT("the game's instruction set resolved apart: hashed apart"), HashFor(Other).IsSet() && HashFor(Other) != Alike);
		Settings->InstructionSet.PerPlatform.Remove(OtherName);
		Settings->JointsLayout.PerPlatform.Add(OtherName, static_cast<int32>(ERL5CookedJointsLayout::EightRows));
		TestTrue(TEXT("the cooked instruction set resolved apart: hashed apart"), HashFor(Other).IsSet() && HashFor(Other) != Alike);
		Settings->FloatingPointType = TypeWas;
		Settings->FloatingPointModel = ModelWas;
		Settings->InstructionSet = InstructionSetWas;
		Settings->JointsLayout = LayoutWas;
	}

	const FRL5Configuration Dumped = FRL5ImageExtension::GetDumpConfiguration(n2io::PersistentId(), Running);
	const FRL5Configuration Carried = FRL5Configuration(n2io::PersistentId(), Running);
	const auto HashOf = [](const FRL5Configuration& Dump, const FRL5Configuration& Carry)
	{
		return HashThrough([&Dump, &Carry](UE::Cook::FCookDependencyContext& Context) { FRL5ImageExtension::HashCookResolution(Dump, Carry, Context); });
	};
	const TOptional<FBlake3Hash> AsResolved = HashOf(Dumped, Carried);
	TestTrue(TEXT("the same resolved values hash alike"), AsResolved.IsSet() && AsResolved == HashOf(FRL5Configuration(Dumped), FRL5Configuration(Carried)));
	FRL5Configuration Moved = Dumped;
	Moved.FloatingPointType = Dumped.FloatingPointType == ERL5FloatingPointType::Float ? ERL5FloatingPointType::HalfFloat : ERL5FloatingPointType::Float;
	TestTrue(TEXT("another floating point type: another hash"), HashOf(Moved, Carried) != AsResolved);
	Moved = Dumped;
	Moved.InstructionSet = Dumped.InstructionSet == ERL5InstructionSet::AVX ? ERL5InstructionSet::SSE : ERL5InstructionSet::AVX;
	TestTrue(TEXT("another cooked instruction set: another hash"), HashOf(Moved, Carried) != AsResolved);
	Moved = Carried;
	Moved.FloatingPointModel = Carried.FloatingPointModel == ERL5FloatingPointModel::Fast ? ERL5FloatingPointModel::Precise : ERL5FloatingPointModel::Fast;
	TestTrue(TEXT("another floating point model: another hash"), HashOf(Dumped, Moved) != AsResolved);
	Moved = Carried;
	Moved.InstructionSet = Carried.InstructionSet == ERL5InstructionSet::AVX ? ERL5InstructionSet::SSE : ERL5InstructionSet::AVX;
	TestTrue(TEXT("another game's instruction set: another hash"), HashOf(Dumped, Moved) != AsResolved);
	return true;
}

// The asset's cooked-content dependency, run over the arguments a cook for a target records, hashes the level the cook
// keeps, never the stated value alone: a game's target hashes each level apart, a value naming no level as Runtime, and
// a level stated for the platform's group as that level; the editor's target, which keeps everything, hashes every
// stated value as a game's Everything. A cook for a target declares it beside the image extension's own.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookTheCookedContentDependencyHashesTheLevelKept,
	"RigLogic5.DNA3.Cook.TheCookedContentDependencyHashesTheLevelTheCookKeepsForItsTarget",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookTheCookedContentDependencyHashesTheLevelKept::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	const ITargetPlatform* Running = TargetPlatforms().GetRunningTargetPlatform();
	const ITargetPlatform* Game = GameTarget();
	if (!TestNotNull(TEXT("the running platform's target"), Running) || !TestNotNull(TEXT("a game's target of the running platform"), Game))
	{
		return false;
	}
	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	const FName PlatformName(*Game->IniPlatformName());
	const auto HashAt = [Asset](const ITargetPlatform* Target, FName Platform, int32 Stated)
	{
		Asset->CookedContent = FPerPlatformDNA3CookedContent();
		Asset->CookedContent.PerPlatform.Add(Platform, Stated);
		return HashThrough([Asset, Target](UE::Cook::FCookDependencyContext& Context) { FDNA3AssetTestSeam::HashCookedContentDependency(*Asset, Target, Context); });
	};
	constexpr int32 NoLevel = 7;
	const TOptional<FBlake3Hash> GameRuntime = HashAt(Game, PlatformName, static_cast<int32>(EDNA3CookedContent::Runtime));
	const TOptional<FBlake3Hash> GameEverything = HashAt(Game, PlatformName, static_cast<int32>(EDNA3CookedContent::Everything));
	const TOptional<FBlake3Hash> GameCompiled = HashAt(Game, PlatformName, static_cast<int32>(EDNA3CookedContent::Compiled));
	TestTrue(TEXT("a game's target hashes each level apart"), GameRuntime.IsSet() && GameEverything.IsSet() && GameCompiled.IsSet() && GameRuntime != GameEverything
		&& GameRuntime != GameCompiled && GameEverything != GameCompiled);
	TestTrue(TEXT("a game's target hashes a value naming no level as Runtime"), HashAt(Game, PlatformName, NoLevel) == GameRuntime);
	const FName Group = FDataDrivenPlatformInfoRegistry::GetPlatformInfo(PlatformName).PlatformGroupName;
	if (Group != NAME_None)
	{
		TestTrue(*FString::Printf(TEXT("a game's target hashes Compiled units only stated for its group, %s, as Compiled units only"), *Group.ToString()),
			HashAt(Game, Group, static_cast<int32>(EDNA3CookedContent::Compiled)) == GameCompiled);
	}
	TestTrue(TEXT("the editor's target hashes every stated value as a game's Everything"), HashAt(Running, PlatformName, static_cast<int32>(EDNA3CookedContent::Runtime)) == GameEverything
		&& HashAt(Running, PlatformName, static_cast<int32>(EDNA3CookedContent::Compiled)) == GameEverything && HashAt(Running, PlatformName, NoLevel) == GameEverything);

	FObjectSaveContextData SaveContextData;
	SaveContextData.TargetPlatform = Game;
	UE::Cook::FCookEventContext CookContext(SaveContextData);
	Asset->OnCookEvent(UE::Cook::ECookEvent::PlatformCookDependencies, CookContext);
	const TArray<UE::Cook::FCookDependency>* Declared = SaveContextData.BuildResultDependencies.Find(UE::Cook::BuildResult::NAME_Save);
	const SIZE_T NumFunctions = Declared != nullptr ? Algo::CountIf(*Declared, [](const UE::Cook::FCookDependency& Each) { return Each.GetType() == UE::Cook::ECookDependency::Function; }) : 0u;
	TestTrue(TEXT("a cook for a game's target declares four save dependencies, two of them functions: the asset's level and the image extension's three"),
		Declared != nullptr && Declared->Num() == 4 && NumFunctions == 2u);
	Asset->MarkAsGarbage();
	return true;
}

// The cooker routes NeedsCook to a native class's default object on task threads (a save under
// Cook.AllowMultithreadedSave): the DNA3 asset's and the user data's answer it there, leaving the decision as they found
// it, with no read of the image extension or other state the game thread owns.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookTheNeedsCookEventOnATaskThreadReadsNoImageExtension,
	"RigLogic5.DNA3.Cook.TheNeedsCookEventOnATaskThreadReadsNoImageExtension",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookTheNeedsCookEventOnATaskThreadReadsNoImageExtension::RunTest(const FString& Parameters)
{
	UObject* const Defaults[] = {GetMutableDefault<UDNA3Asset>(), GetMutableDefault<UDNA3AssetUserData>()};
	const bool bLeftAsFound = Async(EAsyncExecution::Thread, [&Defaults]()
	{
		bool bAll = true;
		for (UObject* Default : Defaults)
		{
			FObjectSaveContextData SaveContextData;
			UE::Cook::FCookEventContext CookContext(SaveContextData);
			// Decided ahead: UObject's own answer, which asks the target platform, is not reached.
			CookContext.SetNeedsCook(UE::Cook::ENeedsCook::Yes);
			Default->OnCookEvent(UE::Cook::ECookEvent::NeedsCook, CookContext);
			bAll = bAll && CookContext.GetNeedsCook() == UE::Cook::ENeedsCook::Yes;
		}
		return bAll;
	}).Get();
	return TestTrue(TEXT("each class default object answers NeedsCook on a task thread, the decision as it was"), bLeftAsFound);
}

// A console variable that overrides an enum takes an enumerator's name, its short one or its full one; empty, it overrides
// nothing.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SettingsAConsoleVariableTakesAnEnumeratorsName,
	"RigLogic5.RL5.Settings.AConsoleVariableTakesAnEnumeratorsName",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SettingsAConsoleVariableTakesAnEnumeratorsName::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	const UEnum& Residency = *StaticEnum<EDNA3ResidencyPolicy>();
	TestEqual(TEXT("a short name"), UE::RL5Module::Private::EnumeratorValueOf(Residency, TEXT("Eager")), static_cast<int64>(EDNA3ResidencyPolicy::Eager));
	TestEqual(TEXT("a full name"), UE::RL5Module::Private::EnumeratorValueOf(Residency, TEXT("EDNA3ResidencyPolicy::OnDemand")), static_cast<int64>(EDNA3ResidencyPolicy::OnDemand));
	TestEqual(TEXT("empty: no override"), UE::RL5Module::Private::EnumeratorValueOf(Residency, FString()), static_cast<int64>(INDEX_NONE));
	{
		const FSetByCode Source(TEXT("a.RigLogic5.RepresentationPolicy"), TEXT("Source"));
		TestTrue(TEXT("the representation policy by its name: Source"), UE::RL5Module::Private::RepresentationPolicy() == rl5::UnitRepresentation::Source);
	}
	{
		const FSetByCode Compiled(TEXT("a.RigLogic5.RepresentationPolicy"), TEXT("Compiled"));
		TestTrue(TEXT("and Compiled"), UE::RL5Module::Private::RepresentationPolicy() == rl5::UnitRepresentation::Compiled);
	}
	return true;
}

// The instruction set and the three pruning thresholds of URL5Settings are those of the configuration every rig is made
// with, and its bStreamInEditor is a.RigLogic5.StreamInEditor's value at the project setting's priority.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SettingsEachSettingReachesTheConfigurationARigIsMadeWith,
	"RigLogic5.RL5.Settings.EachSettingReachesTheConfigurationARigIsMadeWith",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SettingsEachSettingReachesTheConfigurationARigIsMadeWith::RunTest(const FString& Parameters)
{
	URL5Settings* Settings = GetMutableDefault<URL5Settings>();
	const FPerPlatformRL5InstructionSet InstructionSetWas = Settings->InstructionSet;
	const float TranslationWas = Settings->TranslationPruningThreshold;
	const float RotationWas = Settings->RotationPruningThreshold;
	const float ScaleWas = Settings->ScalePruningThreshold;
	const bool bStreamInEditorWas = Settings->bStreamInEditor;
	Settings->InstructionSet = FPerPlatformRL5InstructionSet();
	Settings->InstructionSet.Default = static_cast<int32>(ERL5InstructionSet::Scalar);
	Settings->TranslationPruningThreshold = 0.5f;
	Settings->RotationPruningThreshold = 0.25f;
	Settings->ScalePruningThreshold = 0.125f;
	Settings->bStreamInEditor = !bStreamInEditorWas;
	const FRL5Configuration Configuration = FRL5Configuration(n2io::PersistentId(), nullptr);
	TestTrue(TEXT("the instruction set and the pruning thresholds are the settings'"), Configuration.InstructionSet == ERL5InstructionSet::Scalar
		&& Configuration.TranslationPruningThreshold == 0.5f && Configuration.RotationPruningThreshold == 0.25f && Configuration.ScalePruningThreshold == 0.125f);
	Settings->SetConsoleVariableDefaults();
	const IConsoleVariable* Streams = IConsoleManager::Get().FindConsoleVariable(TEXT("a.RigLogic5.StreamInEditor"));
	TestTrue(TEXT("bStreamInEditor is the console variable's value"), Streams != nullptr && Streams->GetBool() == !bStreamInEditorWas);
	Settings->InstructionSet = InstructionSetWas;
	Settings->TranslationPruningThreshold = TranslationWas;
	Settings->RotationPruningThreshold = RotationWas;
	Settings->ScalePruningThreshold = ScaleWas;
	Settings->bStreamInEditor = bStreamInEditorWas;
	Settings->SetConsoleVariableDefaults();
	return true;
}

// The floating point model, the instruction set and the joints block layout resolve for each platform from that
// platform's own value: two platforms, two values each; a platform with none takes the default, Any states its processor
// family's set and Automatic AVX for the running x64 platform, where a named AVX512 stands; Follow the Cooking Machine
// states the set a rig made on the cooking machine runs, the running platform's.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SettingsEachPerPlatformSettingResolvesForItsPlatform,
	"RigLogic5.RL5.Settings.EachPerPlatformSettingResolvesForItsPlatform",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SettingsEachPerPlatformSettingResolvesForItsPlatform::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	const ITargetPlatform* Running = TargetPlatforms().GetRunningTargetPlatform();
	if (!TestNotNull(TEXT("the running platform's target"), Running))
	{
		return false;
	}
	const ITargetPlatform* const Other = OtherPlatformOfTheFamiliesOf(Running);
	if (Other == nullptr)
	{
		AddWarning(TEXT("skipped: the editor knows no target platform of another ini platform whose build runs the running one's families"));
		return true;
	}
	URL5Settings* Settings = GetMutableDefault<URL5Settings>();
	const FPerPlatformRL5FloatingPointModel ModelWas = Settings->FloatingPointModel;
	const FPerPlatformRL5InstructionSet InstructionSetWas = Settings->InstructionSet;
	const FPerPlatformRL5JointsLayout LayoutWas = Settings->JointsLayout;
	Settings->FloatingPointModel = FPerPlatformRL5FloatingPointModel();
	Settings->InstructionSet = FPerPlatformRL5InstructionSet();
	Settings->JointsLayout = FPerPlatformRL5JointsLayout();
	const FRL5ImageExtension Extension;
	const FName RunningName(*Running->IniPlatformName());
	const FName OtherName(*Other->IniPlatformName());
	const bool bRunningX64 = Running->IniPlatformName() == TEXT("Windows") || Running->IniPlatformName() == TEXT("Linux");
	const FRL5Configuration Unset = FRL5Configuration(n2io::PersistentId(), Running);
	TestTrue(TEXT("a platform with no value of its own: Precise, and Any its processor family's set, AVX on x64, NEON on Arm"),
		Unset.FloatingPointModel == ERL5FloatingPointModel::Precise && Unset.InstructionSet == (bRunningX64 ? ERL5InstructionSet::AVX : ERL5InstructionSet::NEON));
	if (bRunningX64)
	{
		TestTrue(TEXT("Automatic on the running x64 platform: the 16-row layout, AVX's"),
			Extension.GetDumpConfiguration(n2io::PersistentId(), Running).InstructionSet == ERL5InstructionSet::AVX);
		Settings->InstructionSet.PerPlatform.Add(RunningName, static_cast<int32>(ERL5InstructionSet::AVX512));
		TestTrue(TEXT("AVX512 named on the running x64 platform, wider than its family's set: AVX512"),
			FRL5Configuration(n2io::PersistentId(), Running).InstructionSet == ERL5InstructionSet::AVX512);
	}
	Settings->FloatingPointModel.PerPlatform.Add(RunningName, static_cast<int32>(ERL5FloatingPointModel::Fast));
	Settings->FloatingPointModel.PerPlatform.Add(OtherName, static_cast<int32>(ERL5FloatingPointModel::Precise));
	Settings->InstructionSet.PerPlatform.Add(RunningName, static_cast<int32>(ERL5InstructionSet::SSE));
	Settings->InstructionSet.PerPlatform.Add(OtherName, static_cast<int32>(ERL5InstructionSet::AVX));
	Settings->JointsLayout.PerPlatform.Add(RunningName, static_cast<int32>(ERL5CookedJointsLayout::EightRows));
	Settings->JointsLayout.PerPlatform.Add(OtherName, static_cast<int32>(ERL5CookedJointsLayout::FollowTheCookingMachine));
	const FRL5Configuration OfRunning = FRL5Configuration(n2io::PersistentId(), Running);
	const FRL5Configuration OfOther = FRL5Configuration(n2io::PersistentId(), Other);
	TestTrue(*FString::Printf(TEXT("the floating point model: Fast for %s, Precise for %s"), *Running->PlatformName(), *Other->PlatformName()),
		OfRunning.FloatingPointModel == ERL5FloatingPointModel::Fast && OfOther.FloatingPointModel == ERL5FloatingPointModel::Precise);
	TestTrue(*FString::Printf(TEXT("the instruction set: SSE for %s, AVX for %s"), *Running->PlatformName(), *Other->PlatformName()),
		OfRunning.InstructionSet == ERL5InstructionSet::SSE && OfOther.InstructionSet == ERL5InstructionSet::AVX);
	const FRL5Configuration DumpForRunning = Extension.GetDumpConfiguration(n2io::PersistentId(), Running);
	const FRL5Configuration DumpForOther = Extension.GetDumpConfiguration(n2io::PersistentId(), Other);
	// 8 rows are NEON's where the running platform's build runs Arm, SSE's otherwise.
	const ERL5InstructionSet EightRows = URL5Settings::OfTargetBuild(RunningName).bArm ? ERL5InstructionSet::NEON : ERL5InstructionSet::SSE;
	TestTrue(*FString::Printf(TEXT("the stated set: 8 rows, %s, for %s, the set a rig made on the cooking machine runs for %s, %s's SSE as this machine runs it"),
		*StaticEnum<ERL5InstructionSet>()->GetNameStringByValue(static_cast<int64>(EightRows)), *Running->PlatformName(), *Other->PlatformName(), *Running->PlatformName()),
		DumpForRunning.InstructionSet == EightRows && DumpForOther.InstructionSet == OfRunning.Resolved().InstructionSet);
	TestTrue(TEXT("a cook states a set, never Any"), DumpForRunning.InstructionSet != ERL5InstructionSet::Any && DumpForOther.InstructionSet != ERL5InstructionSet::Any);
	TestTrue(TEXT("a cook for either platform dumps under the default floating point model"),
		DumpForRunning.FloatingPointModel == FRL5Configuration().FloatingPointModel && DumpForOther.FloatingPointModel == FRL5Configuration().FloatingPointModel);
	Settings->FloatingPointModel = ModelWas;
	Settings->InstructionSet = InstructionSetWas;
	Settings->JointsLayout = LayoutWas;
	return true;
}

// Every platform the engine names has an entry, and with no value of its own its settings state what its build restores:
// Half Float only where its build holds half floats, Half Float named included; NEON for its game, under Automatic and
// under 8 Rows where it runs Arm, a platform that also runs x86 included; an x86 set where
// it runs x86 alone; Scalar where it runs neither. A set named for its game stands only where its build runs the set's
// family.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SettingsEveryPlatformStatesWhatItsBuildRestores,
	"RigLogic5.RL5.Settings.EveryPlatformTheEngineNamesStatesWhatItsBuildRestores",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SettingsEveryPlatformStatesWhatItsBuildRestores::RunTest(const FString& Parameters)
{
	URL5Settings* Settings = GetMutableDefault<URL5Settings>();
	const FPerPlatformRL5FloatingPointType FloatingPointTypeWas = Settings->FloatingPointType;
	const FPerPlatformRL5InstructionSet InstructionSetWas = Settings->InstructionSet;
	const FPerPlatformRL5JointsLayout LayoutWas = Settings->JointsLayout;
	Settings->FloatingPointType = FPerPlatformRL5FloatingPointType();
	Settings->InstructionSet = FPerPlatformRL5InstructionSet();
	Settings->JointsLayout = FPerPlatformRL5JointsLayout();
	int32 NumJudged = 0;
	for (const FDataDrivenPlatformInfo* Info : FDataDrivenPlatformInfoRegistry::GetSortedPlatformInfos(EPlatformInfoType::TruePlatformsOnly))
	{
		const FName Platform = Info->IniPlatformName;
		const FString Name = Platform.ToString();
		const TOptional<FRL5TargetBuild> Found = URL5Settings::FindTargetBuild(Platform);
		if (!TestTrue(*FString::Printf(TEXT("%s has an entry"), *Name), Found.IsSet()))
		{
			continue;
		}
		++NumJudged;
		const FRL5TargetBuild Build = Found.GetValue();
		const ERL5FloatingPointType Auto = Settings->GetFloatingPointType(Platform);
		Settings->FloatingPointType.PerPlatform.Add(Platform, static_cast<int32>(ERL5CookedFloatingPointType::HalfFloat));
		const ERL5FloatingPointType Named = Settings->GetFloatingPointType(Platform);
		Settings->FloatingPointType = FPerPlatformRL5FloatingPointType();
		TestTrue(*FString::Printf(TEXT("%s: Half Float under Auto only where its build holds half floats"), *Name),
			Auto == ERL5FloatingPointType::Float || Build.bHalfFloats);
		TestTrue(*FString::Printf(TEXT("%s: Half Float named states half floats exactly where its build holds them"), *Name),
			(Named == ERL5FloatingPointType::HalfFloat) == Build.bHalfFloats);
		const ERL5InstructionSet Game = Settings->GetInstructionSet(Platform);
		const ERL5InstructionSet Automatic = Settings->GetCookedInstructionSet(Platform);
		Settings->JointsLayout.PerPlatform.Add(Platform, static_cast<int32>(ERL5CookedJointsLayout::EightRows));
		const ERL5InstructionSet EightRows = Settings->GetCookedInstructionSet(Platform);
		Settings->JointsLayout = FPerPlatformRL5JointsLayout();
		if (Build.bArm)
		{
			TestTrue(*FString::Printf(TEXT("%s runs Arm: NEON for its game, under Automatic and under 8 Rows"), *Name),
				Game == ERL5InstructionSet::NEON && Automatic == ERL5InstructionSet::NEON && EightRows == ERL5InstructionSet::NEON);
		}
		else if (Build.bX86)
		{
			TestTrue(*FString::Printf(TEXT("%s runs x86 alone: AVX for its game and under Automatic, SSE under 8 Rows"), *Name),
				Game == ERL5InstructionSet::AVX && Automatic == ERL5InstructionSet::AVX && EightRows == ERL5InstructionSet::SSE);
		}
		else
		{
			TestTrue(*FString::Printf(TEXT("%s runs neither family: Scalar for its game and under Automatic"), *Name),
				Game == ERL5InstructionSet::Scalar && Automatic == ERL5InstructionSet::Scalar);
		}
		const auto GameNamed = [Settings, Platform](ERL5InstructionSet Set)
		{
			Settings->InstructionSet.PerPlatform.Add(Platform, static_cast<int32>(Set));
			const ERL5InstructionSet Resolved = Settings->GetInstructionSet(Platform);
			Settings->InstructionSet = FPerPlatformRL5InstructionSet();
			return Resolved;
		};
		TestTrue(*FString::Printf(TEXT("%s: SSE and AVX named stand where its build runs x86, else are its game's as under Any"), *Name),
			GameNamed(ERL5InstructionSet::SSE) == (Build.bX86 ? ERL5InstructionSet::SSE : Game) && GameNamed(ERL5InstructionSet::AVX) == (Build.bX86 ? ERL5InstructionSet::AVX : Game));
		TestTrue(*FString::Printf(TEXT("%s: NEON named stands where its build runs Arm, else is its game's as under Any"), *Name),
			GameNamed(ERL5InstructionSet::NEON) == (Build.bArm ? ERL5InstructionSet::NEON : Game));
	}
	Settings->FloatingPointType = FloatingPointTypeWas;
	Settings->InstructionSet = InstructionSetWas;
	Settings->JointsLayout = LayoutWas;
	return TestTrue(TEXT("the engine names a platform"), NumJudged > 0);
}

// The running platform's entry states what this build compiled: a half-float request resolves to half floats exactly where
// the entry holds them, and the resolved set is of a family the entry runs. A machine that resolves Scalar shows neither.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SettingsTheRunningPlatformsBuildHoldsWhatItsEntryStates,
	"RigLogic5.RL5.Settings.TheRunningPlatformsBuildHoldsWhatItsEntryStates",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SettingsTheRunningPlatformsBuildHoldsWhatItsEntryStates::RunTest(const FString& Parameters)
{
	const FName Running(FPlatformProperties::IniPlatformName());
	const TOptional<FRL5TargetBuild> Found = URL5Settings::FindTargetBuild(Running);
	if (!TestTrue(*FString::Printf(TEXT("the running platform %s has an entry"), *Running.ToString()), Found.IsSet()))
	{
		return false;
	}
	FRL5Configuration Request;
	Request.InstructionSet = ERL5InstructionSet::Any;
	Request.FloatingPointType = ERL5FloatingPointType::HalfFloat;
	const FRL5Configuration Resolved = Request.Resolved();
	if (Resolved.InstructionSet == ERL5InstructionSet::Scalar)
	{
		AddWarning(TEXT("skipped: this machine resolves Scalar, which loads no half float and is of no family"));
		return true;
	}
	const FRL5TargetBuild Build = Found.GetValue();
	TestTrue(TEXT("a half-float request resolves to half floats exactly where the entry holds them"),
		(Resolved.FloatingPointType == ERL5FloatingPointType::HalfFloat) == Build.bHalfFloats);
	TestTrue(*FString::Printf(TEXT("the resolved set %s is of a family the entry runs"), *StaticEnum<ERL5InstructionSet>()->GetNameStringByValue(static_cast<int64>(Resolved.InstructionSet))),
		Resolved.InstructionSet == ERL5InstructionSet::NEON ? Build.bArm : Build.bX86);
	return true;
}

// A cook for the running platform carries the floating point type, model and instruction set the settings give it; a
// game's load reads them back with every setting returned to its own, and its rig runs the kernels a rig made under them
// runs. An editor reads an asset no cook wrote under the running platform's settings.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsACookedAssetCarriesTheRunTimeValues,
	"RigLogic5.RL5.CompiledUnits.ACookedAssetCarriesTheRunTimeValuesTheCookResolvedAndAGameReadsThemBack",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsACookedAssetCarriesTheRunTimeValues::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const ITargetPlatform* Running = TargetPlatforms().GetRunningTargetPlatform();
	if (!Rig.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs) || !TestNotNull(TEXT("the running platform's target"), Running))
	{
		return false;
	}
	URL5Settings* Settings = GetMutableDefault<URL5Settings>();
	const FPerPlatformRL5FloatingPointType TypeWas = Settings->FloatingPointType;
	const FPerPlatformRL5FloatingPointModel ModelWas = Settings->FloatingPointModel;
	const FPerPlatformRL5InstructionSet InstructionSetWas = Settings->InstructionSet;
	const FPerPlatformRL5JointsLayout LayoutWas = Settings->JointsLayout;
	const FName RunningName(*Running->IniPlatformName());
	Settings->JointsLayout = FPerPlatformRL5JointsLayout();
	Settings->JointsLayout.PerPlatform.Add(RunningName, static_cast<int32>(ERL5CookedJointsLayout::SixteenRows));
	const FSetByCode Representation(TEXT("a.RigLogic5.RepresentationPolicy"), TEXT("Compiled"));
	Settings->FloatingPointType = FPerPlatformRL5FloatingPointType();
	Settings->FloatingPointType.PerPlatform.Add(RunningName, static_cast<int32>(ERL5CookedFloatingPointType::Float));
	Settings->FloatingPointModel = FPerPlatformRL5FloatingPointModel();
	Settings->FloatingPointModel.PerPlatform.Add(RunningName, static_cast<int32>(ERL5FloatingPointModel::Fast));
	Settings->InstructionSet = FPerPlatformRL5InstructionSet();
	Settings->InstructionSet.PerPlatform.Add(RunningName, static_cast<int32>(ERL5InstructionSet::SSE));
	FRL5Configuration Expected = FRL5Configuration(n2io::PersistentId());
	Expected.FloatingPointType = ERL5FloatingPointType::Float;
	Expected.FloatingPointModel = ERL5FloatingPointModel::Fast;
	Expected.InstructionSet = ERL5InstructionSet::SSE;
	UDNA3Asset* Source = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	TArray<uint8> Cooked;
	const bool bCooked = Source->Import(Rig.Image.ToSharedRef()) && CookSave(*Source, Cooked, Running);
	const TOptional<FRL5Configuration> InTheEditor = FRL5Configuration::OfAsset(*Source, Running);
	TestTrue(TEXT("an editor reads an asset no cook wrote under the running platform's settings"),
		InTheEditor.IsSet() && InTheEditor->ToCookedConfiguration() == Expected.ToCookedConfiguration());
	Source->MarkAsGarbage();
	Settings->FloatingPointType = TypeWas;
	Settings->FloatingPointModel = ModelWas;
	Settings->InstructionSet = InstructionSetWas;
	Settings->JointsLayout = LayoutWas;
	if (!TestTrue(TEXT("a cook saves the asset"), bCooked))
	{
		return false;
	}
	const FStreamInEditor AsAGame;
	UDNA3Asset* InAGame = LoadFrom(Cooked, true);
	TestTrue(TEXT("the cooked package carries Float, Fast and SSE"), InAGame->GetCookedConfiguration() == Expected.ToCookedConfiguration());
	const TOptional<FRL5Configuration> Read = FRL5Configuration::OfAsset(*InAGame, nullptr);
	TestTrue(TEXT("a game's read of the cooked asset is the three values, the settings returned to their own"),
		Read.IsSet() && Read->FloatingPointType == ERL5FloatingPointType::Float && Read->FloatingPointModel == ERL5FloatingPointModel::Fast
		&& Read->InstructionSet == ERL5InstructionSet::SSE);
	bool bRuns = false;
	if (Read.IsSet())
	{
		// A machine that runs AVX cooks the 16-row layout, which SSE lays again: every unit restores, the Joints ones
		// adapted, reported in one Log line and no warning.
		FRL5Configuration UnderAVX = *Read;
		UnderAVX.InstructionSet = ERL5InstructionSet::AVX;
		const TSharedPtr<FRL5RigLogic> OnThisMachine = ValueOrNull(FRL5RigLogic::Create(Rig.Image->TryLock(), UnderAVX));
		const bool bLaidSixteen = OnThisMachine.IsValid() && OnThisMachine->GetLibraryRig().configuration().active().instructionSet == rl5::InstructionSet::AVX;
		const FLoggedLines FromSource(TEXT(" units compile from source: "));
		const FLoggedLines Adapted(TEXT(" of its restored units are adapted to SSE in Float"));
		const FRL5RigResult Taken = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *InAGame);
		const TSharedPtr<FRL5RigLogic> Twin = ValueOrNull(FRL5RigLogic::Create(Rig.Image->TryLock(), *Read));
		if (Taken.Rig.IsValid() && Twin.IsValid())
		{
			const rl5::Stats Game = Taken.Rig->GetRigLogic().GetStats();
			const rl5::ActiveFeatures GameActive = Taken.Rig->GetRigLogic().GetLibraryRig().configuration().active();
			const rl5::ActiveFeatures MadeActive = Twin->GetLibraryRig().configuration().active();
			bRuns = GameActive.instructionSet == MadeActive.instructionSet && GameActive.floatingPointType == MadeActive.floatingPointType && GameActive.floatingPointModel == MadeActive.floatingPointModel;
			if (bLaidSixteen)
			{
				const uint32 NumJointsUnits = NumUnitsOf(InAGame->GetImage()->TryLock(), {CompiledJointsUnitType(), CompiledJointsSingletonUnitType()});
				const FString AdaptedLine = FString::Printf(TEXT(": %u of its restored units are adapted to SSE in Float"), Game.numAdaptedUnits);
				TestTrue(*FString::Printf(TEXT("16 rows run under SSE: of %u units %u restored, %u adapted of %u Joints units, %u refused, %u at a layout SSE does not lay again; %d Log line(s) of adapted units, %d warning line(s) of units from source"),
					Game.numUnits, Game.numRestoredUnits, Game.numAdaptedUnits, NumJointsUnits, Game.numRefusedUnits, Game.numBlockLayoutUnits, Adapted.Lines.Num(), FromSource.Lines.Num()),
					Game.numUnits > 0u && Game.numRestoredUnits == Game.numUnits && NumJointsUnits > 0u && Game.numAdaptedUnits == NumJointsUnits && Game.numRefusedUnits == 0u
					&& Game.numBlockLayoutUnits == 0u && Adapted.Lines.Num() == 1 && Adapted.Lines[0].Contains(AdaptedLine) && FromSource.Lines.IsEmpty());
			}
		}
	}
	TestTrue(TEXT("the game's rig runs the instruction set, floating point type and model of a rig made under the values read"), bRuns);
	InAGame->MarkAsGarbage();
	return true;
}

// The cook key moves with the instruction set a cook states for its target, and not with the floating point model or the
// instruction set a game runs, which move the configuration the cooked asset carries alone.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsTheCookKeyMovesWithTheJointsLayout,
	"RigLogic5.RL5.CompiledUnits.TheCookKeyMovesWithTheJointsLayoutAndNotWithTheRunTimeSettings",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsTheCookKeyMovesWithTheJointsLayout::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	const ITargetPlatform* Running = TargetPlatforms().GetRunningTargetPlatform();
	if (!TestNotNull(TEXT("the running platform's target"), Running))
	{
		return false;
	}
	URL5Settings* Settings = GetMutableDefault<URL5Settings>();
	const FPerPlatformRL5FloatingPointModel ModelWas = Settings->FloatingPointModel;
	const FPerPlatformRL5InstructionSet InstructionSetWas = Settings->InstructionSet;
	const FPerPlatformRL5JointsLayout LayoutWas = Settings->JointsLayout;
	Settings->FloatingPointModel = FPerPlatformRL5FloatingPointModel();
	Settings->InstructionSet = FPerPlatformRL5InstructionSet();
	Settings->JointsLayout = FPerPlatformRL5JointsLayout();
	const FName RunningName(*Running->IniPlatformName());
	const FRL5ImageExtension Extension;
	const FString AsDefault = Extension.GetCookKey(Running);
	const TArray<uint8> CarriedAsDefault = Extension.GetCookedConfiguration(Running);
	Settings->FloatingPointModel.PerPlatform.Add(RunningName, static_cast<int32>(ERL5FloatingPointModel::Fast));
	const FString UnderFast = Extension.GetCookKey(Running);
	const TArray<uint8> CarriedUnderFast = Extension.GetCookedConfiguration(Running);
	Settings->InstructionSet.PerPlatform.Add(RunningName, static_cast<int32>(ERL5InstructionSet::SSE));
	const FString UnderSSE = Extension.GetCookKey(Running);
	const TArray<uint8> CarriedUnderSSE = Extension.GetCookedConfiguration(Running);
	Settings->JointsLayout.PerPlatform.Add(RunningName, static_cast<int32>(ERL5CookedJointsLayout::SixteenRows));
	const FString UnderSixteen = Extension.GetCookKey(Running);
	Settings->JointsLayout.PerPlatform.Add(RunningName, static_cast<int32>(ERL5CookedJointsLayout::EightRows));
	const FString UnderEight = Extension.GetCookKey(Running);
	Settings->JointsLayout.PerPlatform.Add(RunningName, static_cast<int32>(ERL5CookedJointsLayout::FollowTheCookingMachine));
	const FString UnderTheCookingMachine = Extension.GetCookKey(Running);
	const ERL5InstructionSet Here = FRL5Configuration(n2io::PersistentId(), Running).Resolved().InstructionSet;
	Settings->FloatingPointModel = ModelWas;
	Settings->InstructionSet = InstructionSetWas;
	Settings->JointsLayout = LayoutWas;
	TestTrue(TEXT("the floating point model and the instruction set leave the cook key as it was"), AsDefault == UnderFast && AsDefault == UnderSSE);
	TestTrue(TEXT("and each moves the configuration the cooked asset carries"), CarriedAsDefault != CarriedUnderFast && CarriedUnderFast != CarriedUnderSSE);
	TestTrue(TEXT("16 rows and 8 rows are cook keys of their own"), UnderSixteen != UnderEight);
	// A cook key is a function of the stated set: the cooking machine's equals the layout that states the set a rig made
	// here runs.
	const FString* const SameSet = Here == ERL5InstructionSet::AVX ? &UnderSixteen
		: Here == ERL5InstructionSet::SSE || Here == ERL5InstructionSet::NEON ? &UnderEight
		: nullptr;
	return SameSet != nullptr ? TestEqual(TEXT("the cooking machine's key is the key of the layout that states its set"), UnderTheCookingMachine, *SameSet)
		: TestTrue(TEXT("the cooking machine's set is stated by neither layout: a key of its own"), UnderTheCookingMachine != UnderSixteen && UnderTheCookingMachine != UnderEight);
}

// A cook restores every compiled unit under every instruction set a game runs: at its own layout (16 rows under AVX) as
// cooked, at another (8 rows under AVX; 16 under SSE, under Scalar, and under AVX-512 where the machine runs it) its Joints
// units adapted, exactly the image's compiled Joints units, reported in one Log line; none refused, none from source, no
// warning, no fallback to source. Either rig evaluates at each LOD, bit for bit, as the one made from the authored image under
// the configuration the asset carries. The rig's Linear group of three rows AVX lays at 8 rows; 16 rows under SSE run
// again over a rig whose Linear group of seven rows AVX lays at 16.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsACookedJointsLayoutRestoresUnderEverySet,
	"RigLogic5.RL5.CompiledUnits.ACookedJointsLayoutRestoresUnderEveryGamesInstructionSetAdaptedWhereItIsAnothersAndEvaluatesAsTheGamesCompile",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsACookedJointsLayoutRestoresUnderEverySet::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	const FAuthoredRig Tall = AuthorRig(*this, 1u, [](dna3::Fragment& Fragment) { AuthorTallLinearGroup(Fragment, 0u); });
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const ITargetPlatform* Running = TargetPlatforms().GetRunningTargetPlatform();
	if (!Rig.Image.IsValid() || !Tall.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs) || !TestNotNull(TEXT("the running platform's target"), Running))
	{
		return false;
	}
	const auto RunsOnThisMachine = [&Rig, Running](ERL5InstructionSet Set)
	{
		FRL5Configuration Under = FRL5Configuration(n2io::PersistentId(), Running);
		Under.InstructionSet = Set;
		const TSharedPtr<FRL5RigLogic> Made = ValueOrNull(FRL5RigLogic::Create(Rig.Image->TryLock(), Under));
		return Made.IsValid() && Made->GetLibraryRig().configuration().active().instructionSet == static_cast<rl5::InstructionSet>(Set);
	};
	if (!RunsOnThisMachine(ERL5InstructionSet::AVX))
	{
		AddInfo(TEXT("this machine does not run AVX: the case is not run"));
		return true;
	}
	URL5Settings* Settings = GetMutableDefault<URL5Settings>();
	const FPerPlatformRL5InstructionSet InstructionSetWas = Settings->InstructionSet;
	const FPerPlatformRL5JointsLayout LayoutWas = Settings->JointsLayout;
	const FName RunningName(*Running->IniPlatformName());
	const FSetByCode Representation(TEXT("a.RigLogic5.RepresentationPolicy"), TEXT("Compiled"));
	const FNoPruning NoPruning;
	const auto RunsUnder = [this, Rigs, Running, Settings, RunningName, &Tall](const FAuthoredRig& Of, const TCHAR* Group, ERL5CookedJointsLayout Layout, ERL5InstructionSet Set)
	{
		Settings->JointsLayout = FPerPlatformRL5JointsLayout();
		Settings->JointsLayout.PerPlatform.Add(RunningName, static_cast<int32>(Layout));
		Settings->InstructionSet = FPerPlatformRL5InstructionSet();
		Settings->InstructionSet.PerPlatform.Add(RunningName, static_cast<int32>(Set));
		// The test's own word for the set whose layout a cook lays, spelled apart from the settings' (16 rows AVX's, 8 SSE's).
		const ERL5InstructionSet Laying = Layout == ERL5CookedJointsLayout::EightRows ? ERL5InstructionSet::SSE : ERL5InstructionSet::AVX;
		const bool bAdapted = Laying != Set;
		UDNA3Asset* Source = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
		TArray<uint8> Cooked;
		const bool bCooked = Source->Import(Of.Image.ToSharedRef()) && CookSave(*Source, Cooked, Running);
		Source->MarkAsGarbage();
		const UEnum& Sets = *StaticEnum<ERL5InstructionSet>();
		const FString What = FString::Printf(TEXT("%s, %s laid, %s run"), Group, *Sets.GetNameStringByValue(static_cast<int64>(Laying)), *Sets.GetNameStringByValue(static_cast<int64>(Set)));
		if (!TestTrue(*FString::Printf(TEXT("%s: a cook saves the asset"), *What), bCooked))
		{
			return;
		}
		const FStreamInEditor AsAGame;
		UDNA3Asset* InAGame = LoadFrom(Cooked, true);
		const TOptional<FRL5Configuration> Carried = FRL5Configuration::OfAsset(*InAGame, nullptr);
		bool bRuns = false;
		if (Carried.IsSet() && Carried->InstructionSet == Set)
		{
			const FLoggedLines FromSource(TEXT(" units compile from source: "));
			const FLoggedLines Adapted(TEXT(" of its restored units are adapted to "));
			const FRL5RigResult Taken = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *InAGame);
			const TSharedPtr<FRL5RigLogic> Twin = ValueOrNull(FRL5RigLogic::Create(Of.Image->TryLock(), *Carried));
			const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*InAGame);
			if (Taken.Rig.IsValid() && Twin.IsValid() && Residency.IsValid())
			{
				const rl5::Stats Stats = Taken.Rig->GetRigLogic().GetStats();
				const FRL5Residency::FStepRecord& Record = FRL5SharedRigsTestSeam::GetStepRecord(*Residency);
				const uint32 NumJointsUnits = NumUnitsOf(InAGame->GetImage()->TryLock(), {CompiledJointsUnitType(), CompiledJointsSingletonUnitType()});
				const bool bCounted = Stats.numUnits > 0u && Stats.numRestoredUnits == Stats.numUnits && Stats.numRefusedUnits == 0u && Stats.numBlockLayoutUnits == 0u
					&& NumJointsUnits > 0u && Stats.numAdaptedUnits == (bAdapted ? NumJointsUnits : 0u);
				const FString AdaptedLine = FString::Printf(TEXT(": %u of its restored units are adapted to %s in "), NumJointsUnits, *Sets.GetNameStringByValue(static_cast<int64>(Set)));
				const bool bReported = FromSource.Lines.IsEmpty() && Adapted.Lines.Num() == (bAdapted ? 1 : 0) && (Adapted.Lines.IsEmpty() || Adapted.Lines[0].Contains(AdaptedLine));
				const bool bRecorded = Record.NumRestoredUnits == Stats.numRestoredUnits && Record.NumRefusedUnits == Stats.numRefusedUnits
					&& Record.NumAdaptedUnits == Stats.numAdaptedUnits && Record.NumSourceFallbacks == 0u;
				AddInfo(FString::Printf(TEXT("%s: units %u, restored %u, adapted %u of %u Joints units, refused %u"), *What, Stats.numUnits, Stats.numRestoredUnits, Stats.numAdaptedUnits,
					NumJointsUnits, Stats.numRefusedUnits));
				if (&Of == &Tall)
				{
					TestTrue(*FString::Printf(TEXT("%s: the rig's outputs hold the four rows the group adds"), *What),
						HoldsTheTallLinearRowsAt(Taken.Rig->GetRigLogic(), TConstArrayView<FAuthoredRig>(&Of, 1), 0u));
				}
				bRuns = bCounted && bReported && bRecorded && AreTheSameAtEachLOD(EvaluatedAtEachLOD(Taken.Rig->GetRigLogic()), EvaluatedAtEachLOD(*Twin));
			}
		}
		InAGame->MarkAsGarbage();
		TestTrue(*FString::Printf(TEXT("%s: the cooked asset carries the set and its rig restores every compiled unit%s, none refused, its step record the rig's numbers and no fallback to source, its values the twin's from source under the set"),
			*What, bAdapted ? TEXT(", Joints' adapted in one Log line and no warning") : TEXT("")), bRuns);
	};
	const TCHAR* const Three = TEXT("three Linear rows");
	RunsUnder(Rig, Three, ERL5CookedJointsLayout::SixteenRows, ERL5InstructionSet::AVX);
	RunsUnder(Rig, Three, ERL5CookedJointsLayout::SixteenRows, ERL5InstructionSet::SSE);
	RunsUnder(Tall, TEXT("seven Linear rows"), ERL5CookedJointsLayout::SixteenRows, ERL5InstructionSet::SSE);
	RunsUnder(Rig, Three, ERL5CookedJointsLayout::SixteenRows, ERL5InstructionSet::Scalar);
	RunsUnder(Rig, Three, ERL5CookedJointsLayout::EightRows, ERL5InstructionSet::AVX);
	if (RunsOnThisMachine(ERL5InstructionSet::AVX512))
	{
		RunsUnder(Rig, Three, ERL5CookedJointsLayout::SixteenRows, ERL5InstructionSet::AVX512);
	}
	else
	{
		AddInfo(TEXT("this machine does not run AVX-512: 16 rows under it are not run"));
	}
	Settings->InstructionSet = InstructionSetWas;
	Settings->JointsLayout = LayoutWas;
	return true;
}

// A cooked package carries the configuration its cook resolved as a length byte and its bytes ahead of the bulk data,
// and its load reads them back.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookACookedPackageCarriesItsConfigurationAsALengthAndItsBytes,
	"RigLogic5.DNA3.Cook.ACookedPackageCarriesItsConfigurationAsALengthByteAndItsBytesAndItsLoadReadsThemBack",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookACookedPackageCarriesItsConfigurationAsALengthAndItsBytes::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	const ITargetPlatform* Running = TargetPlatforms().GetRunningTargetPlatform();
	UDNA3Asset* Source = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	if (!Rig.Image.IsValid() || !TestNotNull(TEXT("the running platform's target"), Running) || !TestTrue(TEXT("an asset takes the image"), Source->Import(Rig.Image.ToSharedRef())))
	{
		return false;
	}
	FCookedUnderModel Precise = CookUnderModel(*Source, Running, ERL5FloatingPointModel::Precise);
	FCookedUnderModel Fast = CookUnderModel(*Source, Running, ERL5FloatingPointModel::Fast);
	Source->MarkAsGarbage();
	if (!TestTrue(TEXT("two cooks save the asset, each with its form and three values, the other's model apart"),
		!Precise.Bytes.IsEmpty() && !Fast.Bytes.IsEmpty() && Precise.Carried.Num() == 4 && Fast.Carried.Num() == 4 && Precise.Carried != Fast.Carried))
	{
		return false;
	}
	const int32 Offset = ConfigurationOffset(Precise, Fast);
	TestTrue(TEXT("the archives differ in the model's byte alone, behind a length byte of 4, the form and the type"), Offset != INDEX_NONE);
	for (FCookedUnderModel* Cooked : {&Precise, &Fast})
	{
		UDNA3Asset* InAGame = LoadFrom(Cooked->Bytes, true);
		TestTrue(TEXT("its load reads the bytes the cook resolved"), InAGame->GetCookedConfiguration() == Cooked->Carried);
		InAGame->MarkAsGarbage();
	}
	return true;
}

// A cooked package names its layout in its own bytes, then the DNA3 schema fingerprint of its cook, ahead of the
// configuration, the settings and the bulk data: the archive answers the running build's latest for every custom
// version, as a package cooked without version stamps does. A number this build does not read refuses the load in words
// ahead of every other read: no configuration, no settings, no bulk data, no image; the same bytes naming the latest load
// whole. Its plugin prefix is recorded up to the bulk data's first word, the fingerprint as the library gives it: a byte
// that moves or is added ahead of the bulk data without a step of the layout or of the configuration's form fails here.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookACookedPackageNamingALayoutThisBuildDoesNotReadIsRefused,
	"RigLogic5.DNA3.Cook.ACookedPackageNamingALayoutThisBuildDoesNotReadIsRefusedAheadOfEveryRead",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookACookedPackageNamingALayoutThisBuildDoesNotReadIsRefused::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	const ITargetPlatform* Running = TargetPlatforms().GetRunningTargetPlatform();
	UDNA3Asset* Source = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	if (!Rig.Image.IsValid() || !TestNotNull(TEXT("the running platform's target"), Running) || !TestTrue(TEXT("an asset takes the image"), Source->Import(Rig.Image.ToSharedRef())))
	{
		return false;
	}
	// The project's settings, which the asset's switches off take, set so each policy's byte is not its default's.
	URL5Settings* Settings = GetMutableDefault<URL5Settings>();
	const FPerPlatformInt MinLODWas = Settings->MinLOD;
	const FPerPlatformInt MaxLODWas = Settings->MaxLOD;
	const FPerPlatformDNA3ResidencyPolicy ResidencyWas = Settings->ResidencyPolicy;
	const FPerPlatformDNA3EvictionPolicy EvictionWas = Settings->EvictionPolicy;
	const FPerPlatformDNA3ReadAheadPolicy ReadAheadWas = Settings->ReadAheadPolicy;
	Settings->MinLOD = FPerPlatformInt(0);
	Settings->MaxLOD = FPerPlatformInt(0);
	Settings->ResidencyPolicy = FPerPlatformDNA3ResidencyPolicy(EDNA3ResidencyPolicy::Eager);
	Settings->EvictionPolicy = FPerPlatformDNA3EvictionPolicy(EDNA3EvictionPolicy::Never);
	Settings->ReadAheadPolicy = FPerPlatformDNA3ReadAheadPolicy(EDNA3ReadAheadPolicy::WhenMeshStreams);
	const FCookedUnderModel Precise = CookUnderModel(*Source, Running, ERL5FloatingPointModel::Precise);
	FCookedUnderModel Fast = CookUnderModel(*Source, Running, ERL5FloatingPointModel::Fast);
	const TSharedPtr<const FDNA3ImageBulkData> CookedLayout = FDNA3AssetTestSeam::GetCookedLayout(*Source, Running);
	Settings->MinLOD = MinLODWas;
	Settings->MaxLOD = MaxLODWas;
	Settings->ResidencyPolicy = ResidencyWas;
	Settings->EvictionPolicy = EvictionWas;
	Settings->ReadAheadPolicy = ReadAheadWas;
	Source->MarkAsGarbage();
	const int32 Offset = ConfigurationOffset(Precise, Fast);
	if (!TestTrue(TEXT("two cooks differing in the model locate the configuration"), Offset >= static_cast<int32>(sizeof(int32) + sizeof(uint64)))
		|| !TestNotNull(TEXT("the layout the last cook stored"), CookedLayout.Get()))
	{
		return false;
	}
	// Layout 1 (an int32, little-endian), the DNA3 schema fingerprint (a uint64, little-endian), a length byte of 4, form 1,
	// Float, Fast, SSE; MinLOD 0 and MaxLOD 0 (int32, little-endian), Eager, Never, WhenMeshStreams; then the bulk data's
	// inline data, its length first.
	const uint8 RecordedLayout[] = {0x01, 0x00, 0x00, 0x00};
	const uint8 RecordedConfiguration[] = {0x04, 0x01, 0x00, 0x02, 0x02};
	const uint8 RecordedSettings[] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x01};
	const int32 NumInlineData = CookedLayout->GetInlineData().Num();
	const uint64 Declarations = FDNA3Module::Get().SchemaFingerprint();
	const int32 PrefixOffset = Offset - static_cast<int32>(sizeof(int32) + sizeof(uint64));
	const int32 SettingsOffset = Offset + static_cast<int32>(sizeof(RecordedConfiguration));
	const int32 BulkDataOffset = SettingsOffset + static_cast<int32>(sizeof(RecordedSettings));
	if (!TestTrue(TEXT("the cooked package holds the configuration's bytes, the settings and a word behind its length byte"), Fast.Bytes.Num() >= BulkDataOffset + static_cast<int32>(sizeof(NumInlineData))))
	{
		return false;
	}
	const uint8* Prefix = Fast.Bytes.GetData() + PrefixOffset;
	TestEqual(TEXT("the cooked layout word is the recorded one: a change of it steps the layout, and this record"),
		BytesToHex(Prefix, static_cast<int32>(sizeof(RecordedLayout))), BytesToHex(RecordedLayout, static_cast<int32>(sizeof(RecordedLayout))));
	TestEqual(TEXT("the fingerprint behind the layout word is this build's"),
		BytesToHex(Prefix + sizeof(RecordedLayout), static_cast<int32>(sizeof(Declarations))), BytesToHex(reinterpret_cast<const uint8*>(&Declarations), static_cast<int32>(sizeof(Declarations))));
	TestEqual(TEXT("the cooked configuration is the recorded one: a change of it steps the configuration's form, and this record"),
		BytesToHex(Fast.Bytes.GetData() + Offset, static_cast<int32>(sizeof(RecordedConfiguration))), BytesToHex(RecordedConfiguration, static_cast<int32>(sizeof(RecordedConfiguration))));
	TestEqual(TEXT("the cooked settings are the recorded ones: a change of them steps the layout, and this record"),
		BytesToHex(Fast.Bytes.GetData() + SettingsOffset, static_cast<int32>(sizeof(RecordedSettings))), BytesToHex(RecordedSettings, static_cast<int32>(sizeof(RecordedSettings))));
	TestEqual(TEXT("the bulk data starts behind the settings with its inline data's length: a byte added ahead of it steps the layout, and this record"),
		BytesToHex(Fast.Bytes.GetData() + BulkDataOffset, static_cast<int32>(sizeof(NumInlineData))), BytesToHex(reinterpret_cast<const uint8*>(&NumInlineData), static_cast<int32>(sizeof(NumInlineData))));
	TestTrue(TEXT("the fingerprint the package names is the library's"), Declarations == dna3::fingerprint(n2io::walk::FingerprintScope::Declaration));
	UDNA3Asset* Twin = LoadFrom(Fast.Bytes, true);
	const TSharedPtr<const FDNA3Image> Cooked = Twin->GetImage();
	if (!TestTrue(TEXT("the package as cooked hands out its image and its configuration, and holds its settings as its own"), Cooked.IsValid() && !Cooked->IsStreamed() && Cooked->GetBytes().Num() > 0
		&& Twin->GetCookedConfiguration() == Fast.Carried && Twin->bOverrideLODLimit && Twin->bOverrideResidency
		&& Twin->ReadAheadPolicy.Default == static_cast<int32>(EDNA3ReadAheadPolicy::WhenMeshStreams)))
	{
		Twin->MarkAsGarbage();
		return false;
	}
	const int32 Latest = FDNA3AssetCustomVersion::LatestVersion;
	// Layouts this build does not read are refused ahead of every read.
	for (const int32 Layout : {static_cast<int32>(INDEX_NONE), Latest + 1, Latest + 2})
	{
		TArray<uint8> Named = NamingTheLayout(Fast.Bytes, Offset, Layout);
		AddExpectedErrorPlain(FString::Printf(TEXT(": the package is cooked in layout %d and this build reads cooked layout %d; cook it again"),
			Layout, Latest), EAutomationExpectedErrorFlags::Contains, 1);
		UDNA3Asset* InAGame = LoadFrom(Named, true);
		TestTrue(*FString::Printf(TEXT("layout %d: refused ahead of every read: no fingerprint, no configuration, no bulk data, no image"), Layout),
			!InAGame->GetSchemaFingerprint().IsSet() && InAGame->GetCookedConfiguration().IsEmpty() && FDNA3AssetTestSeam::GetBulkData(*InAGame)->GetImageSize() == 0
			&& !InAGame->GetImage().IsValid());
		TestTrue(*FString::Printf(TEXT("layout %d: the bytes behind the number are the twin's, which load whole"), Layout),
			FMemory::Memcmp(Named.GetData() + Offset, Fast.Bytes.GetData() + Offset, Fast.Bytes.Num() - Offset) == 0
			&& Twin->GetImage().IsValid() && HoldSameBytes(Twin->GetImage()->GetBytes(), Cooked->GetBytes()));
		InAGame->MarkAsGarbage();
	}
	// Layout 0 as each of its writers wrote it, the bytes behind the configuration none, the settings with no
	// ReadAheadPolicy, and the settings whole: the number this build stamps no cooked package with is refused ahead of
	// every read but the fingerprint's, and no setting is taken from it: the asset's are a fresh asset's, its switches off.
	const UDNA3Asset* Fresh = GetDefault<UDNA3Asset>();
	if (!TestNotNull(TEXT("the class's default asset"), Fresh))
	{
		Twin->MarkAsGarbage();
		return false;
	}
	const int32 NumSettingsBytesOfEachWriter[] = {0, static_cast<int32>(sizeof(RecordedSettings)) - 1, static_cast<int32>(sizeof(RecordedSettings))};
	AddExpectedErrorPlain(FString::Printf(TEXT(": the package is cooked in layout %d and this build reads cooked layout %d; cook it again"),
		static_cast<int32>(FDNA3AssetCustomVersion::InitialVersion), Latest), EAutomationExpectedErrorFlags::Contains, static_cast<int32>(UE_ARRAY_COUNT(NumSettingsBytesOfEachWriter)));
	for (const int32 NumSettingsBytes : NumSettingsBytesOfEachWriter)
	{
		TArray<uint8> Written = NamingTheLayout(Fast.Bytes, Offset, FDNA3AssetCustomVersion::InitialVersion);
		Written.RemoveAt(SettingsOffset + NumSettingsBytes, static_cast<int32>(sizeof(RecordedSettings)) - NumSettingsBytes);
		UDNA3Asset* InAGame = LoadFrom(Written, true);
		TestTrue(*FString::Printf(TEXT("layout 0 holding %d bytes of settings: refused behind the fingerprint, which it names: no configuration, no bulk data, no image"), NumSettingsBytes),
			InAGame->GetSchemaFingerprint() == TOptional<uint64>(Declarations) && InAGame->GetCookedConfiguration().IsEmpty()
			&& FDNA3AssetTestSeam::GetBulkData(*InAGame)->GetImageSize() == 0 && !InAGame->GetImage().IsValid());
		TestTrue(*FString::Printf(TEXT("layout 0 holding %d bytes of settings: no setting taken, the switches off"), NumSettingsBytes),
			!InAGame->bOverrideLODLimit && !InAGame->bOverrideResidency && InAGame->MinLOD.Default == Fresh->MinLOD.Default && InAGame->MaxLOD.Default == Fresh->MaxLOD.Default
			&& InAGame->ResidencyPolicy.Default == Fresh->ResidencyPolicy.Default && InAGame->EvictionPolicy.Default == Fresh->EvictionPolicy.Default
			&& InAGame->ReadAheadPolicy.Default == Fresh->ReadAheadPolicy.Default);
		InAGame->MarkAsGarbage();
	}
	Twin->MarkAsGarbage();
	return true;
}

// A cooked package names the DNA3 schema fingerprint of its cook. A game's rig of a package naming this build's restores
// its compiled units, reporting nothing; one naming another, its bytes otherwise the cook's, restores none and compiles
// from source, reported in one Log line and no warning, its values the twin's bit for bit at every LOD. The cook key holds
// the fingerprint: another one gives another key.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsACookedPackageOfOtherDeclarationsCompilesFromSource,
	"RigLogic5.RL5.CompiledUnits.ACookedPackageNamingOtherDNA3DeclarationsRestoresNoCompiledUnitAndCompilesFromSourceInOneLogLine",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsACookedPackageOfOtherDeclarationsCompilesFromSource::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const ITargetPlatform* Running = TargetPlatforms().GetRunningTargetPlatform();
	if (!Rig.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs) || !TestNotNull(TEXT("the running platform's target"), Running))
	{
		return false;
	}
	const FSetByCode Representation(TEXT("a.RigLogic5.RepresentationPolicy"), TEXT("Compiled"));
	URL5Settings* Settings = GetMutableDefault<URL5Settings>();
	const FPerPlatformRL5JointsLayout LayoutWas = Settings->JointsLayout;
	Settings->JointsLayout = FPerPlatformRL5JointsLayout();
	Settings->JointsLayout.Default = static_cast<int32>(ERL5CookedJointsLayout::FollowTheCookingMachine);
	UDNA3Asset* Source = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	TArray<uint8> Cooked;
	const bool bCooked = Source->Import(Rig.Image.ToSharedRef()) && CookSave(*Source, Cooked, Running);
	const TArray<FString> Inputs = bCooked ? FDNA3AssetTestSeam::GetCookKeyInputs(*Source, Running) : TArray<FString>();
	Source->MarkAsGarbage();
	Settings->JointsLayout = LayoutWas;
	const uint64 Declarations = FDNA3Module::Get().SchemaFingerprint();
	const int32 Offset = bCooked ? SchemaFingerprintOffset(Cooked) : INDEX_NONE;
	if (!TestTrue(TEXT("a cook saves the asset, naming the latest layout and this build's fingerprint once"), Offset != INDEX_NONE))
	{
		return false;
	}
	const uint64 Other = Declarations ^ 1ull;
	const FString Term = FString::Printf(TEXT("Declarations=%llu"), static_cast<unsigned long long>(Declarations));
	const int32 InTheKey = Inputs.IndexOfByKey(Term);
	TArray<FString> UnderOther = Inputs;
	if (InTheKey != INDEX_NONE)
	{
		UnderOther[InTheKey] = FString::Printf(TEXT("Declarations=%llu"), static_cast<unsigned long long>(Other));
	}
	TestTrue(TEXT("the cook key holds this build's fingerprint, and another one gives another key"),
		InTheKey != INDEX_NONE && FDNA3AssetTestSeam::GetCookKey(UnderOther) != FDNA3AssetTestSeam::GetCookKey(Inputs));
	TArray<uint8> OfOther = Cooked;
	FMemory::Memcpy(OfOther.GetData() + Offset, &Other, sizeof(Other));
	const FStreamInEditor AsAGame;
	UDNA3Asset* Twin = LoadFrom(Cooked, true);
	UDNA3Asset* InAGame = LoadFrom(OfOther, true);
	TestTrue(TEXT("each package's load reads the fingerprint it names"), Twin->GetSchemaFingerprint() == TOptional<uint64>(Declarations)
		&& InAGame->GetSchemaFingerprint() == TOptional<uint64>(Other) && Twin->GetCookedConfiguration() == InAGame->GetCookedConfiguration());
	const FLoggedLines Reported(TEXT(": cooked under other DNA3 unit declarations (schema fingerprint "));
	const FLoggedLines FromSource(TEXT(" units compile from source: "));
	bool bTwinRestores = false;
	bool bTwinReportsNothing = false;
	bool bCompilesFromSource = false;
	{
		const FRL5RigResult TwinTaken = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Twin);
		bTwinReportsNothing = Reported.Lines.IsEmpty();
		const FRL5RigResult Taken = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *InAGame);
		const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*InAGame);
		if (TwinTaken.Rig.IsValid() && Taken.Rig.IsValid() && Residency.IsValid())
		{
			const rl5::Stats TwinStats = TwinTaken.Rig->GetRigLogic().GetStats();
			const rl5::Stats Stats = Taken.Rig->GetRigLogic().GetStats();
			AddInfo(FString::Printf(TEXT("units %u: the twin restored %u, refused %u; the other declarations' restored %u, refused %u"), Stats.numUnits,
				TwinStats.numRestoredUnits, TwinStats.numRefusedUnits, Stats.numRestoredUnits, Stats.numRefusedUnits));
			bTwinRestores = TwinStats.numRestoredUnits > 0u && TwinStats.numRefusedUnits == 0u;
			const FString Line = FString::Printf(TEXT("%s: cooked under other DNA3 unit declarations (schema fingerprint %llu) than this build reads (%llu): no compiled unit is restored, the rig compiles from source"),
				*InAGame->GetPathName(), static_cast<unsigned long long>(Other), static_cast<unsigned long long>(Declarations));
			bCompilesFromSource = Stats.numRestoredUnits == 0u && Stats.numRefusedUnits == 0u && Residency->GetRepresentation() == rl5::UnitRepresentation::Source
				&& Reported.Lines.Num() == 1 && Reported.Lines[0].Contains(Line) && FromSource.Lines.IsEmpty()
				&& AreTheSameAtEachLOD(EvaluatedAtEachLOD(Taken.Rig->GetRigLogic()), EvaluatedAtEachLOD(TwinTaken.Rig->GetRigLogic()));
		}
	}
	TestTrue(TEXT("this build's fingerprint: the rig restores its compiled units, none refused, and reports nothing"), bTwinRestores && bTwinReportsNothing);
	TestTrue(TEXT("another fingerprint: no compiled unit restored or refused, the residency in Source, one Log line and no warning, the values the twin's at every LOD"),
		bCompilesFromSource);
	InAGame->MarkAsGarbage();
	Twin->MarkAsGarbage();
	return true;
}

// The configuration a cooked package carries names its form in its first byte. The bytes of a configuration are
// recorded: a change of what they carry or of their order without a step of the form fails here. A form this build
// does not read makes no configuration: with no editor no rig is made, in words; the same bytes in this build's form
// make it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsACookedConfigurationNamesItsForm,
	"RigLogic5.RL5.CompiledUnits.ACookedConfigurationNamesItsFormAndAnotherFormMakesNoRig",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsACookedConfigurationNamesItsForm::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	FRL5Configuration Configuration;
	Configuration.FloatingPointType = ERL5FloatingPointType::HalfFloat;
	Configuration.FloatingPointModel = ERL5FloatingPointModel::Fast;
	Configuration.InstructionSet = ERL5InstructionSet::AVX;
	TestTrue(TEXT("form 1, HalfFloat, Fast, AVX: the recorded bytes"), Configuration.ToCookedConfiguration() == TArray<uint8>{0x01, 0x01, 0x02, 0x03});

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const ITargetPlatform* Running = TargetPlatforms().GetRunningTargetPlatform();
	UDNA3Asset* Source = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	if (!Rig.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs) || !TestNotNull(TEXT("the running platform's target"), Running)
		|| !TestTrue(TEXT("an asset takes the image"), Source->Import(Rig.Image.ToSharedRef())))
	{
		return false;
	}
	const FCookedUnderModel Precise = CookUnderModel(*Source, Running, ERL5FloatingPointModel::Precise);
	FCookedUnderModel Fast = CookUnderModel(*Source, Running, ERL5FloatingPointModel::Fast);
	Source->MarkAsGarbage();
	const int32 Offset = ConfigurationOffset(Precise, Fast);
	if (!TestTrue(TEXT("two cooks differing in the model locate the configuration"), Offset != INDEX_NONE))
	{
		return false;
	}
	UDNA3Asset* Twin = LoadFrom(Fast.Bytes, true);
	TestTrue(TEXT("the configuration in this build's form makes the rig with no editor"),
		FRL5Configuration::OfAsset(*Twin, nullptr).IsSet() && FRL5SharedRigsTestSeam::GetResidencyWithoutAnEditor(*Rigs, *Twin).IsValid());
	TArray<uint8> Above = Fast.Bytes;
	++Above[Offset + 1];
	UDNA3Asset* InAGame = LoadFrom(Above, true);
	AddExpectedErrorPlain(InAGame->GetPathName() + TEXT(": no rig is made: the asset carries no configuration a cook resolved for its platform: cook it again"), EAutomationExpectedErrorFlags::Contains, 1);
	const TArray<uint8>& Carried = InAGame->GetCookedConfiguration();
	TestTrue(TEXT("a form above this build's: carried as read, no configuration made of it, with no editor no rig"),
		Carried.Num() == 4 && Carried[0] == FRL5Configuration::CookedConfigurationForm + 1 && !FRL5Configuration::OfAsset(*InAGame, nullptr).IsSet()
		&& !FRL5SharedRigsTestSeam::GetResidencyWithoutAnEditor(*Rigs, *InAGame).IsValid());
	TestTrue(TEXT("its image loads as the twin's"), InAGame->GetImage().IsValid() && Twin->GetImage().IsValid()
		&& HoldSameBytes(InAGame->GetImage()->GetBytes(), Twin->GetImage()->GetBytes()));
	InAGame->MarkAsGarbage();
	Twin->MarkAsGarbage();
	return true;
}

// An editor's package names the DNA3 schema fingerprint of the build that saved it, once, and no configuration; read
// back, the asset holds that fingerprint and its image byte for byte, and saved again it writes the bytes it was read
// from.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetAnEditorsPackageNamesItsSchemaFingerprint,
	"RigLogic5.DNA3.Asset.AnEditorsPackageNamesTheSchemaFingerprintOfItsBuildAndWritesBackTheBytesItWasReadFrom",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetAnEditorsPackageNamesItsSchemaFingerprint::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	UDNA3Asset* Source = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	if (!Rig.Image.IsValid() || !TestTrue(TEXT("an asset takes the image"), Source->Import(Rig.Image.ToSharedRef())))
	{
		return false;
	}
	// The source stands while the copy is read and written: its import data reference names its object.
	const TArray<uint8> Saved = SerializedState(*Source);
	const uint64 Declarations = FDNA3Module::Get().SchemaFingerprint();
	TestTrue(TEXT("the package names this build's fingerprint once"), EditorSchemaFingerprintOffset(Saved) != INDEX_NONE);
	TArray<uint8> Read = Saved;
	UDNA3Asset* Loaded = LoadFrom(Read, false);
	const TSharedPtr<const FDNA3Image> Image = Loaded->GetImage();
	TestTrue(TEXT("read back, the asset holds the fingerprint, no configuration, and its image byte for byte"), Loaded->GetSchemaFingerprint() == TOptional<uint64>(Declarations)
		&& Loaded->GetCookedConfiguration().IsEmpty() && Image.IsValid() && !Image->IsStreamed() && HoldSameBytes(Image->GetBytes(), Rig.Image->GetBytes()));
	TestTrue(TEXT("saved again, it writes the bytes it was read from"), SerializedState(*Loaded) == Saved);
	Loaded->MarkAsGarbage();
	Source->MarkAsGarbage();
	return true;
}

// An editor's package stamped InitialVersion holds the wrapper of the latest, byte for byte: the same bytes read under
// either stamp give the asset the fingerprint, the image and the settings alike, and saved again each writes the bytes
// they were read from.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetAnEditorsPackageStampedTheInitialLayoutLoadsAsTheLatest,
	"RigLogic5.DNA3.Asset.AnEditorsPackageStampedTheInitialLayoutLoadsAsTheSameBytesStampedTheLatestAndSavesThemBack",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetAnEditorsPackageStampedTheInitialLayoutLoadsAsTheLatest::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	UDNA3Asset* Source = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	if (!Rig.Image.IsValid() || !TestTrue(TEXT("an asset takes the image"), Source->Import(Rig.Image.ToSharedRef())))
	{
		return false;
	}
	// Its own settings, both switches on and every value but MinLOD off its default: a load that drops one differs.
	Source->bOverrideLODLimit = true;
	Source->MaxLOD = FPerPlatformInt(0);
	Source->bOverrideResidency = true;
	Source->ResidencyPolicy = FPerPlatformDNA3ResidencyPolicy(EDNA3ResidencyPolicy::Eager);
	Source->EvictionPolicy = FPerPlatformDNA3EvictionPolicy(EDNA3EvictionPolicy::Never);
	Source->ReadAheadPolicy = FPerPlatformDNA3ReadAheadPolicy(EDNA3ReadAheadPolicy::WhenMeshStreams);
	const FDNA3AssetSettings Own = Source->SettingsOf(NAME_None);
	const TArray<uint8> Saved = SerializedState(*Source);
	const uint64 Declarations = FDNA3Module::Get().SchemaFingerprint();
	for (const int32 Stamp : {static_cast<int32>(FDNA3AssetCustomVersion::InitialVersion), static_cast<int32>(FDNA3AssetCustomVersion::LatestVersion)})
	{
		TArray<uint8> Read = Saved;
		UDNA3Asset* Loaded = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
		const bool bReadWhole = LoadInto(*Loaded, Read, false, Stamp);
		const TSharedPtr<const FDNA3Image> Image = Loaded->GetImage();
		const FDNA3AssetSettings Settings = Loaded->SettingsOf(NAME_None);
		TestTrue(*FString::Printf(TEXT("stamped %d: read to its end, the asset holds the fingerprint, no configuration, and its image byte for byte"), Stamp),
			bReadWhole && Loaded->GetSchemaFingerprint() == TOptional<uint64>(Declarations) && Loaded->GetCookedConfiguration().IsEmpty()
			&& Image.IsValid() && !Image->IsStreamed() && HoldSameBytes(Image->GetBytes(), Rig.Image->GetBytes()));
		TestTrue(*FString::Printf(TEXT("stamped %d: the settings are the source's, its switches on"), Stamp),
			Loaded->bOverrideLODLimit && Loaded->bOverrideResidency && Settings.MinLOD == Own.MinLOD && Settings.MaxLOD == Own.MaxLOD
			&& Settings.ResidencyPolicy == Own.ResidencyPolicy && Settings.EvictionPolicy == Own.EvictionPolicy && Settings.ReadAheadPolicy == Own.ReadAheadPolicy);
		TestTrue(*FString::Printf(TEXT("stamped %d: saved again, it writes the bytes it was read from"), Stamp), SerializedState(*Loaded) == Saved);
		Loaded->MarkAsGarbage();
	}
	Source->MarkAsGarbage();
	return true;
}

// An editor's package naming another schema fingerprint, its bytes otherwise the save's, at the running file version:
// read whole or streamed, the asset loads, holds the fingerprint it names and no image, and says so in one error line
// each that sends to an import: the gate's line, no gate behind it refusing anything.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetAnEditorsPackageOfAnotherSchemaAtTheRunningFileVersionLoadsNoImage,
	"RigLogic5.DNA3.Asset.AnEditorsPackageNamingAnotherSchemaFingerprintAtTheRunningFileVersionLoadsNoImageAndSendsToAnImportInOneLine",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetAnEditorsPackageOfAnotherSchemaAtTheRunningFileVersionLoadsNoImage::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::CookTests;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	UDNA3Asset* Source = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	if (!Rig.Image.IsValid() || !TestTrue(TEXT("an asset takes the image"), Source->Import(Rig.Image.ToSharedRef())))
	{
		return false;
	}
	const TArray<uint8> Saved = SerializedState(*Source);
	const int32 Offset = EditorSchemaFingerprintOffset(Saved);
	bool bAtTheRunningFileVersion = true;
	{
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Locked = Rig.Image->TryLock();
		for (const dna3::Fragment* Fragment : Locked->GetDNA().fragments())
		{
			bAtTheRunningFileVersion = bAtTheRunningFileVersion && Fragment->fileVersion() == dna3::FileVersion::latest;
		}
	}
	if (!TestTrue(TEXT("the package names this build's fingerprint once, its image at the running file version"), Offset != INDEX_NONE && bAtTheRunningFileVersion))
	{
		Source->MarkAsGarbage();
		return false;
	}
	const uint64 Declarations = FDNA3Module::Get().SchemaFingerprint();
	const uint64 Other = Declarations ^ 1ull;
	TArray<uint8> OfOther = Saved;
	FMemory::Memcpy(OfOther.GetData() + Offset, &Other, sizeof(Other));
	const uint32 Running = static_cast<uint32>(dna3::FileVersion::latest);
	const FString Sentence = FString::Printf(TEXT(": the stored image is at file version %u.%u and was written under DNA3 unit declarations (schema fingerprint %llu) this build does not read at that version (%llu); import or convert the asset again"),
		Running >> 16, Running & 0xFFFFu, static_cast<unsigned long long>(Other), static_cast<unsigned long long>(Declarations));
	AddExpectedErrorPlain(Sentence, EAutomationExpectedErrorFlags::Contains, 2);
	UDNA3Asset* Whole = LoadFrom(OfOther, false);
	UDNA3Asset* Streamed = nullptr;
	{
		const FStreamInEditor AsAGame;
		Streamed = LoadFrom(OfOther, false);
	}
	TestTrue(TEXT("read whole: the asset holds the fingerprint it names and no image"), Whole->GetSchemaFingerprint() == TOptional<uint64>(Other) && !Whole->GetImage().IsValid());
	TestTrue(TEXT("streamed: the asset holds the fingerprint it names and no image"), Streamed->GetSchemaFingerprint() == TOptional<uint64>(Other) && !Streamed->GetImage().IsValid());
	FDataValidationContext Context;
	TestTrue(TEXT("data validation fails on it"), Whole->IsDataValid(Context) == EDataValidationResult::Invalid);
	Streamed->MarkAsGarbage();
	Whole->MarkAsGarbage();
	Source->MarkAsGarbage();
	return true;
}

// The schema fingerprint gate over (the fingerprint a package names: this build's or another) x (the image's file
// version: older than the running one, the running one, newer): another fingerprint refuses at the running file version
// alone, an older or a newer one never. The vendored DNA3 declares one file version, so the suite holds no image of an
// older one: the gate is pinned as a table.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetTheSchemaFingerprintGateRefusesAtTheRunningFileVersionAlone,
	"RigLogic5.DNA3.Asset.TheSchemaFingerprintGateRefusesAnotherFingerprintAtTheRunningFileVersionAloneAndNeverAnOlderFileVersion",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetTheSchemaFingerprintGateRefusesAtTheRunningFileVersionAlone::RunTest(const FString& Parameters)
{
	const uint64 Declarations = FDNA3Module::Get().SchemaFingerprint();
	const uint64 Other = Declarations ^ 1ull;
	const n2io::VersionType Running = static_cast<n2io::VersionType>(dna3::FileVersion::latest);
	const dna3::FileVersion Older = static_cast<dna3::FileVersion>(Running - 1u);
	const dna3::FileVersion Newer = static_cast<dna3::FileVersion>(Running + 1u);
	TestTrue(TEXT("this build's fingerprint, an older file version: passes"), UE::DNA3Module::PassesSchemaFingerprintGate(Declarations, Older));
	TestTrue(TEXT("this build's fingerprint, the running file version: passes"), UE::DNA3Module::PassesSchemaFingerprintGate(Declarations, dna3::FileVersion::latest));
	TestTrue(TEXT("this build's fingerprint, a newer file version: passes"), UE::DNA3Module::PassesSchemaFingerprintGate(Declarations, Newer));
	TestTrue(TEXT("another fingerprint, an older file version: passes, the version rule's to read"), UE::DNA3Module::PassesSchemaFingerprintGate(Other, Older));
	TestFalse(TEXT("another fingerprint, the running file version: refused"), UE::DNA3Module::PassesSchemaFingerprintGate(Other, dna3::FileVersion::latest));
	TestTrue(TEXT("another fingerprint, a newer file version: passes, the version rule's to read"), UE::DNA3Module::PassesSchemaFingerprintGate(Other, Newer));
	return true;
}

// A setting by code a console setting outranks is reported in one Error naming the variable and its setter, and the
// console's value stands; a setting by code nothing outranks is reported in none.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SettingsASettingByCodeAConsoleSettingOutranksIsReportedInOneError,
	"RigLogic5.RL5.Settings.ASettingByCodeThatAConsoleSettingOutranksIsReportedInOneErrorNamingTheVariable",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SettingsASettingByCodeAConsoleSettingOutranksIsReportedInOneError::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	const TCHAR* const Name = TEXT("a.RigLogic5.RepresentationPolicy");
	IConsoleVariable* const Variable = IConsoleManager::Get().FindConsoleVariable(Name);
	if (!TestNotNull(TEXT("the variable is registered"), Variable)
		|| !TestTrue(TEXT("no setter at or above code holds it: the scopes below unset the code's setting, which keeps no earlier one"), static_cast<uint32>(Variable->GetFlags() & ECVF_SetByMask) < static_cast<uint32>(ECVF_SetByCode)))
	{
		return false;
	}
	{
		const FSetByCode Alone(Name, TEXT("Source"));
	}
	AddExpectedError(FString::Printf(TEXT("%s is held at Source by Console"), Name), EAutomationExpectedErrorFlags::Contains, 1);
	// The console manager's own warning of the ignored setting.
	AddExpectedError(TEXT("with 'SetByCode' was ignored"), EAutomationExpectedErrorFlags::Contains, 1);
	Variable->Set(TEXT("Source"), ECVF_SetByConsole);
	{
		const FSetByCode Outranked(Name, TEXT("Compiled"));
		TestEqual(TEXT("the console's value stands"), Variable->GetString(), FString(TEXT("Source")));
	}
	Variable->Unset(ECVF_SetByConsole);
	return true;
}

#endif
