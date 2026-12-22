// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RL5RigLogic.h"

#include "DNA3Asset.h"
#include "DNA3ByteSource.h"
#include "DNA3Image.h"
#include "DNA3ImageExtension.h"
#include "DNA3Module.h"
#include "DNA3RigLODs.h"
#include "RL5Module.h"
#include "RL5Result.h"
#include "RL5RigInstance.h"
#include "RL5Settings.h"
#include "UObject/Class.h"
#include "UObject/UObjectGlobals.h"
#if WITH_EDITOR
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#endif

#include <dna3/DNA.h>
#include <dna3/Fragment.h>
#include <dna3/views/Descriptor.h>
#include <dna3algo/Characterization.h>
#include <riglogic5/modules/AnimatedMaps.h>
#include <riglogic5/modules/BlendShapeChannels.h>
#include <riglogic5/modules/Constraints.h>
#include <riglogic5/modules/GUIToRaw.h>
#include <riglogic5/modules/Joints.h>
#include <riglogic5/modules/ML.h>
#include <riglogic5/modules/PSD.h>
#include <riglogic5/modules/RBF.h>
#include <riglogic5/modules/Swing.h>
#include <riglogic5/modules/Twist.h>
#include <riglogic5/riglogic/CompiledUnits.h>
#include <riglogic5/riglogic/Filters.h>
#include <riglogic5/riglogic/Modules.h>

namespace UE::RL5Module::Private
{
	// The library's built-in modules, in Modules::builtins' order, the plan's tie-break among independent steps; the
	// one table the rig is built from and an arrival's ids are named by, as the library lists no rig's unit types.
	static constexpr rl5::UnitType UnitTypes[] = {
		rl5::modules::GUIToRaw::unitType(),
		rl5::modules::PSD::unitType(),
		rl5::modules::ML::unitType(),
		rl5::modules::RBF::unitType(),
		rl5::modules::Joints::unitType(),
		rl5::modules::Twist::unitType(),
		rl5::modules::Swing::unitType(),
		rl5::modules::Constraints::unitType(),
		rl5::modules::BlendShapeChannels::unitType(),
		rl5::modules::AnimatedMaps::unitType(),
	};

	struct FModuleFactory
	{
		rl5::ComputeModuleCreator Create;
		rl5::ComputeModuleDestroyer Destroy;
	};

	// Parallel to UnitTypes.
	static const FModuleFactory ModuleFactories[] = {
		{rl5::modules::GUIToRaw::create, rl5::modules::GUIToRaw::destroy},
		{rl5::modules::PSD::create, rl5::modules::PSD::destroy},
		{rl5::modules::ML::create, rl5::modules::ML::destroy},
		{rl5::modules::RBF::create, rl5::modules::RBF::destroy},
		{rl5::modules::Joints::create, rl5::modules::Joints::destroy},
		{rl5::modules::Twist::create, rl5::modules::Twist::destroy},
		{rl5::modules::Swing::create, rl5::modules::Swing::destroy},
		{rl5::modules::Constraints::create, rl5::modules::Constraints::destroy},
		{rl5::modules::BlendShapeChannels::create, rl5::modules::BlendShapeChannels::destroy},
		{rl5::modules::AnimatedMaps::create, rl5::modules::AnimatedMaps::destroy},
	};
	static_assert(UE_ARRAY_COUNT(UnitTypes) == UE_ARRAY_COUNT(ModuleFactories), "one factory per unit type");

	// The first of the built-ins a rig under Configuration holds a module of: GUIToRaw, first, makes none without a GUI mapping -
	// its create answers null and the rig registers nothing for it, so a reserve naming its type is UnknownUnitType -
	// and is registered only under one.
	static int32 FirstBuiltInOf(const rl5::Configuration& Configuration)
	{
		static_assert(rl5::modules::GUIToRaw::unitType() == UnitTypes[0], "GUIToRaw leads the table");
		return Configuration.guiMapping == n2io::PersistentId() ? 1 : 0;
	}

	static TConstArrayView<rl5::UnitType> UnitTypesOf(const rl5::Configuration& Configuration)
	{
		return TConstArrayView<rl5::UnitType>(UnitTypes).RightChop(FirstBuiltInOf(Configuration));
	}

	static pma::ScopedPtr<rl5::Modules> MakeModules(const rl5::Configuration& Configuration, rl5::UnitRepresentation Representation, pma::MemoryResource* Scratch)
	{
		pma::ScopedPtr<rl5::Modules> Modules{rl5::Modules::create(Scratch)};
		constexpr int32 NumBuiltIns = static_cast<int32>(UE_ARRAY_COUNT(UnitTypes));
		for (int32 Index = FirstBuiltInOf(Configuration); Index < NumBuiltIns; ++Index)
		{
			Modules->add(UnitTypes[Index], rl5::kCPUBackend, ModuleFactories[Index].Create, ModuleFactories[Index].Destroy);
			Modules->setRepresentation(UnitTypes[Index], Representation);
		}
		return Modules;
	}

	static rl5::Configuration ToLibrary(const FRL5Configuration& Configuration)
	{
		rl5::Configuration Result;
		// Every rig the plugin makes holds joint rotations as quaternions: FRL5MeshMapping::Compose reads them so.
		Result.rotationType = rl5::RotationType::Quaternions;
		Result.translationPruningThreshold = Configuration.TranslationPruningThreshold;
		Result.rotationPruningThreshold = Configuration.RotationPruningThreshold;
		Result.scalePruningThreshold = Configuration.ScalePruningThreshold;
		Result.guiMapping = Configuration.GUIMapping;
		Result.composition = Configuration.Composition;
		Result.cpu.instructionSet = static_cast<rl5::InstructionSet>(Configuration.InstructionSet);
		Result.cpu.floatingPointType = static_cast<rl5::FloatingPointType>(Configuration.FloatingPointType);
		Result.cpu.floatingPointModel = static_cast<rl5::FloatingPointModel>(Configuration.FloatingPointModel);
		Result.cpu.prefetch = Configuration.bPrefetch;
		return Result;
	}

	// ToLibrary's casts, and FRL5Configuration's member initializers casting back, carry each value across unchanged.
	static_assert(static_cast<uint8>(ERL5InstructionSet::Any) == static_cast<uint8>(rl5::InstructionSet::Any));
	static_assert(static_cast<uint8>(ERL5InstructionSet::Scalar) == static_cast<uint8>(rl5::InstructionSet::Scalar));
	static_assert(static_cast<uint8>(ERL5InstructionSet::SSE) == static_cast<uint8>(rl5::InstructionSet::SSE));
	static_assert(static_cast<uint8>(ERL5InstructionSet::AVX) == static_cast<uint8>(rl5::InstructionSet::AVX));
	static_assert(static_cast<uint8>(ERL5InstructionSet::AVX512) == static_cast<uint8>(rl5::InstructionSet::AVX512));
	static_assert(static_cast<uint8>(ERL5InstructionSet::NEON) == static_cast<uint8>(rl5::InstructionSet::NEON));
	static_assert(static_cast<uint8>(ERL5FloatingPointType::Float) == static_cast<uint8>(rl5::FloatingPointType::Float));
	static_assert(static_cast<uint8>(ERL5FloatingPointType::HalfFloat) == static_cast<uint8>(rl5::FloatingPointType::HalfFloat));
	static_assert(static_cast<uint8>(ERL5FloatingPointModel::Default) == static_cast<uint8>(rl5::FloatingPointModel::Default));
	static_assert(static_cast<uint8>(ERL5FloatingPointModel::Precise) == static_cast<uint8>(rl5::FloatingPointModel::Precise));
	static_assert(static_cast<uint8>(ERL5FloatingPointModel::Fast) == static_cast<uint8>(rl5::FloatingPointModel::Fast));
}

FRL5Configuration::FRL5Configuration(n2io::PersistentId InComposition)
	: TranslationPruningThreshold(GetDefault<URL5Settings>()->TranslationPruningThreshold)
	, RotationPruningThreshold(GetDefault<URL5Settings>()->RotationPruningThreshold)
	, ScalePruningThreshold(GetDefault<URL5Settings>()->ScalePruningThreshold)
	, Composition(InComposition)
{
}

#if WITH_EDITOR
FRL5Configuration::FRL5Configuration(n2io::PersistentId InComposition, const ITargetPlatform* Target)
	: FRL5Configuration(InComposition)
{
	const URL5Settings& Settings = *GetDefault<URL5Settings>();
	const FName Platform(*(Target != nullptr ? Target : GetTargetPlatformManagerRef().GetRunningTargetPlatform())->IniPlatformName());
	FloatingPointType = Settings.GetFloatingPointType(Platform);
	FloatingPointModel = Settings.GetFloatingPointModel(Platform);
	InstructionSet = Settings.GetInstructionSet(Platform);
}
#endif

TOptional<FRL5Configuration> FRL5Configuration::OfAsset(const UDNA3Asset& Asset, const ITargetPlatform* Running)
{
	// Bytes of another form, or no cook of this build writes, name no configuration.
	const TArray<uint8>& Cooked = Asset.GetCookedConfiguration();
	if (Cooked.Num() == 4 && Cooked[0] == CookedConfigurationForm && Cooked[1] <= static_cast<uint8>(ERL5FloatingPointType::HalfFloat)
		&& Cooked[2] <= static_cast<uint8>(ERL5FloatingPointModel::Fast) && Cooked[3] <= static_cast<uint8>(ERL5InstructionSet::NEON))
	{
		FRL5Configuration Result(Asset.GetComposition());
		Result.FloatingPointType = static_cast<ERL5FloatingPointType>(Cooked[1]);
		Result.FloatingPointModel = static_cast<ERL5FloatingPointModel>(Cooked[2]);
		Result.InstructionSet = static_cast<ERL5InstructionSet>(Cooked[3]);
		return Result;
	}
#if WITH_EDITOR
	if (Running != nullptr)
	{
		return FRL5Configuration(Asset.GetComposition(), Running);
	}
#endif
	return TOptional<FRL5Configuration>();
}

TArray<uint8> FRL5Configuration::ToCookedConfiguration() const
{
	return TArray<uint8>{static_cast<uint8>(CookedConfigurationForm), static_cast<uint8>(FloatingPointType), static_cast<uint8>(FloatingPointModel), static_cast<uint8>(InstructionSet)};
}

FRL5Configuration FRL5Configuration::Resolved() const
{
	const rl5::ActiveFeatures Active = UE::RL5Module::Private::ToLibrary(*this).active();
	FRL5Configuration Result = *this;
	Result.InstructionSet = static_cast<ERL5InstructionSet>(Active.instructionSet);
	Result.FloatingPointType = static_cast<ERL5FloatingPointType>(Active.floatingPointType);
	Result.FloatingPointModel = static_cast<ERL5FloatingPointModel>(Active.floatingPointModel);
	return Result;
}

rl5::Result FRL5RigLogic::Validate(const FDNA3LockedImage& Locked, const FRL5Configuration& Configuration, rl5::UnitRepresentation Representation)
{
	const rl5::Configuration LibraryConfiguration = UE::RL5Module::Private::ToLibrary(Configuration);
	const pma::ScopedPtr<rl5::Modules> Modules = UE::RL5Module::Private::MakeModules(LibraryConfiguration, Representation, Locked.GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
	return rl5::RigLogic::validate(Locked.GetDNA(), *Modules, &LibraryConfiguration, Locked.GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
}

rl5::Result UE::RL5Module::Private::ValidateCompiledUnits(const FDNA3LockedImage& Locked, const FRL5Configuration& Configuration, rl5::CompiledUnitCheck Check)
{
	pma::MemoryResource* const Scratch = Locked.GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);
	const rl5::Configuration LibraryConfiguration = ToLibrary(Configuration);
	const pma::ScopedPtr<rl5::Modules> Modules = MakeModules(LibraryConfiguration, rl5::UnitRepresentation::Compiled, Scratch);
	return rl5::CompiledUnits::validate(Locked.GetDNA(), *Modules, &LibraryConfiguration, Check, Scratch);
}

rl5::Result UE::RL5Module::Private::CompiledOnlyRefusal(const FDNA3LockedImage* Locked, const FRL5Configuration& Configuration)
{
	const rl5::Result Whole = Locked != nullptr ? ValidateCompiledUnits(*Locked, Configuration.Resolved(), rl5::CompiledUnitCheck::Restore) : rl5::Result();
	return Whole.status != rl5::Status::Ok ? Whole : rl5::Result(rl5::Status::CompiledUnitRefused, static_cast<std::size_t>(rl5::CompilationStatus::Source));
}

TArray<rl5::UnitType> UE::RL5Module::Private::CompiledUnitTypesOfBuiltIns(pma::MemoryResource* Scratch)
{
	// GUIToRaw makes no module without a GUI mapping; its metadata reads none, so any mapping stands for one. A creator
	// reads its Configuration as handed: the one this machine runs.
	rl5::Configuration Configuration = ToLibrary(FRL5Configuration().Resolved());
	Configuration.guiMapping = n2io::PersistentId(1u, 1u);
	TArray<rl5::UnitType> Types;
	for (const FModuleFactory& Factory : ModuleFactories)
	{
		rl5::ComputeModule* const Module = Factory.Create(Configuration, nullptr, Scratch);
		if (Module != nullptr)
		{
			const rl5::ModuleMetadata Metadata = Module->metadata();
			for (const rl5::UnitType Compiled : {Metadata.compiledUnitType, Metadata.compiledSingletonUnitType})
			{
				if (Compiled != 0u)
				{
					Types.AddUnique(Compiled);
				}
			}
			Factory.Destroy(Module, Scratch);
		}
	}
	return Types;
}

TValueOrError<TSharedRef<FRL5RigLogic>, rl5::Result> FRL5RigLogic::Create(const FDNA3LockedImage& Locked, const FRL5Configuration& Configuration, rl5::UnitRepresentation Representation)
{
	const rl5::Configuration LibraryConfiguration = UE::RL5Module::Private::ToLibrary(Configuration);
	const pma::ScopedPtr<rl5::Modules> Modules = UE::RL5Module::Private::MakeModules(LibraryConfiguration, Representation, Locked.GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
	const TSharedRef<FRL5RigLogic> Result(new FRL5RigLogic(Locked.GetMemoryResources()));
	Result->Rig.reset(rl5::RigLogic::create(Locked.GetDNA(), *Modules, &LibraryConfiguration, Locked.GetMemoryResources()->Get(EDNA3MemoryCategory::Rig)));
	if (!Result->Rig)
	{
		// The library's create names no reason; its validate checks everything create refuses.
		return MakeError(Validate(Locked, Configuration, Representation));
	}
	return MakeValue(Result);
}

#if WITH_EDITOR
FDNA3CookedImage FRL5RigLogic::DumpCompiledUnits(TConstArrayView<uint8> Image, const FRL5Configuration& Configuration, pma::MemoryResource* MemRes)
{
	FDNA3CookedImage Cooked;
	pma::ScopedPtr<trio::MemoryStream> Source = pma::makeScoped<trio::MemoryStream>(MemRes);
	const pma::ScopedPtr<dna3::DNA> DNA = pma::makeScoped<dna3::DNA>(MemRes);
	dna3::Result Loaded(dna3::Status::LoadFailed, 0);
	if (Source->write(reinterpret_cast<const char*>(Image.GetData()), static_cast<std::size_t>(Image.Num())) && Source->seek(0))
	{
		Loaded = DNA->load(Source.get());
	}
	if (!Loaded)
	{
		Cooked.Status = EDNA3CookStatus::Refused;
		Cooked.Message = FString::Printf(TEXT("the image does not load Mutable: %hs"), dna3::statusName(Loaded.status));
		return Cooked;
	}
	const rl5::Configuration LibraryConfiguration = UE::RL5Module::Private::ToLibrary(Configuration);
	const pma::ScopedPtr<rl5::Modules> Modules = UE::RL5Module::Private::MakeModules(LibraryConfiguration, rl5::UnitRepresentation::Compiled, MemRes);
	TArray<rl5::CompiledUnits*, TInlineAllocator<4>> Extensions;
	for (dna3::Fragment* Fragment : DNA->fragments())
	{
		Extensions.Add(rl5::CompiledUnits::create(Fragment, MemRes));
	}
	// The gates ahead of the cook ran with no extension attached: a compiled unit the image brought is bounded here
	// alone, ahead of the dump and the save's padding scan, which follow its offsets. The bytes are the load's
	// above, so its Header and IndexTable gates stand for them.
	const dna3::Result Gated = DNA->validate(dna3::ValidationTier::UnitLayout);
	// Configuration is read as stated: the units are laid for its instruction set and written in its floating point
	// type, or the library refuses with the reason and no fragment changes.
	const rl5::Result Dumped = Gated ? rl5::RigLogic::dump(DNA.get(), *Modules, LibraryConfiguration, MemRes) : rl5::Result();
	if (!Gated)
	{
		Cooked.Status = EDNA3CookStatus::ImageRefused;
		Cooked.Message = FString::Printf(TEXT("it fails the unit layout gate under the compiled units' declarations: %hs"), dna3::statusName(Gated.status));
	}
	else if (Dumped.status != rl5::Status::Ok)
	{
		Cooked.Status = EDNA3CookStatus::Refused;
		Cooked.Message = FString::Printf(TEXT("the dump refused: %s"), *UE::RL5Module::Private::DescribeResult(Dumped));
	}
	else
	{
		// The compiled units are typed by the extension: the save runs while it stands.
		pma::ScopedPtr<trio::MemoryStream> Target = pma::makeScoped<trio::MemoryStream>(MemRes);
		const dna3::Result Saved = DNA->save(Target.get(), dna3::SavePolicy::Canonical);
		if (Saved)
		{
			Cooked.Bytes = UE::DNA3Module::BytesOf(*Target);
		}
		Cooked.Status = Cooked.Bytes.IsEmpty() ? EDNA3CookStatus::Refused : EDNA3CookStatus::Cooked;
		if (Cooked.Bytes.IsEmpty())
		{
			Cooked.Message = FString::Printf(TEXT("the save refused: %hs"), Saved ? "past 2 GB" : dna3::statusName(Saved.status));
		}
	}
	// An extension dies before its fragment, behind the rig that read through it.
	for (const rl5::CompiledUnits* Each : Extensions)
	{
		rl5::CompiledUnits::destroy(Each);
	}
	return Cooked;
}
#endif

rl5::RigUnitsFilter FRL5RigLogic::MakeUnitsFilter(const FDNA3LockedImage& Locked, const FRL5Configuration& Configuration, dna3::LODRange LODs, rl5::UnitRepresentation Representation, const n2io::ImageFilter* Inner)
{
	pma::MemoryResource* const Scratch = Locked.GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);
	const rl5::Configuration LibraryConfiguration = UE::RL5Module::Private::ToLibrary(Configuration);
	// The filter copies what it reads of the modules: they end here.
	const pma::ScopedPtr<rl5::Modules> Modules = UE::RL5Module::Private::MakeModules(LibraryConfiguration, Representation, Scratch);
	return rl5::RigUnitsFilter(Locked.GetDNA(), *Modules, &LibraryConfiguration, LODs, Representation, Inner, Scratch);
}

uint32 FRL5RigLogic::PairedLODOf(const dna3::DNA& DNA, n2io::PersistentId Composition, TConstArrayView<uint32> MemberAssetIds, const dna3::Fragment& Fragment, uint32 LOD)
{
	const uint32 NumDeclaredLODs = static_cast<uint32>(Fragment.descriptor().numLODs());
	if (NumDeclaredLODs == 0u)
	{
		return MAX_uint32;
	}
	if (UE::DNA3Module::IsOnTheRigsAxis(Composition, Fragment))
	{
		return LOD;
	}
	if (!MemberAssetIds.Contains(static_cast<uint32>(Fragment.assetId())))
	{
		return MAX_uint32;
	}
	const dna3algo::Result Paired = dna3algo::memberLodOf(DNA, Composition, Fragment.assetId(), LOD);
	if (!Paired)
	{
		return MAX_uint32;
	}
	return static_cast<uint32>(Paired.data);
}

FRL5RigLogic::FRL5RigLogic(const TSharedRef<FDNA3MemoryResources>& InMemoryResources)
	: MemoryResources(InMemoryResources)
{
}

FRL5RigLogic::~FRL5RigLogic() = default;

TConstArrayView<float> FRL5RigLogic::GetValues(rl5::AddressSpace AddressSpace) const
{
	const rl5::ConstArrayView<float> Values = Rig->values(AddressSpace);
	return TConstArrayView<float>(Values.data(), static_cast<int32>(Values.size()));
}

rl5::Stats FRL5RigLogic::GetStats() const
{
	rl5::Stats Stats = {};
	Rig->stats(&Stats);
	return Stats;
}

rl5::Result FRL5RigLogic::Evaluate(FRL5RigInstance& Instance) const
{
	return Rig->evaluate(&Instance.GetLibraryInstance());
}

rl5::Result FRL5RigLogic::Rebind(FRL5RigInstance& Instance) const
{
	return Rig->rebind(&Instance.GetLibraryInstance());
}

rl5::Result FRL5RigLogic::Reserve(const dna3::Fragment& Fragment, TConstArrayView<rl5::CompilationId> Ids, rl5::Reservation* Reservation)
{
	return Rig->reserve(Fragment, rl5::ConstArrayView<rl5::CompilationId>(Ids.GetData(), static_cast<std::size_t>(Ids.Num())), Reservation);
}

rl5::Result FRL5RigLogic::Amend(rl5::Compilation* Compilation, rl5::EvaluationPlan* Plan) const
{
	ForTestRecord([](FTestRecord& Record) { Record.NumPlanCallsOnTheGameThread += IsInGameThread() ? 1u : 0u; });
	return Rig->amend(Compilation, Plan);
}

rl5::Result FRL5RigLogic::Link(rl5::EvaluationPlan* Plan) const
{
	ForTestRecord([](FTestRecord& Record) { Record.NumPlanCallsOnTheGameThread += IsInGameThread() ? 1u : 0u; });
	return Rig->link(Plan);
}

rl5::Result FRL5RigLogic::Retire(rl5::CompilationId Id)
{
	return Rig->retire(Id);
}

rl5::Result FRL5RigLogic::Schedule(rl5::EvaluationPlan* Plan)
{
	return Rig->schedule(Plan);
}

rl5::Result FRL5RigLogic::Discard(rl5::Reservation* Reservation)
{
	return Rig->discard(Reservation);
}

TConstArrayView<rl5::UnitType> FRL5RigLogic::GetUnitTypes() const
{
	return UE::RL5Module::Private::UnitTypesOf(Rig->configuration());
}

const rl5::RigLogic& FRL5RigLogic::GetLibraryRig() const
{
	return *Rig;
}
