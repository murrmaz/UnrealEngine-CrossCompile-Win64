// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "dna3tools/Activity.h"
#include "dna3tools/Containers.h"
#include "dna3tools/DNAConversion.h"
#include "dna3tools/FormatOrder.h"
#include "dna3tools/Objects.h"
#include "dna3tools/OutputStream.h"
#include "dna3tools/PSDInputs.h"
#include "dna3tools/RDFMeshes.h"
#include "dna3tools/ReportAccess.h"

#include <dna3tools/Report.h>

#include <dna3/DNA.h>
#include <dna3/Fragment.h>
#include <dna3/Views.h>

#include <arrayview/ArrayView.h>

#include <n2io/Buffer.h>
#include <n2io/Hash.h>
#include <n2io/Macros.h>
#include <n2io/PersistentId.h>

N2IO_IGNORE_STDLIB_WARNINGS_PUSH
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
N2IO_IGNORE_STDLIB_WARNINGS_POP

namespace dna3tools {

// A second legacy blob imported into a populated fragment must describe the
// same rig: the shared anchors (joints, GUI controls) must declare equal
// counts in both formats, and each joint the parent the other gives it;
// the merge then enriches them in place by ordinal. A disagreeing
// count or parent aborts the import rather than emit a silently
// corrupt export. The kinds both formats describe in full - meshes, the
// PSD controls' nets, the GUI-to-raw mapping - are PAIRED onto the
// first importer's rows by the key both formats carry (a mesh its name, a
// net the PSD control it computes, the mapping its position), and
// the facts both formats state about a pair must agree exactly. The pairing
// is complete in both directions: a second-side object the stored table
// lacks and a stored object the second side does not describe both abort
// the import, whichever format came first. The one object a format
// declares the rig does not hold - an RDF mesh not exported to the rig -
// is RDF's own and needs no twin. A format holding none of a kind does
// not share it: the other format's objects stay its own. RBF poses and
// solvers are one type in that: a format holding neither shares none, and
// once both hold either the two pair off completely, by name, then in
// order, each pair agreeing as the others do. Twist and swing setups are
// one type likewise, pairing off in order, a pair agreeing in form, inputs
// and outputs; the axis and blend weights, which DNA alone states, are
// the pair's in either order. The GUI-to-raw
// mapping is the one object both formats always state, so their entries
// must agree (sameGUIToRawEntries) even when one side states none (a
// stated-empty list authors no mapping; the second import recognises it by
// the first importer's recorded enumerations alone). An animated map
// pairs onto the stored channel of
// the texture map and mask it is the channel of when both sides hold the
// texture tables, else onto the stored map of its name; one the other
// format does not state is authored. An animated map's rows are the one
// activation relation both formats state - RDF as (expression, texture
// map, masks) records, DNA as (control, map) rows with a band, one row per
// [from, to] interval of the control: a pair's rows are DNA's band,
// replacing RDF's identity row for the pair, a pair RDF alone activates is
// one identity row, and the stored rows take the order
// mergeAnimatedMapRowOrder derives. A channel DNA names without a texture
// binding the RDF can spell stays DNA's own, unbound.

// The number of entries of an id-table over its first `span` chunks.
template<class ViewFn>
inline std::uint32_t countAcrossLods(ViewFn&& viewFn, n2io::UnitId span) {
    std::uint32_t total = 0u;
    for (n2io::UnitId chunk = 0u; chunk < span; ++chunk)
        total += static_cast<std::uint32_t>(viewFn(chunk).ids().length());
    return total;
}

// Two stored texts, or a stored text and a legacy reader's, are the same bytes.
inline bool sameText(const n2io::Buffer<const char>& a, const n2io::Buffer<const char>& b) {
    N2IO_IGNORE_USELESS_CAST_PUSH
    return a.length() == b.length() &&
           (a.length() == 0u || std::memcmp(a.data(), b.data(), static_cast<std::size_t>(a.length())) == 0);
    N2IO_IGNORE_USELESS_CAST_POP
}

inline bool sameText(const n2io::Buffer<const char>& stored, av::ConstArrayView<char> stated) {
    return stored.length() == stated.size() &&
           (stated.size() == 0u || std::memcmp(stored.data(), stated.data(), stated.size()) == 0);
}

// The stored list, but for the elements `skipped(element)` holds, states
// `stated`, element by element.
template<class TElement, class SkipFn>
inline bool sameList(n2io::Buffer<const TElement> stored, const pma::Vector<TElement>& stated, SkipFn skipped) {
    std::size_t at = 0;
    for (n2io::LengthType k = 0; k < stored.length(); ++k) {
        if (skipped(stored[k])) {
            continue;
        }
        if (at == stated.size() || !(stored[k] == stated[at])) {
            return false;
        }
        ++at;
    }
    return at == stated.size();
}

template<class TElement>
inline bool sameList(n2io::Buffer<const TElement> stored, const pma::Vector<TElement>& stated) {
    return sameList(stored, stated, [](const TElement&) { return false; });
}

// The hierarchy of a merge, judged before any write: each of `format`'s
// `numJoints` joints pairs with a stored joint as resolveExistingPids
// pairs it (one left unpaired is the shared-anchors gate's
// to refuse), and the parent it states (`parentOf(g)`, an index inside the
// joints as the definition gate leaves it: the joint itself makes it a
// root) must pair with the stored
// joint's parent, a stored joint whose parent cell is absent or names no
// joint being the root the exports state. A merge writes no parent, so a
// differing one would leave `format`'s export stating another hierarchy
// than its source. False, reported as `importer`'s refusal, naming the
// first such joint.
template<Format format, class NameFn, class ParentFn>
inline bool jointParentsGate(const char* importer,
                             const dna3::Fragment& fragment,
                             std::uint16_t numJoints,
                             NameFn getName,
                             ParentFn parentOf,
                             const pma::PolyAllocator<char>& alloc) {
    const auto paired = resolveExistingPids(
        fragment,
        format,
        dna3::objects::Joint,
        [&](std::uint32_t L) { return fragment.joints(L); },
        numJoints,
        getName,
        alloc);
    const auto slots = objectSlots(fragment, dna3::objects::Joint, alloc);
    for (std::uint16_t g = 0; g < numJoints; ++g) {
        const auto stored = slots.find(paired[g]);
        if (stored == slots.end()) {
            continue;
        }
        const auto parent =
            slots.find(entryAt(fragment.joints(stored->second.unit).parentIds(), stored->second.slot, n2io::PersistentId{}));
        const auto& storedParent = parent != slots.end() ? *parent : *stored;
        const std::uint16_t pg = parentOf(g);
        assert(pg < numJoints && "jointParentsGate: a parent index the definition gate did not judge");
        const std::uint16_t statedIndex = pg < numJoints ? pg : g;
        if (storedParent.first == paired[statedIndex]) {
            continue;
        }
        const auto name = getName(g);
        const auto statedName = getName(statedIndex);
        const auto storedName =
            entryAt(fragment.joints(storedParent.second.unit).names(), storedParent.second.slot, n2io::Buffer<const char>{});
        std::fprintf(stderr,
                     "%s: merge aborted - %s joint %u \"%.*s\" is under \"%.*s\" and the already-imported rig's joint under "
                     "\"%.*s\" (a joint under itself is a root); the pair is not a lossless match\n",
                     importer,
                     formatLabel<format>(),
                     static_cast<unsigned>(g),
                     impl::printedLength<256>(name.size()),
                     name.data() != nullptr ? name.data() : "",
                     impl::printedLength<256>(statedName.size()),
                     statedName.data() != nullptr ? statedName.data() : "",
                     impl::printedLength<256>(storedName.length()),
                     storedName.data() != nullptr ? storedName.data() : "");
        return false;
    }
    return true;
}

// The facts both legacy formats state about a mesh.
struct MeshTopology {
    std::uint32_t numVertices;
    std::uint32_t numUVs;
    std::uint32_t numFaces;
    std::uint32_t maxInfluencesPerVertex;
    std::uint32_t numBlendShapeChannels;
};

inline bool operator==(const MeshTopology& a, const MeshTopology& b) {
    return a.numVertices == b.numVertices && a.numUVs == b.numUVs && a.numFaces == b.numFaces &&
           a.maxInfluencesPerVertex == b.maxInfluencesPerVertex && a.numBlendShapeChannels == b.numBlendShapeChannels;
}

// The topology a stored mesh states: its declared id-table columns, which
// every importer authors, and the blend shape channel count RDF states for
// it, a mapping naming a channel of `unnumbered` aside; the geometry beside
// them is never consulted.
inline MeshTopology storedMeshTopology(const dna3::Fragment& fragment,
                                       std::uint32_t chunk,
                                       n2io::LengthType slot,
                                       const impl::PidIndexMap* unnumbered = nullptr) {
    MeshTopology out{};
    const auto meshes = fragment.meshes(chunk);
    const auto vc = meshes.numVertices();
    const auto uc = meshes.numUVs();
    const auto fc = meshes.numFaces();
    const auto mi = meshes.maxInfluencesPerVertex();
    out.numVertices = entryAt(vc, slot, 0u);
    out.numUVs = entryAt(uc, slot, 0u);
    out.numFaces = entryAt(fc, slot, 0u);
    out.maxInfluencesPerVertex = entryAt(mi, slot, 0u);
    out.numBlendShapeChannels =
        numRDFMeshBlendShapeChannels(fragment, entryAt(meshes.ids(), slot, n2io::PersistentId{}), unnumbered);
    return out;
}

// The topology a DNA mesh states beside the stored mesh `stored`, `read` the
// counts read of it: a DNA holding no positions, skin or targets of
// the mesh (`source` None) states no vertex count of it, nor a UV or
// blend-shape channel count it reads 0 of, and each count it does not state
// is the stored one: absent agrees. Faces and the influence cap DNA states.
inline MeshTopology dnaMeshTopology(MeshTopology read, NumVerticesSource source, const MeshTopology& stored) {
    if (source != NumVerticesSource::None) {
        return read;
    }
    read.numVertices = stored.numVertices;
    read.numUVs = read.numUVs != 0u ? read.numUVs : stored.numUVs;
    read.numBlendShapeChannels = read.numBlendShapeChannels != 0u ? read.numBlendShapeChannels : stored.numBlendShapeChannels;
    return read;
}

// A mesh is stored in one unit and present at that LOD alone, so one the
// per-LOD lists name at two LODs has no stored form: false, reported as
// `importer`'s refusal of the malformed `format` file, naming the mesh and
// the first two LODs listing it. A repeat within one LOD's list and an
// index past the meshes are other defects, not judged here.
template<class IndicesFn, class NameFn>
inline bool meshListingGate(const char* importer,
                            const char* format,
                            const char* refusal,
                            std::uint16_t numLODs,
                            std::uint16_t numMeshes,
                            IndicesFn getIndicesForLOD,
                            NameFn getName,
                            const pma::PolyAllocator<char>& alloc) {
    pma::Vector<std::int32_t> firstLodOf(numMeshes, -1, alloc);
    for (std::uint16_t lod = 0; lod < numLODs; ++lod) {
        const auto meshes = getIndicesForLOD(lod);
        for (std::size_t i = 0; i < meshes.size(); ++i) {
            const std::uint16_t mesh = meshes[i];
            if (mesh >= numMeshes) {
                continue;
            }
            if (firstLodOf[mesh] < 0) {
                firstLodOf[mesh] = static_cast<std::int32_t>(lod);
            } else if (firstLodOf[mesh] != static_cast<std::int32_t>(lod)) {
                const auto name = getName(mesh);
                std::fprintf(stderr,
                             "%s: malformed %s - mesh %u (%.*s) is listed at LOD %u and at LOD %u; a mesh is listed at one "
                             "LOD; %s\n",
                             importer,
                             format,
                             static_cast<unsigned>(mesh),
                             impl::printedLength<256>(name.size()),
                             name.data() != nullptr ? name.data() : "",
                             static_cast<unsigned>(firstLodOf[mesh]),
                             static_cast<unsigned>(lod),
                             refusal);
                return false;
            }
        }
    }
    return true;
}

// The LODs the formats that authored the stored mesh `pid` at `unit` list
// it at: its LOD set under whichever tag recorded one (every
// format lists a mesh alike, `pairedMeshAgrees`), else the LODs its
// placement is active at.
inline pma::Vector<n2io::UnitId> storedMeshListing(const dna3::Fragment& fragment,
                                                   n2io::UnitId unit,
                                                   std::uint16_t numLODs,
                                                   n2io::PersistentId pid,
                                                   const pma::PolyAllocator<char>& alloc) {
    const FormatLODSets<dna3::ReadOnly> recorded{&fragment};
    const auto pids = recorded.objectIds();
    const auto sets = recorded.lodSets();
    const auto n = pids.length() < sets.length() ? pids.length() : sets.length();
    for (n2io::LengthType i = 0; i < n; ++i) {
        if (!(pids[i] == pid)) {
            continue;
        }
        auto listing = impl::makeVec<n2io::UnitId>(alloc);
        const auto set = sets[i];
        for (n2io::LengthType k = 0; k < set.length(); ++k) {
            listing.push_back(set[k]);
        }
        return listing;
    }
    return activityOf(fragment, dna3::units::meshIdTable, unit, numLODs, alloc);
}

// False, reported, unless the second format states the stored mesh's
// topology and LOD listing. The two influence caps are judged as the import
// stores them beside the merged skin, whose widest vertex holds
// `widestInfluenceSpan` influences: a cap the first import raised matches
// the same rig's other file.
inline bool pairedMeshAgrees(const char* importer,
                             n2io::Buffer<const char> name,
                             MeshTopology stored,
                             MeshTopology incoming,
                             std::uint32_t widestInfluenceSpan,
                             const pma::Vector<n2io::UnitId>& storedLods,
                             const pma::Vector<n2io::UnitId>& incomingLods) {
    const int nameLength = impl::printedLength<256>(name.length());
    const char* nameData = name.data() != nullptr ? name.data() : "";
    stored.maxInfluencesPerVertex = storedInfluenceCap(stored.maxInfluencesPerVertex, widestInfluenceSpan);
    incoming.maxInfluencesPerVertex = storedInfluenceCap(incoming.maxInfluencesPerVertex, widestInfluenceSpan);
    if (!(stored == incoming)) {
        std::fprintf(stderr,
                     "%s: merge aborted - mesh \"%.*s\" is described differently by the two formats (vertices %u vs %u, UVs "
                     "%u vs %u, faces %u vs %u, max influences per vertex %u vs %u, blend-shape channels %u vs %u); the "
                     "pair is not a lossless match\n",
                     importer,
                     nameLength,
                     nameData,
                     stored.numVertices,
                     incoming.numVertices,
                     stored.numUVs,
                     incoming.numUVs,
                     stored.numFaces,
                     incoming.numFaces,
                     stored.maxInfluencesPerVertex,
                     incoming.maxInfluencesPerVertex,
                     stored.numBlendShapeChannels,
                     incoming.numBlendShapeChannels);
        return false;
    }
    if (storedLods != incomingLods) {
        std::fprintf(stderr,
                     "%s: merge aborted - mesh \"%.*s\" is listed at different LODs by the two formats; the pair is not a "
                     "lossless match\n",
                     importer,
                     nameLength,
                     nameData);
        return false;
    }
    return true;
}

// The stored half of a paired type's pairing: false when an entry of the
// table `viewAt` hands out, over its first `span` chunks, that
// `shared(view, slot)` holds is not in `claimed` (keyed by the entry's id)
// - an object the second format does not describe. `report(view, slot)`
// names the first such entry.
template<class ViewFn, class SharedFn, class ReportFn>
inline bool everyStoredObjectClaimed(n2io::UnitId span,
                                     ViewFn viewAt,
                                     const pma::UnorderedMap<n2io::PersistentId, std::uint8_t>& claimed,
                                     SharedFn shared,
                                     ReportFn report) {
    for (n2io::UnitId chunk = 0u; chunk < span; ++chunk) {
        const auto view = viewAt(chunk);
        const auto ids = view.ids();
        for (n2io::LengthType i = 0; i < ids.length(); ++i) {
            if (claimed.count(ids[i]) != 0u || !shared(view, i)) {
                continue;
            }
            report(view, i);
            return false;
        }
    }
    return true;
}

// False, reported, when a stored mesh `format`'s list numbers
// (numberedUnitIdSpan), in a chunk stating one LOD or several, is neither
// in `claimed` nor RDF's own (recorded under RDF and not exported to the
// rig).
inline bool everyStoredMeshClaimed(const char* importer,
                                   const dna3::Fragment& fragment,
                                   Format format,
                                   const pma::UnorderedMap<n2io::PersistentId, std::uint8_t>& claimed,
                                   const pma::PolyAllocator<char>& alloc) {
    auto rdfOwned = impl::makeHashed<pma::UnorderedMap<n2io::PersistentId, std::uint8_t>>(alloc);
    {
        const auto recorded = readFormatOrder(fragment, Format::RDF, dna3::objects::Mesh, alloc);
        for (std::size_t i = 0; i < recorded.size(); ++i) {
            const std::uint8_t present{1};
            rdfOwned.emplace(recorded[i], present);
        }
    }
    return everyStoredObjectClaimed(
        numberedUnitIdSpan(fragment, format, dna3::objects::Mesh),
        [&fragment](std::uint32_t L) { return fragment.meshes(L); },
        claimed,
        [&rdfOwned](const dna3::Meshes<dna3::ReadOnly>& meshes, n2io::LengthType i) {
            const auto flags = meshes.flags();
            const bool exported = i < flags.length() && (flags[i] & dna3::objectFlags::Exported) != 0u;
            return exported || rdfOwned.count(meshes.ids()[i]) == 0u;
        },
        [importer](const dna3::Meshes<dna3::ReadOnly>& meshes, n2io::LengthType i) {
            const auto names = meshes.names();
            const auto name = entryAt(names, i, n2io::Buffer<const char>{});
            std::fprintf(stderr,
                         "%s: merge aborted - the already-imported rig's mesh \"%.*s\" has no mesh of that name in the "
                         "second format; the pair is not a lossless match\n",
                         importer,
                         impl::printedLength<256>(name.length()),
                         name.data() != nullptr ? name.data() : "");
        });
}

// False, reported, when a stored PSD control `format`'s list numbers
// (numberedUnitIdSpan), carrying an input that names no control of
// `unnumbered` (unnumberedObjects), is not in `claimed`: the second format
// states no net for it.
inline bool everyStoredPSDNetClaimed(const char* importer,
                                     const dna3::Fragment& fragment,
                                     Format format,
                                     const pma::UnorderedMap<n2io::PersistentId, std::uint8_t>& claimed,
                                     const impl::PidIndexMap& unnumbered) {
    return everyStoredObjectClaimed(
        numberedUnitIdSpan(fragment, format, dna3::objects::PSDControl),
        [&fragment](std::uint32_t L) { return fragment.psdControls(L); },
        claimed,
        [&unnumbered](const dna3::PSDControls<dna3::ReadOnly>& controls, n2io::LengthType i) {
            const auto inputs = psdInputControlsOf(controls, i);
            for (n2io::LengthType k = 0; k < inputs.length(); ++k) {
                if (unnumbered.count(inputs[k]) == 0u) {
                    return true;
                }
            }
            return false;
        },
        [importer](const dna3::PSDControls<dna3::ReadOnly>& controls, n2io::LengthType i) {
            const auto names = controls.names();
            const auto name = entryAt(names, i, n2io::Buffer<const char>{});
            std::fprintf(stderr,
                         "%s: merge aborted - the already-imported rig's PSD control \"%.*s\" (ordinal %u) carries inputs "
                         "the second format states no net for; the pair is not a lossless match\n",
                         importer,
                         impl::printedLength<256>(name.length()),
                         name.data() != nullptr ? name.data() : "",
                         controls.ids()[i].ordinal());
        });
}

// False, reported as `importer`'s refusal of the `label` file, where
// `format` authored the fragment: one file of a format per fragment.
inline bool singleImportGate(const char* importer, const char* label, const dna3::Fragment& fragment, Format format) {
    if (!formatAuthored(fragment, format)) {
        return true;
    }
    std::fprintf(stderr, "%s: %s is already imported into the fragment; the import refuses\n", importer, label);
    return false;
}

// A solver of `format`'s file that the fragment holds rewritten - no stored
// solver carries its name and a stored twist does - refuses the merge: the
// half-rotation rewrite names the twist it writes in a solver's place after
// the solver and leaves no other mark, the twist holds none of what a file
// states of the solver, and the solver stored beside it would state the
// half rotation twice. The names compare byte for byte and an empty name
// names nothing, so a twist a user names after a solver the file states is
// read as the rewrite's, and a file naming the solver otherwise than the
// twist is not recognised - its solver is authored or refused as any solver
// the rig lacks. False, reported as `importer`'s refusal naming the first
// such solver.
template<class SolverNameFn>
inline bool rewrittenSolverGate(const char* importer,
                                const char* format,
                                const dna3::Fragment& fragment,
                                std::uint16_t numSolvers,
                                SolverNameFn getSolverName) {
    const std::uint32_t chunks = fragment.unitIdSpan();
    for (std::uint16_t g = 0; g < numSolvers; ++g) {
        const auto name = getSolverName(g);
        if (name.size() == 0u) {
            continue;
        }
        const av::ConstArrayView<char> stated{name.data(), name.size()};
        bool twist = false;
        bool solver = false;
        for (std::uint32_t L = 0; L < chunks && !solver; ++L) {
            const auto twists = fragment.twists(L);
            const auto twistNames = twists.names();
            for (n2io::LengthType i = 0; i < twists.ids().length() && i < twistNames.length() && !twist; ++i) {
                twist = sameText(twistNames[i], stated);
            }
            const auto solvers = fragment.rbfSolvers(L);
            const auto solverNames = solvers.names();
            for (n2io::LengthType i = 0; i < solvers.ids().length() && i < solverNames.length() && !solver; ++i) {
                solver = sameText(solverNames[i], stated);
            }
        }
        if (!twist || solver) {
            continue;
        }
        std::fprintf(stderr,
                     "%s: merge aborted - the fragment holds %s RBF solver %u \"%.*s\" as a twist of that name and no solver, "
                     "the form the half-rotation rewrite leaves, and a twist holds none of the solver's records; of the "
                     "files of a rig, ask for the rewrite on the last import alone\n",
                     importer,
                     format,
                     static_cast<unsigned>(g),
                     impl::printedLength<256>(name.size()),
                     name.data());
        return false;
    }
    return true;
}

// Whether the RBF solver at `slot` of `chunk` is a definition alone -
// driver rows and poses, no deltas - which no evaluator evaluates and a
// legacy DNA solver, always evaluated, cannot state: the DNA export leaves
// it out, and a DNA merged over it need not list it.
inline bool rbfSolverHoldsNoDeltas(const dna3::Fragment& fragment, n2io::UnitId chunk, n2io::LengthType slot) {
    const auto solver = fragment.rbfSolvers(chunk);
    const auto rowJoints = entryAt(solver.jointIds(), slot, n2io::Buffer<const n2io::PersistentId>{});
    const auto rowAttributes = entryAt(solver.attributes(), slot, n2io::Buffer<const dna3::JointAttribute>{});
    const auto poses = entryAt(solver.rbfPoseIds(), slot, n2io::Buffer<const n2io::PersistentId>{});
    const auto deltas = entryAt(solver.deltas(), slot, n2io::Buffer<const float>{});
    return deltas.length() == 0 && rowJoints.length() != 0 && rowAttributes.length() != 0 && poses.length() != 0;
}

// The stored objects of `type` a merge of `source` keeps as held where
// `source` does not list them: of a DNA, the RBF solvers holding no
// deltas, which a DNA need not list. None for every other format and type,
// with no walk.
inline impl::PidIndexMap unlistedObjectsKept(const dna3::Fragment& fragment,
                                             Format source,
                                             n2io::ObjectType type,
                                             const pma::PolyAllocator<char>& alloc) {
    auto kept = impl::makeHashed<impl::PidIndexMap>(alloc);
    if (source != Format::DNA || !(type == dna3::objects::RBFSolver)) {
        return kept;
    }
    forEachDefinedObject(fragment, type, [&](n2io::PersistentId id, const dna3algo::ObjectSlot& at) {
        if (rbfSolverHoldsNoDeltas(fragment, at.unit, at.slot)) {
            const std::uint32_t present{1u};
            kept.emplace(id, present);
        }
        return true;
    });
    return kept;
}

// One type's pairing of a merge: `paired` receives the stored object of
// each of `format`'s `numObjects` objects, at the object's index. A name both
// formats carry pairs its objects in order and names as many in each; the
// objects of the other names pair in order - the stored objects' order
// their ordinals, the objects `source`'s list numbers (numberedPids), named
// over the chunks `chunks` walks. False, reported as `importer`'s
// refusal, where that leaves a `typeName` of either side unpaired, a stored
// object unlistedObjectsKept keeps apart.
template<Format source, class ViewFn, class NameFn>
inline bool pairStoredObjects(const char* importer,
                              const char* typeName,
                              const dna3::Fragment& fragment,
                              n2io::ObjectType type,
                              ViewFn viewAt,
                              const ChunkLODs& chunks,
                              std::uint16_t numObjects,
                              NameFn getName,
                              PidVec& paired,
                              const pma::PolyAllocator<char>& alloc) {
    const char* format = formatLabel<source>();
    const auto stored = numberedPids(fragment, source, type, alloc);
    const auto storedNames = namesInOrder(viewAt, chunks, stored, alloc);
    // Per name: the stored objects carrying it, in order, how many of them
    // are paired, and how many of `format`'s carry it.
    auto namesakesOf = impl::makeHashed<impl::StringIndexMap>(alloc);
    auto namesakes = impl::makeVec<pma::Vector<std::uint32_t>>(alloc);
    for (std::size_t s = 0; s < stored.size(); ++s) {
        const std::uint32_t index = static_cast<std::uint32_t>(namesakes.size());
        const auto listed = namesakesOf.emplace(storedNames[s], index);
        if (listed.second) {
            namesakes.emplace_back();
        }
        namesakes[listed.first->second].push_back(static_cast<std::uint32_t>(s));
    }
    pma::Vector<std::uint32_t> pairedOf(namesakes.size(), 0u, alloc);
    auto statedOf = impl::makeHashed<impl::StringIndexMap>(alloc);
    const auto nameOf = [&getName, &alloc](std::uint16_t g) {
        const auto name = getName(g);
        return impl::makeString(name.data(), name.size(), alloc);
    };
    for (std::uint16_t g = 0; g < numObjects; ++g) {
        const auto name = nameOf(g);
        ++statedOf[name];
    }
    paired.assign(numObjects, n2io::PersistentId{});
    auto claimed = impl::makeHashed<pma::UnorderedMap<n2io::PersistentId, std::uint8_t>>(alloc);
    std::size_t unshared = 0u;
    for (std::uint16_t g = 0; g < numObjects; ++g) {
        const auto name = nameOf(g);
        const int nameLength = impl::printedLength<256>(name.size());
        const auto shared = namesakesOf.find(name);
        if (shared != namesakesOf.end() && namesakes[shared->second].size() != statedOf[name]) {
            std::fprintf(stderr,
                         "%s: merge aborted - the %s name \"%.*s\" names %u in %s and %u in the already-imported rig; the "
                         "pair is not a lossless match\n",
                         importer,
                         typeName,
                         nameLength,
                         name.c_str(),
                         static_cast<unsigned>(statedOf[name]),
                         format,
                         static_cast<unsigned>(namesakes[shared->second].size()));
            return false;
        }
        // The stored object to take: the next of the name when both sides
        // carry it, else the next of a name `format` does not carry.
        std::size_t s = stored.size();
        if (shared != namesakesOf.end()) {
            const auto& sameName = namesakes[shared->second];
            const std::uint32_t earlier = pairedOf[shared->second]++;
            s = earlier < sameName.size() ? sameName[earlier] : s;
        } else {
            while (unshared < stored.size() && statedOf.count(storedNames[unshared]) != 0u) {
                ++unshared;
            }
            if (unshared < stored.size()) {
                s = unshared++;
            }
        }
        if (s == stored.size()) {
            std::fprintf(stderr,
                         "%s: merge aborted - %s %s %u \"%.*s\" has no %s in the already-imported rig; the pair is not a "
                         "lossless match\n",
                         importer,
                         format,
                         typeName,
                         static_cast<unsigned>(g),
                         nameLength,
                         name.c_str(),
                         typeName);
            return false;
        }
        paired[g] = stored[s];
        const std::uint8_t present{1};
        claimed.emplace(stored[s], present);
    }
    // The stored objects to claim are those `source`'s list numbers: one
    // past them is no object of its file, which leaves it as it is.
    const auto kept = unlistedObjectsKept(fragment, source, type, alloc);
    for (std::size_t s = 0; s < stored.size(); ++s) {
        if (claimed.count(stored[s]) != 0u || kept.count(stored[s]) != 0u) {
            continue;
        }
        std::fprintf(stderr,
                     "%s: merge aborted - the already-imported rig's %s \"%.*s\" has no %s in the second format; the "
                     "pair is not a lossless match\n",
                     importer,
                     typeName,
                     impl::printedLength<256>(storedNames[s].size()),
                     storedNames[s].c_str(),
                     typeName);
        return false;
    }
    return true;
}

// One Loss entry under `subject` per object of `format` named otherwise
// than the stored object `paired` gives it: the stored name stays, so the
// format's export states it.
template<class ViewFn, class NameFn>
inline void reportPairsNamedDifferently(Report& report,
                                        const char* subject,
                                        const char* format,
                                        ViewFn viewAt,
                                        const ChunkLODs& chunks,
                                        NameFn getName,
                                        const PidVec& paired,
                                        const pma::PolyAllocator<char>& alloc) {
    const auto storedNames = namesInOrder(viewAt, chunks, paired, alloc);
    for (std::size_t g = 0; g < paired.size(); ++g) {
        const auto name = getName(static_cast<std::uint16_t>(g));
        if (storedNames[g].size() == name.size() &&
            (name.size() == 0u || std::memcmp(storedNames[g].data(), name.data(), name.size()) == 0)) {
            continue;
        }
        char note[400];
        std::snprintf(note,
                      sizeof(note),
                      "%s %zu: %s names it \"%.*s\" and the already-imported rig \"%.*s\"; the rig's name stays",
                      subject,
                      g,
                      format,
                      impl::printedLength<128>(name.size()),
                      name.data() != nullptr ? name.data() : "",
                      impl::printedLength<128>(storedNames[g].size()),
                      storedNames[g].c_str());
        addNote(report, Report::Code::RBFSolverOrPoseNamedOtherThanRig, note);
    }
}

// The RBF solvers and poses of a merge onto a rig holding an RBF pose or
// solver, paired before any write: unless `format` holds neither, each
// type pairs as pairStoredObjects pairs it, the solvers first. Once every
// object is paired, each pair the formats name differently is one Loss
// entry under `report`; what else both formats state of a pair is
// rbfPairsAgree's to judge. False, reported as `importer`'s refusal, with
// nothing recorded.
template<Format source, class PoseNameFn, class SolverNameFn>
inline bool rbfPairingGate(const char* importer,
                           const dna3::Fragment& fragment,
                           std::uint16_t numPoses,
                           PoseNameFn getPoseName,
                           std::uint16_t numSolvers,
                           SolverNameFn getSolverName,
                           StoredRBFObjects& paired,
                           Report& report,
                           const pma::PolyAllocator<char>& alloc) {
    const char* format = formatLabel<source>();
    paired.poses.clear();
    paired.solvers.clear();
    if (numPoses == 0u && numSolvers == 0u) {
        return true;
    }
    const auto solversAt = [&fragment](std::uint32_t L) { return fragment.rbfSolvers(L); };
    const auto posesAt = [&fragment](std::uint32_t L) { return fragment.rbfPoses(L); };
    const ChunkLODs solverChunks{fragment, dna3::units::rbfSolverIdTable, alloc};
    const ChunkLODs poseChunks{fragment, dna3::units::rbfPoseIdTable, alloc};
    if (!pairStoredObjects<source>(importer,
                                   "RBF solver",
                                   fragment,
                                   dna3::objects::RBFSolver,
                                   solversAt,
                                   solverChunks,
                                   numSolvers,
                                   getSolverName,
                                   paired.solvers,
                                   alloc) ||
        !pairStoredObjects<source>(importer,
                                   "RBF pose",
                                   fragment,
                                   dna3::objects::RBFPose,
                                   posesAt,
                                   poseChunks,
                                   numPoses,
                                   getPoseName,
                                   paired.poses,
                                   alloc)) {
        return false;
    }
    reportPairsNamedDifferently(report, "rbfSolver", format, solversAt, solverChunks, getSolverName, paired.solvers, alloc);
    reportPairsNamedDifferently(report, "rbfPose", format, posesAt, poseChunks, getPoseName, paired.poses, alloc);
    return true;
}

// The facts both legacy formats state about an RBF solver, its lists as an
// import stores them: `poses` its pose list, `rowJoints` and
// `rowAttributes` its driver rows.
struct RBFSolverFacts {
    dna3::RBFSolverType type;
    dna3::RBFDistanceMethod distanceMethod;
    dna3::RBFFunctionType functionType;
    PidVec poses;
    PidVec rowJoints;
    pma::Vector<dna3::JointAttribute> rowAttributes;
};

// The facts both legacy formats state about an RBF pose, as an import
// stores them: the controls it reads and the controls it writes.
struct RBFPoseFacts {
    PidVec inputs;
    PidVec outputs;
};

// The facts `format` states of each RBF solver and pose `paired` pairs it
// with, judged against the stored object's where the format's ids resolve
// - inside the import's transaction, once its controls are imported:
// `getSolverFacts(g, facts)` and `getPoseFacts(p, facts)` fill what a fresh
// import of the format would store. A solver states the stored type,
// distance method, function type, pose list and driver rows, a pose the
// stored inputs and outputs but those naming a control of `unnumbered`
// (unnumberedObjects), each list element by element: the stored
// object is the one both exports state, so one that differs would leave
// `format`'s export stating another rig than its source. False, reported
// as `importer`'s refusal naming the first fact that differs; false too,
// a guard, for a `paired` naming an object the rig does not hold.
template<class SolverNameFn, class SolverFactsFn, class PoseNameFn, class PoseFactsFn>
inline bool rbfPairsAgree(const char* importer,
                          const char* format,
                          const dna3::Fragment& fragment,
                          const StoredRBFObjects& paired,
                          SolverNameFn getSolverName,
                          SolverFactsFn getSolverFacts,
                          PoseNameFn getPoseName,
                          PoseFactsFn getPoseFacts,
                          const impl::PidIndexMap& unnumbered,
                          const pma::PolyAllocator<char>& alloc) {
    const auto unpaired = []() {
        assert(false && "rbfPairsAgree was handed another pairing than rbfPairingGate's");
        return false;
    };
    const auto refused = [&](const char* typeName, std::size_t index, const char* name, std::size_t length, const char* fact) {
        std::fprintf(stderr,
                     "%s: merge aborted - %s RBF %s %zu \"%.*s\" states another %s than the already-imported rig's; the pair "
                     "is not a lossless match\n",
                     importer,
                     format,
                     typeName,
                     index,
                     impl::printedLength<256>(length),
                     name != nullptr ? name : "",
                     fact);
        return false;
    };
    const auto noIds = n2io::Buffer<const n2io::PersistentId>{};
    {
        const auto slots = objectSlots(fragment, dna3::objects::RBFSolver, alloc);
        RBFSolverFacts stated{dna3::RBFSolverType::Invalid,
                              dna3::RBFDistanceMethod::Invalid,
                              dna3::RBFFunctionType::Invalid,
                              impl::makeVec<n2io::PersistentId>(alloc),
                              impl::makeVec<n2io::PersistentId>(alloc),
                              impl::makeVec<dna3::JointAttribute>(alloc)};
        for (std::size_t g = 0; g < paired.solvers.size(); ++g) {
            const auto stored = slots.find(paired.solvers[g]);
            if (stored == slots.end()) {
                return unpaired();
            }
            stated.poses.clear();
            stated.rowJoints.clear();
            stated.rowAttributes.clear();
            getSolverFacts(static_cast<std::uint16_t>(g), stated);
            const auto solvers = fragment.rbfSolvers(stored->second.unit);
            const auto slot = stored->second.slot;
            const char* fact = nullptr;
            if (stated.type != entryAt(solvers.solverTypes(), slot, dna3::RBFSolverType::Invalid)) {
                fact = "type";
            } else if (stated.distanceMethod != entryAt(solvers.distanceMethods(), slot, dna3::RBFDistanceMethod::Invalid)) {
                fact = "distance method";
            } else if (stated.functionType != entryAt(solvers.functionTypes(), slot, dna3::RBFFunctionType::Invalid)) {
                fact = "function type";
            } else if (!sameList(entryAt(solvers.rbfPoseIds(), slot, noIds), stated.poses)) {
                fact = "pose list";
            } else if (!sameList(entryAt(solvers.jointIds(), slot, noIds), stated.rowJoints) ||
                       !sameList(entryAt(solvers.attributes(), slot, n2io::Buffer<const dna3::JointAttribute>{}),
                                 stated.rowAttributes)) {
                fact = "driver row list";
            }
            if (fact != nullptr) {
                const auto name = getSolverName(static_cast<std::uint16_t>(g));
                return refused("solver", g, name.data(), name.size(), fact);
            }
        }
    }
    const auto slots = objectSlots(fragment, dna3::objects::RBFPose, alloc);
    RBFPoseFacts stated{impl::makeVec<n2io::PersistentId>(alloc), impl::makeVec<n2io::PersistentId>(alloc)};
    for (std::size_t p = 0; p < paired.poses.size(); ++p) {
        const auto stored = slots.find(paired.poses[p]);
        if (stored == slots.end()) {
            return unpaired();
        }
        stated.inputs.clear();
        stated.outputs.clear();
        getPoseFacts(static_cast<std::uint16_t>(p), stated);
        const auto poses = fragment.rbfPoses(stored->second.unit);
        const auto slot = stored->second.slot;
        const auto skipped = [&unnumbered](const n2io::PersistentId& control) { return unnumbered.count(control) != 0u; };
        const char* fact = !sameList(entryAt(poses.inputControlIds(), slot, noIds), stated.inputs, skipped)        ? "input list"
                           : !sameList(entryAt(poses.outputRBFControlIds(), slot, noIds), stated.outputs, skipped) ? "output list"
                                                                                                                   : nullptr;
        if (fact != nullptr) {
            const auto name = getPoseName(static_cast<std::uint16_t>(p));
            return refused("pose", p, name.data(), name.size(), fact);
        }
    }
    return true;
}

// Exact: a value compares by its bits, so NaN payloads and signed zeros
// count as what the export would write.
inline bool sameFloatBits(float a, float b) {
    return std::memcmp(&a, &b, sizeof(float)) == 0;
}

// The stored control's net, but for an input naming a control of
// `unnumbered` (unnumberedObjects) and its multiplier, states `net`'s
// inputs in the same order and the same multipliers.
template<class TView>
inline bool samePSDInputs(const TView& view, n2io::LengthType slot, const PSDInputs& net, const impl::PidIndexMap& unnumbered) {
    const auto storedInputs = psdInputControlsOf(view, slot);
    const auto storedMultipliers = psdMultipliersOf(view, slot);
    if (storedInputs.length() != storedMultipliers.length()) {
        return false;
    }
    std::size_t k = 0u;
    for (n2io::LengthType i = 0; i < storedInputs.length(); ++i) {
        if (unnumbered.count(storedInputs[i]) != 0u) {
            continue;
        }
        if (k == net.inputs.size() || k == net.multipliers.size() || !(storedInputs[i] == net.inputs[k]) ||
            !sameFloatBits(storedMultipliers[i], net.multipliers[k])) {
            return false;
        }
        ++k;
    }
    return k == net.inputs.size() && k == net.multipliers.size();
}

// The texture channel an animated map is: the texture map it activates over
// the one mask. Both cells null is a channel without a binding.
struct AnimatedMapBinding {
    n2io::PersistentId textureMap;
    n2io::PersistentId mask;
};

inline bool operator==(const AnimatedMapBinding& a, const AnimatedMapBinding& b) {
    return a.textureMap == b.textureMap && a.mask == b.mask;
}

inline bool isBound(const AnimatedMapBinding& b) {
    return !(b.textureMap == n2io::PersistentId{}) && !(b.mask == n2io::PersistentId{});
}

struct AnimatedMapBindingHash {
    std::size_t operator()(const AnimatedMapBinding& b) const {
        const std::uint64_t words[] = {b.textureMap.hi, b.textureMap.lo, b.mask.hi, b.mask.lo};
        return impl::hashWords(words, 4u);
    }
};

using AnimatedMapByBinding = impl::Map<AnimatedMapBinding, n2io::PersistentId, AnimatedMapBindingHash>;
using NameToPid = impl::Map<impl::String, n2io::PersistentId, impl::StringHash>;

// The binding a DNA animated map name spells: "<texture map>.<texture mask>"
// over the held tables, read at the one dot that splits it into a held
// texture map and a held mask; unbound when no dot or several do.
inline AnimatedMapBinding animatedMapBindingOfName(const char* name,
                                                   std::size_t length,
                                                   const NameToPid& textureMapOf,
                                                   const NameToPid& maskOf,
                                                   const pma::PolyAllocator<char>& alloc) {
    AnimatedMapBinding out{};
    std::uint32_t splits = 0u;
    for (std::size_t dot = 0; dot < length; ++dot) {
        if (name[dot] != '.') {
            continue;
        }
        const auto t = textureMapOf.find(impl::makeString(name, dot, alloc));
        const auto m = maskOf.find(impl::makeString(name + dot + 1u, length - dot - 1u, alloc));
        if (t != textureMapOf.end() && m != maskOf.end()) {
            out = AnimatedMapBinding{t->second, m->second};
            ++splits;
        }
    }
    return splits == 1u ? out : AnimatedMapBinding{};
}

inline bool holdsTextureTables(const dna3::Fragment& fragment) {
    return fragment.textureMaps().ids().length() != 0u && fragment.textureMasks().ids().length() != 0u;
}

// Every bound animated map of the fragment by its binding (first wins).
inline AnimatedMapByBinding gatherAnimatedMapsByBinding(const dna3::Fragment& fragment, const pma::PolyAllocator<char>& alloc) {
    auto out = impl::makeHashed<AnimatedMapByBinding>(alloc);
    for (n2io::UnitId chunk = 0u; chunk < chunkSpanOf(fragment); ++chunk) {
        const auto maps = fragment.animatedMaps(chunk);
        const auto ids = maps.ids();
        const auto textures = maps.textureMapIds();
        const auto masks = maps.textureMaskIds();
        for (n2io::LengthType s = 0; s < ids.length() && s < textures.length() && s < masks.length(); ++s) {
            const AnimatedMapBinding binding{textures[s], masks[s]};
            if (isBound(binding)) {
                out.emplace(binding, ids[s]);
            }
        }
    }
    return out;
}

// Bind each animated map of the DNA enumeration (ordinal when none is
// recorded) without a binding whose name spells one over the held texture
// tables, and record the dotted names that spell none as one Loss entry.
inline void bindAnimatedMapsByName(dna3::Fragment& fragment, Report& report, const pma::PolyAllocator<char>& alloc) {
    const dna3::Fragment& cfrag = fragment;
    if (!holdsTextureTables(cfrag)) {
        return;
    }
    const auto order = animatedMapOrderOf(cfrag, Format::DNA, alloc);
    if (order.empty()) {
        return;
    }
    const auto textureMapOf = gatherNameToPidAcrossLods([&](std::uint32_t) { return cfrag.textureMaps(); }, 1u, alloc);
    const auto maskOf = gatherNameToPidAcrossLods([&](std::uint32_t) { return cfrag.textureMasks(); }, 1u, alloc);
    const auto slotOf = objectSlots(cfrag, dna3::objects::AnimatedMap, alloc);
    std::size_t unbound = 0u;
    std::size_t firstUnbound = 0u;
    std::size_t lastUnbound = 0u;
    for (std::size_t k = 0; k < order.size(); ++k) {
        const auto placed = slotOf.find(order[k]);
        if (placed == slotOf.end()) {
            continue;
        }
        const n2io::UnitId unit = placed->second.unit;
        const auto slot = placed->second.slot;
        const auto maps = cfrag.animatedMaps(unit);
        const auto textures = maps.textureMapIds();
        const auto masks = maps.textureMaskIds();
        if (slot >= textures.length() || slot >= masks.length() || isBound(AnimatedMapBinding{textures[slot], masks[slot]})) {
            continue;
        }
        const auto names = maps.names();
        const auto name = entryAt(names, slot, n2io::Buffer<const char>{});
        N2IO_IGNORE_USELESS_CAST_PUSH
        const std::size_t length = static_cast<std::size_t>(name.length());
        N2IO_IGNORE_USELESS_CAST_POP
        const auto binding = animatedMapBindingOfName(name.data(), length, textureMapOf, maskOf, alloc);
        if (!isBound(binding)) {
            if (length != 0u && std::memchr(name.data(), '.', length) != nullptr) {
                firstUnbound = unbound == 0u ? k : firstUnbound;
                lastUnbound = k;
                ++unbound;
            }
            continue;
        }
        fragment.animatedMaps(unit).textureMapIds()[slot] = binding.textureMap;
        fragment.animatedMaps(unit).textureMaskIds()[slot] = binding.mask;
    }
    if (unbound != 0u) {
        char note[240];
        std::snprintf(note,
                      sizeof(note),
                      "animatedMaps %zu..%zu: %zu dotted DNA map name(s) split into a held texture map and mask no way or "
                      "several ways; the map(s) stay without a texture binding",
                      firstUnbound,
                      lastUnbound,
                      unbound);
        addNote(report, Report::Code::AnimatedMapNamesSplitNotUniquely, note);
    }
}

// One activation: the control driving the channel.
struct AnimatedMapActivation {
    n2io::PersistentId control;
    n2io::PersistentId channel;
};

inline bool operator==(const AnimatedMapActivation& a, const AnimatedMapActivation& b) {
    return a.control == b.control && a.channel == b.channel;
}

struct AnimatedMapActivationHash {
    std::size_t operator()(const AnimatedMapActivation& k) const {
        const std::uint64_t words[] = {k.control.hi, k.control.lo, k.channel.hi, k.channel.lo};
        return impl::hashWords(words, 4u);
    }
};

// One row: an activation over one [from, to] interval of the control, the
// endpoints as the evaluator compares them. A pair's piecewise band is one
// row per interval, which the evaluators read as interval groups, so two
// rows of one pair over one interval are the duplicate.
struct AnimatedMapRowKey {
    AnimatedMapActivation activation;
    std::uint32_t fromBits;
    std::uint32_t toBits;
};

// The conditional table's identity band - from 0 to 1, slope 1, cut 0 -
// the one an RDF activation states, the expression's value itself.
inline bool isIdentityBand(const dna3::AnimatedMapMapping& row) {
    return row.fromValue == 0.0f && row.toValue == 1.0f && row.slope == 1.0f && row.cut == 0.0f;
}

inline AnimatedMapRowKey animatedMapRowKeyOf(const dna3::AnimatedMapMapping& row) {
    return AnimatedMapRowKey{AnimatedMapActivation{row.controlId, row.animatedMapId},
                             impl::endpointBitsOf(row.fromValue),
                             impl::endpointBitsOf(row.toValue)};
}

inline bool operator==(const AnimatedMapRowKey& a, const AnimatedMapRowKey& b) {
    return a.activation == b.activation && a.fromBits == b.fromBits && a.toBits == b.toBits;
}

struct AnimatedMapRowKeyHash {
    std::size_t operator()(const AnimatedMapRowKey& k) const {
        const std::uint64_t words[] = {k.activation.control.hi,
                                       k.activation.control.lo,
                                       k.activation.channel.hi,
                                       k.activation.channel.lo,
                                       (static_cast<std::uint64_t>(k.fromBits) << 32) | k.toBits};
        return impl::hashWords(words, 5u);
    }
};

// A row and the unit that stores it.
struct AnimatedMapRowPlacement {
    AnimatedMapRowKey key;
    std::uint32_t unit;
};

// The order a merge stores the rows in: every channel's rows in DNA's
// order, every phase's rows in RDF's activation order and every unit's
// rows before a finer unit's at once - the DNA export groups the rows per
// map and the RDF export per phase, both reading the units coarsest first
// and keeping the stored order inside a group, so a merge reads the stored
// rows coarsest unit first too - as the topological order of the three
// chains, a ready row taken in activation order, the rows RDF does not
// activate after them in DNA's order. `consistent` is false when
// the chains conflict (a cycle); the rows the conflict spans then follow
// in activation order, then DNA's, and a row the conflict merely precedes
// keeps its place behind it.
struct AnimatedMapRowOrder {
    pma::Vector<AnimatedMapRowPlacement> rows;
    bool consistent;
};

inline AnimatedMapRowOrder mergeAnimatedMapRowOrder(const pma::Vector<AnimatedMapRowPlacement>& rdfRows,
                                                    const pma::Vector<AnimatedMapRowPlacement>& dnaRows,
                                                    const pma::PolyAllocator<char>& alloc) {
    AnimatedMapRowOrder out{impl::makeVec<AnimatedMapRowPlacement>(alloc), true};
    auto rows = impl::makeVec<AnimatedMapRowPlacement>(alloc);
    auto indexOf = impl::makeHashed<impl::Map<AnimatedMapRowKey, std::uint32_t, AnimatedMapRowKeyHash>>(alloc);
    const auto gather = [&](const pma::Vector<AnimatedMapRowPlacement>& sequence) {
        for (std::size_t i = 0; i < sequence.size(); ++i) {
            const std::uint32_t index = static_cast<std::uint32_t>(rows.size());
            if (indexOf.emplace(sequence[i].key, index).second) {
                rows.push_back(sequence[i]);
            }
        }
    };
    gather(rdfRows);
    gather(dnaRows);
    const auto n = static_cast<std::uint32_t>(rows.size());
    // The units holding rows, coarsest first; node n + k is the gate every
    // row of units[k] passes before any row of units[k + 1].
    auto units = impl::makeVec<std::uint32_t>(alloc);
    for (std::uint32_t i = 0; i < n; ++i) {
        if (std::find(units.begin(), units.end(), rows[i].unit) == units.end()) {
            units.push_back(rows[i].unit);
        }
    }
    std::sort(units.begin(), units.end(), [](std::uint32_t a, std::uint32_t b) { return a > b; });
    const auto gates = units.empty() ? 0u : static_cast<std::uint32_t>(units.size() - 1u);
    const std::uint32_t nodes = n + gates;
    auto successors = impl::makeVec<pma::Vector<std::uint32_t>>(alloc);
    successors.resize(nodes);
    pma::Vector<std::uint32_t> indegree(nodes, 0u, alloc);
    const auto link = [&](std::uint32_t from, std::uint32_t to) {
        successors[from].push_back(to);
        ++indegree[to];
    };
    for (std::uint32_t i = 0; i < n; ++i) {
        const auto k = static_cast<std::uint32_t>(std::find(units.begin(), units.end(), rows[i].unit) - units.begin());
        if (k < gates) {
            link(i, n + k);
        }
        if (k != 0u) {
            link(n + k - 1u, i);
        }
    }
    const auto chain = [&](const pma::Vector<AnimatedMapRowPlacement>& sequence, bool byChannel) {
        auto last = impl::makeHashed<impl::PidIndexMap>(alloc);
        for (std::size_t i = 0; i < sequence.size(); ++i) {
            const auto found = indexOf.find(sequence[i].key);
            if (found == indexOf.end()) {
                continue;
            }
            const std::uint32_t index = found->second;
            const auto group = byChannel ? sequence[i].key.activation.channel : sequence[i].key.activation.control;
            const auto previous = last.find(group);
            if (previous != last.end() && previous->second != index) {
                link(previous->second, index);
            }
            last[group] = index;
        }
    };
    chain(rdfRows, false);
    chain(dnaRows, true);
    auto ready = impl::makeVec<std::uint32_t>(alloc);
    const auto later = [](std::uint32_t a, std::uint32_t b) { return a > b; };
    const auto offer = [&](std::uint32_t index) {
        ready.push_back(index);
        std::push_heap(ready.begin(), ready.end(), later);
    };
    for (std::uint32_t i = 0; i < nodes; ++i) {
        if (indegree[i] == 0u) {
            offer(i);
        }
    }
    pma::Vector<std::uint8_t> emitted(nodes, std::uint8_t{0}, alloc);
    std::uint32_t numEmitted = 0u;
    const auto emit = [&](std::uint32_t index) {
        emitted[index] = 1u;
        ++numEmitted;
        if (index < n) {
            out.rows.push_back(rows[index]);
        }
        for (std::size_t k = 0; k < successors[index].size(); ++k) {
            const std::uint32_t next = successors[index][k];
            if (indegree[next] != 0u && --indegree[next] == 0u && emitted[next] == 0u) {
                offer(next);
            }
        }
    };
    // Whether `index` lies on a cycle of the nodes not yet emitted; `seen`
    // is stamped per query, so a query costs the nodes it reaches.
    pma::Vector<std::uint32_t> seen(nodes, 0u, alloc);
    std::uint32_t query = 0u;
    auto pending = impl::makeVec<std::uint32_t>(alloc);
    const auto onCycle = [&](std::uint32_t index) {
        ++query;
        pending.clear();
        pending.push_back(index);
        while (!pending.empty()) {
            const std::uint32_t at = pending.back();
            pending.pop_back();
            for (std::size_t k = 0; k < successors[at].size(); ++k) {
                const std::uint32_t next = successors[at][k];
                if (next == index) {
                    return true;
                }
                if (emitted[next] == 0u && seen[next] != query) {
                    seen[next] = query;
                    pending.push_back(next);
                }
            }
        }
        return false;
    };
    // A node off every cycle stays off as nodes leave, so each is judged
    // once, and the scan for the first node on a cycle resumes past the
    // nodes emitted or judged off.
    pma::Vector<std::uint8_t> offCycle(nodes, std::uint8_t{0}, alloc);
    std::uint32_t scanFrom = 0u;
    out.rows.reserve(n);
    while (numEmitted < nodes) {
        if (!ready.empty()) {
            std::pop_heap(ready.begin(), ready.end(), later);
            const std::uint32_t index = ready.back();
            ready.pop_back();
            if (emitted[index] == 0u) {
                emit(index);
            }
            continue;
        }
        // Every node left waits on another: the first of a cycle goes, the
        // rows behind the cycle stay behind it.
        out.consistent = false;
        while (scanFrom < nodes && (emitted[scanFrom] != 0u || offCycle[scanFrom] != 0u)) {
            ++scanFrom;
        }
        std::uint32_t first = nodes;
        for (std::uint32_t i = scanFrom; i < nodes && first == nodes; ++i) {
            if (emitted[i] != 0u || offCycle[i] != 0u) {
                continue;
            }
            if (onCycle(i)) {
                first = i;
            } else {
                offCycle[i] = 1u;
            }
        }
        for (std::uint32_t i = 0; i < nodes && first == nodes; ++i) {
            first = emitted[i] == 0u ? i : first;
        }
        emit(first);
    }
    return out;
}

// A merge found the formats ordering the rows inconsistently: one Loss
// entry.
inline void reportAnimatedMapRowOrderConflict(Report& report) {
    addNote(report,
            Report::Code::AnimatedMapRowOrderConflict,
            "animatedMaps: DNA's order of a channel's rows, RDF's order of a phase's activations and the rows' units "
            "conflict; the rows the conflict spans are stored in RDF's activation order, each in its unit, and the exports "
            "list them unit by unit, the coarsest first");
}

// Every unit below `rowsOfUnit`'s length, the chunks the merge read and
// those it places mappings at, takes `rowsOfUnit[unit]` (a unit holding
// mappings and given none is emptied); a unit past it, which the merge did
// not read, is left as it is. False when a resize refused.
inline bool writeAnimatedMapRows(dna3::Fragment& fragment, const pma::Vector<pma::Vector<dna3::AnimatedMapMapping>>& rowsOfUnit) {
    const dna3::Fragment& cfrag = fragment;
    for (n2io::UnitId chunk = 0u; chunk < rowsOfUnit.size(); ++chunk) {
        const auto& rows = rowsOfUnit[chunk];
        const bool held = chunk < cfrag.unitIdSpan() && cfrag.animatedMapMappings(chunk).mappings().length() != 0u;
        if (rows.empty() && !held) {
            continue;
        }
        N2IO_IGNORE_USELESS_CAST_PUSH
        if (!fragment.animatedMapMappings(chunk).mappings().resize(static_cast<n2io::LengthType>(rows.size()))) {
            return false;
        }
        auto mappings = fragment.animatedMapMappings(chunk).mappings();
        for (std::size_t k = 0; k < rows.size(); ++k) {
            mappings[static_cast<n2io::LengthType>(k)] = rows[k];
        }
        N2IO_IGNORE_USELESS_CAST_POP
    }
    return true;
}

}  // namespace dna3tools
