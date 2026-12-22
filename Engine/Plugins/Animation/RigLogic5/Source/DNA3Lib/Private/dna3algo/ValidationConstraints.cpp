// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "dna3algo/ValidationContext.h"

#include "dna3algo/Common.h"
#include "dna3algo/DeltaRows.h"
#include "dna3algo/ValidationEvaluationGraph.h"

#include <dna3/Fragment.h>
#include <dna3/LODSets.h>
#include <dna3/Types.h>
#include <dna3/views/DeltaBlockProxy.h>
#include <dna3/views/DeltaBlocks.h>
#include <dna3/views/DirectionConstraints.h>
#include <dna3/views/MLTransformScatterProxy.h>
#include <dna3/views/MLTransformScatters.h>
#include <dna3/views/Swings.h>
#include <dna3/views/TransformConstraints.h>
#include <dna3/views/Twists.h>

#include <n2io/Buffer.h>
#include <n2io/Macros.h>
#include <n2io/PersistentId.h>
#include <n2io/TypeDefs.h>

#include <tdm/Types.h>

N2IO_IGNORE_STDLIB_WARNINGS_PUSH
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
N2IO_IGNORE_STDLIB_WARNINGS_POP

namespace dna3algo {

namespace validation {

namespace {

bool offsetSourceKnown(dna3::OffsetSource source) {
    switch (source) {
    case dna3::OffsetSource::Stored:
    case dna3::OffsetSource::BindPoseTargetOffsets:
    case dna3::OffsetSource::BindPoseOffset:
        return true;
    case dna3::OffsetSource::Invalid:
        break;
    }
    return false;
}

bool worldUpModeKnown(dna3::WorldUpMode mode) {
    switch (mode) {
    case dna3::WorldUpMode::Object:
    case dna3::WorldUpMode::ObjectRotation:
    case dna3::WorldUpMode::NoUp:
        return true;
    case dna3::WorldUpMode::Invalid:
        break;
    }
    return false;
}

bool interpolationModeKnown(dna3::InterpolationMode mode) {
    switch (mode) {
    case dna3::InterpolationMode::Shortest:
    case dna3::InterpolationMode::Average:
    case dna3::InterpolationMode::Longest:
        return true;
    case dna3::InterpolationMode::Invalid:
        break;
    }
    return false;
}

bool readsUpObject(dna3::WorldUpMode mode) {
    return mode == dna3::WorldUpMode::Object || mode == dna3::WorldUpMode::ObjectRotation;
}

constexpr float kUnitVectorTolerance = 1e-3f;

// A non-finite element is NonFiniteValue's.
bool nonUnitVector(const tdm::fvec3& value) {
    for (tdm::dim_t c = 0; c < 3u; ++c) {
        if (!std::isfinite(value[c])) {
            return false;
        }
    }
    return std::fabs(value.length() - 1.0f) > kUnitVectorTolerance;
}

// |cos| of the angle between two unit-length-within-tolerance vectors: the
// dot over both lengths, so a pair exactly parallel at an admissible length
// reads 1.
bool parallelUnitVectors(const tdm::fvec3& a, const tdm::fvec3& b, float& dot) {
    dot = std::fabs(a[0] * b[0] + a[1] * b[1] + a[2] * b[2]) / (a.length() * b.length());
    return dot > 1.0f - kUnitVectorTolerance;
}

bool storableAttribute(dna3::JointAttribute attribute) {
    const auto value = static_cast<std::uint8_t>(attribute);
    return value >= static_cast<std::uint8_t>(dna3::JointAttribute::TranslationX) &&
           value <= static_cast<std::uint8_t>(dna3::JointAttribute::ScaleZ);
}

std::uint32_t attributeBit(dna3::JointAttribute attribute) {
    return 1u << static_cast<std::uint32_t>(attribute);
}

bool listsRotation(n2io::Buffer<const dna3::JointAttribute> attributes) {
    const auto length = attributes.length();
    for (LengthType k = 0; k < length; ++k) {
        if (rotationRow(attributes[k])) {
            return true;
        }
    }
    return false;
}

// A constraint table's unit, its label and whether its entries solve a
// direction.
struct ConstraintTable {
    n2io::UnitType type;
    const char* unit;
    bool aim;
};

constexpr ConstraintTable kTransformConstraints{dna3::units::transformConstraintIdTable, "transformConstraints", false};
constexpr ConstraintTable kDirectionConstraints{dna3::units::directionConstraintIdTable, "directionConstraints", true};

// The constraint holding a (joint, attribute) slot and where it sits.
struct ConstraintWriter {
    PersistentId constraint;
    const char* unit;
    std::uint32_t chunk;
    LengthType slot;
};

// The slots of one joint the constraints claim: a bit per attribute tag
// and the writer behind each set bit.
struct ClaimedAttributes {
    std::uint32_t slots = 0u;
    ConstraintWriter writers[dna3::kNumJointAttributes];
};

using ConstraintClaims = pma::UnorderedMap<PersistentId, ClaimedAttributes>;

const ConstraintWriter* lowestWriter(const ClaimedAttributes& claimed, std::uint32_t mask) {
    const auto overlap = claimed.slots & mask;
    if (overlap == 0u) {
        return nullptr;
    }
    std::uint32_t index = 0u;
    while (((overlap >> index) & 1u) == 0u) {
        ++index;
    }
    return &claimed.writers[index];
}

// The writer holding `attribute` on the joint, or the one holding the
// rotation representation it excludes; null when the slot is free.
const ConstraintWriter* claimedWriter(const ClaimedAttributes& claimed, dna3::JointAttribute attribute) {
    const ConstraintWriter* exact = lowestWriter(claimed, attributeBit(attribute));
    if (exact != nullptr) {
        return exact;
    }
    const auto family = impl::familyOf(attribute);
    if (family == impl::kEulerFamily) {
        return lowestWriter(claimed, impl::familySlots(impl::kQuaternionFamily));
    }
    if (family == impl::kQuaternionFamily) {
        return lowestWriter(claimed, impl::familySlots(impl::kEulerFamily));
    }
    return nullptr;
}

// The writer holding any rotation attribute of the joint: what a
// whole-rotation writer collides with.
const ConstraintWriter* rotationWriter(const ClaimedAttributes& claimed) {
    return lowestWriter(claimed, impl::familySlots(impl::kEulerFamily) | impl::familySlots(impl::kQuaternionFamily));
}

Issue constraintIssue(IssueCode code,
                      const ConstraintTable& table,
                      std::uint32_t chunk,
                      const char* field,
                      PersistentId constraint,
                      LengthType slot) {
    Issue issue = makeIssue(code, chunk, field);
    issue.unit = table.unit;
    issue.object = constraint;
    issue.index = slot;
    return issue;
}

void reportAttributesInvalid(Reporter& reporter,
                             const ConstraintTable& table,
                             const ConstraintWriter& writer,
                             LengthType position) {
    Issue issue = constraintIssue(IssueCode::ConstraintAttributesInvalid,
                                  table,
                                  writer.chunk,
                                  "attributes",
                                  writer.constraint,
                                  writer.slot);
    issue.subIndex = position;
    reporter.report(issue);
}

// One slot claimed for `writer`; a slot another writer holds reports.
void claimConstraintSlot(Reporter& reporter,
                         ConstraintClaims& claims,
                         PersistentId joint,
                         dna3::JointAttribute attribute,
                         const ConstraintWriter& writer,
                         LengthType position) {
    if (isNull(joint)) {
        return;
    }
    auto& claimed = claims[joint];
    const ConstraintWriter* holder = claimedWriter(claimed, attribute);
    if (holder != nullptr) {
        Issue issue = makeIssue(IssueCode::ConstraintOutputDuplicate, writer.chunk, "attributes");
        issue.unit = writer.unit;
        issue.object = joint;
        issue.reference = holder->constraint;
        issue.index = writer.slot;
        issue.subIndex = position;
        reporter.report(issue);
        return;
    }
    claimed.slots |= attributeBit(attribute);
    claimed.writers[static_cast<std::size_t>(attribute)] = writer;
}

// Every entry's attributes list of one table, checked position by position
// and claimed for the entry; a position reported malformed claims nothing.
// Every entry claims (the claims feed the Whole-extent codes); `checked` =
// the list's own findings are wanted.
template<class TView>
void claimConstraintAttributes(Reporter& reporter,
                               const ConstraintTable& table,
                               std::uint32_t chunk,
                               const TView& view,
                               bool checked,
                               ConstraintClaims& claims) {
    const auto ids = view.ids();
    const auto constrained = view.constrainedJointIds();
    const auto attributes = view.attributes();
    const auto idsLength = ids.length();
    for (LengthType s = 0; s < idsLength && reporter.keepWalking(); ++s) {
        if (isNull(ids[s])) {
            continue;
        }
        const ConstraintWriter writer{ids[s], table.unit, chunk, s};
        const auto list = impl::rowOf(attributes, s);
        const auto length = list.length();
        if (length == 0u) {
            if (checked) {
                reportAttributesInvalid(reporter, table, writer, 0u);
            }
            continue;
        }
        const auto joint = idAt(constrained, s);
        std::uint32_t listed = 0u;
        LengthType quaternionAt[4] = {0u, 0u, 0u, 0u};
        std::size_t numQuaternions = 0u;
        for (LengthType k = 0; k < length && reporter.keepWalking(); ++k) {
            const auto attribute = list[k];
            if (!storableAttribute(attribute)) {
                if (checked) {
                    reportAttributesInvalid(reporter, table, writer, k);
                }
                continue;
            }
            const auto bit = attributeBit(attribute);
            const auto family = impl::familyOf(attribute);
            if ((listed & bit) != 0u || impl::mixesRotationFamilies(listed, family) || (table.aim && !rotationRow(attribute))) {
                if (checked) {
                    reportAttributesInvalid(reporter, table, writer, k);
                }
                continue;
            }
            listed |= bit;
            if (family == impl::kQuaternionFamily) {
                quaternionAt[numQuaternions] = k;
                ++numQuaternions;
                continue;
            }
            claimConstraintSlot(reporter, claims, joint, attribute, writer, k);
        }
        if (numQuaternions == 0u) {
            continue;
        }
        if ((listed & impl::familySlots(impl::kQuaternionFamily)) != impl::familySlots(impl::kQuaternionFamily)) {
            if (checked) {
                reportAttributesInvalid(reporter, table, writer, quaternionAt[0]);
            }
            continue;
        }
        for (std::size_t q = 0; q < numQuaternions && reporter.keepWalking(); ++q) {
            claimConstraintSlot(reporter, claims, joint, list[quaternionAt[q]], writer, quaternionAt[q]);
        }
    }
}

// The parent cell of `joint`: null for a joint no table defines.
PersistentId jointParentOf(const PidToPid& parentOf, PersistentId joint) {
    const auto found = parentOf.find(joint);
    return found == parentOf.end() ? PersistentId{} : found->second;
}

constexpr std::size_t kNoDepth = ~std::size_t{0};

// The steps from `joint` up to its root; kNoDepth when no root is reached
// within the set's joint count (a dangling parent, a parent cycle).
std::size_t chainDepth(const PidToPid& parentOf, PersistentId joint) {
    const std::size_t bound = parentOf.size();
    for (std::size_t depth = 0; depth <= bound; ++depth) {
        const auto parent = jointParentOf(parentOf, joint);
        if (isNull(parent)) {
            return kNoDepth;
        }
        if (parent == joint) {
            return depth;
        }
        joint = parent;
    }
    return kNoDepth;
}

// The deepest common ancestor of two joints whose chains reach a root
// (`aDepth`, `bDepth` their depths): null when their roots differ.
PersistentId commonAncestor(const PidToPid& parentOf, PersistentId a, std::size_t aDepth, PersistentId b, std::size_t bDepth) {
    for (; aDepth > bDepth; --aDepth) {
        a = jointParentOf(parentOf, a);
    }
    for (; bDepth > aDepth; --bDepth) {
        b = jointParentOf(parentOf, b);
    }
    while (a != b) {
        if (aDepth == 0u) {
            return PersistentId{};
        }
        a = jointParentOf(parentOf, a);
        b = jointParentOf(parentOf, b);
        --aDepth;
    }
    return a;
}

// `joint`'s chain up to `stop`, exclusive - the whole chain, root
// included, for a null `stop` - handed to `onJoint(joint, opens)` until it
// returns false, the walk's verdict, `opens` true for `joint` itself;
// `joint`'s chain reaches a root and `stop` is on it or null.
template<class TOnJoint>
bool forEachChainJoint(const PidToPid& parentOf, PersistentId joint, PersistentId stop, TOnJoint&& onJoint) {
    bool opens = true;
    while (joint != stop) {
        if (!onJoint(joint, opens)) {
            return false;
        }
        opens = false;
        const auto parent = jointParentOf(parentOf, joint);
        if (parent == joint) {
            return true;
        }
        joint = parent;
    }
    return true;
}

// The frame a constrained joint's reads compose into: its parent and the
// parent's depth; a root's is null at depth 0.
struct ParentFrame {
    PersistentId joint;
    std::size_t depth;
};

// The joints a read of `joint` composes through into `frame`, handed to
// `onJoint(joint, opens)` until it returns false, the walk's verdict, the
// read joint's side first, `opens` true for the first joint of each side;
// nothing when the read joint's chain reaches no root. A read of
// the frame's own joint takes the frame's depth: the parent read climbs
// nothing it does not emit.
template<class TOnJoint>
bool forEachPathJoint(const PidToPid& parentOf, PersistentId joint, const ParentFrame& frame, TOnJoint&& onJoint) {
    const auto jointDepth = joint == frame.joint ? frame.depth : chainDepth(parentOf, joint);
    if (jointDepth == kNoDepth) {
        return true;
    }
    const PersistentId ancestor =
        isNull(frame.joint) ? PersistentId{} : commonAncestor(parentOf, joint, jointDepth, frame.joint, frame.depth);
    if (!forEachChainJoint(parentOf, joint, ancestor, onJoint)) {
        return false;
    }
    return isNull(frame.joint) || forEachChainJoint(parentOf, frame.joint, ancestor, onJoint);
}

// False for a joint no table defines, one with a null parent cell and one
// whose parent's chain reaches no root: its reads are no edge.
bool parentFrameOf(const PidToPid& parentOf, PersistentId joint, ParentFrame& frame) {
    const auto parent = jointParentOf(parentOf, joint);
    if (isNull(parent)) {
        return false;
    }
    frame.joint = parent == joint ? PersistentId{} : parent;
    frame.depth = isNull(frame.joint) ? 0u : chainDepth(parentOf, frame.joint);
    return frame.depth != kNoDepth;
}

EvaluationNode::Role roleOf(const dna3::TransformConstraints<dna3::ReadOnly>&) {
    return EvaluationNode::Role::TransformConstraint;
}

EvaluationNode::Role roleOf(const dna3::DirectionConstraints<dna3::ReadOnly>&) {
    return EvaluationNode::Role::DirectionConstraint;
}

// One chunk's constraint tables over the joint hierarchy their paths
// climb. A step is one joint of a path, handed to `onRead(role, s, joint,
// opens)` until it returns false, each walk's verdict, `opens` true where
// the joint starts a chain of the path; an entry whose constrained joint
// has no frame takes none.
struct ConstraintPaths {
    const PidToPid& parentOf;
    dna3::TransformConstraints<dna3::ReadOnly> entries;
    dna3::DirectionConstraints<dna3::ReadOnly> aims;

    // Every step, the transform table's targets, the aim table's, then
    // the aim entries' up objects.
    template<class TOnRead>
    void walk(TOnRead&& onRead) const {
        if (walkTargets(entries, onRead) && walkTargets(aims, onRead)) {
            N2IO_UNUSED(walkUpObjects(onRead));
        }
    }

    template<class TView, class TOnRead>
    bool walkTargets(const TView& view, TOnRead&& onRead) const {
        const auto ids = view.ids();
        const auto constrained = view.constrainedJointIds();
        const auto targets = view.targetJointIds();
        for (LengthType s = 0; s < ids.length(); ++s) {
            ParentFrame frame;
            const auto onJoint = [&](PersistentId read, bool opens) { return onRead(roleOf(view), s, read, opens); };
            const auto row = impl::rowOf(targets, s);
            if (!parentFrameOf(parentOf, idAt(constrained, s), frame)) {
                continue;
            }
            for (LengthType k = 0; k < row.length(); ++k) {
                if (!forEachPathJoint(parentOf, row[k], frame, onJoint)) {
                    return false;
                }
            }
        }
        return true;
    }

    // The up object's path of each aim entry under the modes that read it;
    // a mode outside the enum reads nothing.
    template<class TOnRead>
    bool walkUpObjects(TOnRead&& onRead) const {
        const auto ids = aims.ids();
        const auto constrained = aims.constrainedJointIds();
        const auto modes = aims.worldUpModes();
        const auto ups = aims.upObjectJointIds();
        for (LengthType s = 0; s < ids.length(); ++s) {
            ParentFrame frame;
            const auto mode = cellAt(modes, s);
            if (!worldUpModeKnown(mode) || !readsUpObject(mode) || !parentFrameOf(parentOf, idAt(constrained, s), frame)) {
                continue;
            }
            const auto onJoint = [&](PersistentId read, bool opens) {
                return onRead(EvaluationNode::Role::DirectionConstraint, s, read, opens);
            };
            if (!forEachPathJoint(parentOf, idAt(ups, s), frame, onJoint)) {
                return false;
            }
        }
        return true;
    }
};

// The steps a chunk's path walk has taken; past kMaxNumConstraintPathSteps
// a counted walk ends.
struct PathSteps {
    std::uint64_t numSteps;

    bool take() {
        ++numSteps;
        return numSteps <= kMaxNumConstraintPathSteps;
    }
};

void checkTransformConstraintConfigs(const Context& ctx,
                                     Reporter& reporter,
                                     std::uint32_t chunk,
                                     const dna3::TransformConstraints<dna3::ReadOnly>& entries) {
    const auto ids = entries.ids();
    const auto sources = entries.offsetSources();
    const auto modes = entries.interpolationModes();
    const auto attributes = entries.attributes();
    forEachAdmittedSlot(ctx, reporter, ids, ids.length(), [&](LengthType s) {
        if (isNull(ids[s])) {
            return;
        }
        if (!offsetSourceKnown(cellAt(sources, s))) {
            reporter.report(
                constraintIssue(IssueCode::ConstraintConfigInvalid, kTransformConstraints, chunk, "offsetSources", ids[s], s));
        }
        if (listsRotation(impl::rowOf(attributes, s)) && !interpolationModeKnown(cellAt(modes, s))) {
            reporter.report(constraintIssue(IssueCode::ConstraintConfigInvalid,
                                            kTransformConstraints,
                                            chunk,
                                            "interpolationModes",
                                            ids[s],
                                            s));
        }
    });
}

// One aim entry's up object under the modes that read it.
void checkAimUpObject(Reporter& reporter,
                      std::uint32_t chunk,
                      const dna3::DirectionConstraints<dna3::ReadOnly>& aims,
                      LengthType slot) {
    const auto mode = cellAt(aims.worldUpModes(), slot);
    if (worldUpModeKnown(mode) && readsUpObject(mode) && isNull(idAt(aims.upObjectJointIds(), slot))) {
        reporter.report(constraintIssue(IssueCode::ConstraintUpObjectAbsent,
                                        kDirectionConstraints,
                                        chunk,
                                        "upObjectJointIds",
                                        aims.ids()[slot],
                                        slot));
    }
}

// One aim entry's offset source, directions and mode, then its up object.
void checkDirectionConstraint(Reporter& reporter,
                              std::uint32_t chunk,
                              const dna3::DirectionConstraints<dna3::ReadOnly>& aims,
                              LengthType slot,
                              bool values,
                              bool references) {
    if (!values) {
        if (references) {
            checkAimUpObject(reporter, chunk, aims, slot);
        }
        return;
    }
    const auto constraint = aims.ids()[slot];
    const auto source = cellAt(aims.offsetSources(), slot);
    if (!offsetSourceKnown(source) || source == dna3::OffsetSource::BindPoseTargetOffsets) {
        reporter.report(
            constraintIssue(IssueCode::ConstraintConfigInvalid, kDirectionConstraints, chunk, "offsetSources", constraint, slot));
    }
    const auto aim = cellAt(aims.aimVectors(), slot);
    const auto up = cellAt(aims.upVectors(), slot);
    const bool aimUnit = !nonUnitVector(aim);
    const bool upUnit = !nonUnitVector(up);
    if (!aimUnit) {
        Issue issue =
            constraintIssue(IssueCode::ConstraintAimVectorInvalid, kDirectionConstraints, chunk, "aimVectors", constraint, slot);
        issue.measure = aim.length();
        reporter.report(issue);
    }
    if (!upUnit) {
        Issue issue =
            constraintIssue(IssueCode::ConstraintAimVectorInvalid, kDirectionConstraints, chunk, "upVectors", constraint, slot);
        issue.measure = up.length();
        reporter.report(issue);
    }
    float dot = 0.0f;
    if (aimUnit && upUnit && parallelUnitVectors(aim, up, dot)) {
        Issue issue =
            constraintIssue(IssueCode::ConstraintAimVectorInvalid, kDirectionConstraints, chunk, "upVectors", constraint, slot);
        issue.measure = dot;
        reporter.report(issue);
    }
    const auto mode = cellAt(aims.worldUpModes(), slot);
    if (!worldUpModeKnown(mode)) {
        reporter.report(
            constraintIssue(IssueCode::ConstraintConfigInvalid, kDirectionConstraints, chunk, "worldUpModes", constraint, slot));
        return;
    }
    if (mode == dna3::WorldUpMode::ObjectRotation) {
        const auto worldUp = cellAt(aims.worldUpVectors(), slot);
        if (nonUnitVector(worldUp)) {
            Issue issue = constraintIssue(IssueCode::ConstraintAimVectorInvalid,
                                          kDirectionConstraints,
                                          chunk,
                                          "worldUpVectors",
                                          constraint,
                                          slot);
            issue.measure = worldUp.length();
            reporter.report(issue);
        }
    }
    if (references) {
        checkAimUpObject(reporter, chunk, aims, slot);
    }
}

void checkDirectionConstraints(const Context& ctx,
                               Reporter& reporter,
                               std::uint32_t chunk,
                               const dna3::DirectionConstraints<dna3::ReadOnly>& aims,
                               bool values,
                               bool references) {
    const auto ids = aims.ids();
    forEachAdmittedSlot(ctx, reporter, ids, ids.length(), [&](LengthType s) {
        if (!isNull(ids[s])) {
            checkDirectionConstraint(reporter, chunk, aims, s, values, references);
        }
    });
}

void reportConstraintOutputDuplicate(Reporter& reporter,
                                     const char* unit,
                                     const char* field,
                                     std::uint32_t chunk,
                                     PersistentId joint,
                                     const ConstraintWriter& holder,
                                     LengthType index,
                                     LengthType subIndex) {
    Issue issue = makeIssue(IssueCode::ConstraintOutputDuplicate, chunk, field);
    issue.unit = unit;
    issue.object = joint;
    issue.reference = holder.constraint;
    issue.index = index;
    issue.subIndex = subIndex;
    reporter.report(issue);
}

// Every output joint of a twist or swing table against the claims: the
// entry writes the joint's whole rotation.
template<class TView>
void checkRotationWritersAgainstClaims(Reporter& reporter,
                                       const char* unit,
                                       std::uint32_t chunk,
                                       const TView& view,
                                       const ConstraintClaims& claims) {
    const auto ids = view.ids();
    const auto outputs = view.outputJointIds();
    const auto length = ids.length();
    for (LengthType t = 0; t < length && reporter.keepWalking(); ++t) {
        if (isNull(ids[t])) {
            continue;
        }
        const auto row = impl::rowOf(outputs, t);
        const auto numRows = row.length();
        for (LengthType r = 0; r < numRows && reporter.keepWalking(); ++r) {
            const auto found = isNull(row[r]) ? claims.end() : claims.find(row[r]);
            const ConstraintWriter* holder = found == claims.end() ? nullptr : rotationWriter(found->second);
            if (holder != nullptr) {
                reportConstraintOutputDuplicate(reporter, unit, "outputJointIds", chunk, row[r], *holder, t, r);
            }
        }
    }
}

// The twist, swing and ML transform scatter outputs of one frame against
// the claims, then its delta block rows.
void checkClaimsAgainstOtherWriters(Reporter& reporter, const Frame& frame, const ConstraintClaims& claims) {
    const dna3::Fragment& f = *frame.fragment;
    for (const auto chunk : frame.chunkIds) {
        if (!(reporter.keepWalking())) {
            break;
        }
        checkRotationWritersAgainstClaims(reporter, "twists", chunk, f.twists(chunk), claims);
        checkRotationWritersAgainstClaims(reporter, "swings", chunk, f.swings(chunk), claims);
        const auto scatters = f.mlTransformScatters(chunk).transformScatters();
        const auto numScatters = scatters.length();
        for (LengthType s = 0; s < numScatters && reporter.keepWalking(); ++s) {
            const auto row = scatters[s];
            const auto joints = row.outputJointIds();
            const auto attrs = row.outputAttributes();
            const auto numRows = std::min(joints.length(), attrs.length());
            for (LengthType r = 0; r < numRows && reporter.keepWalking(); ++r) {
                if (!storableAttribute(attrs[r])) {
                    continue;
                }
                const auto found = isNull(joints[r]) ? claims.end() : claims.find(joints[r]);
                const ConstraintWriter* holder = found == claims.end() ? nullptr : claimedWriter(found->second, attrs[r]);
                if (holder != nullptr) {
                    reportConstraintOutputDuplicate(reporter,
                                                    "mlTransformScatters",
                                                    "outputAttributes",
                                                    chunk,
                                                    joints[r],
                                                    *holder,
                                                    s,
                                                    r);
                }
            }
        }
        const auto blocks = f.deltaBlocks(chunk).blocks();
        const auto numBlocks = blocks.length();
        for (LengthType b = 0; b < numBlocks && reporter.keepWalking(); ++b) {
            const auto block = blocks[b];
            const auto jointIds = block.jointIds();
            const auto attributes = block.attributes();
            const auto rows = std::min(jointIds.length(), attributes.length());
            for (LengthType r = 0; r < rows && reporter.keepWalking(); ++r) {
                if (!storableAttribute(attributes[r])) {
                    continue;
                }
                const auto found = isNull(jointIds[r]) ? claims.end() : claims.find(jointIds[r]);
                const ConstraintWriter* holder = found == claims.end() ? nullptr : claimedWriter(found->second, attributes[r]);
                if (holder == nullptr) {
                    continue;
                }
                Issue issue = makeIssue(IssueCode::ConstraintOutputRowDuplicate, chunk, "jointIds");
                issue.unit = "deltaBlocks";
                issue.object = holder->constraint;
                issue.reference = jointIds[r];
                issue.index = b;
                issue.subIndex = r;
                reporter.report(issue);
            }
        }
    }
}

}  // namespace

// Pass one checks every admitted entry's attributes list and claims every
// entry's slots in walk order; pass two checks each admitted table's
// configuration cells and, Shapes selected, counts each chunk's path steps
// against the ceiling; pass three the twist, swing, scatter and delta
// block writers against the claims. The claims span the set whatever the
// scope: the codes they feed are Whole-extent.
void checkConstraints(const Context& ctx, Reporter& reporter) {
    const bool values = ctx.config.selects(IssueType::Values);
    const bool shapes = ctx.config.selects(IssueType::Shapes);
    const bool references = ctx.config.selects(IssueType::References);
    const bool writersChecked = ctx.config.selects(IssueType::Writers);
    auto claims = impl::makeHashed<ConstraintClaims>(ctx.alloc);
    for (std::size_t fx = 0; fx < ctx.frames.size() && reporter.keepWalking(); ++fx) {
        const Frame& frame = ctx.frames[fx];
        const dna3::Fragment& f = *frame.fragment;
        reporter.setFrame(f);
        for (const auto chunk : frame.chunkIds) {
            if (!(reporter.keepWalking())) {
                break;
            }
            claimConstraintAttributes(reporter,
                                      kTransformConstraints,
                                      chunk,
                                      f.transformConstraints(chunk),
                                      values && unitAdmitted(ctx, frame, kTransformConstraints.type, chunk),
                                      claims);
            claimConstraintAttributes(reporter,
                                      kDirectionConstraints,
                                      chunk,
                                      f.directionConstraints(chunk),
                                      values && unitAdmitted(ctx, frame, kDirectionConstraints.type, chunk),
                                      claims);
        }
    }
    for (std::size_t fx = 0; fx < ctx.frames.size() && reporter.keepWalking(); ++fx) {
        const Frame& frame = ctx.frames[fx];
        const dna3::Fragment& f = *frame.fragment;
        reporter.setFrame(f);
        for (const auto chunk : frame.chunkIds) {
            if (!(reporter.keepWalking())) {
                break;
            }
            const auto entries = f.transformConstraints(chunk);
            if (values && unitAdmitted(ctx, frame, kTransformConstraints.type, chunk)) {
                checkTransformConstraintConfigs(ctx, reporter, chunk, entries);
            }
            const auto aims = f.directionConstraints(chunk);
            if ((values || references) && unitAdmitted(ctx, frame, kDirectionConstraints.type, chunk)) {
                checkDirectionConstraints(ctx, reporter, chunk, aims, values, references);
            }
            const bool held = entries.ids().length() != 0u || aims.ids().length() != 0u;
            if (!shapes || !held || !activeAnywhere(frame, chunk)) {
                continue;
            }
            PathSteps steps{0u};
            ConstraintPaths{ctx.jointParents(), entries, aims}.walk(
                [&steps](EvaluationNode::Role, LengthType, PersistentId, bool) { return steps.take(); });
            if (steps.numSteps > kMaxNumConstraintPathSteps) {
                Issue issue = makeIssue(IssueCode::NumConstraintPathSteps, chunk, "targetJointIds");
                issue.subIndex = steps.numSteps;
                issue.measure = static_cast<float>(kMaxNumConstraintPathSteps);
                reporter.report(issue);
            }
        }
    }
    if (claims.empty()) {
        return;
    }
    if (writersChecked) {
        for (std::size_t fx = 0; fx < ctx.frames.size() && reporter.keepWalking(); ++fx) {
            const dna3::Fragment& f = *ctx.frames[fx].fragment;
            reporter.setFrame(f);
            checkClaimsAgainstOtherWriters(reporter, ctx.frames[fx], claims);
        }
    }
}

namespace {

// Each keyed entry's listed components written.
template<class TView>
void addConstraintWrites(EvaluationGraph& graph, const EntryChunk& placed, const TView& view) {
    const EvaluationNode::Role role = roleOf(view);
    const auto ids = view.ids();
    const auto constrained = view.constrainedJointIds();
    const auto attributes = view.attributes();
    for (LengthType s = 0; s < ids.length(); ++s) {
        if (isNull(ids[s])) {
            continue;
        }
        const auto list = impl::rowOf(attributes, s);
        std::uint32_t slots = 0u;
        for (LengthType k = 0; k < list.length(); ++k) {
            const EvaluationNode component = componentNode(idAt(constrained, s), list[k]);
            const bool listable = role == EvaluationNode::Role::TransformConstraint || rotationRow(list[k]);
            if (storableAttribute(list[k]) && listable && (slots & (1u << component.detail)) == 0u) {
                slots |= 1u << component.detail;
                graph.writes(placed.entryOf(ids[s], role), placed.set, component);
            }
        }
    }
}

// Each keyed entry's weight controls read.
template<class TView>
void addConstraintWeightReads(EvaluationGraph& graph, const EntryChunk& placed, const TView& view) {
    const auto ids = view.ids();
    const auto weights = view.targetWeightControlIds();
    for (LengthType s = 0; s < ids.length(); ++s) {
        if (isNull(ids[s])) {
            continue;
        }
        const auto controls = impl::rowOf(weights, s);
        for (LengthType k = 0; k < controls.length(); ++k) {
            graph.reads(placed.entryOf(ids[s], roleOf(view)), placed.set, controlNode(controls[k]));
        }
    }
}

// Each keyed aim entry reads its own joint's translation, the origin its
// direction leaves from.
void addAimOriginReads(EvaluationGraph& graph, const EntryChunk& placed, const dna3::DirectionConstraints<dna3::ReadOnly>& aims) {
    const auto ids = aims.ids();
    const auto constrained = aims.constrainedJointIds();
    for (LengthType s = 0; s < ids.length(); ++s) {
        if (!isNull(ids[s])) {
            readsTranslation(graph,
                             placed.entryOf(ids[s], EvaluationNode::Role::DirectionConstraint),
                             placed.set,
                             idAt(constrained, s));
        }
    }
}

// The entry that last read each ChainTransforms relay.
using PathReaders = impl::Map<EvaluationNode, EvaluationNode, EvaluationNodeHash>;

// The graph's side of one chunk's path walk. A joint is read as every
// component of it - the path composes the joint's whole transform. The
// joints of one chain of a path, gathered in `chain` in walk order, are
// read through the fewest ChainTransforms relays covering them, the longest
// first, each read once by each walk of an entry's paths however many of
// its targets need it (an entry's steps of one walk are taken together). No
// step past the ceiling is read, whichever kinds are selected: a cycle
// closing behind the stop is not reported.
struct ChunkPathReads {
    EvaluationGraph& graph;
    PathReaders& lastReader;
    pma::Vector<PersistentId>& chain;
    EntryChunk placed;
    ConstraintPaths paths;
    PathSteps steps;
    EvaluationNode reader;

    template<class TView>
    bool addTargets(const TView& view) {
        const auto ids = view.ids();
        const bool walked = paths.walkTargets(view, [&](EvaluationNode::Role role, LengthType s, PersistentId joint, bool opens) {
            if (opens) {
                openChain(placed.entryOf(ids[s], role));
            }
            return read(joint);
        });
        readChain();
        return walked;
    }

    bool addUpObjects() {
        const auto ids = paths.aims.ids();
        const bool walked = paths.walkUpObjects([&](EvaluationNode::Role role, LengthType s, PersistentId joint, bool opens) {
            if (opens) {
                openChain(placed.entryOf(ids[s], role));
            }
            return read(joint);
        });
        readChain();
        return walked;
    }

    // The chain read so far read by its entry, and `entry`'s next.
    void openChain(const EvaluationNode& entry) {
        readChain();
        reader = entry;
    }

    // A step to `joint`; false past the ceiling.
    bool read(PersistentId joint) {
        if (!steps.take()) {
            return false;
        }
        if (!isNull(reader.id)) {
            chain.push_back(joint);
        }
        return true;
    }

    // `reader` -> the relays covering `chain`, which empties.
    void readChain() {
        const std::size_t length = chain.size();
        for (std::size_t at = 0u; at < length;) {
            std::uint32_t exponent = 0u;
            while ((std::size_t{2} << exponent) <= length - at) {
                ++exponent;
            }
            const EvaluationNode relay = chainRelay(at, exponent);
            const auto last = lastReader.find(relay);
            if (last == lastReader.end() || !(last->second == reader)) {
                lastReader[relay] = reader;
                graph.reads(reader, placed.set, relay);
            }
            at += std::size_t{1} << exponent;
        }
        chain.clear();
    }

    // The relay of the 2^`exponent` joints of `chain` from `at` up, entered
    // with the relays it reads where absent: the lower half's first. The
    // recursion's depth is the exponent, below 64.
    EvaluationNode chainRelay(std::size_t at, std::uint32_t exponent) {
        const EvaluationNode relay{chain[at], 0u, exponent, EvaluationNode::Role::ChainTransforms};
        if (graph.edges.count(relay) != 0u) {
            return relay;
        }
        if (exponent == 0u) {
            readsTransform(graph, relay, placed.set, chain[at]);
            return relay;
        }
        const std::size_t half = std::size_t{1} << (exponent - 1u);
        const EvaluationNode lower = chainRelay(at, exponent - 1u);
        const EvaluationNode upper = chainRelay(at + half, exponent - 1u);
        graph.reads(relay, placed.set, lower);
        graph.reads(relay, placed.set, upper);
        return relay;
    }
};

// The writes and reads of one chunk's constraints, table by table.
void addConstraintChunkEdges(ChunkPathReads& reads) {
    EvaluationGraph& graph = reads.graph;
    const auto& entries = reads.paths.entries;
    const auto& aims = reads.paths.aims;
    addConstraintWrites(graph, reads.placed, entries);
    const bool walked = reads.addTargets(entries);
    addConstraintWeightReads(graph, reads.placed, entries);
    addConstraintWrites(graph, reads.placed, aims);
    const bool aimsWalked = walked && reads.addTargets(aims);
    addConstraintWeightReads(graph, reads.placed, aims);
    addAimOriginReads(graph, reads.placed, aims);
    if (aimsWalked) {
        N2IO_UNUSED(reads.addUpObjects());
    }
}

}  // namespace

void addConstraintEdges(const Context& ctx, EvaluationGraph& graph) {
    auto lastReader = impl::makeHashed<PathReaders>(ctx.alloc);
    auto chain = impl::makeVec<PersistentId>(ctx.alloc);
    for (std::size_t fx = 0; fx < ctx.frames.size(); ++fx) {
        const Frame& frame = ctx.frames[fx];
        for (const auto chunk : frame.chunkIds) {
            if (!activeAnywhere(frame, chunk)) {
                continue;
            }
            ChunkPathReads reads{graph,
                                 lastReader,
                                 chain,
                                 EntryChunk{static_cast<std::uint32_t>(fx), chunk, entryActivity(frame, chunk)},
                                 ConstraintPaths{ctx.jointParents(),
                                                 frame.fragment->transformConstraints(chunk),
                                                 frame.fragment->directionConstraints(chunk)},
                                 PathSteps{0u},
                                 EvaluationNode{}};
            addConstraintChunkEdges(reads);
        }
    }
}

}  // namespace validation

}  // namespace dna3algo
