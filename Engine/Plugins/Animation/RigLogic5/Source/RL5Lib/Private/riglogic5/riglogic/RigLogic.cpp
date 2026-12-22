// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "riglogic5/riglogic/RigLogic.h"

#include "riglogic5/TypeDefs.h"
#include "riglogic5/compiledunits/CompiledMetadataCheck.h"
#include "riglogic5/compiledunits/CompiledMetadataReader.h"
#include "riglogic5/compiledunits/CompiledTables.h"
#include "riglogic5/compiledunits/CompiledUnitReplacement.h"
#include "riglogic5/compiledunits/CompiledUnitWriter.h"
#include "riglogic5/modules/GUIToRaw.h"
#include "riglogic5/modules/guitoraw/GUIToRawComputeModule.h"
#include "riglogic5/riglogic/CandidatePlacement.h"
#include "riglogic5/riglogic/ConfigurationValidator.h"
#include "riglogic5/riglogic/Instances.h"
#include "riglogic5/riglogic/LinkedChunks.h"
#include "riglogic5/riglogic/ModuleTable.h"
#include "riglogic5/riglogic/Plan.h"
#include "riglogic5/riglogic/RigInstance.h"
#include "riglogic5/riglogic/RigValidator.h"
#include "riglogic5/riglogic/Slots.h"
#include "riglogic5/riglogic/StepLists.h"
#include "riglogic5/sources/IdTables.h"
#include "riglogic5/sources/ResidentUnits.h"
#include "riglogic5/system/simd/InstructionSets.h"
#include "riglogic5/system/simd/LaneWidths.h"
#include "riglogic5/system/simd/Utils.h"
#include "riglogic5/types/EulerConvention.h"
#include "riglogic5/types/JointAttributes.h"
#include "riglogic5/utils/Components.h"
#include "riglogic5/utils/Macros.h"

#include <dna3/Views.h>
#include <dna3algo/Characterization.h>
#include <n2io/Unit.h>

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <iterator>
#include <limits>
#include <type_traits>
#include <utility>
#if defined(RL5_ADDRESS_SANITIZER)
    #include <sanitizer/asan_interface.h>
#endif

namespace rl5 {

namespace {

std::size_t controlTypeOf(ObjectType kind) {
    if (kind == dna3::objects::RawControl) {
        return static_cast<std::size_t>(ControlType::Raw);
    }
    if (kind == dna3::objects::GUIControl) {
        return static_cast<std::size_t>(ControlType::GUI);
    }
    if (kind == dna3::objects::PSDControl) {
        return static_cast<std::size_t>(ControlType::PSD);
    }
    if (kind == dna3::objects::MLControl) {
        return static_cast<std::size_t>(ControlType::ML);
    }
    if (kind == dna3::objects::RBFControl) {
        return static_cast<std::size_t>(ControlType::RBF);
    }
    if (kind == dna3::objects::ExtensionControl) {
        return static_cast<std::size_t>(ControlType::Extension);
    }
    return kNumControlTypes;
}

// Whether `a` comes ahead of `b` in a LOD's order of its candidates: by module, then asset, fragment and unit id, then
// chunk, an order no value depends on.
bool candidateAhead(const Vector<PublishedUnit>& units, const Candidate& a, const Candidate& b) {
    const CompilationId idA = units[a.unitIndex].compilation;
    const CompilationId idB = units[b.unitIndex].compilation;
    if (units[a.unitIndex].moduleIndex != units[b.unitIndex].moduleIndex) {
        return units[a.unitIndex].moduleIndex < units[b.unitIndex].moduleIndex;
    }
    if (idA.assetId != idB.assetId) {
        return idA.assetId < idB.assetId;
    }
    if (idA.fragmentId != idB.fragmentId) {
        return idA.fragmentId < idB.fragmentId;
    }
    if (idA.unitId != idB.unitId) {
        return idA.unitId < idB.unitId;
    }
    return a.chunk < b.chunk;
}

// Every chunk of a link in turn, a writer numbered by its number in the link.
struct LinkedWriters {
    using Writer = std::uint32_t;

    const LinkedChunks& chunks;

    template<typename TVisit>
    void operator()(TVisit visit) const {
        for (std::uint32_t u = 0u; u + 1ul < chunks.chunkBase.size(); ++u) {
            for (std::uint32_t chunk = chunks.chunkBase[u]; chunk < chunks.chunkBase[u + 1ul]; ++chunk) {
                visit(Candidate{u, chunk - chunks.chunkBase[u], chunk}, chunk);
            }
        }
    }
};

// A LOD's candidates in order, a writer numbered by its index, which fits 16 bits: orderSteps refuses more than
// kPlanCeiling candidates.
struct CandidateWriters {
    using Writer = std::uint16_t;

    const Vector<Candidate>& candidates;

    template<typename TVisit>
    void operator()(TVisit visit) const {
        for (std::size_t i = 0ul; i < candidates.size(); ++i) {
            visit(candidates[i], static_cast<std::uint16_t>(i));
        }
    }
};
static_assert(kPlanCeiling <= std::numeric_limits<std::uint16_t>::max(), "a writer fits 16 bits");

// The writes of space `s` as (slot, writer) pairs, of each writer `writers` yields in the order it yields them.
template<typename TWriters>
struct SpaceWrites {
    const LinkedChunks& linkedChunks;
    TWriters writers;
    std::size_t s;

    template<typename TVisit>
    void operator()(TVisit visit) const {
        const LinkedChunks& chunks = linkedChunks;
        const std::size_t space = s;
        writers([&chunks, space, &visit](const Candidate& candidate, typename TWriters::Writer writer) {
            for (const Slot slot : chunks.writesOf(candidate, space)) {
                visit(static_cast<std::size_t>(slot), writer);
            }
        });
    }
};

// A chunk's reads of one space fall in spans, one ahead of each range of `stated` and one past the last (`range` ==
// `stated.size()`); the span of `range`, its reads from `read` on: [read, ahead) the reads ahead of the range, which
// follow every writer of their slots, and [ahead, last) the range's own. The next range's reads begin at `last`.
struct ReadSpan {
    std::size_t ahead;
    std::size_t last;
};

inline ReadSpan readSpanOf(std::size_t numReads, ConstArrayView<StatedAfter> stated, std::size_t range, std::size_t read) {
    const bool inRange = range < stated.size();
    const std::size_t ahead = std::max(read, inRange ? static_cast<std::size_t>(stated[range].first) : numReads);
    return ReadSpan{ahead, std::max(ahead, inRange ? static_cast<std::size_t>(stated[range].last) : numReads)};
}

// The attribute component `c` of a neutral record carries: its tag, or for an Invalid tag the
// canonical attribute of the component (`first + c`; an Euler record's fourth component is unused).
template<typename TTags>
JointAttribute taggedAttribute(const TTags& tags, std::size_t c, JointAttribute first) {
    const JointAttribute tag = tags[c];
    if (tag != JointAttribute::Invalid) {
        return tag;
    }
    return (c < 3ul) ? attributeAt(first, static_cast<std::uint8_t>(c)) : JointAttribute::Invalid;
}

// A translation or scale record's components by tag, `first` the family's X attribute.
fvec3 neutralVectorOf(const fvec3& record, const dna3::JointAttribute3& tags, JointAttribute first) {
    fvec3 vector{};
    const auto base = static_cast<std::uint8_t>(first);
    for (std::size_t c = 0ul; c < 3ul; ++c) {
        const auto tag = static_cast<std::uint8_t>(taggedAttribute(tags, c, first));
        if ((tag >= base) && (tag < base + 3u)) {
            vector[static_cast<tdm::dim_t>(tag - base)] = record[c];
        }
    }
    return vector;
}

// The record's quaternion or Euler angles in the rig's representation, read as dna3algo reads a rotation
// record: the first slot's tag names the family (Invalid reading as EulerX), a tag outside the family is
// dropped, and an absent or all-zero quaternion record is the identity. The other family's record
// converts through tdm as the kernels convert on write, and never refuses: tdm reads an unauthored
// sequence as the identity.
fvec4 neutralRotationOf(const fvec4& record,
                        const dna3::JointAttribute4& tags,
                        const EulerConvention& convention,
                        RotationType rotationType) {
    const bool quaternionRecord = isQuaternionFamily(taggedAttribute(tags, 0ul, JointAttribute::EulerX));
    float euler[3] = {};
    float quaternion[4] = {};
    for (std::size_t c = 0ul; c < 4ul; ++c) {
        const JointAttribute attribute = taggedAttribute(tags, c, JointAttribute::EulerX);
        if (quaternionRecord && isQuaternionFamily(attribute)) {
            quaternion[componentOf(attribute)] = record[c];
        } else if (!quaternionRecord && isEulerFamily(attribute)) {
            euler[componentOf(attribute)] = record[c];
        }
    }
    if (quaternionRecord && (quaternion[0] == 0.0f) && (quaternion[1] == 0.0f) && (quaternion[2] == 0.0f) &&
        (quaternion[3] == 0.0f)) {
        quaternion[3] = 1.0f;
    }
    const float toRadians = convention.degrees ? static_cast<float>(tdm::pi() / 180.0) : 1.0f;
    if (rotationType == RotationType::Quaternions) {
        if (quaternionRecord) {
            return fvec4{quaternion[0], quaternion[1], quaternion[2], quaternion[3]};
        }
        const tdm::rad3<float> angles{tdm::rad<float>{toRadians * euler[0]},
                                      tdm::rad<float>{toRadians * euler[1]},
                                      tdm::rad<float>{toRadians * euler[2]}};
        const tdm::quat<float> q{angles, convention.sequence, convention.signs};
        return fvec4{q.x, q.y, q.z, q.w};
    }
    if (!quaternionRecord) {
        return fvec4{euler[0], euler[1], euler[2], 0.0f};
    }
    const tdm::quat<float> q{quaternion[0], quaternion[1], quaternion[2], quaternion[3]};
    const tdm::rad3<float> angles = q.euler(convention.sequence, convention.signs);
    const float toUnit = 1.0f / toRadians;
    return fvec4{toUnit * angles[0].value, toUnit * angles[1].value, toUnit * angles[2].value, 0.0f};
}

// The slots a table of `numIds` objects takes: `stride` each, or with `widths` given (parallel to
// the objects) each its own.
std::uint64_t capacityOf(n2io::LengthType numIds, Slot stride, ConstArrayView<std::uint32_t> widths) {
    if (widths.size() == 0ul) {
        return numIds * stride;
    }
    std::uint64_t capacity = 0u;
    for (const std::uint32_t width : widths) {
        capacity += width;
    }
    return capacity;
}

FORCE_INLINE void fill(float* first, float* last, float value) {
    // Left a loop: MSVC's rep stos for it measured the one-lane clears at twice the cycles
    // (an ML face rig, AVX build, pinned: 20k against 10k a frame).
#if defined(_MSC_VER) && !defined(__clang__)
    #pragma loop(no_vector)
#endif
    for (; first != last; ++first) {
        *first = value;
    }
}

// The 4-lane vector of the x64 and AArch64 baselines: this TU opens no instruction-set region, so its code runs on
// every machine the build's lowest set does.
using FillVec = trimd::F128;

// A fill is its vector and the one float, the tail padded to the vector's alignment (C4324).
#ifdef _MSC_VER
    #pragma warning(push)
    #pragma warning(disable : 4324)
#endif
// The two fill forms of the dispatch clears, one value each, `rows` filling whole rows of an
// instance's values and `lanes` a range of lanes inside one. Whole rows of a stride that is not whole vectors (a
// one-lane instance's) are one contiguous range: unaligned vectors from its first float and one more ending at its
// last, which overlaps the one before it, so a range of 4 to 8 floats is two stores and no loop; a shorter one, never
// empty, is its first, middle and last float, which coincide below 3. std::fill_n's call measured dearer on such
// short ranges (an ML face rig's 1246 clear ranges of 4 floats, AVX build, pinned: 14.4k cycles a frame against 9.1k),
// and a loop float by float is 4.5 instructions a float (rig1373b9: 1,784 ranges, 7.8k floats a frame, callgrind).
struct LaneFill {
    FillVec vector;
    float value;

    explicit FORCE_INLINE LaneFill(float value_) :
        vector{value_},
        value{value_} {
    }

    FORCE_INLINE void rows(float* first, float* last) const {
        const auto length = static_cast<std::size_t>(last - first);
        assert(length != 0ul);
        if (length < FillVec::size()) {
            first[0] = value;
            first[length / 2ul] = value;
            last[-1] = value;
            return;
        }
        float* const lastVector = last - FillVec::size();
        for (; first < lastVector; first += FillVec::size()) {
            vector.unalignedStore(first);
        }
        vector.unalignedStore(lastVector);
    }

    FORCE_INLINE void lanes(float* first, float* last) const {
        fill(first, last, value);
    }
};

// For a stride of whole FillVecs: every row of a space's cache-line aligned values then starts
// FillVec-aligned, so whole rows are whole aligned vectors; a range inside a row is not.
struct VectorFill {
    FillVec vector;
    float value;

    explicit FORCE_INLINE VectorFill(float value_) :
        vector{value_},
        value{value_} {
    }

    FORCE_INLINE void rows(float* first, float* last) const {
        for (; first != last; first += FillVec::size()) {
            vector.alignedStore(first);
        }
    }

    FORCE_INLINE void lanes(float* first, float* last) const {
        for (std::size_t numFloats = static_cast<std::size_t>(last - first); numFloats >= FillVec::size();
             numFloats -= FillVec::size()) {
            vector.unalignedStore(first);
            first += FillVec::size();
        }
        fill(first, last, value);
    }
};
#ifdef _MSC_VER
    #pragma warning(pop)
#endif

static_assert((alignof(LaneFill) == alignof(FillVec)) && (alignof(VectorFill) == alignof(FillVec)) &&
                  (sizeof(LaneFill) == sizeof(VectorFill)) &&
                  (sizeof(LaneFill) ==
                   (sizeof(FillVec) + sizeof(float) + alignof(FillVec) - 1u) / alignof(FillVec) * alignof(FillVec)),
              "a fill is laid as it is under every struct packing");

// The unit types the writes of the rig's units name through `after`, pair by pair, and the stage a
// read's `after` names. `at` holds the named types and every type a chain of pairs leads back to from
// one; `past` every type a chain leads back from to a latest named type, one no other named type stands
// after. Undecided where a chain leads from a type at the stage back to itself.
struct Stages {
    Vector<UnitType> later;
    Vector<UnitType> earlier;
    Vector<UnitType> at;
    Vector<UnitType> past;
    Vector<UnitType> reached;
    bool decided;

    explicit Stages(MemoryResource* memRes) :
        later{memRes},
        earlier{memRes},
        at{memRes},
        past{memRes},
        reached{memRes},
        decided{false} {
    }

    static bool holds(const Vector<UnitType>& unitTypes, UnitType unitType) {
        return std::find(unitTypes.begin(), unitTypes.end(), unitType) != unitTypes.end();
    }

    void pair(UnitType unitType, const After& after) {
        for (std::uint32_t n = 0u; n < after.length; ++n) {
            bool paired = false;
            for (std::size_t p = 0ul; p < later.size(); ++p) {
                paired = paired || ((later[p] == unitType) && (earlier[p] == after.unitTypes[n]));
            }
            if (!paired) {
                later.push_back(unitType);
                earlier.push_back(after.unitTypes[n]);
            }
        }
    }

    bool leadsBack(UnitType from, UnitType to) {
        reached.assign(1ul, from);
        for (std::size_t visited = 0ul; visited < reached.size(); ++visited) {
            for (std::size_t p = 0ul; p < later.size(); ++p) {
                if (later[p] != reached[visited]) {
                    continue;
                }
                if (earlier[p] == to) {
                    return true;
                }
                if (!holds(reached, earlier[p])) {
                    reached.push_back(earlier[p]);
                }
            }
        }
        return false;
    }

    void stageOf(const After& after) {
        at.assign(after.unitTypes, after.unitTypes + after.length);
        for (std::size_t visited = 0ul; visited < at.size(); ++visited) {
            for (std::size_t p = 0ul; p < later.size(); ++p) {
                if ((later[p] == at[visited]) && !holds(at, earlier[p])) {
                    at.push_back(earlier[p]);
                }
            }
        }
        decided = true;
        for (std::size_t t = 0ul; t < at.size(); ++t) {
            decided = decided && !leadsBack(at[t], at[t]);
        }
        past.clear();
        for (std::uint32_t n = 0u; n < after.length; ++n) {
            bool latest = true;
            for (std::uint32_t m = 0u; m < after.length; ++m) {
                latest =
                    latest && ((after.unitTypes[m] == after.unitTypes[n]) || !leadsBack(after.unitTypes[m], after.unitTypes[n]));
            }
            for (std::size_t p = 0ul; latest && (p < later.size()); ++p) {
                if ((earlier[p] == after.unitTypes[n]) && !holds(past, later[p])) {
                    past.push_back(later[p]);
                }
            }
        }
        for (std::size_t visited = 0ul; visited < past.size(); ++visited) {
            for (std::size_t p = 0ul; p < later.size(); ++p) {
                if ((earlier[p] == past[visited]) && !holds(past, later[p])) {
                    past.push_back(later[p]);
                }
            }
        }
    }
};

// Whether a unit's compile may be asked as a restore (`asked`); `status` where it may not, why, and where it may, what
// a restore that passes states (Ok, or Adapted).
struct RestoreAsk {
    bool asked;
    bool unitless;
    CompilationStatus status;
};

}  // namespace

namespace impl {

// What one verb's compiles read of the compiled form, at its first ask of a fragment: the rig's compiled sources, and of
// the fragment `fragment` asked last whether its compiled-metadata unit is Ready (`read`), the Metadata check's verdict
// and the unit it read, the check run once a fragment of the verb.
struct CompiledForm {
    CompiledSources sources;
    const Fragment* fragment = nullptr;
    bool read = false;
    CheckedCompiledMetadata checked{Result{}, CompiledMetadataView{}};
};

}  // namespace impl

// No unit of the rig's.
constexpr std::uint32_t kNoUnit = UINT32_MAX;

namespace {

// What ordering the steps of `lod` writes (`orderSteps`), one scratch over the LODs a plan orders: the steps, moved out
// whole, and the clears and dependencies they index, copied out at their length; of a refusal, the unit it names and the
// chunks it names on a cycle, gathered over the LODs.
struct StepOrdering {
    std::uint32_t lod;
    Vector<PlanStep> records;
    Vector<ClearRange> clears;
    Vector<PlanIndex> dependencies;
    std::uint32_t refusedUnit;
    UnitChunks cycleChunks;

    explicit StepOrdering(MemoryResource* memRes) :
        lod{},
        records{memRes},
        clears{memRes},
        dependencies{memRes},
        refusedUnit{kNoUnit},
        cycleChunks{memRes} {
    }
};

}  // namespace

static_assert((static_cast<unsigned>(InstructionSet::NEON) < 8u) && (static_cast<unsigned>(FloatingPointType::HalfFloat) < 2u) &&
                  (static_cast<unsigned>(FloatingPointModel::Fast) < 4u),
              "the requested CPU part's fields hold every enumerator");

struct RigLogic::Impl {
    MemoryResource* memRes;
    // The caller's Configuration resolved, once, by the entry that makes the rig: what its modules are handed and may
    // keep a reference to for the rig's life, what the checks of its compiled forms and its dumps read, and whose CPU
    // part `Configuration::active` answers.
    Configuration running;
    // One module per unit type, the registration the table selects for it, in table order.
    Vector<ModuleInstance> modules;
    // The rig's LODs, LOD 0 through one below the LOD count numLODsOf reads, at most dna3::kMaxNumLODs of them: in 8 bits
    // each, so the fields behind them take no more bytes.
    std::uint8_t lodsFirst;
    std::uint8_t lodsLast;
    // The set, storage type and model as the caller handed them, the fields of `configuration()` that are not
    // `running`'s: ConfigurationValidator holds each to its enumerators before a rig is made.
    std::uint8_t requestedInstructionSet : 3;
    std::uint8_t requestedFloatingPointType : 1;
    std::uint8_t requestedFloatingPointModel : 2;
    // The database of the fragments the rig is made of, the one boot read.
    DatabaseId databaseId;
    LaneWidths laneWidths;
    SlotTables tables;
    Vector<FragmentCompilations> fragments;
    Vector<impl::LODPairing> pairings;
    // The plans and the units they run, the rig's since `schedule` swapped them in.
    EvaluationPlan evaluationPlan;
    // The units of `evaluationPlan` retired since the last `schedule`, each once: they run until it.
    Vector<std::uint32_t> retiring;
    // Advances at every `reserve`, `retire` and `schedule` that answers Ok: a link made at another is stale.
    std::uint64_t revision;
    Impl(MemoryResource* memRes_, const Configuration& config_, const Modules& table) :
        memRes{memRes_},
        running{resolved(config_)},
        modules{memRes_},
        lodsFirst{static_cast<std::uint8_t>(dna3::kNoLOD.first)},
        lodsLast{static_cast<std::uint8_t>(dna3::kNoLOD.last)},
        requestedInstructionSet{static_cast<std::uint8_t>(static_cast<std::uint8_t>(config_.cpu.instructionSet) & 7u)},
        requestedFloatingPointType{static_cast<std::uint8_t>(static_cast<std::uint8_t>(config_.cpu.floatingPointType) & 1u)},
        requestedFloatingPointModel{static_cast<std::uint8_t>(static_cast<std::uint8_t>(config_.cpu.floatingPointModel) & 3u)},
        databaseId{},
        laneWidths{laneWidthsOf(featuresOf(running.cpu))},
        tables{memRes_, running},
        fragments{memRes_},
        pairings{memRes_},
        evaluationPlan{memRes_},
        retiring{memRes_},
        revision{} {
        ModuleInstances::create(table, running, &modules, memRes);
        evaluationPlan.pImpl->tables = &tables;
    }

    ~Impl() {
        // A reservation open at the rig's end is a host defect: every one it filled is discarded or destroyed first.
        assert(std::all_of(fragments.begin(), fragments.end(), [](const FragmentCompilations& fragment) {
            return fragment.numOpenReservations == 0u;
        }));
        evaluationPlan.pImpl->clear();
        ModuleInstances::destroy(modules, memRes);
    }

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    // Reserves `length` slots of `space` for the table of `objectType` of (fragment, lod), behind the space's last, its objects
    // assigned none (`pending`); a Transform table's neutral transforms zero until they are. `held`, the pending entry of
    // `tables.bases` holding the table at a length shorter than `length`, is that entry re-based, never a second one made:
    // grown in place where its span ends the space (the old span heads the new one), else behind the space's last (the old
    // span left in the space, held by no base). Either way a unit restored against the old span keeps addressing it, inside
    // the space, until it is compiled again: its restore is then refused and it compiles from source. The length was
    // checked against the space's ceiling by the caller, a re-based table counted at its whole length, what either
    // placement grows by at most. The index of its entry in `tables.bases`.
    std::size_t reserveTable(FragmentKey fragment,
                             std::uint32_t lod,
                             ObjectType objectType,
                             AddressSpace space,
                             Slot length,
                             const SlotBase* held = nullptr) {
        Slot& spaceLength = tables.lengths[spaceIndex(space)];
        const bool endsTheSpace = (held != nullptr) && (held->base + held->length == spaceLength);
        const Slot base = endsTheSpace ? held->base : spaceLength;
        std::size_t entry = tables.bases.size();
        if (held == nullptr) {
            tables.bases.push_back(SlotBase{fragment, lod, objectType, space, true, base, length});
        } else {
            entry = static_cast<std::size_t>(held - tables.bases.data());
            tables.bases[entry].base = base;
            tables.bases[entry].length = length;
        }
        spaceLength = static_cast<Slot>(base + length);
        if (space == AddressSpace::Transform) {
            tables.neutralTransforms.resize(spaceLength, 0.0f);
        }
        return entry;
    }

    // Assigns `ids` inside the span of the pending entry `entry` of `tables.bases`, in id order: every object takes
    // `stride` slots, or with `widths` given (parallel to `ids`) its own, none for a width of zero. The caller checked
    // that they do not pass the span; a tail they leave stays unaddressed.
    void assign(std::size_t entry,
                n2io::Buffer<const PersistentId> ids,
                Slot stride,
                ConstArrayView<std::uint32_t> widths = ConstArrayView<std::uint32_t>{}) {
        SlotBase& reserved = tables.bases[entry];
        auto& slots = tables.slots.spaces[spaceIndex(reserved.space)];
        const n2io::LengthType numIds = ids.length();
        slots.reach(viewOf(ids), widths);
        Slot first = reserved.base;
        for (std::size_t i = 0ul; i < numIds; ++i) {
            const Slot width = (widths.size() == 0ul) ? stride : static_cast<Slot>(widths[i]);
            if (width == 0u) {
                continue;
            }
            // The slots of a repeated id and of one past the ordinal ceiling stay unaddressable.
            slots.assign(ids[i], first, width);
            first = static_cast<Slot>(first + width);
        }
        reserved.pending = false;
    }

    // The joint table just assigned at `base`: its neutral transforms written at its Transform slots, every record's
    // components read by tag, a record missing from a short column as the zero record.
    void assignNeutrals(const Fragment& fragment, std::uint32_t lod, Slot base) {
        const auto joints = fragment.joints(lod);
        const auto translations = joints.neutralTranslations();
        const auto translationTags = joints.neutralTranslationAttributes();
        const auto rotations = joints.neutralRotations();
        const auto rotationTags = joints.neutralRotationAttributes();
        const auto scales = joints.neutralScales();
        const auto scaleTags = joints.neutralScaleAttributes();
        const auto descriptor = fragment.descriptor();
        const EulerConvention convention{descriptor.rotationSequence(),
                                         descriptor.rotationSigns(),
                                         descriptor.rotationMeasure() != dna3::RotationMeasure::Radian};
        const TransformLayout& layout = tables.slots.transformLayout;
        float* joint = tables.neutralTransforms.data() + base;
        const n2io::LengthType numJoints = joints.ids().length();
        for (n2io::LengthType i = 0u; i < numJoints; ++i, joint += layout.stride) {
            const fvec3 translation = (i < translations.length()) ? translations[i] : fvec3{};
            const dna3::JointAttribute3 translationTag =
                (i < translationTags.length()) ? translationTags[i] : dna3::JointAttribute3{};
            const fvec4 rotation = (i < rotations.length()) ? rotations[i] : fvec4{};
            const dna3::JointAttribute4 rotationTag = (i < rotationTags.length()) ? rotationTags[i] : dna3::JointAttribute4{};
            const fvec3 scale = (i < scales.length()) ? scales[i] : fvec3{};
            const dna3::JointAttribute3 scaleTag = (i < scaleTags.length()) ? scaleTags[i] : dna3::JointAttribute3{};
            const fvec3 neutralTranslation = neutralVectorOf(translation, translationTag, JointAttribute::TranslationX);
            const fvec4 neutralRotation = neutralRotationOf(rotation, rotationTag, convention, layout.rotationType);
            const fvec3 neutralScale = neutralVectorOf(scale, scaleTag, JointAttribute::ScaleX);
            for (Slot c = 0u; c < layout.translationSpan; ++c) {
                joint[layout.translationOffset + c] = neutralTranslation[c];
            }
            for (Slot c = 0u; c < layout.rotationSpan; ++c) {
                joint[layout.rotationOffset + c] = neutralRotation[c];
            }
            for (Slot c = 0u; c < layout.scaleSpan; ++c) {
                joint[layout.scaleOffset + c] = neutralScale[c];
            }
        }
    }

    // The entry of the fragment's compiled-metadata `slotTables` of (unitId, objectType, space): null where `form` is null,
    // the fragment's compiled form does not stand or lists none.
    const format::CompiledSlotTable* listedTable(const Fragment& fragment,
                                                 std::uint32_t unitId,
                                                 ObjectType objectType,
                                                 AddressSpace space,
                                                 impl::CompiledForm* form) const {
        return ((form != nullptr) && formStands(fragment, form))
                   ? impl::listedSlotTable(form->checked.view, unitId, objectType, space)
                   : nullptr;
    }

    // How a reserve takes `table` of (fragment, lod): `held`, the base the rig holds of it, null where none; `ready`, its
    // unit Ready; `reads`, its unit Ready, no base or a pending one holding it, and its widths read into `widths`;
    // `listed`, where its unit is Ready, no base holds it and its widths wait, the entry of its length the compiled form
    // lists, null where none. A table whose id table is not Ready waits for it whatever the form lists: the reserve's
    // order is the arrival order of its id tables.
    struct TableReserve {
        const SlotBase* held;
        bool ready;
        bool reads;
        const format::CompiledSlotTable* listed;
    };

    TableReserve reserveOf(const Fragment& fragment,
                           const ResidentUnits& loaded,
                           const PublishedUnits& published,
                           std::uint32_t lod,
                           const IdTable& table,
                           impl::CompiledForm* form,
                           Vector<std::uint32_t>* widths) const {
        const FragmentKey key{fragment.assetId(), fragment.fragmentId()};
        const SlotBase* held = reservedTable(tables.bases, key, lod, table.kind, table.space);
        const n2io::Unit unit = fragment.unit(table.unitType, lod);
        const bool ready = unit && (unit.status() == n2io::UnitStatus::Ready);
        const bool reads =
            ready && ((held == nullptr) || held->pending) && !widthsWait(fragment, loaded, published, lod, table, widths);
        const format::CompiledSlotTable* listed =
            (ready && (held == nullptr) && !reads) ? listedTable(fragment, lod, table.kind, table.space, form) : nullptr;
        return TableReserve{held, ready, reads, listed};
    }

    // Whether the widths of `table` of (fragment, lod) wait: a unit they are read from is listed and not loaded. `widths`
    // holds them where they do not, empty for a table of the space's stride.
    bool widthsWait(const Fragment& fragment,
                    const ResidentUnits& loaded,
                    const PublishedUnits& published,
                    std::uint32_t lod,
                    const IdTable& table,
                    Vector<std::uint32_t>* widths) const {
        widths->clear();
        if (table.widths == nullptr) {
            return false;
        }
        const std::uint32_t madeBy = moduleIndexMadeBy(table.widths->creator());
        const ModuleUnits moduleUnits = (madeBy < modules.size()) ? published.of(madeBy, modules[madeBy]) : ModuleUnits{};
        return !table.widths->read(fragment, loaded, moduleUnits, lod, widths);
    }

    // Adds to `needed`, per space, the slots the tables of (fragment, lod) no base holds take: the capacity of a Ready id
    // table's objects whose widths are read, beside its companion's, else the length the compiled form lists. A Ready table
    // that does neither, its widths waiting, takes none and turns `counted` false. A pending base the capacity passes, its
    // listed length damaged or forged, takes the whole capacity, as a table no base holds: `assignTables` re-bases it; one
    // at least as long takes none and is filled as it is. `widths` is scratch.
    void addNeeds(const Fragment& fragment,
                  const ResidentUnits& loaded,
                  const PublishedUnits& published,
                  std::uint32_t lod,
                  impl::CompiledForm* form,
                  Vector<std::uint32_t>* widths,
                  std::uint64_t* needed,
                  bool* counted) const {
        const Slot transformStride = tables.slots.transformLayout.stride;
        for (const auto& table : kIdTables) {
            const TableReserve reserve = reserveOf(fragment, loaded, published, lod, table, form, widths);
            const AddressSpace companion = companionOf(table.space);
            if (reserve.listed != nullptr) {
                needed[spaceIndex(table.space)] += reserve.listed->length;
                continue;
            }
            if (!reserve.reads) {
                *counted = ((reserve.held != nullptr) || !reserve.ready) && *counted;
                continue;
            }
            const auto ids = idsOf(fragment, table.kind, lod);
            const Slot stride = (table.space == AddressSpace::Transform) ? transformStride : Slot{1u};
            const std::uint64_t capacity = capacityOf(ids.length(), stride, ConstArrayView<std::uint32_t>{*widths});
            const std::uint64_t numObjects = ids.length();
            if (reserve.held == nullptr) {
                needed[spaceIndex(table.space)] += capacity;
                needed[spaceIndex(companion)] += (companion != table.space) ? numObjects : 0u;
                continue;
            }
            needed[spaceIndex(table.space)] += (capacity > reserve.held->length) ? capacity : 0u;
        }
    }

    // SlotCeilingExceeded with the first space whose headroom `needed` exceeds.
    Result fits(const std::uint64_t* needed) const {
        for (std::size_t s = 0ul; s < kNumAddressSpaces; ++s) {
            if (needed[s] > static_cast<std::uint64_t>(kInvalidSlot) - tables.lengths[s]) {
                return Result{Status::SlotCeilingExceeded, s};
            }
        }
        return Status::Ok;
    }

    // Reserves the tables `addNeeds` counted, and assigns the objects of every table of (fragment, lod) that reads,
    // inside its span and its companion's, the neutral transforms of a joint table beside: whether it assigned the objects
    // of a table a base held pending (a table reserved here grows its space instead).
    bool assignTables(const Fragment& fragment,
                      const ResidentUnits& loaded,
                      const PublishedUnits& published,
                      std::uint32_t lod,
                      impl::CompiledForm* form,
                      Vector<std::uint32_t>* widths) {
        const FragmentKey key{fragment.assetId(), fragment.fragmentId()};
        const Slot transformStride = tables.slots.transformLayout.stride;
        bool assigned = false;
        for (const auto& table : kIdTables) {
            const TableReserve reserve = reserveOf(fragment, loaded, published, lod, table, form, widths);
            const AddressSpace companion = companionOf(table.space);
            const Slot stride = (table.space == AddressSpace::Transform) ? transformStride : Slot{1u};
            if (reserve.listed != nullptr) {
                reserveTable(key, lod, table.kind, table.space, reserve.listed->length);
                continue;
            }
            if (!reserve.reads) {
                continue;
            }
            const auto ids = idsOf(fragment, table.kind, lod);
            const ConstArrayView<std::uint32_t> read{*widths};
            const auto capacity = static_cast<Slot>(capacityOf(ids.length(), stride, read));
            std::size_t entry = 0ul;
            if ((reserve.held != nullptr) && (capacity <= reserve.held->length)) {
                entry = static_cast<std::size_t>(reserve.held - tables.bases.data());
            } else {
                entry = reserveTable(key, lod, table.kind, table.space, capacity, reserve.held);
                if ((reserve.held == nullptr) && (companion != table.space)) {
                    reserveTable(key, lod, table.kind, companion, static_cast<Slot>(ids.length()));
                }
            }
            assign(entry, ids, stride, read);
            if (table.space == AddressSpace::Transform) {
                assignNeutrals(fragment, lod, tables.bases[entry].base);
            }
            const SlotBase* beside =
                (companion != table.space) ? reservedTable(tables.bases, key, lod, table.kind, companion) : nullptr;
            if (beside != nullptr) {
                assign(static_cast<std::size_t>(beside - tables.bases.data()), ids, 1u);
            }
            assigned = assigned || (reserve.held != nullptr);
        }
        return assigned;
    }

    // Whether the reserve of a unit of `computeModule` at (fragment, lod) waits: a table the module compiles its unit from, no
    // base holding it and the compiled form listing none of it, whose unit is Ready and whose widths wait, does.
    bool reserveWaits(const Fragment& fragment,
                      const ResidentUnits& loaded,
                      const PublishedUnits& published,
                      std::uint32_t lod,
                      const ComputeModule& computeModule,
                      impl::CompiledForm* form,
                      Vector<std::uint32_t>* widths) const {
        const ConstArrayView<UnitType> compiled = computeModule.metadata().unitTypes;
        for (const auto& table : kIdTables) {
            if (std::find(compiled.begin(), compiled.end(), table.unitType) == compiled.end()) {
                continue;
            }
            const TableReserve reserve = reserveOf(fragment, loaded, published, lod, table, form, widths);
            if ((reserve.held == nullptr) && !reserve.reads && (reserve.listed == nullptr) && reserve.ready) {
                return true;
            }
        }
        return false;
    }

    // Whether the reserve of any of `ids` waits; every id names a unit type a module is registered under.
    bool reserveWaits(const Fragment& fragment,
                      const ResidentUnits& loaded,
                      const PublishedUnits& published,
                      ConstArrayView<CompilationId> ids,
                      impl::CompiledForm* form,
                      Vector<std::uint32_t>* widths) const {
        return std::any_of(ids.begin(), ids.end(), [&](CompilationId id) {
            const std::uint32_t moduleIndex = moduleIndexOf(id.unitType);
            return !namesSingleton(id, moduleIndex) &&
                   reserveWaits(fragment, loaded, published, id.unitId, *modules[moduleIndex].computeModule, form, widths);
        });
    }

    // The chunk ids of `ids`, each once, the coarsest first, whatever order the host names them in: a Singleton unit reads
    // no id table. Every id names a unit type a module is registered under or whose Singleton unit it names.
    void unitIdsOf(ConstArrayView<CompilationId> ids, Vector<std::uint32_t>* unitIds) const {
        unitIds->clear();
        for (const CompilationId id : ids) {
            if (!namesSingleton(id, moduleIndexOf(id.unitType)) &&
                (std::find(unitIds->begin(), unitIds->end(), id.unitId) == unitIds->end())) {
                unitIds->push_back(id.unitId);
            }
        }
        std::sort(unitIds->begin(), unitIds->end(), std::greater<std::uint32_t>{});
    }

    // The ids of the fragment `key`'s tables reserved pending added to `unitIds`, each once, the highest first: a reserve
    // assigns such a table the moment its widths read, whichever ids it is handed.
    void addPendingIds(FragmentKey key, Vector<std::uint32_t>* unitIds) const {
        for (const SlotBase& base : tables.bases) {
            if (base.pending && (base.fragment == key) &&
                (std::find(unitIds->begin(), unitIds->end(), base.lod) == unitIds->end())) {
                unitIds->push_back(base.lod);
            }
        }
        std::sort(unitIds->begin(), unitIds->end(), std::greater<std::uint32_t>{});
    }

    // The ids `layout` (layoutLodsOf) lays out at a LOD of the rig, the highest first.
    static void laidUnitIdsOf(const Vector<std::uint32_t>& layout, Vector<std::uint32_t>* unitIds) {
        unitIds->clear();
        for (std::uint32_t id = static_cast<std::uint32_t>(layout.size()); id-- > 0u;) {
            if (layout[id] != UINT32_MAX) {
                unitIds->push_back(id);
            }
        }
    }

    // `addNeeds` over `unitIds`, distinct, in their order, each id's sum checked by `fits` as it is added: the refusal
    // of the first id that exceeds a space's headroom. `counted` turns false where a table waits.
    Result addNeeds(const Fragment& fragment,
                    const ResidentUnits& loaded,
                    const PublishedUnits& published,
                    ConstArrayView<std::uint32_t> unitIds,
                    impl::CompiledForm* form,
                    Vector<std::uint32_t>* widths,
                    std::uint64_t* needed,
                    bool* counted) const {
        for (const std::uint32_t id : unitIds) {
            addNeeds(fragment, loaded, published, id, form, widths, needed, counted);
            const Result fit = fits(needed);
            if (!fit) {
                return fit;
            }
        }
        return Status::Ok;
    }

    // `assignTables` over `unitIds`, distinct, in their order: whether it assigned the objects of a pending table.
    bool assignTables(const Fragment& fragment,
                      const ResidentUnits& loaded,
                      const PublishedUnits& published,
                      ConstArrayView<std::uint32_t> unitIds,
                      impl::CompiledForm* form,
                      Vector<std::uint32_t>* widths) {
        bool assigned = false;
        for (const std::uint32_t id : unitIds) {
            assigned = assignTables(fragment, loaded, published, id, form, widths) || assigned;
        }
        return assigned;
    }

    // What a reserve reads and writes as it fits and assigns tables: the fragment, its loaded units, the units published
    // over it, the compiled form the tables are listed by and the widths read.
    struct TableAssignment {
        const Fragment& fragment;
        const ResidentUnits& loaded;
        const PublishedUnits& published;
        impl::CompiledForm* form;
        Vector<std::uint32_t>* widths;

        TableAssignment& operator=(const TableAssignment&) = delete;
    };

    // `addNeeds` over `unitIds`, then `assignTables` over them: a space a table grew sized for the plan's writes, and the
    // tables' generation advanced where one grew or a pending table was assigned. The refusal of `addNeeds`, nothing
    // assigned.
    Result assignWithin(const TableAssignment& at, ConstArrayView<std::uint32_t> unitIds) {
        std::uint64_t needed[kNumAddressSpaces] = {};
        bool counted = true;
        const Result fit = addNeeds(at.fragment, at.loaded, at.published, unitIds, at.form, at.widths, needed, &counted);
        if (!fit) {
            return fit;
        }
        Slot lengths[kNumAddressSpaces];
        std::copy(std::begin(tables.lengths), std::end(tables.lengths), std::begin(lengths));
        const bool assigned = assignTables(at.fragment, at.loaded, at.published, unitIds, at.form, at.widths);
        const bool grown = !std::equal(std::begin(lengths), std::end(lengths), std::begin(tables.lengths));
        if (grown) {
            sizeWritten(evaluationPlan.pImpl.get());
        }
        if (grown || assigned) {
            ++tables.generation;
        }
        return Status::Ok;
    }

    // The reserve of `ids` of `fragment`, which declares `declared` LODs, taken as one: NotResident where the reserve
    // of one waits, then every table's capacity against its space's headroom, then every table assigned, so a refusal
    // assigns, lists and fills nothing. A table that waits under another module's reserve is left wanted. Every id
    // names the fragment, a unit type a module is registered under and a chunk the stated sets name.
    Result reserve(const Fragment& fragment,
                   const ResidentUnits& loaded,
                   ConstArrayView<CompilationId> ids,
                   std::uint32_t declared,
                   Reservation::Impl* reservation) {
        const std::uint32_t span = loaded.numChunks();
        PublishedPicture snapshot{memRes};
        snapshotOf(FragmentKey{fragment.assetId(), fragment.fragmentId()}, span, &snapshot);
        const PublishedUnits published = snapshot.view(span);
        Vector<std::uint32_t> widths{memRes};
        impl::CompiledForm form{};
        if (reserveWaits(fragment, loaded, published, ids, &form, &widths)) {
            return Status::NotResident;
        }
        Vector<std::uint32_t> unitIds{memRes};
        unitIdsOf(ids, &unitIds);
        addPendingIds(FragmentKey{fragment.assetId(), fragment.fragmentId()}, &unitIds);
        const Result fit =
            assignWithin(TableAssignment{fragment, loaded, published, &form, &widths}, ConstArrayView<std::uint32_t>{unitIds});
        if (!fit) {
            return fit;
        }
        FragmentCompilations& known = fragments[fragmentIndexOf(FragmentKey{fragment.assetId(), fragment.fragmentId()})];
        const bool shown = (known.pairing != impl::kPairingPending);
        pair(declared, &known);
        if (!shown) {
            standAbsent(loaded, &known);
        }
        known.pending = objectsPending(fragment, loaded);
        reservation->shownPending.clear();
        appendShownPending(known.key, &reservation->shownPending);
        reservation->ids.assign(ids.begin(), ids.end());
        capture(known, fragment, loaded, published, reservation);
        return Status::Ok;
    }

    // Closes the opening `reservation`, open on this rig, holds.
    void close(Reservation::Impl* reservation) {
        --fragments[reservation->fragmentIndex].numOpenReservations;
        reservation->rig = nullptr;
    }

    // Closes the opening `reservation`, open on this rig, holds and empties it.
    void discard(Reservation::Impl* reservation) {
        close(reservation);
        reservation->fragment = nullptr;
        reservation->ids.clear();
        reservation->units.clear();
        reservation->published.reset(0ul);
    }

    // ReservationOpen, with the unit's type, where the link `linked` leaves out a unit of the rig of a fragment a
    // reservation is open for. Allocates nothing.
    Result reservationOpen(const EvaluationPlan::Impl& linked) const {
        const Vector<PublishedUnit>& units = evaluationPlan.pImpl->units;
        if (linked.kept.size() == units.size()) {
            return Status::Ok;
        }
        std::size_t next = 0ul;
        for (std::uint32_t u = 0u; u < units.size(); ++u) {
            if ((next < linked.kept.size()) && (linked.kept[next] == u)) {
                ++next;
            } else if (fragments[units[u].fragmentIndex].numOpenReservations != 0u) {
                return Result{Status::ReservationOpen, units[u].compilation.unitType};
            }
        }
        return Status::Ok;
    }

    // Fills `reservation`, whose ids are set, all of `source`, none of whose reserves waits, with the one picture of
    // the slot tables, `source`'s token and the fragment's published units, and lists each id as a reserve
    // of it alone lists it, closing the opening it held of this rig and opening it for `fragment`. Every id's type is one a
    // module is registered under, `fragment`'s standings are stood (`standAbsent`), and `reservation` is open on no other rig.
    void capture(FragmentCompilations& fragment,
                 const Fragment& source,
                 const ResidentUnits& loaded,
                 const PublishedUnits& published,
                 Reservation::Impl* reservation) {
        if (reservation->rig != nullptr) {
            close(reservation);
        }
        const ConstArrayView<CompilationId> ids{reservation->ids};
        reservation->rig = this;
        ++fragment.numOpenReservations;
        reservation->fragment = &source;
        reservation->slots.copy(tables.slots);
        reservation->bases.assign(tables.bases.begin(), tables.bases.end());
        reservation->lods = lodMapOf(fragment);
        reservation->units.clear();
        reservation->units.reserve(ids.size());
        for (const CompilationId id : ids) {
            const std::uint32_t moduleIndex = moduleIndexOf(id.unitType);
            const std::size_t row = rowOf(id, moduleIndex);
            const UnitStanding standing = fragment.standing(row, moduleIndex, numModules());
            const dna3::LODSet set = namesSingleton(id, moduleIndex) ? loaded.declaredSet() : loaded.setOf(id.unitId);
            const bool listed = (standing != UnitStanding::Absent);
            if (listed && (standing == UnitStanding::Unlisted)) {
                fragment.stand(row, moduleIndex, UnitStanding::Listed, numModules());
            }
            reservation->units.push_back(ReservedUnit{impl::lodsOf(reservation->lods, set), listed});
        }
        reservation->fragmentIndex = static_cast<std::uint32_t>(&fragment - fragments.data());
        reservation->publishedSpan = published.span;
        reservation->published.units.assign(published.units.begin(), published.units.end());
        reservation->published.representations.assign(published.representations.begin(), published.representations.end());
    }

    // Into `snapshot`, as PublishedUnits lays them over `span` chunks, the rig's published units of the fragment `key` and
    // their representations, null where it holds none; all null for a fragment it has no entry of.
    void snapshotOf(FragmentKey key, std::uint32_t span, PublishedPicture* snapshot) const {
        const std::size_t width = std::size_t{span} + 1u;
        snapshot->reset(modules.size() * width);
        const std::uint32_t index = fragmentIndexIn(fragments, key);
        for (const PublishedUnit& unit : evaluationPlan.pImpl->units) {
            const n2io::UnitId id = unit.compilation.unitId;
            const bool singleton = namesSingleton(unit.compilation, unit.moduleIndex);
            if ((unit.fragmentIndex == index) && ((id < span) || singleton)) {
                const std::size_t at = (std::size_t{unit.moduleIndex} * width) + (singleton ? span : id);
                snapshot->units[at] = unit.unit;
                snapshot->representations[at] = unit.representation;
            }
        }
    }

    // Whether `fragment` may still bring the rig objects: its descriptor is listed and not loaded, or a chunk is pending
    // (`tablePending`), the walk stopping at the first. A fragment whose descriptor is read is paired.
    bool objectsPending(const Fragment& fragment, const ResidentUnits& loaded) const {
        if (!loaded.descriptorReadable()) {
            return true;
        }
        const FragmentKey key{fragment.assetId(), fragment.fragmentId()};
        const TableListing at{tables.bases, key, loaded, lodMapOf(fragments[fragmentIndexIn(fragments, key)])};
        const auto idSpan = static_cast<std::uint32_t>(loaded.ready().size());
        for (std::uint32_t id = 0u; id < idSpan; ++id) {
            if (tablePending(at, id)) {
                return true;
            }
        }
        return false;
    }

    // Appends to `into` every other fragment of `reserved`'s asset the rig holds `pending`. `reserved`'s descriptor is
    // read: a reserve refuses a fragment whose descriptor is unread, and boot leaves one unpaired, compiling no unit of it.
    void appendShownPending(FragmentKey reserved, Vector<FragmentKey>* into) const {
        for (const FragmentCompilations& shown : fragments) {
            if (shown.pending && (shown.key.assetId == reserved.assetId) && (shown.key != reserved)) {
                into->push_back(shown.key);
            }
        }
    }

    // Whether a compile of `computeModule` at `chunk` reads a unit of the fragment: at a chunk whose stated set holds a
    // LOD, a unit type it compiles from listed there.
    static bool reads(const ResidentUnits& loaded, const ComputeModule& computeModule, n2io::UnitId chunk) {
        return holdsALOD(loaded.setOf(chunk)) && loaded.listed(computeModule.metadata().unitTypes, chunk);
    }

    // Whether a compile of `instance`'s Singleton unit reads the fragment: one of its DNA3 Singleton unit types is listed.
    static bool readsSingleton(const ResidentUnits& loaded, const ModuleInstance& instance) {
        return (instance.singletonUnitType != UnitType{}) &&
               loaded.listed(instance.computeModule->metadata().singletonUnitTypes, 0u);
    }

    // Holds a standing and a copy of the set of every chunk the fragment's stated sets name (`ChunkSets`) and stands
    // as absent each module's unit at an id no compile of it reads a unit at (`reads`). The rig holds no unit of
    // the fragment yet.
    void standAbsent(const ResidentUnits& loaded, FragmentCompilations* fragment) const {
        const std::uint32_t numChunks = loaded.numChunks();
        fragment->hold(numChunks, numModules());
        std::size_t numGaps = 0ul;
        for (std::uint32_t chunk = 0u; chunk < numChunks; ++chunk) {
            numGaps += loaded.setOf(chunk).gaps.size();
        }
        fragment->gapped = (numGaps != 0ul);
        fragment->sets.clear();
        fragment->sets.reserve(fragment->gapped ? (2ul * numChunks) + numGaps + 1ul : numChunks);
        for (std::uint32_t chunk = 0u; chunk < numChunks; ++chunk) {
            fragment->sets.push_back(loaded.setOf(chunk).span);
        }
        if (fragment->gapped) {
            std::size_t first = 2ul * numChunks;
            for (std::uint32_t chunk = 0u; chunk < numChunks; ++chunk) {
                const std::size_t length = loaded.setOf(chunk).gaps.size();
                fragment->sets.push_back(dna3::LODRange{static_cast<std::uint32_t>(first), static_cast<std::uint32_t>(length)});
                first += length;
            }
            for (std::uint32_t chunk = 0u; chunk < numChunks; ++chunk) {
                const dna3::LODSet set = loaded.setOf(chunk);
                fragment->sets.insert(fragment->sets.end(), set.gaps.begin(), set.gaps.end());
            }
            fragment->sets.push_back(dna3::LODRange{numChunks, 0u});
        }
        for (std::uint32_t moduleIndex = 0u; moduleIndex < modules.size(); ++moduleIndex) {
            if (!readsSingleton(loaded, modules[moduleIndex])) {
                fragment->stand(FragmentCompilations::singletonRow(), moduleIndex, UnitStanding::Absent, numModules());
            }
            for (std::uint32_t chunk = 0u; chunk < numChunks; ++chunk) {
                if (!reads(loaded, *modules[moduleIndex].computeModule, chunk)) {
                    fragment->stand(FragmentCompilations::rowOf(chunk), moduleIndex, UnitStanding::Absent, numModules());
                }
            }
        }
    }

    // Appends to `compilation` the entry of the reservation's entry `entry` and compiles into it the unit of its module's of
    // the (fragment, LOD), the entry holding the Result answered. A
    // module declaring no chunk has nothing to evaluate there and leaves no unit unless it keeps one (`ComputeUnitFlags::Kept`),
    // as one the fragment lists no unit type of at that id or a finer one, which is not asked; a module answering NotResident (a
    // unit it reads is listed but not loaded) leaves the unit uncompiled, and so does a port's UnknownObject for an object whose
    // id names a fragment the reservation holds pending: any other UnknownObject is answered as it is, and any other refusal of
    // the module as ModuleRefused. A chunk stating no LOD holds the objects listed at none: no module is asked for a unit of
    // it. A Singleton unit is asked wherever the rig holds its fragment, the one of a fragment declaring no number of LODs
    // included: a set holding no LOD is held at the rig's coarsest LOD (layoutLodOf). A chunk the rig does not hold is
    // reserved by no call, so no entry names one. Ok relays GUIToRaw's `data`:
    // whether the fragment holds the configured mapping. The unit lives on the compilation's resource. A restore is asked over
    // the calling verb's compiled form `form`. The module reads the fragment's published units in `published`, the call's picture
    // laid as PublishedUnits lays them over the reservation's span: the reservation's picture, into which an Ok compile of a
    // Singleton unit writes its unit, so the chunks a call compiles after it read it.
    Result compile(const Fragment& fragment,
                   const ResidentUnits& loaded,
                   const Reservation::Impl& reservation,
                   std::size_t entry,
                   impl::CompiledForm* form,
                   PublishedPicture* published,
                   Compilation::Impl* compilation) const {
        compilation->reserved = &tables;
        compilation->entries.emplace_back(reservation.ids[entry], reservation.units[entry].listed, compilation->memRes);
        CompilationEntry* compiled = &compilation->entries.back();
        const PublishedUnits picture = published->view(reservation.publishedSpan);
        compiled->result = compileUnit(fragment, loaded, reservation, picture, entry, form, compilation);
        const CompilationId identity = reservation.ids[entry];
        const std::uint32_t moduleIndex = moduleIndexOf(identity.unitType);
        if (compiled->result && namesSingleton(identity, moduleIndex)) {
            const std::size_t row = std::size_t{moduleIndex} * (std::size_t{picture.span} + 1u);
            published->units[row + picture.span] = compiled->unit.unit;
            published->representations[row + picture.span] = compiled->representation;
        }
        return compiled->result;
    }

    // The compile of `compile`, into the compilation's last entry.
    Result compileUnit(const Fragment& fragment,
                       const ResidentUnits& loaded,
                       const Reservation::Impl& reservation,
                       const PublishedUnits& published,
                       std::size_t entry,
                       impl::CompiledForm* form,
                       Compilation::Impl* compilation) const {
        if (!loaded.descriptorReadable()) {
            return Status::NotResident;
        }
        const CompilationId identity = reservation.ids[entry];
        const std::uint32_t moduleIndex = moduleIndexOf(identity.unitType);
        const ModuleInstance& instance = modules[moduleIndex];
        const bool singleton = namesSingleton(identity, moduleIndex);
        const bool read = singleton ? readsSingleton(loaded, instance) : reads(loaded, *instance.computeModule, identity.unitId);
        if (!read) {
            return Status::Ok;
        }
        // A refused restore leaves nothing behind it but its status, the compile from source asked as though none was.
        // A restore that waits (NotResident: a table or object not reserved yet, the Compiled fetch brought no source) is
        // no finding about the unit: it restores once that is reserved.
        const n2io::UnitKey compiledKey = compiledKeyOf(instance.computeModule->metadata(), identity);
        const impl::CompiledUnitResidence residence = (compiledKey.type == UnitType{})
                                                          ? impl::CompiledUnitResidence::NotReady
                                                          : impl::compiledUnitOf(fragment, compiledKey.type, compiledKey.id);
        const bool restores = (instance.representation == UnitRepresentation::Compiled);
        const RestoreAsk restore =
            restores ? restoreAskOf(fragment, *compilation, form) : RestoreAsk{false, false, CompilationStatus::Ok};
        CompileFrame frame{&reservation.slots,
                           &reservation.bases,
                           {},
                           &reservation.shownPending,
                           FragmentKey{reservation.ids[entry].assetId, reservation.ids[entry].fragmentId},
                           &loaded,
                           singleton ? dna3::LODSet{dna3::kNoLOD, {}} : loaded.setOf(identity.unitId),
                           reservation.lods,
                           false,
                           restore.status,
                           nullptr};
        for (const SlotBase& base : reservation.bases) {
            Slot& ceiling = frame.ceilings[spaceIndex(base.space)];
            ceiling = std::max(ceiling, static_cast<Slot>(base.base + base.length));
        }
        CompilationStatus refused = restore.asked ? CompilationStatus::Ok : restore.status;
        if (restore.asked && restore.unitless) {
            return Status::Ok;
        }
        CompilationEntry* compiled = &compilation->entries.back();
        if (restore.asked && (residence == impl::CompiledUnitResidence::Ready)) {
            const Result restored = ask(fragment, loaded, reservation, published, entry, &frame, true, compilation);
            if (restored) {
                compiled->representation = UnitRepresentation::Compiled;
                compiled->status = restore.status;
            }
            if (restored || (restored.status == Status::NotResident)) {
                return restored;
            }
            refused = CompilationStatus::Damaged;
        }
        const bool listed = (residence != impl::CompiledUnitResidence::Unlisted);
        const bool ready = (residence == impl::CompiledUnitResidence::Ready);
        const Result fromSource = ask(fragment, loaded, reservation, published, entry, &frame, false, compilation);
        // Ok: why a compiled unit the manifest lists was not restored. NotResident: the turn to the Source
        // representation, of a unit Ready alone: a fetch under Compiled brought it and never its source.
        const bool stated = fromSource ? listed : ((fromSource.status == Status::NotResident) && ready);
        const UnitRepresentation singletonRepresentation =
            published.of(moduleIndexOf(identity.unitType), instance).singletonRepresentation;
        const bool overRestored = compiled->singletonLacks && (singletonRepresentation == UnitRepresentation::Compiled);
        const CompilationId singletonId{identity.assetId, identity.fragmentId, 0u, instance.singletonUnitType};
        if (overRestored && compilation->forces(singletonId)) {
            compiled->status = CompilationStatus::Ok;
            return Result{Status::NotResident, instance.unitType};
        }
        compiled->status = overRestored ? CompilationStatus::Damaged : (stated ? refused : CompilationStatus::Ok);
        return fromSource;
    }

    // The restore `compileUnit` asks of the compilation's last entry, of a module whose representation is Compiled at a LOD
    // the rig evaluates: `restorable`'s, except for an id the compilation forces (`Compilation::force`), which asks none
    // and states Damaged where the fragment's compiled form stands for the module.
    RestoreAsk restoreAskOf(const Fragment& fragment, const Compilation::Impl& compilation, impl::CompiledForm* form) const {
        const CompilationId identity = compilation.entries.back().identity;
        const ComputeModule& computeModule = *modules[moduleIndexOf(identity.unitType)].computeModule;
        if (!compilation.forces(identity)) {
            return restorable(fragment, computeModule, identity, form);
        }
        const bool stands = (computeModule.metadata().compiledUnitType != UnitType{}) && formStands(fragment, form);
        return RestoreAsk{false, false, stands ? CompilationStatus::Damaged : CompilationStatus::Ok};
    }

    // The compiled unit a module stating `stated` dumps and restores the unit `id` names as, at unit version 0: its Singleton
    // unit's is the id itself; a zero type for none.
    static n2io::UnitKey compiledKeyOf(const ModuleMetadata& stated, CompilationId id) {
        return (id.unitType == stated.compiledSingletonUnitType) ? n2io::UnitKey{id.unitType, 0u, id.unitId}
                                                                 : n2io::UnitKey{stated.compiledUnitType, 0u, id.unitId};
    }

    // `form` read of the fragment, where it was last read of another: whether its compiled-metadata unit is Ready and what
    // the Metadata check of CompiledUnits::validate answers under the rig.
    void readForm(const Fragment& fragment, impl::CompiledForm* form) const {
        if (form->fragment != &fragment) {
            form->fragment = &fragment;
            ConstArrayView<char> bytes{};
            form->read = (impl::compiledMetadataOf(fragment, &bytes) == impl::CompiledUnitResidence::Ready);
            const ConstArrayView<ModuleInstance> table{modules.data(), modules.size()};
            if (form->read && !form->sources.formed) {
                form->sources = impl::compiledSources(table);
            }
            form->checked = form->read ? impl::checkCompiledMetadata(fragment, bytes, table, form->sources, running)
                                       : impl::CheckedCompiledMetadata{Result{}, impl::CompiledMetadataView{}};
        }
    }

    // Whether the fragment's compiled-metadata unit is Ready and the Metadata check accepts it under the rig.
    bool formStands(const Fragment& fragment, impl::CompiledForm* form) const {
        readForm(fragment, form);
        return form->read && static_cast<bool>(form->checked.result);
    }

    // Whether the fragment's compiled form stands in for `computeModule` (`asked`): impl::listedModule states Compiled under the
    // rig; `unitless` where it lists `identity`'s id among the module's unitless ids. `status`: what listedModule states.
    RestoreAsk restorable(const Fragment& fragment,
                          const ComputeModule& computeModule,
                          CompilationId identity,
                          impl::CompiledForm* form) const {
        const ModuleMetadata stated = computeModule.metadata();
        const UnitType compiledUnitType = stated.compiledUnitType;
        if (compiledUnitType == UnitType{}) {
            return RestoreAsk{false, false, CompilationStatus::Ok};
        }
        readForm(fragment, form);
        // `identity` is a compile `compileUnit` asks, of an id a LOD of the rig evaluates: one compile of the module that
        // reads the fragment where a restore reads (impl::compileReads).
        const impl::ListedForm listed = impl::listedModule(fragment, form->read, form->checked, computeModule, running, true);
        if (listed.representation != UnitRepresentation::Compiled) {
            return RestoreAsk{false, false, listed.status};
        }
        const bool unitless = (identity.unitType != stated.compiledSingletonUnitType) &&
                              impl::listsUnitless(form->checked.view, compiledUnitType, identity.unitId);
        return RestoreAsk{true, unitless, listed.status};
    }

    // Whether `refusal` is ModuleRefused naming in `data` one of `computeModule`'s DNA3 Singleton unit types.
    static bool namesSingletonUnitType(const ComputeModule& computeModule, Result refusal) {
        const ConstArrayView<UnitType> types = computeModule.metadata().singletonUnitTypes;
        return (refusal.status == Status::ModuleRefused) &&
               std::any_of(types.begin(), types.end(), [refusal](UnitType type) { return refusal.data == type; });
    }

    // What a `compile` call is handed: the fragment, its loaded units, the reservation and the ids.
    struct CompileCall {
        const Fragment& fragment;
        const ResidentUnits& loaded;
        const Reservation::Impl& source;
        ConstArrayView<CompilationId> ids;

        CompileCall& operator=(const CompileCall&) = delete;
    };

    // One pass of `call`'s ids into `target`, the ids of Singleton units first, so the chunks it compiles read their
    // units: the first refusal, else Ok carrying the first `data` an id's Ok carries.
    Result compileCall(const CompileCall& call, impl::CompiledForm* form, Compilation::Impl* target) const {
        discard(target);
        target->entries.reserve(call.ids.size());
        PublishedPicture published{call.source.published, target->memRes};
        Result result{};
        for (const bool singletons : {true, false}) {
            for (const CompilationId id : call.ids) {
                if (namesSingleton(id, moduleIndexOf(id.unitType)) != singletons) {
                    continue;
                }
                const Result compiled =
                    compile(call.fragment, call.loaded, call.source, call.source.entryOf(id), form, &published, target);
                if (result && (!compiled || (result.data == 0ul))) {
                    result = compiled;
                }
            }
        }
        return result;
    }

    // One ask of the module of the reservation's entry `entry`, a restore where `restore`, else a compile from source,
    // into the unit of the compilation's last entry, as `compile` states it; a refusal leaves that unit as it found it.
    Result ask(const Fragment& fragment,
               const ResidentUnits& loaded,
               const Reservation::Impl& reservation,
               const PublishedUnits& published,
               std::size_t entry,
               CompileFrame* frame,
               bool restore,
               Compilation::Impl* compilation) const {
        MemoryResource* unitRes = compilation->memRes;
        const ReservedUnit& reservedUnit = reservation.units[entry];
        const CompilationId identity = reservation.ids[entry];
        const std::uint32_t moduleIndex = moduleIndexOf(identity.unitType);
        const ModuleInstance& instance = modules[moduleIndex];
        const bool mapsGUI = (instance.unitType == rl5::modules::GUIToRaw::unitType());
        ComputeUnit* unit = instance.computeModule->createUnit(unitRes);
        if (unit == nullptr) {
            return Result{Status::ModuleRefused, instance.unitType};
        }
        Ports ports{unitRes};
        // Each ask declares afresh: a refused restore's commit does not hold for the compile from source behind it.
        frame->committed = false;
        ports.pImpl->frame = frame;
        const ModuleUnits moduleUnits = published.of(moduleIndex, instance);
        const CompilationMetadata metadata{identity.unitId, spanOf(frame->set), reservedUnit.numLODs};
        CompileContext context{fragment, identity.unitType, metadata, &ports, moduleUnits, loaded};
        ports.pImpl->context = &context;
        const Result result =
            restore ? instance.computeModule->restore(&context, unit) : instance.computeModule->compile(&context, unit);
        if (!result) {
            instance.computeModule->destroyUnit(unit, unitRes);
            compilation->entries.back().singletonLacks =
                !restore && !namesSingleton(identity, moduleIndex) && namesSingletonUnitType(*instance.computeModule, result);
            if (result.status == Status::RotationSequenceNotSupported) {
                return result;
            }
            const bool waits = (result.status == Status::NotResident) ||
                               ((result.status == Status::UnknownObject) && awaits(*frame, identity, ports.pImpl->unresolved));
            const Status refusal = (result.status == Status::UnknownObject) ? Status::UnknownObject : Status::ModuleRefused;
            return Result{waits ? Status::NotResident : refusal, instance.unitType};
        }
        if ((ports.chunks() == 0u) && !anyOf(unit->metadata().flags, ComputeUnitFlags::Kept)) {
            instance.computeModule->destroyUnit(unit, unitRes);
        } else {
            if (!ports.commit()) {
                instance.computeModule->destroyUnit(unit, unitRes);
                return Result{Status::ModuleRefused, instance.unitType};
            }
            CompiledUnit& held = compilation->entries.back().unit;
            held.computeModule = instance.computeModule;
            held.unit = unit;
            held.ports.swap(ports.pImpl->ports);
        }
        return Result{Status::Ok, mapsGUI ? result.data : 0ul};
    }

    // Whether `object`, one a port did not find, makes the unit `identity` compiled under `frame` wait: an id names its
    // database, asset and fragment, and the rig is of one database. A refusal
    // that names none - a module's own lookup, which reads the fragment it compiles, or a null id - is taken as one of
    // the fragment of the unit `identity`.
    bool awaits(const CompileFrame& frame, CompilationId identity, PersistentId object) const {
        const bool named = (object != PersistentId{});
        if (named && (object.databaseId() != databaseId)) {
            return false;
        }
        const FragmentKey of{named ? object.assetId() : identity.assetId, named ? object.fragmentId() : identity.fragmentId};
        return frame.awaits(of);
    }

    dna3::LODRange rigLODs() const {
        return dna3::LODRange{lodsFirst, lodsLast};
    }

    impl::FragmentLODMap lodMapOf(const FragmentCompilations& fragment) const {
        return lodMapOf(fragment.pairing, fragment.numLODs);
    }

    // The LOD map of a fragment declaring `declared` LODs paired by `pairing` (pairingOf).
    impl::FragmentLODMap lodMapOf(std::uint32_t pairing, std::uint32_t declared) const {
        return impl::FragmentLODMap{static_cast<std::uint32_t>(rigLODs().length()),
                                    declared,
                                    pairing,
                                    impl::memberLodsAt(pairings, pairing)};
    }

    std::uint32_t sourceLODOf(const FragmentCompilations& fragment, std::uint32_t lod) const {
        return impl::sourceLODOf(lodMapOf(fragment), lod);
    }

    // Per chunk of `loaded`, the rig LOD a create lays its tables out at under `map` (layoutLodOf), UINT32_MAX at a chunk
    // holding no Ready unit.
    Vector<std::uint32_t> layoutLodsOf(const impl::FragmentLODMap& map, const ResidentUnits& loaded) const {
        const Vector<std::uint8_t>& ready = loaded.ready();
        Vector<std::uint32_t> layout(ready.size(), UINT32_MAX, memRes);
        for (std::uint32_t id = 0u; id < ready.size(); ++id) {
            if (ready[id] != 0u) {
                layout[id] = impl::layoutLodOf(map, loaded.setOf(id));
            }
        }
        return layout;
    }

    std::uint32_t lodsOf(const FragmentCompilations& fragment, const dna3::LODSet& own) const {
        return impl::lodsOf(lodMapOf(fragment), own);
    }

    // Whether, of two units of the fragment whose entry is `fragment`, the one at chunk `a` orders ahead of the one at chunk
    // `b` where nothing else relates them: by the set its chunk states (`setAhead`), never by the id - the rig refuses two
    // chunks stating one set holding a LOD - so the rows the sets stand in move nothing; over the standard sets
    // (dna3algo::setLODRanges) the order of the ids.
    static bool chunkAhead(const FragmentCompilations& fragment, n2io::UnitId a, n2io::UnitId b) {
        const ChunkSets held{ConstArrayView<dna3::LODRange>{fragment.sets}, fragment.gapped};
        return setAhead(held.setAt(a), held.setAt(b));
    }

    // The stated sets of the fragment at `fragmentIndex`, as the rig's entry holds them.
    ChunkSets setsOf(std::size_t fragmentIndex) const {
        return (fragmentIndex < fragments.size())
                   ? ChunkSets{ConstArrayView<dna3::LODRange>{fragments[fragmentIndex].sets}, fragments[fragmentIndex].gapped}
                   : ChunkSets{ConstArrayView<dna3::LODRange>{}, false};
    }

    // Destroys the units the compilation holds and empties it, its capacity kept.
    static void discard(Compilation::Impl* compilation) {
        for (CompilationEntry& entry : compilation->entries) {
            if (entry.unit.unit != nullptr) {
                entry.unit.computeModule->destroyUnit(entry.unit.unit, compilation->memRes);
            }
        }
        compilation->entries.clear();
    }

    std::uint32_t fragmentIndexOf(FragmentKey key) {
        for (std::size_t f = 0ul; f < fragments.size(); ++f) {
            if (fragments[f].key == key) {
                return static_cast<std::uint32_t>(f);
            }
        }
        fragments.push_back(FragmentCompilations{key,
                                                 Vector<UnitStanding>{memRes},
                                                 Vector<dna3::LODRange>{memRes},
                                                 impl::kPairingPending,
                                                 0u,
                                                 false,
                                                 false,
                                                 0u});
        return static_cast<std::uint32_t>(fragments.size() - 1ul);
    }

    // The number of the rig's modules: the stride of a fragment's standings (`FragmentCompilations`).
    std::uint32_t numModules() const {
        return static_cast<std::uint32_t>(modules.size());
    }

    // UnknownLOD for a fragment whose sets `ResidentUnits::setsRefused` refuses, or, on a 32-bit build, one naming more
    // chunks than a std::size_t holds a standing of every module's unit at (`FragmentCompilations`, the published units'
    // snapshot); the one check create's boot, reserve and compile take of the sets before any of them is read. A span is
    // otherwise held to no bound: what the rig and its modules size and index by a span's last LOD (lane lists, per-LOD
    // tables, a unit's `numLODs`) is held to the declared number of LODs by this check alone, and a module's walk over the
    // chunks whose sets hold every LOD of another's ends because no two chunks state one set (dna3algo::validate's
    // LODSetDuplicate, an Error).
    Result admits(const ResidentUnits& loaded) const {
        const bool fits =
            (numModules() == 0u) || (loaded.numChunks() <= (std::numeric_limits<std::size_t>::max() / numModules()));
        return (loaded.setsRefused() || !fits) ? Status::UnknownLOD : Status::Ok;
    }

    // ModuleRefused with the unit type of the first module whose Singleton unit's type breaks
    // `ModuleMetadata::compiledSingletonUnitType`'s rule, Ok where none does: `moduleIndexOf` then names one module per type.
    Result admitsModules() const {
        for (const ModuleInstance& instance : modules) {
            const bool unnamed = (instance.singletonUnitType == UnitType{}) &&
                                 (instance.computeModule->metadata().singletonUnitTypes.size() != 0u);
            const auto collides = [&instance](const ModuleInstance& other) {
                return (instance.singletonUnitType != UnitType{}) &&
                       ((other.unitType == instance.singletonUnitType) ||
                        ((&other != &instance) && (other.singletonUnitType == instance.singletonUnitType)));
            };
            if (unnamed || std::any_of(modules.begin(), modules.end(), collides)) {
                return Result{Status::ModuleRefused, instance.unitType};
            }
        }
        return Status::Ok;
    }

    // The module registered under `unitType` or whose Singleton unit it names, the module count where none is: a zero type
    // names no module's Singleton unit.
    std::uint32_t moduleIndexOf(UnitType unitType) const {
        const bool namesASingleton = (unitType != UnitType{});
        std::uint32_t index = 0u;
        while ((index < modules.size()) && (modules[index].unitType != unitType) &&
               (!namesASingleton || (modules[index].singletonUnitType != unitType))) {
            ++index;
        }
        return index;
    }

    // Whether `id`, of the module `moduleIndex` (`moduleIndexOf`), names its Singleton unit.
    bool namesSingleton(CompilationId id, std::uint32_t moduleIndex) const {
        return id.unitType != modules[moduleIndex].unitType;
    }

    // The row of the rig's standings (`FragmentCompilations`) of the unit `id` names of the module `moduleIndex`.
    std::size_t rowOf(CompilationId id, std::uint32_t moduleIndex) const {
        return namesSingleton(id, moduleIndex) ? FragmentCompilations::singletonRow() : FragmentCompilations::rowOf(id.unitId);
    }

    // The module `creator` made, `modules.size()` where it made none.
    std::uint32_t moduleIndexMadeBy(ComputeModuleCreator creator) const {
        std::uint32_t index = 0u;
        while ((index < modules.size()) && (modules[index].creator != creator)) {
            ++index;
        }
        return index;
    }

    // The rig's unit of the compilation `id`, kNoUnit where it holds none.
    std::uint32_t unitIndexOf(CompilationId id) const {
        const Vector<PublishedUnit>& units = evaluationPlan.pImpl->units;
        for (auto u = static_cast<std::uint32_t>(units.size()); u-- != 0u;) {
            if (units[u].compilation == id) {
                return u;
            }
        }
        return kNoUnit;
    }

    // Moves the unit of every entry of the compilation answered Ok, or its id where it holds none, into `plan` in the
    // entries' order and leaves the compilation empty; a unit `plan` held under the id is destroyed here, and the plan
    // holds no link. Reads nothing a reserve grows: the fragment's entry is found at link. The plan holds no other rig's
    // units (`tables`).
    void amend(Compilation::Impl* compilation, EvaluationPlan::Impl* plan) const {
        for (std::size_t e = 0ul; e < compilation->entries.size(); ++e) {
            CompilationEntry& entry = compilation->entries[e];
            if (!entry.result) {
                continue;
            }
            const CompilationId id = entry.identity;
            const std::uint32_t moduleIndex = moduleIndexOf(id.unitType);
            CompiledUnit& compiled = entry.unit;
            plan->remove(id);
            plan->unlink();
            plan->tables = &tables;
            UnitPorts* ports = nullptr;
            if (compiled.unit != nullptr) {
                ports = PolyAllocator<UnitPorts>{compilation->memRes}.newObject(std::move(compiled.ports));
            }
            plan->amended.push_back(AmendedUnit{PublishedUnit{id,
                                                              kNoUnit,
                                                              modules[moduleIndex].backend,
                                                              entry.representation,
                                                              entry.status,
                                                              moduleIndex,
                                                              compiled.computeModule,
                                                              compiled.unit,
                                                              compilation->memRes,
                                                              ports},
                                                entry.listed});
            compiled.unit = nullptr;
        }
        discard(compilation);
        compilation->reserved = nullptr;
    }

    // Whether a fragment of `asset` is one the rig is made of.
    bool named(AssetId asset) const {
        return impl::pairingOf(running.composition, pairings, asset) != impl::kPairingPending;
    }

    // The standing of a fragment the rig is made of, its descriptor readable: `declared` is the number of LODs it
    // declares, zero for none: a fragment declaring none is evaluated at no LOD and borrows no number of LODs.
    void pair(std::uint32_t declared, FragmentCompilations* fragment) {
        fragment->pairing = impl::pairingOf(running.composition, pairings, fragment->key.assetId);
        if (fragment->pairing != impl::kSourceLODs) {
            impl::LODPairing& member = pairings[fragment->pairing];
            member.numLODs = std::max(member.numLODs, declared);
        }
        fragment->numLODs = declared;
    }

    // One entry a chunk the stated sets name, the chunks boot compiles of `fragment`, whose units `loaded` lists and of which
    // the rig holds the LOD map `lods`: a listed chunk holding a LOD, which the rig holds (layoutLodOf), that holds a Ready
    // unit, whose set a Ready chunk's holds every LOD of, or at which a module's restore reads no unit (`restoresUnitless`):
    // no arrival brings that chunk a unit. A listed chunk none of these covers is left to its arrival; a chunk no module lists a
    // unit at is at none, no compile there reading a unit (`reads`).
    Vector<std::uint8_t> compiledChunksOf(const Fragment& fragment,
                                          const ResidentUnits& loaded,
                                          const impl::FragmentLODMap& lods,
                                          impl::CompiledForm* form) const {
        const std::uint32_t numChunks = loaded.numChunks();
        const Vector<std::uint8_t>& ready = loaded.ready();
        Vector<std::uint8_t> compiled(numChunks, std::uint8_t{0u}, memRes);
        // A Ready chunk holding a LOD covers itself.
        Vector<std::uint32_t> readyHolders{memRes};
        for (std::uint32_t chunk = 0u; chunk < ready.size(); ++chunk) {
            if ((ready[chunk] != 0u) && holdsALOD(loaded.setOf(chunk))) {
                readyHolders.push_back(chunk);
            }
        }
        for (std::uint32_t chunk = 0u; chunk < numChunks; ++chunk) {
            const dna3::LODSet set = loaded.setOf(chunk);
            if (!holdsALOD(set) || (impl::layoutLodOf(lods, set) == UINT32_MAX)) {
                continue;
            }
            const bool listed = std::any_of(modules.begin(), modules.end(), [&](const ModuleInstance& instance) {
                return loaded.listed(instance.computeModule->metadata().unitTypes, chunk);
            });
            if (!listed) {
                continue;
            }
            const bool readyAt = (chunk < ready.size()) && (ready[chunk] != 0u);
            compiled[chunk] = (readyAt ||
                               std::any_of(readyHolders.begin(),
                                           readyHolders.end(),
                                           [&](std::uint32_t holder) { return holdsEvery(loaded.setOf(holder), set); }) ||
                               restoresUnitless(fragment, loaded, chunk, form))
                                  ? std::uint8_t{1u}
                                  : std::uint8_t{0u};
        }
        return compiled;
    }

    // Whether a module listing a unit type at `chunk` restores its unit there from none: one whose representation is
    // Compiled (`Modules::setRepresentation`) and whose compiled form, `form`, lists the chunk unitless for it (`restorable`);
    // none where `form` is null.
    bool restoresUnitless(const Fragment& fragment,
                          const ResidentUnits& loaded,
                          std::uint32_t chunk,
                          impl::CompiledForm* form) const {
        return (form != nullptr) && std::any_of(modules.begin(), modules.end(), [&](const ModuleInstance& instance) {
                   const CompilationId identity{fragment.assetId(), fragment.fragmentId(), chunk, instance.unitType};
                   return (instance.representation == UnitRepresentation::Compiled) &&
                          loaded.listed(instance.computeModule->metadata().unitTypes, chunk) &&
                          restorable(fragment, *instance.computeModule, identity, form).unitless;
               });
    }

    // What one compile of every attached fragment found: `result`, Ok or the first refusal; whether a unit holds the
    // configured mapping, and whether one was left uncompiled or a fragment unread.
    struct AttachedCompiles {
        Result result;
        bool mappingHeld;
        bool uncompiled;
    };

    // What boot's compiles write: the compiled form, the reservation of each fragment's units, the compilation each
    // compiles into, the plan they are amended into, and each table's widths in turn; `uncompiled`: whether a reserve left a
    // unit uncompiled.
    struct BootState {
        impl::CompiledForm form;
        Reservation::Impl reservation;
        Compilation::Impl compilation;
        EvaluationPlan built;
        Vector<std::uint32_t> widths;
        bool uncompiled;

        explicit BootState(MemoryResource* memRes_) :
            form{},
            reservation{memRes_},
            compilation{memRes_},
            built{memRes_},
            widths{memRes_},
            uncompiled{false} {
        }
    };

    // The form a reserve of boot sizes a table by: none where every module's representation is Source.
    impl::CompiledForm* listingOf(BootState* state) const {
        const bool restores = std::any_of(modules.begin(), modules.end(), [](const ModuleInstance& instance) {
            return instance.representation == UnitRepresentation::Compiled;
        });
        return restores ? &state->form : nullptr;
    }

    // Boot's compile of every unit of the fragments `attached`, `residents` their loaded units, into `state`'s plan.
    AttachedCompiles compileAttached(const Vector<const Fragment*>& attached,
                                     const Vector<ResidentUnits>& residents,
                                     BootState* state) {
        Reservation::Impl* reservation = &state->reservation;
        Compilation::Impl* compilation = &state->compilation;
        impl::CompiledForm* listing = listingOf(state);
        AttachedCompiles found{Status::Ok, false, false};
        for (std::size_t f = 0ul; f < attached.size(); ++f) {
            const std::uint32_t fragmentIndex = fragmentIndexOf(FragmentKey{attached[f]->assetId(), attached[f]->fragmentId()});
            FragmentCompilations& fragment = fragments[fragmentIndex];
            const Vector<std::uint8_t> compiled = compiledChunksOf(*attached[f], residents[f], lodMapOf(fragment), listing);
            fragment.standings.clear();
            if (fragment.pairing == impl::kPairingPending) {
                found.uncompiled = true;
                continue;
            }
            standAbsent(residents[f], &fragment);
            // One reservation holds every unit of the fragment: no slot is assigned between their compiles. A unit
            // whose reserve would wait is neither reserved nor listed, as that reserve lists none; one whose compile
            // reads no unit of the fragment stands absent and is not reserved.
            Vector<CompilationId>& ids = reservation->ids;
            ids.clear();
            std::size_t numIds = 0ul;
            for (const ModuleInstance& instance : modules) {
                numIds += readsSingleton(residents[f], instance) ? 1ul : 0ul;
            }
            for (std::uint32_t id = 0u; id < compiled.size(); ++id) {
                for (const ModuleInstance& instance : modules) {
                    numIds += ((compiled[id] != 0u) && reads(residents[f], *instance.computeModule, id)) ? 1ul : 0ul;
                }
            }
            ids.reserve(numIds);
            // The Singleton units first: the chunks' compiles read them through the reservation.
            for (const ModuleInstance& instance : modules) {
                if (readsSingleton(residents[f], instance)) {
                    ids.push_back(CompilationId{fragment.key.assetId, fragment.key.fragmentId, 0u, instance.singletonUnitType});
                }
            }
            for (std::uint32_t id = 0u; id < compiled.size(); ++id) {
                if (compiled[id] == 0u) {
                    continue;
                }
                for (const ModuleInstance& instance : modules) {
                    if (!reads(residents[f], *instance.computeModule, id)) {
                        continue;
                    }
                    if (reserveWaits(*attached[f],
                                     residents[f],
                                     PublishedUnits{},
                                     id,
                                     *instance.computeModule,
                                     listing,
                                     &state->widths)) {
                        found.uncompiled = true;
                    } else {
                        ids.push_back(CompilationId{fragment.key.assetId, fragment.key.fragmentId, id, instance.unitType});
                    }
                }
            }
            reservation->shownPending.clear();
            appendShownPending(fragment.key, &reservation->shownPending);
            // The fragment holds no published unit yet: the picture its compiles read is the one they write.
            const std::uint32_t span = residents[f].numChunks();
            PublishedPicture published{memRes};
            published.reset(modules.size() * (std::size_t{span} + 1u));
            capture(fragment, *attached[f], residents[f], published.view(span), reservation);
            for (std::size_t entry = 0ul; entry < ids.size(); ++entry) {
                const Result result =
                    compile(*attached[f], residents[f], *reservation, entry, &state->form, &published, compilation);
                // A module that waits is left out, its unit listed: the others publish. An amend empties the compilation.
                if (result.status == Status::NotResident) {
                    found.uncompiled = true;
                    discard(compilation);
                    continue;
                }
                if (!result) {
                    found.result = result;
                    return found;
                }
                found.mappingHeld = found.mappingHeld || (result.data != 0ul);
                amend(compilation, state->built.pImpl.get());
            }
        }
        return found;
    }

    // Boot's compiles of every unit of the fragments `attached` into `state`'s plan, then its link, once. A registered
    // GUIToRaw checks the configured mapping at every (fragment, LOD) it compiles: one it found in no fragment is its refusal,
    // unless a unit was left uncompiled, or a fragment unread, and the mapping may be held once that is compiled. A restored
    // unit stands for its compile from source in that finding and in the link.
    Result compileLinked(const Vector<const Fragment*>& attached, const Vector<ResidentUnits>& residents, BootState* state) {
        const bool guiToRaw = std::any_of(modules.begin(), modules.end(), [](const ModuleInstance& instance) {
            return instance.unitType == rl5::modules::GUIToRaw::unitType();
        });
        const AttachedCompiles found = compileAttached(attached, residents, state);
        if (!found.result) {
            return found.result;
        }
        if ((running.guiMapping != PersistentId{}) && guiToRaw && !found.mappingHeld && !found.uncompiled && !state->uncompiled) {
            return Result{Status::ModuleRefused, rl5::modules::GUIToRaw::unitType()};
        }
        return link(state->built.pImpl.get());
    }

    // The tables of `fragment` the create reserved pending, assigned where the units it published now give their widths (a
    // restored ML unit that keeps holds them), as a reserve assigns them; whether the fragment may still bring objects read
    // again. SlotCeilingExceeded where a table re-based passes its space's ceiling.
    Result assignPending(const Fragment& fragment, const ResidentUnits& loaded, BootState* state) {
        const FragmentKey key{fragment.assetId(), fragment.fragmentId()};
        Vector<std::uint32_t> unitIds{memRes};
        addPendingIds(key, &unitIds);
        // No table pending: nothing is assigned, and whether the fragment may still bring objects is what the create read
        // ahead of the link, which reserves nothing.
        if (unitIds.empty()) {
            return Status::Ok;
        }
        const std::uint32_t span = loaded.numChunks();
        PublishedPicture snapshot{memRes};
        snapshotOf(key, span, &snapshot);
        const PublishedUnits published = snapshot.view(span);
        const Result fit = assignWithin(TableAssignment{fragment, loaded, published, listingOf(state), &state->widths},
                                        ConstArrayView<std::uint32_t>{unitIds});
        if (!fit) {
            return fit;
        }
        fragments[fragmentIndexOf(key)].pending = objectsPending(fragment, loaded);
        return Status::Ok;
    }

    // Over a DNA the Configuration is valid over (`ConfigurationValidator`): its composition, where it names one, is
    // held, and a fragment on its axis declares the LOD count.
    Result boot(const DNA& dna) {
        const Result modulesAdmitted = admitsModules();
        if (!modulesAdmitted) {
            return modulesAdmitted;
        }
        const std::uint32_t declared = numLODsOf(dna, running.composition);
        assert(declared <= dna3::kMaxNumLODs);
        static_assert(dna3::kMaxNumLODs - 1u <= std::numeric_limits<std::uint8_t>::max(), "the rig's LODs are held in 8 bits");
        const dna3::LODRange lods = lodsBelow(declared);
        lodsFirst = static_cast<std::uint8_t>(lods.first);
        lodsLast = static_cast<std::uint8_t>(lods.last);
        if (running.composition != PersistentId{}) {
            pairings = impl::lodPairingsOf(dna, running.composition, memRes);
        }
        // Under a composition the rig is made of its closure: a fragment of an asset it does not name is not read.
        Vector<const Fragment*> attached{memRes};
        for (const Fragment* fragment : dna.fragments()) {
            if (named(fragment->assetId())) {
                attached.push_back(fragment);
            }
        }
        databaseId = attached[0]->databaseId();
        BootState state{memRes};
        Vector<ResidentUnits> residents{memRes};
        residents.reserve(attached.size());
        for (std::size_t f = 0ul; f < attached.size(); ++f) {
            residents.emplace_back(*attached[f], memRes);
            const Result admitted = admits(residents.back());
            if (!admitted) {
                return admitted;
            }
            FragmentCompilations& fragment =
                fragments[fragmentIndexOf(FragmentKey{attached[f]->assetId(), attached[f]->fragmentId()})];
            if (residents.back().descriptorReadable()) {
                pair(residents.back().numLODs(), &fragment);
            }
        }
        // A fragment boot neither reserves nor compiles yet.
        const auto waits = [this, &attached](std::size_t f) {
            return fragments[fragmentIndexOf(FragmentKey{attached[f]->assetId(), attached[f]->fragmentId()})].pairing ==
                   impl::kPairingPending;
        };
        // DNA::attach refuses a repeated (asset, fragment), so no resident's table is reserved by another's and
        // all are judged before any is assigned; a DNA repeating one past that gate is judged twice, as
        // validateRig judges it. Every loaded id table a LOD of the rig lays out (layoutLodOf) of every fragment
        // whose descriptor is readable is reserved ahead of any compile: a port resolves an object whichever
        // fragment stores it, one holding no share of what the module reads included. A table whose widths wait
        // is left to a reserve.
        Vector<Vector<std::uint32_t>> layoutLods{memRes};
        layoutLods.reserve(attached.size());
        for (std::size_t f = 0ul; f < attached.size(); ++f) {
            const FragmentKey key{attached[f]->assetId(), attached[f]->fragmentId()};
            layoutLods.push_back(waits(f) ? Vector<std::uint32_t>{memRes}
                                          : layoutLodsOf(lodMapOf(fragments[fragmentIndexOf(key)]), residents[f]));
        }
        Vector<std::uint32_t> unitIds{memRes};
        std::uint64_t needed[kNumAddressSpaces] = {};
        for (std::size_t f = 0ul; f < attached.size(); ++f) {
            if (waits(f)) {
                continue;
            }
            bool counted = true;
            laidUnitIdsOf(layoutLods[f], &unitIds);
            const Result fit = addNeeds(*attached[f],
                                        residents[f],
                                        PublishedUnits{},
                                        ConstArrayView<std::uint32_t>{unitIds},
                                        listingOf(&state),
                                        &state.widths,
                                        needed,
                                        &counted);
            if (!fit) {
                return fit;
            }
            state.uncompiled = !counted || state.uncompiled;
        }
        tables.preallocate(needed);
        // At each rig LOD, the Ready chunks of each fragment laid out there, the highest first.
        for (auto lod = static_cast<std::uint32_t>(rigLODs().length()); lod-- > 0u;) {
            for (std::size_t f = 0ul; f < attached.size(); ++f) {
                const Vector<std::uint32_t>& layout = layoutLods[f];
                unitIds.clear();
                for (std::uint32_t id = static_cast<std::uint32_t>(layout.size()); id-- > 0u;) {
                    if (layout[id] == lod) {
                        unitIds.push_back(id);
                    }
                }
                assignTables(*attached[f],
                             residents[f],
                             PublishedUnits{},
                             ConstArrayView<std::uint32_t>{unitIds},
                             listingOf(&state),
                             &state.widths);
            }
        }
        for (std::size_t f = 0ul; f < attached.size(); ++f) {
            fragments[fragmentIndexOf(FragmentKey{attached[f]->assetId(), attached[f]->fragmentId()})].pending =
                objectsPending(*attached[f], residents[f]);
        }
        const Result linked = compileLinked(attached, residents, &state);
        if (!linked) {
            return linked;
        }
        // The rig's first plans, put in place whatever the link built: no generation advances.
        publish(state.built.pImpl.get());
        put(&state.built.pImpl);
        for (std::size_t f = 0ul; f < attached.size(); ++f) {
            const Result assigned = waits(f) ? Result{Status::Ok} : assignPending(*attached[f], residents[f], &state);
            if (!assigned) {
                return assigned;
            }
        }
        // What the swap alone read, freed here as no schedule may: the rig keeps none of it.
        EvaluationPlan::Impl& rig = *evaluationPlan.pImpl;
        rig.amended.clear();
        rig.amended.shrink_to_fit();
        rig.fragments.clear();
        rig.fragments.shrink_to_fit();
        rig.kept.clear();
        rig.kept.shrink_to_fit();
        return Status::Ok;
    }

    // Whether a unit of `unitType` waits in what `built` plans: a fragment lists one that is not published and
    // `built` holds none with a chunk: a unit that only keeps states no stage.
    bool stageWaits(const EvaluationPlan::Impl& built, UnitType unitType) const {
        const std::uint32_t moduleIndex = moduleIndexOf(unitType);
        if ((moduleIndex == modules.size()) || (modules[moduleIndex].unitType != unitType)) {
            return false;
        }
        const bool held = std::any_of(built.units.begin(), built.units.end(), [unitType](const PublishedUnit& unit) {
            return (unit.compilation.unitType == unitType) && !unit.ports->chunks.empty();
        });
        return !held && std::any_of(built.fragments.begin(),
                                    built.fragments.end(),
                                    [this, moduleIndex](const FragmentCompilations& fragment) {
                                        for (std::uint32_t chunk = 0u; chunk < fragment.numChunksHeld(numModules()); ++chunk) {
                                            const std::size_t row = FragmentCompilations::rowOf(chunk);
                                            if (fragment.standing(row, moduleIndex, numModules()) == UnitStanding::Listed) {
                                                return true;
                                            }
                                        }
                                        return false;
                                    });
    }

    // Whether the unit states a read `after` a unit type whose unit waits.
    bool readsWaitingStage(const EvaluationPlan::Impl& built, const PublishedUnit& unit) const {
        const auto& stated = unit.ports->readsAfter;
        return std::any_of(stated.begin(), stated.end(), [this, &built](const StatedAfter& read) {
            for (std::uint32_t n = 0u; n < read.after.length; ++n) {
                if (stageWaits(built, read.after.unitTypes[n])) {
                    return true;
                }
            }
            return false;
        });
    }

    // The chunk an id names, as the rig reads its fragment: the number of chunks the fragment's stated sets name, the set
    // of the chunk and the fragment's LOD map.
    struct NamedChunk {
        std::uint32_t numChunks;
        dna3::LODSet set;
        impl::FragmentLODMap map;
    };

    // Whether `id`, of the module `moduleIndex`, names a unit of the rig at `chunk`: a Singleton unit at id 0, or one of a
    // chunk the rig holds (layoutLodOf).
    bool namesUnit(CompilationId id, std::uint32_t moduleIndex, const NamedChunk& chunk) const {
        return namesSingleton(id, moduleIndex)
                   ? (id.unitId == 0u)
                   : ((id.unitId < chunk.numChunks) && (impl::layoutLodOf(chunk.map, chunk.set) != UINT32_MAX));
    }

    // Where the unit `id` names stands among the rig's entries (`FragmentCompilations::standing`): `result` UnknownFragment
    // for a fragment the rig was never shown, then UnknownUnitType for a unit type no module is registered under, then
    // NotResident for a fragment boot made an entry of and did not pair (its descriptor unread), then UnknownLOD for an
    // id naming no unit of the rig (`namesUnit`); the other fields are set where it is Ok.
    struct UnitPlace {
        Result result;
        std::size_t fragmentIndex;
        std::uint32_t moduleIndex;
        std::size_t row;
    };

    UnitPlace placeOf(CompilationId id) const {
        UnitPlace place{Status::Ok, 0ul, 0u, 0ul};
        while ((place.fragmentIndex < fragments.size()) &&
               (fragments[place.fragmentIndex].key != FragmentKey{id.assetId, id.fragmentId})) {
            ++place.fragmentIndex;
        }
        if (place.fragmentIndex == fragments.size()) {
            place.result = Status::UnknownFragment;
            return place;
        }
        place.moduleIndex = moduleIndexOf(id.unitType);
        const FragmentCompilations& fragment = fragments[place.fragmentIndex];
        const ChunkSets sets = setsOf(place.fragmentIndex);
        if (place.moduleIndex == modules.size()) {
            place.result = Status::UnknownUnitType;
        } else if (fragment.pairing == impl::kPairingPending) {
            place.result = Status::NotResident;
        } else if (!namesUnit(id, place.moduleIndex, NamedChunk{sets.numChunks(), sets.setAt(id.unitId), lodMapOf(fragment)})) {
            place.result = Status::UnknownLOD;
        } else {
            place.row = rowOf(id, place.moduleIndex);
        }
        return place;
    }

    // A published unit leaves and stays listed, running until `schedule` takes it out, no plan changing and nothing
    // destroyed; one listed and not published is listed no
    // longer, which no plan tells; one that is not listed, or absent, has nothing to drop.
    Result retire(CompilationId id) {
        const UnitPlace place = placeOf(id);
        // An entry boot made and did not pair is of a fragment the rig reserved nothing of.
        if (place.result.status == Status::NotResident) {
            return Status::UnknownLOD;
        }
        if (!place.result) {
            return place.result;
        }
        const std::uint32_t moduleIndex = place.moduleIndex;
        const std::size_t row = place.row;
        FragmentCompilations& fragment = fragments[place.fragmentIndex];
        const UnitStanding standing = fragment.standing(row, moduleIndex, numModules());
        if (standing == UnitStanding::Unlisted) {
            return Status::Ok;
        }
        if (standing == UnitStanding::Listed) {
            fragment.stand(row, moduleIndex, UnitStanding::Unlisted, numModules());
            return Status::Ok;
        }
        // An Absent id's kept unit retires, the standing stays.
        if (standing != UnitStanding::Absent) {
            fragment.stand(row, moduleIndex, UnitStanding::Listed, numModules());
        }
        const std::uint32_t unit = unitIndexOf(id);
        if ((unit != kNoUnit) && (std::find(retiring.begin(), retiring.end(), unit) == retiring.end())) {
            retiring.push_back(unit);
        }
        return Status::Ok;
    }

    // Whether the pairs the units stand in through `after` change from the rig's units to the ones `built` holds: a
    // unit of no step of a LOD still tells where its type stands, so a plan reading at a stage is then ordered again.
    bool restages(const EvaluationPlan::Impl& built) const {
        Stages before{built.memRes};
        Stages after{built.memRes};
        for (const PublishedUnit& unit : evaluationPlan.pImpl->units) {
            for (const StatedAfter& stated : unit.ports->writesAfter) {
                before.pair(unit.compilation.unitType, stated.after);
            }
        }
        for (const PublishedUnit& unit : built.units) {
            for (const StatedAfter& stated : unit.ports->writesAfter) {
                after.pair(unit.compilation.unitType, stated.after);
            }
        }
        if (before.later.size() != after.later.size()) {
            return true;
        }
        for (std::size_t p = 0ul; p < after.later.size(); ++p) {
            bool paired = false;
            for (std::size_t q = 0ul; q < before.later.size(); ++q) {
                paired = paired || ((before.later[q] == after.later[p]) && (before.earlier[q] == after.earlier[p]));
            }
            if (!paired) {
                return true;
            }
        }
        return false;
    }

    // Widens `reach` by the rig's LODs evaluating the fragment at a source LOD the set `own` holds, from the first such to
    // the last.
    void widen(const FragmentCompilations& fragment, const dna3::LODSet& own, dna3::LODRange* reach) const {
        const std::uint32_t numReached = lodsOf(fragment, own);
        std::uint32_t first = 0u;
        while ((first < numReached) && !own.activeAt(sourceLODOf(fragment, first))) {
            ++first;
        }
        if (first < numReached) {
            reach->first = std::min(reach->first, first);
            reach->last = std::max(reach->last, numReached - 1u);
        }
    }

    bool standsStaged(const EvaluationPlan::Impl& built, const PublishedUnit& unit) const {
        const std::size_t row = rowOf(unit.compilation, unit.moduleIndex);
        return built.fragments[unit.fragmentIndex].standing(row, unit.moduleIndex, numModules()) == UnitStanding::Staged;
    }

    // Whether the unit `unit` is in the rig's plans as the standings the rig's last schedule published stand
    // (`publish`): the ones its plans were scheduled over, moved since by listings and retires alone, each a stall
    // that leaves every LOD of its chunk's set waiting. A Singleton unit, of no chunk, is in no plan.
    bool ran(const PublishedUnit& unit) const {
        return !namesSingleton(unit.compilation, unit.moduleIndex) &&
               fragments[unit.fragmentIndex].runs(unit.compilation.unitId,
                                                  unit.moduleIndex,
                                                  setsOf(unit.fragmentIndex),
                                                  numModules());
    }

    bool runsIn(const EvaluationPlan::Impl& built, const PublishedUnit& unit, const ChunkSets& held) const {
        return !namesSingleton(unit.compilation, unit.moduleIndex) &&
               built.fragments[unit.fragmentIndex].runs(unit.compilation.unitId, unit.moduleIndex, held, numModules());
    }

    // Whether what `built` holds moved from what the rig's plans were last scheduled over: a unit came or leaves, an
    // id's publication moved a kept unit into the plans or out, or a unit held back waits for its stage no longer.
    bool moved(const EvaluationPlan::Impl& built) const {
        if ((built.kept.size() != built.units.size()) || (built.kept.size() != evaluationPlan.pImpl->units.size())) {
            return true;
        }
        return std::any_of(built.units.begin(), built.units.end(), [this, &built](const PublishedUnit& unit) {
            return (ran(unit) != runsIn(built, unit, setsOf(unit.fragmentIndex))) ||
                   (standsStaged(built, unit) && !readsWaitingStage(built, unit));
        });
    }

    // The rig's LODs whose plans change: a unit of the rig is in those plans where it `ran`, and a unit of
    // `built` in the plans to schedule where it runs as `built` stands; `keptAt` is each rig unit's place in `built`,
    // kNoUnit for one it does not keep. A unit's chunks stand at the fragment's source LODs its set holds, so the source LODs
    // of the set of each unit in the ones and not in the others hold every plan that changes.
    dna3::LODRange reached(const EvaluationPlan::Impl& built, ConstArrayView<std::uint32_t> keptAt) const {
        // Empty, its first past every LOD and its last at none: `widen`'s minimum and maximum start from it.
        dna3::LODRange reach{UINT32_MAX, 0u};
        const Vector<PublishedUnit>& former = evaluationPlan.pImpl->units;
        // A unit with no chunk is in no plan.
        for (std::size_t u = 0ul; u < former.size(); ++u) {
            if (former[u].ports->chunks.empty()) {
                continue;
            }
            const ChunkSets held = setsOf(former[u].fragmentIndex);
            const bool runs = (keptAt[u] != kNoUnit) && runsIn(built, former[u], held);
            if (ran(former[u]) != runs) {
                widen(built.fragments[former[u].fragmentIndex], held.setAt(former[u].compilation.unitId), &reach);
            }
        }
        for (std::size_t u = built.kept.size(); u < built.units.size(); ++u) {
            const PublishedUnit& unit = built.units[u];
            const ChunkSets held = setsOf(unit.fragmentIndex);
            if (!unit.ports->chunks.empty() && runsIn(built, unit, held)) {
                widen(built.fragments[unit.fragmentIndex], held.setAt(unit.compilation.unitId), &reach);
            }
        }
        return reach;
    }

    void stand(EvaluationPlan::Impl* built, std::uint32_t unit, UnitStanding to) const {
        const PublishedUnit& held = built->units[unit];
        const std::size_t row = rowOf(held.compilation, held.moduleIndex);
        built->fragments[held.fragmentIndex].stand(row, held.moduleIndex, to, numModules());
    }

    // Stands Published every Staged id: the plan is asked about its unit again.
    void release(EvaluationPlan::Impl* built) const {
        for (std::uint32_t u = 0u; u < built->units.size(); ++u) {
            if (standsStaged(*built, built->units[u])) {
                stand(built, u, UnitStanding::Published);
            }
        }
    }

    // Plans in `built` the LODs its units reach, around every unit whose read waits for its stage: the plan is
    // asked about every Staged id again, and the unit it refuses over an undecided read, one of whose reads stands
    // at the stage of a unit type that waits (`stageWaits`), stays published and is held back, its id Staged and the
    // finer units of its module of the fragment with it, and what is reached is read again without it. `planning`
    // answers whether a plan is reached, a rig unit left out or a LOD comes to have a plan or loses it; where none
    // is, no plan is ordered.
    Result planAround(EvaluationPlan::Impl* built, ConstArrayView<std::uint32_t> keptAt) const {
        release(built);
        const bool dropping = (built->kept.size() != evaluationPlan.pImpl->units.size());
        std::uint32_t refusedUnit = kNoUnit;
        Result planned{};
        do {
            if (refusedUnit != kNoUnit) {
                stand(built, refusedUnit, UnitStanding::Staged);
                refusedUnit = kNoUnit;
            }
            const dna3::LODRange reach = reached(*built, keptAt);
            const bool restaged = restages(*built);
            built->planning = (reach.first <= reach.last) || dropping || restaged || residenceMoves(*built);
            planned = built->planning ? plan(built, reach, restaged, &refusedUnit) : Result{};
        } while ((planned.status == Status::PortCycle) && (refusedUnit != kNoUnit) &&
                 readsWaitingStage(*built, built->units[refusedUnit]));
        return planned;
    }

    // The rig's place of the fragment `key` in `held`, `held.size()` where it holds none.
    static std::uint32_t fragmentIndexIn(const Vector<FragmentCompilations>& held, FragmentKey key) {
        std::size_t f = 0ul;
        while ((f < held.size()) && (held[f].key != key)) {
            ++f;
        }
        return static_cast<std::uint32_t>(f);
    }

    // Writes to `amended`'s unit its fragment's place in `planned` and its module's index in this rig, Ok; StalePlan, the
    // unit unwritten, for an id another rig amended, one created in the place of an ended one, of a fragment this rig
    // was never shown, a unit type it holds no module of, or listed at a chunk past those it holds of the fragment: the
    // standings `link` indexes by them are the ones `publish` copies over the rig's at their length. This check and
    // `RigLogic::amend`'s ask `moduleIndexOf`, a scan of the modules, once an amended id and once an entry: measured
    // +0.16 percent of the instructions of a small rig's arrivals, accepted on a path run once an arrival.
    Result placeAmended(const Vector<FragmentCompilations>& planned, AmendedUnit* amended) const {
        PublishedUnit& unit = amended->unit;
        const std::uint32_t fragmentIndex =
            fragmentIndexIn(planned, FragmentKey{unit.compilation.assetId, unit.compilation.fragmentId});
        const std::uint32_t moduleIndex = moduleIndexOf(unit.compilation.unitType);
        if ((fragmentIndex == planned.size()) || (moduleIndex == numModules()) ||
            (amended->listed && !namesSingleton(unit.compilation, moduleIndex) &&
             (unit.compilation.unitId >= fragments[fragmentIndex].numChunksHeld(numModules())))) {
            return Status::StalePlan;
        }
        unit.fragmentIndex = fragmentIndex;
        unit.moduleIndex = moduleIndex;
        return Status::Ok;
    }

    // Builds in `built` the plans over the rig's units less the retiring and those an amended id replaces, the
    // amended units behind them in amend order, and the standings its schedule leaves; destroys first what a
    // schedule left in it. A refusal leaves `built` its amended units and no link. Reads the rig, writes none of it.
    // StalePlan for a plan another rig amended into or linked.
    Result link(EvaluationPlan::Impl* built) const {
        built->cycleChunks.clear();
        if ((built->tables != nullptr) && (built->tables != &tables)) {
            return Status::StalePlan;
        }
        built->clear();
        built->tables = &tables;
        // From here `units` holds records of units the rig and `amended` own.
        built->linked = true;
        const EvaluationPlan::Impl& rig = *evaluationPlan.pImpl;
        built->fragments.reserve(fragments.size());
        for (const FragmentCompilations& fragment : fragments) {
            built->fragments.push_back(
                FragmentCompilations{fragment.key,
                                     Vector<UnitStanding>{fragment.standings.begin(), fragment.standings.end(), built->memRes},
                                     Vector<dna3::LODRange>{built->memRes},
                                     fragment.pairing,
                                     fragment.numLODs,
                                     fragment.pending,
                                     false,
                                     0u});
        }
        Vector<std::uint32_t> keptAt{rig.units.size(), 0u, built->memRes};
        for (const std::uint32_t unit : retiring) {
            keptAt[unit] = kNoUnit;
        }
        for (AmendedUnit& amended : built->amended) {
            if (!placeAmended(built->fragments, &amended)) {
                built->clear();
                return Status::StalePlan;
            }
            PublishedUnit& unit = amended.unit;
            const std::uint32_t former = unitIndexOf(unit.compilation);
            if (former != kNoUnit) {
                keptAt[former] = kNoUnit;
            }
            if (amended.listed) {
                built->fragments[unit.fragmentIndex].stand(rowOf(unit.compilation, unit.moduleIndex),
                                                           unit.moduleIndex,
                                                           UnitStanding::Published,
                                                           numModules());
            }
        }
        // The units counted, kept then amended, and the two tables taken at those lengths.
        std::uint32_t numKept = 0u;
        for (std::uint32_t u = 0u; u < rig.units.size(); ++u) {
            if (keptAt[u] != kNoUnit) {
                keptAt[u] = numKept++;
            }
        }
        const auto numAmended =
            static_cast<std::size_t>(std::count_if(built->amended.begin(), built->amended.end(), [](const AmendedUnit& amended) {
                return amended.unit.unit != nullptr;
            }));
        fitToLength(&built->kept, numKept);
        fitToLength(&built->units, numKept + numAmended);
        for (std::uint32_t u = 0u; u < rig.units.size(); ++u) {
            if (keptAt[u] != kNoUnit) {
                built->kept.push_back(u);
                built->units.push_back(rig.units[u]);
            }
        }
        for (const AmendedUnit& amended : built->amended) {
            if (amended.unit.unit != nullptr) {
                built->units.push_back(amended.unit);
            }
        }
        built->records = rig.records;
        for (Vector<PlanStep>& records : built->records) {
            for (PlanStep& record : records) {
                const std::uint32_t kept = keptAt[record.unitIndex];
                record.unitIndex = (kept == kNoUnit) ? kLeftOutUnit : static_cast<PlanIndex>(kept);
            }
        }
        built->clears = rig.clears;
        built->dependencies = rig.dependencies;
        built->resident = rig.resident;
        built->numPlanned = rig.numPlanned;
        built->moduleWritten = rig.moduleWritten;
        if (moved(*built) || residenceMoves(*built)) {
            const Result planned = planAround(built, ConstArrayView<std::uint32_t>{keptAt});
            if (!planned) {
                built->clear();
                return planned;
            }
        }
        derive(built);
        built->revision = revision;
        return Status::Ok;
    }

    // Publishes what the link `plan` holds and, where it swaps, puts its plans in place and advances the generation:
    // every view of the rig's plans handed out before points into the plans swapped out. Where it swaps nothing,
    // `plan` keeps its link, which the revision the schedule advances makes stale.
    void schedule(ScopedPtr<EvaluationPlan::Impl, PolyAllocatorDestroy<EvaluationPlan::Impl>>* plan) {
        publish(plan->get());
        if (swaps(**plan)) {
            put(plan);
            ++tables.generation;
        }
    }

    // Whether the link ordered a plan, gave a LOD its plan or took one, brings a unit in or leaves one of the rig's out:
    // its plans then differ from the rig's.
    static bool swaps(const EvaluationPlan::Impl& linked) {
        return linked.planning || (linked.units.size() != linked.kept.size());
    }

    // Puts the standings the link `linked` holds left in place of the rig's.
    void publish(EvaluationPlan::Impl* linked) {
        assert(linked->fragments.size() == fragments.size());
        for (std::size_t f = 0ul; f < fragments.size(); ++f) {
            const FragmentCompilations& planned = linked->fragments[f];
            assert(planned.standings.size() == fragments[f].standings.size());
            std::copy(planned.standings.begin(), planned.standings.end(), fragments[f].standings.begin());
        }
        retiring.clear();
        // Its units are in `units` from the link on.
        linked->amended.clear();
    }

    // Puts the plans `plan` holds a link of in place of the rig's, and leaves in `plan` the units the rig's former plans
    // ran that the rig no longer keeps, the kept ones null, and no plan.
    void put(ScopedPtr<EvaluationPlan::Impl, PolyAllocatorDestroy<EvaluationPlan::Impl>>* plan) {
        evaluationPlan.pImpl.swap(*plan);
        EvaluationPlan::Impl& rig = *evaluationPlan.pImpl;
        EvaluationPlan::Impl& former = **plan;
        for (const std::uint32_t kept : rig.kept) {
            former.units[kept].unit = nullptr;
            former.units[kept].ports = nullptr;
        }
        // Its records name units it no longer holds: it has no plan, its tables freed with it, never by the schedule.
        std::fill(former.resident.begin(), former.resident.end(), std::uint8_t{0u});
        former.numPlanned = 0u;
        former.linked = false;
        rig.linked = false;
    }

    // Whether no fragment's unit of the modules [first, end) serving the rig's LOD `lod` waits, as `held` stands.
    bool servedWhole(const Vector<FragmentCompilations>& held, std::uint32_t lod, std::uint32_t first, std::uint32_t end) const {
        for (std::size_t f = 0ul; f < held.size(); ++f) {
            const FragmentCompilations& fragment = held[f];
            const std::uint32_t own = sourceLODOf(fragment, lod);
            for (std::uint32_t moduleIndex = first; moduleIndex < end; ++moduleIndex) {
                if (fragment.waits(own, moduleIndex, setsOf(f), numModules())) {
                    return false;
                }
            }
        }
        return true;
    }

    // Whether a rig LOD comes to have a plan in `built` or loses the rig's.
    bool residenceMoves(const EvaluationPlan::Impl& built) const {
        for (std::uint32_t lod = rigLODs().first; lod <= rigLODs().last; ++lod) {
            if (evaluationPlan.pImpl->hasPlan(lod) != servedWhole(built.fragments, lod, 0u, numModules())) {
                return true;
            }
        }
        return false;
    }

    // Names in `cycleChunks`, never null, each Compute chunk of a candidate of `placing` on a cycle of its unplaced ones.
    static void nameCycleChunks(const SplitPlacement& placing, UnitChunks* cycleChunks) {
        const Vector<std::uint8_t> members = impl::candidatesOnCycles(*placing.before, *placing.position);
        const Vector<Candidate>& candidates = *placing.candidates;
        for (std::size_t i = 0ul; i < candidates.size(); ++i) {
            const PublishedUnit& published = placing.units[candidates[i].unitIndex];
            if ((members[i] != 0u) && (published.ports->chunks[candidates[i].chunk].type == ChunkType::Compute)) {
                cycleChunks->name(published.compilation, candidates[i].chunk);
            }
        }
    }

    // Orders into `built` the plan of each rig LOD that has one and comes to have it, is in `lods`, lists a unit the
    // link left out or, where the stages moved (`restaged`), lists a step reading at a stage, the one read of them
    // `orderSteps` makes; empties the plans of the LODs that have none, keeps the others' and sizes its tables to
    // the LODs its units reach. A refusal naming a unit hands its index out through `refusedUnit`, and leaves `built`'s plans as
    // they were. The first LOD's refusal is the answer; behind a PortCycle over a cycle of the steps every later LOD is
    // ordered too, whatever it answers, each one placing its steps adding its cycle chunks to `built`'s.
    Result plan(EvaluationPlan::Impl* built, dna3::LODRange lods, bool restaged, std::uint32_t* refusedUnit) const {
        std::uint32_t numPlannedLODs = 0u;
        for (const PublishedUnit& unit : built->units) {
            if (unit.ports->chunks.empty()) {
                continue;
            }
            numPlannedLODs =
                std::max(numPlannedLODs,
                         lodsOf(built->fragments[unit.fragmentIndex], setsOf(unit.fragmentIndex).setAt(unit.compilation.unitId)));
        }
        Vector<std::uint8_t> resident{static_cast<std::uint32_t>(rigLODs().length()), std::uint8_t{0u}, built->memRes};
        Vector<std::uint8_t> orders{numPlannedLODs, std::uint8_t{0u}, built->memRes};
        std::uint32_t numOrdered = 0u;
        std::uint32_t numPlanned = 0u;
        for (std::uint32_t lod = rigLODs().first; lod <= rigLODs().last; ++lod) {
            resident[lod] = servedWhole(built->fragments, lod, 0u, numModules()) ? std::uint8_t{1u} : std::uint8_t{0u};
            numPlanned += (resident[lod] != 0u) ? 1u : 0u;
            if ((lod < numPlannedLODs) && (resident[lod] != 0u) &&
                (!evaluationPlan.pImpl->hasPlan(lod) || ((lods.first <= lod) && (lod <= lods.last)) ||
                 listsLeftOut(*built, lod) || (restaged && readsAtStage(*built, lod)))) {
                orders[lod] = 1u;
                ++numOrdered;
            }
        }
        Vector<Vector<PlanStep>> records{built->memRes};
        Vector<Vector<ClearRange>> clears{built->memRes};
        Vector<Vector<PlanIndex>> dependencies{built->memRes};
        records.reserve(numOrdered);
        clears.reserve(numOrdered);
        dependencies.reserve(numOrdered);
        const LinkedChunks linkedChunks =
            (numOrdered != 0u) ? linkedChunksOf(*built, orders, refusedUnit) : LinkedChunks{&built->units, built->memRes};
        if (!linkedChunks.status) {
            return linkedChunks.status;
        }
        Result cycle{};
        StepOrdering ordering{built->memRes};
        for (std::uint32_t lod = 0u; lod < numPlannedLODs; ++lod) {
            if (orders[lod] != 0u) {
                ordering.lod = lod;
                ordering.records.clear();
                ordering.clears.clear();
                ordering.dependencies.clear();
                const Result result = orderSteps(*built, linkedChunks, &ordering);
                if (!cycle) {
                    continue;
                }
                if (!result) {
                    *refusedUnit = ordering.refusedUnit;
                    if ((*refusedUnit != kNoUnit) || (result.status != Status::PortCycle)) {
                        return result;
                    }
                    cycle = result;
                    continue;
                }
                records.emplace_back();
                records.back().swap(ordering.records);
                clears.emplace_back(ordering.clears.begin(), ordering.clears.end());
                dependencies.emplace_back(ordering.dependencies.begin(), ordering.dependencies.end());
            }
        }
        if (!cycle) {
            built->cycleChunks.swap(ordering.cycleChunks);
            return cycle;
        }
        built->records.resize(numPlannedLODs);
        built->clears.resize(numPlannedLODs);
        built->dependencies.resize(numPlannedLODs);
        for (std::uint32_t lod = 0u, ordered = 0u; lod < numPlannedLODs; ++lod) {
            if (orders[lod] != 0u) {
                built->records[lod].swap(records[ordered]);
                built->clears[lod].swap(clears[ordered]);
                built->dependencies[lod].swap(dependencies[ordered]);
                ++ordered;
            } else if (resident[lod] == 0u) {
                built->records[lod].clear();
                built->clears[lod].clear();
                built->dependencies[lod].clear();
            }
        }
        built->resident.swap(resident);
        built->numPlanned = numPlanned;
        built->numOrdered = numOrdered;
        return Status::Ok;
    }

    // Whether a record of the rig's LOD `lod` in `built`, none naming a unit the link left out, reads at a stage.
    static bool readsAtStage(const EvaluationPlan::Impl& built, std::uint32_t lod) {
        if (lod >= built.records.size()) {
            return false;
        }
        const Vector<PlanStep>& listed = built.records[lod];
        return std::any_of(listed.begin(), listed.end(), [&built](const PlanStep& record) {
            return built.units[record.unitIndex].ports->chunks[record.chunk].numReadsAfter != 0u;
        });
    }

    // Whether a record of the rig's LOD `lod` in `built` names a unit the link left out.
    static bool listsLeftOut(const EvaluationPlan::Impl& built, std::uint32_t lod) {
        if (lod >= built.records.size()) {
            return false;
        }
        const Vector<PlanStep>& listed = built.records[lod];
        return std::any_of(listed.begin(), listed.end(), [](const PlanStep& record) { return record.unitIndex == kLeftOutUnit; });
    }

    // Every scalar space's `moduleWritten` as long as the slots assigned, the slots assigned since written by none.
    void sizeWritten(EvaluationPlan::Impl* plan) const {
        plan->moduleWritten.resize(kNumAddressSpaces);
        for (std::size_t s = 0ul; s < kNumAddressSpaces; ++s) {
            if (isScalar(static_cast<AddressSpace>(s))) {
                plan->moduleWritten[s].resize((static_cast<std::size_t>(tables.lengths[s]) + 63ul) / 64ul, 0u);
            }
        }
    }

    // The longest pool buffer a dispatch of `built` asks for at an instance of `numLanes` lanes under `widths`, each
    // dispatch's whole length and not each member's largest over them: what one caller's block of the instance holds
    // ahead of its `kPoolBufferGuard`, asked of the units at every rebind and held by no plan.
    static std::size_t longestPoolBufferOf(const EvaluationPlan::Impl& built, Lane numLanes, const LaneWidths& widths) {
        std::size_t longest = 0ul;
        for (const Vector<StepDispatch>& dispatches : built.dispatches) {
            for (const StepDispatch& stepDispatch : dispatches) {
                longest = std::max(longest, poolBufferLengthOf(stepDispatch.unit->metadata().poolBufferSize, numLanes, widths));
            }
        }
        return longest;
    }

    // Lays out in `states`, held for an instance of one lane and `numThreads` callers, the carried bytes of `built`'s
    // units that hold no state and state some, and returns the bytes they take, whole cache lines. One caller runs one
    // step at a time: every unit shares one place as wide as its widest, and a place's head names whoever wrote it
    // last. Several callers run two units' steps at once: every unit has its own place, end to end, in unit order. A
    // place opening past what `UnitStates::holdCarried` indexes is not laid, nor any behind it: their units carry
    // nothing.
    static std::size_t layCarried(const EvaluationPlan::Impl& built, std::uint32_t numThreads, UnitStates* states) {
        const Vector<PublishedUnit>& units = built.units;
        std::size_t line = 0ul;
        std::size_t width = 0ul;
        for (std::size_t u = 0ul; u < units.size(); ++u) {
            if ((units[u].unit == nullptr) || units[u].ports->chunks.empty() || (states->stateOf(u) != nullptr)) {
                continue;
            }
            const std::size_t lines = paddedToCacheLines<char>(units[u].unit->metadata().carriedSize) / cacheLineAlignment;
            if (lines == 0ul) {
                continue;
            }
            if (!states->holdCarried(u, line)) {
                break;
            }
            width = std::max(width, lines);
            line += (numThreads == 1u) ? 0ul : lines;
        }
        return ((numThreads == 1u) ? width : line) * cacheLineAlignment;
    }

    // Derives from `built`'s plans what is read off them: the source LODs, dispatches, the slots its
    // steps write and the steps' index by unit type. A slot some step wrote stays module-written.
    void derive(EvaluationPlan::Impl* built) const {
        const Vector<PublishedUnit>& units = built->units;
        built->sourceLODs.resize(built->records.size());
        for (std::uint32_t lod = 0u; lod < built->records.size(); ++lod) {
            Vector<std::uint32_t>& sourceLODs = built->sourceLODs[lod];
            sourceLODs.clear();
            fitToLength(&sourceLODs, built->fragments.size());
            for (const FragmentCompilations& fragment : built->fragments) {
                sourceLODs.push_back(sourceLODOf(fragment, lod));
            }
        }
        built->dispatches.clear();
        built->dispatches.reserve(built->records.size());
        for (std::uint32_t lod = 0u; lod < built->records.size(); ++lod) {
            built->dispatches.emplace_back();
            formDispatches(*built, lod, &built->dispatches.back());
        }
        sizeWritten(built);
        for (const auto& listed : built->records) {
            for (const auto& record : listed) {
                assert(record.unitIndex < units.size());
                const PortLists writtenLists = units[record.unitIndex].ports->writeLists(record.chunk);
                for (std::size_t writtenIndex = 0ul; writtenIndex < writtenLists.length(); ++writtenIndex) {
                    const PortView port = writtenLists[writtenIndex];
                    if (!isScalar(port.addressSpace)) {
                        continue;
                    }
                    auto& written = built->moduleWritten[spaceIndex(port.addressSpace)];
                    visitSlots(port.slots, 0ul, port.slots.length(), [&written](Slot slot) {
                        written[static_cast<std::size_t>(slot) >> 6u] |= std::uint64_t{1u} << (slot & 63u);
                        return true;
                    });
                }
            }
        }
        built->byUnitType.clear();
        built->byUnitType.reserve(built->records.size());
        // A LOD's groups gather in one scratch, taken once at the most steps a LOD has, each LOD's table then built at
        // the length gathered.
        std::size_t mostSteps = 0ul;
        for (const auto& steps : built->records) {
            mostSteps = std::max(mostSteps, steps.size());
        }
        Vector<UnitTypeGroup> grouping{built->memRes};
        grouping.reserve(mostSteps);
        for (const auto& steps : built->records) {
            built->byUnitType.emplace_back(built->memRes);
            UnitTypeIndex& index = built->byUnitType.back();
            index.positions.resize(steps.size());
            grouping.clear();
            PlanIndex listed = 0u;
            for (std::size_t i = 0ul; i < steps.size(); ++i) {
                const UnitType unitType = units[steps[i].unitIndex].compilation.unitType;
                bool grouped = false;
                for (const UnitTypeGroup& group : grouping) {
                    grouped = grouped || (group.unitType == unitType);
                }
                if (grouped) {
                    continue;
                }
                grouping.push_back(UnitTypeGroup{unitType, listed, 0u});
                for (std::size_t j = i; j < steps.size(); ++j) {
                    if (units[steps[j].unitIndex].compilation.unitType == unitType) {
                        index.positions[listed++] = static_cast<PlanIndex>(j);
                        ++grouping.back().length;
                    }
                }
            }
            index.groups.assign(grouping.begin(), grouping.end());
        }
    }

    // Whether `record`, the step directly behind the last of `stepDispatch`, is its unit's next chunk and stores as the
    // dispatch's do (`exclusive`): then the dispatch takes it, its clears standing directly behind the dispatch's.
    static bool takes(StepDispatch* stepDispatch, const PlanStep& record) {
        if ((stepDispatch->unitIndex != record.unitIndex) || (stepDispatch->chunk.end != record.chunk) ||
            (stepDispatch->chunk.exclusive != record.exclusive)) {
            return false;
        }
        stepDispatch->chunk.end = record.chunk + 1u;
        stepDispatch->clearsEnd = record.clearsEnd;
        return true;
    }

    // One dispatch per stretch of steps that are consecutive chunks of one unit, the table taken at the stretches a
    // first walk forms and counts.
    static void formDispatches(const EvaluationPlan::Impl& built, std::uint32_t lod, Vector<StepDispatch>* dispatches) {
        const Vector<PlanStep>& records = built.records[lod];
        std::size_t stretches = 0ul;
        StepDispatch formed{};
        for (std::size_t step = 0ul; step < records.size(); ++step) {
            if ((stretches == 0ul) || !takes(&formed, records[step])) {
                formed = dispatchOf(built, records.data(), step, lod);
                ++stretches;
            }
        }
        dispatches->clear();
        fitToLength(dispatches, stretches);
        for (std::size_t step = 0ul; step < records.size(); ++step) {
            if (dispatches->empty() || !takes(&dispatches->back(), records[step])) {
                dispatches->push_back(dispatchOf(built, records.data(), step, lod));
            }
        }
    }

    // One span while the order gathers chunks: the declared chunks [chunk, chunkEnd) of one unit, and the places its
    // chunks follow, each once, as `followed[followedFirst, followedEnd)` of its gathering.
    struct ChunkSpan {
        std::uint32_t chunk;
        std::uint32_t chunkEnd;
        std::uint32_t followedFirst;
        std::uint32_t followedEnd;
    };

    // The gathering of one LOD's steps: per place its span (the root of its component of `spans`: the earliest place
    // of the chunks it was gathered with), per span its chunks, per declared chunk of every unit its place (`placeAt`
    // at the chunk's number in LinkedChunks, the step count where the LOD holds none), the pool of the spans' follow lists, and
    // the search's stack and stamps.
    struct ChunkSpans {
        Components spans;
        Vector<ChunkSpan> chunks;
        Vector<std::uint32_t> placeAt;
        Vector<std::uint32_t> followed;
        Vector<std::uint32_t> pending;
        Vector<std::uint32_t> visited;
        Vector<std::uint32_t> merged;
        std::uint32_t stamp;

        ChunkSpans(std::uint32_t numPlaces, MemoryResource* memRes) :
            spans{numPlaces, memRes},
            chunks{memRes},
            placeAt{memRes},
            followed{memRes},
            pending{memRes},
            visited{memRes},
            merged{memRes},
            stamp{} {
        }

        ConstArrayView<std::uint32_t> followedBy(std::uint32_t span) const {
            return ConstArrayView<std::uint32_t>{followed.data() + chunks[span].followedFirst,
                                                 static_cast<std::size_t>(chunks[span].followedEnd - chunks[span].followedFirst)};
        }
    };

    // Whether span `from` follows span `target` through other spans. A chunk that follows a chunk of its own unit
    // directly, as it does its Prepare chunk, has no step between the two. Every span on the way is searched, one
    // that ends ahead of the target's first place too: joined with a later chunk, a span it follows may follow the
    // target.
    static bool follows(std::uint32_t from, std::uint32_t target, ChunkSpans* gathered) {
        ++gathered->stamp;
        gathered->pending.clear();
        gathered->pending.push_back(from);
        while (!gathered->pending.empty()) {
            const std::uint32_t span = gathered->pending.back();
            gathered->pending.pop_back();
            for (const std::uint32_t place : gathered->followedBy(span)) {
                const std::uint32_t followed = gathered->spans.rootOf(place);
                if (followed == target) {
                    if (span != from) {
                        return true;
                    }
                    continue;
                }
                if ((followed != from) && (gathered->visited[followed] != gathered->stamp)) {
                    gathered->visited[followed] = gathered->stamp;
                    gathered->pending.push_back(followed);
                }
            }
        }
        return false;
    }

    // Span `behind` joins span `before`, whose chunks end where its own begin, unless either follows the other
    // through other spans: then a step has to run between them.
    static bool joinSpans(std::uint32_t before, std::uint32_t behind, ChunkSpans* gathered) {
        if (follows(behind, before, gathered) || follows(before, behind, gathered)) {
            return false;
        }
        const std::uint32_t kept = std::min(before, behind);
        gathered->merged.clear();
        ++gathered->stamp;
        for (const std::uint32_t span : {before, behind}) {
            for (const std::uint32_t place : gathered->followedBy(span)) {
                const std::uint32_t one = gathered->spans.rootOf(place);
                if ((one != before) && (one != behind) && (gathered->visited[one] != gathered->stamp)) {
                    gathered->visited[one] = gathered->stamp;
                    gathered->merged.push_back(one);
                }
            }
        }
        gathered->chunks[kept].chunk = gathered->chunks[before].chunk;
        gathered->chunks[kept].chunkEnd = gathered->chunks[behind].chunkEnd;
        // Appended once no view of the pool is held; the two spans' former lists stay in it unread.
        gathered->chunks[kept].followedFirst = static_cast<std::uint32_t>(gathered->followed.size());
        gathered->followed.insert(gathered->followed.end(), gathered->merged.begin(), gathered->merged.end());
        gathered->chunks[kept].followedEnd = static_cast<std::uint32_t>(gathered->followed.size());
        gathered->spans.unite(before, behind);
        return true;
    }

    // `order` holds the candidates in a dependency order, `position` each one's place in it. A chunk joins the span
    // of its unit that ends at the chunk before it and the span that begins at the chunk behind it, unless a step
    // has to run between them; the spans then stand in dependency order, the span of the earliest place first where
    // several are free, each span's chunks ascending: the same order where nothing joined.
    static void gatherSpans(const LinkedChunks& linkedChunks,
                            const Vector<Candidate>& candidates,
                            const StepLists<std::uint32_t>& before,
                            Vector<std::uint32_t>* order,
                            Vector<std::uint32_t>* position) {
        const Vector<PublishedUnit>& units = *linkedChunks.units;
        MemoryResource* memRes = linkedChunks.chunkBase.get_allocator().getMemoryResource();
        const auto numCandidates = static_cast<std::uint32_t>(order->size());
        ChunkSpans gathered{numCandidates, memRes};
        gathered.placeAt.assign(linkedChunks.chunkBase.back(), numCandidates);
        gathered.chunks.reserve(numCandidates);
        for (std::uint32_t place = 0u; place < numCandidates; ++place) {
            const std::uint32_t candidate = (*order)[place];
            const auto followedFirst = static_cast<std::uint32_t>(gathered.followed.size());
            for (const std::uint32_t earlier : before.of(candidate)) {
                gathered.followed.push_back((*position)[earlier]);
            }
            const std::uint32_t chunk = candidates[candidate].chunk;
            gathered.chunks.push_back(
                ChunkSpan{chunk, chunk + 1u, followedFirst, static_cast<std::uint32_t>(gathered.followed.size())});
        }
        gathered.visited.assign(numCandidates, 0u);
        std::uint32_t steps = numCandidates;
        for (std::uint32_t place = 0u; place < numCandidates; ++place) {
            const Candidate& candidate = candidates[(*order)[place]];
            const std::size_t unitChunks = units[candidate.unitIndex].ports->chunks.size();
            std::uint32_t* placeAt = gathered.placeAt.data() + (candidate.linked - candidate.chunk);
            placeAt[candidate.chunk] = place;
            std::uint32_t span = place;
            if ((candidate.chunk != 0u) && (placeAt[candidate.chunk - 1u] != numCandidates)) {
                const std::uint32_t ahead = gathered.spans.rootOf(placeAt[candidate.chunk - 1u]);
                if (joinSpans(ahead, span, &gathered)) {
                    span = std::min(ahead, span);
                    --steps;
                }
            }
            if ((candidate.chunk + 1ul != unitChunks) && (placeAt[candidate.chunk + 1u] != numCandidates)) {
                const std::uint32_t behind = gathered.spans.rootOf(placeAt[candidate.chunk + 1u]);
                if (joinSpans(span, behind, &gathered)) {
                    --steps;
                }
            }
        }
        if (steps == numCandidates) {
            return;
        }
        // Per span the spans it follows, each once, the count of them not yet placed, and the spans following it.
        Vector<std::uint32_t> followedFirst{numCandidates + 1ul, 0u, memRes};
        Vector<std::uint32_t> followed{memRes};
        Vector<std::uint32_t> waiting{numCandidates, 0u, memRes};
        Vector<std::uint32_t> followersFirst{numCandidates + 1ul, 0u, memRes};
        for (std::uint32_t span = 0u; span < numCandidates; ++span) {
            followedFirst[span] = static_cast<std::uint32_t>(followed.size());
            if (gathered.spans.rootOf(span) != span) {
                continue;
            }
            ++gathered.stamp;
            for (const std::uint32_t place : gathered.followedBy(span)) {
                const std::uint32_t one = gathered.spans.rootOf(place);
                if ((one != span) && (gathered.visited[one] != gathered.stamp)) {
                    gathered.visited[one] = gathered.stamp;
                    followed.push_back(one);
                    ++followersFirst[one + 1ul];
                }
            }
            waiting[span] = static_cast<std::uint32_t>(followed.size()) - followedFirst[span];
        }
        followedFirst[numCandidates] = static_cast<std::uint32_t>(followed.size());
        for (std::uint32_t span = 0u; span < numCandidates; ++span) {
            followersFirst[span + 1ul] += followersFirst[span];
        }
        Vector<std::uint32_t> followers{followed.size(), 0u, memRes};
        Vector<std::uint32_t> filled{followersFirst.begin(), followersFirst.end() - 1, memRes};
        for (std::uint32_t span = 0u; span < numCandidates; ++span) {
            for (std::uint32_t f = followedFirst[span]; f < followedFirst[span + 1ul]; ++f) {
                followers[filled[followed[f]]++] = span;
            }
        }
        // The free spans, the earliest place's at the front.
        Vector<std::uint32_t> free{memRes};
        const auto later = [](std::uint32_t a, std::uint32_t b) { return a > b; };
        for (std::uint32_t span = 0u; span < numCandidates; ++span) {
            if ((gathered.spans.rootOf(span) == span) && (waiting[span] == 0u)) {
                free.push_back(span);
            }
        }
        std::make_heap(free.begin(), free.end(), later);
        Vector<std::uint32_t> gatheredOrder{memRes};
        gatheredOrder.reserve(numCandidates);
        while (!free.empty()) {
            std::pop_heap(free.begin(), free.end(), later);
            const std::uint32_t span = free.back();
            free.pop_back();
            const ChunkSpan& chunks = gathered.chunks[span];
            const Candidate& spanFirst = candidates[(*order)[span]];
            const std::uint32_t* placeAt = gathered.placeAt.data() + (spanFirst.linked - spanFirst.chunk);
            for (std::uint32_t chunk = chunks.chunk; chunk < chunks.chunkEnd; ++chunk) {
                gatheredOrder.push_back((*order)[placeAt[chunk]]);
            }
            for (std::uint32_t f = followersFirst[span]; f < followersFirst[span + 1ul]; ++f) {
                if (--waiting[followers[f]] == 0u) {
                    free.push_back(followers[f]);
                    std::push_heap(free.begin(), free.end(), later);
                }
            }
        }
        // Every span was placed: no join left a span following itself.
        assert(gatheredOrder.size() == numCandidates);
        order->swap(gatheredOrder);
        for (std::uint32_t place = 0u; place < numCandidates; ++place) {
            (*position)[(*order)[place]] = place;
        }
    }

    // The source LOD of `published`'s fragment at the rig's LOD `lod` where its chunks may run at it, UINT32_MAX otherwise: a
    // chunk configured over its set's span runs at no LOD of a gap.
    std::uint32_t activeSourceLOD(const EvaluationPlan::Impl& built, const PublishedUnit& published, std::uint32_t lod) const {
        const std::uint32_t own = sourceLODOf(built.fragments[published.fragmentIndex], lod);
        const ChunkSets held = setsOf(published.fragmentIndex);
        if ((own == UINT32_MAX) || !held.setAt(published.compilation.unitId).activeAt(own) || !runsIn(built, published, held)) {
            return UINT32_MAX;
        }
        return own;
    }

    // What `orderSteps` reads of each chunk that is a candidate at a LOD `orders` marks; a refusal hands the unit it names
    // out through `refusedUnit`.
    LinkedChunks linkedChunksOf(const EvaluationPlan::Impl& built,
                                const Vector<std::uint8_t>& orders,
                                std::uint32_t* refusedUnit) const {
        const Vector<PublishedUnit>& units = built.units;
        LinkedChunks found{&units, built.memRes};
        found.chunkBase.resize(units.size() + 1ul);
        std::uint32_t numChunks = 0u;
        for (std::size_t u = 0ul; u < units.size(); ++u) {
            found.chunkBase[u] = numChunks;
            numChunks += static_cast<std::uint32_t>(units[u].ports->chunks.size());
        }
        found.chunkBase[units.size()] = numChunks;
        found.spaces.assign(numChunks, 0u);
        for (std::uint32_t lod = 0u; lod < orders.size(); ++lod) {
            for (std::size_t u = 0ul; (orders[lod] != 0u) && (u < units.size()); ++u) {
                const std::uint32_t own = activeSourceLOD(built, units[u], lod);
                for (std::uint32_t c = 0u; (own != UINT32_MAX) && (c < units[u].ports->chunks.size()); ++c) {
                    const dna3::LODRange active = units[u].ports->chunks[c].lods();
                    if ((own < active.first) || (own > active.last) || (found.spaces[found.chunkBase[u] + c] != 0u)) {
                        continue;
                    }
                    std::uint32_t declared = 0u;
                    for (const PortLists lists : {units[u].ports->readLists(c), units[u].ports->writeLists(c)}) {
                        for (std::size_t l = 0ul; l < lists.length(); ++l) {
                            declared |= 1u << spaceIndex(lists[l].addressSpace);
                        }
                    }
                    found.spaces[found.chunkBase[u] + c] = declared;
                }
            }
        }
        found.spacesFirst.resize(std::size_t{numChunks} + 1ul);
        // Per space the length its writes reach: no slot at or past it has a writer.
        std::size_t writtenLengths[kNumAddressSpaces] = {};
        std::size_t numCopied = 0ul;
        for (std::size_t u = 0ul; u < units.size(); ++u) {
            for (std::uint32_t chunk = found.chunkBase[u]; chunk < found.chunkBase[u + 1ul]; ++chunk) {
                for (std::uint32_t declared = found.spaces[chunk]; declared != 0u; declared &= declared - 1u) {
                    const std::size_t s = lowestBit(declared);
                    const SlotList writes = units[u].ports->writes(chunk - found.chunkBase[u], s);
                    const Slot* const table = writes.table();
                    // A span's slots ascend and are distinct.
                    if ((table != nullptr) && (std::adjacent_find(table, table + writes.length(), std::greater_equal<Slot>{}) !=
                                               table + writes.length())) {
                        found.spaces[chunk] |= 1u << (s + LinkedChunks::kCopiedShift);
                        numCopied += writes.length();
                    } else if (writes.length() != 0ul) {
                        writtenLengths[s] = std::max(writtenLengths[s], std::size_t{writes[writes.length() - 1ul]} + 1u);
                    }
                }
            }
        }
        Vector<Slot>& sortedWrites = found.writes;
        sortedWrites.reserve(numCopied);
        for (std::size_t u = 0ul; u < units.size(); ++u) {
            for (std::uint32_t chunk = found.chunkBase[u]; chunk < found.chunkBase[u + 1ul]; ++chunk) {
                found.spacesFirst[chunk] = static_cast<std::uint32_t>(found.entries.size());
                for (std::uint32_t declared = found.spaces[chunk] & LinkedChunks::kDeclaredMask; declared != 0u;
                     declared &= declared - 1u) {
                    const std::size_t s = lowestBit(declared);
                    if ((found.spaces[chunk] & (1u << (s + LinkedChunks::kCopiedShift))) != 0u) {
                        const SlotList writes = units[u].ports->writes(chunk - found.chunkBase[u], s);
                        const std::size_t first = sortedWrites.size();
                        sortedWrites.insert(sortedWrites.end(), writes.table(), writes.table() + writes.length());
                        const auto sorted = sortedWrites.begin() + static_cast<std::ptrdiff_t>(first);
                        std::sort(sorted, sortedWrites.end());
                        sortedWrites.erase(std::unique(sorted, sortedWrites.end()), sortedWrites.end());
                        writtenLengths[s] = std::max(writtenLengths[s], std::size_t{sortedWrites.back()} + 1u);
                    }
                    found.entries.push_back(LinkedChunks::Entry{static_cast<std::uint32_t>(sortedWrites.size()), 0u});
                }
            }
        }
        found.spacesFirst[numChunks] = static_cast<std::uint32_t>(found.entries.size());
        found.writersFirst.push_back(0u);
        Vector<std::uint8_t> listed{numChunks, std::uint8_t{0u}, built.memRes};
        Vector<std::uint32_t>& writers = found.writers;
        StepLists<std::uint32_t> slotWriters{0u, built.memRes};
        Vector<std::uint32_t> sharedSlots{built.memRes};
        // The refusal of two units writing one slot of a space that does not compose, at the lowest LOD it is met: the
        // link of a rig it refuses lists no more writers.
        CoWritten coWritten{UINT32_MAX, Status::Ok, kNoUnit};
        for (std::size_t s = 0ul; s < kNumAddressSpaces; ++s) {
            const std::size_t written = writtenLengths[s];
            // A space no chunk writes has no spans: orderSteps orders none of its reads.
            if (written == 0ul) {
                continue;
            }
            sharedSlots.clear();
            slotWriters.invert(written, SpaceWrites<LinkedWriters>{found, LinkedWriters{found}, s}, &sharedSlots);
            const bool composing = composes(static_cast<AddressSpace>(s));
            // Siblings writing one slot of a composing space run in chunk order (`orderSteps`).
            const std::uint32_t sibling = composing ? kNoUnit : siblingWritten(built, orders, found, slotWriters, sharedSlots);
            if (sibling != kNoUnit) {
                *refusedUnit = sibling;
                found.status = Result{Status::ModuleRefused, built.units[sibling].compilation.unitType};
                return found;
            }
            if (!composing) {
                const CoWritten met = coWrittenOf(built, orders, found, slotWriters, sharedSlots, coWritten.lod);
                coWritten = (met.lod < coWritten.lod) ? met : coWritten;
            }
            if (coWritten.lod != UINT32_MAX) {
                continue;
            }
            for (std::size_t u = 0ul; u < units.size(); ++u) {
                for (std::uint32_t chunk = found.chunkBase[u]; chunk < found.chunkBase[u + 1ul]; ++chunk) {
                    const std::uint32_t c = chunk - found.chunkBase[u];
                    if ((found.spaces[chunk] & (1u << s)) == 0u) {
                        continue;
                    }
                    found.entries[found.entryOf(chunk, s)].spansFirst =
                        static_cast<std::uint32_t>(found.writersFirst.size() - 1ul);
                    const SlotList reads = units[u].ports->reads(c, s);
                    if (reads.length() == 0ul) {
                        continue;
                    }
                    const ConstArrayView<StatedAfter> statedReads =
                        composing ? units[u].ports->readsAfterOf(c) : ConstArrayView<StatedAfter>{};
                    std::size_t read = 0ul;
                    for (std::size_t range = 0ul; range <= statedReads.size(); ++range) {
                        const ReadSpan span = readSpanOf(reads.length(), statedReads, range, read);
                        const std::size_t spanFirst = writers.size();
                        visitSlots(reads, read, span.ahead, [&writers, &slotWriters, &listed, written, chunk](Slot slot) {
                            if (slot >= written) {
                                return true;
                            }
                            for (const std::uint32_t writer : slotWriters.of(slot)) {
                                if ((writer != chunk) && (listed[writer] == 0u)) {
                                    listed[writer] = 1u;
                                    writers.push_back(writer);
                                }
                            }
                            return true;
                        });
                        for (std::size_t w = spanFirst; w < writers.size(); ++w) {
                            listed[writers[w]] = 0u;
                        }
                        found.writersFirst.push_back(static_cast<std::uint32_t>(writers.size()));
                        read = span.last;
                    }
                }
            }
        }
        found.status = coWritten.status;
        if (!coWritten.status) {
            *refusedUnit = coWritten.unitIndex;
        }
        return found;
    }

    // The refusal two units writing one slot answer, the LOD it is met at and the index of the unit it names.
    struct CoWritten {
        std::uint32_t lod;
        Result status;
        std::uint32_t unitIndex;
    };

    // Of two writers of one slot of `built`, `first` ahead of `second`, the one SlotWrittenByModule names: the one whose
    // removal from a plan amended over the rig's units, or, at a create, whose module's turn to Source cures the refusal.
    static Candidate namedWriter(const EvaluationPlan::Impl& built, const Candidate& first, const Candidate& second) {
        const bool firstAmended = (first.unitIndex >= built.kept.size());
        if (firstAmended != (second.unitIndex >= built.kept.size())) {
            return firstAmended ? first : second;
        }
        const bool firstRestored = (built.units[first.unitIndex].representation == UnitRepresentation::Compiled);
        const bool secondRestored = (built.units[second.unitIndex].representation == UnitRepresentation::Compiled);
        return (firstRestored && !secondRestored) ? first : second;
    }

    // The SlotWrittenByModule two units writing one slot of a space that does not compose answer, for the slots
    // `sharedSlots` holds: at the lowest LOD `orders` marks below `below` where two of a slot's writers `slotWriters` lists
    // are candidates, at the slot whose writer second in that LOD's order of candidates is the first such writer in that
    // order, naming the unit `namedWriter` takes of that slot's first two writers. Writes in siblings siblingWritten
    // refused first.
    CoWritten coWrittenOf(const EvaluationPlan::Impl& built,
                          const Vector<std::uint8_t>& orders,
                          const LinkedChunks& found,
                          const StepLists<std::uint32_t>& slotWriters,
                          const Vector<std::uint32_t>& sharedSlots,
                          std::uint32_t below) const {
        const Vector<PublishedUnit>& units = built.units;
        for (std::uint32_t lod = 0u; (lod < orders.size()) && (lod < below); ++lod) {
            if (orders[lod] == 0u) {
                continue;
            }
            bool met = false;
            Candidate meeting{};
            Candidate named{};
            for (const std::uint32_t slot : sharedSlots) {
                std::size_t numActive = 0ul;
                Candidate first{};
                Candidate second{};
                for (const std::uint32_t writer : slotWriters.of(slot)) {
                    const Candidate candidate = found.candidateOf(writer);
                    const std::uint32_t own = activeSourceLOD(built, units[candidate.unitIndex], lod);
                    const dna3::LODRange active = units[candidate.unitIndex].ports->chunks[candidate.chunk].lods();
                    if ((own == UINT32_MAX) || (own < active.first) || (own > active.last)) {
                        continue;
                    }
                    if ((numActive == 0ul) || candidateAhead(units, candidate, first)) {
                        second = first;
                        first = candidate;
                    } else if ((numActive == 1ul) || candidateAhead(units, candidate, second)) {
                        second = candidate;
                    }
                    ++numActive;
                }
                if ((numActive > 1ul) && (!met || candidateAhead(units, second, meeting))) {
                    meeting = second;
                    named = namedWriter(built, first, second);
                    met = true;
                }
            }
            if (met) {
                return CoWritten{lod,
                                 Result{Status::SlotWrittenByModule, units[named.unitIndex].compilation.unitType},
                                 named.unitIndex};
            }
        }
        return CoWritten{UINT32_MAX, Status::Ok, kNoUnit};
    }

    // The index of the unit two of whose chunks `slotWriters` lists on one slot, where a LOD `orders` marks has both as
    // candidates, which the link refuses as ModuleRefused; kNoUnit where none does. Found while the plan is linked, ahead
    // of every LOD's ordering: a rig that also carries a refusal an ordering meets is refused naming the unit that writes in
    // siblings. `slotWriters` lists each slot's writers in descending order, a unit's chunks consecutive; `sharedSlots`
    // holds, ascending, every slot it lists two or more writers on, the only slots a sibling write can stand on.
    std::uint32_t siblingWritten(const EvaluationPlan::Impl& built,
                                 const Vector<std::uint8_t>& orders,
                                 const LinkedChunks& found,
                                 const StepLists<std::uint32_t>& slotWriters,
                                 const Vector<std::uint32_t>& sharedSlots) const {
        for (const std::uint32_t slot : sharedSlots) {
            const ConstArrayView<std::uint32_t> writers = slotWriters.of(slot);
            for (std::size_t w = 1ul; w < writers.size();) {
                const std::size_t u = found.candidateOf(writers[w - 1ul]).unitIndex;
                std::size_t end = w;
                while ((end < writers.size()) && (writers[end] >= found.chunkBase[u])) {
                    ++end;
                }
                const ConstArrayView<std::uint32_t> siblings{writers.data() + (w - 1ul), end - (w - 1ul)};
                if ((siblings.size() > 1ul) && sharedByLOD(built, orders, u, found.chunkBase[u], siblings)) {
                    return static_cast<std::uint32_t>(u);
                }
                w = end + 1ul;
            }
        }
        return kNoUnit;
    }

    // Whether a LOD `orders` marks has two of `siblings`, chunks of the unit `u` numbered from `chunkBase`, as candidates.
    bool sharedByLOD(const EvaluationPlan::Impl& built,
                     const Vector<std::uint8_t>& orders,
                     std::size_t u,
                     std::uint32_t chunkBase,
                     ConstArrayView<std::uint32_t> siblings) const {
        const PublishedUnit& unit = built.units[u];
        for (std::uint32_t lod = 0u; lod < orders.size(); ++lod) {
            const std::uint32_t own = (orders[lod] != 0u) ? activeSourceLOD(built, unit, lod) : UINT32_MAX;
            std::size_t active = 0ul;
            for (std::size_t i = 0ul; (own != UINT32_MAX) && (i < siblings.size()) && (active < 2ul); ++i) {
                const dna3::LODRange lods = unit.ports->chunks[siblings[i] - chunkBase].lods();
                active += ((lods.first <= own) && (own <= lods.last)) ? 1ul : 0ul;
            }
            if (active == 2ul) {
                return true;
            }
        }
        return false;
    }

    // Order: a step follows the writers its reads follow and precedes those past the stage a read's
    // `after` names, and the co-writers of a slot run in an order no read changes: a chunk after the co-writers
    // its writes name, two of one unit in chunk order, any other two in the data order (`chunkAhead` between two units of one
    // fragment) - never by table order or the order units arrived in. Records no order relates list in table order, then the
    // unit's asset, fragment and unit id, then chunk, an order of the listing no value depends on: a record per declared chunk,
    // each a step, a unit's gathered directly behind one another where no order forbids it (`gatherSpans`), and a record more
    // per dispatch again of a Prepare chunk placed apart from the writers of its reads (`placeAroundPrepares`). Dependencies are
    // the records a record follows, so threaded dispatch accumulates in plan order; of the steps reading one slot ahead of every
    // writer of it the first in plan order clears it and the others follow that one. A chunk reading a later sibling's write
    // refuses its unit (ModuleRefused); its chunks active at no LOD in common never share a plan and may write the same
    // slots. A refusal naming a unit, a PortCycle for a read no stated order places among them, writes its index to
    // `ordering`'s `refusedUnit`; a PortCycle over a cycle of the steps names none, and names in its `cycleChunks` its
    // Compute chunks on a cycle no split opens. `ordering` is not null, its records, clears and dependencies empty.
    // `linkedChunks` holds what linkedChunksOf found for a set of LODs holding `ordering`'s `lod`.
    Result orderSteps(const EvaluationPlan::Impl& built, const LinkedChunks& linkedChunks, StepOrdering* ordering) const {
        const std::uint32_t lod = ordering->lod;
        Vector<PlanStep>* const records = &ordering->records;
        Vector<ClearRange>* const clears = &ordering->clears;
        Vector<PlanIndex>* const dependencies = &ordering->dependencies;
        const Vector<PublishedUnit>& units = built.units;
        Vector<Candidate> candidates{built.memRes};
        candidates.reserve(linkedChunks.chunkBase.back());
        // A written slot is below its space's length, so the length its writes reach is a Slot.
        Slot writtenLengths[kNumAddressSpaces] = {};
        std::size_t numWrites[kNumAddressSpaces] = {};
        for (std::size_t u = 0ul; u < units.size(); ++u) {
            const PublishedUnit& published = units[u];
            const std::uint32_t own = activeSourceLOD(built, published, lod);
            if (own == UINT32_MAX) {
                continue;
            }
            for (std::size_t c = 0ul; c < published.ports->chunks.size(); ++c) {
                const dna3::LODRange active = published.ports->chunks[c].lods();
                if ((own < active.first) || (own > active.last)) {
                    continue;
                }
                if (c > kPlanCeiling) {
                    return Result{Status::PlanCeilingExceeded, lod};
                }
                const Candidate candidate{static_cast<std::uint32_t>(u),
                                          static_cast<std::uint32_t>(c),
                                          linkedChunks.chunkBase[u] + static_cast<std::uint32_t>(c)};
                for (std::uint32_t declared = linkedChunks.spaces[candidate.linked] & LinkedChunks::kDeclaredMask; declared != 0u;
                     declared &= declared - 1u) {
                    const std::size_t s = lowestBit(declared);
                    const SlotList written = linkedChunks.writesOf(candidate, s);
                    if (written.length() != 0ul) {
                        numWrites[s] += written.length();
                        writtenLengths[s] = std::max(writtenLengths[s], static_cast<Slot>(written[written.length() - 1ul] + 1u));
                    }
                }
                candidates.push_back(candidate);
            }
        }
        std::sort(candidates.begin(), candidates.end(), [&units](const Candidate& a, const Candidate& b) {
            return candidateAhead(units, a, b);
        });
        if ((candidates.size() > kPlanCeiling) || (units.size() > kPlanCeiling)) {
            return Result{Status::PlanCeilingExceeded, lod};
        }
        static_assert(kPlanCeiling <= UnitStates::kNoIndex, "a held unit state's index is below kNoIndex");
        const std::uint32_t numCandidates = static_cast<std::uint32_t>(candidates.size());
        // Per chunk of the link its candidate, `numCandidates` where it is none at this LOD.
        Vector<std::uint32_t> candidateOf{linkedChunks.chunkBase.back(), numCandidates, built.memRes};
        for (std::uint32_t i = 0u; i < numCandidates; ++i) {
            candidateOf[candidates[i].linked] = i;
        }
        // Per step the steps it follows: the writers of what it reads, the readers its writes follow, then
        // the co-writers ahead of it.
        StepLists<std::uint32_t> before{numCandidates, built.memRes};
        StepLists<std::uint32_t> coWriters{numCandidates, built.memRes};
        // Per step: the co-writers its writes of a shared slot name through `after`.
        StepLists<std::uint32_t> named{numCandidates, built.memRes};
        // Per step: the slots it reads ahead of every writer of them, which it finds cleared to the neutral.
        StepLists<Slot> neutralReads{numCandidates, built.memRes};
        // Per step: its co-writers in the fragment holding a shared slot's object, where the step is in another.
        StepLists<std::uint32_t> ownFragment{numCandidates, built.memRes};
        Vector<std::uint8_t> marked{numCandidates, std::uint8_t{0u}, built.memRes};
        const auto inFragmentOf = [](const SlotBase& table, const PublishedUnit& unit) {
            return FragmentKey{unit.compilation.assetId, unit.compilation.fragmentId} == table.fragment;
        };
        // Per slot of one space its writers, newest first.
        StepLists<std::uint16_t> writers{0u, built.memRes};
        // Both held once at the largest space's: the lists never regrow, so no old block stands beside its grown one at
        // the plan's high-water mark.
        std::size_t maxNumWrites = 0ul;
        std::size_t maxNumSlots = 0ul;
        for (std::size_t s = 0ul; s < kNumAddressSpaces; ++s) {
            maxNumWrites = std::max(maxNumWrites, numWrites[s]);
            maxNumSlots = std::max(maxNumSlots, static_cast<std::size_t>(writtenLengths[s]));
        }
        writers.values.reserve(maxNumWrites);
        writers.first.reserve(maxNumSlots + 1ul);
        // Paired over every published unit where some step reads with `after`: a unit of no step of the
        // LOD still tells where its type stands.
        Stages stages{built.memRes};
        bool staged = false;
        for (std::uint32_t i = 0u; i < numCandidates; ++i) {
            staged = staged || (units[candidates[i].unitIndex].ports->chunks[candidates[i].chunk].numReadsAfter != 0u);
        }
        for (std::size_t u = 0ul; staged && (u < units.size()); ++u) {
            for (const StatedAfter& stated : units[u].ports->writesAfter) {
                stages.pair(units[u].compilation.unitType, stated.after);
            }
        }
        for (std::size_t s = 0ul; s < kNumAddressSpaces; ++s) {
            // A space no candidate writes orders nothing: no read of it has a writer, and a span's writer that is a
            // candidate writes the space.
            if (writtenLengths[s] == 0u) {
                continue;
            }
            const bool composing = composes(static_cast<AddressSpace>(s));
            writers.invert(writtenLengths[s], SpaceWrites<CandidateWriters>{linkedChunks, CandidateWriters{candidates}, s});
            // A space that does not compose takes one writer a slot: two writers of one at the LOD refused the link.
            bool shared = false;
            for (std::uint32_t i = 0u; (i < numCandidates) && !shared; ++i) {
                for (const Slot slot : linkedChunks.writesOf(candidates[i], s)) {
                    shared = shared || (writers.of(slot).size() > 1ul);
                }
            }
            assert(composing || !shared);
            for (std::uint32_t i = 0u; i < numCandidates; ++i) {
                if ((linkedChunks.spaces[candidates[i].linked] & (1u << s)) == 0u) {
                    continue;
                }
                const PublishedUnit& published = units[candidates[i].unitIndex];
                const SlotList reads = published.ports->reads(candidates[i].chunk, s);
                const ConstArrayView<StatedAfter> statedReads =
                    composing ? published.ports->readsAfterOf(candidates[i].chunk) : ConstArrayView<StatedAfter>{};
                const ConstArrayView<StatedAfter> statedWrites = published.ports->writesAfterOf(candidates[i].chunk);
                const SlotList declaredWrites = published.ports->writes(candidates[i].chunk, s);
                const std::uint32_t chunk = candidates[i].linked;
                // The reads ahead of each stated range, and past the last, follow every writer of their slot at the LOD,
                // the step's unit writing none; the range's own read it at the stage it names.
                std::size_t read = 0ul;
                for (std::size_t range = 0ul; range <= statedReads.size(); ++range) {
                    const ReadSpan span = readSpanOf(reads.length(), statedReads, range, read);
                    const ConstArrayView<std::uint32_t> spanWriters =
                        (reads.length() != 0ul) ? linkedChunks.writersOf(chunk, s, range) : ConstArrayView<std::uint32_t>{};
                    for (const std::uint32_t linked : spanWriters) {
                        const std::uint32_t writer = candidateOf[linked];
                        if (writer == numCandidates) {
                            continue;
                        }
                        // A unit's chunks are consecutive candidates, ascending: a later sibling's write is refused.
                        if ((candidates[writer].unitIndex == candidates[i].unitIndex) && (writer > i)) {
                            ordering->refusedUnit = candidates[i].unitIndex;
                            return Result{Status::ModuleRefused, published.compilation.unitType};
                        }
                        if (marked[writer] == 0u) {
                            marked[writer] = 1u;
                            before.push(i, writer);
                        }
                    }
                    if (span.ahead < span.last) {
                        stages.stageOf(statedReads[range].after);
                    }
                    for (read = span.ahead; read < span.last; ++read) {
                        const Slot slot = reads[read];
                        if (slot >= writtenLengths[s]) {
                            continue;
                        }
                        bool follows = false;
                        bool precedes = false;
                        for (const std::uint32_t writer : writers.of(slot)) {
                            const bool sibling = (candidates[writer].unitIndex == candidates[i].unitIndex);
                            if (sibling && (writer > i)) {
                                ordering->refusedUnit = candidates[i].unitIndex;
                                return Result{Status::ModuleRefused, published.compilation.unitType};
                            }
                            if (writer == i) {
                                continue;
                            }
                            // An earlier sibling's write is read as it left it, whatever stage the read names.
                            if (sibling || (stages.decided &&
                                            Stages::holds(stages.at, units[candidates[writer].unitIndex].compilation.unitType))) {
                                follows = true;
                                if (marked[writer] == 0u) {
                                    marked[writer] = 1u;
                                    before.push(i, writer);
                                }
                            } else if (stages.decided &&
                                       Stages::holds(stages.past, units[candidates[writer].unitIndex].compilation.unitType)) {
                                precedes = true;
                                // Every entry this pass adds to another step's list is `i`, so the last one tells.
                                if (!before.endsWith(writer, i)) {
                                    before.push(writer, i);
                                }
                            } else {
                                ordering->refusedUnit = candidates[i].unitIndex;
                                return Result{Status::PortCycle, published.compilation.unitType};
                            }
                        }
                        if (precedes && !follows) {
                            neutralReads.push(i, slot);
                        }
                    }
                }
                before.visit(i, [&marked](std::uint32_t listed) { marked[listed] = 0u; });
                for (std::size_t w = 0ul; composing && (w < statedWrites.size()); ++w) {
                    const StatedAfter& stated = statedWrites[w];
                    for (std::uint32_t d = stated.first; d < stated.last; ++d) {
                        for (const std::uint32_t writer : writers.of(declaredWrites[d])) {
                            if ((marked[writer] == 0u) && (candidates[writer].unitIndex != candidates[i].unitIndex) &&
                                stated.after.names(units[candidates[writer].unitIndex].compilation.unitType)) {
                                marked[writer] = 1u;
                                named.push(i, writer);
                            }
                        }
                    }
                }
                named.visit(i, [&marked](std::uint32_t listed) { marked[listed] = 0u; });
            }
            // A step's co-writers, each listed once: the other units' writers of the slots it writes; one of
            // another fragment is listed once more where that fragment holds a slot's object and the step's
            // does not. A mark tells what a writer still takes: 1 that second listing, 2 and 3 nothing, the
            // writer listed twice or the step itself and the co-writers of its fragment.
            for (std::uint32_t i = 0u; shared && (i < numCandidates); ++i) {
                const PublishedUnit& published = units[candidates[i].unitIndex];
                // The slot's table, looked up only where a co-writer is of another fragment; a step's
                // writes are sorted, so the table holds for the slots that follow.
                const SlotBase* table = nullptr;
                marked[i] = 3u;
                for (const Slot slot : linkedChunks.writesOf(candidates[i], s)) {
                    const ConstArrayView<std::uint16_t> slotWriters = writers.of(slot);
                    if (slotWriters.size() == 1ul) {
                        continue;
                    }
                    for (const std::uint32_t writer : slotWriters) {
                        if (marked[writer] == 0u) {
                            const bool apart = units[candidates[writer].unitIndex].fragmentIndex != published.fragmentIndex;
                            marked[writer] = apart ? std::uint8_t{1u} : std::uint8_t{3u};
                            coWriters.push(i, writer);
                        }
                        if (marked[writer] != 1u) {
                            continue;
                        }
                        if ((table == nullptr) || (slot < table->base) || (slot - table->base >= table->length)) {
                            table = nullptr;
                            for (const SlotBase& base : tables.bases) {
                                if ((spaceIndex(base.space) == s) && (slot >= base.base) && (slot - base.base < base.length)) {
                                    table = &base;
                                }
                            }
                        }
                        if ((table != nullptr) && inFragmentOf(*table, units[candidates[writer].unitIndex]) &&
                            !inFragmentOf(*table, published)) {
                            marked[writer] = 2u;
                            ownFragment.push(i, writer);
                        }
                    }
                }
                marked[i] = 0u;
                coWriters.visit(i, [&marked](std::uint32_t listed) { marked[listed] = 0u; });
            }
        }
        // Past the spaces no slot's writers are read: they are released before the orders below are built.
        writers.values = Vector<std::uint16_t>{built.memRes};
        writers.first = Vector<std::uint32_t>{built.memRes};
        ownFragment.compact();
        ownFragment.distinct();
        named.compact();
        named.distinct();
        coWriters.compact();
        neutralReads.compact();
        const auto standsAfter = [&named](std::uint32_t a, std::uint32_t b) {
            const ConstArrayView<std::uint32_t> listed = named.of(a);
            return std::binary_search(listed.begin(), listed.end(), b);
        };
        // Each candidate's unit, what the orders below read of it: a closure holding `candidates` would hold a type of
        // this file's anonymous namespace, which a unity build refuses (-Wsubobject-linkage).
        Vector<std::uint32_t> unitOf{built.memRes};
        unitOf.reserve(numCandidates);
        for (const Candidate& candidate : candidates) {
            unitOf.push_back(candidate.unitIndex);
        }
        // Two co-writers of one unit run in chunk order, their order as candidates; of two units the unit type tells them
        // apart where nothing ahead of it does.
        const auto dataOrder = [this, &units, &unitOf](std::uint32_t a, std::uint32_t b) {
            if (unitOf[a] == unitOf[b]) {
                return a < b;
            }
            const PublishedUnit& unitA = units[unitOf[a]];
            const PublishedUnit& unitB = units[unitOf[b]];
            if (unitA.compilation.assetId != unitB.compilation.assetId) {
                return unitA.compilation.assetId < unitB.compilation.assetId;
            }
            if (unitA.compilation.fragmentId != unitB.compilation.fragmentId) {
                return unitA.compilation.fragmentId < unitB.compilation.fragmentId;
            }
            if (unitA.compilation.unitId != unitB.compilation.unitId) {
                return chunkAhead(fragments[unitA.fragmentIndex], unitA.compilation.unitId, unitB.compilation.unitId);
            }
            return unitA.compilation.unitType < unitB.compilation.unitType;
        };
        // Whether co-writer `a` runs ahead of co-writer `b` before any contradiction is judged.
        const auto ahead = [&ownFragment, &standsAfter, &dataOrder](std::uint32_t a, std::uint32_t b) {
            const bool aAfter = standsAfter(a, b);
            const bool bAfter = standsAfter(b, a);
            if (aAfter != bAfter) {
                return bAfter;
            }
            const ConstArrayView<std::uint32_t> ownOfA = ownFragment.of(a);
            const ConstArrayView<std::uint32_t> ownOfB = ownFragment.of(b);
            const bool aOwn = std::binary_search(ownOfB.begin(), ownOfB.end(), a);
            const bool bOwn = std::binary_search(ownOfA.begin(), ownOfA.end(), b);
            return (aOwn != bOwn) ? aOwn : dataOrder(a, b);
        };
        Vector<std::uint32_t> reached{built.memRes};
        // Whether a chain of those orders leads from `from` to `to`.
        const auto leads = [&coWriters, &ahead, &marked, &reached](std::uint32_t from, std::uint32_t to) {
            bool found = false;
            std::size_t visited = 0ul;
            reached.assign(1ul, from);
            marked[from] = 1u;
            while (!found && (visited < reached.size())) {
                const std::uint32_t current = reached[visited++];
                for (const std::uint32_t next : coWriters.of(current)) {
                    if ((marked[next] == 0u) && ahead(current, next)) {
                        marked[next] = 1u;
                        reached.push_back(next);
                        found = found || (next == to);
                    }
                }
            }
            for (const std::uint32_t candidate : reached) {
                marked[candidate] = 0u;
            }
            return found;
        };
        // Per unit whether every chunk of it that writes declared a policy other than Compose and has no co-writer at the
        // LOD: the answer a chunk reading a slot it writes takes.
        Vector<std::uint8_t> unitStoresOutright{units.size(), std::uint8_t{1u}, built.memRes};
        std::uint32_t prepareStep = numCandidates;
        for (std::uint32_t i = 0u; i < numCandidates; ++i) {
            const ChunkPorts& declared = units[candidates[i].unitIndex].ports->chunks[candidates[i].chunk];
            if ((declared.writePorts != 0u) && ((coWriters.of(i).size() != 0ul) || (declared.store == StorePolicy::Compose))) {
                unitStoresOutright[candidates[i].unitIndex] = 0u;
            }
            // A unit's chunks are consecutive candidates, ascending: each follows the nearest Prepare chunk declared
            // ahead of it.
            if ((prepareStep != numCandidates) && (candidates[prepareStep].unitIndex == candidates[i].unitIndex)) {
                before.push(i, prepareStep);
            }
            if (declared.type == ChunkType::Prepare) {
                if (declared.writePorts != 0u) {
                    ordering->refusedUnit = candidates[i].unitIndex;
                    return Result{Status::ModuleRefused, units[candidates[i].unitIndex].compilation.unitType};
                }
                prepareStep = i;
            }
            for (const std::uint32_t coWriter : coWriters.of(i)) {
                if (standsAfter(i, coWriter)) {
                    before.push(i, coWriter);
                    continue;
                }
                if (standsAfter(coWriter, i)) {
                    continue;
                }
                // An own-fragment order against the rest of the data order holds only where no chain
                // of orders leads back.
                const bool first = ahead(coWriter, i);
                const std::uint32_t earlier = first ? coWriter : i;
                const std::uint32_t later = first ? i : coWriter;
                const bool contradicted = dataOrder(later, earlier) && leads(later, earlier);
                if (first != contradicted) {
                    before.push(i, coWriter);
                }
            }
        }
        before.compact();
        before.distinct();
        Vector<std::uint32_t> position{numCandidates, numCandidates, built.memRes};
        Vector<std::uint32_t> order{built.memRes};
        impl::placeCandidates(before, &order, &position);
        SplitPlacement placing{units,
                               linkedChunks,
                               &candidates,
                               &before,
                               &order,
                               &position,
                               StepLists<std::uint32_t>{0u, built.memRes},
                               Vector<std::uint8_t>{built.memRes}};
        if (order.size() < numCandidates) {
            const std::uint32_t blocked = impl::cycleMember(before, position, impl::lowestUnplaced(position));
            const Result cycle{Status::PortCycle, units[candidates[blocked].unitIndex].compilation.unitType};
            if (!impl::placeAroundPrepares(&placing, blocked)) {
                nameCycleChunks(placing, &ordering->cycleChunks);
                return cycle;
            }
        }
        gatherSpans(linkedChunks, candidates, before, &order, &position);
        if (!placing.split.empty()) {
            impl::spliceDispatches(&placing);
            coWriters.extend(candidates.size());
            neutralReads.extend(candidates.size());
            marked.resize(candidates.size(), std::uint8_t{0u});
            if (candidates.size() > kPlanCeiling) {
                return Result{Status::PlanCeilingExceeded, lod};
            }
        }
        const auto numPlaces = static_cast<std::uint32_t>(order.size());
        // Per slot two bits per space, up to the largest space's written length: the low one set while no clear of the
        // slot in that space is recorded (a slot cleared is one some step writes in its space), the one 16 above it
        // while no step placed so far writes it there.
        static_assert(kNumAddressSpaces <= 16ul, "a space's two bits of a slot's entry");
        Vector<std::uint32_t> slotMarks{maxNumSlots, ~std::uint32_t{0u}, built.memRes};
        // Per slot the step that cleared it for its read ahead of every writer, `numPlaces` where none did;
        // sized by the first such read.
        Vector<std::uint32_t> neutralSteps{built.memRes};
        fitToLength(records, numPlaces);
        // A chunk stores outright where it declared so and is, in plan order, the first writer at the LOD of every slot it
        // writes outside Intermediate: no step ahead of it writes one. Every later writer of a slot follows it. A chunk no
        // other unit's writes meet is the one writer of its slots: they need no mark. A chunk declaring a read of a slot it
        // writes is no first writer: it stores outright where its whole unit does (`unitStoresOutright`), and finds its
        // slots cleared otherwise. A chunk writing no slot answers yes. Read off the marks as `slotMarks` holds them.
        // Inlined: orderSteps names LinkedChunks, no type of this file alone, so gcc-11 left it out of line, 18,973
        // instructions a create of rig46113e (callgrind, AVX).
        const auto storesOutright =
            [&units, &coWriters, &unitStoresOutright, &slotMarks](const LinkedChunks& chunks,
                                                                  const Candidate& candidate,
                                                                  std::uint32_t i) RL5_FORCE_INLINE_LAMBDA {
                const PublishedUnit& published = units[candidate.unitIndex];
                const ChunkPorts& ports = published.ports->chunks[candidate.chunk];
                const bool coWritten = (coWriters.of(i).size() != 0ul);
                const bool unitStores = (unitStoresOutright[candidate.unitIndex] != 0u);
                bool exclusive = (ports.store != StorePolicy::Compose) || (ports.writePorts == 0u);
                bool readsItsWrites = false;
                for (std::size_t s = 0ul; exclusive && (coWritten || !unitStores) && (s < kNumAddressSpaces); ++s) {
                    const SlotList stepWrites = chunks.writesOf(candidate, s);
                    if ((static_cast<AddressSpace>(s) == AddressSpace::Intermediate) || (stepWrites.length() == 0ul)) {
                        continue;
                    }
                    for (std::size_t w = 0ul; coWritten && (w < stepWrites.length()); ++w) {
                        exclusive = exclusive && ((slotMarks[stepWrites[w]] & (1u << (s + 16u))) != 0u);
                    }
                    // Where its unit stores outright the unit's answer is the chunk's own: no read is looked at.
                    if (!unitStores) {
                        for (const Slot read : published.ports->reads(candidate.chunk, s)) {
                            readsItsWrites = readsItsWrites || std::binary_search(stepWrites.begin(), stepWrites.end(), read);
                        }
                    }
                }
                return readsItsWrites ? unitStores : exclusive;
            };
        // Each step answers at its own place, with the marks the steps ahead of it left, a sibling ahead included: a host
        // may hand any step to its module alone.
        for (std::uint32_t place = 0u; place < numPlaces; ++place) {
            const std::uint32_t i = order[place];
            const Candidate& candidate = candidates[i];
            const bool exclusive = storesOutright(linkedChunks, candidate, i);
            records->push_back(PlanStep{});
            PlanStep& record = records->back();
            record.unitIndex = static_cast<PlanIndex>(candidate.unitIndex);
            record.chunk = static_cast<PlanIndex>(candidate.chunk);
            const std::size_t dependenciesFirst = dependencies->size();
            for (const std::uint32_t earlier : before.of(i)) {
                dependencies->push_back(static_cast<PlanIndex>(position[earlier]));
            }
            const std::size_t producersEnd = dependencies->size();
            const ChunkPorts& ports = units[candidate.unitIndex].ports->chunks[candidate.chunk];
            const bool coWritten = (coWriters.of(i).size() != 0ul);
            record.exclusive = exclusive;
            record.overwrites = exclusive || (ports.store == StorePolicy::Overwrite);
            const std::size_t clearsFirst = clears->size();
            for (std::size_t s = 0ul; s < kNumAddressSpaces; ++s) {
                const auto space = static_cast<AddressSpace>(s);
                const std::uint32_t bit = 1u << s;
                const ConstArrayView<Slot> stepNeutralReads = neutralReads.of(i);
                for (std::size_t n = 0ul; composes(space) && (n < stepNeutralReads.size()); ++n) {
                    const Slot slot = stepNeutralReads[n];
                    if (neutralSteps.empty()) {
                        neutralSteps.assign(tables.lengths[s], numPlaces);
                    }
                    if ((slotMarks[slot] & bit) != 0u) {
                        slotMarks[slot] &= ~bit;
                        appendClear(clears, clearsFirst, space, slot, tables.neutralIsOne(space, slot));
                        neutralSteps[slot] = position[i];
                        continue;
                    }
                    const std::uint32_t clearing = neutralSteps[slot];
                    if ((clearing != numPlaces) && (clearing != position[i]) && (marked[order[clearing]] == 0u)) {
                        marked[order[clearing]] = 1u;
                        dependencies->push_back(static_cast<PlanIndex>(clearing));
                    }
                }
                if ((space == AddressSpace::Intermediate) || (exclusive && !coWritten)) {
                    continue;
                }
                for (const Slot slot : linkedChunks.writesOf(candidate, s)) {
                    slotMarks[slot] &= ~(bit << 16u);
                    if (isScalar(space) && ((slotMarks[slot] & bit) != 0u)) {
                        slotMarks[slot] &= ~bit;
                        if (!exclusive) {
                            appendClear(clears, clearsFirst, space, slot, tables.neutralIsOne(space, slot));
                        }
                    }
                }
            }
            for (std::size_t d = producersEnd; d < dependencies->size(); ++d) {
                marked[order[(*dependencies)[d]]] = 0u;
            }
            const auto own = dependencies->begin() + static_cast<std::ptrdiff_t>(dependenciesFirst);
            std::sort(own, dependencies->end());
            dependencies->erase(std::unique(own, dependencies->end()), dependencies->end());
            if ((dependencies->size() > kPlanCeiling) || (clears->size() > kPlanCeiling)) {
                return Result{Status::PlanCeilingExceeded, lod};
            }
            record.dependenciesEnd = static_cast<PlanIndex>(dependencies->size());
            record.clearsEnd = static_cast<PlanIndex>(clears->size());
        }
        // A chunk writing no slot stores nothing: it takes the answer of its unit's chunk directly behind it, else of
        // the one directly ahead, so no dispatch ends at it for its answer.
        const auto adjoins = [&records](std::size_t first, std::size_t second) {
            return ((*records)[first].unitIndex == (*records)[second].unitIndex) &&
                   ((*records)[first].chunk + 1u == (*records)[second].chunk);
        };
        const auto writesNone = [&units, &records](std::size_t step) {
            const PlanStep& record = (*records)[step];
            return units[record.unitIndex].ports->chunks[record.chunk].writePorts == 0u;
        };
        // Its answer and what follows from it, `overwrites`, are taken together.
        const auto answerAs = [&units, &records](std::size_t step, std::size_t answering) {
            PlanStep& record = (*records)[step];
            record.exclusive = (*records)[answering].exclusive;
            record.overwrites =
                record.exclusive || (units[record.unitIndex].ports->chunks[record.chunk].store == StorePolicy::Overwrite);
        };
        for (std::size_t step = 1ul; step < records->size(); ++step) {
            if (adjoins(step - 1ul, step) && writesNone(step)) {
                answerAs(step, step - 1ul);
            }
        }
        for (std::size_t step = records->size(); step-- > 1ul;) {
            if (adjoins(step - 1ul, step) && writesNone(step - 1ul)) {
                answerAs(step - 1ul, step);
            }
        }
        return Status::Ok;
    }

    template<typename TFill>
    static void clear(RigInstance::Impl& target, ConstArrayView<LaneRange> ranges, ConstArrayView<ClearRange> clears) {
        const Lane stride = target.values.laneStride;
        // Every lane in one range: a clear's rows, padding included, are one contiguous block of the
        // space's slot-major values.
        if ((ranges.size() == 1ul) && (ranges[0].offset == 0u) && (ranges[0].numLanes == target.numLanes)) {
            for (const auto& range : clears) {
                const TFill rangeFill{neutralValue(range.one)};
                float* row = target.values.row(range.space, range.first);
                rangeFill.rows(row, row + static_cast<std::size_t>(range.last - range.first) * stride);
            }
            return;
        }
        for (const auto& range : clears) {
            const TFill rangeFill{neutralValue(range.one)};
            float* row = target.values.row(range.space, range.first);
            for (std::size_t slot = range.first; slot < range.last; ++slot, row += stride) {
                for (const LaneRange& laneRange : ranges) {
                    float* const first = row + laneRange.offset;
                    rangeFill.lanes(first, first + laneRange.numLanes);
                }
            }
        }
    }

    // The clears of a step that has some, over the lane ranges of its LOD. A one-lane instance's stride is never whole
    // vectors: its lane is every lane, so each clear is one range of floats (LaneFill::rows).
    static void clear(RigInstance::Impl& target, ConstArrayView<LaneRange> ranges, ConstArrayView<ClearRange> clears) {
        if ((target.values.laneStride % FillVec::size()) == 0u) {
            clear<VectorFill>(target, ranges, clears);
        } else {
            clear<LaneFill>(target, ranges, clears);
        }
    }

    // Whether `stepDispatch` is what a module is handed: chunks of its unit, every one of them a step of `lod`.
    bool holdsChunksOf(std::uint32_t lod, const StepDispatch& stepDispatch) const {
        const Vector<PlanStep>& listed = evaluationPlan.pImpl->records[lod];
        for (std::uint32_t chunk = stepDispatch.chunk.begin; chunk < stepDispatch.chunk.end; ++chunk) {
            const bool step = std::any_of(listed.begin(), listed.end(), [&stepDispatch, chunk](const PlanStep& record) {
                return (record.unitIndex == stepDispatch.unitIndex) && (record.chunk == chunk);
            });
            if (!step) {
                return false;
            }
        }
        return stepDispatch.chunk.begin < stepDispatch.chunk.end;
    }

    // The chunks of one unit behind their clears: one step, or steps standing directly behind one another, for
    // `pool`, formed once for all its dispatches; guard builds hand a unit that states no pool buffer the same pool
    // with a NULL buffer. Inlined into its callers: gcc-11 calls it apart, 144,000 instructions more over 200
    // evaluates of examples/Synthetic.dna3 at one lane under AVX (callgrind). `ranges` are `lod`'s, read once by the
    // caller for every dispatch it makes there.
    FORCE_INLINE void dispatch(const StepDispatch& stepDispatch,
                               ComputePoolState* pool,
                               std::uint32_t lod,
                               ConstArrayView<LaneRange> ranges) const {
        RigInstance::Impl& target = *pool->instance()->pImpl;
        assert(pool->thread() < target.numThreads);
        assert(pool->buffer() == target.poolBufferOf(pool->thread()));
        assert(holdsChunksOf(lod, stepDispatch));
        if (stepDispatch.clearsFirst != stepDispatch.clearsEnd) {
            clear(target,
                  ranges,
                  ConstArrayView<ClearRange>{evaluationPlan.pImpl->clears[lod].data() + stepDispatch.clearsFirst,
                                             static_cast<std::size_t>(stepDispatch.clearsEnd - stepDispatch.clearsFirst)});
        }
        pool->carriedBuffer = target.carriedOf(stepDispatch.unitIndex);
#ifdef RL5_POOL_BUFFER_GUARD
        // The block's content is unspecified at every call: a unit reading pool buffer it did not write reads NaNs.
        const std::size_t stated = poolBufferLengthOf(stepDispatch.unit->metadata().poolBufferSize, target.numLanes, laneWidths);
        assert(stated + kPoolBufferGuard <= target.poolBufferPerCaller);
        float* guard = pool->buffer() + stated;
        std::memset(pool->buffer(), 0xFF, (stated + kPoolBufferGuard) * sizeof(float));
        ComputePoolState unbuffered{pool->instance(), nullptr, pool->thread(), target.lods(), pool->carried()};
        ComputePoolState* handed = (stated == 0ul) ? &unbuffered : pool;
    #if defined(RL5_ADDRESS_SANITIZER)
        __asan_poison_memory_region(guard, kPoolBufferGuard * sizeof(float));
    #endif
#else
        ComputePoolState* handed = pool;
#endif
        stepDispatch.computeModule->evaluate(stepDispatch.unit,
                                             handed,
                                             target.states.stateOf(stepDispatch.unitIndex),
                                             stepDispatch.chunk);
#ifdef RL5_POOL_BUFFER_GUARD
    #if defined(RL5_ADDRESS_SANITIZER)
        __asan_unpoison_memory_region(guard, kPoolBufferGuard * sizeof(float));
    #endif
        if (!poolBufferGuardHolds(ConstArrayView<float>{guard, kPoolBufferGuard})) {
            std::terminate();
        }
#endif
    }

    // The dispatch of step `step` of `records`, `lod`'s list.
    static StepDispatch dispatchOf(const EvaluationPlan::Impl& plans,
                                   const PlanStep* records,
                                   std::size_t step,
                                   std::uint32_t lod) {
        const PlanStep& record = records[step];
        const PublishedUnit& published = plans.units[record.unitIndex];
        return StepDispatch{
            published.computeModule,
            published.unit,
            record.unitIndex,
            clearsFirstOf(records, step),
            record.clearsEnd,
            Chunk{record.chunk, record.chunk + 1u, lod, record.exclusive, plans.sourceLODs[lod][published.fragmentIndex]}};
    }

    // What a step form refuses of its instance and thread before it evaluates anything.
    Result admits(const RigInstance* instance, std::uint32_t thread) const {
        if (instance == nullptr) {
            return Status::NullArgument;
        }
        if ((instance->pImpl->tables != &tables) || !instance->pImpl->current()) {
            return Status::StaleGeneration;
        }
        if (thread >= instance->pImpl->numThreads) {
            return Status::UnknownThread;
        }
        return Status::Ok;
    }

    // A step form's answer at a LOD the plan holds no lists for or that has no plan, naming `named` steps: a LOD
    // with a plan and no list has the empty list, which holds no step. Off the path of a LOD that has steps.
    Result unlisted(std::uint32_t lod, std::size_t named) const {
        if (lod > rigLODs().last) {
            return Status::UnknownLOD;
        }
        if (!evaluationPlan.pImpl->hasPlan(lod)) {
            return Status::NotResident;
        }
        return (named == 0ul) ? Status::Ok : Status::UnknownStep;
    }

    // Lays `target` out for this rig at `numLanes` lanes and a pool buffer for each of `threads` callers.
    void rebind(RigInstance::Impl& target, Lane numLanes, std::uint32_t threads) const {
        // The plans of a later generation of its rig may write other slots at a lane's LOD than the ones it evaluated
        // by: every module-written slot starts neutral again.
        const bool advanced = (target.tables == &tables) && (target.boundGeneration != tables.generation);
        const Lane kept = std::min(target.numLanes, numLanes);
        // No state outlives a count it was made for.
        if ((numLanes != target.numLanes) || (threads != target.numThreads)) {
            target.states.destroyAll(target.memRes);
        }
        target.tables = &tables;
        target.plan = evaluationPlan.pImpl.get();
        target.partition.rebind(numLanes, static_cast<std::uint32_t>(rigLODs().length()));
        target.values.rebind(tables, target.numLanes, numLanes, laneWidths.sizedStride(numLanes), target.memRes);
        target.numLanes = numLanes;
        target.numThreads = threads;
        const std::size_t perCaller = longestPoolBufferOf(*evaluationPlan.pImpl, numLanes, laneWidths) + kPoolBufferGuard;
        for (Lane lane = 0u; advanced && (lane < kept); ++lane) {
            target.reset(lane);
        }
        // The states compatible with their units move over, the rest are destroyed and only then made anew. A unit
        // with no chunk is never dispatched and has none.
        const Vector<PublishedUnit>& units = evaluationPlan.pImpl->units;
        Vector<ComputeState*> states(units.size(), nullptr, target.memRes);
        for (std::size_t u = 0ul; u < units.size(); ++u) {
            if (!units[u].ports->chunks.empty()) {
                states[u] = target.states.takeCompatible(u, identityOf(units[u]), units[u].unit, numLanes);
            }
        }
        target.states.destroyAll(target.memRes);
        for (std::size_t u = 0ul; u < units.size(); ++u) {
            if ((states[u] == nullptr) && !units[u].ports->chunks.empty()) {
                states[u] = units[u].computeModule->createState(units[u].unit, numLanes, threads, target.memRes);
            }
        }
        target.states.hold(states, [this, &units](std::size_t u) { return identityOf(units[u]); }, target.memRes);
        const std::size_t carried = (numLanes == 1u) ? layCarried(*evaluationPlan.pImpl, threads, &target.states) : 0ul;
        // lengthOf ends the process on callers' blocks no size_t holds; the carried bytes, under 65,535 cache lines,
        // then cannot carry the sum past 64 bits, and allocate checks it again.
        const std::uint64_t blockLength = std::uint64_t{lengthOf<float>(perCaller, threads)} + (carried / sizeof(float));
        if (blockLength != target.poolBuffers.size()) {
            target.poolBuffers.allocate(blockLength);
        }
        target.poolBufferPerCaller = perCaller;
        if (carried != 0ul) {
            std::memset(target.poolBuffers.data(), 0, carried);
        }
        target.boundGeneration = tables.generation;
    }

    // What `published` is across rebinds.
    UnitIdentity identityOf(const PublishedUnit& published) const {
        return UnitIdentity{published.compilation, &modules[published.moduleIndex]};
    }

    // What a dump knows of one module ahead of its writes: its units' keys in the dump's list, [first, end); whether a
    // compile of it reads the fragment at an id the form is dumped at; and the record the form lists it by.
    struct DumpedModule {
        std::size_t first;
        std::size_t end;
        bool read;
        format::CompiledModule record;
    };

    // What a dump of the fragment at `index` needs of its image before the writes: the keys it writes, the compiled
    // metadata unit's first, and each module's DumpedModule; `result` a refusal, the image unchanged.
    struct DumpPlan {
        Result result;
        Vector<n2io::UnitKey> keys;
        Vector<DumpedModule> modules;
    };

    struct DumpSources {
        Result result;
        Vector<format::CompiledSource> sources;
    };

    // The records and the unitless ids a dump's form lists.
    struct UnitlessForm {
        Vector<format::CompiledModule> modules;
        Vector<format::CompiledUnitlessId> unitless;
    };

    // `RigLogic::dump(Fragment*)`: its writes made in `replacement`, which a refusal has reverted and Ok has ended; a
    // caller may still revert it.
    // `source` is the fragment the rig was made of: `fragment` itself, or a twin of it.
    Result dumpInto(const Fragment& source, Fragment* fragment, impl::CompiledUnitReplacement* replacement) const;
    // The units of `types` the fragment `key` lists in `table`, in key order; `result` ModuleRefused where one is Dirty.
    DumpSources compiledSourcesOf(const n2io::IndexTable& table, const FragmentKey& key, const impl::SourceTypes& types) const;
    DumpPlan dumpPlanOf(const Fragment& fragment, std::uint32_t index, const impl::CompiledSources& closures) const;
    // The slot tables of the fragment `key` whose widths a restore reads, in key order.
    Vector<format::CompiledSlotTable> slotTablesOf(const FragmentKey& key) const;
    // Each module's dump of its published units of the fragment at `index` into `fragment`; the first refusal.
    Result dumpUnits(const Fragment& source, Fragment* fragment, std::uint32_t index) const;
    // The form of `plan` for the fragment at `index`, its unitless ids below `numIds`.
    UnitlessForm unitlessFormOf(const DumpPlan& plan, std::uint32_t index, std::uint32_t numIds) const;
    // The static `RigLogic::dump`'s writes of this rig into every fragment of `dna`, all or nothing.
    Result dumpEvery(DNA* dna) const;
};

Reservation::Impl::~Impl() {
    if (rig != nullptr) {
        rig->discard(this);
    }
}

RigLogic::RigLogic(const Configuration& config, const Modules& modules, MemoryResource* memRes) :
    pImpl{makeScoped(PolyAllocatorCreate<Impl>{memRes}, PolyAllocatorDestroy<Impl>{memRes}, memRes, config, modules)} {
}

RigLogic::~RigLogic() = default;

Result RigLogic::validate(const DNA& dna, const Modules& modules, const Configuration* config, MemoryResource* memRes) {
    const Configuration effective = (config != nullptr) ? *config : Configuration{};
    memRes = AlignedDefaultAllocator<RigLogic>{memRes}.getMemoryResource();
    const Status configured = ConfigurationValidator::validate(dna, effective);
    if (configured != Status::Ok) {
        return configured;
    }
    const Result judged = validateRig(dna, effective, memRes);
    if (!judged) {
        return judged;
    }
    // The modules' and the plan's refusals are the compile's own verdicts: create's boot over a rig kept
    // by nothing.
    Impl trial{memRes, effective, modules};
    return trial.boot(dna);
}

RigLogic* RigLogic::create(const DNA& dna, const Modules& modules, const Configuration* config, MemoryResource* memRes) {
    const Configuration effective = (config != nullptr) ? *config : Configuration{};
    if (ConfigurationValidator::validate(dna, effective) != Status::Ok) {
        return nullptr;
    }
    AlignedDefaultAllocator<RigLogic> alloc{memRes};
    RigLogic* instance = alloc.allocateObject(1);
    new (instance) RigLogic(effective, modules, alloc.getMemoryResource());
    if (!instance->pImpl->boot(dna)) {
        alloc.deleteObject(instance);
        return nullptr;
    }
    return instance;
}

void RigLogic::destroy(const RigLogic* instance) {
    if (instance == nullptr) {
        return;
    }
    auto* mutableInstance = const_cast<RigLogic*>(instance);
    AlignedDefaultAllocator<RigLogic> alloc{mutableInstance->pImpl->memRes};
    alloc.deleteObject(mutableInstance);
}

Configuration RigLogic::configuration() const {
    Configuration handed = pImpl->running;
    handed.cpu.instructionSet = static_cast<InstructionSet>(pImpl->requestedInstructionSet);
    handed.cpu.floatingPointType = static_cast<FloatingPointType>(pImpl->requestedFloatingPointType);
    handed.cpu.floatingPointModel = static_cast<FloatingPointModel>(pImpl->requestedFloatingPointModel);
    return handed;
}

dna3::LODRange RigLogic::lods() const {
    return pImpl->rigLODs();
}

Generation RigLogic::generation() const {
    return pImpl->tables.generation;
}

ConstArrayView<float> RigLogic::values(AddressSpace addressSpace) const {
    if (addressSpace != AddressSpace::Transform) {
        return {};
    }
    return ConstArrayView<float>{pImpl->tables.neutralTransforms};
}

Result RigLogic::resident(std::uint32_t lod) const {
    if (pImpl->evaluationPlan.pImpl->hasPlan(lod)) {
        return Status::Ok;
    }
    return (lod <= pImpl->rigLODs().last) ? Status::NotResident : Status::UnknownLOD;
}

Result RigLogic::resident(std::uint32_t lod, UnitType unitType) const {
    const std::uint32_t moduleIndex = pImpl->moduleIndexOf(unitType);
    if ((moduleIndex == pImpl->modules.size()) || (pImpl->modules[moduleIndex].unitType != unitType)) {
        return Status::UnknownUnitType;
    }
    if (lod > pImpl->rigLODs().last) {
        return Status::UnknownLOD;
    }
    return pImpl->servedWhole(pImpl->fragments, lod, moduleIndex, moduleIndex + 1u) ? Status::Ok : Status::NotResident;
}

Result RigLogic::resident(CompilationId id) const {
    const Impl::UnitPlace place = pImpl->placeOf(id);
    if (!place.result) {
        return place.result;
    }
    const UnitStanding standing =
        pImpl->fragments[place.fragmentIndex].standing(place.row, place.moduleIndex, pImpl->numModules());
    return FragmentCompilations::stalls(standing) ? Status::NotResident : Status::Ok;
}

Result RigLogic::reserve(const Fragment& fragment, ConstArrayView<CompilationId> ids, Reservation* reservation) {
    if (reservation == nullptr) {
        return Status::NullArgument;
    }
    const Impl* holder = reservation->pImpl->rig;
    if ((holder != nullptr) && (holder != pImpl.get())) {
        return Status::ReservationOpen;
    }
    if ((fragment.databaseId() != pImpl->databaseId) || !pImpl->named(fragment.assetId())) {
        return Status::UnknownFragment;
    }
    for (const CompilationId id : ids) {
        if ((id.assetId != fragment.assetId()) || (id.fragmentId != fragment.fragmentId())) {
            return Status::UnknownFragment;
        }
        if (pImpl->moduleIndexOf(id.unitType) == pImpl->modules.size()) {
            return Status::UnknownUnitType;
        }
    }
    const bool onAxis = onRigAxis(pImpl->running.composition, fragment.assetId());
    // The rig's LOD count is the one create read: a fragment on its axis brings no LOD past it.
    const std::uint32_t declared = numDeclaredLODsOf(fragment);
    if (onAxis && (declared > pImpl->rigLODs().length())) {
        return Status::UnknownLOD;
    }
    // A member's count is its descriptor's to declare: unread, it bounds no LOD of the fragment yet.
    if (!onAxis && !descriptorReadable(fragment)) {
        return Status::NotResident;
    }
    const ResidentUnits loaded{fragment, pImpl->memRes};
    if (!loaded.descriptorReadable()) {
        return Status::NotResident;
    }
    const Result admitted = pImpl->admits(loaded);
    if (!admitted) {
        return admitted;
    }
    // Under the map the reserve pairs the fragment by.
    const impl::FragmentLODMap map =
        pImpl->lodMapOf(impl::pairingOf(pImpl->running.composition, pImpl->pairings, fragment.assetId()), declared);
    for (const CompilationId id : ids) {
        const Impl::NamedChunk chunk{loaded.numChunks(), loaded.setOf(id.unitId), map};
        if (!pImpl->namesUnit(id, pImpl->moduleIndexOf(id.unitType), chunk)) {
            return Status::UnknownLOD;
        }
    }
    const Result reserved = pImpl->reserve(fragment, loaded, ids, declared, reservation->pImpl.get());
    if (reserved) {
        ++pImpl->revision;
    }
    return reserved;
}

Result RigLogic::compile(const Fragment& fragment,
                         const Reservation& reservation,
                         ConstArrayView<CompilationId> ids,
                         Compilation* compilation) const {
    if (compilation == nullptr) {
        return Result{Status::NullArgument, 0ul};
    }
    const Reservation::Impl& source = *reservation.pImpl;
    if ((source.rig != pImpl.get()) || (source.fragment != &fragment)) {
        return Result{Status::StaleReservation, 0ul};
    }
    for (const CompilationId id : ids) {
        if ((source.entryOf(id) == source.ids.size()) || (id.assetId != fragment.assetId()) ||
            (id.fragmentId != fragment.fragmentId())) {
            return Result{Status::StaleReservation, 0ul};
        }
    }
    Compilation::Impl& target = *compilation->pImpl;
    // One listing and one form for every id of the call, as boot shares them across a fragment's compiles.
    const ResidentUnits loaded{fragment, target.memRes};
    if (!pImpl->admits(loaded)) {
        return (ids.size() == 0u) ? Result{Status::UnknownLOD, 0ul} : Result{Status::UnknownLOD, ids[0].unitType};
    }
    impl::CompiledForm form{};
    const Impl::CompileCall call{fragment, loaded, source, ids};
    return pImpl->compileCall(call, &form, &target);
}

Result RigLogic::amend(Compilation* compilation, EvaluationPlan* plan) const {
    if ((compilation == nullptr) || (plan == nullptr)) {
        return Status::NullArgument;
    }
    Compilation::Impl& source = *compilation->pImpl;
    if (source.reserved != &pImpl->tables) {
        return Status::StaleReservation;
    }
    // An entry answered Ok of a unit type the rig holds no module of: refused ahead of the first entry handed over, as
    // `Impl::amend` indexes the rig's modules by the module of its unit type.
    bool compiled = false;
    for (const CompilationEntry& entry : source.entries) {
        if (entry.result && (pImpl->moduleIndexOf(entry.identity.unitType) == pImpl->modules.size())) {
            return Status::StaleReservation;
        }
        compiled = compiled || static_cast<bool>(entry.result);
    }
    if (!compiled) {
        return Status::StaleReservation;
    }
    EvaluationPlan::Impl& target = *plan->pImpl;
    if ((target.tables != nullptr) && (target.tables != &pImpl->tables)) {
        return Status::StalePlan;
    }
    pImpl->amend(&source, &target);
    return Status::Ok;
}

Result RigLogic::link(EvaluationPlan* plan) const {
    if (plan == nullptr) {
        return Status::NullArgument;
    }
    return pImpl->link(plan->pImpl.get());
}

Result RigLogic::retire(CompilationId id) {
    const Result retired = pImpl->retire(id);
    if (retired) {
        ++pImpl->revision;
    }
    return retired;
}

Result RigLogic::schedule(EvaluationPlan* plan) {
    if (plan == nullptr) {
        return Status::NullArgument;
    }
    const EvaluationPlan::Impl& linked = *plan->pImpl;
    if (!linked.linked || (linked.tables != &pImpl->tables) || (linked.revision != pImpl->revision)) {
        return Status::StalePlan;
    }
    const Result open = pImpl->reservationOpen(linked);
    if (!open) {
        return open;
    }
    pImpl->schedule(&plan->pImpl);
    ++pImpl->revision;
    return Status::Ok;
}

Result RigLogic::discard(Reservation* reservation) {
    if (reservation == nullptr) {
        return Status::NullArgument;
    }
    Reservation::Impl& held = *reservation->pImpl;
    if (held.rig != pImpl.get()) {
        return Status::StaleReservation;
    }
    pImpl->discard(&held);
    return Status::Ok;
}

namespace {

struct CookConfiguration {
    Result result;
    Configuration config;
};

// The Configuration a cook for `target` makes its rig under: `target` resolved with the set asked for that this build
// and machine run and whose block layout is `target`'s set's (no machine runs two sets of one block layout: the x86 sets'
// layouts differ, and NEON's is SSE's). CompiledUnitRefused, `data` BlockLayout where they run no such set, Build where
// it writes no `target.cpu.floatingPointType`.
CookConfiguration cookConfigurationOf(const Configuration& target) {
    const std::uint16_t blockLayout = blockLayoutOf(target.cpu.instructionSet);
    for (auto value = static_cast<std::uint8_t>(InstructionSet::Scalar); value <= static_cast<std::uint8_t>(InstructionSet::NEON);
         ++value) {
        const auto instructionSet = static_cast<InstructionSet>(value);
        Configuration cook = target;
        cook.cpu.instructionSet = instructionSet;
        cook = resolved(cook);
        if ((blockLayoutOf(instructionSet) != blockLayout) || (cook.cpu.instructionSet != instructionSet)) {
            continue;
        }
        const bool written = (cook.cpu.floatingPointType == target.cpu.floatingPointType);
        return CookConfiguration{written ? Result{} : impl::compiledUnitRefused(CompilationStatus::Build), cook};
    }
    return CookConfiguration{impl::compiledUnitRefused(CompilationStatus::BlockLayout), target};
}

// Whether the schema of `closures` declares `compiledUnitType`.
bool declaresCompiledType(const impl::CompiledSources& closures, UnitType compiledUnitType) {
    return std::any_of(closures.modules.begin(),
                       closures.modules.end(),
                       [compiledUnitType](const impl::CompiledSources::Module& sourceModule) {
                           return sourceModule.compiledUnitType == compiledUnitType;
                       });
}

}  // namespace

// In this order, all or nothing: what each module needs of the image is read before `begin`, the image moving under the
// writes; the units are written; `end` evicts the stale compiled units; the unitless ids are listed below the span the
// image then holds, as the Restore check reads it (the metadata unit, at id 0, moves no span); the metadata is written
// last. A refusal past `begin` reverts the replacement, `end` run or not.
Result RigLogic::Impl::dumpInto(const Fragment& source, Fragment* fragment, impl::CompiledUnitReplacement* replacement) const {
    if (fragment == nullptr) {
        return Status::NullArgument;
    }
    const FragmentKey key{fragment->assetId(), fragment->fragmentId()};
    const std::uint32_t index = fragmentIndexIn(fragments, key);
    if (index == fragments.size()) {
        return Result{Status::UnknownFragment, 0u};
    }
    n2io::ResidentImage* image = dna3::ext::image(fragment);
    if (!impl::writableCompiledImage(image)) {
        return Result{Status::ModuleRefused, 0u};
    }
    const impl::CompiledSources closures = impl::compiledSources(ConstArrayView<ModuleInstance>{modules.data(), modules.size()});
    const DumpSources listed = compiledSourcesOf(*n2io::indexTableOf(image), key, closures.types);
    if (listed.result.status != Status::Ok) {
        return listed.result;
    }
    const DumpPlan plan = dumpPlanOf(*fragment, index, closures);
    if (plan.result.status != Status::Ok) {
        return plan.result;
    }
    const Vector<format::CompiledSlotTable> slotTables = slotTablesOf(key);
    if (!replacement->begin(ConstArrayView<n2io::UnitKey>{plan.keys.data(), plan.keys.size()})) {
        return Result{Status::ModuleRefused, 0u};
    }
    const Result units = dumpUnits(source, fragment, index);
    if (units.status != Status::Ok) {
        replacement->revert();
        return units;
    }
    replacement->end();
    const UnitlessForm form =
        unitlessFormOf(plan, index, impl::numCompiledIdsOf(fragments[index].numChunksHeld(numModules()), *fragment));
    const bool written =
        impl::writeCompiledMetadata(image,
                                    running,
                                    ConstArrayView<format::CompiledModule>{form.modules.data(), form.modules.size()},
                                    ConstArrayView<format::CompiledSource>{listed.sources.data(), listed.sources.size()},
                                    ConstArrayView<format::CompiledUnitlessId>{form.unitless.data(), form.unitless.size()},
                                    ConstArrayView<format::CompiledSlotTable>{slotTables.data(), slotTables.size()});
    if (!written) {
        replacement->revert();
        return Result{Status::ModuleRefused, 0u};
    }
    return Status::Ok;
}

RigLogic::Impl::DumpSources RigLogic::Impl::compiledSourcesOf(const n2io::IndexTable& table,
                                                              const FragmentKey& key,
                                                              const impl::SourceTypes& types) const {
    DumpSources read{Result{}, Vector<format::CompiledSource>{memRes}};
    for (n2io::LengthType i = 0u; i < table.indices.length(); ++i) {
        const n2io::Index& entry = table.indices[i];
        const bool listed = std::binary_search(types.begin(), types.end(), entry.type);
        if (!listed || (entry.assetId != key.assetId) || (entry.fragmentId != key.fragmentId)) {
            continue;
        }
        if ((entry.flags & n2io::flags::Dirty) != 0u) {
            read.result = Result{Status::ModuleRefused, 0u};
            return read;
        }
        read.sources.push_back(format::CompiledSource{entry.type, entry.version, entry.id, 0u, entry.hash});
    }
    return read;
}

RigLogic::Impl::DumpPlan RigLogic::Impl::dumpPlanOf(const Fragment& fragment,
                                                    std::uint32_t index,
                                                    const impl::CompiledSources& closures) const {
    DumpPlan plan{Result{}, Vector<n2io::UnitKey>{memRes}, Vector<DumpedModule>{memRes}};
    plan.keys.push_back(n2io::UnitKey{units::compiledMetadata, 0u, 0u});
    const ActiveFeatures features = featuresOf(running.cpu);
    // Asked ahead of the insert, which lists compiled units alone: a source unit stands below these ids as below those
    // asked after it.
    const impl::EvaluatedIds ids{fragment, lodMapOf(fragments[index])};
    for (std::uint32_t m = 0u; m < modules.size(); ++m) {
        const ComputeModule& computeModule = *modules[m].computeModule;
        const ModuleMetadata metadata = computeModule.metadata();
        DumpedModule dumpedModule{plan.keys.size(), plan.keys.size(), false, format::CompiledModule{}};
        if (metadata.compiledUnitType == UnitType{}) {
            plan.modules.push_back(dumpedModule);
            continue;
        }
        for (const PublishedUnit& unit : evaluationPlan.pImpl->units) {
            const n2io::UnitKey key = compiledKeyOf(metadata, unit.compilation);
            if ((unit.fragmentIndex == index) && (unit.moduleIndex == m) && (unit.unit != nullptr) && (key.type != UnitType{})) {
                plan.keys.push_back(key);
            }
        }
        dumpedModule.end = plan.keys.size();
        // No id is unitless of a module naming a compiled unit type the schema does not declare, or of one no compile reads
        // the fragment for.
        dumpedModule.read =
            declaresCompiledType(closures, metadata.compiledUnitType) && impl::compileReads(ids, metadata.unitTypes);
        // A unit the rig holds is laid as its module lays it, an adapted one too.
        dumpedModule.record = format::CompiledModule{metadata.compiledUnitType,
                                                     metadata.compiledFormat,
                                                     metadata.blockLayout,
                                                     features.instructionSet,
                                                     features.floatingPointModel};
        plan.modules.push_back(dumpedModule);
    }
    return plan;
}

Vector<format::CompiledSlotTable> RigLogic::Impl::slotTablesOf(const FragmentKey& key) const {
    Vector<format::CompiledSlotTable> slotTables{memRes};
    for (const SlotBase& base : tables.bases) {
        const bool widthsRead = std::any_of(std::begin(kIdTables), std::end(kIdTables), [&base](const IdTable& reserved) {
            return (reserved.kind == base.kind) && (reserved.space == base.space) && (reserved.widths != nullptr);
        });
        if ((base.fragment == key) && widthsRead) {
            slotTables.push_back(format::CompiledSlotTable{base.lod, base.kind, base.space, 0u, base.length, 0u});
        }
    }
    std::sort(slotTables.begin(), slotTables.end(), impl::slotTableBefore);
    return slotTables;
}

Result RigLogic::Impl::dumpUnits(const Fragment& source, Fragment* fragment, std::uint32_t index) const {
    for (std::uint32_t m = 0u; m < modules.size(); ++m) {
        const ComputeModule& computeModule = *modules[m].computeModule;
        const ModuleMetadata metadata = computeModule.metadata();
        for (const PublishedUnit& unit : evaluationPlan.pImpl->units) {
            // A unit the module names no compiled type for (`compiledKeyOf`), its Singleton unit's included, is not dumped.
            const n2io::UnitKey key = compiledKeyOf(metadata, unit.compilation);
            if ((metadata.compiledUnitType == UnitType{}) || (key.type == UnitType{}) || (unit.fragmentIndex != index) ||
                (unit.moduleIndex != m) || (unit.unit == nullptr)) {
                continue;
            }
            // Read-only: the rig's slot tables behind it, no reservation or compile, every declaration through it is refused.
            CompileFrame frame{&tables.slots,
                               &tables.bases,
                               {},
                               nullptr,
                               FragmentKey{},
                               nullptr,
                               dna3::LODSet{dna3::kNoLOD, {}},
                               lodMapOf(fragments[index]),
                               false,
                               CompilationStatus::Ok,
                               &source};
            Ports declared{memRes};
            declared.pImpl->published = unit.ports;
            declared.pImpl->frame = &frame;
            const Result result = computeModule.dump(unit.unit, declared, fragment, key);
            if (result.status != Status::Ok) {
                return result;
            }
        }
    }
    return Status::Ok;
}

RigLogic::Impl::UnitlessForm RigLogic::Impl::unitlessFormOf(const DumpPlan& plan,
                                                            std::uint32_t index,
                                                            std::uint32_t numIds) const {
    const FragmentCompilations& compilations = fragments[index];
    UnitlessForm form{Vector<format::CompiledModule>{memRes}, Vector<format::CompiledUnitlessId>{memRes}};
    for (std::uint32_t m = 0u; m < plan.modules.size(); ++m) {
        const DumpedModule& dumpedModule = plan.modules[m];
        const UnitType compiledUnitType = dumpedModule.record.compiledUnitType;
        if (compiledUnitType == UnitType{}) {
            continue;
        }
        const std::uint32_t numUnitlessIds = dumpedModule.read ? numIds : 0u;
        const std::size_t unitlessBefore = form.unitless.size();
        const ConstArrayView<n2io::UnitKey> written{plan.keys.data() + dumpedModule.first, dumpedModule.end - dumpedModule.first};
        for (std::uint32_t id = 0u; id < numUnitlessIds; ++id) {
            const UnitStanding standing = compilations.standing(FragmentCompilations::rowOf(id), m, numModules());
            const bool held = std::any_of(written.begin(), written.end(), [id, compiledUnitType](const n2io::UnitKey& unitKey) {
                return (unitKey.type == compiledUnitType) && (unitKey.id == id);
            });
            // No unit of a chunk the rig does not hold is published, and Absent is the fragment's alone.
            if (!held && ((standing == UnitStanding::Absent) || (standing == UnitStanding::Published))) {
                form.unitless.push_back(format::CompiledUnitlessId{compiledUnitType, id});
            }
        }
        // A module is listed where it wrote a unit or lists an id unitless: its restore then asks no compile from source
        // there.
        if ((written.size() != 0u) || (form.unitless.size() != unitlessBefore)) {
            form.modules.push_back(dumpedModule.record);
        }
    }
    std::sort(form.unitless.begin(),
              form.unitless.end(),
              [](const format::CompiledUnitlessId& a, const format::CompiledUnitlessId& b) {
                  return (a.compiledUnitType != b.compiledUnitType) ? (a.compiledUnitType < b.compiledUnitType) : (a.id < b.id);
              });
    return form;
}

Result RigLogic::dump(Fragment* fragment) const {
    if (fragment == nullptr) {
        return Status::NullArgument;
    }
    impl::CompiledUnitReplacement replacement{fragment, pImpl->memRes};
    return pImpl->dumpInto(*fragment, fragment, &replacement);
}

Result RigLogicAccess::dump(const RigLogic& rig, const Fragment& source, Fragment* fragment) {
    if (fragment == nullptr) {
        return Status::NullArgument;
    }
    impl::CompiledUnitReplacement replacement{fragment, rig.pImpl->memRes};
    return rig.pImpl->dumpInto(source, fragment, &replacement);
}

Result RigLogic::Impl::dumpEvery(DNA* dna) const {
    const auto held = dna->fragments();
    Vector<impl::CompiledUnitReplacement> replacements{memRes};
    replacements.reserve(held.size());
    for (Fragment* fragment : held) {
        if (fragmentIndexIn(fragments, FragmentKey{fragment->assetId(), fragment->fragmentId()}) == fragments.size()) {
            continue;
        }
        replacements.emplace_back(fragment, memRes);
        const Result dumped = dumpInto(*fragment, fragment, &replacements.back());
        if (dumped.status != Status::Ok) {
            replacements.pop_back();
            // Newest first: the checkpoints unwind in the reverse of the order they were taken.
            for (auto replacement = replacements.rbegin(); replacement != replacements.rend(); ++replacement) {
                replacement->revert();
            }
            return dumped;
        }
    }
    return Status::Ok;
}

Result RigLogic::dump(DNA* dna, const Modules& modules, const Configuration& target, MemoryResource* memRes) {
    if (dna == nullptr) {
        return Status::NullArgument;
    }
    const Status configured = ConfigurationValidator::validate(*dna, target);
    if (configured != Status::Ok) {
        return configured;
    }
    if (target.cpu.instructionSet == InstructionSet::Any) {
        return Status::InvalidConfiguration;
    }
    const CookConfiguration cook = cookConfigurationOf(target);
    if (cook.result.status != Status::Ok) {
        return cook.result;
    }
    const ScopedPtr<Modules, FactoryDestroy<Modules>> fromSource{Modules::create(memRes)};
    ModuleInstances::copyFromSource(modules, fromSource.get());
    const ScopedPtr<RigLogic, FactoryDestroy<RigLogic>> rig{create(*dna, *fromSource, &cook.config, memRes)};
    if (rig.get() == nullptr) {
        return validate(*dna, *fromSource, &cook.config, memRes);
    }
    return rig->pImpl->dumpEvery(dna);
}

namespace {

struct ControlPosition {
    std::size_t page;
    std::uint32_t entry;
};

// The first entry at or past `from` holding a slot on `controlType`'s pages, in key order; past the last (kNoEntry, 0),
// which no growth of the pages moves: a walk ends even at an end taken before a growth.
ControlPosition heldFrom(const AddressSpaceSlots& control, ControlType controlType, ControlPosition from) {
    const auto type = static_cast<std::size_t>(controlType);
    for (std::size_t page = from.page; page < control.pages.size(); ++page) {
        const SlotPage& held = control.pages[page];
        if (controlTypeOf(held.key.objectType()) != type) {
            continue;
        }
        for (std::uint32_t entry = (page == from.page) ? from.entry : 0u; entry < held.length; ++entry) {
            if (control.slots[held.first + entry] != kInvalidSlot) {
                return ControlPosition{page, entry};
            }
        }
    }
    return ControlPosition{kNoEntry, 0u};
}

}  // namespace

PersistentId ControlList::Iterator::operator*() const {
    assert(page != kNoEntry);
    if (page == kNoEntry) {
        return PersistentId{};
    }
    const PersistentId key = control->pages[page].key;
    return PersistentId::make(key.databaseId(), key.assetId(), key.fragmentId(), key.objectType(), key.ordinal() + entry);
}

ControlList::Iterator& ControlList::Iterator::operator++() {
    assert(page != kNoEntry);
    if (page == kNoEntry) {
        return *this;
    }
    const ControlPosition next = heldFrom(*control, controlType, ControlPosition{page, entry + 1u});
    page = next.page;
    entry = next.entry;
    return *this;
}

ControlList::Iterator ControlList::begin() const {
    if (control == nullptr) {
        return end();
    }
    const ControlPosition first = heldFrom(*control, controlType, ControlPosition{0ul, 0u});
    return Iterator{control, controlType, first.page, first.entry};
}

ControlList::Iterator ControlList::end() const {
    return Iterator{control, controlType, kNoEntry, 0u};
}

ControlList RigLogic::controls(ControlType controlType) const {
    if (static_cast<std::size_t>(controlType) >= kNumControlTypes) {
        return {};
    }
    const AddressSpaceSlots& control = pImpl->tables.slots.spaces[spaceIndex(AddressSpace::Control)];
    const ControlList walked{&control, controlType, 0ul};
    return ControlList{&control, controlType, static_cast<std::size_t>(std::distance(walked.begin(), walked.end()))};
}

Result RigLogic::bind(Binding* binding, AddressSpace addressSpace, ConstArrayView<PersistentId> objects) const {
    if (binding == nullptr) {
        return Status::NullArgument;
    }
    auto& target = *binding->pImpl;
    target.slotList.clear();
    target.boundGeneration = 0u;
    target.space = addressSpace;
    if ((addressSpace == AddressSpace::Transform) && (objects.size() != 0ul)) {
        return Status::UnknownObject;
    }
    for (const PersistentId object : objects) {
        const SlotRange span = pImpl->tables.slots.spanOf(addressSpace, object);
        if (span.first == kInvalidSlot) {
            target.slotList.clear();
            return Status::UnknownObject;
        }
        for (Slot slot = span.first; slot < span.last; ++slot) {
            target.slotList.push_back(slot);
        }
    }
    target.boundGeneration = pImpl->tables.generation;
    return Status::Ok;
}

Result RigLogic::bind(Binding* binding,
                      AddressSpace addressSpace,
                      ConstArrayView<PersistentId> joints,
                      ConstArrayView<JointAttribute> attributes) const {
    if (binding == nullptr) {
        return Status::NullArgument;
    }
    auto& target = *binding->pImpl;
    target.slotList.clear();
    target.boundGeneration = 0u;
    target.space = addressSpace;
    if ((addressSpace != AddressSpace::Transform) || (joints.size() != attributes.size())) {
        return Status::UnknownObject;
    }
    for (std::size_t i = 0ul; i < joints.size(); ++i) {
        const Slot slot = pImpl->tables.slots.slotOf(joints[i], attributes[i]);
        if (slot == kInvalidSlot) {
            target.slotList.clear();
            return Status::UnknownObject;
        }
        target.slotList.push_back(slot);
    }
    target.boundGeneration = pImpl->tables.generation;
    return Status::Ok;
}

const EvaluationPlan* RigLogic::plan() const {
    return &pImpl->evaluationPlan;
}

Result RigLogic::evaluate(RigInstance* instance) const {
    if (instance == nullptr) {
        return Status::NullArgument;
    }
    if ((instance->pImpl->tables != &pImpl->tables) || !instance->pImpl->current()) {
        return Status::StaleGeneration;
    }
    const RigInstance::Impl& target = *instance->pImpl;
    const EvaluationPlan::Impl& plans = *pImpl->evaluationPlan.pImpl;
    // A plan stands at each of the rig's LODs where `numPlanned` passes the last of them.
    if (plans.numPlanned <= pImpl->rigLODs().last) {
        for (std::uint32_t lod = 0u; lod < target.partition.numLODs; ++lod) {
            if ((target.partition.rangesAt(lod).size() != 0ul) && !plans.hasPlan(lod)) {
                return Status::NotResident;
            }
        }
    }
    const auto& dispatches = plans.dispatches;
    ComputePoolState pool{instance, instance->pImpl->poolBufferOf(0u), 0u, instance->pImpl->lods()};
    for (std::uint32_t lod = 0u; lod < dispatches.size(); ++lod) {
        const ConstArrayView<LaneRange> ranges = target.partition.rangesAt(lod);
        if (ranges.size() == 0ul) {
            continue;
        }
        for (const StepDispatch& stepDispatch : dispatches[lod]) {
            pImpl->dispatch(stepDispatch, &pool, lod, ranges);
        }
    }
    return Status::Ok;
}

Result RigLogic::evaluate(RigInstance* instance, std::uint32_t lod, std::uint32_t step, std::uint32_t thread) const {
    const Result admitted = pImpl->admits(instance, thread);
    if (!admitted) {
        return admitted;
    }
    const EvaluationPlan::Impl& plans = *pImpl->evaluationPlan.pImpl;
    if (!plans.lists(lod) || !plans.hasPlan(lod)) {
        return pImpl->unlisted(lod, 1ul);
    }
    const Vector<PlanStep>& listed = plans.records[lod];
    if (step >= listed.size()) {
        return Status::UnknownStep;
    }
    const ConstArrayView<LaneRange> ranges = instance->pImpl->partition.rangesAt(lod);
    if (ranges.size() != 0ul) {
        ComputePoolState pool{instance, instance->pImpl->poolBufferOf(thread), thread, instance->pImpl->lods()};
        pImpl->dispatch(Impl::dispatchOf(plans, listed.data(), step, lod), &pool, lod, ranges);
    }
    return Status::Ok;
}

Result RigLogic::evaluate(RigInstance* instance, std::uint32_t lod, ConstArrayView<PlanIndex> steps, std::uint32_t thread) const {
    const Result admitted = pImpl->admits(instance, thread);
    if (!admitted) {
        return admitted;
    }
    const EvaluationPlan::Impl& plans = *pImpl->evaluationPlan.pImpl;
    if (!plans.lists(lod) || !plans.hasPlan(lod)) {
        return pImpl->unlisted(lod, steps.size());
    }
    const Vector<PlanStep>& listed = plans.records[lod];
    for (const std::uint32_t step : steps) {
        if (step >= listed.size()) {
            return Status::UnknownStep;
        }
    }
    const ConstArrayView<LaneRange> ranges = instance->pImpl->partition.rangesAt(lod);
    if (ranges.size() == 0ul) {
        return Status::Ok;
    }
    ComputePoolState pool{instance, instance->pImpl->poolBufferOf(thread), thread, instance->pImpl->lods()};
    for (std::size_t i = 0ul; i < steps.size();) {
        StepDispatch stepDispatch = Impl::dispatchOf(plans, listed.data(), steps[i++], lod);
        while ((i < steps.size()) && (steps[i] == steps[i - 1ul] + 1u) && Impl::takes(&stepDispatch, listed[steps[i]])) {
            ++i;
        }
        pImpl->dispatch(stepDispatch, &pool, lod, ranges);
    }
    return Status::Ok;
}

Result RigLogic::rebind(RigInstance* instance) const {
    if (instance == nullptr) {
        return Status::NullArgument;
    }
    RigInstance::Impl& target = *instance->pImpl;
    pImpl->rebind(target, target.numLanes, target.numThreads);
    return Status::Ok;
}

Result RigLogic::reconfigure(RigInstance* instance, Lane numLanes, std::uint32_t numThreads) const {
    if (instance == nullptr) {
        return Status::NullArgument;
    }
    RigInstance::Impl& target = *instance->pImpl;
    numThreads = std::max(numThreads, 1u);
    const bool laidOut = (target.tables == &pImpl->tables) && target.current();
    if (laidOut && (numLanes == target.numLanes) && (numThreads == target.numThreads)) {
        return Status::Ok;
    }
    pImpl->rebind(target, numLanes, numThreads);
    return Status::Ok;
}

ActiveFeatures Configuration::active() const {
    return getActiveFeatures(cpu);
}

void RigLogic::stats(Stats* stats) const {
    if (stats == nullptr) {
        return;
    }
    const auto& tables = pImpl->tables;
    std::uint32_t numSteps = 0u;
    for (const auto& steps : pImpl->evaluationPlan.pImpl->records) {
        numSteps += static_cast<std::uint32_t>(steps.size());
    }
    stats->numUnits = static_cast<std::uint32_t>(pImpl->evaluationPlan.pImpl->units.size());
    stats->numSteps = numSteps;
    stats->numOrderedLODs = pImpl->evaluationPlan.pImpl->numOrdered;
    stats->numControlSlots = tables.lengths[spaceIndex(AddressSpace::Control)];
    stats->numTransformSlots = tables.lengths[spaceIndex(AddressSpace::Transform)];
    stats->numBlendShapeWeightSlots = tables.lengths[spaceIndex(AddressSpace::BlendShapeWeight)];
    stats->numAnimatedMapSlots = tables.lengths[spaceIndex(AddressSpace::AnimatedMap)];
    stats->numMaskSlots = tables.lengths[spaceIndex(AddressSpace::Mask)];
    stats->numIntermediateSlots = tables.lengths[spaceIndex(AddressSpace::Intermediate)];
    stats->numRestoredUnits = 0u;
    stats->numRefusedUnits = 0u;
    stats->numDamagedUnits = 0u;
    stats->numAdaptedUnits = 0u;
    stats->numBlockLayoutUnits = 0u;
    for (const PublishedUnit& unit : pImpl->evaluationPlan.pImpl->units) {
        if (unit.representation == UnitRepresentation::Compiled) {
            ++stats->numRestoredUnits;
            stats->numAdaptedUnits += (unit.status == CompilationStatus::Adapted) ? 1u : 0u;
        } else if (unit.status == CompilationStatus::BlockLayout) {
            ++stats->numBlockLayoutUnits;
        } else if (unit.status != CompilationStatus::Ok) {
            ++stats->numRefusedUnits;
            stats->numDamagedUnits += (unit.status == CompilationStatus::Damaged) ? 1u : 0u;
        }
    }
}

}  // namespace rl5
