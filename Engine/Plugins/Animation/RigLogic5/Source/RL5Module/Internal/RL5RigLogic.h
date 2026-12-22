// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Containers/ArrayView.h"
#include "Containers/UnrealString.h"
#include "Templates/SharedPointer.h"
#include "Templates/ValueOrError.h"

#include "RL5Configuration.h"

#include <pma/ScopedPtr.h>
#include <riglogic5/riglogic/CompiledUnits.h>
#include <riglogic5/riglogic/Filters.h>
#include <riglogic5/riglogic/RigLogic.h>
#include <riglogic5/riglogic/Stats.h>

class FDNA3LockedImage;
class FDNA3MemoryResources;
class FRL5RigInstance;
struct FDNA3CookedImage;

namespace UE::RL5Module::Private
{
	// rl5::CompiledUnits::validate (Check) of Locked's compiled units under Configuration: resolved on this machine by the
	// library under Metadata and Content, read as stated under Restore.
	RL5MODULE_API rl5::Result ValidateCompiledUnits(const FDNA3LockedImage& Locked, const FRL5Configuration& Configuration, rl5::CompiledUnitCheck Check);
	// The verdict of a rig refused over an image of compiled units only: the library's Restore check of Locked (null: none
	// asked) under Configuration as this machine runs it, where it refuses. Where it passes, what the rig lacks is a unit
	// that compiles from source, which nothing short of the restore itself judges: CompiledUnitRefused, Source.
	rl5::Result CompiledOnlyRefusal(const FDNA3LockedImage* Locked, const FRL5Configuration& Configuration);
	// The compiled unit types each built-in module dumps, its chunks' and its Singleton unit's, by each module's own
	// metadata, its instance made on Scratch and given back here.
	RL5MODULE_API TArray<rl5::UnitType> CompiledUnitTypesOfBuiltIns(pma::MemoryResource* Scratch);
}

// The compiled rig of one DNA3 image, every resident (fragment, LOD) of it, on the library's built-in modules: shared
// read-only by FRL5RigInstances that evaluate concurrently, each on one thread at a time. The const members are any
// thread's; the non-const ones are reached under an FRL5FrameEnd alone.
class FRL5RigLogic : public TSharedFromThis<FRL5RigLogic>
{
public:
	// Everything Create refuses, as the code the library names it by.
	static RL5MODULE_API rl5::Result Validate(const FDNA3LockedImage& Locked, const FRL5Configuration& Configuration, rl5::UnitRepresentation Representation = rl5::UnitRepresentation::Compiled);

	// The refusal, Validate's and not logged (the residency logs the one that stands), for an image or a Configuration the library refuses. No DNA3 validation gate
	// runs here. The image is not retained: the rig holds its own copy of everything it reads later. Representation: every
	// module's, for the rig's life (rl5::Modules::setRepresentation); under Source no unit restores, a compiled unit
	// resident or not.
	static RL5MODULE_API TValueOrError<TSharedRef<FRL5RigLogic>, rl5::Result> Create(const FDNA3LockedImage& Locked, const FRL5Configuration& Configuration, rl5::UnitRepresentation Representation = rl5::UnitRepresentation::Compiled);

#if WITH_EDITOR
	// The cook's dump: the whole Image loaded Mutable, rl5::RigLogic::dump of the whole DNA for Configuration, read as
	// stated (its instruction set a set, never Any), into every fragment, then saved Canonical into Bytes. ImageRefused
	// where a unit's interior, the compiled units' by their declarations, fails the unit layout gate, ahead of the dump;
	// Refused: Message names the library's status. Game thread; MemRes holds every step's memory.
	static RL5MODULE_API FDNA3CookedImage DumpCompiledUnits(TConstArrayView<uint8> Image, const FRL5Configuration& Configuration, pma::MemoryResource* MemRes);
#endif

	// The units the rig of Locked under Configuration is made from at the rig's LODs LODs, both ends included, in
	// Representation, of those Inner keeps (null: every unit; it outlives the filter): the library's rule alone, each
	// fragment at the own LODs the rig pairs with LODs, its compiled units where its compiled-metadata unit is Ready and
	// accepted, or listed and not Ready, under Compiled, and an id table at a chunk whose set holds no LOD whatever LODs
	// pair. Its tables on Locked's Scratch; it reads the image here alone: the composition's table and the descriptors it
	// pairs by are inline units, held from the load on, so no fetch leaves it stale.
	static RL5MODULE_API rl5::RigUnitsFilter MakeUnitsFilter(const FDNA3LockedImage& Locked, const FRL5Configuration& Configuration, dna3::LODRange LODs, rl5::UnitRepresentation Representation, const n2io::ImageFilter* Inner = nullptr);

	// The LOD of Fragment a rig made under Composition evaluates at the rig's LOD: that LOD on the rig's own axis
	// (under no composition, or as a fragment of the composing asset), else, for a fragment of an asset of
	// MemberAssetIds (UE::DNA3Module::GetCompositionAssetIds of Composition), dna3algo::memberLodOf's Ok answer. Neither
	// is held to the fragment's last LOD, as the library's pairing holds it: an image an asset takes declares one LOD count
	// on the rig's axis (DescriptorMismatch) and pairs no member past its last (CompositionLodMapInvalid), and the answer
	// tests set membership alone, never an index. MAX_uint32 where the fragment declares no LOD count or its descriptor is not resident,
	// for a fragment of an asset Composition does not name, which the rig does not hold, and where memberLodOf answers
	// no LOD (InvalidTarget, or Incomplete while the answer is not known yet).
	static uint32 PairedLODOf(const dna3::DNA& DNA, n2io::PersistentId Composition, TConstArrayView<uint32> MemberAssetIds, const dna3::Fragment& Fragment, uint32 LOD);

	RL5MODULE_API ~FRL5RigLogic();
	FRL5RigLogic(const FRL5RigLogic&) = delete;
	FRL5RigLogic& operator=(const FRL5RigLogic&) = delete;
	FRL5RigLogic(FRL5RigLogic&&) = delete;
	FRL5RigLogic& operator=(FRL5RigLogic&&) = delete;

	// The authored value of every slot of a space, the neutral joint transforms for Transform; empty
	// for a space without authored values.
	RL5MODULE_API TConstArrayView<float> GetValues(rl5::AddressSpace AddressSpace) const;
	RL5MODULE_API rl5::Stats GetStats() const;

	// Every step of every LOD some lane of the instance is at; StaleGeneration for an instance behind the
	// rig's generation, which evaluates nothing.
	RL5MODULE_API rl5::Result Evaluate(FRL5RigInstance& Instance) const;
	// Brings an instance behind the rig's generation to it, its set values kept; the instance's evaluating
	// thread, beside evaluations of other instances.
	rl5::Result Rebind(FRL5RigInstance& Instance) const;
	// The library's calls a unit arrives and leaves by. Reserve, Retire, Schedule and Discard change the rig; Amend and Link
	// write only the compilation and the plan they are handed - and the test record - on the thread that holds them, Link
	// never beside a Reserve, Retire or Schedule.
	RL5MODULE_API rl5::Result Reserve(const dna3::Fragment& Fragment, TConstArrayView<rl5::CompilationId> Ids, rl5::Reservation* Reservation);
	RL5MODULE_API rl5::Result Amend(rl5::Compilation* Compilation, rl5::EvaluationPlan* Plan) const;
	RL5MODULE_API rl5::Result Link(rl5::EvaluationPlan* Plan) const;
	RL5MODULE_API rl5::Result Retire(rl5::CompilationId Id);
	RL5MODULE_API rl5::Result Schedule(rl5::EvaluationPlan* Plan);
	// Closes the reservation a Reserve opened, every compile over it returned. While one is open, a Schedule whose link
	// leaves out a unit of its fragment answers ReservationOpen, and the rig may not end.
	RL5MODULE_API rl5::Result Discard(rl5::Reservation* Reservation);
	// The unit types the rig's modules are registered under, the ones a Reserve names: the library lists none.
	RL5MODULE_API TConstArrayView<rl5::UnitType> GetUnitTypes() const;

	RL5MODULE_API const rl5::RigLogic& GetLibraryRig() const;

private:
	explicit FRL5RigLogic(const TSharedRef<FDNA3MemoryResources>& InMemoryResources);

	friend class FRL5MeshMapping;
	friend class FRL5RigInstance;
	friend struct FRL5SharedRigsTestSeam;

	// The test record: the Amend and Link calls, and the FRL5MeshMapping::Create calls over the rig, made on the game
	// thread so far. Written on the game thread alone.
	struct FTestRecord
	{
		uint32 NumPlanCallsOnTheGameThread = 0;
		uint32 NumMappingsCreatedOnTheGameThread = 0;
	};

#if WITH_DEV_AUTOMATION_TESTS
	template <typename FWrite>
	void ForTestRecord(FWrite&& Write) const
	{
		Write(TestRecord);
	}
#else
	template <typename FWrite>
	void ForTestRecord(FWrite&&) const
	{
	}
#endif

	// The resources of the image the rig was made from: an instance and a mapping made over the rig, on any thread,
	// allocate from them. Declared ahead of Rig: destroyed behind it.
	TSharedRef<FDNA3MemoryResources> MemoryResources;
	pma::ScopedPtr<rl5::RigLogic> Rig;
#if WITH_DEV_AUTOMATION_TESTS
	mutable FTestRecord TestRecord;
#endif
};
