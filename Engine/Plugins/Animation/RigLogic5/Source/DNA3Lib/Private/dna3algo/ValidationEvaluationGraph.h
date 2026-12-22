// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "dna3algo/Common.h"
#include "dna3algo/ValidationContext.h"

#include <dna3/LODSets.h>
#include <dna3/Types.h>

#include <n2io/Macros.h>
#include <n2io/PersistentId.h>

N2IO_IGNORE_STDLIB_WARNINGS_PUSH
#include <cstddef>
#include <cstdint>
#include <functional>
N2IO_IGNORE_STDLIB_WARNINGS_POP

namespace dna3algo {

namespace validation {

// A node of EvaluationDependencyCycle's graph. An entry - a delta block, an
// RBF solver, a twist, a swing, a constraint, an ML scatter operation, a
// PSD control - by its id and the frame and
// chunk (`detail`) holding it; a relay by its id: a control, a joint's
// transform slot (`detail` the attribute componentNode keys it by), the transforms of 2^`detail`
// joints, `id` and those above it, read through the two relays of their
// halves or, for one joint, as its transform's slots, a pose's multipliers
// or outputs (`frame` the frame holding it), the controls the Gathers a
// strongly connected set of ML operations' lists reach read (`id` the
// set's first operation, `frame` and `detail` the reading scatters' frame
// and chunk, or all bits set where scatters of every chunk share it),
// a control's writers ahead of position `detail` of its writer list and
// from it on. A pose is two relays - its
// multipliers, which the solvers listing it read through, and its outputs,
// which they write through - or every solver would depend on itself
// through each pose it lists. The entries' roles precede the relays'.
struct EvaluationNode {
    enum class Role : std::uint32_t {
        DeltaBlock,
        RBFSolver,
        Twist,
        Swing,
        TransformConstraint,
        DirectionConstraint,
        MLOperation,
        PSDControl,
        Control,
        Component,
        ChainTransforms,
        PoseMultipliers,
        PoseOutputs,
        GatheredControls,
        ControlWritersBefore,
        ControlWritersFrom
    };

    PersistentId id;
    std::uint32_t frame;
    std::uint32_t detail;
    Role role;

    bool operator==(const EvaluationNode& other) const {
        return id == other.id && frame == other.frame && detail == other.detail && role == other.role;
    }

    bool entry() const {
        return role < Role::Control;
    }
};

struct EvaluationNodeHash {
    std::size_t operator()(const EvaluationNode& node) const {
        const std::hash<PersistentId> hashId;
        const std::size_t placed = combineHash(combineHash(hashId(node.id), node.frame), node.detail);
        return combineHash(placed, static_cast<std::size_t>(node.role));
    }
};

// A chunk of one frame holding entries, and the LODs its entries are
// active at.
struct EntryChunk {
    std::uint32_t frame;
    std::uint32_t chunk;
    dna3::LODSet set;

    EvaluationNode entryOf(PersistentId id, EvaluationNode::Role role) const {
        return EvaluationNode{id, frame, chunk, role};
    }
};

using EvaluationEdges = impl::Map<EvaluationNode, pma::Vector<EvaluationNode>, EvaluationNodeHash>;
using EvaluationNodeSet = impl::Set<EvaluationNode, EvaluationNodeHash>;

inline EvaluationNode controlNode(PersistentId control) {
    return EvaluationNode{control, 0u, 0u, EvaluationNode::Role::Control};
}

inline EvaluationNode writersRelay(PersistentId control, std::size_t position, EvaluationNode::Role role) {
    return EvaluationNode{control, 0u, static_cast<std::uint32_t>(position), role};
}

// Every edge leads from a reader to the slot it reads or from a slot to its
// writer; a relay reads relays of fewer joints, of fewer writers or of
// the strongly connected sets its own lists name, so every cycle passes an
// entry. A cell validate reads to build
// the graph adds one node and one edge at most, but for four. An aim
// entry's constrained joint adds three of each, its origin's translation
// slots. A chain of
// a constraint's path - its joints up to the stop below a common ancestor
// - is read through the fewest ChainTransforms relays covering it, one per
// set bit of its length, each entered once per joint and power of two: J
// joints of depth D enter J x (log2(D) + 1) relays of seven edges at most,
// and an entry one edge per relay its chains need. A writer of a control
// a step writes too adds two relays of two edges at most, the writers
// ahead of its position and from it on. An ML list entry or Gather input
// adds one edge, and up to two more for each chunk whose scatters reach it
// through a closure reading a control an ML operation of their chunk
// writes, kMaxNumMLChunkClosureReads such cells at most. `seeds` holds the entries reading a slot in the walk order
// EvaluationDependencyCycle states, whichever read enters an entry first,
// `activity` the LODs each entry is active at, `read` the component
// slots an entry reads. Delta blocks enter last, against the others' edges: a
// block reads controls alone and writes components alone, so a cycle
// passes it only between an entry writing a control it reads and one
// reading a component it writes.
struct EvaluationGraph {
    pma::Vector<EvaluationNode> seeds;
    EvaluationEdges edges;
    impl::Map<EvaluationNode, dna3::LODSet, EvaluationNodeHash> activity;
    EvaluationNodeSet read;
    bool controlWritten;

    explicit EvaluationGraph(const pma::PolyAllocator<char>& alloc) :
        seeds{impl::makeVec<EvaluationNode>(alloc)},
        edges{impl::makeHashed<EvaluationEdges>(alloc)},
        activity{impl::makeHashed<impl::Map<EvaluationNode, dna3::LODSet, EvaluationNodeHash>>(alloc)},
        read{impl::makeHashed<EvaluationNodeSet>(alloc)},
        controlWritten{false} {
    }

    // Whether `slot` is a node: a null id is none, nor is an id of another
    // kind than a driving control in a control cell. Every slot enters
    // through `reads` and `writes`, so none of those is ever found.
    static bool isSlot(const EvaluationNode& slot) {
        return !isNull(slot.id) && (slot.role != EvaluationNode::Role::Control || isDrivingControl(slot.id.objectType()));
    }

    bool written(const EvaluationNode& slot) const {
        return edges.find(slot) != edges.end();
    }

    // Whether `node` stands at `lod`: a relay at every LOD, an entry where its set states it.
    bool activeAt(const EvaluationNode& node, std::uint32_t lod) const {
        if (!node.entry()) {
            return true;
        }
        const auto placed = activity.find(node);
        return placed != activity.end() && placed->second.activeAt(lod);
    }

    // `reader` an entry or a relay. An edge repeating the one entered last
    // from its source enters nothing: a cycle closes through one of them
    // as through both.
    void reads(const EvaluationNode& reader, const dna3::LODSet& set, const EvaluationNode& slot) {
        if (!isSlot(slot)) {
            return;
        }
        auto& slots = edges[reader];
        if (reader.entry()) {
            activity.emplace(reader, set);
        }
        if (!slots.empty() && slots.back() == slot) {
            return;
        }
        slots.push_back(slot);
        if (slot.role == EvaluationNode::Role::Component) {
            read.insert(slot);
        }
    }

    // `writer` an entry, or a pose's outputs relay.
    void writes(const EvaluationNode& writer, const dna3::LODSet& set, const EvaluationNode& slot) {
        if (!isSlot(slot)) {
            return;
        }
        if (writer.entry()) {
            activity.emplace(writer, set);
        }
        auto& writers = edges[slot];
        if (writers.empty() || !(writers.back() == writer)) {
            writers.push_back(writer);
        }
        controlWritten = controlWritten || slot.role == EvaluationNode::Role::Control;
    }

    // The relay of `control`'s writers ahead of position `end` of its
    // writer list, entered at `set` with the shorter relays it reads where
    // absent; `control` written, `end` within its writer list.
    EvaluationNode writersBefore(PersistentId control, std::size_t end, const dna3::LODSet& set) {
        const EvaluationNode written = controlNode(control);
        const pma::Vector<EvaluationNode>& writers = edges[written];
        std::size_t at = end;
        while (at > 0u && edges.count(writersRelay(control, at, EvaluationNode::Role::ControlWritersBefore)) == 0u) {
            --at;
        }
        for (std::size_t next = at + 1u; next <= end; ++next) {
            const EvaluationNode relay = writersRelay(control, next, EvaluationNode::Role::ControlWritersBefore);
            if (next > 1u) {
                reads(relay, set, writersRelay(control, next - 1u, EvaluationNode::Role::ControlWritersBefore));
            }
            reads(relay, set, writers[next - 1u]);
        }
        return writersRelay(control, end, EvaluationNode::Role::ControlWritersBefore);
    }

    // The relay of `control`'s writers from position `begin` of its writer
    // list on, entered at `set` with the shorter relays it reads where
    // absent; `control` written, `begin` within its writer list.
    EvaluationNode writersFrom(PersistentId control, std::size_t begin, const dna3::LODSet& set) {
        const EvaluationNode written = controlNode(control);
        const pma::Vector<EvaluationNode>& writers = edges[written];
        std::size_t at = begin;
        while (at < writers.size() && edges.count(writersRelay(control, at, EvaluationNode::Role::ControlWritersFrom)) == 0u) {
            ++at;
        }
        for (std::size_t next = at; next > begin; --next) {
            const EvaluationNode relay = writersRelay(control, next - 1u, EvaluationNode::Role::ControlWritersFrom);
            reads(relay, set, writers[next - 1u]);
            if (next < writers.size()) {
                reads(relay, set, writersRelay(control, next, EvaluationNode::Role::ControlWritersFrom));
            }
        }
        return writersRelay(control, begin, EvaluationNode::Role::ControlWritersFrom);
    }
};

// A joint's translation and scale are a slot per attribute: every entry
// reads and writes them attribute by attribute. Its rotation is one slot
// whichever representation a row names it in: a solver measuring a
// quaternion, a twist and a swing read the whole rotation an Euler row
// writes into.
inline EvaluationNode componentNode(PersistentId joint, dna3::JointAttribute attribute) {
    const std::uint32_t family = impl::familyOf(attribute);
    const bool rotation = family == impl::kEulerFamily || family == impl::kQuaternionFamily;
    const dna3::JointAttribute slot = rotation ? dna3::JointAttribute::EulerX : attribute;
    return EvaluationNode{joint, 0u, static_cast<std::uint32_t>(slot), EvaluationNode::Role::Component};
}

// `reader` -> each slot of `joint`'s translation.
inline void readsTranslation(EvaluationGraph& graph, const EvaluationNode& reader, const dna3::LODSet& set, PersistentId joint) {
    graph.reads(reader, set, componentNode(joint, dna3::JointAttribute::TranslationX));
    graph.reads(reader, set, componentNode(joint, dna3::JointAttribute::TranslationY));
    graph.reads(reader, set, componentNode(joint, dna3::JointAttribute::TranslationZ));
}

// `reader` -> each slot of `joint`'s transform.
inline void readsTransform(EvaluationGraph& graph, const EvaluationNode& reader, const dna3::LODSet& set, PersistentId joint) {
    readsTranslation(graph, reader, set, joint);
    graph.reads(reader, set, componentNode(joint, dna3::JointAttribute::EulerX));
    graph.reads(reader, set, componentNode(joint, dna3::JointAttribute::ScaleX));
    graph.reads(reader, set, componentNode(joint, dna3::JointAttribute::ScaleY));
    graph.reads(reader, set, componentNode(joint, dna3::JointAttribute::ScaleZ));
}

// A delta block is the entry of its delta group at its chunk: a rig acyclic
// entry by entry is valid, however an evaluator fuses entries into steps.
inline EvaluationNode deltaBlockNode(PersistentId group, std::uint32_t frame, std::uint32_t chunk) {
    return EvaluationNode{group, frame, chunk, EvaluationNode::Role::DeltaBlock};
}

// The steps of the searches of the closures of chunks writing a control a
// Gather of the reach reads, counted to the first past
// kMaxNumMLChunkClosureReads; `frame` and `chunk` the chunk whose count
// passed it; `numbered` false where the reach does not fit the numbering
// and no scatter reads through its closure.
struct ChunkClosureReads {
    std::uint64_t numReads;
    std::uint32_t frame;
    std::uint32_t chunk;
    bool numbered;
};

// Each constraint -> every component of each joint its target and up
// object paths compose through, its own translation for an aim entry, and
// each target weight control; each component it lists -> the constraint.
void addConstraintEdges(const Context& ctx, EvaluationGraph& graph);

// Each control a scatter writes, and each component another entry reads,
// -> the scatter.
void addMLOperationWrites(const Context& ctx, EvaluationGraph& graph);

// Scatter -> the relay of its operation's strongly connected set of the
// lists walked from it in its fragment -> each control the set's Gathers
// read, and the relay of each set its lists name. A read is no edge to an
// ML operation of the reader's own fragment and chunk writing the control,
// whatever another step writes: the chunk runs its operations in the order
// its lists derive, a Gather ahead of its writer reading the slot as reset.
// The scatters of a chunk whose relays reach no control an ML operation of
// that chunk writes share every other such chunk's relays; a chunk that
// writes one reads through relays of its own, leading to the writers ahead
// of its own and from past them on.
ChunkClosureReads addMLOperationReads(const Context& ctx, EvaluationGraph& graph);

// Every module's edges, each module entered once the writes its reads ask
// for stand.
ChunkClosureReads addEvaluationEdges(const Context& ctx, EvaluationGraph& graph);

}  // namespace validation

}  // namespace dna3algo
