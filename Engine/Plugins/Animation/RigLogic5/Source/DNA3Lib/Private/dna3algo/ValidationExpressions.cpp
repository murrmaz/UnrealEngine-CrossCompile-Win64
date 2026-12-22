// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "dna3algo/ValidationContext.h"

#include "dna3algo/Common.h"
#include "dna3algo/ContainmentIndex.h"
#include "dna3algo/DeltaRows.h"
#include "dna3algo/GUIToRawRuns.h"
#include "dna3algo/PhaseChains.h"
#include "dna3algo/PhaseIndex.h"
#include "dna3algo/SlotLists.h"

#include <arrayview/ArrayView.h>

#include <dna3/Fragment.h>
#include <dna3/Types.h>
#include <dna3/views/AnimatedMapMappings.h>
#include <dna3/views/BlendShapeChannels.h>
#include <dna3/views/DeltaBlockProxy.h>
#include <dna3/views/DeltaBlocks.h>
#include <dna3/views/DirectionConstraints.h>
#include <dna3/views/ExpressionPhases.h>
#include <dna3/views/Expressions.h>
#include <dna3/views/GUIToRawMappings.h>
#include <dna3/views/MLGatherProxy.h>
#include <dna3/views/MLGathers.h>
#include <dna3/views/PSDControls.h>
#include <dna3/views/PSDDefinitions.h>
#include <dna3/views/RBFPoses.h>
#include <dna3/views/RawControls.h>
#include <dna3/views/TransformConstraints.h>

#include <n2io/Buffer.h>
#include <n2io/Macros.h>
#include <n2io/PersistentId.h>
#include <n2io/TypeDefs.h>

N2IO_IGNORE_STDLIB_WARNINGS_PUSH
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
N2IO_IGNORE_STDLIB_WARNINGS_POP

namespace dna3algo {

namespace validation {

namespace {

const ObjectSlot* findExpression(const Context& ctx, PersistentId id) {
    const auto it = ctx.expressions.find(id);
    return it != ctx.expressions.end() ? &it->second : nullptr;
}

const dna3::Fragment& fragmentAt(const Context& ctx, const ObjectSlot& slot) {
    return *ctx.frames[slot.frame].fragment;
}

const ObjectSlot* findPhase(const Context& ctx, PersistentId id) {
    const auto it = ctx.phases.find(id);
    return it != ctx.phases.end() ? &it->second : nullptr;
}

dna3::ExpressionFunctionType functionTypeAt(const Context& ctx, const ObjectSlot& phase) {
    return cellAt(fragmentAt(ctx, phase).expressionPhases().functionTypes(), phase.ordinal);
}

n2io::Buffer<const PersistentId> inputsAt(const Context& ctx, const ObjectSlot& phase) {
    return impl::rowOf(fragmentAt(ctx, phase).expressionPhases().inputPhaseIds(), phase.ordinal);
}

// The owners of `list`'s phases, expression `expression`, into `owners`
// (not null), a phase's first lister kept.
void addOwners(PidToPid* owners, const n2io::Buffer<const PersistentId>& list, PersistentId expression) {
    const auto length = list.length();
    for (LengthType k = 0; k < length; ++k) {
        if (!isNull(list[k])) {
            owners->emplace(list[k], expression);
        }
    }
}

// The owners `f`'s lists give into `owners` (not null), and the slots of
// its lists of two phases or more, whatever the slot's id.
pma::Vector<LengthType> collectFrameOwners(const Context& ctx, const dna3::Fragment& f, PidToPid* owners) {
    auto multiPhaseLists = impl::makeVec<LengthType>(ctx.alloc);
    const auto expressions = f.expressions();
    const auto ids = expressions.ids();
    const auto lists = expressions.expressionPhaseIds();
    const auto numIds = ids.length();
    const auto numLists = lists.length();
    for (LengthType i = 0; i < numLists; ++i) {
        const auto list = lists[i];
        if (impl::isMultiPhaseList(list)) {
            multiPhaseLists.push_back(i);
        }
        if (i < numIds && !isNull(ids[i])) {
            addOwners(owners, list, ids[i]);
        }
    }
    return multiPhaseLists;
}

PhaseOwners collectPhaseOwners(const Context& ctx) {
    PhaseOwners found{impl::makeHashed<PidToPid>(ctx.alloc), impl::makeVec<pma::Vector<LengthType>>(ctx.alloc)};
    for (std::size_t fx = 0; fx < ctx.frames.size(); ++fx) {
        found.multiPhaseLists.push_back(collectFrameOwners(ctx, *ctx.frames[fx].fragment, &found.owners));
    }
    return found;
}

}  // namespace

const PidToPid& Context::phaseOwners() const {
    return cachedPhaseOwners.fill(*this, &collectPhaseOwners).owners;
}

const pma::Vector<LengthType>& Context::multiPhaseLists(std::size_t fx) const {
    return cachedPhaseOwners.fill(*this, &collectPhaseOwners).multiPhaseLists[fx];
}

namespace {

// Invalid when no owner resolves (an orphan is OwnershipListing's
// subject) or the owner's cell is outside the enum (ExpressionTypeInvalid's).
dna3::ExpressionType ownerTypeOf(const Context& ctx, const PidToPid& phaseOwners, PersistentId phase) {
    const auto it = phaseOwners.find(phase);
    if (it == phaseOwners.end()) {
        return dna3::ExpressionType::Invalid;
    }
    const auto* owner = findExpression(ctx, it->second);
    if (owner == nullptr) {
        return dna3::ExpressionType::Invalid;
    }
    const auto types = fragmentAt(ctx, *owner).expressions().types();
    if (owner->ordinal >= types.length()) {
        return dna3::ExpressionType::Invalid;
    }
    const auto type = types[owner->ordinal];
    return type == dna3::ExpressionType::Authored || type == dna3::ExpressionType::Computed ? type
                                                                                            : dna3::ExpressionType::Invalid;
}

// Member phases of a triplet's complex-pose Combine; empty when the
// complex phase is unresolvable.
PidSet complexPoseMembers(const Context& ctx, const CorrectiveTriplet& triplet) {
    auto members = impl::makeHashed<PidSet>(ctx.alloc);
    const auto* complexSlot = findPhase(ctx, triplet.complex);
    if (complexSlot == nullptr) {
        return members;
    }
    const auto inputs = inputsAt(ctx, *complexSlot);
    const auto length = inputs.length();
    for (LengthType i = 0; i < length; ++i) {
        members.insert(inputs[i]);
    }
    return members;
}

// Whether a PSD definition lists a phase of `owner` (an expression the set
// defines), in any column. An expression of several phases keeps the
// answer in `ownersListed`, so its list is not walked once per asking
// phase; one of a single phase has nothing to keep.
bool ownerListed(const Context& ctx,
                 const ExpressionIndex& index,
                 PersistentId ownerId,
                 const ObjectSlot& owner,
                 PidToBool& ownersListed) {
    const auto lists = fragmentAt(ctx, owner).expressions().expressionPhaseIds();
    if (owner.ordinal >= lists.length()) {
        return false;
    }
    const auto list = lists[owner.ordinal];
    const auto length = list.length();
    const bool several = length > 1u;
    if (several) {
        const auto kept = ownersListed.find(ownerId);
        if (kept != ownersListed.end()) {
            return kept->second;
        }
    }
    bool listed = false;
    for (LengthType k = 0; k < length && !listed; ++k) {
        listed = index.complexListed.count(list[k]) != 0u || index.targetListed.count(list[k]) != 0u ||
                 index.correctiveToDefinition.count(list[k]) != 0u;
    }
    if (several) {
        ownersListed.emplace(ownerId, listed);
    }
    return listed;
}

// The phase a Split chain from `phase` ends in - each Split's first input
// resolved through the set until a phase that is not a Split; null when a
// link is missing or the chain returns on itself. Memoised in `chainEnds`
// for every Split phase walked, each marked null as it is met, so a chain
// returning to one ends there and a phase is walked once per validate
// call.
PersistentId splitChainEnd(const Context& ctx, PidToPid& chainEnds, PersistentId phase) {
    const PersistentId first = phase;
    PersistentId end{};
    bool marked = false;
    for (;;) {
        const auto* slot = findPhase(ctx, phase);
        if (slot == nullptr) {
            break;
        }
        if (functionTypeAt(ctx, *slot) != dna3::ExpressionFunctionType::Split) {
            end = phase;
            break;
        }
        const auto memo = chainEnds.find(phase);
        if (memo != chainEnds.end()) {
            end = memo->second;
            break;
        }
        chainEnds.emplace(phase, end);
        marked = true;
        const auto inputs = inputsAt(ctx, *slot);
        if (inputs.length() == 0u) {
            break;
        }
        phase = inputs[0];
    }
    // The phases this walk marked take the end it found.
    for (phase = first; marked && !isNull(end);) {
        const auto memo = chainEnds.find(phase);
        const auto* slot = findPhase(ctx, phase);
        if (memo == chainEnds.end() || !isNull(memo->second) || slot == nullptr) {
            break;
        }
        memo->second = end;
        phase = inputsAt(ctx, *slot)[0];
    }
    return end;
}

// Whether the expression owning `phase` is a corrective: a phase of it sits
// in a PSD corrective list (`correctiveToDefinition`) or is a Split whose
// source chain ends in one. False when no owner resolves.
bool ownerIsCorrective(const Context& ctx,
                       const PidToPid& phaseOwners,
                       const PidToCorrective& correctiveToDefinition,
                       PidToPid& chainEnds,
                       PersistentId phase) {
    const auto it = phaseOwners.find(phase);
    if (it == phaseOwners.end()) {
        return false;
    }
    const auto* owner = findExpression(ctx, it->second);
    if (owner == nullptr) {
        return false;
    }
    const auto lists = fragmentAt(ctx, *owner).expressions().expressionPhaseIds();
    if (owner->ordinal >= lists.length()) {
        return false;
    }
    const auto list = lists[owner->ordinal];
    const auto length = list.length();
    for (LengthType k = 0; k < length; ++k) {
        if (correctiveToDefinition.count(list[k]) != 0u) {
            return true;
        }
        const auto* slot = findPhase(ctx, list[k]);
        if (slot == nullptr || functionTypeAt(ctx, *slot) != dna3::ExpressionFunctionType::Split) {
            continue;
        }
        const auto end = splitChainEnd(ctx, chainEnds, list[k]);
        if (!isNull(end) && correctiveToDefinition.count(end) != 0u) {
            return true;
        }
    }
    return false;
}

void insertColumn(PidSet& set, n2io::Buffer<const PersistentId> column, LengthType numIds) {
    for (LengthType i = 0; i < numIds && i < column.length(); ++i) {
        if (!isNull(column[i])) {
            set.insert(column[i]);
        }
    }
}

// The roles frame `fx`'s triplets give into `index` (not null), its
// stated triplets' alone past the steps ceiling, and the frame's steps.
void collectTriplets(const Context& ctx, std::size_t fx, ExpressionIndex* index) {
    const dna3::Fragment& f = *ctx.frames[fx].fragment;
    const impl::DefinitionRoles roles{f.psdDefinitions()};
    const auto add = [index, fx](const impl::Triplet& triplet) {
        if (!isNull(triplet.complex)) {
            index->complexListed.insert(triplet.complex);
        }
        if (!isNull(triplet.target)) {
            index->targetListed.insert(triplet.target);
        }
        if (!isNull(triplet.corrective)) {
            const ObjectSlot definition{static_cast<std::uint32_t>(fx), 0u, triplet.definition};
            const CorrectiveTriplet held{definition, triplet.complex};
            index->correctiveToDefinition.emplace(triplet.corrective, held);
        }
        return true;
    };
    N2IO_UNUSED(impl::forEachStatedTriplet(roles, [index, &add](const impl::Triplet& triplet) {
        index->holdsDefinition = true;
        return add(triplet);
    }));
    index->tripletsByPosition.push_back(impl::makeVec<impl::Triplet>(ctx.alloc));
    const pma::Vector<LengthType>& multiPhaseLists = ctx.multiPhaseLists(fx);
    if (multiPhaseLists.empty()) {
        index->numStepsByPosition.push_back(0u);
        return;
    }
    const impl::IdListColumn lists = f.expressions().expressionPhaseIds();
    const impl::PhaseIndex phases{f, multiPhaseLists, ctx.alloc};
    const impl::DefinitionRoleLists<impl::PhaseIndex> roleLists{roles, lists, phases};
    index->numStepsByPosition.push_back(impl::numStepsByPosition(roleLists));
    if (index->numStepsByPosition.back() <= kMaxNumPSDStepsByPosition) {
        pma::Vector<impl::Triplet>& byPosition = index->tripletsByPosition.back();
        N2IO_UNUSED(impl::forEachTripletByPosition(roleLists, [&add, &byPosition](const impl::Triplet& triplet) {
            byPosition.push_back(triplet);
            return add(triplet);
        }));
    }
}

// The phases `f`'s functions name as inputs, into `consumed` (not null).
void collectConsumed(const dna3::Fragment& f, PidSet* consumed) {
    const auto phases = f.expressionPhases();
    const auto ids = phases.ids();
    // Read through the resolved column: the handle tests its data
    // cache on every index.
    const PersistentId* phaseIds = ids.data();
    const auto inputLists = phases.inputPhaseIds();
    const auto numEntries = ids.length() < inputLists.length() ? ids.length() : inputLists.length();
    for (LengthType i = 0; i < numEntries; ++i) {
        // The input row a slot holding no id retains consumes
        // nothing.
        if (isNull(phaseIds[i])) {
            continue;
        }
        const auto inputs = inputLists[i];
        insertColumn(*consumed, inputs, inputs.length());
    }
}

ExpressionIndex collectExpressionIndex(const Context& ctx) {
    ExpressionIndex index{impl::makeHashed<PidSet>(ctx.alloc),
                          impl::makeHashed<PidSet>(ctx.alloc),
                          impl::makeHashed<PidToCorrective>(ctx.alloc),
                          false,
                          impl::makeHashed<PidSet>(ctx.alloc),
                          impl::makeVec<std::uint64_t>(ctx.alloc),
                          impl::makeVec<pma::Vector<impl::Triplet>>(ctx.alloc)};
    for (std::size_t fx = 0; fx < ctx.frames.size(); ++fx) {
        collectTriplets(ctx, fx, &index);
        collectConsumed(*ctx.frames[fx].fragment, &index.consumed);
    }
    return index;
}

}  // namespace

const ExpressionIndex& Context::expressionIndex() const {
    return cachedExpressionIndex.fill(*this, &collectExpressionIndex);
}

void checkPSDStepsByPosition(const Context& ctx, Reporter& reporter) {
    if (!ctx.cachedExpressionIndex.built) {
        return;
    }
    const ExpressionIndex& index = ctx.cachedExpressionIndex.table;
    for (std::size_t fx = 0; fx < ctx.frames.size() && reporter.keepWalking(); ++fx) {
        if (index.numStepsByPosition[fx] > kMaxNumPSDStepsByPosition) {
            reporter.setFrame(*ctx.frames[fx].fragment);
            Issue issue = makeIssue(IssueCode::NumPSDStepsByPosition, 0u, "targetExpressionPhaseIds");
            issue.subIndex = index.numStepsByPosition[fx];
            issue.measure = static_cast<float>(kMaxNumPSDStepsByPosition);
            reporter.report(issue);
        }
    }
}

namespace {

// Whether every frame's roles by position were read: none passes the
// steps ceiling.
bool readsEveryRoleByPosition(const ExpressionIndex& index) {
    return std::all_of(index.numStepsByPosition.begin(), index.numStepsByPosition.end(), [](std::uint64_t num) {
        return num <= kMaxNumPSDStepsByPosition;
    });
}

void checkExpressionsFrame(const Context& ctx, Reporter& reporter, const Frame& frame, PidToBool& ownersListed) {
    const dna3::Fragment& f = *frame.fragment;
    const bool shapes = ctx.config.selects(IssueType::Shapes);
    const bool values = ctx.config.selects(IssueType::Values);
    const bool coverage = ctx.config.selects(IssueType::Coverage);
    const std::uint32_t unitId = 0;
    if (values && unitAdmitted(ctx, frame, dna3::units::expressionIdTable, unitId)) {
        const auto expressions = f.expressions();
        const auto ids = expressions.ids();
        const auto types = expressions.types();
        forEachAdmittedSlot(ctx, reporter, ids, types.length(), [&](LengthType i) {
            if (types[i] != dna3::ExpressionType::Authored && types[i] != dna3::ExpressionType::Computed) {
                Issue issue = makeIssue(IssueCode::ExpressionTypeInvalid, unitId, "types");
                issue.object = idAt(ids, i);
                issue.index = i;
                reporter.report(issue);
            }
        });
    }
    if ((shapes || coverage) && unitAdmitted(ctx, frame, dna3::units::expressionPhaseIdTable, unitId)) {
        const ExpressionIndex& index = ctx.expressionIndex();
        const auto phases = f.expressionPhases();
        const auto ids = phases.ids();
        const auto driving = phases.drivingControlIds();
        const auto flags = phases.flags();
        const auto functionTypes = phases.functionTypes();
        const auto inputLists = phases.inputPhaseIds();
        const auto multiplierLists = phases.multipliers();
        const auto splitJointLists = phases.splitJointIds();
        const auto splitMapLists = phases.splitMapIds();
        forEachAdmittedSlot(ctx, reporter, ids, functionTypes.length(), [&](LengthType i) {
            const auto id = idAt(ids, i);
            const auto type = functionTypes[i];
            const auto inputs = impl::rowOf(inputLists, i);
            const auto ownerType = isNull(id) ? dna3::ExpressionType::Invalid : ownerTypeOf(ctx, ctx.phaseOwners(), id);

            bool shapeOk = true;
            switch (type) {
            case dna3::ExpressionFunctionType::Combine:
                shapeOk = inputs.length() == impl::rowOf(multiplierLists, i).length() &&
                          impl::rowOf(splitJointLists, i).length() == 0u && impl::rowOf(splitMapLists, i).length() == 0u;
                break;
            case dna3::ExpressionFunctionType::Split:
                shapeOk = inputs.length() == 1u;
                break;
            case dna3::ExpressionFunctionType::Invalid:
            default:
                shapeOk = false;  // unbound / unknown tag
                break;
            }
            if (shapeOk && type == dna3::ExpressionFunctionType::Split && ownerType == dna3::ExpressionType::Authored) {
                shapeOk = false;
            }
            if (shapeOk && type == dna3::ExpressionFunctionType::Combine && inputs.length() != 0u &&
                ownerType == dna3::ExpressionType::Computed) {
                // ownerTypeOf read Computed off this owner, so both lookups
                // hit; the tests are for the compiler, which cannot see that.
                const auto ownerId = ctx.phaseOwners().find(id);
                const auto* owner = ownerId != ctx.phaseOwners().end() ? findExpression(ctx, ownerId->second) : nullptr;
                shapeOk =
                    owner == nullptr || ownerListed(ctx, index, ownerId->second, *owner, ownersListed) || !holdsWholeAsset(ctx);
            }
            if (!shapeOk) {
                if (shapes) {
                    Issue issue = makeIssue(IssueCode::ExpressionFunctionShape, unitId, "functionTypes");
                    issue.object = id;
                    issue.index = i;
                    reporter.report(issue);
                }
            } else if (shapes && type == dna3::ExpressionFunctionType::Combine && ownerType == dna3::ExpressionType::Authored) {
                const auto numInputs = inputs.length();
                for (LengthType k = 0; k < numInputs && reporter.keepWalking(); ++k) {
                    if (ownerTypeOf(ctx, ctx.phaseOwners(), inputs[k]) != dna3::ExpressionType::Computed) {
                        continue;
                    }
                    Issue issue = makeIssue(IssueCode::ExpressionFunctionShape, unitId, "inputPhaseIds");
                    issue.object = id;
                    issue.reference = inputs[k];
                    issue.index = i;
                    issue.subIndex = k;
                    reporter.report(issue);
                }
            }

            const bool leaf = type == dna3::ExpressionFunctionType::Combine && inputs.length() == 0u;
            const bool undriven = i < driving.length() && isNull(driving[i]);
            if (coverage && leaf && undriven && i < flags.length() && (flags[i] & dna3::objectFlags::Exported) != 0u) {
                Issue issue = makeIssue(IssueCode::ExpressionWithoutValueSource, unitId, "drivingControlIds");
                issue.object = id;
                issue.index = i;
                reporter.report(issue);
            }
            if (coverage && leaf && undriven && ownerType == dna3::ExpressionType::Authored && index.consumed.count(id) == 0u &&
                index.targetListed.count(id) == 0u && holdsWholeAsset(ctx) && readsEveryRoleByPosition(index)) {
                Issue issue = makeIssue(IssueCode::ExpressionOrphan, unitId, "drivingControlIds");
                issue.object = id;
                issue.index = i;
                reporter.report(issue);
            }
        });
    }
}

// Every phase slot in walk order (fragments, slots): a control's first
// driven phase claims it, any later phase naming it reports. A slot
// holding no id is no phase: the cell it retains claims nothing.
void checkExpressionDrivers(const Context& ctx, Reporter& reporter) {
    auto driverOf = impl::makeHashed<PidMap>(ctx.alloc);
    for (std::size_t fx = 0; fx < ctx.frames.size() && reporter.keepWalking(); ++fx) {
        const dna3::Fragment& f = *ctx.frames[fx].fragment;
        reporter.setFrame(f);
        const auto ids = f.expressionPhases().ids();
        const PersistentId* phaseIds = ids.data();
        const auto driving = f.expressionPhases().drivingControlIds();
        const auto numEntries = ids.length() < driving.length() ? ids.length() : driving.length();
        for (LengthType i = 0; i < numEntries && reporter.keepWalking(); ++i) {
            if (isNull(driving[i]) || isNull(phaseIds[i])) {
                continue;
            }
            const ObjectSlot slot{static_cast<std::uint32_t>(fx), 0u, i};
            const auto claim = driverOf.emplace(driving[i], slot);
            if (claim.second) {
                continue;
            }
            const ObjectSlot& first = claim.first->second;
            Issue issue = makeIssue(IssueCode::ExpressionDrivingControlDuplicate, 0u, "drivingControlIds");
            issue.object = driving[i];
            issue.reference = idAt(fragmentAt(ctx, first).expressionPhases().ids(), first.ordinal);
            issue.index = i;
            reporter.report(issue);
        }
    }
}

}  // namespace

void checkExpressions(const Context& ctx, Reporter& reporter) {
    auto ownersListed = impl::makeHashed<PidToBool>(ctx.alloc);
    for (std::size_t fx = 0; fx < ctx.frames.size() && reporter.keepWalking(); ++fx) {
        const dna3::Fragment& f = *ctx.frames[fx].fragment;
        reporter.setFrame(f);
        checkExpressionsFrame(ctx, reporter, ctx.frames[fx], ownersListed);
    }
    if (ctx.config.selects(IssueType::Coverage)) {
        checkExpressionDrivers(ctx, reporter);
    }
}

void detectCycles(Reporter& reporter,
                  const pma::Vector<PersistentId>& seeds,
                  const AdjacencyMap& edges,
                  IssueCode code,
                  const char* field,
                  const pma::PolyAllocator<char>& alloc) {
    detectCycles(
        reporter,
        seeds,
        edges,
        [](PersistentId) { return true; },
        [&](PersistentId object, PersistentId reference) {
            Issue issue = makeIssue(code, 0u, field);
            issue.object = object;
            issue.reference = reference;
            reporter.report(issue);
        },
        alloc);
}

void checkExpressionGraph(const Context& ctx, Reporter& reporter) {
    auto seeds = impl::makeVec<PersistentId>(ctx.alloc);
    auto edges = impl::makeHashed<AdjacencyMap>(ctx.alloc);
    for (std::size_t fx = 0; fx < ctx.frames.size(); ++fx) {
        const dna3::Fragment& f = *ctx.frames[fx].fragment;
        {
            const auto phases = f.expressionPhases();
            const auto ids = phases.ids();
            const auto inputLists = phases.inputPhaseIds();
            const auto length = inputLists.length();
            for (LengthType i = 0; i < length; ++i) {
                const auto id = idAt(ids, i);
                if (isNull(id)) {
                    continue;
                }
                seeds.push_back(id);
                const auto inputs = inputLists[i];
                const auto numInputs = inputs.length();
                for (LengthType k = 0; k < numInputs; ++k) {
                    if (ctx.phases.count(inputs[k]) != 0u) {
                        edges[id].push_back(inputs[k]);
                    }
                }
            }
        }
    }
    detectCycles(reporter, seeds, edges, IssueCode::ExpressionGraphCycle, "inputPhaseIds", ctx.alloc);
}

namespace {

struct PSDRole {
    const char* field;
    dna3::ExpressionType required;
    bool inputs;

    // The PSDDefinitionFunctionType finding of `phase` failing the role in
    // definition slot `index`.
    Issue issue(PersistentId definition, LengthType index, PersistentId phase) const {
        Issue found = makeIssue(IssueCode::PSDDefinitionFunctionType, 0u, field);
        found.object = definition;
        found.reference = phase;
        found.index = index;
        return found;
    }
};

// Whether `phase` carries what `role` requires: a complex or corrective
// phase a Combine with inputs on a Computed expression, a target phase a
// Combine on an Authored one. Abstains (true) on a phase the set does not
// resolve - null / dangling belongs to DanglingReference - or whose owner
// is unresolved or typed Invalid.
bool fitsPSDRole(const Context& ctx, const PSDRole& role, PersistentId phase) {
    const auto* slot = findPhase(ctx, phase);
    if (slot == nullptr) {
        return true;
    }
    const auto ownerType = ownerTypeOf(ctx, ctx.phaseOwners(), phase);
    if (ownerType == dna3::ExpressionType::Invalid) {
        return true;
    }
    bool fits = ownerType == role.required && functionTypeAt(ctx, *slot) == dna3::ExpressionFunctionType::Combine;
    if (fits && role.inputs) {
        fits = inputsAt(ctx, *slot).length() != 0u;
    }
    return fits;
}

const PSDRole kComplexRole{"complexExpressionPhaseIds", dna3::ExpressionType::Computed, true};
const PSDRole kTargetRole{"targetExpressionPhaseIds", dna3::ExpressionType::Authored, false};
const PSDRole kCorrectiveRole{"correctiveExpressionPhaseIds", dna3::ExpressionType::Computed, true};

// The stated triplets' phases carry what their role requires, and a stated
// corrective is held by its definition's triplet alone, by admitted
// definition slot of frame `fx`.
void checkStatedPSDRoles(const Context& ctx, Reporter& reporter, const impl::DefinitionRoles& roles, std::size_t fx) {
    const PidToCorrective& correctiveToDefinition = ctx.expressionIndex().correctiveToDefinition;
    const auto& ids = roles.ids;
    forEachAdmittedSlot(ctx, reporter, ids, ids.length(), [&](LengthType i) {
        const PSDRole* const stated[impl::kNumDefinitionRoles] = {&kComplexRole, &kTargetRole, &kCorrectiveRole};
        for (impl::DefinitionRole role = impl::DefinitionRole::Complex; role != impl::DefinitionRole::Count;
             role = impl::nextRole(role)) {
            const impl::IdColumn& column = roles.columnOf(role);
            const PSDRole& required = *stated[static_cast<std::size_t>(role)];
            if (i < column.length() && !fitsPSDRole(ctx, required, column[i])) {
                reporter.report(required.issue(ids[i], i, column[i]));
            }
        }
        const PersistentId corrective = impl::DefinitionRoles::cell(roles.correctives, i);
        const auto held = isNull(ids[i]) ? correctiveToDefinition.end() : correctiveToDefinition.find(corrective);
        if (held != correctiveToDefinition.end() &&
            (held->second.definition.frame != fx || held->second.definition.ordinal != i)) {
            Issue issue = makeIssue(IssueCode::PSDCorrectiveDuplicate, 0u, kCorrectiveRole.field);
            issue.object = ids[i];
            issue.reference = corrective;
            issue.index = i;
            issue.subIndex = held->second.definition.ordinal;
            reporter.report(issue);
        }
    });
}

// The triplets by position's phases carry what their role requires, each
// phase once a triplet, a complex phase once a definition where its
// triplets repeat it; no triplet is walked in a frame past the steps
// ceiling, nor in one making no step.
void checkPSDRolesByPositionFrame(const Context& ctx, Reporter& reporter, const Frame& frame) {
    const impl::DefinitionRoles roles{frame.fragment->psdDefinitions()};
    LengthType lastDefinition = n2io::kInvalidSlot;
    PersistentId lastComplex{};
    for (const impl::Triplet& triplet : ctx.expressionIndex().tripletsByPosition[frameIndexOf(ctx, frame)]) {
        if (!reporter.keepWalking()) {
            return;
        }
        const LengthType d = triplet.definition;
        if (!objectAdmitted(ctx, roles.ids[d])) {
            continue;
        }
        const bool complexMoved = triplet.complex != impl::DefinitionRoles::cell(roles.complexes, d) &&
                                  (d != lastDefinition || triplet.complex != lastComplex);
        lastDefinition = d;
        lastComplex = triplet.complex;
        if (complexMoved && !fitsPSDRole(ctx, kComplexRole, triplet.complex)) {
            reporter.report(kComplexRole.issue(roles.ids[d], d, triplet.complex));
        }
        if (!isNull(triplet.target) && !fitsPSDRole(ctx, kTargetRole, triplet.target)) {
            reporter.report(kTargetRole.issue(roles.ids[d], d, triplet.target));
        }
        if (!isNull(triplet.corrective) && !fitsPSDRole(ctx, kCorrectiveRole, triplet.corrective)) {
            reporter.report(kCorrectiveRole.issue(roles.ids[d], d, triplet.corrective));
        }
    }
}

void checkPSDDefinitionsFrame(const Context& ctx, Reporter& reporter, const Frame& frame) {
    if (!unitAdmitted(ctx, frame, dna3::units::psdDefinitionIdTable, 0u)) {
        return;
    }
    checkStatedPSDRoles(ctx, reporter, impl::DefinitionRoles{frame.fragment->psdDefinitions()}, frameIndexOf(ctx, frame));
    checkPSDRolesByPositionFrame(ctx, reporter, frame);
}

// Widens `members` to a fixed point, each expanded once: a Split among them
// by the phase its chain ends in, a corrective - a member itself or such an
// end - by its complex pose, so a pose layered on correctives is reached
// through the members those correctives combine. False when nothing was
// added.
bool addMemberCorrectivePoses(const Context& ctx,
                              const PidToCorrective& correctiveToDefinition,
                              PidToPid& chainEnds,
                              PidSet& members) {
    bool widened = false;
    auto frontier = impl::makeHashed<PidSet>(ctx.alloc);
    frontier.insert(members.begin(), members.end());
    while (!frontier.empty()) {
        auto added = impl::makeHashed<PidSet>(ctx.alloc);
        for (PidSet::const_iterator it = frontier.begin(); it != frontier.end(); ++it) {
            const auto end = splitChainEnd(ctx, chainEnds, *it);
            const auto inner = correctiveToDefinition.find(end);
            if (inner == correctiveToDefinition.end()) {
                if (!isNull(end) && members.insert(end).second) {
                    widened = true;
                }
                continue;
            }
            const auto innerMembers = complexPoseMembers(ctx, inner->second);
            for (PidSet::const_iterator member = innerMembers.begin(); member != innerMembers.end(); ++member) {
                if (members.insert(*member).second) {
                    added.insert(*member);
                    widened = true;
                }
            }
        }
        frontier = std::move(added);
    }
    return widened;
}

// A PSD control's output is the phase it drives, which must belong to a
// corrective; its inputs must reach the complex pose of the definition that
// corrective belongs to.
void checkPSDControlsFrame(const Context& ctx,
                           Reporter& reporter,
                           const Frame& frame,
                           const PidToCorrective& correctiveToDefinition,
                           const PidToPid& drivenByControl,
                           PidToPid& chainEnds) {
    if (!holdsWholeAsset(ctx) || !ctx.expressionIndex().holdsDefinition) {
        return;
    }
    const dna3::Fragment& f = *frame.fragment;
    const PidToPid& phaseOwners = ctx.phaseOwners();
    for (const auto chunk : frame.chunkIds) {
        if (!(reporter.keepWalking())) {
            break;
        }
        if (!unitAdmitted(ctx, frame, dna3::units::psdControlIdTable, chunk)) {
            continue;
        }
        const auto controls = f.psdControls(chunk);
        const auto ids = controls.ids();
        const auto inputLists = controls.inputControlIds();
        const auto length = ids.length();
        for (LengthType i = 0; i < length && reporter.keepWalking(); ++i) {
            const auto control = ids[i];
            if (isNull(control) || !objectAdmitted(ctx, control)) {
                continue;
            }
            const auto driven = drivenByControl.find(control);
            if (driven == drivenByControl.end()) {
                continue;
            }
            const PersistentId& output = driven->second;
            if (ownerTypeOf(ctx, phaseOwners, output) != dna3::ExpressionType::Invalid &&
                !ownerIsCorrective(ctx, phaseOwners, correctiveToDefinition, chainEnds, output)) {
                Issue issue = makeIssue(IssueCode::PSDControlOutputType, chunk, nullptr);
                issue.object = control;
                issue.reference = output;
                issue.index = i;
                reporter.report(issue);
                continue;
            }
            const auto definition = correctiveToDefinition.find(splitChainEnd(ctx, chainEnds, output));
            if (definition == correctiveToDefinition.end()) {
                continue;
            }
            // The set is widened through its member correctives only when the
            // pose's own members vouch for no input.
            auto members = complexPoseMembers(ctx, definition->second);
            const auto inputs = impl::rowOf(inputLists, i);
            const auto numInputs = inputs.length();
            if (!members.empty() && numInputs != 0u) {
                bool found = false;
                bool validated = false;
                for (bool widened = false; !found;) {
                    for (LengthType k = 0; k < numInputs && !found; ++k) {
                        const auto drivenIt = drivenByControl.find(inputs[k]);
                        if (drivenIt == drivenByControl.end()) {
                            continue;
                        }
                        validated = true;
                        const PersistentId& drivenPhase = drivenIt->second;
                        if (members.count(drivenPhase) != 0u) {
                            found = true;
                            break;
                        }
                        // A chain that resolves nowhere reaches nothing, a null member included.
                        const auto reached = splitChainEnd(ctx, chainEnds, drivenPhase);
                        if (isNull(reached)) {
                            continue;
                        }
                        if (reached != drivenPhase && members.count(reached) != 0u) {
                            found = true;
                            break;
                        }
                        const auto sourceDefinition = correctiveToDefinition.find(reached);
                        if (sourceDefinition == correctiveToDefinition.end() ||
                            !ownerIsCorrective(ctx, phaseOwners, correctiveToDefinition, chainEnds, reached)) {
                            continue;
                        }
                        const auto sourceMembers = complexPoseMembers(ctx, sourceDefinition->second);
                        if (sourceMembers.empty()) {
                            continue;
                        }
                        bool contained = true;
                        for (PidSet::const_iterator it = sourceMembers.begin(); it != sourceMembers.end(); ++it) {
                            if (members.count(*it) == 0u) {
                                contained = false;
                                break;
                            }
                        }
                        found = contained;
                    }
                    if (found || !validated || widened ||
                        !addMemberCorrectivePoses(ctx, correctiveToDefinition, chainEnds, members)) {
                        break;
                    }
                    widened = true;
                }
                if (validated && !found) {
                    Issue issue = makeIssue(IssueCode::PSDControlDefinitionAgreement, chunk, "inputControlIds");
                    issue.object = control;
                    issue.reference = idAt(fragmentAt(ctx, definition->second.definition).psdDefinitions().ids(),
                                           definition->second.definition.ordinal);
                    issue.index = i;
                    reporter.report(issue);
                }
            }
        }
    }
}

N2IO_IGNORE_USELESS_CAST_PUSH

// The phase columns the nesting reads, each frame's read once: the walk
// asks of every input of every complex phase whether it stands for a
// corrective.
class NestingReader {
public:
    NestingReader(const Context& ctx, PidToPid& chainEnds) :
        ctx_{ctx},
        chainEnds_{chainEnds},
        correctiveToDefinition_{ctx.expressionIndex().correctiveToDefinition},
        functionTypes_{impl::makeVec<av::ConstArrayView<dna3::ExpressionFunctionType>>(ctx.alloc)},
        inputs_{impl::makeVec<impl::IdListColumn>(ctx.alloc)} {
        for (const Frame& frame : ctx.frames) {
            const auto phases = frame.fragment->expressionPhases();
            const auto functionTypes = phases.functionTypes();
            functionTypes_.push_back({functionTypes.data(), static_cast<std::size_t>(functionTypes.length())});
            inputs_.push_back(phases.inputPhaseIds());
        }
    }

    const Context& context() const {
        return ctx_;
    }

    // The inputs of `phase`; none for a phase the set does not key.
    impl::IdColumn inputsOf(PersistentId phase) const {
        const auto* slot = findPhase(ctx_, phase);
        return slot == nullptr ? impl::IdColumn{} : impl::rowOf(inputs_[slot->frame], slot->ordinal);
    }

    // The triplet whose corrective the keyed `input` stands for through its
    // Split chain; nullptr for a base input and for an unkeyed one, which
    // `*keyed` tells apart.
    const CorrectiveTriplet* listedTriplet(PersistentId input, bool* keyed) const {
        const auto* slot = findPhase(ctx_, input);
        *keyed = slot != nullptr;
        if (slot == nullptr) {
            return nullptr;
        }
        const auto& functionTypes = functionTypes_[slot->frame];
        const bool split = slot->ordinal < functionTypes.size() &&
                           functionTypes[static_cast<std::size_t>(slot->ordinal)] == dna3::ExpressionFunctionType::Split;
        const auto held = correctiveToDefinition_.find(split ? splitChainEnd(ctx_, chainEnds_, input) : input);
        return held == correctiveToDefinition_.end() ? nullptr : &held->second;
    }

private:
    const Context& ctx_;
    PidToPid& chainEnds_;
    const PidToCorrective& correctiveToDefinition_;
    // Read through the resolved column: the handle tests its data cache on
    // every index.
    pma::Vector<av::ConstArrayView<dna3::ExpressionFunctionType>> functionTypes_;
    pma::Vector<impl::IdListColumn> inputs_;
};

N2IO_IGNORE_USELESS_CAST_POP

// A complex phase's base inputs: its keyed inputs standing for no
// triplet's corrective, as listed, ascending and distinct.
pma::Vector<PersistentId> baseInputsOf(const Context& ctx, const NestingReader& reader, PersistentId complex) {
    auto bases = impl::makeVec<PersistentId>(ctx.alloc);
    const impl::IdColumn inputs = reader.inputsOf(complex);
    for (LengthType i = 0; i < inputs.length(); ++i) {
        bool keyed = false;
        if (reader.listedTriplet(inputs[i], &keyed) == nullptr && keyed) {
            bases.push_back(inputs[i]);
        }
    }
    std::sort(bases.begin(), bases.end(), impl::idLess);
    bases.erase(std::unique(bases.begin(), bases.end()), bases.end());
    return bases;
}

// A complex phase listing a corrective, and the complex phase of that
// corrective's triplet.
struct CorrectiveListing {
    PersistentId complex;
    PersistentId listed;
};

// The listings of every complex phase a triplet of the set reads, each
// once, ordered by complex phase and listed phase: each complex phase is
// read once, however many triplets read it.
pma::Vector<CorrectiveListing> collectListings(const Context& ctx, const NestingReader& reader) {
    auto listings = impl::makeVec<CorrectiveListing>(ctx.alloc);
    for (const PersistentId complex : ctx.expressionIndex().complexListed) {
        const impl::IdColumn inputs = reader.inputsOf(complex);
        for (LengthType i = 0; i < inputs.length(); ++i) {
            bool keyed = false;
            const CorrectiveTriplet* listed = reader.listedTriplet(inputs[i], &keyed);
            if (listed != nullptr && findPhase(ctx, listed->complex) != nullptr) {
                listings.push_back(CorrectiveListing{complex, listed->complex});
            }
        }
    }
    const auto before = [](const CorrectiveListing& a, const CorrectiveListing& b) {
        return a.complex != b.complex ? impl::idLess(a.complex, b.complex) : impl::idLess(a.listed, b.listed);
    };
    std::sort(listings.begin(), listings.end(), before);
    listings.erase(std::unique(listings.begin(),
                               listings.end(),
                               [](const CorrectiveListing& a, const CorrectiveListing& b) {
                                   return a.complex == b.complex && a.listed == b.listed;
                               }),
                   listings.end());
    return listings;
}

N2IO_IGNORE_USELESS_CAST_PUSH

// The base inputs of phases read one after another: phase i's end at
// ends[i] of `ids`; `keys` their ids, ascending and distinct, once all are
// read.
struct FlatBases {
    pma::Vector<PersistentId> ids;
    pma::Vector<std::size_t> ends;
    pma::Vector<PersistentId> keys;
};

void appendBasesOf(const NestingReader& reader, const pma::Vector<PersistentId>& phases, FlatBases* flat) {
    for (const PersistentId phase : phases) {
        const auto bases = baseInputsOf(reader.context(), reader, phase);
        flat->ids.insert(flat->ids.end(), bases.begin(), bases.end());
        flat->ends.push_back(flat->ids.size());
    }
}

// Phases [first, last) of `flat`, each base input by its key's position.
impl::SlotLists keyedBases(const FlatBases& flat, std::size_t first, std::size_t last) {
    impl::SlotLists lists{flat.keys.get_allocator()};
    for (std::size_t i = first; i < last; ++i) {
        for (std::size_t j = i == 0u ? 0u : flat.ends[i - 1u]; j < flat.ends[i]; ++j) {
            const auto key = std::lower_bound(flat.keys.begin(), flat.keys.end(), flat.ids[j], impl::idLess) - flat.keys.begin();
            lists.add(static_cast<LengthType>(i - first), static_cast<LengthType>(key));
        }
    }
    lists.settle(static_cast<LengthType>(last - first));
    return lists;
}

// The base inputs of the nesting's seeds and of the phases its listings
// list, each id by its position in `keys` (ascending, distinct): seed k's
// at seedBases.of(k), listed phase d's, `listed` ascending, at
// listedBases.of(d).
struct NestingBases {
    pma::Vector<PersistentId> keys;
    pma::Vector<PersistentId> listed;
    impl::SlotLists seedBases;
    impl::SlotLists listedBases;
};

NestingBases collectNestingBases(const NestingReader& reader,
                                 const pma::Vector<CorrectiveListing>& listings,
                                 const pma::Vector<PersistentId>& seeds) {
    const Context& ctx = reader.context();
    auto listed = impl::makeVec<PersistentId>(ctx.alloc);
    for (const CorrectiveListing& listing : listings) {
        listed.push_back(listing.listed);
    }
    std::sort(listed.begin(), listed.end(), impl::idLess);
    listed.erase(std::unique(listed.begin(), listed.end()), listed.end());
    FlatBases flat{impl::makeVec<PersistentId>(ctx.alloc),
                   impl::makeVec<std::size_t>(ctx.alloc),
                   impl::makeVec<PersistentId>(ctx.alloc)};
    appendBasesOf(reader, seeds, &flat);
    appendBasesOf(reader, listed, &flat);
    flat.keys.assign(flat.ids.begin(), flat.ids.end());
    std::sort(flat.keys.begin(), flat.keys.end(), impl::idLess);
    flat.keys.erase(std::unique(flat.keys.begin(), flat.keys.end()), flat.keys.end());
    impl::SlotLists seedBases = keyedBases(flat, 0u, seeds.size());
    impl::SlotLists listedBases = keyedBases(flat, seeds.size(), flat.ends.size());
    return NestingBases{std::move(flat.keys), std::move(listed), std::move(seedBases), std::move(listedBases)};
}

// The seeds strictly inside each listed phase, found once a phase: phase
// d's, ascending, at [offsets[d], offsets[d + 1]) of `seeds`.
struct SeedsInside {
    pma::Vector<std::size_t> offsets;
    pma::Vector<LengthType> seeds;
};

SeedsInside collectSeedsInside(const NestingBases& bases, const pma::PolyAllocator<char>& alloc) {
    impl::ContainmentIndex containment{alloc};
    containment.settle(bases.seedBases, static_cast<LengthType>(bases.keys.size()));
    SeedsInside inside{impl::makeVec<std::size_t>(alloc), impl::makeVec<LengthType>(alloc)};
    auto candidates = impl::makeVec<LengthType>(alloc);
    inside.offsets.push_back(0u);
    for (LengthType d = 0; d < bases.listedBases.length(); ++d) {
        const auto members = bases.listedBases.of(d);
        const std::size_t offset = containment.collectCandidates(members, &candidates);
        for (std::size_t c = offset; c < candidates.size(); ++c) {
            const LengthType seed = containment.setAt(candidates[c]);
            if (containment.holdsAll(members, seed)) {
                inside.seeds.push_back(seed);
            }
        }
        candidates.resize(offset);
        std::sort(inside.seeds.begin() + static_cast<std::ptrdiff_t>(inside.offsets.back()), inside.seeds.end());
        inside.offsets.push_back(inside.seeds.size());
    }
    return inside;
}

// The nesting graph over the complex phases that list a corrective: an
// edge to the complex phase of each corrective listed, where it lists one
// too, and to each such complex phase strictly inside it.
AdjacencyMap nestingEdges(const NestingReader& reader,
                          const pma::Vector<CorrectiveListing>& listings,
                          pma::Vector<PersistentId>* seeds) {
    const Context& ctx = reader.context();
    // The listings come ordered by complex phase, so the seeds are
    // ascending.
    for (const CorrectiveListing& listing : listings) {
        if (seeds->empty() || !(seeds->back() == listing.complex)) {
            seeds->push_back(listing.complex);
        }
    }
    const NestingBases bases = collectNestingBases(reader, listings, *seeds);
    const SeedsInside inside = collectSeedsInside(bases, ctx.alloc);
    auto edges = impl::makeHashed<AdjacencyMap>(ctx.alloc);
    for (const CorrectiveListing& listing : listings) {
        auto& adjacent = edges[listing.complex];
        if (std::binary_search(seeds->begin(), seeds->end(), listing.listed, impl::idLess)) {
            adjacent.push_back(listing.listed);
        }
        const auto d = static_cast<std::size_t>(
            std::lower_bound(bases.listed.begin(), bases.listed.end(), listing.listed, impl::idLess) - bases.listed.begin());
        for (std::size_t i = inside.offsets[d]; i < inside.offsets[d + 1u]; ++i) {
            adjacent.push_back((*seeds)[static_cast<std::size_t>(inside.seeds[i])]);
        }
    }
    return edges;
}

N2IO_IGNORE_USELESS_CAST_POP

// The layering of the PSD triplets is acyclic. A cycle passes a complex
// phase listing a corrective, and between two such phases a containment
// chain is one strict subset of base inputs, so the graph holds those
// phases alone. Unchecked where a corrective may go unindexed: it would
// count as a base input.
void checkPSDNesting(const Context& ctx, Reporter& reporter, PidToPid& chainEnds) {
    if (!holdsWholeAsset(ctx) || !readsEveryRoleByPosition(ctx.expressionIndex())) {
        return;
    }
    const NestingReader reader{ctx, chainEnds};
    const pma::Vector<CorrectiveListing> listings = collectListings(ctx, reader);
    if (listings.empty()) {
        return;
    }
    auto seeds = impl::makeVec<PersistentId>(ctx.alloc);
    const AdjacencyMap edges = nestingEdges(reader, listings, &seeds);
    detectCycles(reporter, seeds, edges, IssueCode::PSDNestingCycle, "complexExpressionPhaseIds", ctx.alloc);
}

}  // namespace

void checkPSDTopology(const Context& ctx, Reporter& reporter) {
    // The reverse lookup in frame and table order, first sighting kept, so
    // the derivation agrees with psdDefinitions: driving control -> driven
    // phase.
    const PidToCorrective& correctiveToDefinition = ctx.expressionIndex().correctiveToDefinition;
    auto drivenByControl = impl::makeHashed<PidToPid>(ctx.alloc);
    auto chainEnds = impl::makeHashed<PidToPid>(ctx.alloc);
    for (std::size_t fx = 0; fx < ctx.frames.size(); ++fx) {
        const auto phases = ctx.frames[fx].fragment->expressionPhases();
        const auto ids = phases.ids();
        const auto driving = phases.drivingControlIds();
        const auto numEntries = ids.length() < driving.length() ? ids.length() : driving.length();
        for (LengthType i = 0; i < numEntries; ++i) {
            if (!isNull(driving[i]) && !isNull(ids[i])) {
                drivenByControl.emplace(driving[i], ids[i]);
            }
        }
    }
    for (std::size_t fx = 0; fx < ctx.frames.size() && reporter.keepWalking(); ++fx) {
        reporter.setFrame(*ctx.frames[fx].fragment);
        checkPSDDefinitionsFrame(ctx, reporter, ctx.frames[fx]);
        checkPSDControlsFrame(ctx, reporter, ctx.frames[fx], correctiveToDefinition, drivenByControl, chainEnds);
    }
    if (reporter.keepWalking()) {
        checkPSDNesting(ctx, reporter, chainEnds);
    }
}

void checkControls(const Context& ctx, Reporter& reporter) {
    if (!holdsWholeAsset(ctx)) {
        return;
    }
    auto driven = impl::makeHashed<PidSet>(ctx.alloc);
    bool mappingsAuthored = false;
    for (std::size_t fx = 0; fx < ctx.frames.size(); ++fx) {
        for (const auto chunk : ctx.frames[fx].chunkIds) {
            const auto entries = ctx.frames[fx].fragment->guiToRawMappings(chunk).mappings();
            const auto entryLength = entries.length();
            mappingsAuthored = mappingsAuthored || entryLength != 0u;
            for (LengthType m = 0; m < entryLength; ++m) {
                if (!isNull(entries[m].rawControlId)) {
                    driven.insert(entries[m].rawControlId);
                }
            }
        }
    }
    if (!mappingsAuthored) {
        return;
    }
    for (std::size_t fx = 0; fx < ctx.frames.size() && reporter.keepWalking(); ++fx) {
        const dna3::Fragment& f = *ctx.frames[fx].fragment;
        reporter.setFrame(f);
        for (const auto chunk : ctx.frames[fx].chunkIds) {
            if (!(reporter.keepWalking())) {
                break;
            }
            if (!unitAdmitted(ctx, ctx.frames[fx], dna3::units::rawControlIdTable, chunk)) {
                continue;
            }
            const auto ids = f.rawControls(chunk).ids();
            forEachAdmittedSlot(ctx, reporter, ids, ids.length(), [&](LengthType i) {
                if (!isNull(ids[i]) && driven.count(ids[i]) == 0u) {
                    Issue issue = makeIssue(IssueCode::OrphanRawControl, chunk, nullptr);
                    issue.severity = Severity::Warning;
                    issue.object = ids[i];
                    issue.index = i;
                    reporter.report(issue);
                }
            });
        }
    }
}

namespace {

// Whether the closure reports a mapping cell active at the LODs `mapping`
// holds naming a control active at the LODs `control` holds.
bool closureReports(const dna3::LODSet& mapping, const dna3::LODSet& control) {
    std::uint32_t outside = 0u;
    return !impl::anyLOD(control) || impl::lowestLODOutside(mapping, control, &outside);
}

// One control cell of a mapping entry of unit `chunk`: a control of the
// cell's kind stored in another unit reports, unless the closure reports
// the cell - where `closure`, the mapping's activity, is checked (not null):
// the control is active at no LOD, or not at every LOD the mapping is.
void checkGUIToRawMappingCell(const Context& ctx,
                              Reporter& reporter,
                              const dna3::LODSet* closure,
                              PersistentId control,
                              n2io::ObjectType type,
                              std::uint32_t chunk,
                              const char* field,
                              PersistentId mapping,
                              LengthType index) {
    if (control.objectType() != type) {
        return;
    }
    const ActivityMap& activity = ctx.activity();
    const auto found = activity.find(control);
    if (found == activity.end()) {
        return;
    }
    const n2io::UnitId controlUnit = found->second.unit;
    if (controlUnit == chunk) {
        return;
    }
    if (closure != nullptr && closureReports(*closure, found->second.set)) {
        return;
    }
    Issue issue = makeIssue(IssueCode::GUIToRawMappingUnitMismatch, chunk, field);
    issue.object = mapping;
    issue.reference = control;
    issue.index = index;
    issue.measure = static_cast<float>(controlUnit);
    reporter.report(issue);
}

}  // namespace

void checkGUIToRawMappings(const Context& ctx, Reporter& reporter) {
    const bool placement = ctx.config.selects(IssueType::LODClosure);
    const bool bands = ctx.config.selects(IssueType::Uniqueness);
    impl::GUIToRawRuns runs{impl::GUIToRawRuns::Earlier::Every, ctx.alloc};
    if (bands) {
        LengthType longest = 0;
        for (const Frame& frame : ctx.frames) {
            for (const auto chunk : frame.chunkIds) {
                if (unitAdmitted(ctx, frame, dna3::units::guiToRawMapping, chunk)) {
                    longest = std::max(longest, frame.fragment->guiToRawMappings(chunk).mappings().length());
                }
            }
        }
        runs.reserve(longest);
    }
    for (std::size_t fx = 0; fx < ctx.frames.size() && reporter.keepWalking(); ++fx) {
        const Frame& frame = ctx.frames[fx];
        const dna3::Fragment& f = *frame.fragment;
        reporter.setFrame(f);
        for (const auto chunk : frame.chunkIds) {
            if (!reporter.keepWalking()) {
                break;
            }
            if (!unitAdmitted(ctx, frame, dna3::units::guiToRawMapping, chunk)) {
                continue;
            }
            const dna3::LODSet placed = entryActivity(frame, chunk);
            const dna3::LODSet* closure = impl::anyLOD(placed) && ctx.setsChecked ? &placed : nullptr;
            const auto entries = f.guiToRawMappings(chunk).mappings();
            const auto entryLength = entries.length();
            if (bands) {
                runs.clear(entryLength);
            }
            for (LengthType m = 0; m < entryLength && reporter.keepWalking(); ++m) {
                const dna3::GUIToRawMapping entry = entries[m];
                if (placement) {
                    checkGUIToRawMappingCell(ctx,
                                             reporter,
                                             closure,
                                             entry.guiControlId,
                                             dna3::objects::GUIControl,
                                             chunk,
                                             "guiControlId",
                                             entry.guiId,
                                             m);
                    checkGUIToRawMappingCell(ctx,
                                             reporter,
                                             closure,
                                             entry.rawControlId,
                                             dna3::objects::RawControl,
                                             chunk,
                                             "rawControlId",
                                             entry.guiId,
                                             m);
                }
                if (bands) {
                    runs.keep(m, entry);
                }
            }
            if (bands && reporter.keepWalking()) {
                runs.check([&](IssueCode code, LengthType m, LengthType other) {
                    reporter.report(impl::guiToRawBandIssue(code, chunk, entries[m], m, other));
                    return reporter.keepWalking();
                });
            }
        }
    }
}

namespace {

void checkControlCell(const Context& ctx,
                      Reporter& reporter,
                      PersistentId ref,
                      std::uint32_t chunk,
                      const char* field,
                      PersistentId object,
                      LengthType index,
                      LengthType subIndex) {
    if (isNull(ref) || isDrivingControl(ref.objectType()) || ctx.defined.count(ref) == 0u) {
        return;
    }
    Issue issue = makeIssue(IssueCode::ControlReferenceTargetMismatch, chunk, field);
    issue.object = object;
    issue.reference = ref;
    issue.index = index;
    issue.subIndex = subIndex;
    reporter.report(issue);
}

void checkControlColumn(const Context& ctx,
                        Reporter& reporter,
                        n2io::Buffer<const PersistentId> ids,
                        std::uint32_t chunk,
                        const char* field,
                        PersistentId object,
                        LengthType index) {
    const auto length = ids.length();
    for (LengthType k = 0; k < length && reporter.keepWalking(); ++k) {
        checkControlCell(ctx, reporter, ids[k], chunk, field, object, index, k);
    }
}

template<class TView>
void checkConstraintControls(const Context& ctx, Reporter& reporter, std::uint32_t chunk, const TView& view, const char* field) {
    const auto ids = view.ids();
    const auto controls = view.targetWeightControlIds();
    forEachAdmittedSlot(ctx, reporter, ids, controls.length(), [&](LengthType c) {
        checkControlColumn(ctx, reporter, controls[c], chunk, field, idAt(ids, c), c);
    });
}

void checkControlReferencesFrame(const Context& ctx, Reporter& reporter, const Frame& frame) {
    const dna3::Fragment& f = *frame.fragment;
    const auto admitted = [&](n2io::UnitType unit, std::uint32_t chunk) { return unitAdmitted(ctx, frame, unit, chunk); };
    if (admitted(dna3::units::expressionPhaseIdTable, 0u)) {
        const auto phases = f.expressionPhases();
        const auto ids = phases.ids();
        const auto driving = phases.drivingControlIds();
        forEachAdmittedSlot(ctx, reporter, ids, driving.length(), [&](LengthType p) {
            checkControlCell(ctx, reporter, driving[p], 0u, "expressionPhases.drivingControlIds", idAt(ids, p), p, 0u);
        });
    }
    for (const auto chunk : frame.chunkIds) {
        if (!(reporter.keepWalking())) {
            break;
        }
        if (admitted(dna3::units::psdControlIdTable, chunk)) {
            const auto controls = f.psdControls(chunk);
            const auto ids = controls.ids();
            const auto inputs = controls.inputControlIds();
            forEachAdmittedSlot(ctx, reporter, ids, inputs.length(), [&](LengthType c) {
                checkControlColumn(ctx, reporter, inputs[c], chunk, "psdControls.inputControlIds", idAt(ids, c), c);
            });
        }
        if (admitted(dna3::units::deltaBlock, chunk)) {
            const auto blocks = f.deltaBlocks(chunk).blocks();
            const auto length = blocks.length();
            for (LengthType b = 0; b < length && reporter.keepWalking(); ++b) {
                if (!objectAdmitted(ctx, blocks[b].deltaGroupId())) {
                    continue;
                }
                checkControlColumn(ctx,
                                   reporter,
                                   blocks[b].controlIds(),
                                   chunk,
                                   "deltaBlocks.controlIds",
                                   blocks[b].deltaGroupId(),
                                   b);
            }
        }
        if (admitted(dna3::units::rbfPoseIdTable, chunk)) {
            const auto poses = f.rbfPoses(chunk);
            const auto ids = poses.ids();
            const auto inputs = poses.inputControlIds();
            forEachAdmittedSlot(ctx, reporter, ids, inputs.length(), [&](LengthType p) {
                checkControlColumn(ctx, reporter, inputs[p], chunk, "rbfPoses.inputControlIds", idAt(ids, p), p);
            });
        }
        if (admitted(dna3::units::blendShapeChannelIdTable, chunk)) {
            const auto channels = f.blendShapeChannels(chunk);
            const auto ids = channels.ids();
            const auto controlIds = channels.controlIds();
            forEachAdmittedSlot(ctx, reporter, ids, controlIds.length(), [&](LengthType c) {
                checkControlCell(ctx, reporter, controlIds[c], chunk, "blendShapeChannels.controlIds", idAt(ids, c), c, 0u);
            });
        }
        if (admitted(dna3::units::animatedMapMapping, chunk) && ctx.nullAdmitted) {
            const auto entries = f.animatedMapMappings(chunk).mappings();
            const auto length = entries.length();
            for (LengthType m = 0; m < length && reporter.keepWalking(); ++m) {
                checkControlCell(ctx,
                                 reporter,
                                 entries[m].controlId,
                                 chunk,
                                 "animatedMapMappings.controlId",
                                 PersistentId{},
                                 m,
                                 0u);
            }
        }
        if (admitted(dna3::units::mlGather, chunk)) {
            const auto gathers = f.mlGathers(chunk).gathers();
            const auto length = gathers.length();
            for (LengthType i = 0; i < length && reporter.keepWalking(); ++i) {
                if (!objectAdmitted(ctx, gathers[i].mlOperationId())) {
                    continue;
                }
                checkControlColumn(ctx,
                                   reporter,
                                   gathers[i].inputControlIds(),
                                   chunk,
                                   "mlGathers.inputControlIds",
                                   gathers[i].mlOperationId(),
                                   i);
            }
        }
        if (admitted(dna3::units::transformConstraintIdTable, chunk)) {
            checkConstraintControls(ctx,
                                    reporter,
                                    chunk,
                                    f.transformConstraints(chunk),
                                    "transformConstraints.targetWeightControlIds");
        }
        if (admitted(dna3::units::directionConstraintIdTable, chunk)) {
            checkConstraintControls(ctx,
                                    reporter,
                                    chunk,
                                    f.directionConstraints(chunk),
                                    "directionConstraints.targetWeightControlIds");
        }
    }
}

}  // namespace

void checkControlReferences(const Context& ctx, Reporter& reporter) {
    for (std::size_t fx = 0; fx < ctx.frames.size() && reporter.keepWalking(); ++fx) {
        const dna3::Fragment& f = *ctx.frames[fx].fragment;
        reporter.setFrame(f);
        checkControlReferencesFrame(ctx, reporter, ctx.frames[fx]);
    }
}

}  // namespace validation

}  // namespace dna3algo
