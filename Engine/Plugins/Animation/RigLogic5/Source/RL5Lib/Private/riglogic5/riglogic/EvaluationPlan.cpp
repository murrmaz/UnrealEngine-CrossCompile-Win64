// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "riglogic5/riglogic/EvaluationPlan.h"

#include "riglogic5/TypeDefs.h"
#include "riglogic5/riglogic/Plan.h"

#include <cassert>
#include <cstddef>
#include <cstdint>

namespace rl5 {

EvaluationPlan::EvaluationPlan(MemoryResource* memRes_) :
    memRes{memRes_},
    pImpl{makeScoped(PolyAllocatorCreate<Impl>{memRes_}, PolyAllocatorDestroy<Impl>{memRes_}, memRes_)} {
}

EvaluationPlan::~EvaluationPlan() = default;

EvaluationPlan* EvaluationPlan::create(MemoryResource* memRes) {
    AlignedDefaultAllocator<EvaluationPlan> alloc{memRes};
    EvaluationPlan* instance = alloc.allocateObject(1);
    new (instance) EvaluationPlan(alloc.getMemoryResource());
    return instance;
}

void EvaluationPlan::destroy(const EvaluationPlan* instance) {
    if (instance == nullptr) {
        return;
    }
    auto* mutableInstance = const_cast<EvaluationPlan*>(instance);
    AlignedDefaultAllocator<EvaluationPlan> alloc{mutableInstance->memRes};
    alloc.deleteObject(mutableInstance);
}

void EvaluationPlan::remove(CompilationId id) {
    pImpl->remove(id);
}

StepList EvaluationPlan::steps(std::uint32_t lod) const {
    if (!pImpl->lists(lod) || !pImpl->hasPlan(lod)) {
        return {};
    }
    const Vector<PlanStep>& records = pImpl->records[lod];
    return StepList{records.data(), pImpl->units.data(), pImpl->dependencies[lod].data(), records.size()};
}

Step StepList::operator[](std::size_t index) const {
    assert(index < numSteps);
    const PlanStep& record = records[index];
    const PublishedUnit& published = units[record.unitIndex];
    const ChunkPorts& chunk = published.ports->chunks[record.chunk];
    return Step{(chunk.type == ChunkType::Prepare) ? StepType::Prepare : StepType::Compute,
                published.compilation,
                published.backend,
                record.chunk,
                SyncDirection::HostToDevice,
                ConstArrayView<PlanIndex>{dependencies + dependenciesFirstOf(records, index),
                                          static_cast<std::size_t>(record.dependenciesEnd - dependenciesFirstOf(records, index))},
                published.ports->readLists(record.chunk),
                published.ports->writeLists(record.chunk),
                chunk.size};
}

PortView PortLists::operator[](std::size_t index) const {
    assert(index < numLists);
    const PortSpan& span = spans[index];
    return PortView{span.space, span.slotsIn(slots)};
}

ConstArrayView<CompilationId> EvaluationPlan::cycles() const {
    return ConstArrayView<CompilationId>{pImpl->cycleChunks.ids};
}

ConstArrayView<PlanIndex> EvaluationPlan::steps(std::uint32_t lod, UnitType unitType) const {
    if (!pImpl->lists(lod) || !pImpl->hasPlan(lod)) {
        return {};
    }
    const UnitTypeIndex& index = pImpl->byUnitType[lod];
    for (const UnitTypeGroup& group : index.groups) {
        if (group.unitType == unitType) {
            return ConstArrayView<PlanIndex>{index.positions.data() + group.first, group.length};
        }
    }
    return {};
}

}  // namespace rl5
