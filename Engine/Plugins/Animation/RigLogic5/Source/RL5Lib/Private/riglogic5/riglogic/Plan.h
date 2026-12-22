// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "riglogic5/TypeDefs.h"
#include "riglogic5/riglogic/EvaluationPlan.h"
#include "riglogic5/riglogic/Modules.h"
#include "riglogic5/riglogic/Slots.h"
#include "riglogic5/sources/ResidentUnits.h"
#include "riglogic5/types/AddressSpace.h"

#include <dna3/LODSets.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace rl5 {

// How one module's unit of one (fragment, chunk) stands to the rig. Absent is the fragment's own fact, read off its
// index by the call that first shows its descriptor: it lists no unit type of the module at that chunk, so the chunk
// holds no unit whatever names it but the one whose set holds every LOD the fragment declares, where the compile the
// other chunks ask for keeps what they read (`ComputeUnitFlags::Kept`), and no verb moves its standing. Staged is published with
// its unit held back, in no plan: the plans were last scheduled around it (`planAround`).
enum class UnitStanding : std::uint8_t {
    Unlisted,
    Listed,
    Published,
    Staged,
    Absent
};

// The sets of one fragment's chunks, in the fragment's source LODs, as the rig's entry holds them
// (`FragmentCompilations::sets`): `ranges[chunk]` is the span of chunk `chunk`'s set, dna3::kNoLOD for a chunk holding
// none. Where a chunk's set has a gap (`gapped`), behind the spans stand one entry a chunk, the place in `ranges` of its
// first gap as `first` and its number of gaps as `last`, then the gaps of every chunk, then the number of chunks as the
// `first` of the last entry; a fragment whose sets have no gap holds the spans alone.
struct ChunkSets {
    ConstArrayView<dna3::LODRange> ranges;
    bool gapped;

    std::uint32_t numChunks() const {
        return gapped ? ranges[ranges.size() - 1ul].first : static_cast<std::uint32_t>(ranges.size());
    }

    // Chunk `chunk`'s set; dna3::kNoLOD's past numChunks().
    dna3::LODSet setAt(std::uint32_t chunk) const {
        const std::uint32_t numHeld = numChunks();
        if (chunk >= numHeld) {
            return dna3::LODSet{dna3::kNoLOD, {}};
        }
        if (!gapped) {
            return dna3::LODSet{ranges[chunk], {}};
        }
        const dna3::LODRange gaps = ranges[static_cast<std::size_t>(numHeld) + chunk];
        return dna3::LODSet{ranges[chunk], ConstArrayView<dna3::LODRange>{ranges.data() + gaps.first, gaps.last}};
    }
};

// One fragment's compilations, by the fragment's chunks and the rig's modules: `standings[(1 + chunk) * modules +
// moduleIndex]` is the standing of that module's unit of (fragment, chunk), held for every chunk the fragment's stated sets
// name from the call that first showed its descriptor (`hold`), unlisted past them, and row 0 (`singletonRow`) its
// Singleton unit's, held from that call too, ahead of every listing of an id of the fragment (`placeAmended` admits a
// Singleton id on that alone, and `publish` copies a plan's standings over the rig's at their length), absent for a module
// reading none of the fragment's DNA3 Singleton units (`standAbsent`), a holder of every LOD to `runs`; `sets` and `gapped` are
// the chunks' stated sets (`ChunkSets`), copied at that call and held by the rig's entry alone (a plan's copy reads the rig's),
// as the image they were read from may be evicted. Boot lists every module's unit at the chunks it compiles, but one whose
// reserve would wait; a reserve lists the unit it names alone, where it does not stand absent: a unit at a chunk stating no
// LOD does, and a Singleton unit read does not, whatever LODs the fragment declares. A unit reads what its
// module's units of the fragment at the chunks whose sets hold its set's LODs hold, so a plan lists a published unit's
// chunks only where its module's unit is published or absent, with a unit or with none, at every chunk whose set
// holds every LOD of its own's, its own included (`runs`). A fragment has an entry
// from the call that first showed it to the rig, boot or a reserve answered Ok. `numLODs` is the number of LODs it declares
// and `pending` whether it lists an id table whose objects the rig has not assigned at a chunk stating a LOD, or its descriptor
// is unread (`objectsPending`), both as the last call that read it found; inside one asset two counts are dna3algo's to
// report. `numOpenReservations` is the rig's own: the reservations a fill opened of the fragment and no `discard`, destroy or
// later fill closed; a plan's entry holds zero.
struct FragmentCompilations {
    FragmentKey key;
    Vector<UnitStanding> standings;
    Vector<dna3::LODRange> sets;
    // pairingOf, read where its LOD count is read: by boot or, its descriptor loaded later or the fragment shown later,
    // by its first `reserve`.
    std::uint32_t pairing;
    std::uint32_t numLODs;
    bool pending;
    // In the padding behind `pending`: an entry is the size it would be without it.
    bool gapped;
    std::uint32_t numOpenReservations;

    // The row of a module's unit at chunk `chunk`.
    static std::size_t rowOf(n2io::UnitId chunk) {
        return std::size_t{chunk} + 1u;
    }

    // The row of a module's Singleton unit.
    static std::size_t singletonRow() {
        return 0u;
    }

    std::uint32_t numChunksHeld(std::uint32_t numModules) const {
        return ((numModules == 0u) || (standings.size() < numModules))
                   ? 0u
                   : static_cast<std::uint32_t>((standings.size() / numModules) - 1u);
    }

    UnitStanding standing(std::size_t row, std::uint32_t moduleIndex, std::uint32_t numModules) const {
        const bool held = (numModules != 0u) && (row < (standings.size() / numModules));
        return held ? standings[(row * numModules) + moduleIndex] : UnitStanding::Unlisted;
    }

    // Holds a standing of every module's Singleton unit and of its units at the chunks below `chunks`.
    void hold(std::uint32_t chunks, std::uint32_t numModules) {
        if ((chunks > numChunksHeld(numModules)) || (standings.size() < numModules)) {
            standings.resize((std::size_t{chunks} + 1u) * numModules, UnitStanding::Unlisted);
        }
    }

    // A row is one past the last chunk it needs held, the Singleton units' none.
    void stand(std::size_t row, std::uint32_t moduleIndex, UnitStanding to, std::uint32_t numModules) {
        hold(static_cast<std::uint32_t>(row), numModules);
        standings[(row * numModules) + moduleIndex] = to;
    }

    // Whether a unit standing `at` holds back the LODs of its chunk's set: every standing but Published and Absent
    // (Unlisted, Listed or Staged), two compares on the walks' path. The walks below ask it ahead of the chunk's set: a
    // byte read, where a set's test walks its gaps, and `waits` walks every chunk once a LOD and module.
    static bool stalls(UnitStanding at) {
        return (at != UnitStanding::Published) && (at != UnitStanding::Absent);
    }

    // Whether the Singleton unit of `moduleIndex` stalls: it holds back every LOD its module's chunks are active
    // at, both in what runs (`runs`) and in what waits (`waits`).
    bool singletonStalls(std::uint32_t moduleIndex, std::uint32_t numModules) const {
        return stalls(standing(singletonRow(), moduleIndex, numModules));
    }

    // Whether the published unit of `moduleIndex` at `chunk` is in the plans: its chunk states a LOD, its module's Singleton
    // unit does not stall, and no chunk held (`numChunksHeld`) whose set, as the rig's entry holds the sets
    // (`held`), holds every LOD of its set stalls. No chunk id is compared for order.
    bool runs(n2io::UnitId chunk, std::uint32_t moduleIndex, const ChunkSets& held, std::uint32_t numModules) const {
        const dna3::LODSet own = held.setAt(chunk);
        if (!holdsALOD(own) || singletonStalls(moduleIndex, numModules)) {
            return false;
        }
        const std::uint32_t numHolders = std::min(numChunksHeld(numModules), held.numChunks());
        for (std::uint32_t holder = 0u; holder < numHolders; ++holder) {
            if (stalls(standing(rowOf(holder), moduleIndex, numModules)) && holdsEvery(held.setAt(holder), own)) {
                return false;
            }
        }
        return true;
    }

    // Whether a unit of `moduleIndex` at a chunk whose set holds the source LOD `lod`, among the chunks held, stalls, or
    // its Singleton unit does where such a chunk's unit is not Absent: a unit the fragment does not stand
    // Absent waits, listed or not, and a chunk whose gap holds `lod` does not. A published unit that does not run
    // (`runs`) needs no clause of its own: the unit that holds it back holds `lod` too.
    bool waits(std::uint32_t lod, std::uint32_t moduleIndex, const ChunkSets& held, std::uint32_t numModules) const {
        const std::uint32_t numChunks = std::min(numChunksHeld(numModules), held.numChunks());
        bool active = false;
        for (std::uint32_t chunk = 0u; chunk < numChunks; ++chunk) {
            const UnitStanding at = standing(rowOf(chunk), moduleIndex, numModules);
            if ((at != UnitStanding::Absent) && held.setAt(chunk).activeAt(lod)) {
                if (stalls(at)) {
                    return true;
                }
                active = true;
            }
        }
        return active && singletonStalls(moduleIndex, numModules);
    }
};

// One step of one LOD's plan, the declared chunk `chunk` of its unit: what dispatch reads and a Step is formed from
// (`StepList`). `exclusive` is what the plan tells the module's `evaluate`; `overwrites` that the
// step stores its slots outright, as their first writer (`exclusive`) or over the writers before it
// (`StorePolicy::Overwrite`), read by the Differentiator alone.
// A step's ranges of the LOD's clears and dependencies run from the ends of the step before it, 0 for the LOD's
// first step, to its own: the link appends both tables in step order.
struct PlanStep {
    PlanIndex unitIndex;
    PlanIndex clearsEnd;
    PlanIndex chunk;
    PlanIndex dependenciesEnd;
    bool exclusive;
    bool overwrites;
};

inline PlanIndex clearsFirstOf(const PlanStep* records, std::size_t step) {
    return (step == 0ul) ? PlanIndex{0u} : records[step - 1ul].clearsEnd;
}

inline PlanIndex dependenciesFirstOf(const PlanStep* records, std::size_t step) {
    return (step == 0ul) ? PlanIndex{0u} : records[step - 1ul].dependenciesEnd;
}

// A unit's index stays below the ceiling: `kLeftOutUnit` names in a record a unit the link left out.
constexpr std::size_t kPlanCeiling = std::numeric_limits<PlanIndex>::max();
constexpr PlanIndex kLeftOutUnit = static_cast<PlanIndex>(kPlanCeiling);

// The steps of one LOD that stand directly behind one another and are consecutive chunks of one unit: what the
// one call evaluates by one module call, the chunks of `chunk` behind their clears. The module and the unit are
// the published unit's, held here so a dispatch reads one record.
struct StepDispatch {
    const ComputeModule* computeModule;
    const ComputeUnit* unit;
    PlanIndex unitIndex;
    PlanIndex clearsFirst;
    PlanIndex clearsEnd;
    Chunk chunk;
};

// A compiled unit, as the plan and dispatch see it; `memRes` is the resource the unit and its declarations,
// `ports`, live on. A record names its unit and owns nothing: the plan holding it owns the unit or not
// (`EvaluationPlan::Impl`), so a linked plan holds the records of the rig's units beside its own. `representation`
// and `status` are the compilation's that made it, held in the padding behind `backend`.
struct PublishedUnit {
    CompilationId compilation;
    std::uint32_t fragmentIndex;
    Backend backend;
    UnitRepresentation representation;
    CompilationStatus status;
    std::uint32_t moduleIndex;
    const ComputeModule* computeModule;
    ComputeUnit* unit;
    MemoryResource* memRes;
    UnitPorts* ports;
};

static_assert(offsetof(PublishedUnit, moduleIndex) == offsetof(PublishedUnit, backend) + sizeof(std::uint32_t),
              "the representation and status bytes stay in the padding behind backend");

// A unit amended into a plan: `listed` is whether its schedule lists the id published, as the reservation's entry
// told its compile; `unit.unit` is null for an id whose compile made no unit, which publishes the id with none.
struct AmendedUnit {
    PublishedUnit unit;
    bool listed;
};

struct UnitTypeGroup {
    UnitType unitType;
    PlanIndex first;
    PlanIndex length;
};

// One LOD's Prepare and Compute step positions grouped by unit type, each group in plan order:
// `positions[first, first + length)` of a `groups` entry.
struct UnitTypeIndex {
    Vector<PlanIndex> positions;
    Vector<UnitTypeGroup> groups;

    explicit UnitTypeIndex(MemoryResource* memRes) :
        positions{memRes},
        groups{memRes} {
    }
};

// The place of the lowest set bit of `bits`, not 0: the de Bruijn sequence 0x03f79d71b4cb0a89 places it.
inline std::size_t lowestBit(std::uint64_t bits) {
    static constexpr std::uint8_t kPlaces[64] = {0,  1,  48, 2,  57, 49, 28, 3,  61, 58, 50, 42, 38, 29, 17, 4,
                                                 62, 55, 59, 36, 53, 51, 43, 22, 45, 39, 33, 30, 24, 18, 12, 5,
                                                 63, 47, 56, 27, 60, 41, 37, 16, 54, 35, 52, 21, 44, 32, 23, 11,
                                                 46, 26, 40, 15, 34, 20, 31, 10, 25, 14, 19, 9,  13, 8,  7,  6};
    return kPlaces[((bits & (~bits + 1u)) * std::uint64_t{0x03f79d71b4cb0a89u}) >> 58u];
}

// Chunks of units by their ids: each id once, and per id its chunks, ascending.
struct UnitChunks {
    Vector<CompilationId> ids;
    Vector<Vector<std::uint32_t>> chunks;

    explicit UnitChunks(MemoryResource* memRes) :
        ids{memRes},
        chunks{memRes} {
    }

    void name(CompilationId id, std::uint32_t chunk) {
        const auto named = std::find(ids.begin(), ids.end(), id);
        const auto at = static_cast<std::size_t>(named - ids.begin());
        if (named == ids.end()) {
            ids.push_back(id);
            chunks.emplace_back();
        }
        Vector<std::uint32_t>& listed = chunks[at];
        const auto place = std::lower_bound(listed.begin(), listed.end(), chunk);
        if ((place == listed.end()) || (*place != chunk)) {
            listed.insert(place, chunk);
        }
    }

    void clear() {
        ids.clear();
        chunks.clear();
    }

    // `other` holds its lists on the same resource.
    void swap(UnitChunks& other) {
        ids.swap(other.ids);
        chunks.swap(other.chunks);
    }
};

// The rig's plans and everything `schedule` puts in place with them, one object the swap exchanges whole: every
// table on the plan's own resource, so the rig's schedule allocates and frees nothing (a pma container exchanges
// its storage only with one of its own resource). In the rig: its plans over its units, which it owns. In a host's
// plan: the units amended into it, owned; once linked, the plans `schedule` swaps in, whose `units` are the rig's
// records of the units it keeps, owned by the rig, and the amended ones behind them; once scheduled, the units of the
// rig's former plans and no plan: those the rig no longer keeps - the retired - it owns, the kept ones being null.
struct EvaluationPlan::Impl {
    MemoryResource* memRes;
    Vector<Vector<PlanStep>> records;
    Vector<Vector<StepDispatch>> dispatches;
    // Per LOD of `records` and fragment of `fragments`: the source LOD the rig evaluates the fragment at there
    // (`Chunk::sourceLOD`), what a step form dispatches by.
    Vector<Vector<std::uint32_t>> sourceLODs;
    Vector<Vector<ClearRange>> clears;
    Vector<Vector<PlanIndex>> dependencies;
    Vector<UnitTypeIndex> byUnitType;
    // Per rig LOD: whether it has a plan, which it has where no fragment's unit serving it waits
    // (`FragmentCompilations::waits`) as the link found the standings; a LOD with none holds no record. A plan is
    // ordered where its LOD comes to have one or its steps change, and is otherwise kept as it was ordered.
    Vector<std::uint8_t> resident;
    // The ones of `resident`, written with it: a whole evaluate of a rig whose every LOD has a plan tests no LOD.
    std::uint32_t numPlanned;
    // The LODs the link ordered.
    std::uint32_t numOrdered;
    // What the records index: a record's `unitIndex` is the unit's place here.
    Vector<PublishedUnit> units;
    // Per scalar space and slot: a step of some plan writes it, or wrote it before its unit was retired or its LOD's
    // plan lost the step. Such a slot stays the modules': it reads neutral and takes no setter until a step writes
    // it again, and a lane's setLOD leaves it neutral. Slot s is bit s % 64 of word s / 64. The rig's holds every
    // slot assigned: its link sized it and a reserve that assigns one sizes it again, and a link a reserve moved past
    // is never scheduled.
    Vector<Vector<std::uint64_t>> moduleWritten;
    // The rig that last amended into or linked the plan, null until then and again once `remove` takes its last
    // amended unit while it holds no link.
    const SlotTables* tables;
    Vector<AmendedUnit> amended;
    // Of a link: the fragments' standings as the schedule leaves them, the rig's units it keeps, in order, as the
    // first `kept.size()` of `units`, the rig's revision it was made at and whether it ordered a plan, gave a LOD its
    // plan or took one, or left a unit of the rig out.
    Vector<FragmentCompilations> fragments;
    Vector<std::uint32_t> kept;
    // The Compute chunks of the units `EvaluationPlan::cycles` names: the chunks a forced compile of each splits, as far as
    // its module can; `clear` leaves them. No smaller set is sure to open every cycle: the link sees a chunk's reads and writes
    // as one union, not which read feeds which write.
    UnitChunks cycleChunks;
    std::uint64_t revision;
    bool linked;
    bool planning;

    explicit Impl(MemoryResource* memRes_) :
        memRes{memRes_},
        records{memRes_},
        dispatches{memRes_},
        sourceLODs{memRes_},
        clears{memRes_},
        dependencies{memRes_},
        byUnitType{memRes_},
        resident{memRes_},
        numPlanned{},
        numOrdered{},
        units{memRes_},
        moduleWritten{memRes_},
        tables{nullptr},
        amended{memRes_},
        fragments{memRes_},
        kept{memRes_},
        cycleChunks{memRes_},
        revision{},
        linked{false},
        planning{false} {
    }

    // Destroys, in reverse publish order, the units the plan owns.
    ~Impl() {
        clear();
        for (auto held = amended.rbegin(); held != amended.rend(); ++held) {
            destroy(&held->unit);
        }
    }

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    static void destroy(PublishedUnit* unit) {
        if (unit->unit != nullptr) {
            unit->computeModule->destroyUnit(unit->unit, unit->memRes);
            PolyAllocator<UnitPorts>{unit->memRes}.deleteObject(unit->ports);
            unit->unit = nullptr;
            unit->ports = nullptr;
        }
    }

    // Destroys the units of `units` the plan owns - none of a link's - and leaves it holding no plan.
    void clear() {
        if (!linked) {
            for (auto held = units.rbegin(); held != units.rend(); ++held) {
                destroy(&*held);
            }
        }
        units.clear();
        records.clear();
        dispatches.clear();
        sourceLODs.clear();
        clears.clear();
        dependencies.clear();
        byUnitType.clear();
        resident.clear();
        numPlanned = 0u;
        numOrdered = 0u;
        moduleWritten.clear();
        fragments.clear();
        kept.clear();
        linked = false;
        planning = false;
    }

    // Leaves the plan its amended units and no link.
    void unlink() {
        if (linked) {
            clear();
        }
        cycleChunks.clear();
    }

    void remove(CompilationId id) {
        for (auto held = amended.begin(); held != amended.end(); ++held) {
            if (held->unit.compilation == id) {
                unlink();
                destroy(&held->unit);
                amended.erase(held);
                if (amended.empty() && units.empty()) {
                    tables = nullptr;
                }
                return;
            }
        }
    }

    // Whether the plan holds lists for `lod`, every per-LOD table being as long as `records`: it does up to the last
    // LOD of the rig evaluating a fragment at a LOD of the span a published unit's chunk states.
    bool lists(std::uint32_t lod) const {
        return lod < records.size();
    }

    bool hasPlan(std::uint32_t lod) const {
        return (lod < resident.size()) && (resident[lod] != 0u);
    }

    bool writtenByModule(AddressSpace addressSpace, Slot slot) const {
        return ((moduleWritten[spaceIndex(addressSpace)][static_cast<std::size_t>(slot) >> 6u] >> (slot & 63u)) & 1u) != 0u;
    }
};

// The Content check's dump: RigLogic::dump(Fragment*) of `rig` writing into `fragment`, a twin of `source`, the fragment
// the rig was made of, what it writes into `source`.
struct RigLogicAccess {
    static Result dump(const RigLogic& rig, const Fragment& source, Fragment* fragment);
};

// A plan's tables, which their tests read without a rig of their own.
struct EvaluationPlanAccess {
    static const EvaluationPlan::Impl& impl(const EvaluationPlan& plan) {
        return *plan.pImpl;
    }
};

}  // namespace rl5
