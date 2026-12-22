// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RL5ImageExtension.h"

#include "DNA3Asset.h"
#include "DNA3Image.h"
#include "DNA3Module.h"
#include "DNA3RigLODs.h"
#include "DNA3VendoredRevisions.h"
#include "Engine/Engine.h"
#include "Engine/SkeletalMesh.h"
#include "HAL/IConsoleManager.h"
#include "RL5Configuration.h"
#include "RL5MeshMapping.h"
#include "RL5MeshNames.h"
#include "RL5ResidencyTask.h"
#include "RL5Result.h"
#include "RL5RigLogic.h"
#include "RL5SharedRig.h"
#include "UObject/UObjectGlobals.h"

#include "RL5Module.h"
#include "RL5Settings.h"

#if WITH_EDITOR
#include "Cooker/CookDependency.h"
#include "Cooker/CookDependencyContext.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Serialization/CompactBinary.h"
#include "Serialization/CompactBinaryWriter.h"
#include "UObject/Class.h"
#include "UObject/ObjectSaveContext.h"
#endif

namespace UE::RL5Module::Private
{
	// Read where a residency is made, which keeps it (fallen back to Source on a refused compiled unit, never returned), and by a
	// cook's dump. URL5Settings::RepresentationPolicy sets it at the project setting's priority.
	static TAutoConsoleVariable<FString> CVarRepresentationPolicy(
		TEXT("a.RigLogic5.RepresentationPolicy"),
		TEXT(""),
		TEXT("How every DNA3 asset's rig made from here on, and every cook from here on, takes its units; overrides the project setting RigLogic 5 > Representation Policy; empty: Compiled.\n")
		TEXT("Compiled: a cook dumps the compiled units of each target into the asset and a rig restores a module from its compiled units where they are accepted, else compiles it from its source units.\n")
		TEXT("Source: a cook writes the asset's own image and a rig compiles every module from its source units."),
		ECVF_Default);

	rl5::UnitRepresentation RepresentationPolicy()
	{
		const int64 Policy = EnumeratorValueOf(*StaticEnum<ERL5RepresentationPolicy>(), CVarRepresentationPolicy.GetValueOnGameThread());
		return Policy == static_cast<int64>(ERL5RepresentationPolicy::Source) ? rl5::UnitRepresentation::Source : rl5::UnitRepresentation::Compiled;
	}

#if WITH_EDITOR
	static FString MeshNamesRecordCode()
	{
		return FString::Printf(TEXT("N2IO=%hs DNA3=%hs Form=%d Rules=%d"), DNA3LIB_N2IO_REVISION, DNA3LIB_DNA3_REVISION,
			static_cast<int32>(FRL5MeshNames::CookedForm), static_cast<int32>(FRL5MeshNames::CookedRules));
	}

	// What a mesh's names record is made of under an asset: its whole image, unlocked (a whole image is immutable, so a
	// lock taken again reads what the key was made from), the asset's composition, the record's key, the mesh's capture.
	struct FMeshRecordInputs final : IDNA3MeshDataInputs
	{
		TSharedPtr<const FDNA3Image> Image;
		n2io::PersistentId Composition;
		FRL5RecordKey Key;
		TSharedPtr<const FRL5MeshCapture> Capture;
	};

	// The inputs ReadMeshDataInputs made: the one IDNA3MeshDataInputs this extension hands out.
	static const FMeshRecordInputs& RecordInputsOf(const IDNA3MeshDataInputs& Inputs)
	{
		return static_cast<const FMeshRecordInputs&>(Inputs);
	}
#endif
}

#if WITH_EDITOR
UE_COOK_DEPENDENCY_FUNCTION(HashRigLogic5Cook, FRL5ImageExtension::HashCookDependency);
UE_COOK_DEPENDENCY_FUNCTION(HashMeshNamesRecordForm, FRL5ImageExtension::HashMeshDataCookDependency);
#endif

FRL5ImageExtension::FRL5ImageExtension()
	: DNA3Types(dna3::filters::presets::dna())
	, CompiledUnitTypes(UE::RL5Module::Private::CompiledUnitTypesOfBuiltIns(FDNA3Module::Get().GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch)))
{
}

const n2io::ImageFilter* FRL5ImageExtension::GetInlineUnits() const
{
	return &InlineUnits;
}

bool FRL5ImageExtension::HoldsUnitType(n2io::UnitType Type) const
{
	// Asked bare, by unit type alone, as the filter states.
	const bool bInline = InlineUnits.isUnitRangeNeeded(n2io::UnitRangeQuery(Type, n2io::VersionType(), n2io::UnitId(), n2io::UnitId(), n2io::AssetId(), n2io::FragmentId()), nullptr);
	return CompiledUnitTypes.Contains(Type) || (bInline && !DNA3Types.holdsType(Type));
}

FDNA3AssetSettings FRL5ImageExtension::GetProjectSettings(FName PlatformName) const
{
	const URL5Settings* Settings = GetDefault<URL5Settings>();
	return FDNA3AssetSettings(Settings->MinLOD, Settings->MaxLOD, Settings->ResidencyPolicy, Settings->EvictionPolicy, Settings->ReadAheadPolicy, PlatformName);
}

void FRL5ImageExtension::OnImageReplaced(const UDNA3Asset& Asset) const
{
	if (URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr)
	{
		Rigs->OnImageReplaced(Asset);
	}
}

#if WITH_EDITOR
FDNA3CookedImage FRL5ImageExtension::CookImage(const FDNA3Image& SourceImage, n2io::PersistentId Composition, const ITargetPlatform* Target) const
{
	check(IsInGameThread());
	if (UE::RL5Module::Private::RepresentationPolicy() == rl5::UnitRepresentation::Source)
	{
		return FDNA3CookedImage();
	}
	pma::MemoryResource* const Scratch = FDNA3Module::Get().GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);
	const FRL5Configuration Configuration = GetDumpConfiguration(Composition, Target);
	if (Target != nullptr)
	{
		// Once an asset: no cook event comes once a cook and platform, and a record of the platforms reported would be state.
		if (!URL5Settings::FindTargetBuild(FName(*Target->IniPlatformName())).IsSet())
		{
			UE_LOGF(LogRL5, Warning, "%ls names no entry of what its RL5Lib build holds: its compiled units are cooked as for a build with no half floats that runs both families, in Float and NEON's 8 rows",
				*Target->IniPlatformName());
		}
		UE_LOGF(LogRL5, Log, "compiled units are cooked for %ls in %ls, for the instruction set %ls", *Target->IniPlatformName(),
			Configuration.FloatingPointType == ERL5FloatingPointType::Float ? TEXT("Float") : TEXT("HalfFloat"),
			*StaticEnum<ERL5InstructionSet>()->GetNameStringByValue(static_cast<int64>(Configuration.InstructionSet)));
	}
	return FRL5RigLogic::DumpCompiledUnits(SourceImage.GetBytes(), Configuration, Scratch);
}

FString FRL5ImageExtension::ValidateCookedImage(const FDNA3Image& Cooked, n2io::PersistentId Composition, const ITargetPlatform* Target) const
{
	check(IsInGameThread());
	const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Locked = Cooked.TryLock();
	// The target as stated, never as this machine resolves it: the library judges the image against the statement.
	const FRL5Configuration Stated = GetDumpConfiguration(Composition, Target);
	const rl5::Result Whole = UE::RL5Module::Private::ValidateCompiledUnits(Locked, Stated, rl5::CompiledUnitCheck::Restore);
	if (Whole.status != rl5::Status::Ok)
	{
		return FString::Printf(TEXT("the Restore check refused: %s"), *UE::RL5Module::Private::DescribeResult(Whole));
	}
	// A cook is native to the configuration it states: an image that configuration restores adapted is another cook's.
	return Whole.data == 0u ? FString() : FString::Printf(TEXT("the Restore check takes %llu module(s) adapted under the cook's own configuration"), static_cast<uint64>(Whole.data));
}

TUniquePtr<const n2io::ImageFilter> FRL5ImageExtension::MakeCompiledRigUnits(const FDNA3LockedImage& Cooked, n2io::PersistentId Composition, const ITargetPlatform* Target) const
{
	check(IsInGameThread());
	// The stated storage type is the dump's: a dump in another was refused by the dump or by the Restore check. The names'
	// units are kept at every level, out of line: a mesh with no record that fits maps by them.
	return FRL5ResidencyTask::MakeRigUnits(this, Cooked, GetDumpConfiguration(Composition, Target), rl5::UnitRepresentation::Compiled, true);
}

FRL5Configuration FRL5ImageExtension::GetDumpConfiguration(n2io::PersistentId Composition, const ITargetPlatform* Target)
{
	FRL5Configuration Result = FRL5Configuration(Composition, Target);
	Result.InstructionSet = GetDefault<URL5Settings>()->GetCookedInstructionSet(FName(*(Target != nullptr ? Target : GetTargetPlatformManagerRef().GetRunningTargetPlatform())->IniPlatformName()));
	Result.FloatingPointModel = FRL5Configuration().FloatingPointModel;
	return Result;
}

FString FRL5ImageExtension::GetCookKey(const ITargetPlatform* Target) const
{
	check(IsInGameThread());
	// Every field DumpCompiledUnits takes but the composition, which DNA3's part of the key holds, and the floating point
	// model, which GetDumpConfiguration holds at its default.
	const FRL5Configuration Configuration = GetDumpConfiguration(n2io::PersistentId(), Target);
	return FString::Printf(TEXT("RigLogic5=%hs ConfigurationForm=%d Policy=%d Pruning=%g,%g,%g GUIMapping=%llu:%llu InstructionSet=%d FloatingPointType=%d Prefetch=%d"),
		DNA3LIB_RIGLOGIC5_REVISION, static_cast<int32>(FRL5Configuration::CookedConfigurationForm), static_cast<int32>(UE::RL5Module::Private::RepresentationPolicy()),
		static_cast<double>(Configuration.TranslationPruningThreshold), static_cast<double>(Configuration.RotationPruningThreshold),
		static_cast<double>(Configuration.ScalePruningThreshold), static_cast<unsigned long long>(Configuration.GUIMapping.hi),
		static_cast<unsigned long long>(Configuration.GUIMapping.lo), static_cast<int32>(Configuration.InstructionSet),
		static_cast<int32>(Configuration.FloatingPointType), Configuration.bPrefetch ? 1 : 0);
}

TArray<uint8> FRL5ImageExtension::GetCookedConfiguration(const ITargetPlatform* Target) const
{
	check(IsInGameThread());
	return FRL5Configuration(n2io::PersistentId(), Target).ToCookedConfiguration();
}

TUniquePtr<const IDNA3MeshDataInputs> FRL5ImageExtension::ReadMeshDataInputs(const USkeletalMesh& Mesh, const UDNA3Asset& Asset) const
{
	using namespace UE::RL5Module::Private;

	check(IsInGameThread());
	const TSharedPtr<const FDNA3Image> Image = Asset.GetImage();
	if (!Image.IsValid() || Image->IsStreamed())
	{
		return nullptr;
	}
	FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Locked = Image->TryLock();
	if (!Locked.IsValid())
	{
		return nullptr;
	}
	const dna3::Result Gate = ValidateRigNamesHashes(Locked);
	if (!Gate)
	{
		UE_LOGF(LogRL5, Log, "%ls: no names record is cooked for %ls: the units its names are read from fail the Hash gate: %hs", *Mesh.GetPathName(), *Asset.GetPathName(), dna3::statusName(Gate.status));
		return nullptr;
	}
	const TOptional<FRL5RecordKey> Key = RecordKeyOf(Locked, Asset.GetComposition());
	if (!Key.IsSet())
	{
		return nullptr;
	}
	TUniquePtr<FMeshRecordInputs> Inputs = MakeUnique<FMeshRecordInputs>();
	Inputs->Image = Image;
	Inputs->Composition = Asset.GetComposition();
	Inputs->Key = Key.GetValue();
	Inputs->Capture = FRL5MeshCapture::Read(Mesh);
	return TUniquePtr<const IDNA3MeshDataInputs>(MoveTemp(Inputs));
}

TArray<uint8> FRL5ImageExtension::CookMeshData(const IDNA3MeshDataInputs& Inputs) const
{
	const UE::RL5Module::Private::FMeshRecordInputs& Record = UE::RL5Module::Private::RecordInputsOf(Inputs);
	const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Locked = Record.Image->TryLock();
	if (!Locked.IsValid())
	{
		return TArray<uint8>();
	}
	return FRL5MeshNames::Resolve(FRL5RigNames::Read(Locked, Record.Key.NumLODs, Record.Composition), *Record.Capture).ToCooked(Record.Key.RigDigest, *Record.Capture);
}

FString FRL5ImageExtension::GetMeshDataCookKey(const IDNA3MeshDataInputs& Inputs) const
{
	using namespace UE::RL5Module::Private;

	const FMeshRecordInputs& Record = RecordInputsOf(Inputs);
	return FString::Printf(TEXT("%s Rig=%016llx LODs=%u Mesh=%016llx"), *MeshNamesRecordCode(), static_cast<unsigned long long>(Record.Key.RigDigest),
		Record.Key.NumLODs, static_cast<unsigned long long>(MeshNamesDigestOf(*Record.Capture)));
}

FString FRL5ImageExtension::ValidateCookedMeshData(TConstArrayView<uint8> Cooked, const IDNA3MeshDataInputs& Inputs) const
{
	using namespace UE::RL5Module::Private;

	const FMeshRecordInputs& Record = RecordInputsOf(Inputs);
	const FRL5RecordVerdict Verdict = FRL5MeshNames::FromCooked(Cooked, Record.Key.RigDigest, *Record.Capture, Record.Key.NumLODs);
	return Verdict.HasValue() ? FString() : FString(DescribeRecordRefusal(Verdict.GetError()));
}

void FRL5ImageExtension::HashMeshDataCookDependency(FCbFieldViewIterator, UE::Cook::FCookDependencyContext& Context)
{
	const FString Code = UE::RL5Module::Private::MeshNamesRecordCode();
	Context.Update(*Code, static_cast<uint64>(Code.Len()) * sizeof(TCHAR));
}

TArray<UE::Cook::FCookDependency, TInlineAllocator<3>> FRL5ImageExtension::GetCookDependencies(const ITargetPlatform* Target, EDNA3CookOutput Output) const
{
	TArray<UE::Cook::FCookDependency, TInlineAllocator<3>> Dependencies;
	if (Output == EDNA3CookOutput::MeshData)
	{
		Dependencies.Add(UE::Cook::FCookDependency::Function(UE_COOK_DEPENDENCY_FUNCTION_CALL(HashMeshNamesRecordForm), FCbFieldIterator()));
		return Dependencies;
	}
	FCbWriter Arguments;
	Arguments.AddString((Target != nullptr ? Target : GetTargetPlatformManagerRef().GetRunningTargetPlatform())->PlatformName());
	Dependencies.Add(UE::Cook::FCookDependency::Function(UE_COOK_DEPENDENCY_FUNCTION_CALL(HashRigLogic5Cook), Arguments.Save()));
	Dependencies.Add(UE::Cook::FCookDependency::ConsoleVariable(TEXT("a.RigLogic5.RepresentationPolicy"), Target, true));
	Dependencies.Add(UE::Cook::FCookDependency::SettingsObject(GetDefault<URL5Settings>()));
	return Dependencies;
}

void FRL5ImageExtension::HashCookDependency(FCbFieldViewIterator Args, UE::Cook::FCookDependencyContext& Context)
{
	const FString PlatformName(Args.AsString());
	const ITargetPlatform* Target = GetTargetPlatformManagerRef().FindTargetPlatform(PlatformName);
	if (Target == nullptr)
	{
		Context.LogError(FString::Printf(TEXT("%s is no target platform the editor holds"), *PlatformName));
		return;
	}
	Context.Update(DNA3LIB_RIGLOGIC5_REVISION, sizeof(DNA3LIB_RIGLOGIC5_REVISION) - 1);
	const uint8 Form = FRL5Configuration::CookedConfigurationForm;
	Context.Update(&Form, sizeof(Form));
	HashCookResolution(GetDumpConfiguration(n2io::PersistentId(), Target), FRL5Configuration(n2io::PersistentId(), Target), Context);
}

void FRL5ImageExtension::HashCookResolution(const FRL5Configuration& Dumped, const FRL5Configuration& Carried, UE::Cook::FCookDependencyContext& Context)
{
	const uint8 Resolved[] = {static_cast<uint8>(Dumped.FloatingPointType), static_cast<uint8>(Carried.FloatingPointModel), static_cast<uint8>(Carried.InstructionSet),
		static_cast<uint8>(Dumped.InstructionSet)};
	Context.Update(Resolved, sizeof(Resolved));
}

void FRL5ImageExtension::OnCookEvent(UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& CookContext, EDNA3CookOutput Output) const
{
	if (CookEvent != UE::Cook::ECookEvent::PlatformCookDependencies || !CookContext.IsCooking())
	{
		return;
	}
	for (UE::Cook::FCookDependency& Dependency : GetCookDependencies(CookContext.GetTargetPlatform(), Output))
	{
		CookContext.AddSaveBuildDependency(MoveTemp(Dependency));
	}
}
#endif
