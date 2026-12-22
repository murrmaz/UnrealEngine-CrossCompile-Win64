// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "dna3algo/Validation.h"

#include "dna3algo/Analysis.h"
#include "dna3algo/ChainIndex.h"
#include "dna3algo/Common.h"
#include "dna3algo/DeltaRows.h"
#include "dna3algo/PhaseChains.h"

#include <dna3/Fragment.h>
#include <dna3/LODSets.h>
#include <dna3/Types.h>
#include <dna3/types/Objects.h>
#include <dna3/views/Descriptor.h>
#include <dna3/views/RBFPoses.h>
#include <dna3/views/RBFSolvers.h>

#include <n2io/Buffer.h>
#include <n2io/Hash.h>
#include <n2io/Macros.h>
#include <n2io/PersistentId.h>
#include <n2io/TypeDefs.h>

#include <tdm/Types.h>

N2IO_IGNORE_STDLIB_WARNINGS_PUSH
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <utility>
N2IO_IGNORE_STDLIB_WARNINGS_POP

namespace dna3algo {

namespace validation {

using n2io::LengthType;
using n2io::PersistentId;

using impl::Frame;
using impl::isNull;
using impl::ObjectSlot;
using impl::PidMap;
using impl::PidSet;

using PidToPid = pma::UnorderedMap<PersistentId, PersistentId>;
using PidToBool = pma::UnorderedMap<PersistentId, bool>;
using PidToLength = pma::UnorderedMap<PersistentId, LengthType>;
using PidToIds = pma::UnorderedMap<PersistentId, pma::Vector<PersistentId>>;
using PidToSlots = pma::UnorderedMap<PersistentId, std::uint32_t>;  // one bit per attribute tag value
using PidToUnit = pma::UnorderedMap<PersistentId, n2io::UnitId>;
using impl::combineHash;
using impl::makeIssue;
using impl::sameAsset;
using impl::sameDatabase;

// The control flavours a control cell drives through; a GUI control is none.
inline bool isDrivingControl(n2io::ObjectType type) {
    return type == dna3::objects::RawControl || type == dna3::objects::PSDControl || type == dna3::objects::MLControl ||
           type == dna3::objects::RBFControl || type == dna3::objects::ExtensionControl;
}

// A defined object's activity: the unit its entry is read at and the LODs
// that unit is active at; and its need: the greatest LOD a reference held to
// InactiveReferenceAtLOD needs the object at, once one does. The reference
// walk raises the need through the census it reads.
struct ObjectActivity {
    n2io::UnitId unit;
    dna3::LODSet set;
    mutable n2io::UnitId need;
    mutable bool needed;

    ObjectActivity(n2io::UnitId unit_, const dna3::LODSet& set_) :
        unit{unit_},
        set(set_),
        need{0u},
        needed{false} {
    }
};

using ActivityMap = pma::UnorderedMap<PersistentId, ObjectActivity>;

// A resident part: its frame, slot and authored parent.
struct PartRecord {
    std::uint32_t frame;
    LengthType slot;
    PersistentId parent;
};
using PidToPart = pma::UnorderedMap<PersistentId, PartRecord>;

// The UV sets each geometry entry carries and each shader's inputs sample,
// over the asset's fragments: an assignment may name a shader or a mesh
// another of them defines. `carried` is keyed by the mesh id as the
// vertex-length census is: a mesh's entry lives in one chunk, a second is
// DuplicateDefinition's finding.
struct UVSetUse {
    PidToIds carried;
    PidToIds sampled;
};

// The payload resident beside one mesh, keyed by the mesh as the
// vertex-length census is; a zero pool length or a false flag is no payload.
// `uvs` is the pool of the mesh's uv0 set, else of its first listed set.
struct MeshPayload {
    LengthType positions;
    LengthType faces;
    LengthType uvs;
    bool uvsResident;
    LengthType widestInfluence;
    bool skinResident;
    bool geometryResident;
    bool targetsResident;
};

using PidToMeshPayload = pma::UnorderedMap<PersistentId, MeshPayload>;

struct MeshPayloads {
    PidToMeshPayload byMesh;
    // Some mesh is named by two entries of one kind.
    bool repeated;
    // Per frame: some loaded fragment of the frame's asset holds a mapping
    // entry, so its targets have a mapping to be held to.
    pma::Vector<std::uint8_t> mappingsInAsset;
    // The channels the entries pair with each mesh, each once.
    PidToIds mappedChannels;
};

// Every ML operation of the asset by id, and every configuration row of the
// five units by the operation it names - the first row in the operation's
// own chunk, a later one there being MLOperationConfigurationDuplicate's and
// a row elsewhere MLOperationConfigurationOwnerInvalid's - each at its
// (frame, chunk, slot). A null id names nothing and indexes nothing.
struct MLIndex {
    PidMap operations;
    PidMap networks;
    PidMap gathers;
    PidMap weightedSums;
    PidMap controlScatters;
    PidMap transformScatters;
};

// Phase -> owning expression (the first lister when shared; sharing is
// OwnershipListing's subject), and per frame the expression slots of the
// lists of two phases or more, ascending: one walk over the lists fills
// both.
struct PhaseOwners {
    PidToPid owners;
    pma::Vector<pma::Vector<LengthType>> multiPhaseLists;
};

// A corrective phase's definition and the complex phase its triplet reads.
struct CorrectiveTriplet {
    ObjectSlot definition;
    PersistentId complex;
};

using PidToCorrective = pma::UnorderedMap<PersistentId, CorrectiveTriplet>;

// The phases a PSD triplet gives a role, per role - a corrective with the
// first triplet holding it, in frame order and as psdDefinitions derives
// it - and the phases some function names as an input, over the asset's
// fragments. A fragment past kMaxNumPSDStepsByPosition gives the sets its
// stated triplets alone. `holdsDefinition`: some fragment holds a PSD
// definition with an id.
struct ExpressionIndex {
    PidSet complexListed;
    PidSet targetListed;
    PidToCorrective correctiveToDefinition;
    bool holdsDefinition;
    PidSet consumed;
    // Per frame, the steps the walk by position makes over its PSD
    // definitions, and the triplets by position it visits, none past
    // kMaxNumPSDStepsByPosition.
    pma::Vector<std::uint64_t> numStepsByPosition;
    pma::Vector<pma::Vector<impl::Triplet>> tripletsByPosition;
};

// What a part's endpoints are held to, over the asset's fragments:
// `activityOf` each joint a joint table keys, the set `entryActivity`
// places its unit at - a joint two units key takes the later one's, as the
// activity census does; `coarsestOf` per part the coarsest LOD at which a
// joint of its Joint listings is active, a listing unit off its shape
// listing nothing.
using PidToActivity = pma::UnorderedMap<PersistentId, dna3::LODSet>;

struct PartJointIndex {
    PidToActivity activityOf;
    PidToUnit coarsestOf;
};

// A role entry's part and member. A key of its own, not the listing
// census's (part, member, object type) key with the type filled in: a
// second user of that set's insert stops gcc-11 inlining the census's
// (0.02% of validate on a suite rig).
struct RoleMemberKey {
    PersistentId part;
    PersistentId member;

    bool operator==(const RoleMemberKey& other) const {
        return part == other.part && member == other.member;
    }
};

struct RoleMemberKeyHash {
    std::size_t operator()(const RoleMemberKey& key) const {
        const std::hash<PersistentId> hashId;
        return combineHash(hashId(key.part), hashId(key.member));
    }
};

using RoleMemberSet = impl::Set<RoleMemberKey, RoleMemberKeyHash>;

// A role as a role entry gives it: `held` false where no validated
// fragment keys the role, whose word and type are then unread.
struct RoleRead {
    bool held;
    n2io::Buffer<const char> word;
    dna3::PartRoleType type;
};

// A joint a part's role entry gives a role.
struct JointRole {
    PersistentId joint;
    RoleRead role;
};

struct CensusSpan {
    std::size_t begin;
    std::size_t length;
};

// One part's reads the composition binding checks take, in the fragment
// holding it: its Joint role entries, `roles` of roleEntries in stored
// order, the held ones' positions in heldOrder from `roles.begin` on,
// sorted by role and stored order; its Joint listing, `listing` of
// listedJoints.
struct PartBindings {
    CensusSpan roles;
    std::size_t numHeld;
    std::size_t numPlain;
    bool repeatsAPlainRole;
    bool endpointUndecided;
    CensusSpan listing;
};

using PidToBindings = pma::UnorderedMap<PersistentId, PartBindings>;

// What the composition binding checks read of the parts: `parts` and its
// tables where CompositionEndpointUndecided or
// CompositionFollowerCorrespondence is selected, `partChains` (each part's
// authored parent chain) where CompositionDoubleTransform is.
struct CompositionCensus {
    PidToBindings parts;
    pma::Vector<JointRole> roleEntries;
    pma::Vector<std::size_t> heldOrder;
    pma::Vector<PersistentId> listedJoints;
    ChainIndex partChains;
};

CompositionCensus makeCompositionCensus(const pma::PolyAllocator<char>& alloc);

struct Context;

// A table over the Context's frames the checks read, derived on the first
// read and held for the rest of the validate call; the fragments do not
// change during the call, so nothing invalidates it.
template<class TTable>
struct Census {
    TTable table;
    bool built = false;

    explicit Census(TTable table_) :
        table(std::move(table_)) {
    }

    template<class TCollect>
    const TTable& fill(const Context& ctx, TCollect collect) {
        if (!built) {
            table = collect(ctx);
            built = true;
        }
        return table;
    }
};

// Under a scope a Whole-extent code runs whole, and the funnel passes one
// of its findings that names no object.
bool reportsWhole(IssueCode code);

// A pair code's finding names the two entries its defect stands between,
// `object` and `reference`; every pair code is Whole.
bool reportsPair(IssueCode code);

// Whether any of `kinds` is selected: the gate a check pass reporting
// codes of those kinds runs behind.
bool selectsAny(const ValidationConfig& config, std::initializer_list<IssueType> kinds);

// Tracks the Error gate and the reported count; "no sink" means
// stop-at-first-Error. Reports no-op once the walk stopped, so a sink's
// `false` never sees further reports. Every report is stamped with the
// current frame's identity (zero identity = a finding naming no fragment). The config's
// kind gate and the scope's funnel sit here, before the count and the
// Error gate: a dropped finding is one the sink never saw, so the Result
// stays what it saw. The kind gate is the one place a code's kind decides
// anything - a pass gated behind its kinds is an economy, never the rule.
class Reporter {
public:
    Reporter(const ValidationConfig& config_, IssueSink* sink_, const ValidationScope* scope_) :
        config(config_),
        sink(sink_),
        scope(scope_),
        nullAdmitted(scope_ == nullptr || scope_->isObjectNeeded(PersistentId{})) {
    }

    void setFrame(const dna3::Fragment& f) {
        assetId = f.assetId();
        fragmentId = f.fragmentId();
    }

    void clearFrame() {
        assetId = 0u;
        fragmentId = 0u;
    }

    bool admitsNull() const {
        return nullAdmitted;
    }

    const ValidationScope* scopeOf() const {
        return scope;
    }

    void report(Issue issue) {
        if (!walking || !config.selects(issueType(issue.code)) || !admits(issue)) {
            return;
        }
        issue.assetId = assetId;
        issue.fragmentId = fragmentId;
        errorFound = errorFound || (issue.severity == Severity::Error);
        ++reported;
        walking = (sink != nullptr) ? sink->report(issue) : !errorFound;
    }

    bool keepWalking() const {
        return walking;
    }

    Result result() const {
        return Result{errorFound ? Status::ValidationFailed : Status::Ok, reported};
    }

    // Whether the funnel passes a finding of `code` naming `object`.
    bool admits(IssueCode code, PersistentId object) const {
        if (scope == nullptr) {
            return true;
        }
        if (isNull(object)) {
            return nullAdmitted || reportsWhole(code);
        }
        return scope->isObjectNeeded(object);
    }

    // Whether the funnel passes `issue`: by its object, a pair code's by
    // its reference too.
    bool admits(const Issue& issue) const {
        return admits(issue.code, issue.object) || admitsByReference(issue);
    }

    // Out of line, so the reports a scope never refuses inline no more
    // than the object's question.
    bool admitsByReference(const Issue& issue) const;

private:
    const ValidationConfig& config;
    IssueSink* sink;
    const ValidationScope* scope;
    bool nullAdmitted;
    n2io::AssetId assetId = 0u;
    n2io::FragmentId fragmentId = 0u;
    n2io::SizeType reported = 0;
    bool errorFound = false;
    bool walking = true;
};

// One resident unit of a frame the scope admits, in the image's unit order
// - the order every whole-fragment walk visits units in, ascending by key,
// so unitAdmitted bisects a frame's list.
// The key carries the version, so a walk scoped to the unit bisects to its
// one IndexTable entry.
struct UnitAdmission {
    n2io::UnitKey unit;
};

// The shared ObjectIndex plus validation's own state, over the frames of
// one asset (the DNA overload's cross-asset tier reads one over every
// frame).
// `admissions` holds the resident units the scope admits per frame (empty
// without a scope); `nullAdmitted` its verdict on the ownerless entries;
// `closureChecked` whether LODClosure is selected, read per reference;
// `refused` the fragments handed to the call that the structural gate kept
// out of the frames (null: none); `needsWhole` whether the reference walk
// raises the need of every object of the asset, the units and owners the
// scope refuses included; `claimedEndpoints` the (part, joint) pairs an
// entry was found PartEndpointInactiveAtLOD's for.
// `setsChecked` is false once a fragment stating its sets reports
// LODSetPoolUnpacked or LODSetInvalid: its sets are then no lists the
// reference rule reads.
struct Context : impl::ObjectIndex {
    ValidationConfig config;
    const ValidationScope* scope;
    bool nullAdmitted;
    bool closureChecked;
    bool needsWhole = false;
    bool setsChecked = true;
    const pma::Vector<const dna3::Fragment*>* refused = nullptr;
    pma::Vector<pma::Vector<UnitAdmission>> admissions;
    RoleMemberSet claimedEndpoints;
    mutable Census<ActivityMap> cachedActivity;
    mutable Census<PidToPid> cachedJointParents;
    mutable Census<PidToPart> cachedParts;
    mutable Census<PidToPid> cachedPartTypeLists;
    mutable Census<PartJointIndex> cachedPartJointIndex;
    mutable Census<PidToLength> cachedVertexLengths;
    mutable Census<UVSetUse> cachedUVSetUse;
    mutable Census<MeshPayloads> cachedMeshPayloads;
    mutable Census<MLIndex> cachedMLIndex;
    mutable Census<PidToPid> cachedOperationGraphs;
    mutable Census<PhaseOwners> cachedPhaseOwners;
    mutable Census<ExpressionIndex> cachedExpressionIndex;
    mutable Census<pma::Vector<const Frame*>> cachedDeclaringFrames;
    mutable Census<CompositionCensus> cachedCompositionCensus;

    Context(const ValidationConfig& config_, const Reporter& reporter, dna3::MemoryResource* memRes) :
        impl::ObjectIndex{memRes},
        config(config_),
        scope(reporter.scopeOf()),
        nullAdmitted(reporter.admitsNull()),
        closureChecked(config_.selects(IssueType::LODClosure)),
        admissions{impl::makeVec<pma::Vector<UnitAdmission>>(alloc)},
        claimedEndpoints{impl::makeHashed<RoleMemberSet>(alloc)},
        cachedActivity{impl::makeHashed<ActivityMap>(alloc)},
        cachedJointParents{impl::makeHashed<PidToPid>(alloc)},
        cachedParts{impl::makeHashed<PidToPart>(alloc)},
        cachedPartTypeLists{impl::makeHashed<PidToPid>(alloc)},
        cachedPartJointIndex{PartJointIndex{impl::makeHashed<PidToActivity>(alloc), impl::makeHashed<PidToUnit>(alloc)}},
        cachedVertexLengths{impl::makeHashed<PidToLength>(alloc)},
        cachedUVSetUse{UVSetUse{impl::makeHashed<PidToIds>(alloc), impl::makeHashed<PidToIds>(alloc)}},
        cachedMeshPayloads{MeshPayloads{impl::makeHashed<PidToMeshPayload>(alloc),
                                        false,
                                        impl::makeVec<std::uint8_t>(alloc),
                                        impl::makeHashed<PidToIds>(alloc)}},
        cachedMLIndex{MLIndex{impl::makeHashed<PidMap>(alloc),
                              impl::makeHashed<PidMap>(alloc),
                              impl::makeHashed<PidMap>(alloc),
                              impl::makeHashed<PidMap>(alloc),
                              impl::makeHashed<PidMap>(alloc),
                              impl::makeHashed<PidMap>(alloc)}},
        cachedOperationGraphs{impl::makeHashed<PidToPid>(alloc)},
        cachedPhaseOwners{PhaseOwners{impl::makeHashed<PidToPid>(alloc), impl::makeVec<pma::Vector<LengthType>>(alloc)}},
        cachedExpressionIndex{ExpressionIndex{impl::makeHashed<PidSet>(alloc),
                                              impl::makeHashed<PidSet>(alloc),
                                              impl::makeHashed<PidToCorrective>(alloc),
                                              false,
                                              impl::makeHashed<PidSet>(alloc),
                                              impl::makeVec<std::uint64_t>(alloc),
                                              impl::makeVec<pma::Vector<impl::Triplet>>(alloc)}},
        cachedDeclaringFrames{impl::makeVec<const Frame*>(alloc)},
        cachedCompositionCensus{makeCompositionCensus(alloc)} {
    }

    const ActivityMap& activity() const;
    const PidToPid& jointParents() const;
    const PidToPart& parts() const;
    const PidToPid& partTypeLists() const;
    const PartJointIndex& partJointIndex() const;
    const PidToLength& vertexLengths() const;
    const UVSetUse& uvSetUse() const;
    const MeshPayloads& meshPayloads() const;
    const MLIndex& mlIndex() const;
    const PidToPid& operationGraphs() const;
    const PidToPid& phaseOwners() const;
    const pma::Vector<LengthType>& multiPhaseLists(std::size_t fx) const;
    const ExpressionIndex& expressionIndex() const;
    // The frames that declare a numLODs, sorted by (database, asset), an
    // asset's in frame order.
    const pma::Vector<const Frame*>& declaringFrames() const;
    const CompositionCensus& compositionCensus() const;
};

std::size_t frameIndexOf(const Context& ctx, const Frame& frame);

// True and `*lod` the highest LOD `set` holds; false - `*lod` untouched -
// where it holds none. Its gaps lie strictly inside its span: the span's
// last is held.
inline bool highestLODOf(const dna3::LODSet& set, std::uint32_t* lod) {
    if (!impl::anyLOD(set)) {
        return false;
    }
    *lod = set.span.last;
    return true;
}

// The scope's verdict on one unit a check is about to read; a unit the
// frame does not hold resident reads empty anyway.
bool unitAdmitted(const Context& ctx, const Frame& frame, n2io::UnitType type, n2io::UnitId id);

// The scope's verdict on the object an entry belongs to - its key, or the
// owner anchor of an auxiliary row; the null id is the ownerless entries'.
bool objectAdmitted(const Context& ctx, PersistentId id);

PersistentId idAt(n2io::Buffer<const PersistentId> ids, LengthType ord);

// What `chunk` of a keyed Partitioned table of `frame` places its
// entries at: the chunk's set.
inline dna3::LODSet entryActivity(const Frame& frame, std::uint32_t chunk) {
    const dna3::LODSet set = impl::lodSetOf(frame.sets, true, chunk);
    return set;
}

// Whether `chunk` of a Partitioned table states some LOD: a chunk stating
// none writes nothing.
inline bool activeAnywhere(const Frame& frame, std::uint32_t chunk) {
    return impl::anyLOD(entryActivity(frame, chunk));
}

// The slot of `id` in a key column: its slot map's answer when that slot
// holds `id`, or - for a key the map does not know (an adopted key assigned
// by another fragment, a key of another kind) or answers for wrongly (an
// own cell leading to another id's slot) - the first slot holding it.
LengthType slotOf(n2io::Buffer<const PersistentId> ids, PersistentId id);

// An enumerating scope's objects, up to kObjectBatch of them: the owners
// the reference walk checks, the entries the slot checks read; past the
// budget the walk consults the scope per edge or per slot instead.
constexpr std::size_t kObjectBatch = 64u;

struct OwnerSet : ObjectEnumerator {
    PersistentId ids[kObjectBatch];
    std::size_t numIds = 0;
    bool overflow = false;

    bool visit(PersistentId id, const dna3algo::ObjectSlot& at) override;

    bool contains(PersistentId id) const {
        for (std::size_t i = 0; i < numIds; ++i) {
            if (ids[i] == id) {
                return true;
            }
        }
        return false;
    }
};

// check(slot) for the slots of a keyed unit the scope admits, ascending,
// `numSlots` bounding them (a column checked past the key's length reads a null
// id): every slot without a scope; with one, the slots carrying an admitted
// id - a repeated id's every slot - tested against the enumerated set when
// the scope enumerates within the budget, asked of the scope otherwise, and
// the null slots when the scope admits the null id.
template<class TCheck>
void forEachAdmittedSlot(const Context& ctx,
                         const Reporter& reporter,
                         n2io::Buffer<const PersistentId> ids,
                         LengthType numSlots,
                         TCheck&& check) {
    if (!reporter.keepWalking()) {
        return;
    }
    if (ctx.scope == nullptr) {
        for (LengthType i = 0; i < numSlots && reporter.keepWalking(); ++i) {
            check(i);
        }
        return;
    }
    OwnerSet objects;
    if (ctx.scope->enumerateObjects(&objects).status == Status::Ok && !objects.overflow) {
        for (LengthType i = 0; i < numSlots && reporter.keepWalking(); ++i) {
            const auto id = idAt(ids, i);
            if (isNull(id) ? ctx.nullAdmitted : objects.contains(id)) {
                check(i);
            }
        }
        return;
    }
    for (LengthType i = 0; i < numSlots && reporter.keepWalking(); ++i) {
        if (objectAdmitted(ctx, idAt(ids, i))) {
            check(i);
        }
    }
}

void insertIds(PidSet& set, n2io::Buffer<const PersistentId> ids);

// `id` is stamped by another database or asset than the one given.
inline bool foreignAsset(PersistentId id, n2io::DatabaseId databaseId, n2io::AssetId assetId) {
    return id.databaseId() != databaseId || id.assetId() != assetId;
}

// The identity a fragment stamps its ids with.
struct FragmentStamp {
    n2io::DatabaseId databaseId;
    n2io::AssetId assetId;
    n2io::FragmentId fragmentId;
};

inline FragmentStamp stampOf(const dna3::Fragment& f) {
    return FragmentStamp{f.databaseId(), f.assetId(), f.fragmentId()};
}

// `id` is stamped by another fragment of the asset `home` stamps.
inline bool ofAnotherFragment(const FragmentStamp& home, PersistentId id) {
    return !foreignAsset(id, home.databaseId, home.assetId) && id.fragmentId() != home.fragmentId;
}

// The frames of `ctx` sharing the asset of its frame `frame` are that
// asset whole: the caller does not call the set a part
// (ForeignReferences::Ignore) and the structural gate refused no fragment
// of the asset. A Context over one asset's frames asks it of the first.
bool holdsWholeAsset(const Context& ctx, std::size_t frame = 0u);

void checkReferences(Context& ctx, Reporter& reporter);

// Whether `span` is dna3::kNoLOD, the one spelling of a chunk stating no LOD.
inline bool noLOD(const dna3::LODRange& span) {
    return span.first == dna3::kNoLOD.first && span.last == dna3::kNoLOD.last;
}

// The LOD sets of every frame: the stray pool of a frame stating none, and
// a stating frame's LODSetPoolUnpacked first, then LODSetBeyondDeclared,
// LODSetInvalid and LODSetDuplicate over a packed pool.
void checkLODSets(Context& ctx, Reporter& reporter);

bool rotationRow(dna3::JointAttribute attr);

// Which of the three row codes a (joint, attribute) row walk checks -
// UnknownDeltaGroupAttribute, DeltaGroupDuplicateRow,
// DeltaRowRepresentationMismatch - each behind its own kind; the per-joint
// tag census behind the latter two is kept only while one of them is.
struct RowKinds {
    bool unknown;
    bool duplicate;
    bool mismatch;

    bool tracked() const {
        return duplicate || mismatch;
    }

    bool any() const {
        return unknown || tracked();
    }
};

RowKinds rowKindsOf(const ValidationConfig& config);

// A stored quaternion is a unit quaternion: a norm off 1 beyond 1e-3 (the
// unauthored all-zero record included) describes no rotation. Non-finite
// components are NonFiniteValue's finding, not this one.
bool nonUnitQuaternion(const tdm::fvec4& value);

// One (joint, attribute) row under the row codes; `slotsOf` carries the
// rows seen so far per joint, so a second sighting of a tag is a repeated
// row and a rotation row of the other family than the joint's earlier rows
// is the mismatch. A detached null-joint row is checked for its tag only.
bool rowFinding(PidToSlots& slotsOf,
                bool shapeHolds,
                const RowKinds& kinds,
                PersistentId joint,
                dna3::JointAttribute attr,
                IssueCode& code);

void checkDeltaGroups(const Context& ctx, Reporter& reporter);
void checkJointRotationWriters(const Context& ctx, Reporter& reporter);

// The asset's hierarchy over its frames together holds at least one root -
// a part-based asset carries one per root part, so the count is never
// "exactly one" - the finding stamped with the first frame. Reachability
// is validated only under a root; an asset without one already fails and
// would otherwise flood every joint.
void checkJointHierarchy(const Context& ctx, Reporter& reporter);

void checkJointSymmetries(const Context& ctx, Reporter& reporter);

void checkMeshSymmetries(const Context& ctx, Reporter& reporter);

bool outsideUnitRange(float value);

void checkValueRanges(const Context& ctx, Reporter& reporter);

bool textReads(n2io::Buffer<const char> cell, const char* text);

void checkParts(Context& ctx, Reporter& reporter);

// The first authoring frame of each convention: the reference the later
// authoring frames are held to.
struct ConventionReferences {
    const Frame* coordinateSystem = nullptr;
    const Frame* translationMeasure = nullptr;
    const Frame* rotationMeasure = nullptr;
    const Frame* faceWindingOrder = nullptr;
    const Frame* rotationSigns = nullptr;
};

// `frame` against the references: an authored convention differing from
// its reference frame's reports through `report(field)`, and the first
// authoring frame becomes the reference; an unauthored field abstains, the
// coordinateSystem on every value that spans no three axes. rotationSequence
// has no detectable unauthored value, so it is checked only between frames
// whose rotationSigns are authored (the pair travels together). numLODs is
// checked against `numLODsReference` when one is given.
template<class TReport>
void checkConventions(const Frame& frame, ConventionReferences& references, const Frame* numLODsReference, TReport report) {
    const auto descriptor = frame.fragment->descriptor();

    const auto coordSys = descriptor.coordinateSystem();
    if (coordSys.valid<float>()) {
        if (references.coordinateSystem == nullptr) {
            references.coordinateSystem = &frame;
        } else if (coordSys != references.coordinateSystem->fragment->descriptor().coordinateSystem()) {
            report("coordinateSystem");
        }
    }

    const auto translationMeasure = descriptor.translationMeasure();
    if (!impl::conventionUnauthored(translationMeasure)) {
        if (references.translationMeasure == nullptr) {
            references.translationMeasure = &frame;
        } else if (translationMeasure != references.translationMeasure->fragment->descriptor().translationMeasure()) {
            report("translationMeasure");
        }
    }

    const auto rotationMeasure = descriptor.rotationMeasure();
    if (!impl::conventionUnauthored(rotationMeasure)) {
        if (references.rotationMeasure == nullptr) {
            references.rotationMeasure = &frame;
        } else if (rotationMeasure != references.rotationMeasure->fragment->descriptor().rotationMeasure()) {
            report("rotationMeasure");
        }
    }

    const auto winding = descriptor.faceWindingOrder();
    if (!impl::conventionUnauthored(winding)) {
        if (references.faceWindingOrder == nullptr) {
            references.faceWindingOrder = &frame;
        } else if (winding != references.faceWindingOrder->fragment->descriptor().faceWindingOrder()) {
            report("faceWindingOrder");
        }
    }

    if (numLODsReference != nullptr && frame.numLODs != numLODsReference->numLODs) {
        report("numLODs");
    }

    const auto signs = descriptor.rotationSigns();
    if (!impl::conventionUnauthored(signs)) {
        if (references.rotationSigns == nullptr) {
            references.rotationSigns = &frame;
        } else {
            const auto reference = references.rotationSigns->fragment->descriptor();
            if (signs != reference.rotationSigns()) {
                report("rotationSigns");
            }
            if (descriptor.rotationSequence() != reference.rotationSequence()) {
                report("rotationSequence");
            }
        }
    }
}

void checkCompositions(const Context& ctx, Reporter& reporter);

void checkExpressions(const Context& ctx, Reporter& reporter);

void checkOwnership(const Context& ctx, Reporter& reporter);

// pma::PolyAllocator is a scoped_allocator_adaptor, so operator[]
// constructs the inner Vector with the map's resource by itself.
using AdjacencyMap = pma::UnorderedMap<PersistentId, pma::Vector<PersistentId>>;

// The walk detectCycles runs: per node its colour - absent white, `finished`
// black, grey `walked` for a reportable node and its stack position for a
// relay - the stack, and the stack positions of the reportable nodes on it,
// ascending, so a back edge names its pair in log time however many relays
// the stack holds.
template<class TEdges, class TReportable>
class CycleWalk {
public:
    using Node = typename TEdges::key_type;

    CycleWalk(const TEdges& edges, TReportable reportable, const pma::PolyAllocator<char>& alloc) :
        edges_{edges},
        reportable_{reportable},
        state_{impl::makeHashed<impl::Map<Node, std::size_t, typename TEdges::hasher>>(alloc)},
        stack_{impl::makeVec<WalkItem>(alloc)},
        reportables_{impl::makeVec<std::size_t>(alloc)} {
    }

    bool entered(const Node& node) const {
        return state_.count(node) != 0u;
    }

    // Walks what `seed` reaches, `report(object, reference)` per back edge,
    // while `reporter` keeps walking.
    template<class TReport>
    void walkFrom(Reporter& reporter, const Node& seed, TReport& report) {
        push(seed);
        while (!stack_.empty() && reporter.keepWalking()) {
            WalkItem& top = stack_.back();
            const auto adjacent = edges_.find(top.node);
            const auto numAdjacent = adjacent != edges_.end() ? adjacent->second.size() : std::size_t{0};
            if (top.next >= numAdjacent) {
                pop();
                continue;
            }
            const Node target = adjacent->second[top.next++];
            const auto targetState = state_.find(target);
            if (targetState == state_.end()) {
                push(target);
            } else if (targetState->second != finished()) {
                closeBackEdge(target, targetState->second, report);
            }
        }
    }

private:
    static std::size_t finished() {
        return ~std::size_t{0};
    }

    static std::size_t walked() {
        return finished() - 1u;
    }

    struct WalkItem {
        Node node;
        std::size_t next;
    };

    void push(const Node& node) {
        const bool named = reportable_(node);
        state_[node] = named ? walked() : stack_.size();
        if (named) {
            reportables_.push_back(stack_.size());
        }
        stack_.push_back(WalkItem{node, 0u});
    }

    void pop() {
        state_[stack_.back().node] = finished();
        if (!reportables_.empty() && reportables_.back() + 1u == stack_.size()) {
            reportables_.pop_back();
        }
        stack_.pop_back();
    }

    // `object` the last reportable node on the stack; `reference` the
    // target or, for a relay at stack position `grey`, the first reportable
    // node above it.
    template<class TReport>
    void closeBackEdge(const Node& target, std::size_t grey, TReport& report) {
        Node reference = target;
        if (!reportable_(target)) {
            const auto above = std::lower_bound(reportables_.begin(), reportables_.end(), grey);
            assert(above != reportables_.end());
            if (above == reportables_.end()) {
                return;
            }
            reference = stack_[*above].node;
        }
        report(stack_[reportables_.back()].node, reference);
    }

    const TEdges& edges_;
    TReportable reportable_;
    impl::Map<Node, std::size_t, typename TEdges::hasher> state_;
    pma::Vector<WalkItem> stack_;
    pma::Vector<std::size_t> reportables_;
};

// Iterative three-color DFS over `edges` seeded in table order
// (deterministic issue order): report(object, reference) per back edge; a
// cycle spans arbitrary frames, so findings carry no fragment identity. A
// node `reportable` refuses is a relay, walked through and never named:
// `object` is the last reportable node on the stack and `reference` the
// edge's target or, for a relay, the first reportable node above it, so
// `object` reaches `reference` through relays alone. Every seed is
// reportable, and the graph is REQUIRED to pass a reportable node on every
// cycle - a cycle of relays alone is skipped and would hide a cycle sharing
// its relays.
template<class TEdges, class TReportable, class TReport>
void detectCycles(Reporter& reporter,
                  const pma::Vector<typename TEdges::key_type>& seeds,
                  const TEdges& edges,
                  TReportable reportable,
                  TReport report,
                  const pma::PolyAllocator<char>& alloc) {
    reporter.clearFrame();
    CycleWalk<TEdges, TReportable> walk{edges, reportable, alloc};
    for (std::size_t s = 0; s < seeds.size() && reporter.keepWalking(); ++s) {
        if (!walk.entered(seeds[s])) {
            walk.walkFrom(reporter, seeds[s], report);
        }
    }
}

// The walk over ids, every node reportable: one issue per back edge,
// `object` its source and `reference` its target.
void detectCycles(Reporter& reporter,
                  const pma::Vector<PersistentId>& seeds,
                  const AdjacencyMap& edges,
                  IssueCode code,
                  const char* field,
                  const pma::PolyAllocator<char>& alloc);

void checkExpressionGraph(const Context& ctx, Reporter& reporter);

// Per op: a known type, dependencies whose graph is the op's own; then
// acyclicity over every resolvable dependency edge, the edge census kept
// only while the cycle code is selected. A dependency that resolves to no
// object is DanglingReference's subject.
void checkMLOperations(const Context& ctx, Reporter& reporter);

void checkMLConfigurations(const Context& ctx, Reporter& reporter);

// Every network row: at least one layer; per layer, non-zero dimensions, a
// known activation (LeakyReLU with its one slope), an numInputs chaining
// from the previous layer's numOutputs, and a payload of exactly
// numInputs * numOutputs weights with biases, when authored, one per
// output (a bias-free layer is well-formed).
void checkMLNetworkShapes(const Context& ctx, Reporter& reporter);

// Per op of a known type: a Network's, WeightedSum's or scatter's resolving
// dependencies are producing ops and a scatter names exactly one (a Gather
// consumes controls, not ops; an unknown type is MLOperationTypeInvalid's;
// a null entry names nothing). Then the widths: a Network op's first layer
// takes exactly the summed width of its named dependencies, checked when
// every one resolves and produces; a WeightedSum op's every later
// dependency that resolves and produces has its first named dependency's
// width, checked when that first one resolves and produces.
void checkMLOperationRoles(const Context& ctx, Reporter& reporter);

// Every weighted-sum row whose operation is a WeightedSum op of the row's
// chunk: the row's weights are one per entry of that op's dependency list
// (a row naming another kind of op, an op of another chunk or none is
// MLOperationConfigurationOwnerInvalid's).
void checkMLWeightedSumShapes(const Context& ctx, Reporter& reporter);

template<typename TEnum>
TEnum cellAt(n2io::Buffer<const TEnum> column, LengthType slot) {
    return slot < column.length() ? column[slot] : TEnum{};
}

void checkMLTransformScatters(const Context& ctx, Reporter& reporter);

void checkTwistSwing(const Context& ctx, Reporter& reporter);

void checkConstraints(const Context& ctx, Reporter& reporter);

// Every scatter operation with a configuration row whose one named
// dependency is a producing op of known width: each row's position inside
// that op's output vector, checked under the row's unit.
void checkMLScatterSources(const Context& ctx, Reporter& reporter);

void checkMLScatterOutputs(const Context& ctx, Reporter& reporter);

void checkMLControlCycles(const Context& ctx, Reporter& reporter);

void checkRBFSolvers(const Context& ctx, Reporter& reporter);

// The frame holding `pose`: `own` first, then the frame the pose's
// partition names (its slot map answers in O(1)), then the other frames of
// the set in order; nullptr for a pose no frame holds.
const Frame* poseFrameOf(const Context& ctx, const Frame& own, PersistentId pose, std::uint32_t& poseChunk, LengthType& slot);

// A pose a solver lists, where the walk found it: the frame holding it, its
// unit and slot there, and that unit's control columns.
struct ListedPose {
    PersistentId id;
    const Frame* holder;
    std::uint32_t chunk;
    LengthType slot;
    n2io::Buffer<n2io::Buffer<const PersistentId>> inputControlIds;
    n2io::Buffer<n2io::Buffer<const PersistentId>> outputRBFControlIds;
};

// visit(solver, s, p, pose) for every pose the keyed solvers of `chunk`
// of `frame` list, in solver slot and rbfPoseIds order, until it returns
// false. A chunk stating no LOD and a solver withoutDeltas list nothing,
// and a pose no validated fragment holds is not visited. The columns are
// fetched when the walk enters a unit, not per pose.
template<class TVisit>
void forEachListedPose(const Context& ctx, const Frame& frame, std::uint32_t chunk, TVisit&& visit) {
    if (!activeAnywhere(frame, chunk)) {
        return;
    }
    const auto solvers = frame.fragment->rbfSolvers(chunk);
    const auto ids = solvers.ids();
    const auto attributes = solvers.attributes();
    const auto rbfPoseIds = solvers.rbfPoseIds();
    const auto deltas = solvers.deltas();
    const auto length = ids.length();
    ListedPose pose{};
    for (LengthType s = 0; s < length; ++s) {
        const auto solver = ids[s];
        const auto poses = impl::rowOf(rbfPoseIds, s);
        const auto numPoses = poses.length();
        if (isNull(solver) ||
            impl::withoutDeltas(impl::rowOf(attributes, s).length(), numPoses, impl::rowOf(deltas, s).length())) {
            continue;
        }
        for (LengthType p = 0; p < numPoses; ++p) {
            std::uint32_t poseChunk = 0u;
            LengthType slot = n2io::kInvalidSlot;
            const Frame* holder = poseFrameOf(ctx, frame, poses[p], poseChunk, slot);
            if (holder == nullptr) {
                continue;
            }
            if (holder != pose.holder || poseChunk != pose.chunk) {
                const auto unit = holder->fragment->rbfPoses(poseChunk);
                pose.inputControlIds = unit.inputControlIds();
                pose.outputRBFControlIds = unit.outputRBFControlIds();
            }
            pose.id = poses[p];
            pose.holder = holder;
            pose.chunk = poseChunk;
            pose.slot = slot;
            if (!visit(solver, s, p, pose)) {
                return;
            }
        }
    }
}

void checkEvaluationDependencyCycles(const Context& ctx, Reporter& reporter);

void checkAnimatedMapWriters(const Context& ctx, Reporter& reporter);

void checkPSDTopology(const Context& ctx, Reporter& reporter);

// After every selected check: once for each frame past
// kMaxNumPSDStepsByPosition, wherever a check read the expression index.
void checkPSDStepsByPosition(const Context& ctx, Reporter& reporter);

void checkPSDControlChains(const Context& ctx, Reporter& reporter);

void reportRecord(Reporter& reporter,
                  IssueCode code,
                  std::uint32_t chunk,
                  const char* field,
                  PersistentId object,
                  PersistentId reference,
                  LengthType index,
                  LengthType subIndex);

void checkGeometry(const Context& ctx, Reporter& reporter);

void checkNonFinite(const Context& ctx, Reporter& reporter);

// Validated only when the set authors gui-to-raw mappings at all: importers
// without that tier would otherwise flag every raw control.
void checkControls(const Context& ctx, Reporter& reporter);

void checkGUIToRawMappings(const Context& ctx, Reporter& reporter);

void checkControlReferences(const Context& ctx, Reporter& reporter);

// Uniqueness is per table kind across the asset: merge machinery keys
// entries by name within a kind, so a joint and a mesh sharing a name is
// fine. Validated on every table whose DisplayName column declares a
// NamePolicy.
void checkDuplicateNames(const Context& ctx, Reporter& reporter);

// In-memory key only, never wire.
struct StringHash {
    std::size_t operator()(const pma::String<char>& s) const {
        N2IO_IGNORE_USELESS_CAST_PUSH
        return static_cast<std::size_t>(n2io::fnv1a64qword(s.data(), s.size()));
        N2IO_IGNORE_USELESS_CAST_POP
    }
};

// Two byte spans - two texts, or an id and a text - written over `key` as
// one map key: the first's length in decimal digits (least significant
// first) and ':' ahead of its bytes, so no byte of either span can alias the
// boundary.
void pairKey(n2io::Buffer<const char> first, n2io::Buffer<const char> second, pma::String<char>& key);
void pairKey(PersistentId first, n2io::Buffer<const char> second, pma::String<char>& key);

// One keyed table of each frame in [begin, end): every admitted live entry
// is checked alone by `check(fragment, columns, slot)` - the fragment being
// the one that stores the entry - and, under Uniqueness, reported as
// `duplicate` at `field` against the first entry of those frames carrying
// its key - the pair `keyOf(columns, slot, key)` writes, answering false
// for an entry that carries none. The first entry of every key is found
// over the frames whole ahead of the check, so a repeat the scope
// admits is reported against a first it refuses. `columnsOf(table)`
// resolves what the two read of a table, once per walk of a fragment
// whose table holds a slot: resolved per entry the accessors cost about
// 3,000 instructions a role (measured).
template<class TTableOf, class TColumnsOf, class TKeyOf, class TCheck>
void checkKeyedEntries(const Context& ctx,
                       Reporter& reporter,
                       std::size_t begin,
                       std::size_t end,
                       n2io::UnitType unit,
                       IssueCode duplicate,
                       const char* field,
                       TTableOf tableOf,
                       TColumnsOf columnsOf,
                       TKeyOf keyOf,
                       TCheck check) {
    const bool uniqueness = ctx.config.selects(IssueType::Uniqueness);
    auto firsts = impl::makeHashed<impl::Map<pma::String<char>, ObjectSlot, StringHash>>(ctx.alloc);
    pma::String<char> key{ctx.alloc};
    for (std::size_t fx = begin; fx < end && uniqueness; ++fx) {
        const auto table = tableOf(*ctx.frames[fx].fragment);
        const auto ids = table.ids();
        const auto length = ids.length();
        if (length == 0u) {
            continue;
        }
        const auto columns = columnsOf(table);
        for (LengthType i = 0; i < length; ++i) {
            if (!isNull(ids[i]) && keyOf(columns, i, key)) {
                const ObjectSlot slot{static_cast<std::uint32_t>(fx), 0u, i};
                firsts.emplace(key, slot);
            }
        }
    }
    for (std::size_t fx = begin; fx < end && reporter.keepWalking(); ++fx) {
        const dna3::Fragment& f = *ctx.frames[fx].fragment;
        reporter.setFrame(f);
        if (!unitAdmitted(ctx, ctx.frames[fx], unit, 0u)) {
            continue;
        }
        const auto table = tableOf(f);
        const auto ids = table.ids();
        using Columns = decltype(columnsOf(table));
        const Columns columns = ids.length() != 0u ? columnsOf(table) : Columns{};
        forEachAdmittedSlot(ctx, reporter, ids, ids.length(), [&](LengthType i) {
            if (isNull(ids[i])) {
                return;
            }
            check(f, columns, i);
            if (!uniqueness || !keyOf(columns, i, key)) {
                return;
            }
            const auto first = firsts.find(key);
            if (first == firsts.end() || (first->second.frame == fx && first->second.ordinal == i)) {
                return;
            }
            const auto firstIds = tableOf(*ctx.frames[first->second.frame].fragment).ids();
            reportRecord(reporter, duplicate, 0u, field, ids[i], idAt(firstIds, first->second.ordinal), i, first->second.ordinal);
        });
    }
}

void checkExternalObjects(const Context& ctx, Reporter& reporter);

void checkVocabularies(const Context& ctx, Reporter& reporter);

void checkRecords(const Context& ctx, Reporter& reporter);

// Every written object outside the joint transform against the fragment
// that wrote it first; an asset of one fragment has nothing to disagree
// with.
void checkWriters(const Context& ctx, Reporter& reporter);

}  // namespace validation

}  // namespace dna3algo
