// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "riglogic5/Defs.h"
#include "riglogic5/riglogic/Compilation.h"
#include "riglogic5/types/AddressSpace.h"
#include "riglogic5/types/Aliases.h"

#include <cstddef>
#include <cstdint>

namespace rl5 {

// The width of the plan's own indices: a plan past it is refused at the link with `Status::PlanCeilingExceeded`.
using PlanIndex = std::uint16_t;

struct PortView {
    AddressSpace addressSpace;
    SlotList slots;
};

struct PortSpan;

// One side of a step's declared lists, one list a space the chunk declared, in declaration order: `length()` of them,
// each view formed where asked from the list's span, over the slots built at compile and held with the unit from the
// amend on or, a list of consecutive slots, over none.
class RL5API_TYPE PortLists {
public:
    PortLists() :
        spans{nullptr},
        slots{nullptr},
        numLists{} {
    }

    PortLists(const PortSpan* spans_, const Slot* slots_, std::size_t numLists_) :
        spans{spans_},
        slots{slots_},
        numLists{numLists_} {
    }

    std::size_t length() const {
        return numLists;
    }

    // The list at `index`: one at or past `length()` is a defect, asserted and never refused.
    RL5API_MEMBER PortView operator[](std::size_t index) const;

private:
    const PortSpan* spans;
    const Slot* slots;
    std::size_t numLists;
};

enum class StepType : std::uint8_t {
    Compute,
    Transfer,
    Prepare
};

// One step of one LOD's plan. A Compute or a Prepare step is one declared chunk, `chunk`, of the unit
// `compilation` names, over every lane at that LOD, run by the module registered for
// (`compilation.unitType`, backend); a Prepare step is a chunk of `ChunkType::Prepare`, which writes no slot.
// `compilation` and `chunk` are meaningless on a Transfer step. A Transfer step moves the slots
// in `reads` between the host view and `backend`'s device copy in `direction`, placed by the rig where the
// next reader of those slots runs on the other side of that boundary; `direction` is meaningless on a
// Compute or Prepare step. A LOD's steps are listed in evaluation order, a unit's chunks directly behind
// one another wherever the declared ports put no other unit's step between them; `dependencies` are the
// earlier steps of the same list this one must follow: the writers of what it reads, the steps reading a
// slot it writes at a stage ahead of its unit type's (`Ports::read`'s `after`), the co-writers it composes
// after, the step that clears a slot it reads ahead of every writer, and the nearest Prepare chunk of its
// unit declared ahead of it. Steps that do not follow one another, directly or through others, may be
// evaluated at once under different threads (`RigLogic::evaluate`). `size` is the module's measure of the
// chunk's work (`ChunkConfig::size`). `reads` and `writes` are the chunk's lists, the slots it declared in
// declaration order. The plan is data a backend dispatches and an integrator threads by; RigLogic never schedules threads.
struct Step {
    StepType type;
    CompilationId compilation;
    Backend backend;
    std::uint32_t chunk;
    SyncDirection direction;
    ConstArrayView<PlanIndex> dependencies;
    PortLists reads;
    PortLists writes;
    std::uint32_t size;
};

struct PlanStep;
struct PublishedUnit;

// One LOD's plan, one step a record the plan holds, in list order: `length()` of them, each step formed where asked
// from its record and its unit, over the records the plan holds until its next amend, link, schedule or remove and
// the units of the rig's generation it was taken at.
class RL5API_TYPE StepList {
public:
    StepList() :
        records{nullptr},
        units{nullptr},
        dependencies{nullptr},
        numSteps{} {
    }

    StepList(const PlanStep* records_, const PublishedUnit* units_, const PlanIndex* dependencies_, std::size_t numSteps_) :
        records{records_},
        units{units_},
        dependencies{dependencies_},
        numSteps{numSteps_} {
    }

    std::size_t length() const {
        return numSteps;
    }

    // The step at `index`: one at or past `length()` is a defect, asserted and never refused.
    RL5API_MEMBER Step operator[](std::size_t index) const;

private:
    const PlanStep* records;
    const PublishedUnit* units;
    const PlanIndex* dependencies;
    std::size_t numSteps;
};

// The plans of a rig's LODs and the units they run. The rig's own (`RigLogic::plan`) is scheduled at its create and
// swapped for the link of a host's at a `RigLogic::schedule` that swaps: one `create` makes, which `RigLogic::amend`,
// `RigLogic::link` and `RigLogic::schedule` fill. Its units are destroyed through their rig's modules. Holding units,
// amended ids or a link, it is used with the rig that amended or linked it alone and within that rig's lifetime: with
// another rig, one created after it ended included, it is a caller's defect the library does not detect; the StalePlan
// the three answer for what they tell apart by value is a help, not this rule.
class RL5API_TYPE EvaluationPlan {
private:
    explicit EvaluationPlan(MemoryResource* memRes_);

public:
    RL5API_MEMBER ~EvaluationPlan();
    RL5API_MEMBER static EvaluationPlan* create(MemoryResource* memRes = nullptr);
    RL5API_MEMBER static void destroy(const EvaluationPlan* instance);

    // Destroys here the unit amended under `id`, leaving the plan with no link; an id it does not hold changes nothing.
    RL5API_MEMBER void remove(CompilationId id);

    // The steps of `lod`'s plan: none at a LOD that has none (`RigLogic::resident`).
    RL5API_MEMBER StepList steps(std::uint32_t lod) const;
    // The positions of `unitType`'s Prepare and Compute steps in `lod`'s list, increasing; empty for a LOD that has no plan,
    // an absent type or LOD.
    RL5API_MEMBER ConstArrayView<PlanIndex> steps(std::uint32_t lod, UnitType unitType) const;
    // The ids of the units holding a Compute chunk on a cycle of the steps no split of a Prepare chunk opens, where the last
    // link into this plan was refused PortCycle over such a cycle: of every LOD the link orders but one it refuses for another
    // reason ahead of placing the steps; each once, in no stated order. Empty where the last link was not refused over a
    // cycle. Every link, every amend taking a unit and every remove of a unit the plan holds empties them: a holder removing
    // the units named copies the ids first. Valid until the plan's next amend, link or remove.
    RL5API_MEMBER ConstArrayView<CompilationId> cycles() const;

private:
    friend class RigLogic;
    friend class Differentiator;
    friend class RigInstance;
    friend struct EvaluationPlanAccess;
    struct Impl;
    // The resource `create` was handed, which frees this object: a schedule swaps `pImpl` between plans.
    MemoryResource* memRes;
    ScopedPtr<Impl, PolyAllocatorDestroy<Impl>> pImpl;
};

}  // namespace rl5

namespace pma {

template<>
struct DefaultInstanceCreator<rl5::EvaluationPlan> {
    using type = FactoryCreate<rl5::EvaluationPlan>;
};

template<>
struct DefaultInstanceDestroyer<rl5::EvaluationPlan> {
    using type = FactoryDestroy<rl5::EvaluationPlan>;
};

}  // namespace pma
