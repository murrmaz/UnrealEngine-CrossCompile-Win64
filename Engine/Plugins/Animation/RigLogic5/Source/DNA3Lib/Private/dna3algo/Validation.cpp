// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "dna3algo/Validation.h"

#include "dna3algo/Analysis.h"
#include "dna3algo/Common.h"
#include "dna3algo/DeltaRows.h"
#include "dna3algo/RequiredColumns.h"
#include "dna3algo/SelectionAccess.h"
#include "dna3algo/ValidationContext.h"

#include <dna3/DNA.h>
#include <dna3/Fragment.h>
#include <dna3/Introspect.h>
#include <dna3/Types.h>
#include <dna3/views/DeltaBlockProxy.h>
#include <dna3/views/DeltaBlocks.h>
#include <dna3/views/Descriptor.h>
#include <dna3/views/Joints.h>
#include <dna3/views/MLTransformScatterProxy.h>
#include <dna3/views/RBFSolvers.h>
#include <dna3/views/SplitJoints.h>

#include <n2io/Buffer.h>
#include <n2io/Flags.h>
#include <n2io/Image.h>
#include <n2io/Introspect.h>
#include <n2io/Macros.h>
#include <n2io/PersistentId.h>
#include <n2io/TypeDefs.h>
#include <n2io/Unit.h>

#include <tdm/BasisMap.h>
#include <tdm/Types.h>

N2IO_IGNORE_STDLIB_WARNINGS_PUSH
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <utility>
N2IO_IGNORE_STDLIB_WARNINGS_POP

namespace dna3algo {

namespace impl {

Issue makeIssue(IssueCode code, n2io::UnitId unitId, const char* field) {
    Issue issue{};
    issue.code = code;
    issue.severity = Severity::Error;
    issue.unitId = unitId;
    issue.field = field;
    return issue;
}

std::size_t combineHash(std::size_t seed, std::size_t value) {
    return seed ^ (value + std::size_t{0x9e3779b9u} + (seed << 6u) + (seed >> 2u));
}

}  // namespace impl

namespace validation {

bool OwnerSet::visit(PersistentId id, const dna3algo::ObjectSlot& /*at*/) {
    if (isNull(id)) {
        return true;
    }
    if (numIds == kObjectBatch) {
        overflow = true;
        return false;
    }
    ids[numIds] = id;
    ++numIds;
    return true;
}

bool reportsWhole(IssueCode code) {
    return issueExtent(code) == ValidationExtent::Whole;
}

bool reportsPair(IssueCode code) {
    return code == IssueCode::TwistSwingOutputDuplicate || code == IssueCode::MLScatterOutputDuplicate ||
           code == IssueCode::DuplicateName || code == IssueCode::AnimatedMapChannelDuplicate;
}

bool Reporter::admitsByReference(const Issue& issue) const {
    return reportsPair(issue.code) && !isNull(issue.reference) && scope->isObjectNeeded(issue.reference);
}

bool selectsAny(const ValidationConfig& config, std::initializer_list<IssueType> kinds) {
    for (const auto kind : kinds) {
        if (config.selects(kind)) {
            return true;
        }
    }
    return false;
}

std::size_t frameIndexOf(const Context& ctx, const Frame& frame) {
    return static_cast<std::size_t>(&frame - ctx.frames.data());
}

bool unitAdmitted(const Context& ctx, const Frame& frame, n2io::UnitType type, n2io::UnitId id) {
    if (ctx.scope == nullptr) {
        return true;
    }
    const auto& admissions = ctx.admissions[frameIndexOf(ctx, frame)];
    const auto before = [](const UnitAdmission& a, const n2io::UnitKey& key) { return a.unit < key; };
    // In a file above FileVersion::latest an undeclared version span of the
    // type may precede or follow the declared one: the id is sought one
    // version span at a time.
    auto span = std::lower_bound(admissions.begin(), admissions.end(), n2io::UnitKey{type, 0u, 0u}, before);
    while (span != admissions.end() && span->unit.type == type) {
        const n2io::UnitKey key{type, span->unit.version, id};
        const auto found = std::lower_bound(span, admissions.end(), key, before);
        if (found != admissions.end() && found->unit == key) {
            return true;
        }
        span = std::partition_point(found, admissions.end(), [&key](const UnitAdmission& a) {
            return a.unit.type == key.type && a.unit.version == key.version;
        });
    }
    return false;
}

bool objectAdmitted(const Context& ctx, PersistentId id) {
    if (ctx.scope == nullptr) {
        return true;
    }
    return isNull(id) ? ctx.nullAdmitted : ctx.scope->isObjectNeeded(id);
}

PersistentId idAt(n2io::Buffer<const PersistentId> ids, LengthType ord) {
    return ord < ids.length() ? ids[ord] : PersistentId{};
}

LengthType slotOf(n2io::Buffer<const PersistentId> ids, PersistentId id) {
    const auto slot = ids.slot(id);
    if (slot < ids.length() && ids[slot] == id) {
        return slot;
    }
    if (isNull(id)) {
        return n2io::kInvalidSlot;
    }
    const auto length = ids.length();
    for (LengthType i = 0; i < length; ++i) {
        if (ids[i] == id) {
            return i;
        }
    }
    return n2io::kInvalidSlot;
}

void insertIds(PidSet& set, n2io::Buffer<const PersistentId> ids) {
    const auto length = ids.length();
    for (LengthType i = 0; i < length; ++i) {
        set.insert(ids[i]);
    }
}

bool holdsWholeAsset(const Context& ctx, std::size_t frame) {
    if (frame >= ctx.frames.size() || ctx.config.foreignReferences == ValidationConfig::Ignore) {
        return false;
    }
    for (std::size_t r = 0; ctx.refused != nullptr && r < ctx.refused->size(); ++r) {
        if (sameAsset(*(*ctx.refused)[r], *ctx.frames[frame].fragment)) {
            return false;
        }
    }
    return true;
}

namespace {

// A repeated definition is Identity's.
void collectDefinedFrame(Context& ctx, Reporter& reporter, std::uint32_t frame) {
    N2IO_UNUSED(
        impl::collectDefinedFrame(ctx, frame, [&](PersistentId id, LengthType index, std::uint32_t chunk, const char* field) {
            if (!ctx.config.selects(IssueType::Identity)) {
                return;
            }
            Issue issue = makeIssue(IssueCode::DuplicateDefinition, chunk, field);
            issue.object = id;
            issue.index = index;
            reporter.report(issue);
        }));
}

// The length of the first populated column of the unit walked.
struct HeldElement : n2io::FieldVisitor {
    n2io::Control onArrayBegin(n2io::LengthType length) override {
        numElements = length;
        return length != 0u ? n2io::Control::Stop : n2io::Control::SkipChildren;
    }

    n2io::LengthType numElements = 0u;
};

// The entries `unit` holds and, through `label`, its table: an id table
// counts its ids (the slot map of an emptied table keeps its ordinal
// directory), a keyless unit its first populated column.
LengthType numHeld(const dna3::Fragment& f, const n2io::UnitKey& unit, const char** label) {
    const n2io::ExactUnitFilter one{unit.type, unit.version, unit.id};
    bool keyed = false;
    LengthType numIds = 0u;
    auto visit = [&](const n2io::KeyTableMetadata& metadata,
                     n2io::Buffer<const n2io::PersistentId> ids,
                     n2io::Buffer<n2io::Buffer<const char>> /*names*/,
                     n2io::KeyColumns /*references*/) -> bool {
        keyed = true;
        *label = metadata.table;
        numIds = ids.length();
        return true;
    };
    N2IO_UNUSED(impl::forEachKeyTable(f, visit, &one));
    if (keyed) {
        return numIds;
    }
    *label = dna3::unitLabel(unit.type, unit.version);
    HeldElement element;
    N2IO_UNUSED(dna3::introspect(f, &element, &one));
    return element.numElements;
}

// The one walk of a frame's Partitioned units at chunks past `lodSpans`,
// reporting each admitted populated one as it goes.
struct UnitChunkScan : n2io::Enumerator {
    bool visit(n2io::Unit unit) override {
        if ((unit.flags() & n2io::flags::Unknown) != 0u || std::uint64_t{unit.id()} < reach ||
            !impl::partitionedIn(*frame->fragment, unit.type())) {
            return true;
        }
        const bool admitted = unitAdmitted(*ctx, *frame, unit.type(), unit.id());
        if (!admitted && (populated || !setless)) {
            return true;
        }
        const char* label = nullptr;
        const LengthType held = numHeld(*frame->fragment, n2io::UnitKey{unit.type(), unit.version(), unit.id()}, &label);
        populated = populated || held != 0u;
        if (admitted && held != 0u) {
            Issue issue = makeIssue(IssueCode::LODChunkBeyondDeclared, unit.id(), label);
            issue.index = held;
            reporter->report(issue);
        }
        return reporter->keepWalking();
    }

    const Context* ctx = nullptr;
    const Frame* frame = nullptr;
    Reporter* reporter = nullptr;
    std::uint64_t reach = 0u;
    // Declaring LODs and stating no set that holds one: every unit is
    // measured until one is populated.
    bool setless = false;
    bool populated = false;
};

// Whether a chunk of `lodSpans` states a LOD: a span other than the
// spelling of no LOD, one reversed (LODSetInvalid's) or past numLODs
// (LODSetBeyondDeclared's) included.
bool statesALOD(n2io::Buffer<const dna3::LODRange> lodSpans) {
    for (n2io::LengthType c = 0u; c < lodSpans.length(); ++c) {
        if (!noLOD(lodSpans[c])) {
            return true;
        }
    }
    return false;
}

// A fragment declaring LODs, stating no set that holds one and holding no
// populated Partitioned unit past `lodSpans`, whatever the scope admits, is
// LODClosure's, once.
void checkLODSetStated(const Frame& frame, const UnitChunkScan& scan, Reporter& reporter) {
    if (!scan.setless || scan.populated || !reporter.keepWalking()) {
        return;
    }
    Issue issue = makeIssue(IssueCode::LODSetAbsent, 0u, "lodSpans");
    issue.unit = "descriptor";
    issue.index = frame.numLODs;
    reporter.report(issue);
}

// A populated Partitioned unit, keyed or keyless, at a chunk past
// `lodSpans`, where no set places it and an LOD filter keeps none, is
// LODClosure's, one issue per unit.
void checkChunksDeclared(const Context& ctx, Reporter& reporter, const Frame& frame) {
    if (!ctx.config.selects(IssueType::LODClosure)) {
        return;
    }
    UnitChunkScan scan;
    scan.ctx = &ctx;
    scan.frame = &frame;
    scan.reporter = &reporter;
    scan.reach = frame.sets.numChunks();
    scan.setless = frame.numLODs != 0u && !statesALOD(frame.fragment->descriptor().lodSpans());
    if (frame.fragment->enumerate(&scan)) {
        checkLODSetStated(frame, scan, reporter);
    }
}

// The fragment's stored next-ordinal counters, read through the generic
// field walk of its metadata unit: one cell per ObjectType value.
struct OrdinalCounters : n2io::FieldVisitor {
    pma::Vector<std::uint32_t> cells;
    bool inCounters = false;
    bool framed = false;  // the metadata unit is resident: its frame arrived

    explicit OrdinalCounters(const pma::PolyAllocator<char>& alloc) :
        cells{impl::makeVec<std::uint32_t>(alloc)} {
    }

    void onUnitBegin(n2io::UnitKey) override {
        framed = true;
    }

    n2io::Control onFieldBegin(const char* name, n2io::TypeTag, n2io::FieldSemantic, n2io::RefFlags) override {
        inCounters = std::strcmp(name, "nextOrdinalByObjectType") == 0;
        return inCounters ? n2io::Control::Continue : n2io::Control::SkipChildren;
    }

    void onFieldEnd() override {
        inCounters = false;
    }

    void onU32(std::uint32_t v) override {
        if (inCounters) {
            cells.push_back(v);
        }
    }

    std::uint32_t counter(n2io::ObjectType type) const {
        return type.value < cells.size() ? cells[type.value] : n2io::kInvalidOrdinal;
    }
};

// Every own-tagged defined ordinal lies below the stored counter of its
// OWN kind, whatever table stores it; adopted ids keep foreign tags and
// consume nothing here.
void checkOrdinalCounters(const Context& ctx, Reporter& reporter, const Frame& frame) {
    if (!ctx.config.selects(IssueType::Identity)) {
        return;
    }
    const dna3::Fragment& f = *frame.fragment;
    OrdinalCounters counters{ctx.alloc};
    const n2io::ExactUnitFilter metadataUnit{dna3::units::fragmentMetadata, n2io::UnitId{0}};
    if (!dna3::introspect(f, &counters, &metadataUnit) || !counters.framed) {
        return;  // no metadata unit: nothing assigns, nothing to validate
    }
    auto visit = [&](const n2io::KeyTableMetadata& metadata,
                     n2io::Buffer<const n2io::PersistentId> ids,
                     n2io::Buffer<n2io::Buffer<const char>> /*names*/,
                     n2io::KeyColumns /*references*/) -> bool {
        if (!reporter.keepWalking()) {
            return false;
        }
        if (!unitAdmitted(ctx, frame, metadata.unit, metadata.unitId)) {
            return true;
        }
        const auto length = ids.length();
        for (n2io::LengthType i = 0; i < length; ++i) {
            const PersistentId id = ids[i];
            if (isNull(id) || id.databaseId() != f.databaseId() || id.assetId() != f.assetId() ||
                id.fragmentId() != f.fragmentId()) {
                continue;
            }
            const std::uint32_t counter = counters.counter(id.objectType());
            if (counter == n2io::kInvalidOrdinal || id.ordinal() >= counter) {
                Issue issue =
                    makeIssue(IssueCode::OrdinalCounterBehind, metadata.partitioned ? metadata.unitId : 0u, metadata.table);
                issue.object = id;
                issue.index = counter;
                reporter.report(issue);
                return reporter.keepWalking();
            }
        }
        return reporter.keepWalking();
    };
    N2IO_UNUSED(impl::forEachKeyTable(f, visit));
}

// One keyed unit's ordinalToSlot directory, read through the generic field
// walk: every mapped (ordinal, slot) cell. Every other array of the unit is
// pruned at its frame: the directory is a direct slot-map projection, never
// nested in a payload column.
struct SlotMapDirectory : n2io::FieldVisitor {
    struct Cell {
        std::uint32_t ordinal;
        n2io::LengthType slot;
    };

    pma::Vector<Cell> cells;
    bool inDirectory = false;
    std::uint32_t depth = 0;
    n2io::LengthType page = 0;
    n2io::LengthType entry = 0;

    explicit SlotMapDirectory(const pma::PolyAllocator<char>& alloc) :
        cells{impl::makeVec<Cell>(alloc)} {
    }

    n2io::Control onFieldBegin(const char* name, n2io::TypeTag, n2io::FieldSemantic, n2io::RefFlags) override {
        if (std::strcmp(name, "ordinalToSlot") == 0) {
            inDirectory = true;
            depth = 0;
        }
        return n2io::Control::Continue;
    }

    void onFieldEnd() override {
        if (inDirectory && depth == 0u) {
            inDirectory = false;
        }
    }

    n2io::Control onArrayBegin(n2io::LengthType) override {
        if (!inDirectory) {
            return n2io::Control::SkipChildren;
        }
        ++depth;
        return n2io::Control::Continue;
    }

    void onArrayEnd() override {
        if (inDirectory) {
            --depth;
        }
    }

    void onArrayIndex(n2io::LengthType index) override {
        if (!inDirectory) {
            return;
        }
        if (depth == 1u) {
            page = index;
        } else if (depth == 2u) {
            entry = index;
        }
    }

    void onU64(std::uint64_t v) override {
        if (inDirectory && depth == 2u) {
            const auto ordinal = static_cast<std::uint32_t>((page << n2io::kSlotMapPageBits) + entry);
            cells.push_back(Cell{ordinal, v});
        }
    }
};

// A keyed table's ids and the identity space its keys belong to: the
// fragment's, of the type the table assigns.
struct KeyTable {
    const n2io::KeyTableMetadata& metadata;
    n2io::Buffer<const PersistentId> ids;
    n2io::IdSpace space;
};

// Every mapped ordinal leads to a slot holding the fragment's own id of
// that ordinal: the keyed lookup's answer.
bool checkMappedCells(Reporter& reporter, const KeyTable& table, const SlotMapDirectory& directory) {
    const auto length = table.ids.length();
    for (std::size_t c = 0; c < directory.cells.size(); ++c) {
        const auto cell = directory.cells[c];
        if (cell.slot == n2io::kInvalidSlot) {
            continue;
        }
        const PersistentId own = table.space.id(cell.ordinal);
        const PersistentId found = cell.slot < length ? table.ids[cell.slot] : PersistentId{};
        if (found == own) {
            continue;
        }
        Issue issue = makeIssue(IssueCode::SlotMapInconsistent,
                                table.metadata.partitioned ? table.metadata.unitId : 0u,
                                table.metadata.table);
        issue.object = own;
        issue.reference = found;
        issue.index = cell.slot;
        issue.subIndex = cell.ordinal;
        reporter.report(issue);
        if (!reporter.keepWalking()) {
            return false;
        }
    }
    return true;
}

// Every own-tagged id leads back to its slot and no slot is without an id;
// an id of another space is a Warning: no keyed lookup reaches its entry.
bool checkKeys(Reporter& reporter, const KeyTable& table) {
    const auto ids = table.ids;
    const auto space = table.space;
    const auto length = ids.length();
    for (n2io::LengthType i = 0; i < length; ++i) {
        const PersistentId id = ids[i];
        if (!isNull(id) && id.space() == space && ids.slot(id) == i) {
            continue;
        }
        const bool outside = !isNull(id) && id.space() != space;
        Issue issue = makeIssue(outside ? IssueCode::KeyOutsideTableSpace : IssueCode::SlotMapInconsistent,
                                table.metadata.partitioned ? table.metadata.unitId : 0u,
                                table.metadata.table);
        if (outside) {
            issue.severity = Severity::Warning;
        }
        issue.object = id;
        issue.index = i;
        issue.subIndex = id.ordinal();
        reporter.report(issue);
        if (!reporter.keepWalking()) {
            return false;
        }
    }
    return true;
}

// The reverse map and the ids agree both ways. Keyed lookups trust the map
// without rechecking.
void checkSlotMaps(const Context& ctx, Reporter& reporter, const Frame& frame) {
    if (!ctx.config.selects(IssueType::Identity)) {
        return;
    }
    const dna3::Fragment& f = *frame.fragment;
    auto visit = [&](const n2io::KeyTableMetadata& metadata,
                     n2io::Buffer<const n2io::PersistentId> ids,
                     n2io::Buffer<n2io::Buffer<const char>> /*names*/,
                     n2io::KeyColumns /*references*/) -> bool {
        if (!reporter.keepWalking()) {
            return false;
        }
        if (!unitAdmitted(ctx, frame, metadata.unit, metadata.unitId)) {
            return true;
        }
        SlotMapDirectory directory{ctx.alloc};
        const n2io::ExactUnitFilter filter{metadata.unit, n2io::UnitId{metadata.unitId}};
        if (dna3::introspect(f, &directory, &filter).status != dna3::Status::Ok) {
            return reporter.keepWalking();
        }
        const KeyTable table{metadata, ids, n2io::IdSpace::make(f.databaseId(), f.assetId(), f.fragmentId(), metadata.assigns)};
        return checkMappedCells(reporter, table, directory) && checkKeys(reporter, table) && reporter.keepWalking();
    };
    N2IO_UNUSED(impl::forEachKeyTable(f, visit));
}

void collectDefined(Context& ctx, Reporter& reporter) {
    for (std::size_t frame = 0; frame < ctx.frames.size() && reporter.keepWalking(); ++frame) {
        const dna3::Fragment& f = *ctx.frames[frame].fragment;
        reporter.setFrame(f);
        collectDefinedFrame(ctx, reporter, static_cast<std::uint32_t>(frame));
        checkChunksDeclared(ctx, reporter, ctx.frames[frame]);
        checkOrdinalCounters(ctx, reporter, ctx.frames[frame]);
        checkSlotMaps(ctx, reporter, ctx.frames[frame]);
    }
}

// Every defined id -> its activity, derived from the table and unit that
// define it; an id defined twice keeps its last entry's, slot ascending.
ActivityMap collectActivity(const Context& ctx) {
    auto activities = impl::makeHashed<ActivityMap>(ctx.alloc);
    for (std::size_t fx = 0; fx < ctx.frames.size(); ++fx) {
        const Frame& frame = ctx.frames[fx];
        auto visit = [&](const n2io::KeyTableMetadata& metadata,
                         const n2io::Buffer<const n2io::PersistentId>& ids,
                         const n2io::Buffer<n2io::Buffer<const char>>& /*names*/,
                         const n2io::KeyColumns& /*references*/) -> bool {
            const n2io::UnitId unit = metadata.partitioned ? metadata.unitId : n2io::UnitId{0u};
            const dna3::LODSet set = impl::lodSetOf(frame.sets, metadata.partitioned, unit);
            const ObjectActivity activity{unit, set};
            for (LengthType slot = 0u; slot < ids.length(); ++slot) {
                if (!isNull(ids[slot])) {
                    const auto inserted = activities.emplace(ids[slot], activity);
                    if (!inserted.second) {
                        inserted.first->second = activity;
                    }
                }
            }
            return true;
        };
        N2IO_UNUSED(impl::forEachKeyTable(*frame.fragment, visit));
    }
    return activities;
}

}  // namespace

const ActivityMap& Context::activity() const {
    return cachedActivity.fill(*this, &collectActivity);
}

namespace {

// The data read against the rig's coordinate system: ML transform scatter
// ops, whose per-op convention converts into the rig's.
bool readsCoordinateSystem(const Frame& frame) {
    return impl::anyTransformScatter(*frame.fragment, frame.chunkIds, [](const n2io::Proxy<const dna3::MLTransformScatter>&) {
        return true;
    });
}

bool readsTranslationMeasure(const Frame& frame) {
    return impl::anyScatterRowOf(*frame.fragment, frame.chunkIds, impl::kTranslationFamily);
}

// A rotation record a Euler reader must convert: its tags resolve to the
// Euler family and it is authored - a stored Euler tag, or a non-zero
// triple (the zero record is identity in any unit).
bool authoredEulerRecord(const dna3::JointAttribute4& tags, const tdm::fvec4& value) {
    if (impl::storesQuaternion(tags)) {
        return false;
    }
    for (std::uint32_t k = 0; k < 3u; ++k) {
        if (impl::familyHolds(impl::kEulerFamily, tags.values[k]) || value[static_cast<tdm::dim_t>(k)] != 0.0f) {
            return true;
        }
    }
    return false;
}

// Whether the fragment stores Euler rotation anywhere a reader converts
// it: a delta group, RBF solver or transform scatter row, a joint's
// neutral rotation, a split joint's rotation.
bool storesEulerRotation(const Frame& frame) {
    const dna3::Fragment& f = *frame.fragment;
    for (const auto chunk : frame.chunkIds) {
        const auto joints = f.joints(chunk);
        const auto tags = joints.neutralRotationAttributes();
        const auto rotations = joints.neutralRotations();
        const auto numJoints = rotations.length();
        for (LengthType i = 0; i < numJoints; ++i) {
            if (authoredEulerRecord(impl::tagsAt(tags, i), rotations[i])) {
                return true;
            }
        }
        const auto groups = f.deltaBlocks(chunk).blocks();
        const auto numGroups = groups.length();
        for (LengthType g = 0; g < numGroups; ++g) {
            if (impl::anyRowOf(groups[g].attributes(), impl::kEulerFamily)) {
                return true;
            }
        }
        const auto solverRows = f.rbfSolvers(chunk).attributes();
        const auto numSolvers = solverRows.length();
        for (LengthType s = 0; s < numSolvers; ++s) {
            if (impl::anyRowOf(solverRows[s], impl::kEulerFamily)) {
                return true;
            }
        }
    }
    if (impl::anyScatterRowOf(f, frame.chunkIds, impl::kEulerFamily)) {
        return true;
    }
    const auto splitTags = f.splitJoints().rotationAttributes();
    const auto splitRotations = f.splitJoints().rotations();
    const auto numSplits = splitRotations.length();
    for (LengthType i = 0; i < numSplits; ++i) {
        if (authoredEulerRecord(impl::tagsAt(splitTags, i), splitRotations[i])) {
            return true;
        }
    }
    return false;
}

// A convention field of the descriptor: its finding, whether its value is
// one a reader resolves, whether it is the unauthored one and whether the
// fragment holds data read under it - both null for a field with no
// unauthored value (rotationSequence: xyz is 0).
struct ConventionField {
    using Stored = dna3::Descriptor<dna3::ReadOnly>;

    IssueCode code;
    const char* field;
    bool (*known)(const Stored&);
    bool (*unauthored)(const Stored&);
    bool (*read)(const Frame&);
};

void checkConventionFieldsFrame(Reporter& reporter, const Frame& frame) {
    using Stored = ConventionField::Stored;
    const ConventionField fields[] = {
        {IssueCode::CoordinateSystemInvalid,
         "coordinateSystem",
         [](const Stored& stored) { return stored.coordinateSystem().valid<float>(); },
         [](const Stored& stored) { return impl::conventionUnauthored(stored.coordinateSystem()); },
         &readsCoordinateSystem},
        {IssueCode::TranslationMeasureInvalid,
         "translationMeasure",
         [](const Stored& stored) { return impl::translationMeasureKnown(stored.translationMeasure()); },
         [](const Stored& stored) { return impl::conventionUnauthored(stored.translationMeasure()); },
         &readsTranslationMeasure},
        {IssueCode::RotationConventionInvalid,
         "rotationMeasure",
         [](const Stored& stored) { return impl::rotationMeasureKnown(stored.rotationMeasure()); },
         [](const Stored& stored) { return impl::conventionUnauthored(stored.rotationMeasure()); },
         &storesEulerRotation},
        {IssueCode::RotationConventionInvalid,
         "rotationSequence",
         [](const Stored& stored) { return tdm::rot_seq_valid(stored.rotationSequence()); },
         nullptr,
         nullptr},
        {IssueCode::RotationConventionInvalid,
         "rotationSigns",
         [](const Stored& stored) { return impl::rotationSignsKnown(stored.rotationSigns()); },
         [](const Stored& stored) { return impl::conventionUnauthored(stored.rotationSigns()); },
         &storesEulerRotation},
    };
    const auto descriptor = frame.fragment->descriptor();
    // The fields sharing a reader are asked in turn: its walk runs once.
    bool (*asked)(const Frame&) = nullptr;
    bool answer = false;
    const auto reads = [&](const ConventionField& entry) {
        if (entry.read != asked) {
            asked = entry.read;
            answer = entry.read(frame);
        }
        return answer;
    };
    for (const ConventionField& entry : fields) {
        if (!entry.known(descriptor) && (entry.unauthored == nullptr || !entry.unauthored(descriptor) || reads(entry))) {
            reporter.report(makeIssue(entry.code, 0u, entry.field));
        }
    }
}

// The first frame before `fx` that declares a numLODs; nullptr when none
// does.
const Frame* earlierNumLODsFrame(const Context& ctx, std::size_t fx) {
    for (std::size_t ax = 0; ax < fx; ++ax) {
        if (ctx.frames[ax].numLODs != 0u) {
            return &ctx.frames[ax];
        }
    }
    return nullptr;
}

// Every fragment of the asset that authors a convention agrees with its
// first authoring frame, numLODs included.
void checkDescriptorAgreement(const Context& ctx, Reporter& reporter) {
    ConventionReferences references;
    for (std::size_t fx = 0; fx < ctx.frames.size() && reporter.keepWalking(); ++fx) {
        const Frame& frame = ctx.frames[fx];
        reporter.setFrame(*frame.fragment);
        const Frame* numLODsReference = frame.numLODs != 0u ? earlierNumLODsFrame(ctx, fx) : nullptr;
        checkConventions(frame, references, numLODsReference, [&](const char* field) {
            reporter.report(makeIssue(IssueCode::DescriptorMismatch, 0u, field));
        });
    }
}

void checkDescriptor(const Context& ctx, Reporter& reporter) {
    for (std::size_t fx = 0; fx < ctx.frames.size() && reporter.keepWalking(); ++fx) {
        const dna3::Fragment& f = *ctx.frames[fx].fragment;
        reporter.setFrame(f);
        checkConventionFieldsFrame(reporter, ctx.frames[fx]);
    }
    if (ctx.frames.size() > 1u) {
        checkDescriptorAgreement(ctx, reporter);
    }
}

// The Required tags of the schemas each fragment is read under, over every
// resident unit, record and keyed entry of the set.
void checkRequiredColumns(const Context& ctx, Reporter& reporter) {
    impl::ColumnIndex index{ctx.alloc};
    N2IO_UNUSED(dna3::introspect(&index));
    for (std::size_t fx = 0; fx < ctx.frames.size() && reporter.keepWalking(); ++fx) {
        const dna3::Fragment& f = *ctx.frames[fx].fragment;
        reporter.setFrame(f);
        const Frame& frame = ctx.frames[fx];
        const auto admitted = [&](n2io::UnitType type, n2io::UnitId id) { return unitAdmitted(ctx, frame, type, id); };
        impl::checkRequiredColumns(f, index, reporter, admitted, ctx.alloc);
    }
}

// A unit nothing declares at its version - the enumeration's Unknown - of
// a type something declares is the finding. Only a file above the latest
// file version holds one: the structural gate every frame passed holds the
// others to the file version rule. The fragment's schemas are walked for
// such a unit alone, a refused walk checked by what it handed.
void checkUnitVersions(const Context& ctx, Reporter& reporter) {
    struct Scan : n2io::Enumerator {
        Scan(const dna3::Fragment& fragment_, Reporter& reporter_) :
            fragment{fragment_},
            reporter{reporter_} {
        }

        bool visit(n2io::Unit unit) override {
            if ((unit.flags() & n2io::flags::Unknown) == 0u) {
                return true;
            }
            if (!folded || unit.type() != type || unit.version() != version) {
                dna3::UnitDeclarations declarations{unit.type(), unit.version(), fragment.fileVersion()};
                N2IO_UNUSED(dna3::introspect(fragment, &declarations));
                folded = true;
                type = unit.type();
                version = unit.version();
                typeDeclared = declarations.typeDeclared;
                label = declarations.declaration.unitLabel;
            }
            if (!typeDeclared) {
                return true;
            }
            Issue issue = makeIssue(IssueCode::UnitVersionUndeclared, unit.id(), nullptr);
            issue.unit = label;
            issue.index = version;
            issue.subIndex = type;
            reporter.report(issue);
            return reporter.keepWalking();
        }

        const dna3::Fragment& fragment;
        Reporter& reporter;
        bool folded = false;
        n2io::UnitType type{};
        n2io::VersionType version{};
        bool typeDeclared = false;
        const char* label = nullptr;
    };
    for (std::size_t fx = 0; fx < ctx.frames.size() && reporter.keepWalking(); ++fx) {
        const dna3::Fragment& f = *ctx.frames[fx].fragment;
        if (f.fileVersion() <= dna3::FileVersion::latest) {
            continue;
        }
        reporter.setFrame(f);
        Scan scan{f, reporter};
        N2IO_UNUSED(f.enumerate(&scan));
    }
}

// Each unit carrying n2io::flags::Derived against the unit ids its
// fragment's other units hold, gathered by an enumeration of their own
// ahead of the check.
void checkDerivedUnitIds(const Context& ctx, Reporter& reporter) {
    struct Holders : n2io::Enumerator {
        explicit Holders(const pma::PolyAllocator<char>& alloc) :
            ids{impl::makeVec<n2io::UnitId>(alloc)} {
        }

        bool visit(n2io::Unit unit) override {
            if ((unit.flags() & n2io::flags::Derived) != 0u) {
                derived = true;
            } else if (gather) {
                ids.push_back(unit.id());
            }
            return gather || !derived;
        }

        pma::Vector<n2io::UnitId> ids;
        bool derived = false;
        bool gather = false;  // a fragment holding no Derived unit costs no allocation
    };
    struct Scan : n2io::Enumerator {
        Scan(const dna3::Fragment& fragment_, Reporter& reporter_, const pma::Vector<n2io::UnitId>& held_) :
            fragment{fragment_},
            reporter{reporter_},
            held{held_} {
        }

        bool visit(n2io::Unit unit) override {
            if ((unit.flags() & n2io::flags::Derived) == 0u || std::binary_search(held.begin(), held.end(), unit.id())) {
                return true;
            }
            dna3::UnitDeclarations declarations{unit.type(), unit.version(), fragment.fileVersion()};
            N2IO_UNUSED(dna3::introspect(fragment, &declarations));
            Issue issue = makeIssue(IssueCode::DerivedUnitIdUnheld, unit.id(), nullptr);
            issue.unit = declarations.declared ? declarations.declaration.unitLabel : nullptr;
            issue.subIndex = unit.type();
            reporter.report(issue);
            return reporter.keepWalking();
        }

        const dna3::Fragment& fragment;
        Reporter& reporter;
        const pma::Vector<n2io::UnitId>& held;
    };
    for (std::size_t fx = 0; fx < ctx.frames.size() && reporter.keepWalking(); ++fx) {
        const dna3::Fragment& f = *ctx.frames[fx].fragment;
        Holders holders{ctx.alloc};
        N2IO_UNUSED(f.enumerate(&holders));
        if (!holders.derived) {
            continue;
        }
        holders.gather = true;
        N2IO_UNUSED(f.enumerate(&holders));
        std::sort(holders.ids.begin(), holders.ids.end());
        reporter.setFrame(f);
        Scan scan{f, reporter, holders.ids};
        N2IO_UNUSED(f.enumerate(&scan));
    }
}

Result validateSet(Context& ctx, Reporter& reporter) {
    checkUnitVersions(ctx, reporter);
    checkDerivedUnitIds(ctx, reporter);
    collectDefined(ctx, reporter);

    const ValidationConfig& config = ctx.config;
    using K = IssueType;
    if (config.selects(K::LODClosure)) {
        checkLODSets(ctx, reporter);
    }
    if (selectsAny(config, {K::References, K::LODClosure, K::Values})) {
        checkReferences(ctx, reporter);
    }
    if (config.selects(K::Shapes)) {
        checkRequiredColumns(ctx, reporter);
    }
    if (config.selects(K::Conventions)) {
        checkDescriptor(ctx, reporter);
    }
    if (selectsAny(config, {K::References, K::Shapes, K::Values, K::Uniqueness})) {
        checkDeltaGroups(ctx, reporter);
    }
    if (config.selects(K::Hierarchy)) {
        checkJointHierarchy(ctx, reporter);
    }
    if (config.selects(K::Symmetry)) {
        checkJointSymmetries(ctx, reporter);
    }
    if (selectsAny(config, {K::Shapes, K::Values, K::Symmetry})) {
        checkMeshSymmetries(ctx, reporter);
    }
    if (config.selects(K::Values)) {
        checkValueRanges(ctx, reporter);
    }
    if (selectsAny(config, {K::Shapes, K::Values, K::Coverage})) {
        checkExpressions(ctx, reporter);
    }
    if (config.selects(K::Graphs)) {
        checkExpressionGraph(ctx, reporter);
    }
    if (config.selects(K::Coverage)) {
        checkOwnership(ctx, reporter);
    }
    if (config.selects(K::Writers)) {
        checkWriters(ctx, reporter);
        checkJointRotationWriters(ctx, reporter);
    }
    if (selectsAny(config, {K::Values, K::Graphs})) {
        checkMLOperations(ctx, reporter);
    }
    if (selectsAny(config, {K::Shapes, K::Values})) {
        checkMLNetworkShapes(ctx, reporter);
    }
    if (selectsAny(config, {K::References, K::Coverage})) {
        checkMLConfigurations(ctx, reporter);
    }
    if (selectsAny(config, {K::Shapes, K::Graphs})) {
        checkMLOperationRoles(ctx, reporter);
    }
    if (config.selects(K::Shapes)) {
        checkMLWeightedSumShapes(ctx, reporter);
    }
    if (config.selects(K::Values)) {
        checkMLScatterSources(ctx, reporter);
    }
    if (selectsAny(config, {K::Shapes, K::Values, K::Conventions})) {
        checkMLTransformScatters(ctx, reporter);
    }
    if (config.selects(K::Writers)) {
        checkMLScatterOutputs(ctx, reporter);
    }
    if (config.selects(K::Graphs)) {
        checkMLControlCycles(ctx, reporter);
    }
    if (selectsAny(
            config,
            {K::References, K::Values, K::Uniqueness, K::Hierarchy, K::Symmetry, K::Conventions, K::Coverage, K::LODClosure})) {
        checkParts(ctx, reporter);
    }
    if (selectsAny(config, {K::References, K::Values, K::Uniqueness, K::Coverage, K::Identity})) {
        checkRecords(ctx, reporter);
    }
    if (selectsAny(config, {K::Values, K::Uniqueness})) {
        checkExternalObjects(ctx, reporter);
    }
    if (selectsAny(config, {K::References, K::Values, K::Uniqueness})) {
        checkVocabularies(ctx, reporter);
    }
    if (selectsAny(config, {K::Shapes, K::Values, K::Uniqueness, K::Graphs, K::Writers})) {
        checkRBFSolvers(ctx, reporter);
    }
    if (config.selects(K::Graphs)) {
        checkEvaluationDependencyCycles(ctx, reporter);
    }
    if (selectsAny(config, {K::Shapes, K::Values, K::Uniqueness, K::Writers})) {
        checkTwistSwing(ctx, reporter);
    }
    if (selectsAny(config, {K::References, K::Shapes, K::Values, K::Writers})) {
        checkConstraints(ctx, reporter);
    }
    if (config.selects(K::Graphs)) {
        checkPSDTopology(ctx, reporter);
        checkPSDControlChains(ctx, reporter);
    }
    if (config.selects(K::Writers)) {
        checkAnimatedMapWriters(ctx, reporter);
    }
    if (selectsAny(config, {K::References, K::Shapes, K::Values, K::Uniqueness, K::Coverage})) {
        checkGeometry(ctx, reporter);
    }
    if (config.selects(K::Values)) {
        checkNonFinite(ctx, reporter);
    }
    if (config.selects(K::Coverage)) {
        checkControls(ctx, reporter);
    }
    if (selectsAny(config, {K::LODClosure, K::Uniqueness})) {
        checkGUIToRawMappings(ctx, reporter);
    }
    if (config.selects(K::References)) {
        checkControlReferences(ctx, reporter);
    }
    if (config.selects(K::Identity)) {
        checkDuplicateNames(ctx, reporter);
    }
    checkPSDStepsByPosition(ctx, reporter);

    return reporter.result();
}

}  // namespace

}  // namespace validation

namespace {

using impl::isNull;
using impl::ObjectSlot;
using impl::PidSet;
using n2io::LengthType;
using n2io::PersistentId;
using validation::checkCompositions;
using validation::Context;
using validation::makeIssue;
using validation::Reporter;
using validation::sameAsset;
using validation::selectsAny;
using validation::UnitAdmission;
using validation::validateSet;

}  // namespace

IssueSink::~IssueSink() = default;

ValidationScope::~ValidationScope() = default;

namespace impl {

// A listed type with the schema's verdict on it, read once at
// construction: the version the schema declares it Singleton at, or
// kNoSingletonVersion for a partitioned or undeclared type.
constexpr std::uint32_t kNoSingletonVersion = 0xFFFFFFFFu;

struct ListedUnitType {
    n2io::UnitType type;
    std::uint32_t singletonVersion;
};

}  // namespace impl

namespace {

struct SingletonCensus : n2io::SchemaVisitor {
    pma::Vector<impl::ListedUnitType>* listed;

    void onUnitBegin(const n2io::UnitMetadata& metadata) override {
        if ((metadata.flags & n2io::flags::Partitioned) != 0u) {
            return;
        }
        for (auto& entry : *listed) {
            if (entry.type == metadata.type) {
                entry.singletonVersion = metadata.version;
            }
        }
    }
};

}  // namespace

struct UnitTypeScope::Impl {
    pma::Vector<impl::ListedUnitType> types;
    pma::Vector<std::uint32_t> lods;
    bool lodsListed;

    Impl(av::ArrayView<const n2io::UnitType> types_,
         av::ArrayView<const std::uint32_t> lods_,
         bool lodsListed_,
         dna3::MemoryResource* memRes) :
        types{pma::PolyAllocator<impl::ListedUnitType>{memRes}},
        lods{lods_.begin(), lods_.end(), pma::PolyAllocator<std::uint32_t>{memRes}},
        lodsListed{lodsListed_} {
        types.reserve(types_.size());
        for (const auto type : types_) {
            types.push_back(impl::ListedUnitType{type, impl::kNoSingletonVersion});
        }
        SingletonCensus census;
        census.listed = &types;
        N2IO_UNUSED(dna3::introspect(&census));
    }

    const impl::ListedUnitType* find(n2io::UnitType type) const {
        for (const auto& entry : types) {
            if (entry.type == type) {
                return &entry;
            }
        }
        return nullptr;
    }

    // Whether a unit of (type, version) at an id first..last is in scope.
    bool holds(n2io::UnitType type, n2io::VersionType version, n2io::UnitId first, n2io::UnitId last) const {
        const impl::ListedUnitType* listed = find(type);
        if (listed == nullptr) {
            return false;
        }
        if (!lodsListed || listed->singletonVersion == version) {
            return true;
        }
        for (const auto unitId : lods) {
            if (first <= unitId && unitId <= last) {
                return true;
            }
        }
        return false;
    }
};

UnitTypeScope::UnitTypeScope(av::ArrayView<const n2io::UnitType> types, dna3::MemoryResource* memRes) :
    pImpl{dna3::makeScoped(dna3::PolyAllocatorCreate<Impl>{memRes},
                           dna3::PolyAllocatorDestroy<Impl>{memRes},
                           types,
                           av::ArrayView<const std::uint32_t>{},
                           false,
                           memRes)} {
}

UnitTypeScope::UnitTypeScope(av::ArrayView<const n2io::UnitType> types,
                             av::ArrayView<const std::uint32_t> lods,
                             dna3::MemoryResource* memRes) :
    pImpl{dna3::makeScoped(dna3::PolyAllocatorCreate<Impl>{memRes},
                           dna3::PolyAllocatorDestroy<Impl>{memRes},
                           types,
                           lods,
                           true,
                           memRes)} {
}

UnitTypeScope::UnitTypeScope(UnitTypeScope&&) noexcept = default;
UnitTypeScope& UnitTypeScope::operator=(UnitTypeScope&&) noexcept = default;
UnitTypeScope::~UnitTypeScope() = default;

bool UnitTypeScope::isUnitNeeded(const n2io::UnitQuery& unit, const n2io::FilterContext* /*context*/) const {
    return pImpl->holds(unit.type, unit.version, unit.id, unit.id);
}

bool UnitTypeScope::isUnitRangeNeeded(const n2io::UnitRangeQuery& range, const n2io::FilterContext* /*context*/) const {
    return pImpl->holds(range.type, range.version, range.first, range.last);
}

bool UnitTypeScope::isObjectNeeded(PersistentId /*id*/) const {
    return true;
}

Result UnitTypeScope::enumerateObjects(ObjectEnumerator* sink) const {
    return Result{sink == nullptr ? Status::NullArgument : Status::Incomplete, 0u};
}

struct SelectionScope::Impl {
    PidSet members;

    explicit Impl(dna3::MemoryResource* memRes) :
        members{impl::makeHashed<PidSet>(pma::PolyAllocator<char>{memRes})} {
    }

    void insert(PersistentId id) {
        if (!isNull(id)) {
            members.insert(id);
        }
    }
};

SelectionScope::SelectionScope(const Selection& selection, dna3::MemoryResource* memRes) :
    pImpl{dna3::makeScoped(dna3::PolyAllocatorCreate<Impl>{memRes}, dna3::PolyAllocatorDestroy<Impl>{memRes}, memRes)} {
    for (const auto& id : SelectionAccess::members(selection)) {
        pImpl->insert(id);
    }
}

SelectionScope::SelectionScope(av::ArrayView<const PersistentId> ids, dna3::MemoryResource* memRes) :
    pImpl{dna3::makeScoped(dna3::PolyAllocatorCreate<Impl>{memRes}, dna3::PolyAllocatorDestroy<Impl>{memRes}, memRes)} {
    for (const auto& id : ids) {
        pImpl->insert(id);
    }
}

SelectionScope::SelectionScope(SelectionScope&&) noexcept = default;
SelectionScope& SelectionScope::operator=(SelectionScope&&) noexcept = default;
SelectionScope::~SelectionScope() = default;

bool SelectionScope::isUnitNeeded(const n2io::UnitQuery& /*unit*/, const n2io::FilterContext* /*context*/) const {
    return true;
}

bool SelectionScope::isUnitRangeNeeded(const n2io::UnitRangeQuery& /*range*/, const n2io::FilterContext* /*context*/) const {
    return true;
}

bool SelectionScope::isObjectNeeded(PersistentId id) const {
    return pImpl->members.count(id) != 0u;
}

Result SelectionScope::enumerateObjects(ObjectEnumerator* sink) const {
    if (sink == nullptr) {
        return Result{Status::NullArgument, 0u};
    }
    impl::Delivery delivery;
    for (const auto& id : pImpl->members) {
        ++delivery.delivered;
        if (!sink->visit(id, dna3algo::ObjectSlot{0u, n2io::kInvalidSlot})) {
            delivery.stopped = true;
            break;
        }
    }
    return delivery.verdict();
}

namespace {

const ValidationConfig kDefaultValidationConfig{};

const ValidationConfig& configOf(const ValidationConfig* config) {
    return config == nullptr ? kDefaultValidationConfig : *config;
}

// Unit interiors are only safe to read past the UnitLayout gate, asked
// with the tiers it reads through: the fragment's bytes may have changed
// since their load, and the IndexTable tier answers the file version rule
// and an extension's refused schema walk. Failure reports StructuralInvalid
// through the call's Reporter and excludes the fragment from the semantic
// walk, whose table reads so meet no diverged table and drop their verdict.
bool structurallyGated(const dna3::Fragment& fragment, Reporter& reporter) {
    if (fragment.validate(dna3::ValidationTier::Structural)) {
        return true;
    }
    reporter.setFrame(fragment);
    Issue issue{};
    issue.code = IssueCode::StructuralInvalid;
    issue.severity = Severity::Error;
    reporter.report(issue);
    reporter.clearFrame();
    return false;
}

// The resident units of every frame the scope keeps, asked once per unit
// as the loader asks its filter; InvalidConfig when the scope admits
// nothing: no resident unit of the set, or - enumerating - no object.
Status admitsSomething(Context& ctx) {
    struct Scan : n2io::Enumerator {
        pma::Vector<UnitAdmission>* units = nullptr;
        bool any = false;

        bool visit(n2io::Unit unit) override {
            if (unit.status() != n2io::UnitStatus::Ready) {
                return true;
            }
            any = true;
            if (units != nullptr) {
                const n2io::UnitKey key{unit.type(), unit.version(), unit.id()};
                assert((units->empty() || units->back().unit < key) && "admissions out of key order");
                units->push_back(UnitAdmission{key});
                return true;
            }
            return false;
        }
    };
    bool anyAdmitted = false;
    ctx.admissions.reserve(ctx.frames.size());
    for (std::size_t fx = 0; fx < ctx.frames.size(); ++fx) {
        ctx.admissions.push_back(impl::makeVec<UnitAdmission>(ctx.alloc));
        Scan admitted;
        admitted.units = &ctx.admissions.back();
        const bool walked = ctx.frames[fx].fragment->enumerate(&admitted, ctx.scope);
        // The Structural gate refuses a fragment whose statement is not held
        // - a Descriptor not Ready, a record past its bytes - ahead of the scope.
        assert(walked && "validate asked its scope over a statement not held");
        N2IO_UNUSED(walked);
        anyAdmitted = anyAdmitted || admitted.any;
    }
    if (!anyAdmitted) {
        for (std::size_t fx = 0; fx < ctx.frames.size(); ++fx) {
            Scan resident;
            ctx.frames[fx].fragment->enumerate(&resident);
            if (resident.any) {
                return Status::InvalidConfig;
            }
        }
    }
    struct First : ObjectEnumerator {
        bool any = false;

        bool visit(PersistentId /*id*/, const dna3algo::ObjectSlot& /*at*/) override {
            any = true;
            return false;
        }
    };
    First first;
    return ctx.scope->enumerateObjects(&first).status != Status::Ok || first.any || ctx.nullAdmitted ? Status::Ok
                                                                                                     : Status::InvalidConfig;
}

// The checks across assets: a composition's, over every frame.
void validateCompositions(const Context& ctx, Reporter& reporter) {
    using K = IssueType;
    if (selectsAny(ctx.config,
                   {K::References,
                    K::Shapes,
                    K::Values,
                    K::Uniqueness,
                    K::Hierarchy,
                    K::Graphs,
                    K::Writers,
                    K::LODClosure,
                    K::Conventions})) {
        checkCompositions(ctx, reporter);
    }
}

// The frames of `whole` sharing the asset of its frame `lead`, each
// rebuilt over `asset`'s allocator with its scope verdicts.
void collectAssetFrames(const Context& whole, std::size_t lead, Context& asset) {
    const dna3::Fragment& first = *whole.frames[lead].fragment;
    for (std::size_t fx = lead; fx < whole.frames.size(); ++fx) {
        const dna3::Fragment& f = *whole.frames[fx].fragment;
        if (!sameAsset(first, f)) {
            continue;
        }
        impl::appendFrame(&asset, f);
        if (whole.scope != nullptr) {
            asset.admissions.push_back(whole.admissions[fx]);
        }
    }
}

// An id two assets' tables define: each per-asset census holds it once, so
// a later asset's FIRST sighting of an id an earlier asset defines reports
// as a second definition within an asset does, its further sightings being
// its own census's. `defined` holds each asset's census in the order of
// `leads`, asset a's frames being those of `ctx` sharing frame leads[a]'s
// asset; the earlier ids are the first asset's own census while it is the
// only earlier asset, the union of the earlier censuses after.
void checkCrossAssetDefinitions(const Context& ctx,
                                const pma::Vector<std::size_t>& leads,
                                const pma::Vector<PidSet>& defined,
                                Reporter& reporter) {
    if (defined.size() < 2u) {
        return;
    }
    if (!ctx.config.selects(IssueType::Identity)) {
        return;
    }
    auto earlierUnion = impl::makeHashed<PidSet>(ctx.alloc);
    bool unionBuilt = false;
    auto reported = impl::makeHashed<PidSet>(ctx.alloc);
    for (std::size_t a = 1; a < defined.size() && reporter.keepWalking(); ++a) {
        const dna3::Fragment& lead = *ctx.frames[leads[a]].fragment;
        const PidSet& earlier = unionBuilt ? earlierUnion : defined[0];
        reported.clear();
        for (std::size_t fx = leads[a]; fx < ctx.frames.size() && reporter.keepWalking(); ++fx) {
            const dna3::Fragment& f = *ctx.frames[fx].fragment;
            if (!sameAsset(lead, f)) {
                continue;
            }
            reporter.setFrame(f);
            auto visit = [&](const n2io::KeyTableMetadata& metadata,
                             n2io::Buffer<const PersistentId> ids,
                             n2io::Buffer<n2io::Buffer<const char>> /*names*/,
                             n2io::KeyColumns /*references*/) -> bool {
                const auto length = ids.length();
                for (LengthType i = 0; i < length && reporter.keepWalking(); ++i) {
                    if (isNull(ids[i]) || earlier.count(ids[i]) == 0u || !reported.insert(ids[i]).second) {
                        continue;
                    }
                    Issue issue =
                        makeIssue(IssueCode::DuplicateDefinition, metadata.partitioned ? metadata.unitId : 0u, metadata.table);
                    issue.object = ids[i];
                    issue.index = i;
                    reporter.report(issue);
                }
                return reporter.keepWalking();
            };
            N2IO_UNUSED(impl::forEachKeyTable(f, visit));
        }
        if (a + 1u < defined.size()) {
            if (!unionBuilt) {
                earlierUnion.insert(defined[0].begin(), defined[0].end());
                unionBuilt = true;
            }
            earlierUnion.insert(defined[a].begin(), defined[a].end());
        }
    }
}

void checkDuplicatePartitions(const Context& ctx, const dna3::DNA& dna, Reporter& reporter) {
    if (!ctx.config.selects(IssueType::Identity)) {
        return;
    }
    const auto fragments = dna.fragments();
    for (std::size_t i = 0; i < fragments.size() && reporter.keepWalking(); ++i) {
        const dna3::Fragment& f = *fragments[i];
        const auto assetId = f.assetId();
        const auto fragmentId = f.fragmentId();
        n2io::LengthType earlierHolders = 0u;
        for (std::size_t earlier = 0; earlier < i; ++earlier) {
            const dna3::Fragment& e = *fragments[earlier];
            earlierHolders += e.assetId() == assetId && e.fragmentId() == fragmentId ? 1u : 0u;
        }
        if (earlierHolders == 0u) {
            continue;
        }
        reporter.setFrame(f);
        Issue issue = makeIssue(IssueCode::DuplicatePartition, 0u, nullptr);
        issue.index = earlierHolders;
        reporter.report(issue);
    }
}

// Each asset checked alone over a Context of its own frames, in the order
// of the assets' first frames, its census of defined ids alone outliving
// it; one asset is checked over `ctx` itself. The cross-asset checks
// follow over `ctx`.
Result validateFrames(Context& ctx, Reporter& reporter) {
    const Status admitted = ctx.scope != nullptr ? admitsSomething(ctx) : Status::Ok;
    if (admitted != Status::Ok) {
        return Result{admitted, reporter.result().data};
    }
    auto leads = impl::makeVec<std::size_t>(ctx.alloc);
    for (std::size_t fx = 0; fx < ctx.frames.size(); ++fx) {
        std::size_t a = 0;
        while (a < leads.size() && !sameAsset(*ctx.frames[leads[a]].fragment, *ctx.frames[fx].fragment)) {
            ++a;
        }
        if (a == leads.size()) {
            leads.push_back(fx);
        }
    }
    if (leads.size() <= 1u) {
        N2IO_UNUSED(validateSet(ctx, reporter));
    } else {
        auto defined = impl::makeVec<PidSet>(ctx.alloc);
        defined.reserve(leads.size());
        for (std::size_t a = 0; a < leads.size() && reporter.keepWalking(); ++a) {
            Context asset{ctx.config, reporter, ctx.alloc.getMemoryResource()};
            asset.refused = ctx.refused;
            collectAssetFrames(ctx, leads[a], asset);
            N2IO_UNUSED(validateSet(asset, reporter));
            defined.push_back(std::move(asset.defined));
        }
        if (reporter.keepWalking()) {
            checkCrossAssetDefinitions(ctx, leads, defined, reporter);
        }
    }
    if (reporter.keepWalking()) {
        validateCompositions(ctx, reporter);
    }
    return reporter.result();
}

}  // namespace

Result validate(const dna3::Fragment& fragment,
                const ValidationConfig* config,
                const ValidationScope* scope,
                IssueSink* sink,
                dna3::MemoryResource* memRes) {
    const ValidationConfig& cfg = configOf(config);
    Reporter reporter{cfg, sink, scope};
    if (!structurallyGated(fragment, reporter)) {
        return reporter.result();
    }
    Context ctx{cfg, reporter, memRes};
    impl::appendFrame(&ctx, fragment);
    return validateFrames(ctx, reporter);
}

Result validate(const dna3::DNA& dna,
                const ValidationConfig* config,
                const ValidationScope* scope,
                IssueSink* sink,
                dna3::MemoryResource* memRes) {
    const ValidationConfig& cfg = configOf(config);
    Reporter reporter{cfg, sink, scope};
    Context ctx{cfg, reporter, memRes};
    auto refused = impl::makeVec<const dna3::Fragment*>(ctx.alloc);
    ctx.refused = &refused;
    const auto fragments = dna.fragments();
    ctx.frames.reserve(fragments.size());
    for (std::size_t i = 0; i < fragments.size() && reporter.keepWalking(); ++i) {
        if (structurallyGated(*fragments[i], reporter)) {
            impl::appendFrame(&ctx, *fragments[i]);
        } else {
            refused.push_back(fragments[i]);
        }
    }
    if (!reporter.keepWalking()) {
        return reporter.result();
    }
    const Result checked = validateFrames(ctx, reporter);
    if (checked.status == Status::InvalidConfig) {
        return checked;
    }
    checkDuplicatePartitions(ctx, dna, reporter);
    return reporter.result();
}

const char* issueCodeName(IssueCode code) {
    switch (code) {
    case IssueCode::DanglingReference:
        return "DanglingReference";
    case IssueCode::ReferenceTargetMismatch:
        return "ReferenceTargetMismatch";
    case IssueCode::ReferenceForeignAsset:
        return "ReferenceForeignAsset";
    case IssueCode::RequiredReferenceNull:
        return "RequiredReferenceNull";
    case IssueCode::RequiredColumnAbsent:
        return "RequiredColumnAbsent";
    case IssueCode::StructuralInvalid:
        return "StructuralInvalid";
    case IssueCode::UnitVersionUndeclared:
        return "UnitVersionUndeclared";
    case IssueCode::DerivedUnitIdUnheld:
        return "DerivedUnitIdUnheld";
    case IssueCode::UnknownDeltaGroupAttribute:
        return "UnknownDeltaGroupAttribute";
    case IssueCode::DeltaGroupDuplicateRow:
        return "DeltaGroupDuplicateRow";
    case IssueCode::DeltaGroupDuplicateBlock:
        return "DeltaGroupDuplicateBlock";
    case IssueCode::DeltaGroupDuplicateColumn:
        return "DeltaGroupDuplicateColumn";
    case IssueCode::DeltaRowRepresentationMismatch:
        return "DeltaRowRepresentationMismatch";
    case IssueCode::DeltaGroupComponentRowsSplit:
        return "DeltaGroupComponentRowsSplit";
    case IssueCode::NumJointHierarchyRoots:
        return "NumJointHierarchyRoots";
    case IssueCode::JointSymmetrySideInvalid:
        return "JointSymmetrySideInvalid";
    case IssueCode::JointSymmetryNotReciprocal:
        return "JointSymmetryNotReciprocal";
    case IssueCode::NumMeshSymmetryVertices:
        return "NumMeshSymmetryVertices";
    case IssueCode::MeshSymmetryPairingRange:
        return "MeshSymmetryPairingRange";
    case IssueCode::MeshSymmetrySideInvalid:
        return "MeshSymmetrySideInvalid";
    case IssueCode::MeshSymmetryNotReciprocal:
        return "MeshSymmetryNotReciprocal";
    case IssueCode::SplitJointMultiplierRange:
        return "SplitJointMultiplierRange";
    case IssueCode::SplitMapWeightRange:
        return "SplitMapWeightRange";
    case IssueCode::NonUnitQuaternion:
        return "NonUnitQuaternion";
    case IssueCode::NeutralAttributeInvalid:
        return "NeutralAttributeInvalid";
    case IssueCode::ExpressionFunctionShape:
        return "ExpressionFunctionShape";
    case IssueCode::OwnershipListing:
        return "OwnershipListing";
    case IssueCode::ExpressionWithoutValueSource:
        return "ExpressionWithoutValueSource";
    case IssueCode::ExpressionTypeInvalid:
        return "ExpressionTypeInvalid";
    case IssueCode::ExpressionDrivingControlDuplicate:
        return "ExpressionDrivingControlDuplicate";
    case IssueCode::ExpressionOrphan:
        return "ExpressionOrphan";
    case IssueCode::RBFRotationRowsIncomplete:
        return "RBFRotationRowsIncomplete";
    case IssueCode::RBFAutomaticRadiusUndefined:
        return "RBFAutomaticRadiusUndefined";
    case IssueCode::RBFAutomaticRadiusDegenerate:
        return "RBFAutomaticRadiusDegenerate";
    case IssueCode::RBFPoseTargetsAllEqual:
        return "RBFPoseTargetsAllEqual";
    case IssueCode::RBFRadiusNotPositive:
        return "RBFRadiusNotPositive";
    case IssueCode::RBFSolverConfigInvalid:
        return "RBFSolverConfigInvalid";
    case IssueCode::RBFSolverOutputDuplicate:
        return "RBFSolverOutputDuplicate";
    case IssueCode::EvaluationDependencyCycle:
        return "EvaluationDependencyCycle";
    case IssueCode::NumRBFSolverPoses:
        return "NumRBFSolverPoses";
    case IssueCode::TwistFormInvalid:
        return "TwistFormInvalid";
    case IssueCode::SwingFormInvalid:
        return "SwingFormInvalid";
    case IssueCode::TwistAxisInvalid:
        return "TwistAxisInvalid";
    case IssueCode::SwingAxisInvalid:
        return "SwingAxisInvalid";
    case IssueCode::TwistOutputNotDistinct:
        return "TwistOutputNotDistinct";
    case IssueCode::SwingOutputNotDistinct:
        return "SwingOutputNotDistinct";
    case IssueCode::NumTwistInputs:
        return "NumTwistInputs";
    case IssueCode::NumSwingInputs:
        return "NumSwingInputs";
    case IssueCode::TwistSwingOutputDuplicate:
        return "TwistSwingOutputDuplicate";
    case IssueCode::PSDDefinitionFunctionType:
        return "PSDDefinitionFunctionType";
    case IssueCode::PSDControlOutputType:
        return "PSDControlOutputType";
    case IssueCode::PSDControlDependencyChain:
        return "PSDControlDependencyChain";
    case IssueCode::AnimatedMapOutputDuplicate:
        return "AnimatedMapOutputDuplicate";
    case IssueCode::CoordinateSystemInvalid:
        return "CoordinateSystemInvalid";
    case IssueCode::TranslationMeasureInvalid:
        return "TranslationMeasureInvalid";
    case IssueCode::RotationConventionInvalid:
        return "RotationConventionInvalid";
    case IssueCode::DescriptorMismatch:
        return "DescriptorMismatch";
    case IssueCode::DuplicateDefinition:
        return "DuplicateDefinition";
    case IssueCode::DuplicatePartition:
        return "DuplicatePartition";
    case IssueCode::DuplicateWriter:
        return "DuplicateWriter";
    case IssueCode::JointRotationWritersUnordered:
        return "JointRotationWritersUnordered";
    case IssueCode::OrdinalCounterBehind:
        return "OrdinalCounterBehind";
    case IssueCode::SlotMapInconsistent:
        return "SlotMapInconsistent";
    case IssueCode::JointHierarchyUnreachable:
        return "JointHierarchyUnreachable";
    case IssueCode::ExpressionGraphCycle:
        return "ExpressionGraphCycle";
    case IssueCode::MLOperationDependencyCycle:
        return "MLOperationDependencyCycle";
    case IssueCode::MLOperationControlCycle:
        return "MLOperationControlCycle";
    case IssueCode::MLOperationTypeInvalid:
        return "MLOperationTypeInvalid";
    case IssueCode::MLOperationConfigurationMissing:
        return "MLOperationConfigurationMissing";
    case IssueCode::MLOperationConfigurationDuplicate:
        return "MLOperationConfigurationDuplicate";
    case IssueCode::MLOperationConfigurationOwnerInvalid:
        return "MLOperationConfigurationOwnerInvalid";
    case IssueCode::MLOperationDependencyOutsideGraph:
        return "MLOperationDependencyOutsideGraph";
    case IssueCode::MLNetworkLayerShapeMismatch:
        return "MLNetworkLayerShapeMismatch";
    case IssueCode::MLWeightedSumShapeMismatch:
        return "MLWeightedSumShapeMismatch";
    case IssueCode::MLWeightedSumWidthMismatch:
        return "MLWeightedSumWidthMismatch";
    case IssueCode::MLTransformScatterConventionInvalid:
        return "MLTransformScatterConventionInvalid";
    case IssueCode::MLScatterSourceIndexRange:
        return "MLScatterSourceIndexRange";
    case IssueCode::MLScatterOutputDuplicate:
        return "MLScatterOutputDuplicate";
    case IssueCode::MLNetworkWithoutLayers:
        return "MLNetworkWithoutLayers";
    case IssueCode::MLNetworkLayerDimensionZero:
        return "MLNetworkLayerDimensionZero";
    case IssueCode::MLNetworkLayerActivationInvalid:
        return "MLNetworkLayerActivationInvalid";
    case IssueCode::MLNetworkLayerInputMismatch:
        return "MLNetworkLayerInputMismatch";
    case IssueCode::MLOperationDependencyTypeMismatch:
        return "MLOperationDependencyTypeMismatch";
    case IssueCode::NumMLScatterDependencies:
        return "NumMLScatterDependencies";
    case IssueCode::MeshGeometryColumnLength:
        return "MeshGeometryColumnLength";
    case IssueCode::MeshGeometryIndexRange:
        return "MeshGeometryIndexRange";
    case IssueCode::MeshUVSetIdInvalid:
        return "MeshUVSetIdInvalid";
    case IssueCode::ShaderInputUVSetAbsent:
        return "ShaderInputUVSetAbsent";
    case IssueCode::SkinWeightColumnLength:
        return "SkinWeightColumnLength";
    case IssueCode::SkinWeightIndexRange:
        return "SkinWeightIndexRange";
    case IssueCode::SkinWeightRange:
        return "SkinWeightRange";
    case IssueCode::SkinWeightSumNotNormalized:
        return "SkinWeightSumNotNormalized";
    case IssueCode::SkinWeightDuplicateJoint:
        return "SkinWeightDuplicateJoint";
    case IssueCode::BlendShapeTargetColumnLength:
        return "BlendShapeTargetColumnLength";
    case IssueCode::BlendShapeTargetIndexRange:
        return "BlendShapeTargetIndexRange";
    case IssueCode::MeshGeometryPoolUnpacked:
        return "MeshGeometryPoolUnpacked";
    case IssueCode::SkinWeightPoolUnpacked:
        return "SkinWeightPoolUnpacked";
    case IssueCode::BlendShapeTargetPoolUnpacked:
        return "BlendShapeTargetPoolUnpacked";
    case IssueCode::BlendShapeTargetVertexOrder:
        return "BlendShapeTargetVertexOrder";
    case IssueCode::MeshCountMismatch:
        return "MeshCountMismatch";
    case IssueCode::SplitMapMaskColumnLength:
        return "SplitMapMaskColumnLength";
    case IssueCode::NonFiniteValue:
        return "NonFiniteValue";
    case IssueCode::InactiveReferenceAtLOD:
        return "InactiveReferenceAtLOD";
    case IssueCode::AuxiliaryEntryOutsideOwnerUnit:
        return "AuxiliaryEntryOutsideOwnerUnit";
    case IssueCode::PartEntryOutsidePartFragment:
        return "PartEntryOutsidePartFragment";
    case IssueCode::GUIToRawMappingUnitMismatch:
        return "GUIToRawMappingUnitMismatch";
    case IssueCode::GUIToRawBandOverlap:
        return "GUIToRawBandOverlap";
    case IssueCode::GUIToRawRunSplit:
        return "GUIToRawRunSplit";
    case IssueCode::ObjectActiveBeyondUse:
        return "ObjectActiveBeyondUse";
    case IssueCode::PSDControlDefinitionAgreement:
        return "PSDControlDefinitionAgreement";
    case IssueCode::OrphanRawControl:
        return "OrphanRawControl";
    case IssueCode::ControlReferenceTargetMismatch:
        return "ControlReferenceTargetMismatch";
    case IssueCode::DuplicateName:
        return "DuplicateName";
    case IssueCode::LODChunkBeyondDeclared:
        return "LODChunkBeyondDeclared";
    case IssueCode::LODSetPoolUnpacked:
        return "LODSetPoolUnpacked";
    case IssueCode::LODSetBeyondDeclared:
        return "LODSetBeyondDeclared";
    case IssueCode::LODSetInvalid:
        return "LODSetInvalid";
    case IssueCode::LODSetDuplicate:
        return "LODSetDuplicate";
    case IssueCode::PartParentCycle:
        return "PartParentCycle";
    case IssueCode::PartMirrorAsymmetric:
        return "PartMirrorAsymmetric";
    case IssueCode::PartVocabularyNotOnRoot:
        return "PartVocabularyNotOnRoot";
    case IssueCode::PartMemberObjectTypeInvalid:
        return "PartMemberObjectTypeInvalid";
    case IssueCode::PartMemberObjectTypeMismatch:
        return "PartMemberObjectTypeMismatch";
    case IssueCode::PartMemberDuplicate:
        return "PartMemberDuplicate";
    case IssueCode::PartMembersUnowned:
        return "PartMembersUnowned";
    case IssueCode::PartReferenceWithoutJoints:
        return "PartReferenceWithoutJoints";
    case IssueCode::SplitJointPartAmbiguous:
        return "SplitJointPartAmbiguous";
    case IssueCode::PartMirrorSideMismatch:
        return "PartMirrorSideMismatch";
    case IssueCode::PartSideContradictsMembers:
        return "PartSideContradictsMembers";
    case IssueCode::PartSideInvalid:
        return "PartSideInvalid";
    case IssueCode::PartMemberRolesUnowned:
        return "PartMemberRolesUnowned";
    case IssueCode::PartMemberRoleUnlisted:
        return "PartMemberRoleUnlisted";
    case IssueCode::PartMemberRoleEmpty:
        return "PartMemberRoleEmpty";
    case IssueCode::PartMemberRoleTypeDuplicate:
        return "PartMemberRoleTypeDuplicate";
    case IssueCode::PartEndpointInactiveAtLOD:
        return "PartEndpointInactiveAtLOD";
    case IssueCode::CompositionChildNotRoot:
        return "CompositionChildNotRoot";
    case IssueCode::CompositionChildDuplicate:
        return "CompositionChildDuplicate";
    case IssueCode::CompositionParentOutside:
        return "CompositionParentOutside";
    case IssueCode::CompositionCycle:
        return "CompositionCycle";
    case IssueCode::CompositionFollowerOutside:
        return "CompositionFollowerOutside";
    case IssueCode::CompositionProviderOutside:
        return "CompositionProviderOutside";
    case IssueCode::CompositionFollowerCycle:
        return "CompositionFollowerCycle";
    case IssueCode::CompositionFollowerDuplicate:
        return "CompositionFollowerDuplicate";
    case IssueCode::CompositionVocabularyMismatch:
        return "CompositionVocabularyMismatch";
    case IssueCode::CompositionCorrespondenceInvalid:
        return "CompositionCorrespondenceInvalid";
    case IssueCode::CompositionLodMapInvalid:
        return "CompositionLodMapInvalid";
    case IssueCode::CompositionLodMapDefaulted:
        return "CompositionLodMapDefaulted";
    case IssueCode::PartObjectUncovered:
        return "PartObjectUncovered";
    case IssueCode::OwnedRecordExcluded:
        return "OwnedRecordExcluded";
    case IssueCode::EditReachesImmutableBacking:
        return "EditReachesImmutableBacking";
    case IssueCode::MLGatherAheadOfWriter:
        return "MLGatherAheadOfWriter";
    case IssueCode::SkinTransferMappingDuplicate:
        return "SkinTransferMappingDuplicate";
    case IssueCode::AnimatedMapChannelDuplicate:
        return "AnimatedMapChannelDuplicate";
    case IssueCode::AnimatedMapActivationDuplicate:
        return "AnimatedMapActivationDuplicate";
    case IssueCode::BindingIncomplete:
        return "BindingIncomplete";
    case IssueCode::ExpressionPhaseMeshDeformationTypeInvalid:
        return "ExpressionPhaseMeshDeformationTypeInvalid";
    case IssueCode::ExpressionPhaseMeshDeformationDuplicate:
        return "ExpressionPhaseMeshDeformationDuplicate";
    case IssueCode::MeshBlendShapeChannelMappingDuplicate:
        return "MeshBlendShapeChannelMappingDuplicate";
    case IssueCode::BlendShapeTargetChannelUnmapped:
        return "BlendShapeTargetChannelUnmapped";
    case IssueCode::MeshRegionWithoutMesh:
        return "MeshRegionWithoutMesh";
    case IssueCode::MeshRegionMaskAbsent:
        return "MeshRegionMaskAbsent";
    case IssueCode::MixRegionWithoutSet:
        return "MixRegionWithoutSet";
    case IssueCode::MixRegionSetUnused:
        return "MixRegionSetUnused";
    case IssueCode::ExternalObjectKeyEmpty:
        return "ExternalObjectKeyEmpty";
    case IssueCode::ExternalObjectKeyDuplicate:
        return "ExternalObjectKeyDuplicate";
    case IssueCode::VocabularyNameEmpty:
        return "VocabularyNameEmpty";
    case IssueCode::VocabularyDuplicate:
        return "VocabularyDuplicate";
    case IssueCode::PartTypeWithoutVocabulary:
        return "PartTypeWithoutVocabulary";
    case IssueCode::PartTypeNameEmpty:
        return "PartTypeNameEmpty";
    case IssueCode::PartTypeNameDuplicate:
        return "PartTypeNameDuplicate";
    case IssueCode::PartTypeOutsideVocabulary:
        return "PartTypeOutsideVocabulary";
    case IssueCode::PartVocabularyUndeclared:
        return "PartVocabularyUndeclared";
    case IssueCode::PartRoleWithoutVocabulary:
        return "PartRoleWithoutVocabulary";
    case IssueCode::PartRoleNameEmpty:
        return "PartRoleNameEmpty";
    case IssueCode::PartRoleNameDuplicate:
        return "PartRoleNameDuplicate";
    case IssueCode::PartRoleTypeInvalid:
        return "PartRoleTypeInvalid";
    case IssueCode::PartRoleTypeDuplicate:
        return "PartRoleTypeDuplicate";
    case IssueCode::PartMemberRoleOutsideVocabulary:
        return "PartMemberRoleOutsideVocabulary";
    case IssueCode::PartTypeConfigInvalid:
        return "PartTypeConfigInvalid";
    case IssueCode::VocabularyEntryOutside:
        return "VocabularyEntryOutside";
    case IssueCode::PartTypeOutsideVocabularyFragment:
        return "PartTypeOutsideVocabularyFragment";
    case IssueCode::PartRoleOutsideVocabularyFragment:
        return "PartRoleOutsideVocabularyFragment";
    case IssueCode::ConstraintAttributesInvalid:
        return "ConstraintAttributesInvalid";
    case IssueCode::ConstraintConfigInvalid:
        return "ConstraintConfigInvalid";
    case IssueCode::ConstraintOutputDuplicate:
        return "ConstraintOutputDuplicate";
    case IssueCode::ConstraintOutputRowDuplicate:
        return "ConstraintOutputRowDuplicate";
    case IssueCode::ConstraintAimVectorInvalid:
        return "ConstraintAimVectorInvalid";
    case IssueCode::ConstraintUpObjectAbsent:
        return "ConstraintUpObjectAbsent";
    case IssueCode::NumConstraintPathSteps:
        return "NumConstraintPathSteps";
    case IssueCode::ValueBeyondHalfFloat:
        return "ValueBeyondHalfFloat";
    case IssueCode::NumPSDStepsByPosition:
        return "NumPSDStepsByPosition";
    case IssueCode::KeyOutsideTableSpace:
        return "KeyOutsideTableSpace";
    case IssueCode::PSDCorrectiveDuplicate:
        return "PSDCorrectiveDuplicate";
    case IssueCode::PSDNestingCycle:
        return "PSDNestingCycle";
    case IssueCode::MappingBandReversed:
        return "MappingBandReversed";
    case IssueCode::RBFSolverWithoutDeltas:
        return "RBFSolverWithoutDeltas";
    case IssueCode::CompositionDoubleTransform:
        return "CompositionDoubleTransform";
    case IssueCode::CompositionEndpointUndecided:
        return "CompositionEndpointUndecided";
    case IssueCode::CompositionFollowerCorrespondence:
        return "CompositionFollowerCorrespondence";
    case IssueCode::AuxiliaryEntryDuplicate:
        return "AuxiliaryEntryDuplicate";
    case IssueCode::RBFSolverPoseDuplicate:
        return "RBFSolverPoseDuplicate";
    case IssueCode::DeltaBlockOutsideGroupFragment:
        return "DeltaBlockOutsideGroupFragment";
    case IssueCode::LODSetAbsent:
        return "LODSetAbsent";
    case IssueCode::NumMLChunkClosureReads:
        return "NumMLChunkClosureReads";
    case IssueCode::NumMLScatterReach:
        return "NumMLScatterReach";
    case IssueCode::Count:
        break;
    }
    return "InvalidIssueCode";
}

bool ValidationConfig::selects(IssueType kind) const {
    switch (kind) {
    case IssueType::References:
        return references;
    case IssueType::Identity:
        return identity;
    case IssueType::Shapes:
        return shapes;
    case IssueType::Values:
        return values;
    case IssueType::Uniqueness:
        return uniqueness;
    case IssueType::Hierarchy:
        return hierarchy;
    case IssueType::Graphs:
        return graphs;
    case IssueType::Writers:
        return writers;
    case IssueType::LODClosure:
        return lodClosure;
    case IssueType::Coverage:
        return coverage;
    case IssueType::Symmetry:
        return symmetry;
    case IssueType::Conventions:
        return conventions;
    case IssueType::Structural:
    case IssueType::Refusal:
        return true;
    case IssueType::Count:
        break;
    }
    return false;
}

IssueType issueType(IssueCode code) {
    switch (code) {
    case IssueCode::DanglingReference:
    case IssueCode::ReferenceTargetMismatch:
    case IssueCode::ReferenceForeignAsset:
    case IssueCode::RequiredReferenceNull:
    case IssueCode::MLOperationConfigurationOwnerInvalid:
    case IssueCode::ShaderInputUVSetAbsent:
    case IssueCode::ControlReferenceTargetMismatch:
    case IssueCode::PartMemberObjectTypeMismatch:
    case IssueCode::PartMembersUnowned:
    case IssueCode::PartEntryOutsidePartFragment:
    case IssueCode::DeltaBlockOutsideGroupFragment:
    case IssueCode::PartReferenceWithoutJoints:
    case IssueCode::PartMemberRolesUnowned:
    case IssueCode::PartMemberRoleUnlisted:
    case IssueCode::PartMemberRoleEmpty:
    case IssueCode::PartMemberRoleOutsideVocabulary:
    case IssueCode::CompositionParentOutside:
    case IssueCode::CompositionFollowerOutside:
    case IssueCode::CompositionProviderOutside:
    case IssueCode::MeshRegionWithoutMesh:
    case IssueCode::MeshRegionMaskAbsent:
    case IssueCode::MixRegionWithoutSet:
    case IssueCode::ConstraintUpObjectAbsent:
    case IssueCode::PartTypeWithoutVocabulary:
    case IssueCode::PartTypeOutsideVocabulary:
    case IssueCode::PartRoleWithoutVocabulary:
    case IssueCode::VocabularyEntryOutside:
    case IssueCode::PartTypeOutsideVocabularyFragment:
    case IssueCode::PartRoleOutsideVocabularyFragment:
        return IssueType::References;
    case IssueCode::DuplicateDefinition:
    case IssueCode::DuplicatePartition:
    case IssueCode::OrdinalCounterBehind:
    case IssueCode::SlotMapInconsistent:
    case IssueCode::KeyOutsideTableSpace:
    case IssueCode::DuplicateName:
    case IssueCode::AnimatedMapChannelDuplicate:
        return IssueType::Identity;
    case IssueCode::RequiredColumnAbsent:
    case IssueCode::DeltaRowRepresentationMismatch:
    case IssueCode::DeltaGroupComponentRowsSplit:
    case IssueCode::NumMeshSymmetryVertices:
    case IssueCode::ExpressionFunctionShape:
    case IssueCode::RBFRotationRowsIncomplete:
    case IssueCode::NumTwistInputs:
    case IssueCode::NumSwingInputs:
    case IssueCode::NumRBFSolverPoses:
    case IssueCode::NumConstraintPathSteps:
    case IssueCode::MLNetworkLayerShapeMismatch:
    case IssueCode::MLNetworkWithoutLayers:
    case IssueCode::MLNetworkLayerDimensionZero:
    case IssueCode::MLNetworkLayerInputMismatch:
    case IssueCode::NumMLScatterDependencies:
    case IssueCode::MLWeightedSumShapeMismatch:
    case IssueCode::MLWeightedSumWidthMismatch:
    case IssueCode::MeshGeometryColumnLength:
    case IssueCode::SplitMapMaskColumnLength:
    case IssueCode::SkinWeightColumnLength:
    case IssueCode::BlendShapeTargetColumnLength:
    case IssueCode::MeshGeometryPoolUnpacked:
    case IssueCode::SkinWeightPoolUnpacked:
    case IssueCode::BlendShapeTargetPoolUnpacked:
    case IssueCode::BlendShapeTargetVertexOrder:
    case IssueCode::MeshCountMismatch:
    case IssueCode::CompositionFollowerCorrespondence:
        return IssueType::Shapes;
    case IssueCode::UnknownDeltaGroupAttribute:
    case IssueCode::MeshSymmetryPairingRange:
    case IssueCode::SplitJointMultiplierRange:
    case IssueCode::SplitMapWeightRange:
    case IssueCode::NonUnitQuaternion:
    case IssueCode::NeutralAttributeInvalid:
    case IssueCode::ExpressionTypeInvalid:
    case IssueCode::RBFAutomaticRadiusUndefined:
    case IssueCode::RBFAutomaticRadiusDegenerate:
    case IssueCode::RBFPoseTargetsAllEqual:
    case IssueCode::RBFRadiusNotPositive:
    case IssueCode::RBFSolverConfigInvalid:
    case IssueCode::RBFSolverWithoutDeltas:
    case IssueCode::TwistFormInvalid:
    case IssueCode::SwingFormInvalid:
    case IssueCode::TwistAxisInvalid:
    case IssueCode::SwingAxisInvalid:
    case IssueCode::MLOperationTypeInvalid:
    case IssueCode::MLNetworkLayerActivationInvalid:
    case IssueCode::MLScatterSourceIndexRange:
    case IssueCode::MeshGeometryIndexRange:
    case IssueCode::SkinWeightIndexRange:
    case IssueCode::SkinWeightRange:
    case IssueCode::SkinWeightSumNotNormalized:
    case IssueCode::BlendShapeTargetIndexRange:
    case IssueCode::NonFiniteValue:
    case IssueCode::ValueBeyondHalfFloat:
    case IssueCode::MappingBandReversed:
    case IssueCode::PartMemberObjectTypeInvalid:
    case IssueCode::PartSideInvalid:
    case IssueCode::ExpressionPhaseMeshDeformationTypeInvalid:
    case IssueCode::CompositionCorrespondenceInvalid:
    case IssueCode::ConstraintAttributesInvalid:
    case IssueCode::ConstraintConfigInvalid:
    case IssueCode::ConstraintAimVectorInvalid:
    case IssueCode::ExternalObjectKeyEmpty:
    case IssueCode::VocabularyNameEmpty:
    case IssueCode::PartTypeNameEmpty:
    case IssueCode::PartRoleNameEmpty:
    case IssueCode::PartRoleTypeInvalid:
    case IssueCode::PartTypeConfigInvalid:
    case IssueCode::BindingIncomplete:
        return IssueType::Values;
    case IssueCode::DeltaGroupDuplicateRow:
    case IssueCode::DeltaGroupDuplicateBlock:
    case IssueCode::DeltaGroupDuplicateColumn:
    case IssueCode::TwistOutputNotDistinct:
    case IssueCode::SwingOutputNotDistinct:
    case IssueCode::SkinWeightDuplicateJoint:
    case IssueCode::PartMemberDuplicate:
    case IssueCode::SplitJointPartAmbiguous:
    case IssueCode::PartMemberRoleTypeDuplicate:
    case IssueCode::CompositionChildDuplicate:
    case IssueCode::CompositionFollowerDuplicate:
    case IssueCode::SkinTransferMappingDuplicate:
    case IssueCode::AnimatedMapActivationDuplicate:
    case IssueCode::GUIToRawBandOverlap:
    case IssueCode::GUIToRawRunSplit:
    case IssueCode::ExpressionPhaseMeshDeformationDuplicate:
    case IssueCode::MeshBlendShapeChannelMappingDuplicate:
    case IssueCode::ExternalObjectKeyDuplicate:
    case IssueCode::VocabularyDuplicate:
    case IssueCode::PartTypeNameDuplicate:
    case IssueCode::PartRoleNameDuplicate:
    case IssueCode::PartRoleTypeDuplicate:
    case IssueCode::AuxiliaryEntryDuplicate:
    case IssueCode::RBFSolverPoseDuplicate:
        return IssueType::Uniqueness;
    case IssueCode::NumJointHierarchyRoots:
    case IssueCode::JointHierarchyUnreachable:
    case IssueCode::PartParentCycle:
    case IssueCode::CompositionChildNotRoot:
    case IssueCode::CompositionCycle:
    case IssueCode::CompositionEndpointUndecided:
        return IssueType::Hierarchy;
    case IssueCode::PSDDefinitionFunctionType:
    case IssueCode::PSDCorrectiveDuplicate:
    case IssueCode::PSDControlOutputType:
    case IssueCode::ExpressionGraphCycle:
    case IssueCode::PSDNestingCycle:
    case IssueCode::MLOperationDependencyCycle:
    case IssueCode::MLOperationControlCycle:
    case IssueCode::EvaluationDependencyCycle:
    case IssueCode::NumMLChunkClosureReads:
    case IssueCode::NumMLScatterReach:
    case IssueCode::MLOperationDependencyOutsideGraph:
    case IssueCode::MLOperationDependencyTypeMismatch:
    case IssueCode::PSDControlDefinitionAgreement:
    case IssueCode::PSDControlDependencyChain:
    case IssueCode::CompositionFollowerCycle:
        return IssueType::Graphs;
    case IssueCode::RBFSolverOutputDuplicate:
    case IssueCode::TwistSwingOutputDuplicate:
    case IssueCode::AnimatedMapOutputDuplicate:
    case IssueCode::DuplicateWriter:
    case IssueCode::JointRotationWritersUnordered:
    case IssueCode::MLScatterOutputDuplicate:
    case IssueCode::ConstraintOutputDuplicate:
    case IssueCode::ConstraintOutputRowDuplicate:
    case IssueCode::CompositionDoubleTransform:
        return IssueType::Writers;
    case IssueCode::InactiveReferenceAtLOD:
    case IssueCode::AuxiliaryEntryOutsideOwnerUnit:
    case IssueCode::GUIToRawMappingUnitMismatch:
    case IssueCode::ObjectActiveBeyondUse:
    case IssueCode::LODChunkBeyondDeclared:
    case IssueCode::LODSetPoolUnpacked:
    case IssueCode::LODSetBeyondDeclared:
    case IssueCode::LODSetInvalid:
    case IssueCode::LODSetDuplicate:
    case IssueCode::LODSetAbsent:
    case IssueCode::PartEndpointInactiveAtLOD:
    case IssueCode::CompositionLodMapInvalid:
    case IssueCode::CompositionLodMapDefaulted:
        return IssueType::LODClosure;
    case IssueCode::OwnershipListing:
    case IssueCode::MLOperationConfigurationMissing:
    case IssueCode::MLOperationConfigurationDuplicate:
    case IssueCode::ExpressionWithoutValueSource:
    case IssueCode::ExpressionOrphan:
    case IssueCode::ExpressionDrivingControlDuplicate:
    case IssueCode::MeshUVSetIdInvalid:
    case IssueCode::OrphanRawControl:
    case IssueCode::PartObjectUncovered:
    case IssueCode::MixRegionSetUnused:
    case IssueCode::BlendShapeTargetChannelUnmapped:
        return IssueType::Coverage;
    case IssueCode::JointSymmetrySideInvalid:
    case IssueCode::JointSymmetryNotReciprocal:
    case IssueCode::MeshSymmetrySideInvalid:
    case IssueCode::MeshSymmetryNotReciprocal:
    case IssueCode::PartMirrorAsymmetric:
    case IssueCode::PartMirrorSideMismatch:
    case IssueCode::PartSideContradictsMembers:
        return IssueType::Symmetry;
    case IssueCode::CoordinateSystemInvalid:
    case IssueCode::TranslationMeasureInvalid:
    case IssueCode::RotationConventionInvalid:
    case IssueCode::DescriptorMismatch:
    case IssueCode::MLTransformScatterConventionInvalid:
    case IssueCode::PartVocabularyNotOnRoot:
    case IssueCode::PartVocabularyUndeclared:
    case IssueCode::CompositionVocabularyMismatch:
        return IssueType::Conventions;
    case IssueCode::StructuralInvalid:
    case IssueCode::UnitVersionUndeclared:
    case IssueCode::DerivedUnitIdUnheld:
    case IssueCode::NumPSDStepsByPosition:
        return IssueType::Structural;
    case IssueCode::OwnedRecordExcluded:
    case IssueCode::EditReachesImmutableBacking:
    case IssueCode::MLGatherAheadOfWriter:
        return IssueType::Refusal;
    case IssueCode::Count:
        break;
    }
    return IssueType::Count;
}

ValidationExtent issueExtent(IssueCode code) {
    switch (code) {
    case IssueCode::DanglingReference:
    case IssueCode::ReferenceTargetMismatch:
    case IssueCode::ReferenceForeignAsset:
    case IssueCode::RequiredReferenceNull:
    case IssueCode::UnknownDeltaGroupAttribute:
    case IssueCode::DeltaGroupDuplicateRow:
    case IssueCode::DeltaGroupDuplicateBlock:
    case IssueCode::DeltaGroupDuplicateColumn:
    case IssueCode::DeltaRowRepresentationMismatch:
    case IssueCode::JointSymmetrySideInvalid:
    case IssueCode::JointSymmetryNotReciprocal:
    case IssueCode::NumMeshSymmetryVertices:
    case IssueCode::MeshSymmetryPairingRange:
    case IssueCode::MeshSymmetrySideInvalid:
    case IssueCode::MeshSymmetryNotReciprocal:
    case IssueCode::SplitJointMultiplierRange:
    case IssueCode::SplitMapWeightRange:
    case IssueCode::NonUnitQuaternion:
    case IssueCode::NeutralAttributeInvalid:
    case IssueCode::ExpressionFunctionShape:
    case IssueCode::ExpressionWithoutValueSource:
    case IssueCode::ExpressionOrphan:
    case IssueCode::ExpressionTypeInvalid:
    case IssueCode::RBFRotationRowsIncomplete:
    case IssueCode::RBFAutomaticRadiusUndefined:
    case IssueCode::RBFAutomaticRadiusDegenerate:
    case IssueCode::RBFPoseTargetsAllEqual:
    case IssueCode::RBFRadiusNotPositive:
    case IssueCode::RBFSolverConfigInvalid:
    case IssueCode::RBFSolverWithoutDeltas:
    case IssueCode::TwistFormInvalid:
    case IssueCode::SwingFormInvalid:
    case IssueCode::TwistAxisInvalid:
    case IssueCode::SwingAxisInvalid:
    case IssueCode::TwistOutputNotDistinct:
    case IssueCode::SwingOutputNotDistinct:
    case IssueCode::NumTwistInputs:
    case IssueCode::NumSwingInputs:
    case IssueCode::NumRBFSolverPoses:
    case IssueCode::PSDDefinitionFunctionType:
    case IssueCode::PSDCorrectiveDuplicate:
    case IssueCode::PSDControlOutputType:
    case IssueCode::PSDControlDependencyChain:
    case IssueCode::JointHierarchyUnreachable:
    case IssueCode::MLOperationTypeInvalid:
    case IssueCode::MLOperationConfigurationMissing:
    case IssueCode::MLOperationConfigurationDuplicate:
    case IssueCode::MLOperationConfigurationOwnerInvalid:
    case IssueCode::MLOperationDependencyOutsideGraph:
    case IssueCode::MLNetworkLayerShapeMismatch:
    case IssueCode::MLNetworkWithoutLayers:
    case IssueCode::MLNetworkLayerDimensionZero:
    case IssueCode::MLNetworkLayerActivationInvalid:
    case IssueCode::MLNetworkLayerInputMismatch:
    case IssueCode::MLOperationDependencyTypeMismatch:
    case IssueCode::NumMLScatterDependencies:
    case IssueCode::MLWeightedSumShapeMismatch:
    case IssueCode::MLWeightedSumWidthMismatch:
    case IssueCode::MLTransformScatterConventionInvalid:
    case IssueCode::MLScatterSourceIndexRange:
    case IssueCode::MeshGeometryColumnLength:
    case IssueCode::SplitMapMaskColumnLength:
    case IssueCode::MeshGeometryIndexRange:
    case IssueCode::MeshUVSetIdInvalid:
    case IssueCode::ShaderInputUVSetAbsent:
    case IssueCode::SkinWeightColumnLength:
    case IssueCode::SkinWeightIndexRange:
    case IssueCode::SkinWeightRange:
    case IssueCode::SkinWeightSumNotNormalized:
    case IssueCode::SkinWeightDuplicateJoint:
    case IssueCode::BlendShapeTargetColumnLength:
    case IssueCode::BlendShapeTargetIndexRange:
    case IssueCode::MeshGeometryPoolUnpacked:
    case IssueCode::SkinWeightPoolUnpacked:
    case IssueCode::BlendShapeTargetPoolUnpacked:
    case IssueCode::BlendShapeTargetVertexOrder:
    case IssueCode::MeshCountMismatch:
    case IssueCode::NonFiniteValue:
    case IssueCode::ValueBeyondHalfFloat:
    case IssueCode::MappingBandReversed:
    case IssueCode::InactiveReferenceAtLOD:
    case IssueCode::AuxiliaryEntryOutsideOwnerUnit:
    case IssueCode::GUIToRawMappingUnitMismatch:
    case IssueCode::GUIToRawBandOverlap:
    case IssueCode::GUIToRawRunSplit:
    case IssueCode::ObjectActiveBeyondUse:
    case IssueCode::PSDControlDefinitionAgreement:
    case IssueCode::OrphanRawControl:
    case IssueCode::ControlReferenceTargetMismatch:
    case IssueCode::ExternalObjectKeyEmpty:
    case IssueCode::ExternalObjectKeyDuplicate:
    case IssueCode::VocabularyNameEmpty:
    case IssueCode::VocabularyDuplicate:
    case IssueCode::PartTypeWithoutVocabulary:
    case IssueCode::PartTypeNameEmpty:
    case IssueCode::PartTypeNameDuplicate:
    case IssueCode::PartTypeOutsideVocabulary:
    case IssueCode::PartVocabularyUndeclared:
    case IssueCode::PartRoleWithoutVocabulary:
    case IssueCode::PartRoleNameEmpty:
    case IssueCode::PartRoleNameDuplicate:
    case IssueCode::PartRoleTypeInvalid:
    case IssueCode::PartRoleTypeDuplicate:
    case IssueCode::PartMemberRoleOutsideVocabulary:
    case IssueCode::PartTypeConfigInvalid:
    case IssueCode::VocabularyEntryOutside:
    case IssueCode::PartTypeOutsideVocabularyFragment:
    case IssueCode::PartRoleOutsideVocabularyFragment:
    case IssueCode::PartParentCycle:
    case IssueCode::PartMirrorAsymmetric:
    case IssueCode::PartVocabularyNotOnRoot:
    case IssueCode::PartMemberObjectTypeInvalid:
    case IssueCode::PartMemberObjectTypeMismatch:
    case IssueCode::PartMemberDuplicate:
    case IssueCode::PartMembersUnowned:
    case IssueCode::PartEntryOutsidePartFragment:
    case IssueCode::PartReferenceWithoutJoints:
    case IssueCode::SplitJointPartAmbiguous:
    case IssueCode::PartMirrorSideMismatch:
    case IssueCode::PartSideContradictsMembers:
    case IssueCode::PartSideInvalid:
    case IssueCode::PartMemberRolesUnowned:
    case IssueCode::PartMemberRoleUnlisted:
    case IssueCode::PartMemberRoleEmpty:
    case IssueCode::PartMemberRoleTypeDuplicate:
    case IssueCode::PartEndpointInactiveAtLOD:
    case IssueCode::CompositionChildNotRoot:
    case IssueCode::CompositionChildDuplicate:
    case IssueCode::CompositionParentOutside:
    case IssueCode::CompositionCycle:
    case IssueCode::CompositionFollowerOutside:
    case IssueCode::CompositionProviderOutside:
    case IssueCode::CompositionFollowerCycle:
    case IssueCode::CompositionFollowerDuplicate:
    case IssueCode::CompositionVocabularyMismatch:
    case IssueCode::CompositionCorrespondenceInvalid:
    case IssueCode::CompositionLodMapInvalid:
    case IssueCode::CompositionLodMapDefaulted:
    case IssueCode::CompositionDoubleTransform:
    case IssueCode::CompositionEndpointUndecided:
    case IssueCode::CompositionFollowerCorrespondence:
    case IssueCode::RBFSolverPoseDuplicate:
    case IssueCode::DeltaBlockOutsideGroupFragment:
    case IssueCode::SkinTransferMappingDuplicate:
    case IssueCode::AnimatedMapActivationDuplicate:
    case IssueCode::BindingIncomplete:
    case IssueCode::ExpressionPhaseMeshDeformationTypeInvalid:
    case IssueCode::ExpressionPhaseMeshDeformationDuplicate:
    case IssueCode::MeshBlendShapeChannelMappingDuplicate:
    case IssueCode::BlendShapeTargetChannelUnmapped:
    case IssueCode::MeshRegionWithoutMesh:
    case IssueCode::MeshRegionMaskAbsent:
    case IssueCode::MixRegionWithoutSet:
    case IssueCode::MixRegionSetUnused:
    case IssueCode::ConstraintAttributesInvalid:
    case IssueCode::ConstraintConfigInvalid:
    case IssueCode::ConstraintAimVectorInvalid:
    case IssueCode::ConstraintUpObjectAbsent:
        return ValidationExtent::Entry;
    case IssueCode::RequiredColumnAbsent:
    case IssueCode::OrdinalCounterBehind:
    case IssueCode::SlotMapInconsistent:
    case IssueCode::KeyOutsideTableSpace:
    case IssueCode::LODChunkBeyondDeclared:
        return ValidationExtent::Unit;
    case IssueCode::DeltaGroupComponentRowsSplit:
    case IssueCode::NumJointHierarchyRoots:
    case IssueCode::OwnershipListing:
    case IssueCode::RBFSolverOutputDuplicate:
    case IssueCode::TwistSwingOutputDuplicate:
    case IssueCode::AnimatedMapOutputDuplicate:
    case IssueCode::ExpressionDrivingControlDuplicate:
    case IssueCode::CoordinateSystemInvalid:
    case IssueCode::TranslationMeasureInvalid:
    case IssueCode::RotationConventionInvalid:
    case IssueCode::DescriptorMismatch:
    case IssueCode::LODSetPoolUnpacked:
    case IssueCode::LODSetBeyondDeclared:
    case IssueCode::LODSetInvalid:
    case IssueCode::LODSetDuplicate:
    case IssueCode::LODSetAbsent:
    case IssueCode::DuplicateDefinition:
    case IssueCode::DuplicatePartition:
    case IssueCode::DuplicateWriter:
    case IssueCode::JointRotationWritersUnordered:
    case IssueCode::ExpressionGraphCycle:
    case IssueCode::PSDNestingCycle:
    case IssueCode::MLOperationDependencyCycle:
    case IssueCode::MLOperationControlCycle:
    case IssueCode::EvaluationDependencyCycle:
    case IssueCode::MLScatterOutputDuplicate:
    case IssueCode::ConstraintOutputDuplicate:
    case IssueCode::ConstraintOutputRowDuplicate:
    case IssueCode::NumConstraintPathSteps:
    case IssueCode::NumPSDStepsByPosition:
    case IssueCode::NumMLChunkClosureReads:
    case IssueCode::NumMLScatterReach:
    case IssueCode::DuplicateName:
    case IssueCode::AnimatedMapChannelDuplicate:
    case IssueCode::PartObjectUncovered:
    case IssueCode::OwnedRecordExcluded:
    case IssueCode::EditReachesImmutableBacking:
    case IssueCode::MLGatherAheadOfWriter:
    case IssueCode::StructuralInvalid:
    case IssueCode::UnitVersionUndeclared:
    case IssueCode::DerivedUnitIdUnheld:
    case IssueCode::AuxiliaryEntryDuplicate:
        return ValidationExtent::Whole;
    case IssueCode::Count:
        break;
    }
    return ValidationExtent::Whole;
}

const char* issueTypeName(IssueType kind) {
    switch (kind) {
    case IssueType::References:
        return "References";
    case IssueType::Identity:
        return "Identity";
    case IssueType::Shapes:
        return "Shapes";
    case IssueType::Values:
        return "Values";
    case IssueType::Uniqueness:
        return "Uniqueness";
    case IssueType::Hierarchy:
        return "Hierarchy";
    case IssueType::Graphs:
        return "Graphs";
    case IssueType::Writers:
        return "Writers";
    case IssueType::LODClosure:
        return "LODClosure";
    case IssueType::Coverage:
        return "Coverage";
    case IssueType::Symmetry:
        return "Symmetry";
    case IssueType::Conventions:
        return "Conventions";
    case IssueType::Structural:
        return "Structural";
    case IssueType::Refusal:
        return "Refusal";
    case IssueType::Count:
        break;
    }
    return "InvalidIssueType";
}
struct CollectingIssueSink::Impl {
    pma::PolyAllocator<char> alloc;
    pma::Vector<Issue> issues;
    std::uint32_t errors;
    std::uint32_t warnings;

    explicit Impl(dna3::MemoryResource* memRes) :
        alloc{memRes},
        issues{impl::makeVec<Issue>(alloc)},
        errors{0},
        warnings{0} {
    }
};

CollectingIssueSink::CollectingIssueSink(dna3::MemoryResource* memRes) :
    pImpl{dna3::makeScoped(dna3::PolyAllocatorCreate<Impl>{memRes}, dna3::PolyAllocatorDestroy<Impl>{memRes}, memRes)} {
}

CollectingIssueSink::~CollectingIssueSink() = default;

bool CollectingIssueSink::report(const Issue& issue) {
    pImpl->issues.push_back(issue);
    if (issue.severity == Severity::Error) {
        ++pImpl->errors;
    } else {
        ++pImpl->warnings;
    }
    return true;
}

av::ConstArrayView<Issue> CollectingIssueSink::issues() const {
    return av::ConstArrayView<Issue>{pImpl->issues.data(), pImpl->issues.size()};
}

std::uint32_t CollectingIssueSink::numErrors() const {
    return pImpl->errors;
}

std::uint32_t CollectingIssueSink::numWarnings() const {
    return pImpl->warnings;
}

void CollectingIssueSink::clear() {
    pImpl->issues.clear();
    pImpl->errors = 0;
    pImpl->warnings = 0;
}

}  // namespace dna3algo
